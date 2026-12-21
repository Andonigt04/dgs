// ─────────────────────────────────────────────────────────────────────────────────────────────────
// login_e2e — the real login (login_node): accounts, passwords, throttling, sessions, tickets.
//
//   A. register → 201; same name again → 409; a 3-char password → 400.
//   B. right password → 200 with a session, a ticket the cluster can VERIFY (same uuid), and a UDP
//      session key; logging in again gives the SAME session (it is the account, not a counter).
//   C. wrong password → 401; unknown user → 401 with the same body (no user enumeration).
//   D. after a failure the account is locked for a while → 429 even with the right password.
//   E. --add-user creates an account from stdin that can log in; the store survives a restart.
//   G. the password can be changed only with the current one; --set-password does it for who forgot it.
//   F. a body with quotes in the password is handled as data, not as JSON.
// ─────────────────────────────────────────────────────────────────────────────────────────────────
#include "include/dgs/ticket.h"

#include <httplib.h>
#include <signal.h>
#include <sys/wait.h>
#include <limits.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

static int g_pass = 0, g_fail = 0;
static void check(bool ok, const char* msg)
{
    if (ok) { ++g_pass; std::printf("  [ok]   %s\n", msg); }
    else    { ++g_fail; std::printf("  [FAIL] %s\n", msg); }
    std::fflush(stdout);
}

static const int kPort = 21811;
static std::string g_store;

static pid_t spawnLogin(const char* bin)
{
    std::fflush(stdout);
    const pid_t p = fork();
    if (p != 0) return p;
    if (!std::getenv("LOGIN_E2E_VERBOSE")) { std::freopen("/dev/null", "w", stdout); std::freopen("/dev/null", "w", stderr); }
    setenv("LOGIN_PORT", std::to_string(kPort).c_str(), 1);
    setenv("LOGIN_HOST", "127.0.0.1", 1);
    setenv("LOGIN_ACCOUNTS", g_store.c_str(), 1);
    setenv("LOGIN_OPEN_REGISTRATION", "1", 1);
    execl(bin, bin, (char*)nullptr);
    _exit(127);
}
static void stop(pid_t p) { if (p > 0) { kill(p, SIGTERM); waitpid(p, nullptr, 0); } }

static httplib::Result post(const char* path, const std::string& body)
{
    httplib::Client c("127.0.0.1", kPort);
    c.set_connection_timeout(2, 0);
    return c.Post(path, body, "application/json");
}
static std::string creds(const std::string& u, const std::string& p) { return "{\"username\":\"" + u + "\",\"password\":\"" + p + "\"}"; }
static std::string field(const std::string& body, const char* k)
{
    const std::string key = std::string("\"") + k + "\":";
    size_t i = body.find(key);
    if (i == std::string::npos) return "";
    i += key.size();
    if (body[i] == '"') { const size_t e = body.find('"', i + 1); return body.substr(i + 1, e - i - 1); }
    size_t e = i; while (e < body.size() && (isdigit((unsigned char)body[e]))) ++e;
    return body.substr(i, e - i);
}

int main(int argc, char** argv)
{
    signal(SIGPIPE, SIG_IGN);
    char ab[PATH_MAX];
    const char* bin = realpath(argc > 1 ? argv[1] : "./build/login_node", ab);
    if (!bin) { std::printf("login_node not found\n"); return 2; }
    char tmpl[] = "/tmp/dgs_login_XXXXXX";
    g_store = std::string(mkdtemp(tmpl)) + "/accounts.db";
    setenv("DGS_CLUSTER_SECRET", "login-e2e-secret", 1);   // the login signs tickets with it; we verify
    setenv("DGS_UDP_MASTER", "login-e2e-master", 1);
    setenv("WORLD_PUBLIC_HOST", "world.florem.net,192.168.0.22", 1);   // optional DNS: handed out as is
    unsetenv("DGS_TLS_CERT"); unsetenv("DGS_TLS_KEY"); unsetenv("DGS_PLAYER_TLS_CERT"); unsetenv("DGS_PLAYER_TLS_KEY");

    pid_t l = spawnLogin(bin);
    for (int i = 0; i < 50; ++i) { httplib::Client c("127.0.0.1", kPort); if (c.Get("/api/health")) break; std::this_thread::sleep_for(std::chrono::milliseconds(100)); }

    // ── A ──
    auto r1 = post("/api/auth/register", creds("ana", "correct horse"));
    auto r2 = post("/api/auth/register", creds("ana", "otra clave larga"));
    auto r3 = post("/api/auth/register", creds("bea", "abc"));
    check(r1 && r1->status == 201, "A · register a new account → 201");
    check(r2 && r2->status == 409, "A · the same name again → 409");
    check(r3 && r3->status == 400, "A · a too-short password → 400");

    // ── B ──
    auto ok1 = post("/api/auth/login", creds("ana", "correct horse"));
    auto ok2 = post("/api/auth/login", creds("ana", "correct horse"));
    const std::string s1 = ok1 ? field(ok1->body, "session") : "", s2 = ok2 ? field(ok2->body, "session") : "";
    check(ok1 && ok1->status == 200 && !s1.empty() && s1 != "0", "B · right password → 200 with a session");
    check(s1 == s2, "B · the session is the ACCOUNT: the same uuid on every login");
    uint32_t who = 0;
    const uint64_t now = (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    check(ok1 && DGS::verifyTicket(field(ok1->body, "ticket"), now, who) && std::to_string(who) == s1,
          "B · the ticket verifies with the cluster secret and names that uuid");
    check(ok1 && field(ok1->body, "udpKey").size() == 64, "B · and a per-session UDP key comes with it");
    check(ok1 && field(ok1->body, "worldHost") == "world.florem.net,192.168.0.22",
          "B · WORLD_PUBLIC_HOST reaches the player as worldHost (name, then the IP fallback)");

    // ── C ──
    auto bad = post("/api/auth/login", creds("ana", "wrong one"));
    auto none = post("/api/auth/login", creds("nobody_here", "whatever1"));
    check(bad && bad->status == 401, "C · wrong password → 401");
    check(none && none->status == 401 && bad && none->body == bad->body, "C · unknown user → the SAME 401 (no user enumeration)");

    // ── D ──
    auto locked = post("/api/auth/login", creds("ana", "correct horse"));
    check(locked && locked->status == 429, "D · right after a failure the account is locked → 429 even with the right password");
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    auto after = post("/api/auth/login", creds("ana", "correct horse"));
    check(after && after->status == 200, "D · ...and opens again when the lockout (1 s after one failure) passes");

    // ── F ──
    auto q = post("/api/auth/register", creds("quote_user", "pa\\\"ss word\\\"x"));
    auto ql = post("/api/auth/login", creds("quote_user", "pa\\\"ss word\\\"x"));
    check(q && q->status == 201 && ql && ql->status == 200, "F · quotes in a password are data, not JSON");

    // ── G ──
    auto change = [](const std::string& u, const std::string& p, const std::string& n) {
        return post("/api/auth/password", "{\"username\":\"" + u + "\",\"password\":\"" + p + "\",\"newPassword\":\"" + n + "\"}"); };
    post("/api/auth/register", creds("gil", "first password"));
    auto g1 = change("gil", "first password", "short");
    auto g2 = post("/api/auth/password", creds("gil", "first password"));
    auto g3 = change("gil", "first password", "second password");
    auto g4 = post("/api/auth/login", creds("gil", "second password"));
    auto g5 = post("/api/auth/login", creds("gil", "first password"));
    auto g6 = change("gil", "second password", "third password");
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    auto g7 = change("gil", "first password", "third password");
    check(g1 && g1->status == 400 && g2 && g2->status == 400, "G · a short new password, or none → 400");
    check(g3 && g3->status == 200 && g4 && g4->status == 200 && g5 && g5->status == 401, "G · changed: the new one enters, the old one does not");
    check(g6 && g6->status == 429, "G · a locked account cannot change it either");
    check(g7 && g7->status == 401, "G · without the current one → 401");

    // ── E ──
    stop(l);
    {
        const std::string head = std::string("LOGIN_ACCOUNTS='") + g_store + "' '" + bin + "' --set-password ";
        check(std::system(("echo 'operator reset' | " + head + "gil >/dev/null 2>&1").c_str()) == 0 &&
              std::system(("echo 'operator reset' | " + head + "nobody >/dev/null 2>&1").c_str()) != 0, "G · --set-password, only for an account that exists");
    }
    {
        const std::string cmd = std::string("echo 'operator pass 1' | LOGIN_ACCOUNTS='") + g_store + "' '" + bin + "' --add-user ops_user >/dev/null 2>&1";
        check(std::system(cmd.c_str()) == 0, "E · --add-user creates an account from stdin");
    }
    l = spawnLogin(bin);
    for (int i = 0; i < 50; ++i) { httplib::Client c("127.0.0.1", kPort); if (c.Get("/api/health")) break; std::this_thread::sleep_for(std::chrono::milliseconds(100)); }
    auto e1 = post("/api/auth/login", creds("ops_user", "operator pass 1"));
    auto e2 = post("/api/auth/login", creds("ana", "correct horse"));
    auto g8 = post("/api/auth/login", creds("gil", "operator reset"));
    check(g8 && g8->status == 200, "G · and that password survives the restart");
    check(e1 && e1->status == 200, "E · that account logs in");
    check(e2 && e2->status == 200 && field(e2->body, "session") == s1, "E · the store survived a restart (same uuid for ana)");

    stop(l);
    std::printf("\n== login_e2e: %d OK · %d FAILED ==\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
