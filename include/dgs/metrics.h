// ─────────────────────────────────────────────────────────────────────────────────────────────────
// METRICS — every node exposes what it is doing, in the Prometheus text format, on GET /metrics.
//
// Until this existed the only telemetry was PKT_METRICS to the head: the orchestrator's input, not an
// operator's. A zone whose tick drifted over budget, a validator that kept failing open, a module that
// crashed and silently stopped simulating — all of it was a line in a pod's stdout, if that.
//
// No dependency on purpose (no prometheus-cpp, no httplib in the nodes): a registry of atomics and an
// exporter thread that speaks just enough HTTP/1.0 to answer a scrape. The game loop never blocks on
// it: values are atomics written in place, and the exporter renders them on its own thread.
//
// ⚠️ THE EXPORTER IS ATTACK SURFACE, so it inherits the lesson of the half-frame slowloris that froze
// every node's epoll loop (session 28-11): ONE connection at a time, a 1 s deadline for the whole
// request, at most 4 KB read, and it closes after answering. A peer that trickles bytes costs the
// SCRAPE one second, never the game. It is OFF unless METRICS_PORT is set, and in the cluster the
// NetworkPolicy lets only Prometheus reach it.
// ─────────────────────────────────────────────────────────────────────────────────────────────────
#ifndef DGS_METRICS_H
#define DGS_METRICS_H

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace DGS { namespace Metrics {

    class Counter
    {
    public:
        void inc(uint64_t n = 1) { m_v.fetch_add(n, std::memory_order_relaxed); }
        /// For values the node already counts monotonically (g_bytesTx…): mirror, never go back.
        void setTotal(uint64_t v)
        {
            uint64_t cur = m_v.load(std::memory_order_relaxed);
            while (v > cur && !m_v.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {}
        }
        uint64_t value() const { return m_v.load(std::memory_order_relaxed); }
    private:
        std::atomic<uint64_t> m_v{0};
    };

    class Gauge
    {
    public:
        void set(double v) { m_v.store(v, std::memory_order_relaxed); }
        double value() const { return m_v.load(std::memory_order_relaxed); }
    private:
        std::atomic<double> m_v{0.0};
    };

    /// Fixed buckets (upper bounds, ascending). `sum` kept in micro-units so it can be atomic.
    class Histogram
    {
    public:
        explicit Histogram(std::vector<double> bounds) : m_bounds(std::move(bounds)), m_counts(m_bounds.size() + 1) {}
        void observe(double v)
        {
            if (!std::isfinite(v)) return;
            size_t i = 0;
            while (i < m_bounds.size() && v > m_bounds[i]) ++i;
            m_counts[i].fetch_add(1, std::memory_order_relaxed);
            m_sumMicro.fetch_add((int64_t)std::llround(v * 1e6), std::memory_order_relaxed);
        }
        const std::vector<double>& bounds() const { return m_bounds; }
        uint64_t bucket(size_t i) const { return m_counts[i].load(std::memory_order_relaxed); }
        double   sum() const { return (double)m_sumMicro.load(std::memory_order_relaxed) / 1e6; }
    private:
        std::vector<double>                m_bounds;
        std::vector<std::atomic<uint64_t>> m_counts;
        std::atomic<int64_t>               m_sumMicro{0};
    };

    /// The process's metrics. Register at start-up (not thread-safe against render while registering:
    /// do it before `startExporter`); update from anywhere.
    class Registry
    {
    public:
        static Registry& get() { static Registry r; return r; }

        /// Constant labels on every series, e.g. `node="zone"`. Set before registering.
        void setConstLabels(std::string l) { m_const = std::move(l); }

        Counter&   counter(const std::string& name, const std::string& help)   { return add<Counter>(name, help, "counter", m_counters); }
        Gauge&     gauge(const std::string& name, const std::string& help)     { return add<Gauge>(name, help, "gauge", m_gauges); }
        Histogram& histogram(const std::string& name, const std::string& help, std::vector<double> bounds)
        {
            std::lock_guard<std::mutex> g(m_mtx);
            m_hists.push_back({ name, help, std::make_unique<Histogram>(std::move(bounds)) });
            return *m_hists.back().m;
        }

        std::string render() const
        {
            std::lock_guard<std::mutex> g(m_mtx);
            std::string out;
            out.reserve(4096);
            const std::string lb = m_const.empty() ? "" : "{" + m_const + "}";
            char num[64];
            for (const auto& c : m_counters) {
                header(out, c.name, c.help, "counter");
                std::snprintf(num, sizeof num, " %llu\n", (unsigned long long)c.m->value());
                out += c.name + lb + num;
            }
            for (const auto& c : m_gauges) {
                header(out, c.name, c.help, "gauge");
                std::snprintf(num, sizeof num, " %.17g\n", c.m->value());
                out += c.name + lb + num;
            }
            for (const auto& h : m_hists) {
                header(out, h.name, h.help, "histogram");
                uint64_t cum = 0;
                const auto& b = h.m->bounds();
                const std::string sep = m_const.empty() ? "" : m_const + ",";
                for (size_t i = 0; i <= b.size(); ++i) {
                    cum += h.m->bucket(i);
                    char le[48];
                    if (i < b.size()) std::snprintf(le, sizeof le, "%.17g", b[i]); else std::snprintf(le, sizeof le, "+Inf");
                    std::snprintf(num, sizeof num, " %llu\n", (unsigned long long)cum);
                    out += h.name + "_bucket{" + sep + "le=\"" + le + "\"}" + num;
                }
                std::snprintf(num, sizeof num, " %.17g\n", h.m->sum());
                out += h.name + "_sum" + lb + num;
                std::snprintf(num, sizeof num, " %llu\n", (unsigned long long)cum);
                out += h.name + "_count" + lb + num;
            }
            return out;
        }

    private:
        template<typename T> struct Entry { std::string name, help; std::unique_ptr<T> m; };
        template<typename T>
        T& add(const std::string& name, const std::string& help, const char*, std::vector<Entry<T>>& v)
        {
            std::lock_guard<std::mutex> g(m_mtx);
            for (auto& e : v) if (e.name == name) return *e.m;   // idempotent: same name, same series
            v.push_back({ name, help, std::make_unique<T>() });
            return *v.back().m;
        }
        static void header(std::string& out, const std::string& n, const std::string& h, const char* type)
        {
            out += "# HELP " + n + " " + h + "\n# TYPE " + n + " " + type + "\n";
        }

        mutable std::mutex              m_mtx;
        std::string                     m_const;
        std::vector<Entry<Counter>>     m_counters;
        std::vector<Entry<Gauge>>       m_gauges;
        std::vector<Entry<Histogram>>   m_hists;
    };

    /// Answers one connection: reads the request line within `deadlineMs`, at most 4 KB.
    inline void serveOne(int fd, int deadlineMs = 1000)
    {
        char req[4096];
        size_t got = 0;
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(deadlineMs);
        bool complete = false;
        while (got < sizeof(req) - 1) {
            const int left = (int)std::chrono::duration_cast<std::chrono::milliseconds>(
                until - std::chrono::steady_clock::now()).count();
            if (left <= 0) break;
            pollfd p{ fd, POLLIN, 0 };
            if (::poll(&p, 1, left) <= 0) break;
            const ssize_t n = ::recv(fd, req + got, sizeof(req) - 1 - got, 0);
            if (n <= 0) break;
            got += (size_t)n;
            req[got] = 0;
            if (std::strstr(req, "\r\n\r\n") || std::strstr(req, "\n\n")) { complete = true; break; }
        }
        if (!complete) return;   // slow, truncated or oversized: no answer, just close

        std::string status = "404 Not Found", type = "text/plain", body = "not found\n";
        if (std::strncmp(req, "GET /metrics ", 13) == 0 || std::strncmp(req, "GET /metrics?", 13) == 0) {
            status = "200 OK"; type = "text/plain; version=0.0.4"; body = Registry::get().render();
        } else if (std::strncmp(req, "GET /healthz ", 13) == 0) {
            status = "200 OK"; body = "ok\n";
        }
        const std::string head = "HTTP/1.0 " + status + "\r\nContent-Type: " + type +
                                 "\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n";
        const std::string all = head + body;
        size_t sent = 0;
        while (sent < all.size()) {
            pollfd p{ fd, POLLOUT, 0 };
            if (::poll(&p, 1, deadlineMs) <= 0) break;    // a reader that never reads: give up
            const ssize_t n = ::send(fd, all.data() + sent, all.size() - sent, MSG_NOSIGNAL);
            if (n <= 0) break;
            sent += (size_t)n;
        }
    }

    /// Starts the exporter on `port` (0 = off). Returns the bound port, or -1 on failure.
    /// Detached on purpose: it lives as long as the process, like the metrics it serves.
    inline int startExporter(int port, const char* bindAddr = "0.0.0.0")
    {
        if (port <= 0) return 0;
        const int s = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (s < 0) return -1;
        int one = 1;
        ::setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port   = htons((uint16_t)port);
        if (::inet_pton(AF_INET, bindAddr, &a.sin_addr) != 1 ||
            ::bind(s, (sockaddr*)&a, sizeof a) != 0 || ::listen(s, 4) != 0) { ::close(s); return -1; }
        socklen_t al = sizeof a;
        ::getsockname(s, (sockaddr*)&a, &al);
        std::thread([s] {
            for (;;) {
                const int c = ::accept4(s, nullptr, nullptr, SOCK_CLOEXEC);
                if (c < 0) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); continue; }
                serveOne(c);
                ::close(c);
            }
        }).detach();
        return ntohs(a.sin_port);
    }

    /// The node calls this once at start-up: const label `node="<kind>"`, `dgs_up`, the exporter.
    inline void init(const char* nodeKind)
    {
        Registry& r = Registry::get();
        r.setConstLabels(std::string("node=\"") + nodeKind + "\"");
        r.gauge("dgs_up", "1 while the node process is running").set(1.0);
        r.gauge("dgs_start_time_seconds", "Unix time the node started")
            .set((double)std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::system_clock::now().time_since_epoch()).count());
        const char* p = std::getenv("METRICS_PORT");
        const int port = p ? std::atoi(p) : 0;
        if (port > 0) {
            const int got = startExporter(port);
            std::fprintf(stderr, got > 0 ? "[Metrics] %s exporter on :%d\n" : "[Metrics] %s exporter FAILED on :%d\n",
                         nodeKind, port);
        }
    }

}} // namespace DGS::Metrics

#endif // DGS_METRICS_H
