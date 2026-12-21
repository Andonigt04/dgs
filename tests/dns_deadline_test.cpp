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
//
// Host specs with fallbacks (host.h, 21-12: "si algo pasa con dns tiene que tener opcion de fallback").
// A name ending in ".bad" does not exist; one ending in ".good" resolves at once to the loopback.
//   E. hostCandidates / publicName parse and build what the cluster announces.
//   F. TCP "x.bad,127.0.0.1" connects through the fallback, at once; "x.bad" alone does not.
//   G. UDP to a name (zones announced as zone-N.<domain>) arrives: the first send to a new name may
//      ride the fallback, later ones the cached name; "x.bad,127.0.0.1" arrives; "x.bad" alone is
//      refused (not sent to 0.0.0.0).
// ─────────────────────────────────────────────────────────────────────────────────────────────────
#include "include/dgs/network.h"
#include "include/dgs/host.h"
#include "include/dgs/os_socket.h"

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
        if (n > 4 && std::strcmp(node + n - 4, ".bad") == 0) return EAI_NONAME;
        if (n > 5 && std::strcmp(node + n - 5, ".good") == 0) {
            if (hints && (hints->ai_flags & AI_NUMERICHOST)) return EAI_NONAME;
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

    // ── E ──
    {
        const auto c = DGS::hostCandidates(" login.florem.net , 192.168.0.22,,");
        check(c.size() == 2 && c[0] == "login.florem.net" && c[1] == "192.168.0.22",
              "E · a host spec splits into its candidates, spaces and empty entries dropped");
        check(DGS::hostCandidates("127.0.0.1").size() == 1, "E · a plain address is a list of one (nothing changes)");
        check(DGS::publicName("zone-2", "florem.net", "10.0.0.7") == "zone-2.florem.net,10.0.0.7" &&
              DGS::publicName("zone-2", "", "10.0.0.7") == "10.0.0.7",
              "E · publicName: name + IP fallback with a domain, the IP alone without one");
    }
    // ── F ──
    {
        DGS::TCPSocket c;
        const double s = timed([&] { return c.connect("nothere.bad,127.0.0.1", port, 2000); }, ok);
        std::printf("    broken name with fallback: %s in %.3f s\n", ok ? "ok" : "failed", s);
        check(ok && s < 0.5, "F · TCP: a name DNS does not know falls back to the IP, at once");
        DGS::TCPSocket d;
        check(!d.connect("nothere.bad", port, 500), "F · counter-proof: the broken name alone does not connect");
    }
    // ── G ──
    {
        DGS::UDPSocket rx, tx;
        const int up = 21772;
        check(rx.bind(up), "G · UDP receiver bound");
        DGS::os::setTimeoutMs(rx.getSocketFD(), SO_RCVTIMEO, 20);   // a lost datagram must not hang the test
        auto arrives = [&](const std::string& to) {
            const uint8_t msg[4] = {1, 2, 3, 4};
            if (!tx.send(to, up, msg, sizeof msg)) return false;
            uint8_t buf[64]; std::string from; int fromPort = 0;
            for (int i = 0; i < 50; ++i) {
                if (rx.receive(buf, sizeof buf, from, fromPort) == 4) return true;
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            return false;
        };
        check(arrives("zone-1.good,127.0.0.1"), "G · UDP to name+fallback arrives (first send)");
        std::this_thread::sleep_for(std::chrono::milliseconds(50));   // the lookup lands in the cache
        check(arrives("zone-1.good"), "G · UDP to a NAME alone arrives (resolved from the cache, no wait)");
        check(arrives("zone-1.bad,127.0.0.1"), "G · UDP: a broken name falls back to the IP");
        const uint8_t m[1] = {0};
        check(!tx.send("zone-1.bad", up, m, 1), "G · UDP: a broken name alone is refused, not sent to 0.0.0.0");
    }

    done = true;
    { DGS::TCPSocket poke; poke.connect("127.0.0.1", port, 300); }   // unblock accept()
    acceptor.join();
    std::printf("\n== dns_deadline_test: %d OK · %d FAILED ==\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
