// ─────────────────────────────────────────────────────────────────────────────────────────────────
// perception_e2e — a player is sent what their character PERCEIVES (perception.h), by a real zone.
//
// `stub_rules_perception.so` puts ONE wall at x = 50 500 m: same side → SEEN, opposite sides within
// 1 km → HEARD, farther → NONE. Three players in one zone, A at x = 50 100:
//   B starts at 50 200 (same side as A), C at 52 100 (other side, 2 km).
//   Then B walks through the wall to 50 700 (other side, 600 m from A).
//
//   1. A is sent B while B is on its side, and never C — and gets NO sound point for C (too far).
//   2. Once B is behind the wall: A stops being sent B, is told B is GONE, and gets a sound point
//      at B's CELL CENTRE (50 705, not 50 700) — with nothing in it that says it is B.
//   3. An OBSERVER still sees all three (a viewer is not given a player's senses).
//   4. Counter-proof: the same positions with `stub_rules.so` (no perception symbol) → A IS sent B and
//      C. Without it, (1) and (2) would also pass on a zone that simply sent nothing.
// ─────────────────────────────────────────────────────────────────────────────────────────────────
#include "include/dgs/network.h"
#include "include/dgs/packet.h"
#include "include/dgs/perception.h"

#include <sys/socket.h>
#include <sys/wait.h>
#include <limits.h>
#include <signal.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <thread>
#include <vector>

static int g_pass = 0, g_fail = 0;
static void check(bool ok, const char* msg)
{
    if (ok) { ++g_pass; std::printf("  [ok]   %s\n", msg); }
    else    { ++g_fail; std::printf("  [FAIL] %s\n", msg); }
    std::fflush(stdout);
}

static const int kHeadPort = 21741;
static const int kZoneUdp  = 21742;
static const char*    kToken = "perception-e2e-token";
static const uint32_t kA = 7001, kB = 7002, kC = 7003;

static std::atomic<bool> g_done{false};
static std::atomic<int>  g_active{-1};

static uint64_t nowMs()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void fakeHead(std::atomic<bool>& ready)
{
    DGS::TCPSocket s;
    if (!s.listen(kHeadPort)) { ready = true; return; }
    { timeval ta{}; ta.tv_usec = 200000;
      setsockopt(s.getSocketFD(), SOL_SOCKET, SO_RCVTIMEO, &ta, sizeof(ta)); }
    ready = true;
    while (!g_done) {
        const int fd = s.accept();
        if (fd < 0) { std::this_thread::sleep_for(std::chrono::milliseconds(20)); continue; }
        DGS::Command cmd{};
        cmd.chunkSizeX = 1000.0f; cmd.chunkSizeY = 1000.0f; cmd.chunkSizeZ = 1000.0f;
        cmd.port = kZoneUdp;
        std::snprintf(cmd.addr, sizeof(cmd.addr), "127.0.0.1");
        DGS::Packet p; p.pack(cmd);
        s.send(fd, p.getRawData(), p.getSize());
        uint8_t buf[8192];
        timeval tv{}; tv.tv_usec = 300000;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        while (!g_done) {
            const int n = s.receive(fd, buf, sizeof(buf));
            if (n == 0) break;
            if (n < 0)  continue;
            DGS::Packet r; r.setBuffer(buf, n);
            if (r.getType() == DGS::PKT_METRICS)
                g_active = (int)r.unpackServerMetrics().activeEntities;
        }
        s.closeClient(fd);
    }
}

static pid_t spawnZone(const char* path, const char* module)
{
    std::fflush(stdout);
    const pid_t p = fork();
    if (p != 0) return p;
    if (!std::getenv("PERCEPTION_E2E_VERBOSE")) std::freopen("/dev/null", "w", stdout);
    setenv("ZONE_UDP_PORT",      std::to_string(kZoneUdp).c_str(), 1);
    setenv("HEAD_SERVER_HOST",   "127.0.0.1", 1);
    setenv("HEAD_SERVER_PORT",   std::to_string(kHeadPort).c_str(), 1);
    setenv("VALIDATOR_HOST",     "127.0.0.1", 1);
    setenv("VALIDATOR_TCP_PORT", "21748", 1);
    setenv("SOCIAL_HOST",        "127.0.0.1", 1);
    setenv("SOCIAL_TCP_PORT",    "21749", 1);
    setenv("PERSISTENCE_HOST",   "127.0.0.1", 1);
    setenv("PERSISTENCE_PORT",   "21747", 1);
    setenv("CHUNK_X_MIN", "0", 1); setenv("CHUNK_X_MAX", "100", 1);
    setenv("CHUNK_Y_MIN", "0", 1); setenv("CHUNK_Y_MAX", "100", 1);
    setenv("CHUNK_Z_MIN", "0", 1); setenv("CHUNK_Z_MAX", "100", 1);
    setenv("CHUNK_SIZE_X", "1000.0", 1);
    setenv("CHUNK_SIZE_Y", "1000.0", 1);
    setenv("CHUNK_SIZE_Z", "1000.0", 1);
    setenv("ENTITY_LEASE_MS", "60000", 1);
    setenv("ZONE_PERSIST_MS", "0", 1);
    setenv("INTEREST_RADIUS_M", "0", 1);
    setenv("CLIENT_MAX_SPEED_MPS", "1000000", 1);   // B jumps 500 m through the wall: S1 is not the subject
    setenv("PERCEPTION_EVAL_MS", "1", 1);   // every broadcast: makes "never sent from behind the wall" exact (the rate is perception_test's)
    setenv("PERCEPTION_HOLD_MS", "200", 1);
    setenv("DGS_OBSERVE_TOKEN", kToken, 1);
    setenv("GAME_MODULE_SO", module, 1);
    unsetenv("DGS_UDP_KEY");
    char tmpl[] = "/tmp/dgs_perception_XXXXXX";
    if (const char* d = mkdtemp(tmpl)) { if (chdir(d) != 0) {} }
    execl(path, path, (char*)nullptr);
    _exit(127);
}

static void stop(pid_t pid) { if (pid > 0) { kill(pid, SIGTERM); waitpid(pid, nullptr, 0); } }

static void send(DGS::UDPSocket& udp, uint32_t uuid, int32_t chunkX, float x)
{
    DGS::EntityTransfer e{};
    e.uuid = uuid; e.type = DGS::ENT_PLAYER;
    e.chunkX = chunkX; e.chunkY = 50; e.chunkZ = 50;
    e.pos[0] = x;
    DGS::Packet p; p.pack(e);
    udp.send("127.0.0.1", kZoneUdp, p.getRawData(), p.getSize());
}

static void subscribe(DGS::UDPSocket& udp)
{
    DGS::Packet hello; hello.pack(DGS::PKT_OBSERVE); hello.writeString(kToken);
    udp.send("127.0.0.1", kZoneUdp, hello.getRawData(), hello.getSize());
}

struct Heard
{
    std::set<uint32_t> entities;
    std::set<uint32_t> gone;
    std::vector<DGS::SoundPoint> lastSounds;
    int soundPackets = 0;
    bool bBehindWall = false;   // a frame of B with B ALREADY behind the wall: the leak
};

static void listen(DGS::UDPSocket& udp, int ms, Heard& h)
{
    uint8_t buf[8192];
    std::string from; int port = 0;
    const uint64_t until = nowMs() + (uint64_t)ms;
    while (nowMs() < until)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        int n;
        while ((n = udp.receive(buf, sizeof(buf), from, port)) > 0)
        {
            DGS::Packet p; p.setBuffer(buf, (size_t)n);
            switch (buf[0]) {
                case DGS::PKT_ENTITY_TRANSFER: {
                    DGS::EntityTransfer e{};
                    if (p.tryUnpackEntityTransfer(e)) {
                        h.entities.insert(e.uuid);
                        if (e.uuid == kB && e.pos[0] > 500.0f) h.bBehindWall = true;
                        if (std::getenv("PERCEPTION_E2E_VERBOSE") && e.uuid == kB)
                            std::printf("      B at chunk %d pos %.1f\n", e.chunkX, e.pos[0]);
                    }
                    break;
                }
                case DGS::PKT_SOUND_POINTS: {
                    std::vector<DGS::SoundPoint> s;
                    if (DGS::unpackSoundPoints(p, s)) { h.lastSounds = s; ++h.soundPackets; }
                    break;
                }
                case DGS::PKT_ENTITY_GONE: {
                    std::vector<uint32_t> g;
                    if (DGS::unpackEntityGone(p, g)) h.gone.insert(g.begin(), g.end());
                    break;
                }
                default: break;
            }
        }
    }
}

int main(int argc, char** argv)
{
    signal(SIGPIPE, SIG_IGN);
    char absZ[PATH_MAX], absP[PATH_MAX], absS[PATH_MAX];
    const char* zonePath = realpath(argc > 1 ? argv[1] : "./build/zone_node", absZ);
    const char* percSo   = realpath(argc > 2 ? argv[2] : "./build/stub_rules_perception.so", absP);
    const char* plainSo  = realpath(argc > 3 ? argv[3] : "./build/stub_rules.so", absS);
    if (!zonePath || !percSo || !plainSo) { std::printf("usage: perception_e2e zone_node perception.so plain.so\n"); return 2; }

    std::atomic<bool> ready{false};
    std::thread head(fakeHead, std::ref(ready));
    while (!ready) std::this_thread::sleep_for(std::chrono::milliseconds(10));

    DGS::UDPSocket a, b, c, obs;
    a.bind(0); b.bind(0); c.bind(0); obs.bind(0);
    for (DGS::UDPSocket* s : { &a, &b, &c, &obs }) {
        timeval tv{}; tv.tv_usec = 20000;
        setsockopt(s->getSocketFD(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    }

    std::atomic<float> bX{200.0f};
    std::atomic<bool>  keepOn{true};
    auto keepReporting = [&] {
        while (keepOn) {
            send(a, kA, 50, 100.0f);
            send(b, kB, 50, bX.load());
            send(c, kC, 52, 100.0f);
            subscribe(obs);
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    };
    auto drain = [&](DGS::UDPSocket& s) { Heard trash; listen(s, 60, trash); };

    // ── With the perception rule ────────────────────────────────────────────────────────────────
    {
        pid_t zone = spawnZone(zonePath, percSo);
        bX = 200.0f; keepOn = true;
        std::thread keep(keepReporting);
        for (int i = 0; i < 80 && g_active.load() != 3; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
        check(g_active.load() == 3, "the zone serves the three players");
        drain(a);

        Heard h1; listen(a, 900, h1);
        std::printf("    B on A's side: A was sent %zu entities, %d sound packets\n", h1.entities.size(), h1.soundPackets);
        check(h1.entities.count(kA) == 1, "A is always told about ITSELF");
        check(h1.entities.count(kB) == 1, "1 · B on A's side of the wall → A IS sent B");
        check(h1.entities.count(kC) == 0, "1 · C behind the wall, 2 km away → A is NOT sent C");
        check(h1.lastSounds.empty(), "1 · ...and gets no sound point for C either (too far to hear)");

        bX = 700.0f;                       // B walks through the wall
        std::this_thread::sleep_for(std::chrono::milliseconds(600));   // eval 100 + hold 200 + slack
        drain(a);   // what queued in A's socket during the wait is from BEFORE B was hidden
        Heard h2; listen(a, 900, h2);
        std::printf("    B behind the wall: A was sent %zu entities, gone=%zu, sounds=%zu\n",
                    h2.entities.size(), h2.gone.size(), h2.lastSounds.size());
        Heard hGone;
        check(h2.entities.count(kB) == 0, "2 · B behind the wall → A is NO LONGER sent B");
        check(h2.entities.count(kC) == 0, "2 · and still not C");
        check(h2.lastSounds.size() == 1, "2 · A gets ONE anonymous sound point (B, heard through the wall)");
        if (h2.lastSounds.size() == 1) {
            const DGS::SoundPoint& s = h2.lastSounds[0];
            std::printf("    sound point at (%.1f, %.1f, %.1f) loud %.2f\n", s.g[0], s.g[1], s.g[2], s.loudness);
            check(s.g[0] == 50705.0 && s.g[1] == 50005.0 && s.g[2] == 50005.0,
                  "2 · at B's CELL CENTRE (50705), not B's exact position (50700)");
        }

        // The GONE itself: walk B back to A's side, then through the wall again, listening throughout.
        bX = 200.0f;
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        drain(a);
        bX = 700.0f;
        listen(a, 900, hGone);
        check(hGone.gone.count(kB) == 1, "2 · when B goes behind the wall A is told B is GONE");
        check(!hGone.bBehindWall && !h2.bBehindWall,
              "2 · and A is NEVER sent a position of B from behind the wall (not even during the hold)");
        check(hGone.gone.count(kC) == 0, "2 · C was never sent, so it is never 'gone' (no info leaked)");

        Heard ho; listen(obs, 500, ho);
        check(ho.entities.count(kA) && ho.entities.count(kB) && ho.entities.count(kC),
              "3 · an OBSERVER still sees all three");

        keepOn = false; keep.join();
        stop(zone);
        g_active = -1;
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    // ── Counter-proof: the same world with no perception rule ───────────────────────────────────
    {
        pid_t zone = spawnZone(zonePath, plainSo);
        bX = 700.0f; keepOn = true;
        std::thread keep(keepReporting);
        for (int i = 0; i < 80 && g_active.load() != 3; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
        drain(a);
        Heard h; listen(a, 900, h);
        std::printf("    no perception rule: A was sent %zu entities\n", h.entities.size());
        check(h.entities.count(kB) == 1 && h.entities.count(kC) == 1,
              "4 · without a perception rule A IS sent B and C (the zone was not just silent)");
        check(h.soundPackets == 0, "4 · and no sound points (they only exist with a rule)");
        check(h.bBehindWall, "4 · and B IS seen from behind the wall here — so the leak detector in (2) is not blind");
        keepOn = false; keep.join();
        stop(zone);
    }

    g_done = true;
    head.join();
    std::printf("\n== perception_e2e: %d OK · %d FAILED ==\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
