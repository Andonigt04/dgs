// ─────────────────────────────────────────────────────────────────────────────────────────────────
// world_node — the owner of what the WORLD decides: first of all, its time.
//
// One owner per data type: persistence owns DURABILITY, zones own what happens in a PLACE, and this
// node owns the world's GLOBAL, slow state, starting with the clock everything else is a function of
// (day, tides, the sea state, the slow weather). It is deliberately not the persistence node: an
// outage of the database must not stop time, and storage must not queue behind a simulation.
//
// The clock is a segment (include/dgs/world_clock.h): world = worldOrigin + (utc − utcOrigin) · rate,
// a pure function of this node's UTC. So a restart does NOT reset the world, and a world node that is
// down costs nothing but new segments — zones and clients keep extrapolating the last one.
//
//   WORLD_TCP_PORT        24431
//   WORLD_ORIGIN_UTC_MS   UTC (ms) at which world time is WORLD_START_MS   (default: first start)
//   WORLD_START_MS        world time at that instant                       (default 0)
//   WORLD_RATE            world seconds per real second                    (default 1)
//   WORLD_STATE_FILE      where the current segment is kept across restarts (default ./world_clock.state)
//
// And the world's DESCRIPTION (PKT_WORLD_INFO, sent to every peer on connecting): the inputs of the
// pure functions the engine evaluates — it does NOT simulate weather or sea, it owns what they are fed.
//   WORLD_SEED, WORLD_PROFILE (0 terran · 1 moon · 2 gas), WORLD_RELIEF, WORLD_PLANET_RADIUS (m),
//   WORLD_PLANET_CENTER ("x,y,z" m), WEATHER_TIME_SCALE (WeatherSystem::setTimeScale)
//
// Reading the time is open (players need it); CHANGING it (PKT_WORLD_TIME_SET) is for nodes holding
// DGS_CLUSTER_SECRET, and every subscriber is told at once.
// ─────────────────────────────────────────────────────────────────────────────────────────────────
#include "include/dgs/player_listener.h"
#include "include/dgs/metrics.h"
#include "include/dgs/network.h"
#include "include/dgs/event_loop.h"
#include "include/dgs/packet.h"
#include "include/dgs/auth.h"
#include "include/dgs/world_clock.h"

#include <sys/epoll.h>

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <vector>

static bool loadSegment(const std::string& path, DGS::ClockSegment& s)
{
    std::ifstream f(path);
    if (!f) return false;
    DGS::ClockSegment r;
    if (!(f >> r.utcOriginMs >> r.worldOriginMs >> r.rate >> r.id)) return false;
    if (!(r.rate >= 0.0 && r.rate < 1e6)) return false;
    s = r;
    return true;
}

/// Write-then-rename: a crash mid-write leaves the previous segment, never half a file.
static bool saveSegment(const std::string& path, const DGS::ClockSegment& s)
{
    const std::string tmp = path + ".tmp";
    {
        std::ofstream f(tmp, std::ios::trunc);
        if (!f) return false;
        f.precision(17);
        f << s.utcOriginMs << " " << s.worldOriginMs << " " << s.rate << " " << s.id << "\n";
        if (!f.good()) return false;
    }
    return std::rename(tmp.c_str(), path.c_str()) == 0;
}

int main()
{
    std::signal(SIGPIPE, SIG_IGN);   // a peer hanging up is an ordinary event (see social_node.cpp)
    DGS::Metrics::init("world");   // GET /metrics when METRICS_PORT is set (metrics.h)

    const int port = std::atoi(DGS::envOr("WORLD_TCP_PORT", "24431"));
    const std::string statePath = DGS::envOr("WORLD_STATE_FILE", "world_clock.state");

    DGS::ClockSegment seg;
    if (loadSegment(statePath, seg))
        std::cout << "[World] clock restored from " << statePath << " (segment " << seg.id << ")" << std::endl;
    else
    {
        const char* origin = std::getenv("WORLD_ORIGIN_UTC_MS");
        seg.utcOriginMs   = origin ? std::atoll(origin) : DGS::utcNowMs();
        seg.worldOriginMs = std::atoll(DGS::envOr("WORLD_START_MS", "0"));
        seg.rate          = std::atof(DGS::envOr("WORLD_RATE", "1"));
        if (!(seg.rate >= 0.0 && seg.rate < 1e6)) seg.rate = 1.0;
        seg.id = 1;
        // Saved so the next start continues THIS world even when WORLD_ORIGIN_UTC_MS is not set.
        if (!saveSegment(statePath, seg))
            std::cerr << "[World] ⚠ cannot write " << statePath << ": a restart without WORLD_ORIGIN_UTC_MS "
                         "would start a new world" << std::endl;
    }
    std::cout << "[World] world time " << seg.worldAt(DGS::utcNowMs()) << " ms, rate " << seg.rate << std::endl;

    DGS::WorldInfo info;
    info.seed    = (uint32_t)std::strtoul(DGS::envOr("WORLD_SEED", "0"), nullptr, 10);
    info.profile = std::atoi(DGS::envOr("WORLD_PROFILE", "0"));
    info.relief  = (float)std::atof(DGS::envOr("WORLD_RELIEF", "1"));
    info.radius  = std::atof(DGS::envOr("WORLD_PLANET_RADIUS", "0"));
    std::sscanf(DGS::envOr("WORLD_PLANET_CENTER", "0,0,0"), "%lf,%lf,%lf", &info.center[0], &info.center[1], &info.center[2]);
    info.weatherTimeScale = std::atof(DGS::envOr("WEATHER_TIME_SCALE", "1"));
    if (!(info.weatherTimeScale > 0.0)) info.weatherTimeScale = 1.0;
    info.version = info.computeVersion();
    std::cout << "[World] world: seed " << info.seed << ", radius " << info.radius << " m, weather x"
              << info.weatherTimeScale << " (version " << info.version << ")" << std::endl;

    DGS::TCPSocket sock;
    if (!sock.listen(port)) { std::cerr << "[World] cannot listen on " << port << std::endl; return 1; }
    DGS::AuthGate gate("World");
    gate.announce();
    std::cout << "[World] Listening on TCP:" << port << std::endl;

    const int epollFD = epoll_create1(0);
    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.fd = sock.getSocketFD();
    epoll_ctl(epollFD, EPOLL_CTL_ADD, sock.getSocketFD(), &ev);

    // THE PLAYER PORT (WORLD_PLAYER_PORT, default 24441; 0 = off — include/dgs/player_listener.h). The
    // game reads the clock and the world's description; with mutual TLS on the port above it could not
    // connect at all. On this port a player may only ASK THE TIME (and gets PKT_WORLD_INFO on connect);
    // PKT_WORLD_TIME_SET is refused there even with the cluster secret.
    static DGS::PlayerListener players;
    if (!players.start(std::atoi(DGS::envOr("WORLD_PLAYER_PORT", "24441")), "World")) return 1;
    if (players.eventFd() >= 0) { ev.data.fd = players.eventFd(); epoll_ctl(epollFD, EPOLL_CTL_ADD, players.eventFd(), &ev); }

    std::set<int> peers;
    std::map<int, DGS::PacketFramer> framers;
    std::vector<int> again;
    epoll_event events[64];

    auto reply = [&](int fd, uint32_t seq, uint64_t echo) {
        DGS::WorldTime t;
        t.seq = seq; t.echo = echo; t.worldMs = seg.worldAt(DGS::utcNowMs());
        t.rate = seg.rate; t.segment = seg.id;
        DGS::Packet p; DGS::packWorldTime(p, t);
        sock.send(fd, p.getRawData(), p.getSize());
    };

    auto onPacket = [&](int fd, DGS::Packet& p) {
        if (players.isPlayer(fd))
        {
            uint32_t pseq = 0; uint64_t pecho = 0;
            if (DGS::unpackWorldTimeReq(p, pseq, pecho)) reply(fd, pseq, pecho);
            else players.forbidden(fd, (int)p.getType());
            return;
        }
        if (gate.consume(fd, p)) return;
        uint32_t seq = 0; uint64_t echo = 0;
        if (DGS::unpackWorldTimeReq(p, seq, echo)) { reply(fd, seq, echo); return; }

        if (p.getType() == DGS::PKT_WORLD_TIME_SET)
        {
            if (!gate.allows(fd)) { gate.refuse(fd, (int)p.getType()); return; }
            int64_t worldMs = -1; double rate = 1.0;
            if (!DGS::unpackWorldTimeSet(p, worldMs, rate)) return;
            const int64_t now = DGS::utcNowMs();
            DGS::ClockSegment next;
            next.utcOriginMs   = now;
            next.worldOriginMs = worldMs >= 0 ? worldMs : seg.worldAt(now);   // -1: keep the time, change the rate
            next.rate          = rate;
            next.id            = seg.id + 1;
            if (!saveSegment(statePath, next))
                std::cerr << "[World] ⚠ new segment NOT persisted (" << statePath << ")" << std::endl;
            seg = next;
            std::cout << "[World] segment " << seg.id << ": world " << seg.worldOriginMs << " ms, rate "
                      << seg.rate << std::endl;
            for (int s : peers) reply(s, 0, 0);   // unsolicited push: nobody waits for a re-sync
            return;
        }
    };

    while (true)
    {
        int n = epoll_wait(epollFD, events, 64, again.empty() ? -1 : 0);
        for (int rfd : again) { if (n < 64) { events[n].data.fd = rfd; events[n].events = EPOLLIN; ++n; } }
        again.clear();

        for (int i = 0; i < n; ++i)
        {
            const int fd = events[i].data.fd;
            if (fd == players.eventFd())
            {
                players.drain(sock, [&](int c) {
                    peers.insert(c);   // a player also gets the unsolicited push when the rate changes
                    framers[c];
                    { DGS::Packet wi; DGS::packWorldInfo(wi, info); sock.send(c, wi.getRawData(), wi.getSize()); }
                    ev.data.fd = c;
                    epoll_ctl(epollFD, EPOLL_CTL_ADD, c, &ev);
                }, &again);
                continue;
            }
            if (fd == sock.getSocketFD())
            {
                const int c = sock.accept();
                if (c < 0) continue;
                peers.insert(c);
                framers[c];
                { DGS::Packet wi; DGS::packWorldInfo(wi, info); sock.send(c, wi.getRawData(), wi.getSize()); }
                ev.data.fd = c;
                epoll_ctl(epollFD, EPOLL_CTL_ADD, c, &ev);
            }
            else if (peers.count(fd))
            {
                if (!DGS::drainFrames(sock, fd, framers[fd], again, "World",
                                      [&](DGS::Packet& p) { onPacket(fd, p); }))
                {
                    epoll_ctl(epollFD, EPOLL_CTL_DEL, fd, nullptr);
                    sock.closeClient(fd);
                    peers.erase(fd);
                    framers.erase(fd);
                    gate.forget(fd);
                    players.forget(fd);
                }
            }
        }
    }
}
