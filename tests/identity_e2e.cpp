// ─────────────────────────────────────────────────────────────────────────────────────────────────
// identity_e2e — with per-session keys a client speaks ONLY for itself (zone_node "WHO IS TALKING").
//
// A real zone with DGS_UDP_MASTER (it derives every session's key) and a group key. This process plays
// two players by switching which session key it holds — exactly what each player's login hands out.
//
//   A. Sealed with session A, an update for uuid A is ACCEPTED (counter-proof for everything below).
//   B. Sealed with session A, an update CLAIMING uuid B is REJECTED — before this, any client could move
//      anybody by writing their uuid.
//   C. Sealed with the GROUP key (which every client holds to read the world), an update for any uuid is
//      REJECTED: it proves nobody's identity.
//   D. Sealed with session B, the update for uuid B IS accepted — B was refused in (B) because of WHO
//      sent it, not because something was wrong with B.
// ─────────────────────────────────────────────────────────────────────────────────────────────────
#include "include/dgs/network.h"
#include "include/dgs/packet.h"

#include <openssl/hmac.h>
#include <openssl/sha.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <limits.h>
#include <signal.h>
#include <unistd.h>

#include <atomic>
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

static const int kHead = 21821, kZoneUdp = 21822;
static const char* kMaster = "identity-e2e-master";
static const char* kGroup  = "identity-e2e-group";
static const uint32_t kA = 31001, kB = 31002, kC = 31003;
static std::atomic<bool> g_done{false};
static std::atomic<int>  g_entities{-1};

static std::string hex(const uint8_t* p, size_t n)
{
    static const char* h = "0123456789abcdef";
    std::string s; for (size_t i = 0; i < n; ++i) { s += h[p[i] >> 4]; s += h[p[i] & 0xF]; } return s;
}
static std::string sessionKey(uint32_t s)
{
    uint8_t mk[32], out[32]; unsigned len = 0;
    SHA256((const unsigned char*)kMaster, std::strlen(kMaster), mk);
    HMAC(EVP_sha256(), mk, 32, (const unsigned char*)&s, sizeof s, out, &len);
    return hex(out, 32);
}
static std::string groupKey() { uint8_t k[32]; SHA256((const unsigned char*)kGroup, std::strlen(kGroup), k); return hex(k, 32); }

static void fakeHead(std::atomic<bool>& ready)
{
    DGS::TCPSocket s;
    if (!s.listen(kHead)) { ready = true; return; }
    { timeval ta{}; ta.tv_usec = 200000; setsockopt(s.getSocketFD(), SOL_SOCKET, SO_RCVTIMEO, &ta, sizeof ta); }
    ready = true;
    while (!g_done) {
        const int fd = s.accept();
        if (fd < 0) continue;
        DGS::Command cmd{}; cmd.chunkSizeX = cmd.chunkSizeY = cmd.chunkSizeZ = 1000.0f; cmd.port = kZoneUdp;
        std::snprintf(cmd.addr, sizeof cmd.addr, "127.0.0.1");
        DGS::Packet pc; pc.pack(cmd); s.send(fd, pc.getRawData(), pc.getSize());
        timeval tv{}; tv.tv_usec = 200000; setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        std::vector<uint8_t> buf(DGS::MAX_PACKET_SIZE);
        while (!g_done) {
            const int n = s.receive(fd, buf.data(), buf.size());
            if (n == 0) break;
            if (n < 0) continue;
            DGS::Packet p; p.setBuffer(buf.data(), (size_t)n);
            if (p.getType() == DGS::PKT_METRICS) g_entities = (int)p.unpackServerMetrics().activeEntities;
        }
        s.closeClient(fd);
    }
}

static void send(DGS::UDPSocket& u, uint32_t uuid)
{
    DGS::EntityTransfer e{};
    e.uuid = uuid; e.type = DGS::ENT_PLAYER; e.chunkX = e.chunkY = e.chunkZ = 5; e.pos[0] = 100.0f;
    DGS::Packet p; p.pack(e);
    u.send("127.0.0.1", kZoneUdp, p.getRawData(), p.getSize());
}
static int settle(int want, int ms)
{
    for (int i = 0; i < ms / 100 && g_entities.load() != want; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    return g_entities.load();
}

int main(int argc, char** argv)
{
    signal(SIGPIPE, SIG_IGN);
    char az[PATH_MAX];
    const char* zone = realpath(argc > 1 ? argv[1] : "./build/zone_node", az);
    if (!zone) { std::printf("zone_node not found\n"); return 2; }
    unsetenv("DGS_TLS_CERT"); unsetenv("DGS_TLS_KEY"); unsetenv("DGS_TLS_CA");
    unsetenv("DGS_UDP_MASTER"); unsetenv("DGS_UDP_KEY");   // this process only holds what a login hands out

    std::atomic<bool> ready{false};
    std::thread head(fakeHead, std::ref(ready));
    while (!ready) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    std::fflush(stdout);
    const pid_t z = fork();
    if (z == 0) {
        if (!std::getenv("IDENTITY_E2E_VERBOSE")) { std::freopen("/dev/null", "w", stdout); std::freopen("/dev/null", "w", stderr); }
        setenv("DGS_UDP_MASTER", kMaster, 1); setenv("DGS_UDP_KEY", kGroup, 1);
        setenv("ZONE_UDP_PORT", std::to_string(kZoneUdp).c_str(), 1);
        setenv("HEAD_SERVER_HOST", "127.0.0.1", 1); setenv("HEAD_SERVER_PORT", std::to_string(kHead).c_str(), 1);
        for (const char* k : { "VALIDATOR_HOST", "SOCIAL_HOST", "PERSISTENCE_HOST", "WORLD_HOST" }) setenv(k, "127.0.0.1", 1);
        setenv("VALIDATOR_TCP_PORT", "21828", 1); setenv("SOCIAL_TCP_PORT", "21829", 1); setenv("PERSISTENCE_PORT", "21827", 1);
        setenv("CHUNK_X_MIN", "0", 1); setenv("CHUNK_X_MAX", "10", 1); setenv("CHUNK_Y_MIN", "0", 1); setenv("CHUNK_Y_MAX", "10", 1);
        setenv("CHUNK_Z_MIN", "0", 1); setenv("CHUNK_Z_MAX", "10", 1);
        setenv("ENTITY_LEASE_MS", "60000", 1); setenv("ZONE_PERSIST_MS", "0", 1); setenv("GAME_MODULE_SO", "", 1);
        char tmpl[] = "/tmp/dgs_identity_XXXXXX";
        if (const char* d = mkdtemp(tmpl)) { if (chdir(d) != 0) {} }
        execl(zone, zone, (char*)nullptr);
        _exit(127);
    }

    DGS::UDPSocket u; u.bind(0);
    DGS::setUdpSessionKey(0, groupKey());
    for (int i = 0; i < 50 && g_entities.load() < 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));

    // ── A ── session A, its own uuid
    DGS::setUdpSessionKey(kA, sessionKey(kA));
    for (int i = 0; i < 5; ++i) { send(u, kA); std::this_thread::sleep_for(std::chrono::milliseconds(60)); }
    check(settle(1, 3000) == 1, "A · sealed with session A, an update for uuid A is ACCEPTED");

    // ── B ── session A claiming B
    for (int i = 0; i < 5; ++i) { send(u, kB); std::this_thread::sleep_for(std::chrono::milliseconds(60)); }
    check(settle(2, 1500) == 1, "B · sealed with session A, an update CLAIMING uuid B is REJECTED");

    // ── C ── group key only
    DGS::setUdpSessionKey(kA, "");
    for (int i = 0; i < 5; ++i) { send(u, kC); std::this_thread::sleep_for(std::chrono::milliseconds(60)); }
    check(settle(2, 1500) == 1, "C · sealed with the GROUP key (every client has it), an update is REJECTED");

    // ── D ── session B, its own uuid
    DGS::setUdpSessionKey(kB, sessionKey(kB));
    for (int i = 0; i < 5; ++i) { send(u, kB); std::this_thread::sleep_for(std::chrono::milliseconds(60)); }
    check(settle(2, 3000) == 2, "D · counter-proof: sealed with session B, the update for uuid B IS accepted");

    g_done = true;
    kill(z, SIGTERM); waitpid(z, nullptr, 0);
    head.join();
    std::printf("\n== identity_e2e: %d OK · %d FAILED ==\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
