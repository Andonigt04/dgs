#ifndef DGS_STORE_LINK_H
#define DGS_STORE_LINK_H
// ─────────────────────────────────────────────────────────────────────────────────────────────────
// WRITING TO PERSISTENCE, in order and across its restarts. `send` only queues; a worker owns the socket,
// and when the other side has gone it connects again and goes on from where it was. The node's own loop never
// waits for the database, and a restart of persistence loses nothing that was decided meanwhile.
//
// What is still on the wire when the peer dies can be lost: TCP does not say what the other program read.
// ─────────────────────────────────────────────────────────────────────────────────────────────────
#include "include/dgs/auth.h"
#include "include/dgs/network.h"
#include "include/dgs/packet.h"

#include <poll.h>

#include <chrono>
#include <condition_variable>
#include <deque>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace DGS
{
    class StoreLink
    {
    public:
        static constexpr size_t MOST_WAITING = 50000;   // hours of a busy world; beyond it the oldest go, and it is said

        ~StoreLink()
        {
            { std::lock_guard<std::mutex> l(m_mtx); m_stop = true; }
            m_cv.notify_all();
            if (m_worker.joinable()) m_worker.join();
        }

        /// `first`: a connection already made and authenticated, or nullptr to make one.
        void start(const std::string& host, int port, std::unique_ptr<TCPSocket> first)
        {
            if (m_worker.joinable()) return;
            m_host = host; m_port = port; m_sock = std::move(first);
            m_worker = std::thread([this] { run(); });
        }

        void send(const Packet& p)
        {
            { std::lock_guard<std::mutex> l(m_mtx);
              if (m_waiting.size() >= MOST_WAITING)
              {
                  if (!m_full) std::cerr << "[StoreLink] persistence has been away too long -> dropping the oldest records" << std::endl;
                  m_full = true;
                  m_waiting.pop_front(); ++m_first;
              }
              m_waiting.push_back(p); }
            m_cv.notify_one();
        }

    private:
        /// Has the other side hung up? Not "is there something to read": TLS itself sends after the handshake.
        bool gone() const
        {
            pollfd f{ m_sock->getSocketFD(), POLLRDHUP, 0 };
            return ::poll(&f, 1, 0) > 0 && (f.revents & (POLLRDHUP | POLLHUP | POLLERR | POLLNVAL));
        }

        bool ready()
        {
            if (m_sock && !gone()) return true;
            if (m_sock) std::cerr << "[StoreLink] persistence hung up -> connecting again" << std::endl;
            m_sock.reset(new TCPSocket());
            if (m_sock->connect(m_host.c_str(), m_port, 500)) { sendAuth(*m_sock); std::cout << "[StoreLink] connected to persistence" << std::endl; return true; }
            m_sock.reset();
            return false;
        }

        void run()
        {
            std::unique_lock<std::mutex> l(m_mtx);
            while (true)
            {
                m_cv.wait(l, [this] { return m_stop || !m_waiting.empty(); });
                if (m_stop) return;
                const Packet p = m_waiting.front();
                const uint64_t which = m_first;
                l.unlock();
                const bool sent = ready() && m_sock->send(m_sock->getSocketFD(), p.getRawData(), p.getSize());
                if (!sent) m_sock.reset();
                l.lock();
                if (!sent) { m_cv.wait_for(l, std::chrono::milliseconds(500), [this] { return m_stop; }); continue; }
                if (m_first == which) { m_waiting.pop_front(); ++m_first; }      // not already dropped for being the oldest
                m_full = false;
            }
        }

        std::string                m_host;
        int                        m_port = 0;
        std::unique_ptr<TCPSocket> m_sock;        // the worker's alone
        std::mutex                 m_mtx;
        std::condition_variable    m_cv;
        std::deque<Packet>         m_waiting;
        uint64_t                   m_first = 0;   // the number of m_waiting.front()
        bool                       m_stop = false, m_full = false;
        std::thread                m_worker;
    };
}

#endif // DGS_STORE_LINK_H
