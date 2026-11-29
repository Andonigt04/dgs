// ─────────────────────────────────────────────────────────────────────────────────────────────────
// observer_e2e — `DGS::Observer` (include/dgs/observer.h), THREADS AND ALL, against a real zone_node.
//
// viewer_e2e drives the decoding (`ObserverState`) by hand. This drives what the engine's
// --debug-client actually uses: the class that asks the head for the zone list, subscribes to every
// zone with the token, measures the RTT and rolls the feed rate — so its two threads are the subject.
//
//   A. With the right token: the zone from the head's list shows up ACKED, the player that is moving
//      shows up as a REAL entity inside it, at the right GLOBAL position (double metres), with an RTT
//      and a feed rate.
//   B. Counter-proof — the wrong token: the zone shows up REJECTED and NOTHING moves. Without it, (A)
//      would also pass on a zone that fed anybody.
//   C. The zone dies: its entities EXPIRE from the snapshot (UDP has no goodbye).
// ─────────────────────────────────────────────────────────────────────────────────────────────────
#include "include/dgs/observer.h"

#include <sys/wait.h>
#include <limits.h>
#include <signal.h>
#include <unistd.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <thread>

static int g_pass = 0, g_fail = 0;
static void check(bool ok, const char* msg)
{
    if (ok) { ++g_pass; std::printf("  [ok]   %s\n", msg); }
    else    { ++g_fail; std::printf("  [FAIL] %s\n", msg); }
    std::fflush(stdout);
}

static const int   kHeadPort = 21761;
static const int   kZoneUdp  = 21762;
static const char* kToken    = "observer-e2e-token";
static const uint32_t kPlayer = 8101;
static std::atomic<bool> g_done{false};

/// The zone gets its Command; the observer gets the zone list. Told apart by the first frame.
static void fakeHead(std::atomic<bool>& ready)
{
    DGS::TCPSocket s;
    // Player-facing: the observer (like a game client) presents no certificate under TLS; the zone
    // presents one and verifies this server, which a server-auth listener also satisfies.
    s.setPlayerFacing(true);
    if (!s.listen(kHeadPort)) { ready = true; return; }
    { timeval ta{}; ta.tv_usec = 200000; setsockopt(s.getSocketFD(), SOL_SOCKET, SO_RCVTIMEO, &ta, sizeof(ta)); }
    ready = true;
    std::vector<std::thread> peers;
    while (!g_done) {
        const int fd = s.accept();
        if (fd < 0) continue;
        peers.emplace_back([&s, fd] {
            timeval tv{}; tv.tv_usec = 200000;
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            bool zone = false, decided = false;
            uint8_t buf[8192];
            while (!g_done) {
                const int n = s.receive(fd, buf, sizeof(buf));
                if (n == 0) break;
                if (n < 0) continue;
                DGS::Packet r; r.setBuffer(buf, n);
                if (!decided) {
                    decided = true;
                    zone = r.getType() != DGS::PKT_ZONE_LIST;
                    if (zone) {
                        DGS::Command cmd{};
                        cmd.chunkSizeX = cmd.chunkSizeY = cmd.chunkSizeZ = 1000.0f;
                        cmd.port = kZoneUdp;
                        std::snprintf(cmd.addr, sizeof(cmd.addr), "127.0.0.1");
                        DGS::Packet p; p.pack(cmd);
                        s.send(fd, p.getRawData(), p.getSize());
                    }
                }
                if (!zone && r.getType() == DGS::PKT_ZONE_LIST) {
                    DGS::ZoneListResponse z{};
                    z.count = 1;
                    z.zones[0].chunkXMin = 0; z.zones[0].chunkXMax = 100;
                    z.zones[0].chunkYMin = 0; z.zones[0].chunkYMax = 100;
                    z.zones[0].chunkZMin = 0; z.zones[0].chunkZMax = 100;
                    std::snprintf(z.zones[0].addr, sizeof(z.zones[0].addr), "127.0.0.1");
                    z.zones[0].port = kZoneUdp;
                    DGS::Packet p; p.pack(z);
                    s.send(fd, p.getRawData(), p.getSize());
                }
            }
            s.closeClient(fd);
        });
    }
    for (auto& t : peers) t.join();
}

static pid_t spawnZone(const char* path)
{
    std::fflush(stdout);
    const pid_t p = fork();
    if (p != 0) return p;
    if (!std::getenv("OBSERVER_E2E_VERBOSE")) std::freopen("/dev/null", "w", stdout);
    setenv("ZONE_UDP_PORT", std::to_string(kZoneUdp).c_str(), 1);
    setenv("HEAD_SERVER_HOST", "127.0.0.1", 1); setenv("HEAD_SERVER_PORT", std::to_string(kHeadPort).c_str(), 1);
    setenv("VALIDATOR_HOST", "127.0.0.1", 1); setenv("VALIDATOR_TCP_PORT", "21768", 1);
    setenv("SOCIAL_HOST", "127.0.0.1", 1); setenv("SOCIAL_TCP_PORT", "21769", 1);
    setenv("PERSISTENCE_HOST", "127.0.0.1", 1); setenv("PERSISTENCE_PORT", "21767", 1);
    setenv("CHUNK_X_MIN", "0", 1); setenv("CHUNK_X_MAX", "100", 1);
    setenv("CHUNK_Y_MIN", "0", 1); setenv("CHUNK_Y_MAX", "100", 1);
    setenv("CHUNK_Z_MIN", "0", 1); setenv("CHUNK_Z_MAX", "100", 1);
    setenv("CHUNK_SIZE_X", "1000.0", 1); setenv("CHUNK_SIZE_Y", "1000.0", 1); setenv("CHUNK_SIZE_Z", "1000.0", 1);
    setenv("ENTITY_LEASE_MS", "60000", 1);
    setenv("ZONE_PERSIST_MS", "0", 1);
    setenv("GAME_MODULE_SO", "", 1);
    setenv("DGS_OBSERVE_TOKEN", kToken, 1);
    unsetenv("DGS_UDP_KEY");
    char tmpl[] = "/tmp/dgs_observer_XXXXXX";
    if (const char* d = mkdtemp(tmpl)) { if (chdir(d) != 0) {} }
    execl(path, path, (char*)nullptr);
    _exit(127);
}

int main(int argc, char** argv)
{
    signal(SIGPIPE, SIG_IGN);
    char abs[PATH_MAX];
    const char* zonePath = realpath(argc > 1 ? argv[1] : "./build/zone_node", abs);
    if (!zonePath) { std::printf("zone_node not found\n"); return 2; }

    std::atomic<bool> ready{false};
    std::thread head(fakeHead, std::ref(ready));
    while (!ready) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const pid_t zone = spawnZone(zonePath);

    DGS::UDPSocket player; player.bind(0);
    std::atomic<bool> moving{true};
    std::thread move([&] {
        while (!g_done) {
            if (moving) {
                DGS::EntityTransfer e{};
                e.uuid = kPlayer; e.type = DGS::ENT_PLAYER;
                e.chunkX = 50; e.chunkY = 50; e.chunkZ = 50;
                e.pos[0] = 250.0f; e.pos[1] = 10.0f; e.pos[2] = 750.0f;
                DGS::Packet p; p.pack(e);
                player.send("127.0.0.1", kZoneUdp, p.getRawData(), p.getSize());
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    });

    auto waitFor = [](DGS::Observer& o, auto pred, int ms) {
        DGS::Observer::Snapshot s;
        for (int i = 0; i < ms / 100; ++i) { s = o.snapshot(); if (pred(s)) break; std::this_thread::sleep_for(std::chrono::milliseconds(100)); }
        return s;
    };

    // ── A ──
    {
        DGS::Observer o(1000.0f);
        o.start("127.0.0.1", kHeadPort, kToken);
        auto s = waitFor(o, [](const DGS::Observer::Snapshot& s) {
            return !s.entities.empty() && s.feedDatagramsPerS > 0 && s.rttLastMs >= 0; }, 8000);
        std::printf("    zones=%zu entities=%zu rtt=%d ms feed=%lld dat/s\n",
                    s.zones.size(), s.entities.size(), s.rttLastMs, s.feedDatagramsPerS);
        check(s.headUp && s.zones.size() == 1, "A · the zone list comes from the head");
        check(!s.zones.empty() && s.zones[0].acked && !s.zones[0].rejected, "A · the zone ACKs the subscription");
        bool found = false;
        for (size_t i = 0; i < s.entities.size(); ++i) {
            const auto& e = s.entities[i];
            if (e.uuid != kPlayer) continue;
            found = true;
            check(!e.ghost && s.zoneOf[i] == 0, "A · the player is a REAL entity inside the zone's box");
            check(e.gx == 50250.0 && e.gy == 50010.0 && e.gz == 50750.0, "A · at its GLOBAL position in metres (double)");
        }
        check(found, "A · the moving player is in the snapshot");
        check(s.rttLastMs >= 0 && s.feedDatagramsPerS > 0, "A · RTT measured and feed rate rolled");
        check(!s.zones.empty() && s.zones[0].entities == 1, "A · the zone counts its one real entity");

        o.stop();
    }

    // ── B · wrong token ──
    {
        DGS::Observer o(1000.0f);
        o.start("127.0.0.1", kHeadPort, "not-the-token");
        auto s = waitFor(o, [](const DGS::Observer::Snapshot& s) { return !s.zones.empty() && s.zones[0].rejected; }, 8000);
        std::this_thread::sleep_for(std::chrono::milliseconds(800));
        s = o.snapshot();
        check(!s.zones.empty() && s.zones[0].rejected && !s.zones[0].acked, "B · with the wrong token the zone REFUSES");
        check(s.entities.empty(), "B · ...and nothing is fed (the zone does not feed anybody)");
        o.stop();
    }

    // ── C · expiry: the zone dies, so nothing is broadcast any more ──
    {
        DGS::Observer o(1000.0f);
        o.start("127.0.0.1", kHeadPort, kToken);
        auto s = waitFor(o, [](const DGS::Observer::Snapshot& s) { return !s.entities.empty(); }, 8000);
        check(!s.entities.empty(), "C · (the player is there before the zone dies)");
        kill(zone, SIGTERM); waitpid(zone, nullptr, 0);
        auto gone = waitFor(o, [](const DGS::Observer::Snapshot& s) { return s.entities.empty(); }, 6000);
        check(gone.entities.empty(), "C · when the zone dies its entities EXPIRE (UDP has no goodbye)");
        o.stop();
    }

    g_done = true;
    move.join();
    head.join();
    std::printf("\n== observer_e2e: %d OK · %d FAILED ==\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
