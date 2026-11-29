// ─────────────────────────────────────────────────────────────────────────────────────────────────
// client_clock_e2e — the GAME's world time (`DGS::Client::worldTimeSeconds`) follows `world_node`.
//
// The engine already feeds `Client::worldTimeSeconds()` into its planetary system (sun, moon, tides),
// so this is the number the game draws the world with. It used to be a one-shot anchor from the login
// that was never corrected and could not learn of a rate change. Against a real `world_node`:
//
//   A. before the node is reachable the client says it has NO world time (rather than inventing one);
//      once it is, it reports the node's time — within a few ms of an independent reference.
//   B. the node's rate changes (×60, set by an authenticated node): the client follows within a second,
//      WITHOUT being told to re-sync.
//   C. the node goes DOWN: the client keeps the world running at ×60 (no reset, no freeze).
//   D. the node comes BACK: the client re-synchronises on its own and agrees with it again.
// ─────────────────────────────────────────────────────────────────────────────────────────────────
#include "include/dgs/auth.h"
#include "include/dgs/client.h"
#include "include/dgs/network.h"
#include "include/dgs/world_clock.h"

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

static int g_pass = 0, g_fail = 0;
static void check(bool ok, const char* msg)
{
    if (ok) { ++g_pass; std::printf("  [ok]   %s\n", msg); }
    else    { ++g_fail; std::printf("  [FAIL] %s\n", msg); }
    std::fflush(stdout);
}

static const int     kPort  = 21941;   // node port (the admin's SET goes here)
static const int     kPlayerPort = 21942;   // player port (the client follows the clock here)
static const int64_t kStart = 5000000000LL;   // world ms at the origin (~58 days)
static std::string   g_state;

static pid_t spawnWorld(const char* bin, int64_t origin)
{
    std::fflush(stdout);
    const pid_t p = fork();
    if (p != 0) return p;
    if (!std::getenv("WORLD_VERBOSE")) std::freopen("/dev/null", "w", stdout);
    setenv("WORLD_TCP_PORT", std::to_string(kPort).c_str(), 1);
    setenv("WORLD_PLAYER_PORT", std::to_string(kPlayerPort).c_str(), 1);   // what the GAME follows
    setenv("WORLD_ORIGIN_UTC_MS", std::to_string(origin).c_str(), 1);
    setenv("WORLD_START_MS", std::to_string(kStart).c_str(), 1);
    setenv("WORLD_STATE_FILE", g_state.c_str(), 1);
    setenv("WORLD_SEED", "777", 1);
    setenv("WORLD_PLANET_RADIUS", "6371000", 1);
    setenv("WEATHER_TIME_SCALE", "24", 1);
    execl(bin, bin, (char*)nullptr);
    _exit(127);
}

/// An independent reading of the node's world time (seconds), straight off the wire.
static double reference()
{
    DGS::TCPSocket c;
    if (!c.connect("127.0.0.1", kPort, 1000)) return -1;
    timeval tv{}; tv.tv_sec = 1;
    setsockopt(c.getSocketFD(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    DGS::WorldClock k;
    for (int i = 0; i < 5; ++i)
    {
        DGS::Packet q; DGS::packWorldTimeReq(q, (uint32_t)i + 1, DGS::monoNowNs());
        c.send(c.getSocketFD(), q.getRawData(), q.getSize());
        uint8_t buf[256];
        int n = c.receive(c.getSocketFD(), buf, sizeof(buf));
        if (n > 0 && buf[0] == DGS::PKT_WORLD_INFO) n = c.receive(c.getSocketFD(), buf, sizeof(buf));
        const uint64_t now = DGS::monoNowNs();
        if (n <= 0) continue;
        DGS::Packet p; p.setBuffer(buf, (size_t)n);
        DGS::WorldTime t;
        if (DGS::unpackWorldTime(p, t)) k.onReply(t, now);
    }
    return k.valid() ? (double)k.nowWorldMs() / 1000.0 : -1;
}

static bool waitFor(const DGS::Client& c, bool synced, int ms)
{
    for (int t = 0; t < ms; t += 20)
    {
        if (c.worldClockSynced() == synced) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
}

int main(int argc, char** argv)
{
    signal(SIGPIPE, SIG_IGN);
    char path[PATH_MAX];
    const char* bin = realpath(argc > 1 ? argv[1] : "./build/world_node", path);
    if (!bin) { std::fprintf(stderr, "world_node not found\n"); return 2; }
    char tmpl[] = "/tmp/dgs_cclock_XXXXXX";
    const char* dir = mkdtemp(tmpl);
    g_state = std::string(dir ? dir : "/tmp") + "/world_clock.state";
    setenv("DGS_CLUSTER_SECRET", "client-clock-e2e", 1);
    setenv("WORLD_SYNC_MS", "500", 1);   // the drift re-sync period; pushes do not depend on it

    // ── A ──────────────────────────────────────────────────────────────────────────────────────
    DGS::Client client;
    client.startWorldClock("127.0.0.1", kPlayerPort);   // nobody there yet
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    check(!client.hasWorldTime(), "A · with no world node (and no login) the client has NO world time");

    const int64_t origin = DGS::utcNowMs();
    pid_t node = spawnWorld(bin, origin);
    check(waitFor(client, true, 5000), "A · it finds the world node by itself once it appears");
    const double ref = reference(), got = client.worldTimeSeconds();
    std::printf("    client %.3f s, reference %.3f s (diff %.1f ms)\n", got, ref, (got - ref) * 1000.0);
    check(ref > 0 && std::fabs(got - ref) < 0.010, "A · and reports the node's world time (within 10 ms)");
    {
        const DGS::WorldInfo wi = client.worldInfo();
        std::printf("    world description: seed %u, radius %.0f m, weather x%.0f (version %llu)\n",
                    wi.seed, wi.radius, wi.weatherTimeScale, (unsigned long long)wi.version);
        check(wi.version != 0 && wi.seed == 777 && wi.radius == 6371000.0 && wi.weatherTimeScale == 24.0,
              "A · and the world's DESCRIPTION the engine must feed its terrain/weather with");
    }

    // ── B ──────────────────────────────────────────────────────────────────────────────────────
    {
        DGS::TCPSocket admin;
        admin.connect("127.0.0.1", kPort, 1000);
        DGS::sendAuth(admin);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        DGS::Packet s; DGS::packWorldTimeSet(s, -1, 60.0);
        admin.send(admin.getSocketFD(), s.getRawData(), s.getSize());
        bool followed = false;
        for (int t = 0; t < 1000 && !followed; t += 20)
        {
            followed = client.worldRate() == 60.0;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        check(followed, "B · the client follows a rate change within a second, unasked");
        const double w0 = client.worldTimeSeconds();
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        const double adv = client.worldTimeSeconds() - w0;
        std::printf("    300 ms real -> %.2f s world\n", adv);
        check(std::fabs(adv - 18.0) < 1.0, "B · and its world then runs at ×60");
    }

    // ── C ──────────────────────────────────────────────────────────────────────────────────────
    {
        kill(node, SIGTERM); waitpid(node, nullptr, 0);
        const double w0 = client.worldTimeSeconds();
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        const double adv = client.worldTimeSeconds() - w0;
        std::printf("    world node DOWN: 500 ms real -> %.2f s world\n", adv);
        check(client.hasWorldTime() && std::fabs(adv - 30.0) < 1.5,
              "C · with the node down the client's world keeps running at ×60 (no reset, no freeze)");
    }

    // ── D ──────────────────────────────────────────────────────────────────────────────────────
    {
        node = spawnWorld(bin, origin);   // restores its saved segment (rate 60)
        bool agree = false;
        double got2 = 0, ref2 = 0;
        for (int t = 0; t < 8000 && !agree; t += 200)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            ref2 = reference(); got2 = client.worldTimeSeconds();
            agree = ref2 > 0 && std::fabs(got2 - ref2) < 0.6;   // ×60: 10 ms real = 0.6 s world
        }
        std::printf("    node back: client %.2f s, reference %.2f s\n", got2, ref2);
        check(agree, "D · when the node comes back the client re-synchronises on its own");
    }

    client.stopWorldClock();
    kill(node, SIGTERM); waitpid(node, nullptr, 0);
    std::printf("\n== client_clock_e2e: %d OK · %d FAILED ==\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
