// ─────────────────────────────────────────────────────────────────────────────────────────────────
// zone_clock_e2e — the world clock reaches the RULES MODULE that simulates a zone.
//
// A real head, a real zone running `stub_rules_clock` (its `step` writes the `WorldQuery::worldTimeMs`
// it was handed into the entity's payload) and, later, a real `world_node`. A player walks into the
// zone; a read-only observer reads the zone's broadcast and decodes what the module was told.
//
//   A. with NO world node the module is told the time is NOT valid, and decides nothing with it (no
//      stamp ever appears) — a wrong world time is worse than none.
//   B. the world node appears: the zone picks it up BY ITSELF, without a restart, and the stamps the
//      module writes are the node's world time (the world starts at 7·10^12 ms, so neither the zone's
//      wall clock nor its uptime could pass for it).
//   C. and the module was handed world_node's DESCRIPTION — seed, weather time scale, planet radius —
//      which the zone had no other way to know (it never had a planet of its own before).
// ─────────────────────────────────────────────────────────────────────────────────────────────────
#include "include/dgs/network.h"
#include "include/dgs/packet.h"
#include "include/dgs/world_clock.h"

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <utility>
#include <vector>

static int g_pass = 0, g_fail = 0;
static void check(bool ok, const char* msg)
{
    if (ok) { ++g_pass; std::printf("  [ok]   %s\n", msg); }
    else    { ++g_fail; std::printf("  [FAIL] %s\n", msg); }
    std::fflush(stdout);
}

static const int     kHead   = 24424;   // fixed in the head (RUN_SERIAL)
static const int     kWorld  = 21951;
static const int     kZone   = 21953;
static const int64_t kStart  = 7000000000000LL;
static const char*   kToken  = "zone-clock-e2e";
static const uint32_t kUuid  = 4711;

static pid_t spawn(const char* bin, const std::vector<std::pair<const char*, std::string>>& env)
{
    std::fflush(stdout);
    const pid_t p = fork();
    if (p != 0) return p;
    if (!std::getenv("ZCLOCK_VERBOSE")) std::freopen("/dev/null", "w", stdout);
    for (const auto& kv : env) setenv(kv.first, kv.second.c_str(), 1);
    char tmpl[] = "/tmp/dgs_zclock_XXXXXX";
    if (const char* d = mkdtemp(tmpl)) { if (chdir(d) != 0) {} }
    execl(bin, bin, (char*)nullptr);
    _exit(127);
}

static void sendPlayer(DGS::UDPSocket& u)
{
    DGS::EntityTransfer e{};
    e.uuid = kUuid; e.type = DGS::ENT_PLAYER;
    e.chunkX = 5; e.chunkY = 5; e.chunkZ = 5;
    e.pos[0] = 10.0f; e.pos[1] = 0.0f; e.pos[2] = 10.0f;
    e.stats.speed[0] = 10.0f;
    DGS::Packet p; p.pack(e);
    u.send("127.0.0.1", kZone, p.getRawData(), p.getSize());
}

/// For `ms`, keeps the player walking in and the observer subscribed; collects every world-time stamp
/// the module wrote, paired with an independent reading of the world time at that moment.
struct Stamp { int64_t worldMs; uint32_t seed; double weatherScale; double radius; };
static std::vector<Stamp> g_lastStamps;

static std::vector<std::pair<int64_t, int64_t>> watch(int ms, DGS::WorldClock* ref)
{
    DGS::UDPSocket player, obs;
    { timeval tv{}; tv.tv_usec = 20000; setsockopt(obs.getSocketFD(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)); }
    std::vector<std::pair<int64_t, int64_t>> stamps;
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    auto lastHello = std::chrono::steady_clock::now() - std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < until)
    {
        sendPlayer(player);
        if (std::chrono::steady_clock::now() - lastHello > std::chrono::seconds(1))
        {
            DGS::Packet h; h.pack(DGS::PKT_OBSERVE); h.writeString(kToken);
            obs.send("127.0.0.1", kZone, h.getRawData(), h.getSize());
            lastHello = std::chrono::steady_clock::now();
        }
        uint8_t buf[8192]; std::string from; int port = 0;
        int n;
        while ((n = obs.receive(buf, sizeof(buf), from, port)) > 0)
        {
            DGS::Packet p; p.setBuffer(buf, (size_t)n);
            DGS::EntityTransfer e{};
            if (!p.tryUnpackEntityTransfer(e) || e.uuid != kUuid || e.dataSize != 28) continue;
            Stamp st{};
            std::memcpy(&st.worldMs, e.data, 8);      std::memcpy(&st.seed, e.data + 8, 4);
            std::memcpy(&st.weatherScale, e.data + 12, 8); std::memcpy(&st.radius, e.data + 20, 8);
            g_lastStamps.push_back(st);
            const int64_t stamp = st.worldMs;
            stamps.push_back({stamp, ref ? ref->nowWorldMs() : 0});
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
    }
    return stamps;
}

int main(int argc, char** argv)
{
    signal(SIGPIPE, SIG_IGN);
    if (argc < 5) { std::fprintf(stderr, "usage: %s head zone world stub_rules_clock.so\n", argv[0]); return 2; }
    char b[4][PATH_MAX];
    const char* head  = realpath(argv[1], b[0]);
    const char* zone  = realpath(argv[2], b[1]);
    const char* world = realpath(argv[3], b[2]);
    const char* so    = realpath(argv[4], b[3]);
    if (!head || !zone || !world || !so) { std::fprintf(stderr, "missing binary\n"); return 2; }

    const pid_t pHead = spawn(head, {});
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    const pid_t pZone = spawn(zone, {
        {"HEAD_SERVER_HOST", "127.0.0.1"}, {"HEAD_SERVER_PORT", std::to_string(kHead)},
        {"ZONE_UDP_PORT", std::to_string(kZone)}, {"GAME_MODULE_SO", so}, {"DGS_OBSERVE_TOKEN", kToken},
        {"WORLD_HOST", "127.0.0.1"}, {"WORLD_PORT", std::to_string(kWorld)}, {"WORLD_SYNC_MS", "1000"},
        {"VALIDATOR_HOST", "127.0.0.1"}, {"VALIDATOR_TCP_PORT", "21955"},
        {"SOCIAL_HOST", "127.0.0.1"}, {"SOCIAL_TCP_PORT", "21956"},
        {"PERSISTENCE_HOST", "127.0.0.1"}, {"PERSISTENCE_PORT", "21957"},
        {"ZONE_RESTORE", "0"}, {"ZONE_PERSIST_MS", "0"}, {"ENTITY_LEASE_MS", "60000"},
        {"CHUNK_X_MIN", "0"}, {"CHUNK_X_MAX", "10"}, {"CHUNK_Y_MIN", "0"}, {"CHUNK_Y_MAX", "10"},
        {"CHUNK_Z_MIN", "0"}, {"CHUNK_Z_MAX", "10"}});
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));

    // ── A. no world node ────────────────────────────────────────────────────────────────────────
    {
        // Positive control first: the player IS in the broadcast (otherwise "no stamp" means nothing).
        DGS::UDPSocket player, obs;
        { timeval tv{}; tv.tv_usec = 50000; setsockopt(obs.getSocketFD(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)); }
        bool seen = false;
        for (int i = 0; i < 40 && !seen; ++i)
        {
            sendPlayer(player);
            DGS::Packet h; h.pack(DGS::PKT_OBSERVE); h.writeString(kToken);
            obs.send("127.0.0.1", kZone, h.getRawData(), h.getSize());
            uint8_t buf[8192]; std::string from; int port = 0; int n;
            while ((n = obs.receive(buf, sizeof(buf), from, port)) > 0)
            {
                DGS::Packet p; p.setBuffer(buf, (size_t)n);
                DGS::EntityTransfer e{};
                if (p.tryUnpackEntityTransfer(e) && e.uuid == kUuid) seen = true;
            }
        }
        check(seen, "control: the player is in the zone's broadcast");
        const auto stamps = watch(1500, nullptr);
        std::printf("    stamps with no world node: %zu\n", stamps.size());
        check(stamps.empty(), "A · with NO world node the module is told the time is invalid (no stamp)");
    }

    // ── B. the world node appears ───────────────────────────────────────────────────────────────
    char tmpl[] = "/tmp/dgs_zclock_state_XXXXXX";
    const char* dir = mkdtemp(tmpl);
    const pid_t pWorld = spawn(world, {
        {"WORLD_TCP_PORT", std::to_string(kWorld)}, {"WORLD_START_MS", std::to_string(kStart)},
        {"WORLD_SEED", "424242"}, {"WORLD_PLANET_RADIUS", "6371000"}, {"WEATHER_TIME_SCALE", "48"},
        {"WORLD_STATE_FILE", std::string(dir ? dir : "/tmp") + "/world_clock.state"}});
    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    DGS::WorldClockFollower refFollow;          // an independent reference, in this process
    setenv("WORLD_SYNC_MS", "500", 1);
    refFollow.start("127.0.0.1", kWorld, "ref");
    for (int i = 0; i < 100 && !refFollow.snapshot().valid(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    DGS::WorldClock ref = refFollow.snapshot();

    // The zone retries the world node with backoff (≤ 4 s by now); give it the time to find it.
    auto stamps = watch(6000, &ref);
    std::printf("    stamps once the world node is up: %zu\n", stamps.size());
    check(!stamps.empty(), "B · the zone found the world node BY ITSELF (no restart) and the module got a valid time");
    if (!stamps.empty())
    {
        const auto& last = stamps.back();
        const long long lag = (long long)(last.second - last.first);
        std::printf("    last stamp %lld, reference at receipt %lld (module stamped %lld ms earlier)\n",
                    (long long)last.first, (long long)last.second, lag);
        // The stamp is taken at the step (every 100 ms) and broadcast on the next tick: ≤ ~250 ms old.
        check(last.first >= kStart && lag >= -20 && lag <= 400,
              "B · and it IS the world node's time (start 7·10^12 ms, not the zone's own clock)");
    }

    if (!g_lastStamps.empty())
    {
        const Stamp& st = g_lastStamps.back();
        std::printf("    module was told: seed %u, weather x%.1f, radius %.0f m\n", st.seed, st.weatherScale, st.radius);
        check(st.seed == 424242 && st.weatherScale == 48.0 && st.radius == 6371000.0,
              "C · the module got world_node's DESCRIPTION (seed, weather scale, planet)");
    }
    else check(false, "C · the module got world_node's DESCRIPTION");

    refFollow.stop();
    for (pid_t p : {pWorld, pZone, pHead}) { kill(p, SIGTERM); waitpid(p, nullptr, 0); }
    std::printf("\n== zone_clock_e2e: %d OK · %d FAILED ==\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
