// ─────────────────────────────────────────────────────────────────────────────────────────────────
// dns_deadline_test — `TCPSocket::connect(host, port, timeoutMs)` is bounded INCLUDING name resolution.
//
// The bug: the TCP connect had a deadline and the `getaddrinfo` before it did not. A zone resolves
// validador/social/persistence inside its tick, and on a machine where that took 8 s the zone did not
// tick once in 8 s. Real DNS is not reproducible (fast in CI, slow here), so this test INTERPOSES
// `getaddrinfo`: a name ending in ".slow" takes 2 s, then resolves to the loopback.
//
//   A. connect("node.slow", port, 300) returns false in well under the 2 s — the deadline holds.
//   B. Counter-proof: connect("node.slow", port, 0) (unbounded) DOES block ~2 s and connects — so (A)
//      was not passing because the slow name simply failed fast.
//   C. Once the background lookup finished, connect("other.slow", 300) — first attempt fails in time —
//      and a later attempt succeeds immediately from the cache.
//   D. A numeric address never waits on the resolver (the slow path is not even called).
// ─────────────────────────────────────────────────────────────────────────────────────────────────
#include "include/dgs/network.h"

#include <dlfcn.h>
#include <netdb.h>
#include <signal.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <thread>

static std::atomic<int> g_slowCalls{0};

// Interposes libc's getaddrinfo for this executable (network.cpp is linked in, so its calls land here).
extern "C" int getaddrinfo(const char* node, const char* service, const struct addrinfo* hints, struct addrinfo** res)
{
    using Fn = int (*)(const char*, const char*, const struct addrinfo*, struct addrinfo**);
    static Fn real = (Fn)dlsym(RTLD_NEXT, "getaddrinfo");
    if (node) {
        const size_t n = std::strlen(node);
        if (n > 5 && std::strcmp(node + n - 5, ".slow") == 0) {
            if (hints && (hints->ai_flags & AI_NUMERICHOST)) return EAI_NONAME;   // not a literal
            ++g_slowCalls;
            std::this_thread::sleep_for(std::chrono::seconds(2));
            return real("127.0.0.1", service, hints, res);
        }
    }
    return real(node, service, hints, res);
}

static int g_pass = 0, g_fail = 0;
static void check(bool ok, const char* msg)
{
    if (ok) { ++g_pass; std::printf("  [ok]   %s\n", msg); }
    else    { ++g_fail; std::printf("  [FAIL] %s\n", msg); }
    std::fflush(stdout);
}

static double timed(const std::function<bool()>& f, bool& ok)
{
    const auto t0 = std::chrono::steady_clock::now();
    ok = f();
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

int main()
{
    signal(SIGPIPE, SIG_IGN);
    unsetenv("DGS_TLS_CERT"); unsetenv("DGS_TLS_KEY"); unsetenv("DGS_TLS_CA");
    const int port = 21771;
    DGS::TCPSocket server;
    if (!server.listen(port)) { std::printf("cannot listen\n"); return 2; }
    std::atomic<bool> done{false};
    std::thread acceptor([&] { while (!done) { const int fd = server.accept(); if (fd >= 0) server.closeClient(fd); } });

    bool ok = false;
    // ── A ──
    {
        DGS::TCPSocket c;
        const double s = timed([&] { return c.connect("node.slow", port, 300); }, ok);
        std::printf("    bounded connect to a slow name: %s in %.2f s\n", ok ? "ok" : "failed", s);
        check(!ok && s < 0.8, "A · connect(slow name, 300 ms) fails IN TIME instead of waiting for DNS");
    }
    // ── B ──
    {
        DGS::TCPSocket c;
        const double s = timed([&] { return c.connect("unbounded.slow", port, 0); }, ok);
        std::printf("    unbounded connect to a slow name: %s in %.2f s\n", ok ? "ok" : "failed", s);
        check(ok && s >= 1.9, "B · counter-proof: unbounded it blocks ~2 s and DOES connect (the name was slow, not bad)");
    }
    // ── C ──
    {
        DGS::TCPSocket c1;
        const double s1 = timed([&] { return c1.connect("other.slow", port, 300); }, ok);
        check(!ok && s1 < 0.8, "C · first bounded attempt at a new slow name fails in time");
        std::this_thread::sleep_for(std::chrono::milliseconds(2300));   // the background lookup finishes
        DGS::TCPSocket c2;
        const double s2 = timed([&] { return c2.connect("other.slow", port, 300); }, ok);
        std::printf("    after the lookup finished: %s in %.3f s\n", ok ? "ok" : "failed", s2);
        check(ok && s2 < 0.2, "C · a later attempt connects at once (the lookup kept going and was cached)");
    }
    // ── D ──
    {
        const int before = g_slowCalls.load();
        DGS::TCPSocket c;
        const double s = timed([&] { return c.connect("127.0.0.1", port, 300); }, ok);
        check(ok && s < 0.2 && g_slowCalls.load() == before, "D · a numeric address never waits on the resolver");
    }

    done = true;
    { DGS::TCPSocket poke; poke.connect("127.0.0.1", port, 300); }   // unblock accept()
    acceptor.join();
    std::printf("\n== dns_deadline_test: %d OK · %d FAILED ==\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
