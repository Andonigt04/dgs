// ─────────────────────────────────────────────────────────────────────────────────────────────────
// `social_node` — 221 lines without a test. It is the social plane: chat, guilds, accounts and bans.
//
// It is not a plain repeater, which is why it has to be tested with PAIRS that refute each other. Four
// of its rules, each with its opposite case:
//
//   1. it fans out to subscribers, BUT NOT to the sender  (otherwise everyone would hear themselves)
//   2. it limits to 2 messages/s PER UUID                 (counterpart: another uuid in the same window
//                                                          DOES pass, or it would be a global drop, not
//                                                          an anti-spam)
//   3. it does not route the LOCAL channel, the zone does (counterpart: the guild channel DOES go out)
//   4. it persists deltas and the chat it DELIVERED       (counterpart: what it dropped is not kept)
//
// Each rule alone is indistinguishable from a malfunction: "nothing arrives" passes (1), (3) and (4) at
// once. The counterparts are what separate "it works" from "it is dead".
// ─────────────────────────────────────────────────────────────────────────────────────────────────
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

static const int kSocialPort = 21491;
static const int kPersPort   = 21492;

static std::atomic<bool> g_done{false};
static std::atomic<int>  g_persChats{0};    // chats that reached persistence
static std::atomic<bool> g_drop{false};      // the persistence node restarts: it hangs up, once
static std::atomic<int>  g_persDeltas{0};   // social deltas persisted

static void fakePersistence(std::atomic<bool>& ready)
{
    DGS::TCPSocket s;
    if (!s.listen(kPersPort)) { ready = true; return; }
    { timeval ta{}; ta.tv_usec = 200000;
      setsockopt(s.getSocketFD(), SOL_SOCKET, SO_RCVTIMEO, &ta, sizeof(ta)); }
    ready = true;
    while (!g_done) {
        const int fd = s.accept();
        if (fd < 0) { std::this_thread::sleep_for(std::chrono::milliseconds(20)); continue; }
        uint8_t buf[8192];
        timeval tv{}; tv.tv_usec = 200000;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        while (!g_done) {
            if (g_drop.exchange(false)) break;
            const int n = s.receive(fd, buf, sizeof(buf));
            if (n <= 0) continue;
            DGS::Packet r; r.setBuffer(buf, n);
            if (r.getType() == DGS::PKT_CHAT)              ++g_persChats;
            else if (r.getType() == DGS::PKT_SOCIAL_DELTA) ++g_persDeltas;
            else if (r.getType() == DGS::PKT_SOCIAL_QUERY) {
                // ⚠️ THE FAKE HAS TO ANSWER. The social node asks for its stored state on start-up and
                // does not accept subscribers until it has it — serving during that window would mean
                // telling a zone "nobody is banned". A stub that stays silent is a database that never
                // answers, so the node quite correctly waited out its deadline and this test's 1.5 s
                // expectations expired first. An empty answer is still an answer: a bare PKT_NONE.
                DGS::Packet end; end.pack(DGS::PKT_NONE);
                s.send(fd, end.getRawData(), end.getSize());
            }
        }
        s.closeClient(fd);
    }
}

static void sendChat(DGS::TCPSocket& s, uint32_t uuid, uint8_t channel, const char* text)
{
    DGS::ChatMessage c{};
    c.uuid = uuid;
    c.channel = channel;
    std::snprintf(c.username, sizeof(c.username), "u%u", uuid);
    std::snprintf(c.text, sizeof(c.text), "%s", text);
    DGS::Packet p; p.pack(c);
    s.send(s.getSocketFD(), p.getRawData(), p.getSize());
}

/// Reads ONE packet with a deadline. @return the type, or -1 if nothing arrives.
static int receiveType(DGS::TCPSocket& s, int msLimit, DGS::Packet& out)
{
    timeval tv{}; tv.tv_sec = msLimit / 1000; tv.tv_usec = (msLimit % 1000) * 1000;
    setsockopt(s.getSocketFD(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    uint8_t buf[8192];
    const int n = s.receive(s.getSocketFD(), buf, sizeof(buf));
    if (n <= 0) return -1;
    out.setBuffer(buf, n);
    return (int)out.getType();
}

int main(int argc, char** argv)
{
    signal(SIGPIPE, SIG_IGN);

    char abs[PATH_MAX];
    const char* argPath  = (argc > 1) ? argv[1] : "./build/social_node";
    const char* nodePath = realpath(argPath, abs) ? abs : argPath;

    std::atomic<bool> pl{false};
    std::thread tp(fakePersistence, std::ref(pl));
    while (!pl) std::this_thread::sleep_for(std::chrono::milliseconds(10));

    const pid_t pid = fork();
    if (pid < 0) { std::printf("[FAIL] fork\n"); g_done = true; tp.join(); return 1; }
    if (pid == 0) {
        if (!std::getenv("SOCIAL_E2E_VERBOSE")) std::freopen("/dev/null", "w", stdout);
        setenv("SOCIAL_TCP_PORT",  std::to_string(kSocialPort).c_str(), 1);
        setenv("PERSISTENCE_HOST", "127.0.0.1", 1);
        setenv("PERSISTENCE_PORT", std::to_string(kPersPort).c_str(), 1);
        char tmpl[] = "/tmp/dgs_social_XXXXXX";
        if (const char* d = mkdtemp(tmpl)) { if (chdir(d) != 0) {} }
        execl(nodePath, nodePath, (char*)nullptr);
        _exit(127);
    }

    // Three players: A and B share a guild, C does not. C is the counter-proof.
    DGS::TCPSocket A, B, C;
    bool up = false;
    for (int i = 0; i < 200 && !up; ++i) {
        if (A.connect("127.0.0.1", kSocialPort) && B.connect("127.0.0.1", kSocialPort)
            && C.connect("127.0.0.1", kSocialPort)) up = true;
        else std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    check(up, "the social node accepts three subscribers");

    if (up) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        DGS::Packet rec;

        // ── Guild membership, and who is on which connection ────────────────────────────────
        // Two things have to be true before B can hear A's guild chat: they share a guild, and B has SPOKEN
        // at least once (the social node learns who is behind a connection from the chat it sends; an unknown
        // connection is not given a guild's conversation). See docs/history/2026-09-07-guild-chat-leak.md
        {
            DGS::SocialDelta j{};
            j.kind = DGS::SOCIAL_GUILD_JOIN; j.scopeUuid = 100; j.targetUuid = 1;
            DGS::Packet pj; pj.pack(j);
            A.send(A.getSocketFD(), pj.getRawData(), pj.getSize());
            j.targetUuid = 2;
            DGS::Packet pj2; pj2.pack(j);
            A.send(A.getSocketFD(), pj2.getRawData(), pj2.getSize());
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }

        // B and C say who they are, the only way the node can learn it.
        sendChat(B, 2, DGS::CHAT_GLOBAL, "b is here");
        sendChat(C, 3, DGS::CHAT_GLOBAL, "c is here");
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        while (receiveType(A, 100, rec) != -1) {}   // drain what those two produced
        while (receiveType(B, 100, rec) != -1) {}
        while (receiveType(C, 100, rec) != -1) {}

        // (1) A speaks on the guild channel -> B, who shares the guild, receives it.
        sendChat(A, 1, DGS::CHAT_GUILD, "hello");
        const bool gotFirst = receiveType(B, 1500, rec) == DGS::PKT_CHAT;
        check(gotFirst, "a guild chat from A reaches B, who is in the guild");

        // ONLY UNPACK WHAT ARRIVED: unpacking unconditionally would throw on the first failure and abort the
        // process before the later checks run.
        const uint64_t seq1 = gotFirst ? rec.unpackChatMessage().seq : 0;

        // (1b) ...and it does NOT come back to A.
        // ⚠️ A SHORT DEADLINE, ON PURPOSE. Waiting here burns clock, and case (2) measures a 500 ms
        // window from the previous message: with a 600 ms wait the window had already elapsed and the
        // "anti-spam does not work" I was seeing was MINE, not the node's.
        check(receiveType(A, 250, rec) == -1, "the chat does NOT come back to the sender");

        // (2) A second message from the SAME uuid INSIDE the window -> dropped by the rate limit.
        sendChat(A, 1, DGS::CHAT_GUILD, "spam");
        check(receiveType(B, 400, rec) == -1,
              "a second chat from the SAME uuid within 500 ms is dropped (anti-spam)");

        // (2b) COUNTERPART: another uuid in the same window DOES pass. Without this, the previous case
        //      could simply mean "the node stopped fanning out".
        sendChat(A, 2, DGS::CHAT_GUILD, "another");
        const int t2 = receiveType(B, 1500, rec);
        check(t2 == DGS::PKT_CHAT, "another uuid in the SAME window does pass (the limit is per uuid)");
        if (t2 == DGS::PKT_CHAT) {
            const uint64_t seq2 = rec.unpackChatMessage().seq;
            std::printf("    chat channel seq: %llu -> %llu\n",
                        (unsigned long long)seq1, (unsigned long long)seq2);
            check(seq2 == seq1 + 1, "the channel's sequence number ADVANCES one at a time (anti-replay)");
        }

        // (3) LOCAL channel: routed by the zone through spatial interest, it does not go out here.
        sendChat(A, 3, DGS::CHAT_LOCAL, "local");
        check(receiveType(B, 600, rec) == -1,
              "the social node does not fan out the LOCAL channel (the owning zone does)");

        // (3b) WHO HEARS A GUILD, now that nothing is on a clock. ⚠️ The timing-sensitive stretch
        //      above must not be interrupted: the rate limit measures 500 ms between two messages, and
        //      a check that waits 400 ms for something that must NOT arrive spends most of that window.
        //      Putting these here cost me a red run to notice.
        std::this_thread::sleep_for(std::chrono::milliseconds(550));
        while (receiveType(B, 100, rec) != -1) {}
        while (receiveType(C, 100, rec) != -1) {}

        sendChat(A, 1, DGS::CHAT_GUILD, "for the guild");
        check(receiveType(B, 1500, rec) == DGS::PKT_CHAT,
              "a guild chat reaches the member who shares the guild");
        check(receiveType(C, 400, rec) == -1,
              "and NOT a player outside it (a guild's conversation is not fanned out to everybody)");

        // (3c) And the exclusion is about the CHANNEL, not about that player being broken.
        std::this_thread::sleep_for(std::chrono::milliseconds(550));
        sendChat(A, 1, DGS::CHAT_GLOBAL, "everyone");
        check(receiveType(C, 1500, rec) == DGS::PKT_CHAT,
              "a GLOBAL chat from the same sender DOES reach that same player");
        while (receiveType(B, 200, rec) != -1) {}   // it reached B too; leave the socket clean

        // (4) A social delta IS persisted... and reaches B.
        DGS::SocialDelta d{};
        d.targetUuid = 7; d.scopeUuid = 99; d.kind = 0; d.rank = 1;
        DGS::Packet pd; pd.pack(d);
        A.send(A.getSocketFD(), pd.getRawData(), pd.getSize());
        check(receiveType(B, 1500, rec) == DGS::PKT_SOCIAL_DELTA, "a social delta reaches B");

        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        check(g_persDeltas.load() >= 1, "the social delta DOES reach persistence");
        // (4b) The chat it delivered is kept (the website reads it); the spam and the local one are not.
        check(g_persChats.load() == 6, "the 6 chats delivered are persisted, the dropped ones are not");

        // (5) FRIENDS: only between friends, and only that friend hears it.
        while (receiveType(A, 100, rec) != -1) {}
        while (receiveType(B, 100, rec) != -1) {}
        while (receiveType(C, 100, rec) != -1) {}
        auto whisper = [](DGS::TCPSocket& s, uint32_t from, uint64_t to, uint8_t channel) {
            DGS::ChatMessage m{}; m.uuid = from; m.to = to; m.channel = channel;
            std::snprintf(m.text, sizeof(m.text), "psst");
            DGS::Packet pm; pm.pack(m); s.send(s.getSocketFD(), pm.getRawData(), pm.getSize());
        };
        whisper(A, 1, 3, DGS::CHAT_FRIEND);
        check(receiveType(C, 500, rec) == -1, "somebody who is not your friend cannot whisper to you");
        for (auto [x, y] : { std::pair<uint32_t, uint32_t>{ 1, 3 }, { 3, 1 } }) {
            DGS::SocialDelta fr{}; fr.kind = DGS::SOCIAL_FRIEND_ADD; fr.targetUuid = x; fr.scopeUuid = y;
            DGS::Packet pf; pf.pack(fr); A.send(A.getSocketFD(), pf.getRawData(), pf.getSize());
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        while (receiveType(B, 100, rec) != -1) {}
        while (receiveType(C, 100, rec) != -1) {}
        whisper(A, 1, 3, DGS::CHAT_FRIEND);
        check(receiveType(C, 1500, rec) == DGS::PKT_CHAT && rec.unpackChatMessage().to == 3, "a friend hears the whisper");
        check(receiveType(B, 400, rec) == -1, "and nobody else does");

        // (7) Persistence restarts. What is said (and decided) afterwards still has to be kept: before, the
        //     node never connected again and every guild, friendship and ban from then on was lost in silence.
        {
            const int before = g_persChats.load();
            g_drop = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(700));
            for (int i = 0; i < 3; ++i) { sendChat(A, 1, DGS::CHAT_GLOBAL, "after"); std::this_thread::sleep_for(std::chrono::milliseconds(550)); }
            std::this_thread::sleep_for(std::chrono::milliseconds(1500));
            check(g_persChats.load() == before + 3, "after persistence restarts, nothing that follows is lost");
            while (receiveType(B, 100, rec) != -1) {}
            while (receiveType(C, 100, rec) != -1) {}
        }

        // (6) ALLIANCES: a contract that does not exist is nobody's conversation.
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        whisper(A, 1, 12345, DGS::CHAT_ALLIANCE);
        check(receiveType(C, 400, rec) == -1 && receiveType(B, 200, rec) == -1, "no contract, no alliance chat");
        std::printf("    persistence  ·  deltas %d  ·  chats %d\n",
                    g_persDeltas.load(), g_persChats.load());
    }

    kill(pid, SIGTERM);
    waitpid(pid, nullptr, 0);
    g_done = true;
    tp.join();

    std::printf("\n== social_e2e: %d OK · %d FAILED ==\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
