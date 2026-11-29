#ifndef DGS_PLAYER_LISTENER_H
#define DGS_PLAYER_LISTENER_H
// ─────────────────────────────────────────────────────────────────────────────────────────────────
// THE PLAYER PORT of a node — what players connect to, kept apart from the port nodes use.
//
// ⚠️ WITH TLS ON, PLAYERS COULD NOT CONNECT TO ANY NODE. Node links are MUTUAL TLS: a listener demands
// a certificate from the cluster CA, and a player has none. The head (zone queries), world_node (the
// world clock) and social_node (chat) all serve players, and all three locked them out the moment
// DGS_TLS_* was set. And nodes and players shared each port, where the only thing between a stranger
// and node-level packets was the cluster secret.
//
// A player port is:
//   · TLS that authenticates the SERVER only (`TCPSocket::setPlayerFacing`): the node presents its
//     certificate (DGS_PLAYER_TLS_CERT/KEY — a public-facing one — else DGS_TLS_CERT/KEY) and asks the
//     client for none; players authenticate at the login API. Plain when no certificate is configured.
//   · a ROLE: each node answers a short, fixed list of packet types on it and ignores everything else,
//     cluster secret or not (the node does that check; `isPlayer(fd)` tells it which port a fd is on).
//   · ⚠️ NO HANDSHAKE ON THE NODE'S LOOP. `TCPSocket::accept` runs the TLS handshake synchronously —
//     tolerable on a port only the cluster reaches, a free way to freeze the node on one open to the
//     internet. Here an acceptor thread only accepts, each handshake runs on its own worker with a
//     deadline (PLAYER_HANDSHAKE_MS), at most PLAYER_HANDSHAKES at once (beyond that a new connection is
//     closed, not queued), and an established connection reaches the loop through an eventfd with its
//     TLS state moved into the node's main socket — so every existing send/receive path serves it.
//
// Usage in a node's epoll loop:
//     static DGS::PlayerListener players;            // static: its threads outlive any scope
//     players.start(port, "Head");                   // after the node's own listen
//     epoll_ctl(... players.eventFd() ...);
//     on players.eventFd() readable: players.drain(mainSocket, [&](int fd){ add fd to epoll; framers[fd]; });
//     on a frame from fd: if (players.isPlayer(fd)) -> only the player-allowed types
//     on drop: players.forget(fd)
// ─────────────────────────────────────────────────────────────────────────────────────────────────
#include "include/dgs/metrics.h"
#include "include/dgs/network.h"
#include "include/dgs/types.h"

#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace DGS
{
    class PlayerListener
    {
    public:
        PlayerListener() = default;
        PlayerListener(const PlayerListener&) = delete;
        PlayerListener& operator=(const PlayerListener&) = delete;

        /// Opens `port` (0 = off, returns true). Must outlive its threads: make it static.
        bool start(int port, const char* who)
        {
            m_who = who;
            if (port <= 0) return true;
            m_handshakeMs   = std::max(100, std::atoi(envOr("PLAYER_HANDSHAKE_MS", "2000")));
            m_maxHandshakes = std::max(1, std::atoi(envOr("PLAYER_HANDSHAKES", "64")));
            auto& R = Metrics::Registry::get();
            m_mConns   = &R.gauge("dgs_player_connections", "Open connections on the player port");
            m_mRefused = &R.counter("dgs_player_refused_total", "Player connections refused (handshake cap or failure)");
            m_mForbid  = &R.counter("dgs_player_forbidden_total", "Node-only packets received on the player port (ignored)");

            m_sock.setPlayerFacing(true);
            if (!m_sock.listen(port))
            {
                std::cerr << "[" << m_who << "] cannot open the player port " << port << std::endl;
                return false;
            }
            m_eventFd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
            std::cout << "[" << m_who << "] player port :" << port
                      << (m_sock.tlsEnabled() ? " (TLS, server-authenticated; no client certificate)"
                                              : " (PLAIN: set DGS_TLS_CERT/KEY or DGS_PLAYER_TLS_CERT/KEY)")
                      << std::endl;
            std::thread([this] { acceptLoop(); }).detach();
            return true;
        }

        int  eventFd() const { return m_eventFd; }
        bool tls() { return m_sock.tlsEnabled(); }
        bool isPlayer(int fd) const { return m_players.count(fd) != 0; }

        /// On eventFd readiness: adopts every established connection into `main` and hands each fd to
        /// `onNew` (register it in epoll, create its framer). Loop thread only.
        template <typename F>
        void drain(TCPSocket& main, F&& onNew, std::vector<int>* again = nullptr)
        {
            uint64_t cnt = 0;
            if (::read(m_eventFd, &cnt, sizeof cnt) < 0) {}
            std::vector<std::pair<int, void*>> got;
            { std::lock_guard<std::mutex> g(m_mtx); got.swap(m_handoff); }
            for (const auto& [fd, conn] : got)
            {
                main.adoptConn(fd, conn);   // its TLS state now lives where every send goes
                m_players.insert(fd);
                onNew(fd);
                // A TLS record may already hold the first request (sent right after the handshake).
                if (again && main.pending(fd)) again->push_back(fd);
            }
            if (m_mConns) m_mConns->set((double)m_players.size());
        }

        /// Counts (and, rate-limited, logs) a packet the player port does not accept.
        void forbidden(int fd, int type)
        {
            if (m_mForbid) m_mForbid->inc();
            if (m_said++ < 16)
                std::cerr << "[" << m_who << "] player port fd=" << fd << ": packet type " << type
                          << " is node-only -> ignored" << std::endl;
        }

        void forget(int fd)
        {
            m_identity.erase(fd);
            if (m_players.erase(fd) && m_mConns) m_mConns->set((double)m_players.size());
        }

        /// WHO this player connection is, once it presented a valid ticket (ticket.h). 0 = nobody yet.
        void bindIdentity(int fd, uint32_t uuid) { m_identity[fd] = uuid; }
        uint32_t identity(int fd) const { auto it = m_identity.find(fd); return it == m_identity.end() ? 0u : it->second; }

    private:
        void acceptLoop()
        {
            for (;;)
            {
                const int fd = m_sock.acceptRaw();
                if (fd < 0) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); continue; }
                if (m_inflight.load() >= m_maxHandshakes) { ::close(fd); if (m_mRefused) m_mRefused->inc(); continue; }
                ++m_inflight;
                std::thread([this, fd] {
                    const bool ok = m_sock.handshakeAccepted(fd, m_handshakeMs);
                    --m_inflight;
                    if (!ok) { ::close(fd); if (m_mRefused) m_mRefused->inc(); return; }
                    void* conn = m_sock.releaseConn(fd);
                    { std::lock_guard<std::mutex> g(m_mtx); m_handoff.push_back({ fd, conn }); }
                    const uint64_t one = 1;
                    if (::write(m_eventFd, &one, sizeof one) < 0) {}
                }).detach();
            }
        }

        TCPSocket                         m_sock;
        std::string                       m_who = "Node";
        int                               m_eventFd = -1;
        int                               m_handshakeMs = 2000, m_maxHandshakes = 64;
        std::atomic<int>                  m_inflight{0};
        std::mutex                        m_mtx;
        std::vector<std::pair<int, void*>> m_handoff;
        std::set<int>                     m_players;   // loop thread only
        std::map<int, uint32_t>           m_identity;  // fd -> uuid proven by a ticket (loop thread only)
        uint64_t                          m_said = 0;
        Metrics::Gauge*                   m_mConns = nullptr;
        Metrics::Counter*                 m_mRefused = nullptr;
        Metrics::Counter*                 m_mForbid = nullptr;
    };
}

#endif // DGS_PLAYER_LISTENER_H
