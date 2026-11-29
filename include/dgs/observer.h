#ifndef DGS_OBSERVER_H
#define DGS_OBSERVER_H
// ─────────────────────────────────────────────────────────────────────────────────────────────────
// THE OBSERVER FEED, as a library: what the cluster looks like from outside, with no window attached.
//
// It used to live inside `views/dgs_viewer.cpp`, a raylib window that drew the zones as boxes. The
// window is gone (the engine's `--debug-client` draws the same picture with the engine's own camera
// and coordinates); what was worth keeping is this — the part that says whether the picture is TRUE:
//
//     [head] --ZoneListResponse (TCP)--> [observer]   the boxes: who serves what
//     [zone] <--PKT_OBSERVE + token (UDP)- [observer]  "add me to your broadcast"
//     [zone] --PKT_OBSERVE_ACK (UDP)--> [observer]   subscribed / rejected (+ lease) — also the RTT
//     [zone] --EntityTransfer / GhostDelta--> [observer]   the moving objects
//
// Two things it must get right, and both are about NOT lying:
//   · entities EXPIRE. UDP has no goodbye: a zone that dies, an entity evicted for cheating or whose
//     lease ran out, simply stops arriving. Without a TTL it would keep showing a player who left.
//   · a GHOST is a ghost. It is the projection a neighbouring zone makes of an entity it does NOT
//     own; showing it as a real entity would hide the one thing this architecture is about.
//
// The feed is AUTHENTICATED (DGS_OBSERVE_TOKEN, the same on the zones): it is every entity's position
// ten times a second, unfiltered by perception — what a wallhack asks for. And it is sealed when the
// cluster has DGS_UDP_KEY. An observer never becomes an entity.
// ─────────────────────────────────────────────────────────────────────────────────────────────────
#include "include/dgs/network.h"
#include "include/dgs/packet.h"
#include "include/dgs/types.h"

#include <sys/socket.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace DGS
{
    struct ObservedEntity
    {
        uint32_t uuid       = 0;
        float    x = 0, y = 0, z = 0;   // chunk space (chunk + local/chunkSize): where the zone boxes are
        double   gx = 0, gy = 0, gz = 0; // GLOBAL metres, in double: what a 3D view on a planet needs
        int32_t  chunkX = 0, chunkY = 0, chunkZ = 0;
        uint16_t angle      = 0;
        bool     ghost      = false;    // projected by a neighbour, not owned by it
        uint64_t lastSeenMs = 0;
    };

    /// Decoding + expiry. Pure: no sockets, no clock of its own (tests drive it headless).
    class ObserverState
    {
    public:
        /// `chunkSize` (metres) is not on the wire — the head only hands it to the nodes in their
        /// initial `Command` — so the observer is told it (DGS_CHUNK_SIZE) and says so.
        explicit ObserverState(float chunkSize = 1000.0f, uint64_t ttlMs = 3000)
            : m_chunkSize(chunkSize > 0.0f ? chunkSize : 1.0f), m_ttlMs(ttlMs) {}

        void setZones(const ZoneInfoPublic* z, uint8_t count) { m_zones.assign(z, z + count); }
        const std::vector<ZoneInfoPublic>& zones() const { return m_zones; }

        /// Feeds one datagram straight off a zone's UDP broadcast. @return whether it was understood.
        bool onDatagram(const uint8_t* data, int n, uint64_t nowMs)
        {
            if (!data || n <= 0) return false;
            // Every datagram is a `Packet` and byte 0 is its type. (It used to be recognised by its
            // exact SIZE, back when the zone broadcast the raw struct; since `dataSize` is honoured an
            // entity is 62 bytes plus its payload and a size rule cannot express that.)
            Packet p;
            p.setBuffer(data, (size_t)n);
            if (p.getType() == PKT_ENTITY_TRANSFER)
            {
                EntityTransfer e{};
                if (!p.tryUnpackEntityTransfer(e)) return false;
                place(m_entities[e.uuid], e.uuid, e.chunkX, e.chunkY, e.chunkZ, e.pos, nowMs);
                m_entities[e.uuid].angle = e.angle;
                m_entities[e.uuid].ghost = false;
                return true;
            }
            if (p.getType() != PKT_GHOST_DELTA) return false;
            GhostDelta g{};
            try { g = p.unpackGhostDelta(); }
            catch (const std::exception&) { return false; }
            ObservedEntity& v = m_entities[(uint32_t)g.uuid];
            place(v, (uint32_t)g.uuid, g.chunkX, g.chunkY, g.chunkZ, g.pos, nowMs);
            v.ghost = true;
            return true;
        }

        /// Drops whatever has not been heard from within the TTL. Call it every frame.
        void expire(uint64_t nowMs)
        {
            for (auto it = m_entities.begin(); it != m_entities.end();)
            {
                if (nowMs - it->second.lastSeenMs > m_ttlMs) it = m_entities.erase(it);
                else ++it;
            }
        }

        std::vector<ObservedEntity> entities() const
        {
            std::vector<ObservedEntity> out;
            out.reserve(m_entities.size());
            for (const auto& kv : m_entities) out.push_back(kv.second);
            return out;
        }
        size_t entityCount() const { return m_entities.size(); }

        /// Which zone covers this entity, or -1 — an entity in a chunk NO zone covers should not
        /// happen, and is worth seeing.
        int zoneOf(const ObservedEntity& e) const
        {
            for (size_t i = 0; i < m_zones.size(); ++i)
            {
                const ZoneInfoPublic& z = m_zones[i];
                if (e.chunkX >= z.chunkXMin && e.chunkX <= z.chunkXMax &&
                    e.chunkY >= z.chunkYMin && e.chunkY <= z.chunkYMax &&
                    e.chunkZ >= z.chunkZMin && e.chunkZ <= z.chunkZMax) return (int)i;
            }
            return -1;
        }
        float chunkSize() const { return m_chunkSize; }

    private:
        void place(ObservedEntity& v, uint32_t uuid, int32_t cx, int32_t cy, int32_t cz,
                   const float pos[3], uint64_t nowMs) const
        {
            v.uuid = uuid; v.chunkX = cx; v.chunkY = cy; v.chunkZ = cz;
            v.x = cx + pos[0] / m_chunkSize; v.y = cy + pos[1] / m_chunkSize; v.z = cz + pos[2] / m_chunkSize;
            v.gx = (double)cx * m_chunkSize + pos[0];
            v.gy = (double)cy * m_chunkSize + pos[1];
            v.gz = (double)cz * m_chunkSize + pos[2];
            v.lastSeenMs = nowMs;
        }

        std::vector<ZoneInfoPublic>         m_zones;
        std::map<uint32_t, ObservedEntity>  m_entities;
        float                               m_chunkSize;
        uint64_t                            m_ttlMs;
    };

    /// The live observer: two threads (zone list from the head, feed from every zone) behind a mutex.
    class Observer
    {
    public:
        struct ZoneView
        {
            ZoneInfoPublic info{};
            std::string    endpoint;           // "addr:port"
            bool           acked = false, rejected = false;
            long long      bytesPerS = 0, datagramsPerS = 0;   // real feed traffic, ~1 s window
            size_t         entities = 0;       // real entities inside its box
        };
        struct Snapshot
        {
            std::vector<ZoneView>       zones;
            std::vector<ObservedEntity> entities;
            std::vector<int>            zoneOf;     // per entity: index in `zones`, or -1 (uncovered!)
            bool      headUp = false;
            bool      tokenSet = false;
            int       rttLastMs = -1, rttMinMs = -1;
            long long feedBytesPerS = 0, feedDatagramsPerS = 0;
            float     chunkSize = 1000.0f;
        };

        explicit Observer(float chunkSize = 1000.0f) : m_state(chunkSize) {}
        ~Observer() { stop(); }
        Observer(const Observer&) = delete;
        Observer& operator=(const Observer&) = delete;

        /// Starts both threads. `token` = DGS_OBSERVE_TOKEN (empty → every zone refuses, and that is
        /// reported in the snapshot rather than left as an empty picture to guess about).
        void start(const std::string& headHost, int headPort, const std::string& token)
        {
            stop();
            m_quit = false;
            m_token = token;
            m_headThread = std::thread([this, headHost, headPort] { headLoop(headHost, headPort); });
            m_feedThread = std::thread([this] { feedLoop(); });
        }
        void stop()
        {
            m_quit = true;
            if (m_headThread.joinable()) m_headThread.join();
            if (m_feedThread.joinable()) m_feedThread.join();
        }

        Snapshot snapshot()
        {
            Snapshot s;
            std::lock_guard<std::mutex> lk(m_mtx);
            m_state.expire(nowMs());
            s.entities = m_state.entities();
            for (const auto& z : m_state.zones())
            {
                ZoneView v;
                v.info = z;
                v.endpoint = std::string(z.addr) + ":" + std::to_string(z.port);
                v.acked    = m_acked.count(v.endpoint) != 0;
                v.rejected = m_rejected.count(v.endpoint) != 0;
                auto r = m_rates.find(v.endpoint);
                if (r != m_rates.end()) { v.bytesPerS = r->second.first; v.datagramsPerS = r->second.second; }
                s.zones.push_back(v);
            }
            for (const auto& e : s.entities)
            {
                const int zi = m_state.zoneOf(e);
                s.zoneOf.push_back(zi);
                if (zi >= 0 && !e.ghost) ++s.zones[(size_t)zi].entities;
            }
            s.headUp = m_headUp;
            s.tokenSet = !m_token.empty();
            s.rttLastMs = m_rttLast; s.rttMinMs = m_rttMin;
            s.feedBytesPerS = m_feedB; s.feedDatagramsPerS = m_feedD;
            s.chunkSize = m_state.chunkSize();
            return s;
        }

    private:
        /// "::ffff:127.0.0.1" → "127.0.0.1". ⚠️ The zone's datagrams arrive from an IPv4-MAPPED address
        /// on a dual-stack socket while the keys come from the head's list in plain IPv4, so without
        /// this an ACK never matched its zone: no RTT, and every zone neither acked nor rejected.
        /// observer_e2e caught it — and the old dgs_viewer had the same bug, unnoticed.
        static std::string plainAddr(const std::string& a)
        {
            static const std::string mapped = "::ffff:";
            return a.compare(0, mapped.size(), mapped) == 0 ? a.substr(mapped.size()) : a;
        }

        static uint64_t nowMs()
        {
            return (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
        }

        void headLoop(std::string host, int port)
        {
            DGS::Packet req; req.pack(PKT_ZONE_LIST);
            while (!m_quit)
            {
                TCPSocket head;
                head.setPlayerFacing(true);   // the head's player port answers ZONE_LIST; needs only the CA
                // Bounded connect: an observer that blocks on a dead head would block its own stop().
                if (!head.connect(host.c_str(), port, 1000)) { m_headUp = false; sleepFor(1000); continue; }
                timeval tv{ 1, 0 };
                setsockopt(head.getSocketFD(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
                setsockopt(head.getSocketFD(), SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
                while (!m_quit)
                {
                    if (!head.send(head.getSocketFD(), req.getRawData(), req.getSize())) { m_headUp = false; break; }
                    uint8_t buf[8192];
                    const int n = head.receive(head.getSocketFD(), buf, sizeof(buf));
                    if (n == 0) { m_headUp = false; break; }   // the head hung up: reconnect
                    if (n > 0)
                    {
                        DGS::Packet resp; resp.setBuffer(buf, n);
                        if (resp.getType() == PKT_ZONE_LIST)
                        {
                            // A malformed list (lying `count`, truncated) throws: keep the last good one.
                            try {
                                const auto r = resp.unpackZoneListResponse();
                                std::lock_guard<std::mutex> lk(m_mtx);
                                m_state.setZones(r.zones, r.count);
                            } catch (const std::exception&) {}
                        }
                        m_headUp = true;
                    }
                    sleepFor(1000);
                }
            }
        }

        void feedLoop()
        {
            UDPSocket udp;
            udp.bind(0);
            timeval tv{ 0, 100000 };
            setsockopt(udp.getSocketFD(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            if (m_token.empty())
                std::cerr << "[Observer] DGS_OBSERVE_TOKEN is not set: the zones will refuse the "
                             "subscription and nothing will move." << std::endl;

            DGS::Packet hello; hello.pack(PKT_OBSERVE); hello.writeString(m_token);
            std::map<std::string, uint64_t> sentAt;
            std::map<std::string, std::pair<long long, long long>> burst;
            uint64_t lastHello = 0, winStart = nowMs();
            std::vector<uint8_t> buf(MAX_PACKET_SIZE);
            std::string from; int fport = 0;

            while (!m_quit)
            {
                // Re-subscribe every 2 s: the lease is what stops a zone feeding an observer that
                // closed, so staying subscribed is an active act. It also picks up zones that appear.
                const uint64_t t = nowMs();
                if (t - lastHello > 2000)
                {
                    lastHello = t;
                    std::vector<ZoneInfoPublic> zs;
                    { std::lock_guard<std::mutex> lk(m_mtx); zs = m_state.zones(); }
                    for (const auto& z : zs)
                    {
                        udp.send(z.addr, z.port, hello.getRawData(), hello.getSize());
                        sentAt[std::string(z.addr) + ":" + std::to_string(z.port)] = nowMs();
                    }
                }

                const int n = udp.receive(buf.data(), buf.size(), from, fport);
                if (n > 0 && !receivedWasTruncated(n, buf.size()))
                {
                    const std::string key = plainAddr(from) + ":" + std::to_string(fport);
                    if (buf[0] == PKT_OBSERVE_ACK)
                    {
                        uint8_t accepted = 0; uint32_t leaseMs = 0; std::string reason;
                        DGS::Packet ack; ack.setBuffer(buf.data(), (size_t)n);
                        if (ack.tryUnpackObserveAck(accepted, leaseMs, reason))
                        {
                            auto it = sentAt.find(key);
                            if (it != sentAt.end())
                            {
                                const int rtt = (int)(nowMs() - it->second);
                                sentAt.erase(it);
                                m_rttLast = rtt;
                                int m = m_rttMin.load();
                                while ((m < 0 || rtt < m) && !m_rttMin.compare_exchange_weak(m, rtt)) {}
                            }
                            std::lock_guard<std::mutex> lk(m_mtx);
                            const bool was = accepted ? m_acked.count(key) : m_rejected.count(key);
                            (accepted ? m_acked : m_rejected).insert(key);
                            (accepted ? m_rejected : m_acked).erase(key);
                            if (!was)
                                std::cerr << "[Observer] zone " << key << (accepted ? " subscribed" : " REFUSED")
                                          << (reason.empty() ? "" : (": " + reason)) << std::endl;
                        }
                    }
                    else
                    {
                        std::lock_guard<std::mutex> lk(m_mtx);
                        m_state.onDatagram(buf.data(), n, nowMs());
                        auto& b = burst[key]; b.first += n; b.second += 1;
                    }
                }
                const uint64_t tNow = nowMs();
                if (tNow - winStart >= 1000)
                {
                    const double winMs = (double)(tNow - winStart);
                    long long totB = 0, totD = 0;
                    std::lock_guard<std::mutex> lk(m_mtx);
                    m_rates.clear();
                    for (const auto& kv : burst)
                    {
                        const long long bps = (long long)(kv.second.first * 1000.0 / winMs);
                        const long long dps = (long long)(kv.second.second * 1000.0 / winMs);
                        m_rates[kv.first] = { bps, dps };
                        totB += bps; totD += dps;
                    }
                    burst.clear();
                    m_feedB = totB; m_feedD = totD;
                    winStart = tNow;
                }
            }
        }

        void sleepFor(int ms)
        {
            for (int i = 0; i < ms / 50 && !m_quit; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }

        std::mutex          m_mtx;
        ObserverState       m_state;
        std::set<std::string> m_acked, m_rejected;
        std::map<std::string, std::pair<long long, long long>> m_rates;
        std::string         m_token;
        std::atomic<bool>   m_quit{true}, m_headUp{false};
        std::atomic<int>    m_rttLast{-1}, m_rttMin{-1};
        std::atomic<long long> m_feedB{0}, m_feedD{0};
        std::thread         m_headThread, m_feedThread;
    };
}

#endif // DGS_OBSERVER_H
