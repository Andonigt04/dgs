#ifndef DGS_WORLD_CLOCK_H
#define DGS_WORLD_CLOCK_H

// The WORLD CLOCK: one time for the whole world.
//
// The day, the tides, the sea state, the slow weather are all decided as PURE FUNCTIONS of the world
// time (the agreed authority for the sea is "the sea state as a function of the world clock") — which
// only works if every zone and every client evaluates them at the SAME time. Until `world_node`
// existed, each process used its own clock.
//
// The clock is a SEGMENT: world = worldOrigin + (utc − utcOrigin) · rate. A pure function of the world
// node's UTC, so a restart does not reset the world (no database needed for that); only a CHANGE of
// rate or a jump starts a new segment, which the node writes to its state file.
//
// Clients estimate it the Cristian/NTP way: send a request stamped with their own monotonic clock, the
// node echoes the stamp next to its world time, and the client assumes the reply was sampled half-way
// through the round trip. Of several samples, the one with the SHORTEST round trip wins — its error is
// bounded by RTT/2, and a sample that queued behind something else is the one most likely wrong.

#include "include/dgs/game_module.h"
#include "include/dgs/network.h"
#include "include/dgs/packet.h"
#include "include/dgs/types.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>

namespace DGS
{
    struct ClockSegment
    {
        int64_t  utcOriginMs   = 0;    // UTC (ms since 1970) at which the segment starts
        int64_t  worldOriginMs = 0;    // world time (ms) at that instant
        double   rate          = 1.0;  // world seconds per real second (0 = paused)
        uint64_t id            = 0;    // increments on every change, so a client can tell a new segment

        int64_t worldAt(int64_t utcMs) const
        {
            return worldOriginMs + (int64_t)((double)(utcMs - utcOriginMs) * rate);
        }
    };

    inline int64_t utcNowMs()
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::system_clock::now().time_since_epoch()).count();
    }

    inline uint64_t monoNowNs()
    {
        return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    // ── Wire ─────────────────────────────────────────────────────────────────────────────────────
    inline void packWorldTimeReq(Packet& p, uint32_t seq, uint64_t echo)
    {
        p.clear(); p.write<PacketType>(PKT_WORLD_TIME_REQ); p.write<uint32_t>(seq); p.write<uint64_t>(echo);
    }
    inline bool unpackWorldTimeReq(Packet p, uint32_t& seq, uint64_t& echo)
    {
        if (p.getType() != PKT_WORLD_TIME_REQ) return false;
        try { p.unpackPacketType(); seq = p.read<uint32_t>(); echo = p.read<uint64_t>(); }
        catch (const std::exception&) { return false; }
        return true;
    }

    struct WorldTime
    {
        uint32_t seq = 0;
        uint64_t echo = 0;
        int64_t  worldMs = 0;
        double   rate = 1.0;
        uint64_t segment = 0;
    };
    inline void packWorldTime(Packet& p, const WorldTime& t)
    {
        p.clear(); p.write<PacketType>(PKT_WORLD_TIME);
        p.write<uint32_t>(t.seq); p.write<uint64_t>(t.echo); p.write<int64_t>(t.worldMs);
        p.write<double>(t.rate);  p.write<uint64_t>(t.segment);
    }
    inline bool unpackWorldTime(Packet p, WorldTime& t)
    {
        if (p.getType() != PKT_WORLD_TIME) return false;
        try {
            p.unpackPacketType();
            t.seq = p.read<uint32_t>(); t.echo = p.read<uint64_t>(); t.worldMs = p.read<int64_t>();
            t.rate = p.read<double>(); t.segment = p.read<uint64_t>();
        } catch (const std::exception&) { return false; }
        return t.rate >= 0.0 && t.rate < 1e6;   // a lying rate is a malformed packet, not a new world
    }

    inline void packWorldTimeSet(Packet& p, int64_t worldMs, double rate)
    {
        p.clear(); p.write<PacketType>(PKT_WORLD_TIME_SET); p.write<int64_t>(worldMs); p.write<double>(rate);
    }
    inline bool unpackWorldTimeSet(Packet p, int64_t& worldMs, double& rate)
    {
        if (p.getType() != PKT_WORLD_TIME_SET) return false;
        try { p.unpackPacketType(); worldMs = p.read<int64_t>(); rate = p.read<double>(); }
        catch (const std::exception&) { return false; }
        return rate >= 0.0 && rate < 1e6;
    }


    /// The world's description (PKT_WORLD_INFO): the inputs of the engine's pure functions.
    struct WorldInfo
    {
        uint64_t version = 0;          // hash of everything below; 0 = none received
        uint32_t seed = 0;
        int32_t  profile = 0;          // 0 terran · 1 moon · 2 gas
        float    relief = 1.0f;
        double   radius = 0.0;         // m (0 = no planet provisioned)
        double   center[3] = {0, 0, 0};
        double   weatherTimeScale = 1.0;

        uint64_t computeVersion() const
        {
            uint64_t h = 1469598103934665603ull;   // FNV-1a over the fields' bytes
            auto mix = [&](const void* p, size_t n) {
                const auto* b = (const uint8_t*)p;
                for (size_t i = 0; i < n; ++i) { h ^= b[i]; h *= 1099511628211ull; }
            };
            mix(&seed, sizeof seed); mix(&profile, sizeof profile); mix(&relief, sizeof relief);
            mix(&radius, sizeof radius); mix(center, sizeof center); mix(&weatherTimeScale, sizeof weatherTimeScale);
            return h ? h : 1;
        }
    };
    inline void packWorldInfo(Packet& p, const WorldInfo& w)
    {
        p.clear(); p.write<PacketType>(PKT_WORLD_INFO);
        p.write<uint64_t>(w.version); p.write<uint32_t>(w.seed); p.write<int32_t>(w.profile);
        p.write<float>(w.relief); p.write<double>(w.radius);
        p.write<double>(w.center[0]); p.write<double>(w.center[1]); p.write<double>(w.center[2]);
        p.write<double>(w.weatherTimeScale);
    }
    inline bool unpackWorldInfo(Packet p, WorldInfo& w)
    {
        if (p.getType() != PKT_WORLD_INFO) return false;
        try {
            p.unpackPacketType();
            w.version = p.read<uint64_t>(); w.seed = p.read<uint32_t>(); w.profile = p.read<int32_t>();
            w.relief = p.read<float>(); w.radius = p.read<double>();
            w.center[0] = p.read<double>(); w.center[1] = p.read<double>(); w.center[2] = p.read<double>();
            w.weatherTimeScale = p.read<double>();
        } catch (const std::exception&) { return false; }
        // A description whose fields do not hash to its version was damaged or forged in transit.
        return w.version != 0 && w.version == w.computeVersion() && w.radius >= 0.0 &&
               w.weatherTimeScale > 0.0 && w.weatherTimeScale < 1e9;
    }

    /// The client's estimate of the world clock.
    class WorldClock
    {
    public:
        /// Feed one reply. `sentNs`/`recvNs` are this process's monotonic clock around the exchange
        /// (`sentNs` is what went out as the echo). Unsolicited pushes (a rate change) carry echo 0 and
        /// are taken with the RTT of the best sample so far.
        void onReply(const WorldTime& t, uint64_t recvNs)
        {
            const bool solicited = t.echo != 0 && t.echo <= recvNs;
            // An unsolicited push before any measured sample has no RTT to borrow: take it at face value.
            const uint64_t rtt = solicited ? recvNs - t.echo
                                           : (m_bestRttNs < UINT64_MAX / 4 ? m_bestRttNs : 0);
            const bool newSegment = !m_valid || t.segment != m_segment;
            // Within a segment keep the sample with the shortest round trip; a new segment (the rate
            // changed, or the time jumped) replaces everything — the old samples describe another line.
            // ...but a best sample AGES: the client's monotonic clock and the node's UTC drift apart
            // (tens of ppm, ~0.2 s per hour), so after a minute a slower fresh sample beats it.
            const bool stale = recvNs - m_bestAtNs > 60ull * 1000000000ull;
            if (!newSegment && rtt > m_bestRttNs && !stale) return;
            m_valid     = true;
            m_segment   = t.segment;
            m_rate      = t.rate;
            m_worldMs   = t.worldMs;
            m_atNs      = recvNs - rtt / 2;   // the node sampled it half-way through the round trip
            if (solicited) { m_bestRttNs = rtt; m_bestAtNs = recvNs; }
        }

        bool valid() const { return m_valid; }
        double rate() const { return m_rate; }
        uint64_t segment() const { return m_segment; }
        /// Error bound of the current estimate (half the best round trip), in ms.
        double errorBoundMs() const { return (double)m_bestRttNs / 2e6; }

        int64_t nowWorldMs(uint64_t nowNs = monoNowNs()) const
        {
            if (!m_valid) return 0;
            const double elapsedMs = ((double)nowNs - (double)m_atNs) / 1e6;
            return m_worldMs + (int64_t)(elapsedMs * m_rate);
        }

    private:
        bool     m_valid = false;
        uint64_t m_segment = 0;
        double   m_rate = 1.0;
        int64_t  m_worldMs = 0;
        uint64_t m_atNs = 0;
        uint64_t m_bestRttNs = UINT64_MAX / 4;
        uint64_t m_bestAtNs  = 0;
    };
    /// Follows a `world_node` on a thread of its own: a burst of samples on connecting (the shortest
    /// round trip wins), one every WORLD_SYNC_MS (5 s) after that to follow drift, rate changes PUSHED by
    /// the node, and reconnection with backoff. Never blocks its owner — a zone's tick or a game frame
    /// reads `snapshot()` — and while the node is down the last segment keeps being extrapolated.
    class WorldClockFollower
    {
    public:
        ~WorldClockFollower() { stop(); }

        /// A GAME CLIENT follows the world node's PLAYER port (WORLD_PLAYER_PORT): server-authenticated
        /// TLS, no client certificate. Nodes (zone, validator) keep the mutual node port. Before start().
        void setPlayerFacing(bool on) { m_playerFacing = on; }

        void start(const std::string& host, int port, const char* who)
        {
            stop();
            m_running = true;
            m_thread = std::thread(&WorldClockFollower::loop, this, host, port, std::string(who));
        }
        void stop()
        {
            m_running = false;
            if (m_thread.joinable()) m_thread.join();
        }
        WorldClock snapshot() const { std::lock_guard<std::mutex> g(m_mtx); return m_clock; }
        /// The world's description, once the node has sent it (`version == 0` until then).
        WorldInfo info() const { std::lock_guard<std::mutex> g(m_mtx); return m_info; }

    private:
        bool m_playerFacing = false;
        void loop(std::string host, int port, std::string who)
        {
            auto nap = [&](int ms) {
                for (int t = 0; t < ms && m_running; t += 50)
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
            };
            const char* env = std::getenv("WORLD_SYNC_MS");
            const uint64_t syncEveryNs = (uint64_t)(env ? std::atoi(env) : 5000) * 1000000ull;
            int backoffMs = 500;
            bool warned = false;
            while (m_running)
            {
                TCPSocket s;
                s.setPlayerFacing(m_playerFacing);
                if (!s.connect(host, port, 1000))
                {
                    if (!warned) {
                        std::cerr << "[" << who << "] no world node at " << host << ":" << port
                                  << " -> retrying in the background" << std::endl;
                        warned = true;
                    }
                    nap(backoffMs);
                    backoffMs = std::min(backoffMs * 2, 30000);
                    continue;
                }
                backoffMs = 500;
                warned = false;
                { struct timeval tv { 0, 200000 };
                  setsockopt(s.getSocketFD(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)); }
                uint64_t nextReqNs = 0;
                uint32_t seq = 0;
                while (m_running)
                {
                    const uint64_t now = monoNowNs();
                    if (now >= nextReqNs)
                    {
                        Packet q; packWorldTimeReq(q, ++seq, now);
                        if (!s.send(s.getSocketFD(), q.getRawData(), q.getSize())) break;
                        nextReqNs = now + (seq < 5 ? 100000000ull : syncEveryNs);
                    }
                    uint8_t buf[256];
                    const int n = s.receive(s.getSocketFD(), buf, sizeof(buf));
                    const uint64_t recvNs = monoNowNs();
                    if (n == 0) break;      // the node went away: reconnect
                    if (n < 0) continue;    // just the read deadline
                    Packet p; p.setBuffer(buf, (size_t)n);
                    WorldInfo wi;
                    if (unpackWorldInfo(p, wi)) {
                        std::lock_guard<std::mutex> g(m_mtx);
                        if (m_info.version && m_info.version != wi.version)
                            std::cerr << "[" << who << "] ⚠ the world's description CHANGED (version "
                                      << m_info.version << " -> " << wi.version << ")" << std::endl;
                        m_info = wi;
                        continue;
                    }
                    WorldTime t;
                    if (!unpackWorldTime(p, t)) continue;
                    std::lock_guard<std::mutex> g(m_mtx);
                    m_clock.onReply(t, recvNs);
                }
                nap(200);
            }
        }

        std::thread        m_thread;
        std::atomic<bool>  m_running{false};
        mutable std::mutex m_mtx;
        WorldClock         m_clock;
        WorldInfo          m_info;
    };
    /// Refreshes the world fields of a module's `WorldQuery` from what the node published: the time
    /// (every call) and the description (planet + weather scale). ONE implementation for the zone and the
    /// validator. A planet provisioned by hand (GAME_PLANET_RADIUS/GAME_SEED…) that disagrees with the
    /// world node is overridden, loudly: two sources for the same world is how two processes end up
    /// evaluating different storms.
    inline void fillWorldQuery(WorldQuery& w, const WorldClockFollower& f, const char* who)
    {
        const WorldClock k = f.snapshot();
        w.worldTimeValid = k.valid() ? 1 : 0;
        w.worldTimeMs    = k.nowWorldMs();
        w.worldRate      = k.rate();
        const WorldInfo i = f.info();
        if (i.version == 0 || i.version == w.worldInfoVersion) return;
        if (w.planetRadius > 0.0 && (w.seed != i.seed || w.planetRadius != i.radius))
            std::cerr << "[" << who << "] ⚠ planet from the environment (seed " << w.seed << ", radius "
                      << w.planetRadius << ") DISAGREES with world_node (seed " << i.seed << ", radius "
                      << i.radius << ") -> using world_node's" << std::endl;
        w.seed = i.seed; w.profile = i.profile; w.reliefStrength = i.relief; w.planetRadius = i.radius;
        w.planetCenter[0] = i.center[0]; w.planetCenter[1] = i.center[1]; w.planetCenter[2] = i.center[2];
        w.weatherTimeScale = i.weatherTimeScale;
        w.worldInfoVersion = i.version;
    }
}

#endif // DGS_WORLD_CLOCK_H
