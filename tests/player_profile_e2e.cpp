// player_profile_e2e — what a GAME keeps about a player reaches the database untouched, and only its owner's.
//
// client (ticket + bytes) -> social node, player port -> persistence -> Mongo `player_profiles.data`.
// dgs does not know what the bytes mean, so the test uses some that mean nothing.
//   A. they arrive exactly as sent, and others replace them without adding a row;
//   B. a forged ticket writes nothing; saying nothing, or too much, leaves what there was.
#include "include/dgs/network.h"
#include "include/dgs/packet.h"
#include "include/dgs/ticket.h"

#include <bsoncxx/builder/stream/document.hpp>
#include <mongocxx/client.hpp>
#include <mongocxx/instance.hpp>
#include <mongocxx/uri.hpp>

#include <climits>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

using bsoncxx::builder::stream::document;
static int g_pass = 0, g_fail = 0;
static void check(bool ok, const char* m) { ok ? ++g_pass : ++g_fail; std::printf("  [%s] %s\n", ok ? "ok" : "FAIL", m); std::fflush(stdout); }
static void ms(int n) { std::this_thread::sleep_for(std::chrono::milliseconds(n)); }
static const char* kSocial = "21691"; static const char* kPlayer = "21692"; static const char* kPers = "21693";

static pid_t spawn(const char* path)
{
    std::fflush(stdout);
    const pid_t p = fork();
    if (p != 0) return p;
    char dir[] = "/tmp/dgs_profile_XXXXXX";
    if (!mkdtemp(dir) || chdir(dir) != 0) _exit(126);
    if (!std::getenv("PLAYER_PROFILE_VERBOSE") && !std::freopen("/dev/null", "w", stdout)) _exit(126);
    execl(path, path, (char*)nullptr);
    _exit(127);
}
static void present(const std::string& ticket, const std::string& profile)
{
    DGS::TCPSocket s; s.setPlayerFacing(true);
    if (!s.connect("127.0.0.1", std::atoi(kPlayer), 1000)) { check(false, "the player port answers"); return; }
    DGS::Packet p; p.clear(); p.write<DGS::PacketType>(DGS::PKT_PLAYER_AUTH); p.writeString(ticket);
    if (!profile.empty()) p.writeString(profile);          // by hand: a client that does not respect the limit
    s.send(s.getSocketFD(), p.getRawData(), p.getSize());
    ms(400);
}

int main(int argc, char** argv)
{
    signal(SIGPIPE, SIG_IGN);
    char as[PATH_MAX], ap[PATH_MAX];
    if (argc < 3 || !realpath(argv[1], as) || !realpath(argv[2], ap)) { std::printf("usage: player_profile_e2e social persistence\n"); return 2; }

    const std::string host = std::getenv("MONGO_HOST") ? std::getenv("MONGO_HOST") : "127.0.0.1", port = std::getenv("MONGO_PORT") ? std::getenv("MONGO_PORT") : "27017";
    { DGS::TCPSocket probe;
      if (!probe.connect(host, std::atoi(port.c_str()), 1000)) {
          std::printf("  SKIPPED: needs a live Mongo at %s:%s\n", host.c_str(), port.c_str());
          return std::getenv("DGS_REQUIRE_MONGO") || g_fail ? 1 : 0;
      } }
    const std::string uri = "mongodb://" + host + ":" + port, db = "dgs_profile_test";
    const std::pair<const char*, std::string> env[] = {
        { "MONGO_URI", uri }, { "MONGO_DB", db }, { "PERSISTENCE_HOST", "127.0.0.1" }, { "PERSISTENCE_PORT", kPers },
        { "SOCIAL_TCP_PORT", kSocial }, { "SOCIAL_PLAYER_PORT", kPlayer }, { "SOCIAL_RESTORE_MS", "300" }, { "DGS_CLUSTER_SECRET", "player-profile-test" } };
    for (const auto& [k, v] : env) setenv(k, v.c_str(), 1);

    mongocxx::instance inst{};
    mongocxx::client mongo{mongocxx::uri{uri}};
    mongo[db].drop();
    const uint32_t ana = 5001, other = 5002;
    auto dataOf = [&](uint32_t uuid) -> std::string {
        document f{}; f << "uuid" << (int32_t)uuid;
        auto r = mongo[db]["player_profiles"].find_one(f.view());
        if (!r) return "(none)";
        const auto b = r->view()["data"].get_binary();
        return std::string(reinterpret_cast<const char*>(b.bytes), b.size);
    };

    const pid_t pers = spawn(ap); ms(1200);
    const pid_t social = spawn(as); ms(2500);
    const uint64_t soon = (uint64_t)time(nullptr) * 1000 + 60000;

    const std::string raw("\x00\xFF{any\n\x01", 8), full(DGS::MAX_PLAYER_PROFILE, '\xEE');
    present(DGS::makeTicket(ana, soon), raw);
    check(dataOf(ana) == raw, "A · the bytes arrive as they were sent, zeros and all");
    present(DGS::makeTicket(ana, soon), full);
    document f{}; f << "uuid" << (int32_t)ana;
    check(dataOf(ana) == full && mongo[db]["player_profiles"].count_documents(f.view()) == 1, "A · others replace them, up to the limit, in the same row");

    std::string forged = DGS::makeTicket(other, soon);
    forged.back() = forged.back() == '0' ? '1' : '0';
    present(forged, "x");
    check(dataOf(other) == "(none)", "B · a forged ticket writes nothing");
    present(DGS::makeTicket(ana, soon), "");
    present(DGS::makeTicket(ana, soon), full + "x");
    check(dataOf(ana) == full, "B · saying nothing, or too much, keeps what there was");
    present(DGS::makeTicket(other, soon), "y");
    check(dataOf(other) == "y" && dataOf(ana) == full, "B · counter-proof: with a good ticket it does, and only its own");

    for (pid_t p : { social, pers }) { kill(p, SIGTERM); waitpid(p, nullptr, 0); }
    mongo[db].drop();
    std::printf("\n== player_profile_e2e: %d OK · %d FAILED ==\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
