// ─────────────────────────────────────────────────────────────────────────────────────────────────
// login_node — the front door, for real.
//
// Hands out what a client needs (a session, its UDP key, the group key, the world clock) — only to an
// account that proves its password (`tools/fake_login_api` is the test-only stand-in that accepts any).
// The session it issues is the ACCOUNT's identity, which the rest of the cluster enforces:
//   · the session id IS the account's uuid, and the UDP session key derived from it is what the zone
//     checks every uplink against (zone_node "WHO IS TALKING") — a player speaks only for itself;
//   · a TICKET (ticket.h) for the TCP player ports (social chat), signed with the cluster secret.
//
// Accounts: `LOGIN_ACCOUNTS` (default /var/lib/dgs/accounts.db), one line per account:
//     username uuid scrypt$N$r$p$<salt hex>$<hash hex>
// written whole to a temp file and renamed (a crash never leaves half a file). Passwords: scrypt
// (N=2^15, r=8, p=1, 16-byte random salt), compared in constant time. The uuid is random, stable for
// the account, and below 0x80000000 (the high bit is the world objects' space, see zone_node).
//
// Against guessing: per IP, 10 failures in 5 minutes → 429 for the rest of the window; per account,
// each failure doubles a lockout (1 s … 15 min). One answer for "no such user" and "wrong password".
//
//   POST /api/auth/login     {"email"|"username": "...", "password": "..."}  → 200 {session, keys…} | 401 | 429
//   POST /api/auth/register  same body → 201 | 409 | 400   (only with LOGIN_OPEN_REGISTRATION=1)
//   POST /api/auth/password  {name, "password": the current one, "newPassword"} → 200 | 400 | 401 | 429. Tickets
//                            already given out live on until they expire (12 h at most).
//   GET  /api/health
//   login_node --add-user <name>     (password on stdin) — the operator's way to create an account
//   login_node --set-password <name> (new password on stdin) — for who forgot it. A login node that is running keeps
//                            its accounts in memory: restart it afterwards (k8s/minipc/deploy.sh password does)
//
// TLS: HTTPS with DGS_PLAYER_TLS_CERT/KEY (else DGS_TLS_CERT/KEY). Without a certificate it serves
// plain HTTP and says so loudly — passwords then travel in clear: dev clusters only.
// ─────────────────────────────────────────────────────────────────────────────────────────────────
#include "include/dgs/metrics.h"
#include "include/dgs/ticket.h"
#include "include/dgs/types.h"

#include <httplib.h>
#include <openssl/evp.h>
#include <openssl/rand.h>

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>

namespace
{
    std::string hexOf(const uint8_t* p, size_t n)
    {
        static const char* h = "0123456789abcdef";
        std::string s;
        for (size_t i = 0; i < n; ++i) { s += h[p[i] >> 4]; s += h[p[i] & 0xF]; }
        return s;
    }
    bool unhex(const std::string& s, std::vector<uint8_t>& out)
    {
        if (s.size() % 2) return false;
        out.clear();
        for (size_t i = 0; i < s.size(); i += 2) {
            auto nib = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
            const int a = nib(s[i]), b = nib(s[i + 1]);
            if (a < 0 || b < 0) return false;
            out.push_back((uint8_t)(a << 4 | b));
        }
        return true;
    }
    uint64_t wallMs()
    {
        return (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
    }
    uint64_t monoMs()
    {
        return (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    // ── Passwords ───────────────────────────────────────────────────────────────────────────────
    constexpr uint64_t kN = 1u << 15, kR = 8, kP = 1;
    bool scryptHash(const std::string& pw, const uint8_t* salt, size_t saltN, uint64_t N, uint64_t r, uint64_t p,
                    uint8_t out[32])
    {
        return EVP_PBE_scrypt(pw.data(), pw.size(), salt, saltN, N, r, p, 64ull * 1024 * 1024, out, 32) == 1;
    }
    std::string makeHash(const std::string& pw)
    {
        uint8_t salt[16], h[32];
        if (RAND_bytes(salt, sizeof salt) != 1 || !scryptHash(pw, salt, sizeof salt, kN, kR, kP, h)) return "";
        return "scrypt$" + std::to_string(kN) + "$" + std::to_string(kR) + "$" + std::to_string(kP) + "$" +
               hexOf(salt, sizeof salt) + "$" + hexOf(h, sizeof h);
    }
    bool checkHash(const std::string& pw, const std::string& stored)
    {
        std::vector<std::string> f;
        std::stringstream ss(stored);
        for (std::string x; std::getline(ss, x, '$');) f.push_back(x);
        if (f.size() != 6 || f[0] != "scrypt") return false;
        std::vector<uint8_t> salt, want;
        if (!unhex(f[4], salt) || !unhex(f[5], want) || want.size() != 32) return false;
        uint8_t got[32];
        if (!scryptHash(pw, salt.data(), salt.size(), std::stoull(f[1]), std::stoull(f[2]), std::stoull(f[3]), got)) return false;
        return CRYPTO_memcmp(got, want.data(), 32) == 0;
    }
    /// What a failed lookup costs, so "no such user" takes as long as "wrong password".
    void dummyWork(const std::string& pw) { uint8_t salt[16] = {}, h[32]; scryptHash(pw, salt, 16, kN, kR, kP, h); }

    // ── Accounts ────────────────────────────────────────────────────────────────────────────────
    struct Account { uint32_t uuid = 0; std::string hash; };

    class Store
    {
    public:
        explicit Store(std::string path) : m_path(std::move(path)) {}
        bool load()
        {
            std::ifstream in(m_path);
            if (!in) return true;   // no file yet = no accounts
            for (std::string line; std::getline(in, line);) {
                std::istringstream ls(line);
                std::string name, hash; uint32_t uuid = 0;
                if (ls >> name >> uuid >> hash && validName(name) && uuid) m_acc[name] = { uuid, hash };
            }
            return true;
        }
        bool find(const std::string& name, Account& out)
        {
            std::lock_guard<std::mutex> g(m_mtx);
            auto it = m_acc.find(name);
            if (it == m_acc.end()) return false;
            out = it->second; return true;
        }
        /// 0 = created; 1 = exists; 2 = invalid; 3 = could not write.
        int create(const std::string& name, const std::string& pw)
        {
            if (!validName(name) || pw.size() < 8 || pw.size() > 256) return 2;
            const std::string hash = makeHash(pw);
            if (hash.empty()) return 3;
            std::lock_guard<std::mutex> g(m_mtx);
            if (m_acc.count(name)) return 1;
            uint32_t uuid = 0;
            for (int tries = 0; tries < 100 && !uuid; ++tries) {
                uint32_t r = 0;
                RAND_bytes((uint8_t*)&r, sizeof r);
                r &= 0x7FFFFFFFu;   // the high bit is the world objects' uuid space
                if (r < 1000) continue;
                bool taken = false;
                for (const auto& [n, a] : m_acc) if (a.uuid == r) { taken = true; break; }
                if (!taken) uuid = r;
            }
            if (!uuid) return 3;
            m_acc[name] = { uuid, hash };
            if (!save()) { m_acc.erase(name); return 3; }
            return 0;
        }
        /// Changes the password, only if the stored one is still `was` (another change may have come first).
        /// 0 = changed; 1 = no such account, or it changed meanwhile; 2 = invalid; 3 = could not write.
        int setPassword(const std::string& name, const std::string& was, const std::string& pw)
        {
            if (pw.size() < 8 || pw.size() > 256) return 2;
            const std::string hash = makeHash(pw);
            if (hash.empty()) return 3;
            std::lock_guard<std::mutex> g(m_mtx);
            auto it = m_acc.find(name);
            if (it == m_acc.end() || it->second.hash != was) return 1;
            it->second.hash = hash;
            if (!save()) { it->second.hash = was; return 3; }
            return 0;
        }
        static bool validName(const std::string& n)
        {
            if (n.size() < 3 || n.size() > 64) return false;
            for (char c : n) if (!(std::isalnum((unsigned char)c) || c == '_' || c == '.' || c == '@' || c == '-')) return false;
            return true;
        }
    private:
        bool save()
        {
            const std::string tmp = m_path + ".tmp";
            {
                std::ofstream out(tmp, std::ios::trunc);
                if (!out) return false;
                for (const auto& [n, a] : m_acc) out << n << ' ' << a.uuid << ' ' << a.hash << '\n';
                out.flush();
                if (!out) return false;
            }
            return std::rename(tmp.c_str(), m_path.c_str()) == 0;   // all or nothing
        }
        std::string m_path;
        std::mutex  m_mtx;
        std::map<std::string, Account> m_acc;
    };

    // ── Throttling ──────────────────────────────────────────────────────────────────────────────
    class Throttle
    {
    public:
        bool ipBlocked(const std::string& ip)
        {
            std::lock_guard<std::mutex> g(m_mtx);
            auto& w = m_ip[ip];
            const uint64_t now = monoMs();
            if (now - w.start > 5 * 60 * 1000) w = { now, 0 };
            return w.fails >= 10;
        }
        uint64_t accountLockedMs(const std::string& name)
        {
            std::lock_guard<std::mutex> g(m_mtx);
            auto it = m_acc.find(name);
            const uint64_t now = monoMs();
            return (it == m_acc.end() || it->second.until <= now) ? 0 : it->second.until - now;
        }
        void fail(const std::string& ip, const std::string& name)
        {
            std::lock_guard<std::mutex> g(m_mtx);
            ++m_ip[ip].fails;
            auto& a = m_acc[name];
            a.streak = std::min(a.streak + 1, 20);
            const uint64_t lock = std::min<uint64_t>(1000ull << (a.streak - 1), 15ull * 60 * 1000);
            a.until = monoMs() + lock;
        }
        void ok(const std::string& name) { std::lock_guard<std::mutex> g(m_mtx); m_acc.erase(name); }
    private:
        struct Win { uint64_t start = 0; int fails = 0; };
        struct Lock { int streak = 0; uint64_t until = 0; };
        std::mutex m_mtx;
        std::map<std::string, Win> m_ip;
        std::map<std::string, Lock> m_acc;
    };

    // ── JSON (the two string fields we read; a real parser would be a dependency for two strings) ──
    bool jsonField(const std::string& body, const char* key, std::string& out)
    {
        const std::string k = std::string("\"") + key + "\"";
        size_t i = body.find(k);
        if (i == std::string::npos) return false;
        i = body.find(':', i + k.size());
        if (i == std::string::npos) return false;
        i = body.find('"', i);
        if (i == std::string::npos) return false;
        out.clear();
        for (size_t j = i + 1; j < body.size(); ++j) {
            const char c = body[j];
            if (c == '\\' && j + 1 < body.size()) { out += body[++j]; continue; }
            if (c == '"') return true;
            out += c;
            if (out.size() > 512) return false;
        }
        return false;
    }

    std::string sessionKeyHex(uint32_t session)
    {
        const char* master = std::getenv("DGS_UDP_MASTER");
        if (!master || !*master) return "";
        uint8_t mk[32], out[32]; unsigned len = 0;
        SHA256((const unsigned char*)master, std::strlen(master), mk);
        HMAC(EVP_sha256(), mk, 32, (const unsigned char*)&session, sizeof session, out, &len);
        return len == 32 ? hexOf(out, 32) : "";
    }
    std::string groupKeyHex()
    {
        const char* k = std::getenv("DGS_UDP_KEY");
        if (!k || !*k) return "";
        uint8_t out[32];
        SHA256((const unsigned char*)k, std::strlen(k), out);
        return hexOf(out, 32);
    }
    double envD(const char* n, double d) { const char* v = std::getenv(n); return v ? std::atof(v) : d; }
}

int main(int argc, char** argv)
{
    std::signal(SIGPIPE, SIG_IGN);
    Store store(DGS::envOr("LOGIN_ACCOUNTS", "/var/lib/dgs/accounts.db"));
    store.load();

    if (argc >= 3 && std::strcmp(argv[1], "--add-user") == 0) {
        std::string pw;
        std::getline(std::cin, pw);
        const int r = store.create(argv[2], pw);
        std::fprintf(stderr, r == 0 ? "account '%s' created\n" : r == 1 ? "account '%s' already exists\n"
                     : r == 2 ? "invalid name '%s' or password (8..256 chars)\n" : "could not write the store for '%s'\n", argv[2]);
        return r == 0 ? 0 : 1;
    }

    if (argc >= 3 && std::strcmp(argv[1], "--set-password") == 0) {
        std::string pw;
        std::getline(std::cin, pw);
        Account acc;
        const int r = store.find(argv[2], acc) ? store.setPassword(argv[2], acc.hash, pw) : 1;
        std::fprintf(stderr, r == 0 ? "password of '%s' changed\n" : r == 1 ? "there is no account '%s'\n"
                     : r == 2 ? "invalid password for '%s' (8..256 chars)\n" : "could not write the store for '%s'\n", argv[2]);
        return r == 0 ? 0 : 1;
    }

    DGS::Metrics::init("login");
    auto& mOk     = DGS::Metrics::Registry::get().counter("dgs_login_ok_total", "Successful logins");
    auto& mFail   = DGS::Metrics::Registry::get().counter("dgs_login_failed_total", "Failed logins (bad name or password)");
    auto& mThrott = DGS::Metrics::Registry::get().counter("dgs_login_throttled_total", "Logins refused by the per-IP or per-account throttle");

    uint8_t tk[32];
    if (!DGS::ticketKey(tk))
        std::cerr << "[Login] ⚠ DGS_CLUSTER_SECRET unset: no player tickets (social chat cannot bind identity)" << std::endl;
    if (sessionKeyHex(1).empty())
        std::cerr << "[Login] ⚠ DGS_UDP_MASTER unset: no per-session UDP keys -> zones cannot tell players apart" << std::endl;

    const char* cert = std::getenv("DGS_PLAYER_TLS_CERT") ? std::getenv("DGS_PLAYER_TLS_CERT") : std::getenv("DGS_TLS_CERT");
    const char* key  = std::getenv("DGS_PLAYER_TLS_KEY")  ? std::getenv("DGS_PLAYER_TLS_KEY")  : std::getenv("DGS_TLS_KEY");
    std::unique_ptr<httplib::Server> api;
    if (cert && key && *cert && *key) api = std::make_unique<httplib::SSLServer>(cert, key);
    else {
        std::cerr << "[Login] ⚠ NO CERTIFICATE: serving PLAIN HTTP -- passwords travel in clear (dev only)" << std::endl;
        api = std::make_unique<httplib::Server>();
    }
    if (!api->is_valid()) { std::cerr << "[Login] could not load the TLS certificate" << std::endl; return 1; }
    api->set_payload_max_length(4096);
    api->set_read_timeout(5, 0);

    Throttle throttle;
    const char* openReg = std::getenv("LOGIN_OPEN_REGISTRATION");   // read ONCE: two getenv calls are not "the same pointer" to the analyzer
    const bool openRegistration = openReg && std::string(openReg) == "1";
    const uint64_t epoch = (uint64_t)envD("WORLD_EPOCH_MS", (double)wallMs());

    // PAGES THAT MAY LOG IN FROM A BROWSER: the launcher's own window always, and whatever WEB_ORIGINS lists
    // (comma-separated, e.g. "https://play.example.com"). Any other website gets no permission from us, so it
    // cannot use its visitors to try passwords. The game itself is not a browser and is not affected.
    const std::string origins = std::string(",tauri://localhost,http://tauri.localhost,https://tauri.localhost,") + DGS::envOr("WEB_ORIGINS", "") + ",";
    api->set_post_routing_handler([&origins](const httplib::Request& req, httplib::Response& res) {
        const std::string o = req.get_header_value("Origin");
        if (o.empty() || o.find(',') != std::string::npos || origins.find("," + o + ",") == std::string::npos) return;
        res.set_header("Access-Control-Allow-Origin", o);
        res.set_header("Vary", "Origin");
        res.set_header("Access-Control-Allow-Headers", "Content-Type");
    });
    api->Options("/api/.*", [](const httplib::Request&, httplib::Response& res) { res.status = 204; });

    auto credentials = [](const httplib::Request& req, std::string& name, std::string& pw) {
        return (jsonField(req.body, "username", name) || jsonField(req.body, "email", name)) && jsonField(req.body, "password", pw);
    };

    api->Post("/api/auth/login", [&](const httplib::Request& req, httplib::Response& res) {
        std::string name, pw;
        if (!credentials(req, name, pw)) { res.status = 400; res.set_content("{\"error\":\"bad request\"}", "application/json"); return; }
        if (throttle.ipBlocked(req.remote_addr) || throttle.accountLockedMs(name) > 0) {
            mThrott.inc();
            res.status = 429; res.set_content("{\"error\":\"too many attempts\"}", "application/json"); return;
        }
        Account acc;
        const bool known = store.find(name, acc);
        const bool good = known ? checkHash(pw, acc.hash) : (dummyWork(pw), false);
        if (!good) {
            throttle.fail(req.remote_addr, name);
            mFail.inc();
            res.status = 401; res.set_content("{\"error\":\"invalid credentials\"}", "application/json"); return;
        }
        throttle.ok(name);
        mOk.inc();
        const uint32_t session = acc.uuid;   // the session IS the account's identity
        const std::string ticket = DGS::makeTicket(session, wallMs() + DGS::TICKET_TTL_MS);
        std::string body = "{\"session\":" + std::to_string(session);
        if (!ticket.empty()) body += ",\"ticket\":\"" + ticket + "\"";
        body += ",\"socialHost\":\"" + std::string(DGS::envOr("SOCIAL_PUBLIC_HOST", DGS::envOr("SOCIAL_HOST", "127.0.0.1"))) + "\"";
        body += ",\"socialPort\":" + std::string(DGS::envOr("SOCIAL_PLAYER_PORT", "24440"));
        // Where the world node answers players, when it is not at the head's address (its own DNS
        // name, "world.florem.net,<ip>"). Not set = not sent: the client uses the head's address.
        if (const char* wh = std::getenv("WORLD_PUBLIC_HOST"); wh && *wh)
            body += ",\"worldHost\":\"" + std::string(wh) + "\"";
        body += ",\"worldEpochMs\":" + std::to_string(epoch);
        body += ",\"serverNowMs\":" + std::to_string(wallMs());
        body += ",\"worldTimeScale\":" + std::to_string(envD("WORLD_TIME_SCALE", 1.0));
        body += ",\"worldStartSeconds\":" + std::to_string(envD("WORLD_START_S", 0.0));
        const std::string sk = sessionKeyHex(session), gk = groupKeyHex();
        if (!sk.empty()) body += ",\"udpKey\":\"" + sk + "\"";
        if (!gk.empty()) body += ",\"groupKey\":\"" + gk + "\"";
        body += "}";
        std::cout << "[Login] " << name << " -> session " << session << std::endl;
        res.set_content(body, "application/json");
    });

    api->Post("/api/auth/register", [&](const httplib::Request& req, httplib::Response& res) {
        if (!openRegistration) { res.status = 403; res.set_content("{\"error\":\"registration closed\"}", "application/json"); return; }
        if (throttle.ipBlocked(req.remote_addr)) { mThrott.inc(); res.status = 429; return; }
        std::string name, pw;
        if (!credentials(req, name, pw)) { res.status = 400; return; }
        const int r = store.create(name, pw);
        if (r != 0) throttle.fail(req.remote_addr, "\x01register");   // counts toward the IP window
        res.status = r == 0 ? 201 : r == 1 ? 409 : r == 2 ? 400 : 500;
        res.set_content(r == 0 ? "{\"ok\":true}" : "{\"error\":\"refused\"}", "application/json");
    });

    api->Post("/api/auth/password", [&](const httplib::Request& req, httplib::Response& res) {
        auto say = [&res](int status, const char* body) { res.status = status; res.set_content(body, "application/json"); };
        std::string name, pw, next;
        if (!credentials(req, name, pw) || !jsonField(req.body, "newPassword", next)) return say(400, "{\"error\":\"bad request\"}");
        // The same guard as the login: this is another place where a password could be guessed.
        if (throttle.ipBlocked(req.remote_addr) || throttle.accountLockedMs(name) > 0) { mThrott.inc(); return say(429, "{\"error\":\"too many attempts\"}"); }
        Account acc;
        const bool known = store.find(name, acc);
        if (!(known ? checkHash(pw, acc.hash) : (dummyWork(pw), false))) {
            throttle.fail(req.remote_addr, name);
            mFail.inc();
            return say(401, "{\"error\":\"invalid credentials\"}");
        }
        throttle.ok(name);
        const int r = store.setPassword(name, acc.hash, next);
        if (r == 0) std::cout << "[Login] " << name << " changed the password" << std::endl;
        if (r == 0) say(200, "{\"ok\":true}"); else say(r == 1 ? 409 : r == 2 ? 400 : 500, "{\"error\":\"refused\"}");
    });

    api->Get("/api/health", [](const httplib::Request&, httplib::Response& res) { res.set_content("{\"ok\":true}", "application/json"); });

    const char* host = DGS::envOr("LOGIN_HOST", "0.0.0.0");
    const int port = std::atoi(DGS::envOr("LOGIN_PORT", "24443"));
    std::cout << "[Login] listening on " << host << ":" << port << (cert && key ? " (HTTPS)" : " (HTTP)")
              << (openRegistration ? ", open registration" : ", registration closed") << std::endl;
    if (!api->listen(host, port)) { std::cerr << "[Login] cannot listen on " << port << std::endl; return 1; }
    return 0;
}
