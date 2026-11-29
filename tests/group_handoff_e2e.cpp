// ─────────────────────────────────────────────────────────────────────────────────────────────────
// group_handoff_e2e — joined entities (a tractor and its trailer) cross zones as ONE unit (group.h).
//
// A real zone_node and a real validador_node (stub_rules_actions: actions accepted), under a FAKE head
// that records exactly what the zone hands off — the subject is what the zone SENDS.
//
//   A. JOIN(tractor, trailer) is accepted. Counter-proof: a JOIN with the trailer 500 m away is
//      REJECTED (a hitch across the map is not a hitch).
//   B. Before joining, the trailer leaving the zone alone produces its own REASSIGN (counter-proof).
//      Joined, the trailer leaving alone produces NOTHING: a member never moves zone on its own.
//   C. The tractor (root) leaves: ONE PKT_GROUP_HANDOFF with BOTH members and their joint, routed by
//      the tractor's chunk. On ack=1 the zone lets go of BOTH at once.
//   D. A group handed IN (ack=0 from the head) is adopted whole: both members appear, and when its
//      root leaves again it goes out as a group again (the joint came with it).
// ─────────────────────────────────────────────────────────────────────────────────────────────────
#include "include/dgs/group.h"
#include "include/dgs/network.h"
#include "include/dgs/packet.h"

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
#include <mutex>
#include <set>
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

static const int kHead = 21801, kZoneUdp = 21802, kValTcp = 21803, kValUdp = 21804;
static uint32_t kTractor = 0, kTrailer = 0;   // assigned by the SERVER on PLACE (a client never picks a uuid)
static const uint32_t kDriver = 7777;

static std::atomic<bool> g_done{false};
static std::mutex g_mtx;
static std::vector<uint32_t> g_reassigns;              // uuids the zone tried to hand off ALONE
static std::vector<DGS::GroupHandoff> g_groups;        // group handoffs the zone sent
static std::atomic<int> g_zoneEntities{-1};
static std::atomic<int> g_zoneFd{-1};
static DGS::TCPSocket* g_headSock = nullptr;
static std::atomic<bool> g_ackGroups{true};

static void fakeHead(std::atomic<bool>& ready)
{
    DGS::TCPSocket s;
    g_headSock = &s;
    if (!s.listen(kHead)) { ready = true; return; }
    { timeval ta{}; ta.tv_usec = 200000; setsockopt(s.getSocketFD(), SOL_SOCKET, SO_RCVTIMEO, &ta, sizeof ta); }
    ready = true;
    std::vector<std::thread> conns;
    while (!g_done) {
        const int fd = s.accept();
        if (fd < 0) continue;
        conns.emplace_back([&s, fd] {
            DGS::Command cmd{};
            cmd.chunkSizeX = cmd.chunkSizeY = cmd.chunkSizeZ = 1000.0f;
            cmd.port = kZoneUdp;
            std::snprintf(cmd.addr, sizeof cmd.addr, "127.0.0.1");
            DGS::Packet pc; pc.pack(cmd);
            s.send(fd, pc.getRawData(), pc.getSize());
            timeval tv{}; tv.tv_usec = 200000; setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
            std::vector<uint8_t> buf(DGS::MAX_PACKET_SIZE);
            while (!g_done) {
                const int n = s.receive(fd, buf.data(), buf.size());
                if (n == 0) break;
                if (n < 0) continue;
                DGS::Packet p; p.setBuffer(buf.data(), (size_t)n);
                switch (p.getType()) {
                    case DGS::PKT_METRICS:
                        g_zoneFd = fd;
                        g_zoneEntities = (int)p.unpackServerMetrics().activeEntities;
                        break;
                    case DGS::PKT_REASSIGN: {
                        auto ra = p.unpackEntityReassign();
                        if (ra.ack == 0) { std::lock_guard<std::mutex> g(g_mtx); g_reassigns.push_back((uint32_t)ra.entityUuid); }
                        break;   // never answered: the zone keeps it and retries (not the subject)
                    }
                    case DGS::PKT_GROUP_HANDOFF: {
                        DGS::GroupHandoff gh;
                        if (!DGS::unpackGroupHandoff(p, gh)) break;
                        { std::lock_guard<std::mutex> g(g_mtx); g_groups.push_back(gh); }
                        if (g_ackGroups) {
                            DGS::GroupHandoff a; a.ack = 1; a.root = gh.root;
                            DGS::Packet pa; DGS::packGroupHandoff(pa, a);
                            s.send(fd, pa.getRawData(), pa.getSize());
                        }
                        break;
                    }
                    default: break;
                }
            }
            s.closeClient(fd);
        });
    }
    for (auto& t : conns) t.join();
}

static pid_t spawn(const char* bin, const std::vector<std::pair<std::string, std::string>>& env)
{
    std::fflush(stdout);
    const pid_t p = fork();
    if (p != 0) return p;
    if (!std::getenv("GROUP_E2E_VERBOSE")) { std::freopen("/dev/null", "w", stdout); std::freopen("/dev/null", "w", stderr); }
    for (const auto& [k, v] : env) setenv(k.c_str(), v.c_str(), 1);
    char tmpl[] = "/tmp/dgs_group_XXXXXX";
    if (const char* d = mkdtemp(tmpl)) { if (chdir(d) != 0) {} }
    execl(bin, bin, (char*)nullptr);
    _exit(127);
}
static void stop(pid_t p) { if (p > 0) { kill(p, SIGTERM); waitpid(p, nullptr, 0); } }

static uint32_t g_req = 1;
/// Sends an action and returns {verdict, uuid}: verdict 1/0 from the zone's PKT_ACTION_ACK, or -1 if
/// none came (the zone's own pre-checks reject WITHOUT an ack — same as for every other verb).
static std::pair<int, uint32_t> act(DGS::UDPSocket& u, uint16_t kind, uint32_t target, int32_t chunkX, float x,
                                    const void* data = nullptr, uint16_t n = 0)
{
    DGS::ActionRequest a{};
    a.requestId = g_req++; a.actor = kDriver; a.action = kind; a.target = target;
    a.chunkX = chunkX; a.chunkY = 5; a.chunkZ = 5;
    a.pos[0] = x; a.pos[2] = 500.0f;
    if (data && n) { std::memcpy(a.data, data, n); a.dataSize = n; }
    DGS::Packet p; p.pack(a);
    u.send("127.0.0.1", kZoneUdp, p.getRawData(), p.getSize());
    std::vector<uint8_t> buf(DGS::MAX_PACKET_SIZE); std::string from; int port = 0;
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < until) {
        const int r = u.receive(buf.data(), buf.size(), from, port);
        if (r <= 0 || buf[0] != DGS::PKT_ACTION_ACK) continue;
        DGS::Packet pr; pr.setBuffer(buf.data(), (size_t)r);
        DGS::ActionAck ack{};
        if (pr.tryUnpackActionAck(ack) && ack.requestId == a.requestId) return { ack.accepted, ack.uuid };
    }
    return { -1, 0 };
}
static int place(DGS::UDPSocket& u, const char* what, float x, uint32_t& uuid)
{
    auto r = act(u, DGS::ACTION_PLACE, 0, 5, x, what, (uint16_t)std::strlen(what));
    uuid = r.second; return r.first;
}
static int move(DGS::UDPSocket& u, uint32_t uuid, int32_t chunkX, float x) { return act(u, DGS::ACTION_MOVE, uuid, chunkX, x).first; }
static int join(DGS::UDPSocket& u, uint32_t a, uint32_t b) { return act(u, DGS::ACTION_JOIN, a, 5, 0, &b, 4).first; }

static size_t countReassign(uint32_t uuid) { std::lock_guard<std::mutex> g(g_mtx); size_t n = 0; for (auto u : g_reassigns) n += (u == uuid); return n; }
static size_t groupCount() { std::lock_guard<std::mutex> g(g_mtx); return g_groups.size(); }

int main(int argc, char** argv)
{
    signal(SIGPIPE, SIG_IGN);
    char az[PATH_MAX], av[PATH_MAX], as[PATH_MAX];
    const char* zone = realpath(argc > 1 ? argv[1] : "./build/zone_node", az);
    const char* val  = realpath(argc > 2 ? argv[2] : "./build/validador_node", av);
    const char* so   = realpath(argc > 3 ? argv[3] : "./build/stub_rules_actions.so", as);
    if (!zone || !val || !so) { std::printf("usage: group_handoff_e2e zone validator stub_rules_actions.so\n"); return 2; }
    unsetenv("DGS_TLS_CERT"); unsetenv("DGS_TLS_KEY"); unsetenv("DGS_TLS_CA");   // the fake head is plain

    std::atomic<bool> ready{false};
    std::thread head(fakeHead, std::ref(ready));
    while (!ready) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const pid_t v = spawn(val, { { "VALIDADOR_TCP_PORT", std::to_string(kValTcp) }, { "VALIDADOR_UDP_PORT", std::to_string(kValUdp) },
                                 { "HEAD_SERVER_HOST", "127.0.0.1" }, { "HEAD_SERVER_PORT", std::to_string(kHead) },
                                 { "PERSISTENCE_HOST", "127.0.0.1" }, { "PERSISTENCE_PORT", "21806" }, { "GAME_MODULE_SO", so } });
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    const pid_t z = spawn(zone, { { "ZONE_UDP_PORT", std::to_string(kZoneUdp) }, { "HEAD_SERVER_HOST", "127.0.0.1" },
                                  { "HEAD_SERVER_PORT", std::to_string(kHead) }, { "VALIDATOR_HOST", "127.0.0.1" },
                                  { "VALIDATOR_TCP_PORT", std::to_string(kValTcp) }, { "SOCIAL_HOST", "127.0.0.1" },
                                  { "SOCIAL_TCP_PORT", "21805" }, { "PERSISTENCE_HOST", "127.0.0.1" }, { "PERSISTENCE_PORT", "21806" },
                                  { "WORLD_HOST", "127.0.0.1" }, { "CLIENT_MAX_SPEED_MPS", "1000000" },
                                  { "CHUNK_X_MIN", "0" }, { "CHUNK_X_MAX", "9" }, { "CHUNK_Y_MIN", "0" }, { "CHUNK_Y_MAX", "9" },
                                  { "CHUNK_Z_MIN", "0" }, { "CHUNK_Z_MAX", "9" }, { "CHUNK_SIZE_X", "1000.0" },
                                  { "CHUNK_SIZE_Y", "1000.0" }, { "CHUNK_SIZE_Z", "1000.0" }, { "ENTITY_LEASE_MS", "60000" },
                                  { "HANDOFF_RETRY_MS", "300" }, { "ZONE_PERSIST_MS", "0" }, { "GAME_MODULE_SO", "" } });

    DGS::UDPSocket driver;
    driver.bind(0);
    { timeval tv{}; tv.tv_usec = 50000; setsockopt(driver.getSocketFD(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv); }
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));   // zone up, validator linked
    // A vehicle is a WORLD OBJECT (the zone turns anything a client reports about ITSELF into a
    // player): placed, so the server assigns its uuid and vouches for it.
    const int pt = place(driver, "tractora", 100.0f, kTractor);
    const int pr = place(driver, "semirremolque", 110.0f, kTrailer);
    for (int i = 0; i < 30 && g_zoneEntities.load() != 2; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    check(pt == 1 && pr == 1 && kTractor && kTrailer && g_zoneEntities.load() == 2, "the tractor and the trailer are placed as world objects");

    // ── B (counter-proof first): NOT joined, the trailer leaving alone is handed off alone ──
    move(driver, kTrailer, 12, 110.0f);
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    check(countReassign(kTrailer) > 0, "B · counter-proof: NOT joined, the trailer out of the zone IS handed off on its own");
    move(driver, kTrailer, 5, 600.0f);   // back in, 500 m from the tractor

    // ── A ──
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    check(join(driver, kTractor, kTrailer) != 1, "A · counter-proof: JOIN with the trailer 500 m away is NOT accepted");
    move(driver, kTrailer, 5, 110.0f);
    check(join(driver, kTractor, kTrailer) == 1, "A · JOIN(tractor, trailer) 10 m apart is ACCEPTED");

    // ── B ──
    { std::lock_guard<std::mutex> g(g_mtx); g_reassigns.clear(); }
    move(driver, kTrailer, 12, 110.0f);
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    check(countReassign(kTrailer) == 0 && groupCount() == 0, "B · JOINED, the trailer out of the zone is NOT handed off alone");

    // ── C ──
    move(driver, kTractor, 12, 100.0f);
    for (int i = 0; i < 30 && groupCount() == 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    DGS::GroupHandoff gh;
    { std::lock_guard<std::mutex> g(g_mtx); if (!g_groups.empty()) gh = g_groups.front(); }
    std::set<uint32_t> ids; for (const auto& m : gh.members) ids.insert(m.uuid);
    std::printf("    group handoff: root %u, %zu members, %zu joints, chunk X %d\n", gh.root, gh.members.size(), gh.joints.size(), gh.chunkX);
    check(groupCount() >= 1 && gh.root == kTractor, "C · the tractor (root) leaving sends a PKT_GROUP_HANDOFF");
    check(ids.count(kTractor) && ids.count(kTrailer) && gh.joints.size() == 1, "C · ...carrying BOTH members and their joint");
    check(gh.chunkX == 12, "C · ...routed by the ROOT's chunk");
    check(countReassign(kTractor) == 0 && countReassign(kTrailer) == 0, "C · and neither went out as a single-entity REASSIGN");
    for (int i = 0; i < 30 && g_zoneEntities.load() != 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    check(g_zoneEntities.load() == 0, "C · on ack=1 the zone let go of BOTH (0 entities)");

    // ── D ── a group handed IN
    {
        DGS::GroupHandoff in; in.ack = 0; in.root = 6001; in.chunkX = 5; in.chunkY = 5; in.chunkZ = 5;
        for (uint32_t u : { 6001u, 6002u }) {
            DGS::EntityTransfer e{}; e.uuid = u; e.type = DGS::ENT_NPC; e.state = DGS::STATE_WORLD_OWNED;
            e.chunkX = 5; e.chunkY = 5; e.chunkZ = 5; e.pos[0] = (u == 6001u) ? 200.0f : 210.0f; e.pos[2] = 500.0f;
            in.members.push_back(e);
        }
        in.joints.push_back({ 6001, 6002 });
        DGS::Packet p; DGS::packGroupHandoff(p, in);
        if (g_zoneFd.load() >= 0) g_headSock->send(g_zoneFd.load(), p.getRawData(), p.getSize());
        for (int i = 0; i < 30 && g_zoneEntities.load() != 2; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        check(g_zoneEntities.load() == 2, "D · a group handed IN is adopted whole (2 entities)");
        // Its root leaves: it must go out as a group again (the joint came with it). The fake head is
        // the only one who can move it — the zone has no client for it — so it re-sends the group with
        // the root out of bounds.
        { std::lock_guard<std::mutex> g(g_mtx); g_groups.clear(); }
        in.members[0].chunkX = 12;
        DGS::Packet p2; DGS::packGroupHandoff(p2, in);
        g_headSock->send(g_zoneFd.load(), p2.getRawData(), p2.getSize());
        for (int i = 0; i < 30 && groupCount() == 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        DGS::GroupHandoff out;
        { std::lock_guard<std::mutex> g(g_mtx); if (!g_groups.empty()) out = g_groups.front(); }
        check(out.root == 6001 && out.members.size() == 2 && out.joints.size() == 1,
              "D · and its root leaving sends it out as a GROUP again (the joint travelled with it)");
    }

    g_done = true;
    stop(z); stop(v);
    head.join();
    std::printf("\n== group_handoff_e2e: %d OK · %d FAILED ==\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
