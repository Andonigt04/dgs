// ─────────────────────────────────────────────────────────────────────────────────────────────────
// metrics_test — the /metrics exporter (metrics.h), and a real zone exposing its series.
//
//   A. The text format: every sample line parses as `name{labels} value`, const labels on every
//      series, histogram buckets CUMULATIVE and ending in +Inf, _count == the +Inf bucket.
//   B. The exporter answers /metrics, /healthz, and 404 for anything else.
//   C. ⚠️ A SLOW PEER COSTS THE SCRAPE ONE SECOND, NOT FOREVER: a connection that sends half a request
//      and holds the socket is cut after the deadline and a normal scrape behind it gets answered.
//      Counter-proof: that slow peer is NOT answered (it was cut, not served).
//   D. A request with no end (5 KB, no blank line) is closed without an answer.
//   E. A real zone_node with METRICS_PORT serves `node="zone"` series and its tick count GROWS
//      (the histogram is wired to the loop, not just declared).
// ─────────────────────────────────────────────────────────────────────────────────────────────────
#include "include/dgs/metrics.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <limits.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <vector>
#include <cstdio>
#include <cstdlib>
#include <regex>
#include <sstream>
#include <string>
#include <thread>

static int g_pass = 0, g_fail = 0;
static void check(bool ok, const char* msg)
{
    if (ok) { ++g_pass; std::printf("  [ok]   %s\n", msg); }
    else    { ++g_fail; std::printf("  [FAIL] %s\n", msg); }
    std::fflush(stdout);
}

static int dial(int port)
{
    const int s = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons((uint16_t)port);
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(s, (sockaddr*)&a, sizeof a) != 0) { close(s); return -1; }
    timeval tv{}; tv.tv_sec = 3;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    return s;
}
static std::string readAll(int s)
{
    std::string out; char b[4096];
    for (;;) { const ssize_t n = recv(s, b, sizeof b, 0); if (n <= 0) break; out.append(b, (size_t)n); }
    return out;
}
static std::string get(int port, const std::string& path)
{
    const int s = dial(port);
    if (s < 0) return "";
    const std::string req = "GET " + path + " HTTP/1.0\r\nHost: x\r\n\r\n";
    send(s, req.data(), req.size(), MSG_NOSIGNAL);
    std::string r = readAll(s);
    close(s);
    return r;
}
static std::string body(const std::string& r) { const size_t p = r.find("\r\n\r\n"); return p == std::string::npos ? "" : r.substr(p + 4); }

/// Every sample line must be `name{labels} value` or `name value`.
static bool wellFormed(const std::string& text, int& samples)
{
    static const std::regex line(R"(^[a-zA-Z_:][a-zA-Z0-9_:]*(\{[a-zA-Z_][a-zA-Z0-9_]*="[^"]*"(,[a-zA-Z_][a-zA-Z0-9_]*="[^"]*")*\})? [-+0-9.eEInfa]+$)");
    std::istringstream in(text);
    std::string l;
    samples = 0;
    while (std::getline(in, l)) {
        if (l.empty() || l[0] == '#') continue;
        if (!std::regex_match(l, line)) { std::printf("    bad line: %s\n", l.c_str()); return false; }
        ++samples;
    }
    return samples > 0;
}
static double sample(const std::string& text, const std::string& prefix)
{
    std::istringstream in(text); std::string l;
    while (std::getline(in, l)) if (l.rfind(prefix, 0) == 0) return std::atof(l.substr(l.rfind(' ') + 1).c_str());
    return -1;
}

int main(int argc, char** argv)
{
    signal(SIGPIPE, SIG_IGN);
    using namespace DGS::Metrics;
    Registry& r = Registry::get();
    r.setConstLabels("node=\"test\"");
    r.counter("t_events_total", "events").inc(3);
    r.gauge("t_level", "level").set(2.5);
    Histogram& h = r.histogram("t_ms", "ms", { 1, 10 });
    h.observe(0.5); h.observe(5); h.observe(50); h.observe(50);

    // ── A ──
    {
        const std::string t = r.render();
        int n = 0;
        check(wellFormed(t, n), "A · every sample line is valid Prometheus text");
        check(t.find("t_events_total{node=\"test\"} 3") != std::string::npos, "A · counter with the const label");
        check(t.find("t_level{node=\"test\"} 2.5") != std::string::npos, "A · gauge");
        check(t.find("t_ms_bucket{node=\"test\",le=\"1\"} 1") != std::string::npos &&
              t.find("t_ms_bucket{node=\"test\",le=\"10\"} 2") != std::string::npos &&
              t.find("t_ms_bucket{node=\"test\",le=\"+Inf\"} 4") != std::string::npos,
              "A · histogram buckets are CUMULATIVE (1, 2, 4) and end in +Inf");
        check(t.find("t_ms_count{node=\"test\"} 4") != std::string::npos &&
              t.find("t_ms_sum{node=\"test\"} 105.5") != std::string::npos, "A · _count == +Inf bucket, _sum exact");
        Counter& c = r.counter("t_events_total", "events");
        c.setTotal(2);
        check(c.value() == 3, "A · setTotal never goes BACKWARDS (a counter is monotonic)");
    }

    // ── B ──
    const int port = startExporter(21751, "127.0.0.1");
    check(port == 21751, "B · exporter listening");
    {
        const std::string m = get(port, "/metrics");
        check(m.rfind("HTTP/1.0 200", 0) == 0 && body(m).find("t_level") != std::string::npos, "B · GET /metrics → 200 with the series");
        check(get(port, "/healthz").rfind("HTTP/1.0 200", 0) == 0, "B · GET /healthz → 200");
        check(get(port, "/etc/passwd").rfind("HTTP/1.0 404", 0) == 0, "B · anything else → 404");
    }

    // ── C · slowloris ──
    {
        const int slow = dial(port);
        send(slow, "GET /met", 8, MSG_NOSIGNAL);     // half a request line, then silence
        const auto t0 = std::chrono::steady_clock::now();
        const std::string m = get(port, "/metrics");
        const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        std::printf("    scrape behind a slow peer took %.2f s\n", s);
        check(m.rfind("HTTP/1.0 200", 0) == 0, "C · a scrape queued behind a slow peer is still answered");
        check(s < 2.0, "C · ...within the 1 s deadline (+ slack), not blocked forever");
        const std::string slowGot = readAll(slow);
        check(slowGot.empty(), "C · and the slow peer was CUT, not answered (counter-proof)");
        close(slow);
    }

    // ── D · no end ──
    {
        const int s = dial(port);
        std::string junk(5000, 'A');
        send(s, junk.data(), junk.size(), MSG_NOSIGNAL);
        check(readAll(s).empty(), "D · a request with no end (5 KB) is closed without an answer");
        close(s);
        check(get(port, "/healthz").rfind("HTTP/1.0 200", 0) == 0, "D · and the exporter still serves afterwards");
    }

    // ── E · a real zone ──
    char abs[PATH_MAX];
    const char* zonePath = realpath(argc > 1 ? argv[1] : "./build/zone_node", abs);
    if (!zonePath) { check(false, "E · zone_node binary found"); }
    else {
        // A fake head: the zone waits for one at start-up (by design). It only has to accept.
        std::atomic<bool> headDone{false};
        std::thread head([&] {
            const int ls = socket(AF_INET, SOCK_STREAM, 0);
            int one = 1; setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
            sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(21754);
            inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
            bind(ls, (sockaddr*)&a, sizeof a); listen(ls, 4);
            std::vector<int> peers;
            while (!headDone) {
                pollfd p{ ls, POLLIN, 0 };
                if (poll(&p, 1, 100) > 0) { const int c = accept(ls, nullptr, nullptr); if (c >= 0) peers.push_back(c); }
                char junk[4096];
                for (int c : peers) while (recv(c, junk, sizeof junk, MSG_DONTWAIT) > 0) {}
            }
            for (int c : peers) close(c);
            close(ls);
        });
        std::fflush(stdout);
        const pid_t z = fork();
        if (z == 0) {
            if (!std::getenv("METRICS_TEST_VERBOSE")) { std::freopen("/dev/null", "w", stdout); std::freopen("/dev/null", "w", stderr); }
            setenv("METRICS_PORT", "21752", 1);
            // The fake head is plain TCP; under the CI's TLS job (DGS_TLS_* set) the zone would wait for
            // a handshake that never comes. TLS is tls_test's subject, not this one's.
            unsetenv("DGS_TLS_CERT"); unsetenv("DGS_TLS_KEY"); unsetenv("DGS_TLS_CA");
            setenv("ZONE_UDP_PORT", "21753", 1);
            setenv("HEAD_SERVER_HOST", "127.0.0.1", 1); setenv("HEAD_SERVER_PORT", "21754", 1);
            setenv("VALIDATOR_HOST", "127.0.0.1", 1); setenv("VALIDATOR_TCP_PORT", "21755", 1);
            setenv("SOCIAL_HOST", "127.0.0.1", 1); setenv("SOCIAL_TCP_PORT", "21756", 1);
            setenv("PERSISTENCE_HOST", "127.0.0.1", 1); setenv("PERSISTENCE_PORT", "21757", 1);
            setenv("GAME_MODULE_SO", "", 1); setenv("ZONE_PERSIST_MS", "0", 1);
            char tmpl[] = "/tmp/dgs_metrics_XXXXXX";
            if (const char* d = mkdtemp(tmpl)) { if (chdir(d) != 0) {} }
            execl(zonePath, zonePath, (char*)nullptr);
            _exit(127);
        }
        std::string a;
        for (int i = 0; i < 50 && a.empty(); ++i) { std::this_thread::sleep_for(std::chrono::milliseconds(100)); a = body(get(21752, "/metrics")); }
        std::this_thread::sleep_for(std::chrono::milliseconds(700));
        const std::string b = body(get(21752, "/metrics"));
        int n = 0;
        check(wellFormed(b, n), "E · the zone's /metrics is valid Prometheus text");
        std::printf("    zone exposes %d samples\n", n);
        const double c1 = sample(a, "dgs_zone_tick_ms_count{node=\"zone\"}");
        const double c2 = sample(b, "dgs_zone_tick_ms_count{node=\"zone\"}");
        std::printf("    tick count %.0f → %.0f in 0.7 s\n", c1, c2);
        check(c1 >= 0 && c2 > c1, "E · the tick histogram GROWS (wired to the loop, not just declared)");
        check(sample(b, "dgs_zone_head_connected{node=\"zone\"}") == 1, "E · the head link is visible (dgs_zone_head_connected 1, not the default 0)");
        check(sample(b, "dgs_zone_validator_state{node=\"zone\"}") == 0, "E · no validator is visible (state 0 = fail-open)");
        kill(z, SIGTERM); waitpid(z, nullptr, 0);
        headDone = true; head.join();
    }

    std::printf("\n== metrics_test: %d OK · %d FAILED ==\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
