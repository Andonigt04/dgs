// ─────────────────────────────────────────────────────────────────────────────────────────────────
// world_clock_e2e — one time for the whole world, from a real `world_node`.
//
//   A. two independent clients agree on the world time, and it is the time the configuration says
//      (WORLD_START_MS at WORLD_ORIGIN_UTC_MS) — not merely "two clocks that agree with each other".
//   B. it advances at the configured rate (1 world s per real s).
//   C. an AUTHENTICATED node changes the rate (×60): no jump at the change, ×60 afterwards, and an
//      already-connected client is told without asking (pushed segment).
//   D. an UNAUTHENTICATED peer cannot change it (the counter-proof of C: otherwise "the rate changed"
//      would also pass on a node that lets anybody set it).
//   E. RESTART: the node comes back with the same world time and the same rate. The world starts at
//      10^12 ms on purpose: a node that restarted from 0, or from the configured origin instead of the
//      saved segment, is off by hours, not milliseconds.
//   F. a malformed request does not take it down, and it still answers.
// ─────────────────────────────────────────────────────────────────────────────────────────────────
#include "include/dgs/auth.h"
#include "include/dgs/network.h"
#include "include/dgs/packet.h"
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

static const int     kPort   = 21931;
static const int64_t kStart  = 1000000000000LL;   // 10^12 ms ≈ 31.7 years of world time
static const char*   kSecret = "world-clock-e2e-secret";
static std::string   g_state;

static pid_t spawnWorld(const char* bin, int64_t originUtc)
{
    std::fflush(stdout);
    const pid_t p = fork();
    if (p != 0) return p;
    if (!std::getenv("WORLD_VERBOSE")) std::freopen("/dev/null", "w", stdout);
    setenv("WORLD_TCP_PORT", std::to_string(kPort).c_str(), 1);
    setenv("WORLD_ORIGIN_UTC_MS", std::to_string(originUtc).c_str(), 1);
    setenv("WORLD_START_MS", std::to_string(kStart).c_str(), 1);
    setenv("WORLD_RATE", "1", 1);
    setenv("WORLD_STATE_FILE", g_state.c_str(), 1);
    execl(bin, bin, (char*)nullptr);
    _exit(127);
}

static bool waitUp()
{
    for (int i = 0; i < 100; ++i)
    {
        DGS::TCPSocket c;
        if (c.connect("127.0.0.1", kPort, 200)) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
    return false;
}

/// Reads one PKT_WORLD_TIME (solicited or pushed) into the clock. @return false on timeout.
static bool readOne(DGS::TCPSocket& c, DGS::WorldClock& clk, int ms)
{
    timeval tv{}; tv.tv_sec = ms / 1000; tv.tv_usec = (ms % 1000) * 1000;
    setsockopt(c.getSocketFD(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    for (;;)   // the node sends its PKT_WORLD_INFO first on every connection: skip it
    {
        uint8_t buf[256];
        const int n = c.receive(c.getSocketFD(), buf, sizeof(buf));
        const uint64_t now = DGS::monoNowNs();
        if (n <= 0) return false;
        DGS::Packet p; p.setBuffer(buf, (size_t)n);
        if (p.getType() == DGS::PKT_WORLD_INFO) continue;
        DGS::WorldTime t;
        if (!DGS::unpackWorldTime(p, t)) return false;
        clk.onReply(t, now);
        return true;
    }
}

static bool sync(DGS::TCPSocket& c, DGS::WorldClock& clk, int samples = 5)
{
    bool any = false;
    for (int i = 0; i < samples; ++i)
    {
        DGS::Packet q; DGS::packWorldTimeReq(q, (uint32_t)i + 1, DGS::monoNowNs());
        if (!c.send(c.getSocketFD(), q.getRawData(), q.getSize())) return false;
        any |= readOne(c, clk, 1000);
    }
    return any;
}

static bool connectTo(DGS::TCPSocket& c) { return c.connect("127.0.0.1", kPort, 1000); }

int main(int argc, char** argv)
{
    signal(SIGPIPE, SIG_IGN);
    char path[PATH_MAX];
    const char* bin = realpath(argc > 1 ? argv[1] : "./build/world_node", path);
    if (!bin) { std::fprintf(stderr, "world_node not found\n"); return 2; }
    char tmpl[] = "/tmp/dgs_world_XXXXXX";
    const char* dir = mkdtemp(tmpl);
    g_state = std::string(dir ? dir : "/tmp") + "/world_clock.state";
    setenv("DGS_CLUSTER_SECRET", kSecret, 1);   // the node and this test's "node" connections

    const int64_t origin = DGS::utcNowMs();
    pid_t node = spawnWorld(bin, origin);
    check(waitUp(), "world_node starts and listens");

    // ── A. two clients, one time — and the CONFIGURED time ────────────────────────────────────
    DGS::TCPSocket a, b;
    DGS::WorldClock ca, cb;
    check(connectTo(a) && connectTo(b) && sync(a, ca) && sync(b, cb), "A · two clients sync");
    const int64_t ta = ca.nowWorldMs(), tb = cb.nowWorldMs();
    const int64_t expect = kStart + (DGS::utcNowMs() - origin);
    std::printf("    A=%lld  B=%lld  expected=%lld  (|A-B| %lld ms, |A-exp| %lld ms, bound %.2f ms)\n",
                (long long)ta, (long long)tb, (long long)expect, (long long)std::llabs(ta - tb),
                (long long)std::llabs(ta - expect), ca.errorBoundMs());
    check(std::llabs(ta - tb) <= 5, "A · the two clients agree within 5 ms");
    check(std::llabs(ta - expect) <= 20, "A · and it IS the configured world time (start + elapsed)");

    // ── B. rate 1 ───────────────────────────────────────────────────────────────────────────
    {
        const int64_t w0 = ca.nowWorldMs();
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        DGS::WorldClock fresh; sync(a, fresh);
        const int64_t adv = fresh.nowWorldMs() - w0;
        std::printf("    400 ms real -> %lld ms world\n", (long long)adv);
        check(std::llabs(adv - 400) <= 20, "B · it advances at rate 1");
    }

    // ── D first (so C's change is the only one): an unauthenticated SET is refused ────────────
    {
        DGS::TCPSocket stranger;
        connectTo(stranger);                      // no sendAuth: not a node
        DGS::Packet s; DGS::packWorldTimeSet(s, 0, 1000.0);
        stranger.send(stranger.getSocketFD(), s.getRawData(), s.getSize());
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        DGS::WorldClock fresh; sync(a, fresh);
        std::printf("    after an unauthenticated SET(world=0, rate=1000): rate %.1f, segment %llu\n",
                    fresh.rate(), (unsigned long long)fresh.segment());
        check(fresh.rate() == 1.0 && fresh.segment() == 1 && fresh.nowWorldMs() > kStart,
              "D · a peer WITHOUT the cluster secret cannot change the world's time");
    }

    // ── C. an authenticated node sets rate ×60; the change is pushed ─────────────────────────
    int64_t beforeSet = 0;
    {
        DGS::TCPSocket admin;
        connectTo(admin);
        DGS::sendAuth(admin);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        DGS::WorldClock pre; sync(a, pre);
        beforeSet = pre.nowWorldMs();
        DGS::Packet s; DGS::packWorldTimeSet(s, -1, 60.0);   // keep the time, change the rate
        admin.send(admin.getSocketFD(), s.getRawData(), s.getSize());

        // `b` asks nothing: the new segment must come to it.
        const bool pushed = readOne(b, cb, 1000) && cb.segment() == 2 && cb.rate() == 60.0;
        check(pushed, "C · a connected client is TOLD about the new rate without asking");

        DGS::WorldClock post; sync(a, post);
        const int64_t jump = post.nowWorldMs() - beforeSet;   // a few ms real × 60
        std::printf("    across the change: %lld ms of world time (a few real ms at ×60)\n", (long long)jump);
        check(jump >= 0 && jump < 60 * 200, "C · no jump at the change (-1 keeps the current time)");

        const int64_t w0 = post.nowWorldMs();
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        DGS::WorldClock later; sync(a, later);
        const double ratio = (double)(later.nowWorldMs() - w0) / 300.0;
        std::printf("    300 ms real -> %.1f× world\n", ratio);
        check(std::fabs(ratio - 60.0) < 3.0, "C · and it then runs at ×60");
    }

    // ── E. restart: same world, same rate ────────────────────────────────────────────────────
    {
        DGS::WorldClock last; sync(a, last);
        kill(node, SIGTERM); waitpid(node, nullptr, 0);
        const uint64_t downAt = DGS::monoNowNs();
        // The same configuration as the first start: the SAVED segment must win over it.
        node = spawnWorld(bin, origin);
        check(waitUp(), "E · world_node comes back");
        DGS::TCPSocket c; DGS::WorldClock after;
        connectTo(c); sync(c, after);
        const int64_t predicted = last.nowWorldMs(DGS::monoNowNs());   // extrapolated through the outage
        const double downS = (double)(DGS::monoNowNs() - downAt) / 1e9;
        std::printf("    after restart (%.2f s down): world %lld, predicted %lld (diff %lld ms), rate %.1f\n",
                    downS, (long long)after.nowWorldMs(), (long long)predicted,
                    (long long)(after.nowWorldMs() - predicted), after.rate());
        check(after.rate() == 60.0, "E · the rate survives the restart");
        check(std::llabs(after.nowWorldMs() - predicted) <= 60 * 30,
              "E · the world time CONTINUES (no reset to the configured origin or to 0)");
    }

    // ── F. malformed requests ────────────────────────────────────────────────────────────────
    {
        for (int t : {DGS::PKT_WORLD_TIME_REQ, DGS::PKT_WORLD_TIME_SET, DGS::PKT_WORLD_TIME})
        {
            DGS::TCPSocket c; connectTo(c);
            const uint8_t one = (uint8_t)t;
            c.send(c.getSocketFD(), &one, 1);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        int st = 0;
        const bool alive = waitpid(node, &st, WNOHANG) == 0;
        DGS::TCPSocket c; DGS::WorldClock k;
        check(alive && connectTo(c) && sync(c, k, 1), "F · truncated packets do not take it down; it still answers");
    }

    kill(node, SIGTERM); waitpid(node, nullptr, 0);
    std::printf("\n== world_clock_e2e: %d OK · %d FAILED ==\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
