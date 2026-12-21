// ─────────────────────────────────────────────────────────────────────────────────────────────────
// player_stats_e2e — what a player has done reaches the database, and adds up.
//
//   1. the counter's rules, with no sockets;
//   2. players -> zone A -> persistence -> Mongo -> [zone A killed] -> zone B -> the SAME document.
//
// The second zone is the point: increments are used so that crossing zones needs no handoff.
// ─────────────────────────────────────────────────────────────────────────────────────────────────
#include "include/dgs/network.h"
#include "include/dgs/packet.h"
#include "include/dgs/item_tally.h"
#include "include/dgs/player_stats.h"

#include <bsoncxx/builder/basic/document.hpp>
#include <bsoncxx/builder/basic/kvp.hpp>
#include <mongocxx/client.hpp>
#include <mongocxx/instance.hpp>
#include <mongocxx/uri.hpp>

#include <limits.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

static int g_pass = 0, g_fail = 0;
static void check(bool ok, const char* msg)
{
    if (ok) ++g_pass; else ++g_fail;
    std::printf("  %s %s\n", ok ? "[ok]  " : "[FAIL]", msg);
    std::fflush(stdout);
}

static const int   kHeadPort = 21731, kPersPort = 21732, kZoneUdp = 21733;
static const char* kTestDb = "dgs_player_stats_test";
static std::atomic<bool> g_done{false};

static void rules()
{
    std::printf("-- the counter's rules\n");
    DGS::PlayerStatsDelta got{};
    int sends = 0;
    auto take = [&](const DGS::PlayerStatsDelta& d) { got = d; ++sends; return true; };

    { DGS::PlayerStatsCounter c;
      for (int i = 0; i <= 60; ++i) c.seen(1, 1000.0 + i * 1.5, 0, 0, 1000 + i * 100);
      c.flush(7000, take);
      check(got.playMs == 6000 && std::fabs(got.distanceM - 90.0) < 1e-6, "6 s walking 90 m are 6 s and 90 m");
      sends = 0; c.flush(7000, take);
      check(sends == 0, "what was taken is not sent twice"); }

    { DGS::PlayerStatsCounter c;
      for (int i = 0; i <= 6000; ++i) c.seen(1, 6.4e6 + (i % 2) * 0.05, 0, 0, 1000 + i * 16);
      c.flush(200000, take);
      check(got.distanceM == 0.0 && got.playMs == 96000, "trembling on the spot is time, not distance"); }

    { DGS::PlayerStatsCounter c;
      for (int i = 0; i <= 100; ++i) c.seen(1, 6.4e6 + i * 0.02, 0, 0, 1000 + i * 16);
      c.flush(5000, take);
      check(got.distanceM > 1.4 && got.distanceM <= 2.001, "slow steps far from the origin still add up"); }

    { DGS::PlayerStatsCounter c;
      c.seen(1, 0, 0, 0, 1000); c.seen(1, 5000, 0, 0, 1000 + 60000); c.seen(1, 5001, 0, 0, 1000 + 60100);
      c.flush(61100, take);
      check(got.playMs == 100 && std::fabs(got.distanceM - 1.0) < 1e-6, "an absence is neither time nor distance"); }

    { DGS::PlayerStatsCounter c;
      c.placed(9); c.placed(9); c.removed(9);
      c.flush(1, [](const DGS::PlayerStatsDelta&) { return false; });
      c.placed(9);
      c.flush(100000, take);
      check(got.placed == 3 && got.removed == 1, "a database that is down delays the count, it does not lose it");
      check(c.size() == 0, "a player who left is forgotten once settled"); }
}

static void fakeHead(std::atomic<bool>& ready)
{
    DGS::TCPSocket s;
    const bool ok = s.listen(kHeadPort);
    timeval ta{}; ta.tv_usec = 200000;
    if (ok) setsockopt(s.getSocketFD(), SOL_SOCKET, SO_RCVTIMEO, &ta, sizeof(ta));
    ready = true;
    while (ok && !g_done)
    {
        const int fd = s.accept();
        if (fd < 0) { std::this_thread::sleep_for(std::chrono::milliseconds(20)); continue; }
        DGS::Command cmd{};
        cmd.chunkSizeX = cmd.chunkSizeY = cmd.chunkSizeZ = 1000.0f;
        cmd.port = kZoneUdp;
        std::snprintf(cmd.addr, sizeof(cmd.addr), "127.0.0.1");
        DGS::Packet p; p.pack(cmd);
        s.send(fd, p.getRawData(), p.getSize());
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &ta, sizeof(ta));
        uint8_t buf[8192];
        while (!g_done && s.receive(fd, buf, sizeof(buf)) != 0) {}
        s.closeClient(fd);
    }
}

static pid_t spawn(const char* bin, const std::string& uri)
{
    std::fflush(stdout);
    const pid_t p = fork();
    if (p != 0) return p;
    if (!std::getenv("STATS_E2E_VERBOSE")) std::freopen("/dev/null", "w", stdout);
    auto env = [](const char* k, const std::string& v) { setenv(k, v.c_str(), 1); };
    env("MONGO_URI", uri); env("MONGO_DB", kTestDb);
    env("PERSISTENCE_HOST", "127.0.0.1"); env("PERSISTENCE_PORT", std::to_string(kPersPort));
    env("HEAD_SERVER_HOST", "127.0.0.1"); env("HEAD_SERVER_PORT", std::to_string(kHeadPort));
    env("ZONE_UDP_PORT", std::to_string(kZoneUdp));
    env("VALIDATOR_HOST", "127.0.0.1"); env("VALIDATOR_TCP_PORT", "21739");
    env("SOCIAL_HOST", "127.0.0.1");    env("SOCIAL_TCP_PORT", "21740");
    for (const char* a : { "X", "Y", "Z" })
    {
        env((std::string("CHUNK_") + a + "_MIN").c_str(), "0");
        env((std::string("CHUNK_") + a + "_MAX").c_str(), "100");
        env((std::string("CHUNK_SIZE_") + a).c_str(), "1000.0");
    }
    env("ZONE_RESTORE", "0"); env("ZONE_PERSIST_MS", "0"); env("ZONE_STATS_MS", "300");
    env("GAME_MODULE_SO", "");
    char tmpl[] = "/tmp/dgs_stats_XXXXXX";
    if (const char* d = mkdtemp(tmpl)) { if (chdir(d) != 0) {} }
    execl(bin, bin, (char*)nullptr);
    _exit(127);
}
static void stop(pid_t p) { if (p > 0) { kill(p, SIGTERM); waitpid(p, nullptr, 0); } }

/// Walks `uuid` for `ms` at 5 m/s, from `x`. @return where it ended.
static double walk(DGS::UDPSocket& udp, uint32_t uuid, double x, int ms)
{
    for (int t = 0; t < ms; t += 50)
    {
        DGS::EntityTransfer e{};
        e.uuid = uuid; e.type = DGS::ENT_PLAYER;
        e.chunkX = e.chunkY = e.chunkZ = 50;
        e.pos[0] = (float)(x += 0.25);
        DGS::Packet p; p.pack(e);
        udp.send("127.0.0.1", kZoneUdp, p.getRawData(), p.getSize());
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return x;
}

/// Says that `uuid` got `n` of something; `number` is the message's.
static void obtain(DGS::UDPSocket& udp, uint32_t uuid, uint32_t number, uint16_t n, const std::string& kind)
{
    DGS::ActionRequest a{};
    a.requestId = number; a.actor = uuid; a.action = DGS::ACTION_OBTAIN;
    std::memcpy(a.data, &number, 4); std::memcpy(a.data + 4, &n, 2); std::memcpy(a.data + 6, kind.data(), kind.size());
    a.dataSize = (uint16_t)(6 + kind.size());
    DGS::Packet p; p.pack(a);
    udp.send("127.0.0.1", kZoneUdp, p.getRawData(), p.getSize());
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
}
static int64_t obtained(mongocxx::client& m, const char* kind)
{
    using bsoncxx::builder::basic::kvp; using bsoncxx::builder::basic::make_document;
    auto d = m[kTestDb]["items_obtained"].find_one(make_document(kvp("_id", kind)));
    return d ? d->view()["n"].get_int64().value : 0;
}

struct Row { bool found = false; double playMs = 0, distanceM = 0; int64_t first = 0, last = 0; };
static Row rowOf(mongocxx::client& m, uint32_t uuid)
{
    using bsoncxx::builder::basic::kvp; using bsoncxx::builder::basic::make_document;
    Row r;
    auto d = m[kTestDb]["player_stats"].find_one(make_document(kvp("uuid", (int32_t)uuid)));
    if (!d) return r;
    auto v = d->view();
    r.found = true;
    r.playMs = (double)v["playMs"].get_int64().value; r.distanceM = v["distanceM"].get_double().value;
    r.first = v["firstSeenMs"].get_int64().value;     r.last = v["lastSeenMs"].get_int64().value;
    return r;
}

int main(int argc, char** argv)
{
    signal(SIGPIPE, SIG_IGN);
    rules();

    if (argc < 3) { std::printf("usage: player_stats_e2e <zone_node> <persistance_node>\n"); return 2; }
    char zone[PATH_MAX], pers[PATH_MAX];
    if (!realpath(argv[1], zone) || !realpath(argv[2], pers)) { std::printf("no binaries\n"); return 2; }
    const char* host = DGS::envOr("MONGO_HOST", "127.0.0.1");
    const int   port = std::atoi(DGS::envOr("MONGO_PORT", "27017"));
    const std::string uri = "mongodb://" + std::string(host) + ":" + std::to_string(port);
    {
        DGS::TCPSocket probe;
        if (!probe.connect(host, port, 1000))
        {
            std::printf("  SKIPPED: the second half needs a live Mongo at %s:%d\n", host, port);
            if (std::getenv("DGS_REQUIRE_MONGO")) check(false, "DGS_REQUIRE_MONGO is set and no database answered");
            return g_fail ? 1 : 0;
        }
    }

    std::printf("-- zone -> persistence -> database\n");
    mongocxx::instance inst{};
    mongocxx::client   mongo{mongocxx::uri{uri}};
    mongo[kTestDb].drop();   // this test's own database

    std::atomic<bool> ready{false};
    std::thread head(fakeHead, std::ref(ready));
    while (!ready) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const pid_t persP = spawn(pers, uri);
    for (int i = 0; i < 300; ++i)
    {
        DGS::TCPSocket t; if (t.connect("127.0.0.1", kPersPort)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }

    DGS::UDPSocket udp; udp.bind(0);
    pid_t z = spawn(zone, uri);
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    double x = walk(udp, 7001, 100.0, 3000);
    walk(udp, 7002, 100.0, 500);
    obtain(udp, 7001, 1, 5, "wood"); obtain(udp, 7001, 1, 5, "wood");   // the second is the same message, repeated
    obtain(udp, 7002, 1, 7, "wood"); obtain(udp, 7001, 2, 1, "axe");
    obtain(udp, 7001, 3, 60000, "gold"); obtain(udp, 7001, 4, 1, "$where"); obtain(udp, 7001, 5, 1, std::string(60, 'x'));
    std::this_thread::sleep_for(std::chrono::milliseconds(900));
    stop(z);
    check(obtained(mongo, "wood") == 12 && obtained(mongo, "axe") == 1, "what two players obtain adds up, and a repeated message counts once");
    check(mongo[kTestDb]["items_obtained"].count_documents({}) == 2, "absurd amounts and names are not counted");
    const Row a = rowOf(mongo, 7001), other = rowOf(mongo, 7002);
    std::printf("    zone A: %.0f ms, %.2f m\n", a.playMs, a.distanceM);
    check(a.found && a.playMs > 2500 && a.playMs < 4000, "about 3 s of play");
    check(a.distanceM > 13.0 && a.distanceM <= 15.01, "about 15 m walked");
    check(other.found && other.distanceM < 3.0, "each player has its own numbers");

    z = spawn(zone, uri);
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    walk(udp, 7001, x, 2000);
    std::this_thread::sleep_for(std::chrono::milliseconds(900));
    stop(z);
    const Row b = rowOf(mongo, 7001);
    std::printf("    after zone B: %.0f ms, %.2f m\n", b.playMs, b.distanceM);
    check(b.playMs > a.playMs + 1500 && b.distanceM > a.distanceM + 8.0 && b.distanceM <= a.distanceM + 10.01,
          "ANOTHER zone adds to the same player, it does not replace");
    check(b.first == a.first && b.last > a.last, "first seen stays, last seen moves");
    check(rowOf(mongo, 7003).found == false, "somebody who never played has no row");

    stop(persP);
    g_done = true; head.join();
    mongo[kTestDb].drop();
    std::printf("\n== player_stats_e2e: %d OK · %d FAILED ==\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
