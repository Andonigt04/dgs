// ─────────────────────────────────────────────────────────────────────────────────────────────────
// player_port_e2e — the PLAYER PORT of the head, world_node and social_node (player_listener.h).
//
// With TLS on, node ports are MUTUAL and a player has no certificate, so players could not connect to
// any node. And nodes and players shared each port. Now each player-serving node has a player port:
// server-authenticated TLS, handshakes off the loop, and a ROLE. Run in both modes: plain (normal CI
// job) and TLS (the CI's TLS job sets DGS_TLS_*; the cases marked [TLS] only run then).
//
//   A. Head: a zone query on the player port is ANSWERED.
//   B. Head: PKT_AUTH with the right cluster secret + PKT_METRICS on the PLAYER port registers NO zone.
//      Counter-proof: the same two packets on the NODE port DO register one — so (B) is the role check,
//      not a broken registration.
//   C. World: the time is answered and PKT_WORLD_INFO arrives on connect; PKT_WORLD_TIME_SET with the
//      secret on the player port changes NOTHING. Counter-proof: on the node port it DOES (rate pushed).
//   D. Social: chat from one player reaches another player; a ban (PKT_ACCOUNT) with the secret on
//      the player port is ignored and counted (dgs_player_forbidden_total via /metrics).
//   E. 40 SILENT connections on the head's player port do not slow the head down: a zone query is
//      still answered in < 300 ms (in TLS those are 40 handshakes that never start — on the loop they
//      would have been 40 × the handshake deadline).
//   [TLS] F. A client holding ONLY the CA connects to the player port; the same client is REFUSED by
//            the node port (still mutual).
//   [TLS] G. A plaintext client gets nothing from the TLS player port; a client trusting ANOTHER CA
//            (rogue) refuses the head (server identity checked).
// ─────────────────────────────────────────────────────────────────────────────────────────────────
#include "include/dgs/auth.h"
#include "include/dgs/network.h"
#include "include/dgs/packet.h"
#include "include/dgs/world_clock.h"
#include "include/dgs/ticket.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <limits.h>
#include <signal.h>
#include <unistd.h>

#include <chrono>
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

static const int kHeadNode = 24424;           // fixed in the head
static const int kHeadPlayer = 21781;
static const int kWorldNode = 21782, kWorldPlayer = 21783;
static const int kSocialNode = 21784, kSocialPlayer = 21785, kSocialMetrics = 21786;
static const char* kSecret = "player-port-e2e-secret";

static pid_t spawn(const char* bin, const std::vector<std::pair<std::string, std::string>>& env)
{
    std::fflush(stdout);
    const pid_t p = fork();
    if (p != 0) return p;
    if (!std::getenv("PLAYER_PORT_E2E_VERBOSE")) { std::freopen("/dev/null", "w", stdout); std::freopen("/dev/null", "w", stderr); }
    for (const auto& [k, v] : env) setenv(k.c_str(), v.c_str(), 1);
    char tmpl[] = "/tmp/dgs_playerport_XXXXXX";
    if (const char* d = mkdtemp(tmpl)) { if (chdir(d) != 0) {} }
    execl(bin, bin, (char*)nullptr);
    _exit(127);
}
static void stop(pid_t p) { if (p > 0) { kill(p, SIGTERM); waitpid(p, nullptr, 0); } }

/// A node-style connection (mutual TLS when DGS_TLS_* is set, as for any node).
static bool dialNode(DGS::TCPSocket& s, int port) { return s.connect("127.0.0.1", port, 2000); }
/// A player-style connection (server-auth TLS with only the CA, no certificate).
static bool dialPlayer(DGS::TCPSocket& s, int port) { s.setPlayerFacing(true); return s.connect("127.0.0.1", port, 2000); }

static bool sendP(DGS::TCPSocket& s, DGS::Packet& p) { return s.send(s.getSocketFD(), p.getRawData(), p.getSize()); }

/// Reads frames for `ms`, returns the first of `type` (or a packet with type PKT_NONE).
static DGS::Packet waitType(DGS::TCPSocket& s, DGS::PacketType type, int ms)
{
    timeval tv{ 0, 100000 };
    setsockopt(s.getSocketFD(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    std::vector<uint8_t> buf(DGS::MAX_PACKET_SIZE);
    while (std::chrono::steady_clock::now() < until) {
        const int n = s.receive(s.getSocketFD(), buf.data(), buf.size());
        if (n == 0) break;
        if (n < 0) continue;
        DGS::Packet p; p.setBuffer(buf.data(), (size_t)n);
        if (p.getType() == type) return p;
    }
    DGS::Packet none; none.pack(DGS::PKT_NONE);
    return none;
}

static int zoneCount(int port, bool player)
{
    DGS::TCPSocket s;
    if (!(player ? dialPlayer(s, port) : dialNode(s, port))) return -1;
    DGS::Packet q; q.pack(DGS::PKT_ZONE_LIST);
    sendP(s, q);
    DGS::Packet r = waitType(s, DGS::PKT_ZONE_LIST, 1500);
    if (r.getType() != DGS::PKT_ZONE_LIST) return -1;
    try { return r.unpackZoneListResponse().count; } catch (...) { return -1; }
}

static double zoneQueryMs(int port)
{
    const auto t0 = std::chrono::steady_clock::now();
    DGS::TCPSocket s;
    if (!dialPlayer(s, port)) return -1;
    DGS::ZoneQuery zq{}; zq.uuid = 1; zq.chunkX = zq.chunkY = zq.chunkZ = 1;
    DGS::Packet q; q.pack(zq);
    sendP(s, q);
    DGS::Packet r = waitType(s, DGS::PKT_ZONE_RESPONSE, 1500);
    if (r.getType() != DGS::PKT_ZONE_RESPONSE) return -1;
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

static long long metric(int port, const char* name)
{
    const int s = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons((uint16_t)port); inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(s, (sockaddr*)&a, sizeof a) != 0) { close(s); return -1; }
    const char req[] = "GET /metrics HTTP/1.0\r\n\r\n";
    send(s, req, sizeof req - 1, MSG_NOSIGNAL);
    std::string body; char b[4096]; ssize_t n;
    timeval tv{ 2, 0 }; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    while ((n = recv(s, b, sizeof b, 0)) > 0) body.append(b, (size_t)n);
    close(s);
    const size_t at = body.find(std::string("\n") + name);
    if (at == std::string::npos) return -1;
    const size_t sp = body.find(' ', at + 1);
    return std::atoll(body.c_str() + sp + 1);
}

int main(int argc, char** argv)
{
    signal(SIGPIPE, SIG_IGN);
    char ah[PATH_MAX], aw[PATH_MAX], as[PATH_MAX];
    const char* head   = realpath(argc > 1 ? argv[1] : "./build/head_server_node", ah);
    const char* world  = realpath(argc > 2 ? argv[2] : "./build/world_node", aw);
    const char* social = realpath(argc > 3 ? argv[3] : "./build/social_node", as);
    if (!head || !world || !social) { std::printf("usage: player_port_e2e head world social\n"); return 2; }
    const bool tls = std::getenv("DGS_TLS_CERT") && std::getenv("DGS_TLS_KEY") && std::getenv("DGS_TLS_CA");
    std::printf("    mode: %s\n", tls ? "TLS (mutual node ports, server-auth player ports)" : "plain");

    setenv("DGS_CLUSTER_SECRET", kSecret, 1);   // for this process's node-style links (sendAuth) too
    const pid_t h = spawn(head, { { "PLAYER_PORT", std::to_string(kHeadPlayer) } });
    char tmpl[] = "/tmp/dgs_pp_world_XXXXXX";
    const std::string wdir = mkdtemp(tmpl) ? tmpl : "/tmp";
    const pid_t w = spawn(world, { { "WORLD_TCP_PORT", std::to_string(kWorldNode) }, { "WORLD_PLAYER_PORT", std::to_string(kWorldPlayer) },
                                   { "WORLD_STATE_FILE", wdir + "/state" } });
    const pid_t so = spawn(social, { { "SOCIAL_TCP_PORT", std::to_string(kSocialNode) }, { "SOCIAL_PLAYER_PORT", std::to_string(kSocialPlayer) },
                                     { "PERSISTENCE_HOST", "127.0.0.1" }, { "PERSISTENCE_PORT", "21787" }, { "SOCIAL_RESTORE_MS", "100" },
                                     { "METRICS_PORT", std::to_string(kSocialMetrics) } });
    std::this_thread::sleep_for(std::chrono::milliseconds(2500));   // social arms its player port after the restore deadline

    // ── A ──
    const double q = zoneQueryMs(kHeadPlayer);
    std::printf("    zone query on the head's player port: %.1f ms\n", q);
    check(q >= 0, "A · head: a zone query on the PLAYER port is answered");

    // ── B ──
    {
        DGS::TCPSocket p;
        if (dialPlayer(p, kHeadPlayer)) {
            DGS::sendAuth(p);   // the cluster secret — on the player port it must grant nothing
            DGS::ServerMetrics m{};
            m.node.chunkXMin = 0; m.node.chunkXMax = 10; m.node.chunkYMin = 0; m.node.chunkYMax = 10;
            m.node.chunkZMin = 0; m.node.chunkZMax = 10;
            std::snprintf(m.node.addr, sizeof m.node.addr, "10.6.6.6"); m.node.port = 4242;
            DGS::Packet pm; pm.pack(m);
            for (int i = 0; i < 3; ++i) { sendP(p, pm); std::this_thread::sleep_for(std::chrono::milliseconds(100)); }
        }
        const int viaPlayer = zoneCount(kHeadNode, false);
        check(viaPlayer == 0, "B · head: AUTH + METRICS on the PLAYER port register NO zone (a player port is never a node)");
        DGS::TCPSocket n;
        if (dialNode(n, kHeadNode)) {
            DGS::sendAuth(n);
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            DGS::ServerMetrics m{};
            m.node.chunkXMin = 0; m.node.chunkXMax = 10; m.node.chunkYMin = 0; m.node.chunkYMax = 10;
            m.node.chunkZMin = 0; m.node.chunkZMax = 10;
            std::snprintf(m.node.addr, sizeof m.node.addr, "127.0.0.1"); m.node.port = 4243;
            DGS::Packet pm; pm.pack(m);
            sendP(n, pm);
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
        }
        const int viaNode = zoneCount(kHeadNode, false);
        check(viaNode == 1, "B · counter-proof: the same packets on the NODE port DO register the zone");
        check(zoneCount(kHeadPlayer, true) == viaNode, "B · and the zone list IS readable on the player port");
    }

    // ── C ──
    {
        DGS::TCPSocket p;
        const bool up = dialPlayer(p, kWorldPlayer);
        DGS::Packet info = up ? waitType(p, DGS::PKT_WORLD_INFO, 1500) : DGS::Packet();
        check(up && info.getType() == DGS::PKT_WORLD_INFO, "C · world: the player port sends the world's description on connect");
        DGS::Packet req; DGS::packWorldTimeReq(req, 7, 1);
        sendP(p, req);
        DGS::Packet t = waitType(p, DGS::PKT_WORLD_TIME, 1500);
        DGS::WorldTime wt{};
        check(t.getType() == DGS::PKT_WORLD_TIME && DGS::unpackWorldTime(t, wt) && wt.seq == 7 && wt.rate == 1.0,
              "C · world: a player can ask the time (rate 1)");
        DGS::sendAuth(p);
        DGS::Packet set; DGS::packWorldTimeSet(set, -1, 50.0);
        sendP(p, set);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        sendP(p, req);
        DGS::Packet t2 = waitType(p, DGS::PKT_WORLD_TIME, 1500);
        DGS::WorldTime wt2{};
        check(DGS::unpackWorldTime(t2, wt2) && wt2.rate == 1.0, "C · world: TIME_SET with the secret on the PLAYER port changes NOTHING");
        DGS::TCPSocket n;
        if (dialNode(n, kWorldNode)) {
            DGS::sendAuth(n);
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            sendP(n, set);
        }
        // The node pushes the new segment to every peer, players included (echo 0).
        bool pushed = false;
        for (int i = 0; i < 10 && !pushed; ++i) {
            DGS::Packet t3 = waitType(p, DGS::PKT_WORLD_TIME, 300);
            DGS::WorldTime wt3{};
            if (DGS::unpackWorldTime(t3, wt3) && wt3.rate == 50.0) pushed = true;
        }
        check(pushed, "C · counter-proof: on the NODE port it DOES change (and players get the push)");
    }

    // ── D ──
    {
        DGS::TCPSocket a, b;
        const bool upA = dialPlayer(a, kSocialPlayer), upB = dialPlayer(b, kSocialPlayer);
        check(upA && upB, "D · social: two players connect to the player port");
        // Each presents the ticket its login gave it (ticket.h): with a cluster secret the social node
        // carries a player's chat only under the uuid that player PROVED.
        const uint64_t nowW = (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        { DGS::Packet t; DGS::packPlayerAuth(t, DGS::makeTicket(9001, nowW + 60000)); sendP(a, t); }
        { DGS::Packet t; DGS::packPlayerAuth(t, DGS::makeTicket(9002, nowW + 60000)); sendP(b, t); }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        {
            // Counter-case: A chatting AS SOMEBODY ELSE does not reach B.
            DGS::ChatMessage fake{};
            fake.uuid = 9003; std::snprintf(fake.username, sizeof fake.username, "impostor");
            std::snprintf(fake.text, sizeof fake.text, "soy otro");
            fake.channel = DGS::CHAT_GLOBAL; fake.seq = 1;
            DGS::Packet pf; pf.pack(fake);
            sendP(a, pf);
            DGS::Packet gotFake = waitType(b, DGS::PKT_CHAT, 800);
            check(gotFake.getType() != DGS::PKT_CHAT, "D · chat sent AS ANOTHER uuid does not get through (the ticket says who you are)");
        }
        DGS::ChatMessage c{};
        c.uuid = 9001; std::snprintf(c.username, sizeof c.username, "ana");
        std::snprintf(c.text, sizeof c.text, "hola por el puerto de jugadores");
        c.channel = DGS::CHAT_GLOBAL; c.seq = 1;
        DGS::Packet pc; pc.pack(c);
        sendP(a, pc);
        DGS::Packet got = waitType(b, DGS::PKT_CHAT, 2000);
        bool heard = false;
        if (got.getType() == DGS::PKT_CHAT) { try { heard = std::strstr(got.unpackChatMessage().text, "puerto") != nullptr; } catch (...) {} }
        check(heard, "D · social: CHAT from one player reaches another");
        const long long before = metric(kSocialMetrics, "dgs_player_forbidden_total");
        DGS::sendAuth(a);
        DGS::AccountAction ban{}; ban.action = DGS::ACC_BAN; ban.targetUuid = 9002;
        DGS::Packet pb; pb.pack(ban);
        sendP(a, pb);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        const long long after = metric(kSocialMetrics, "dgs_player_forbidden_total");
        std::printf("    social forbidden counter %lld -> %lld\n", before, after);
        check(after > before && before >= 0, "D · social: AUTH + a BAN on the player port are ignored and counted");
    }

    // ── E ──
    {
        std::vector<int> silent;
        for (int i = 0; i < 40; ++i) {
            const int s = socket(AF_INET6, SOCK_STREAM, 0);
            sockaddr_in6 a{}; a.sin6_family = AF_INET6; a.sin6_port = htons(kHeadPlayer); a.sin6_addr = in6addr_loopback;
            if (connect(s, (sockaddr*)&a, sizeof a) == 0) silent.push_back(s); else close(s);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        const double ms = zoneQueryMs(kHeadPlayer);
        std::printf("    zone query with %zu silent peers on the player port: %.1f ms\n", silent.size(), ms);
        check(silent.size() == 40 && ms >= 0 && ms < 300, "E · 40 silent connections on the player port do not slow the head");
        for (int s : silent) close(s);
    }

    if (tls) {
        // ── F ──
        {
            const std::string cert = std::getenv("DGS_TLS_CERT"), key = std::getenv("DGS_TLS_KEY");
            unsetenv("DGS_TLS_CERT"); unsetenv("DGS_TLS_KEY");   // a player: ONLY the CA
            const double ms = zoneQueryMs(kHeadPlayer);
            check(ms >= 0, "F · [TLS] a client with ONLY the CA is served on the player port");
            // ⚠️ "Refused" is NOT a failed connect in TLS 1.3: the client's side of the handshake finishes
            // BEFORE the server checks the client certificate, so `connect` returns true and the server
            // aborts right after. What must hold is that this client gets NOTHING from the node port.
            DGS::TCPSocket n;
            n.setPlayerFacing(true);
            bool served = false;
            if (n.connect("127.0.0.1", kHeadNode, 1500)) {
                DGS::ZoneQuery zq{}; zq.uuid = 2; DGS::Packet qp; qp.pack(zq);
                sendP(n, qp);
                served = waitType(n, DGS::PKT_ZONE_RESPONSE, 1000).getType() == DGS::PKT_ZONE_RESPONSE;
            }
            check(!served, "F · [TLS] ...and gets NOTHING from the node port (still mutual)");
            setenv("DGS_TLS_CERT", cert.c_str(), 1); setenv("DGS_TLS_KEY", key.c_str(), 1);
        }
        // ── G ──
        {
            const int s = socket(AF_INET6, SOCK_STREAM, 0);
            sockaddr_in6 a{}; a.sin6_family = AF_INET6; a.sin6_port = htons(kHeadPlayer); a.sin6_addr = in6addr_loopback;
            bool answered = false;
            if (connect(s, (sockaddr*)&a, sizeof a) == 0) {
                DGS::ZoneQuery zq{}; DGS::Packet qp; qp.pack(zq);
                const uint32_t len = htonl((uint32_t)qp.getSize());
                send(s, &len, 4, MSG_NOSIGNAL); send(s, qp.getRawData(), qp.getSize(), MSG_NOSIGNAL);
                timeval tv{ 1, 0 }; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
                uint8_t b[64];
                const ssize_t n = recv(s, b, sizeof b, 0);
                answered = n >= 5 && b[4] == DGS::PKT_ZONE_RESPONSE;
            }
            close(s);
            check(!answered, "G · [TLS] a PLAINTEXT client gets no answer from the TLS player port");
            const std::string ca = std::getenv("DGS_TLS_CA");
            const std::string dir = ca.substr(0, ca.rfind('/'));
            setenv("DGS_PLAYER_TLS_CA", (dir + "/rogue-ca.crt").c_str(), 1);
            DGS::TCPSocket r;
            check(!dialPlayer(r, kHeadPlayer), "G · [TLS] a client trusting ANOTHER CA refuses the head (server identity verified)");
            unsetenv("DGS_PLAYER_TLS_CA");
        }
    }

    stop(so); stop(w); stop(h);
    std::printf("\n== player_port_e2e: %d OK · %d FAILED ==\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
