// ─────────────────────────────────────────────────────────────────────────────────────────────────
// malformed_e2e — no packet, however short, takes a node down.
//
// Found by `tools/fuzz/boofuzz_nodes.py` on its SECOND test case: a frame of length 1 holding the
// single byte PKT_ZONE_QUERY (5 bytes on the wire) killed `head_server_node`. The decoder threw — the
// correct reaction to a short buffer — and nothing between it and the epoll loop caught it, so
// `std::terminate` took the orchestrator of the whole cluster with it. Zone queries are open to
// clients, so node authentication does not stand in front of this: anybody could do it.
//
// Boofuzz is the wide search; this is the regression that runs on every commit. It starts the real
// head, validator, social node and zone and sends, to EVERY port each of them listens on, every
// packet type truncated to its type byte alone (plus a couple of lying lengths). Then:
//   · every process must still be alive, and
//   · the head must still ANSWER (a PKT_ZONE_LIST round trip — a hung epoll loop would still accept,
//     because the kernel completes connections from the backlog on its own).
// The positive control is the same round trip BEFORE the storm: if it failed there, "still answers"
// would mean nothing.
// ─────────────────────────────────────────────────────────────────────────────────────────────────
#include "include/dgs/network.h"
#include "include/dgs/packet.h"

#include <signal.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>

#include <chrono>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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

static const int kHead      = 24424;   // the head's port is not configurable (RUN_SERIAL in CMake)
static const int kValTcp    = 21885;
static const int kValUdp    = 21886;
static const int kSocialTcp = 21888;
static const int kZoneUdp   = 21883;

static pid_t spawn(const char* bin, const std::vector<std::pair<const char*, std::string>>& env)
{
    std::fflush(stdout);
    const pid_t p = fork();
    if (p != 0) return p;
    if (!std::getenv("MALFORMED_VERBOSE")) std::freopen("/dev/null", "w", stdout);
    for (const auto& kv : env) setenv(kv.first, kv.second.c_str(), 1);
    char tmpl[] = "/tmp/dgs_malformed_XXXXXX";
    if (const char* d = mkdtemp(tmpl)) { if (chdir(d) != 0) {} }
    execl(bin, bin, (char*)nullptr);
    _exit(127);
}

static bool alive(pid_t p) { int st = 0; return waitpid(p, &st, WNOHANG) == 0; }

static bool headAnswers()
{
    DGS::TCPSocket c;
    if (!c.connect("127.0.0.1", kHead, 1000)) return false;
    timeval tv{}; tv.tv_sec = 2;
    setsockopt(c.getSocketFD(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    DGS::Packet q; q.pack(DGS::PKT_ZONE_LIST);
    if (!c.send(c.getSocketFD(), q.getRawData(), q.getSize())) return false;
    uint8_t buf[8192];
    const int n = c.receive(c.getSocketFD(), buf, sizeof(buf));
    return n > 0 && buf[0] == DGS::PKT_ZONE_LIST;
}


static bool validatorAnswers()
{
    DGS::TCPSocket c;
    if (!c.connect("127.0.0.1", kValTcp, 1000)) return false;
    timeval tv{}; tv.tv_sec = 2;
    setsockopt(c.getSocketFD(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    DGS::ValidateRequest r{}; r.requestId = 77; r.kind = 0; r.maxSpeed = 10.0f;
    DGS::Packet q; q.pack(r);
    if (!c.send(c.getSocketFD(), q.getRawData(), q.getSize())) return false;
    uint8_t buf[8192];
    const int n = c.receive(c.getSocketFD(), buf, sizeof(buf));
    return n > 0 && buf[0] == DGS::PKT_VALIDATE_ACK;
}

/// The social node's job, observed: a chat from one connection reaches another.
static bool socialAnswers()
{
    static uint32_t uuid = 900;
    DGS::TCPSocket listener, talker;
    if (!listener.connect("127.0.0.1", kSocialTcp, 1000)) return false;
    timeval tv{}; tv.tv_usec = 200000;
    setsockopt(listener.getSocketFD(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    if (!talker.connect("127.0.0.1", kSocialTcp, 1000)) return false;
    DGS::ChatMessage m{}; m.uuid = ++uuid; m.channel = DGS::CHAT_GLOBAL;
    std::snprintf(m.username, sizeof(m.username), "probe");
    std::snprintf(m.text, sizeof(m.text), "are you there");
    DGS::Packet q; q.pack(m);
    talker.send(talker.getSocketFD(), q.getRawData(), q.getSize());
    uint8_t buf[8192];
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < until)
    {
        const int n = listener.receive(listener.getSocketFD(), buf, sizeof(buf));
        if (n > 0 && buf[0] == DGS::PKT_CHAT) return true;
    }
    return false;
}

/// Opens `count` raw connections to `port` that send a length prefix promising 2 bytes, ONE byte, and
/// then stay open. @return the descriptors (close them when done).
static std::vector<int> holdHalfFrames(int port, int count, uint8_t type)
{
    std::vector<int> holders;
    for (int k = 0; k < count; ++k)
    {
        const int s = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(port);
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        if (s >= 0 && ::connect(s, (sockaddr*)&a, sizeof(a)) == 0)
        {
            const uint8_t half[5] = {0, 0, 0, 2, type};
            (void)::send(s, half, sizeof(half), MSG_NOSIGNAL);
            holders.push_back(s);
        }
        else if (s >= 0) ::close(s);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    return holders;
}

/// One TCP connection per malformed frame: the node may (correctly) drop a connection that sent
/// garbage, and the next frame must still reach a fresh one.
static void stormTcp(int port)
{
    for (int t = 0; t < 256; ++t)
    {
        DGS::TCPSocket c;
        if (!c.connect("127.0.0.1", port, 500)) continue;
        const uint8_t b = (uint8_t)t;
        c.send(c.getSocketFD(), &b, 1);                        // the type byte, nothing else
        DGS::Packet p; p.write<uint8_t>((uint8_t)t); p.write<uint8_t>(0xFF);
        c.send(c.getSocketFD(), p.getRawData(), p.getSize());  // type + one stray byte
    }
}

static void stormUdp(int port)
{
    DGS::UDPSocket u;
    for (int t = 0; t < 256; ++t)
    {
        const uint8_t one[1] = {(uint8_t)t};
        u.send("127.0.0.1", port, one, 1);
        const uint8_t two[3] = {(uint8_t)t, 0xFF, 0xFF};       // e.g. a dataSize of 65535 and no data
        u.send("127.0.0.1", port, two, sizeof(two));
    }
}

int main(int argc, char** argv)
{
    signal(SIGPIPE, SIG_IGN);
    if (argc < 6) { std::fprintf(stderr, "usage: %s head validator social zone stub_rules.so\n", argv[0]); return 2; }
    char b[5][PATH_MAX];
    const char* head   = realpath(argv[1], b[0]);
    const char* val    = realpath(argv[2], b[1]);
    const char* social = realpath(argv[3], b[2]);
    const char* zone   = realpath(argv[4], b[3]);
    const char* so     = realpath(argv[5], b[4]);
    if (!head || !val || !social || !zone || !so) { std::fprintf(stderr, "missing binary\n"); return 2; }

    const std::pair<const char*, std::string> local[] = {
        {"HEAD_SERVER_HOST", "127.0.0.1"}, {"HEAD_SERVER_PORT", std::to_string(kHead)},
        {"PERSISTENCE_HOST", "127.0.0.1"}, {"PERSISTENCE_PORT", "21887"},
        {"VALIDATOR_HOST", "127.0.0.1"},   {"VALIDADOR_TCP_PORT", std::to_string(kValTcp)},
        {"VALIDATOR_TCP_PORT", std::to_string(kValTcp)}, {"VALIDADOR_UDP_PORT", std::to_string(kValUdp)},
        {"SOCIAL_HOST", "127.0.0.1"},      {"SOCIAL_TCP_PORT", std::to_string(kSocialTcp)},
    };
    std::vector<std::pair<const char*, std::string>> env(std::begin(local), std::end(local));

    const pid_t pHead = spawn(head, env);
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    const pid_t pVal = spawn(val, env);
    auto envSocial = env; envSocial.push_back({"SOCIAL_RESTORE", "0"});
    const pid_t pSocial = spawn(social, envSocial);
    auto envZone = env;
    for (auto kv : std::vector<std::pair<const char*, std::string>>{
             {"ZONE_UDP_PORT", std::to_string(kZoneUdp)}, {"GAME_MODULE_SO", so}, {"ZONE_RESTORE", "0"},
             {"ZONE_PERSIST_MS", "0"}, {"CHUNK_X_MIN", "0"}, {"CHUNK_X_MAX", "10"}, {"CHUNK_Y_MIN", "0"},
             {"CHUNK_Y_MAX", "10"}, {"CHUNK_Z_MIN", "0"}, {"CHUNK_Z_MAX", "10"}})
        envZone.push_back(kv);
    const pid_t pZone = spawn(zone, envZone);
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));

    std::printf("[malformed_e2e] the cluster is up\n");
    check(alive(pHead) && alive(pVal) && alive(pSocial) && alive(pZone), "all four nodes started");
    check(headAnswers(), "control: the head answers a PKT_ZONE_LIST before the storm");

    std::printf("[malformed_e2e] every packet type, truncated, at every port\n");
    stormTcp(kHead);
    stormTcp(kValTcp);
    stormTcp(kSocialTcp);
    stormUdp(kZoneUdp);
    stormUdp(kValUdp);
    std::this_thread::sleep_for(std::chrono::milliseconds(800));

    check(alive(pHead),   "the HEAD survived (a 1-byte PKT_ZONE_QUERY used to std::terminate it)");
    check(alive(pVal),    "the VALIDATOR survived");
    check(alive(pSocial), "the SOCIAL node survived");
    check(alive(pZone),   "the ZONE survived");
    check(headAnswers(),  "and the head still ANSWERS (not merely alive: its loop is not stuck)");

    check(validatorAnswers(), "control: the validator answers a PKT_VALIDATE_REQ");
    check(socialAnswers(),    "control: the social node relays a chat to another connection");

    // ── Half a frame, held open (found by boofuzz on the head, case 703) ──────────────────────────
    // A length prefix that promises 2 bytes, ONE byte, and the connection kept open. Every node read
    // whole frames with a blocking `receive` inside its only loop, so it waited for that byte for as long
    // as the peer cared to wait — answering nobody. Twenty such peers on each node's TCP port, and each
    // must still do its job at once. (Raw sockets: `TCPSocket::send` would frame it properly.)
    struct Probe { const char* name; int port; uint8_t type; bool (*answers)(); };
    const Probe probes[] = {
        {"head",      kHead,      DGS::PKT_ZONE_LIST,    headAnswers},
        {"validator", kValTcp,    DGS::PKT_VALIDATE_REQ, validatorAnswers},
        {"social",    kSocialTcp, DGS::PKT_CHAT,         socialAnswers},
    };
    for (const Probe& pr : probes)
    {
        std::vector<int> holders = holdHalfFrames(pr.port, 20, pr.type);
        const auto t0 = std::chrono::steady_clock::now();
        const bool answered = pr.answers();
        const long ms = (long)std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - t0).count();
        std::printf("    %zu peers holding half a frame on the %s -> %s in %ld ms\n",
                    holders.size(), pr.name, answered ? "it answered" : "NO ANSWER", ms);
        char msg[160];
        std::snprintf(msg, sizeof(msg), "peers holding HALF a frame do not freeze the %s", pr.name);
        check(holders.size() == 20 && answered && ms < 1500, msg);
        for (int fd : holders) ::close(fd);
    }

    for (pid_t p : {pZone, pSocial, pVal, pHead}) { kill(p, SIGTERM); waitpid(p, nullptr, 0); }
    std::printf("\n== malformed_e2e: %d OK · %d FAILED ==\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
