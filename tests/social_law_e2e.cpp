// ─────────────────────────────────────────────────────────────────────────────────────────────────
// social_law_e2e — PLAYERS asking the social node for friends, guilds and contracts (the Law), over
// the real player port with real tickets, and the node keeping it across a restart.
//
//   A. no ticket, no request: an anonymous connection cannot ask for anything;
//   B. friends: ask → notice to the other; accept → both sides told, and NOBODY ELSE (privacy);
//   C. guilds: create (its name is public), invite → notice, accept → the newcomer gets the roster;
//   D. the Law: the guild leader proposes an alliance to a player; the guild's members and the other
//      party hear it, an outsider does not; she signs → in force; a breach is recorded by the leader,
//      refused from a plain member; nobody signs for a party they do not speak for;
//   E. factions: only a NODE (the game's server) signs for an empire;
//   F. restart: the social node comes back from persistence (contracts, guild, friendship), and a
//      player who reconnects gets back exactly its own corner of it.
//
// Persistence here is a FAKE that keeps what it is sent and replays it on the restore query, so the
// node's own write-through and restore paths are what is being tested (Mongo's side is the
// persistence node's, covered by social_persist_e2e).
// ─────────────────────────────────────────────────────────────────────────────────────────────────
#include "include/dgs/auth.h"
#include "include/dgs/law.h"
#include "include/dgs/network.h"
#include "include/dgs/packet.h"
#include "include/dgs/social_graph.h"
#include "include/dgs/ticket.h"

#include <sys/socket.h>
#include <sys/wait.h>
#include <limits.h>
#include <signal.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace S = DGS::Social;
namespace L = DGS::Law;

static int g_pass = 0, g_fail = 0;
static void check(bool ok, const std::string& msg)
{
    if (ok) { ++g_pass; std::printf("  [ok]   %s\n", msg.c_str()); }
    else    { ++g_fail; std::printf("  [FAIL] %s\n", msg.c_str()); }
    std::fflush(stdout);
}

static const int kSocialNode = 21911, kSocialPlayer = 21912, kPers = 21913;
static const char* kSecret = "social-law-e2e-secret";
static const uint32_t ANA = 101, BEA = 102, CAR = 103, DAN = 104;

// ── FAKE PERSISTENCE: keeps what the social node writes through, replays it on the restore query ──
static std::atomic<bool> g_done{false};
static std::mutex        g_dbMtx;
static S::Graph          g_dbGraph;                              // friends + guild membership, as stored
static std::map<uint64_t, std::vector<uint8_t>> g_dbContracts;   // id → packet bytes
static std::map<uint32_t, std::string>          g_dbGuilds;

static void fakePersistence()
{
    DGS::TCPSocket s;
    if (!s.listen(kPers)) return;
    { timeval ta{}; ta.tv_usec = 100000; setsockopt(s.getSocketFD(), SOL_SOCKET, SO_RCVTIMEO, &ta, sizeof ta); }
    std::vector<std::thread> conns;
    while (!g_done)
    {
        const int fd = s.accept();
        if (fd < 0) continue;
        conns.emplace_back([&s, fd] {
            timeval tv{}; tv.tv_usec = 100000; setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
            std::vector<uint8_t> buf(DGS::MAX_PACKET_SIZE);
            while (!g_done)
            {
                const int n = s.receive(fd, buf.data(), buf.size());
                if (n == 0) break;
                if (n < 0) continue;
                DGS::Packet p; p.setBuffer(buf.data(), (size_t)n);
                std::lock_guard<std::mutex> lk(g_dbMtx);
                try {
                    switch (p.getType())
                    {
                        case DGS::PKT_SOCIAL_DELTA: g_dbGraph.apply(p.unpackSocialDelta()); break;
                        case DGS::PKT_GUILD_INFO: { S::GuildInfo g; if (S::unpackGuildInfo(p, g)) { if (g.deleted) g_dbGuilds.erase(g.id); else g_dbGuilds[g.id] = g.name; } break; }
                        case DGS::PKT_LAW_CONTRACT: { L::Contract c; if (L::unpackContract(p, c)) g_dbContracts[c.id] = std::vector<uint8_t>(p.getRawData(), p.getRawData() + p.getSize()); break; }
                        case DGS::PKT_SOCIAL_QUERY:
                        {
                            auto send = [&](const DGS::Packet& q) { s.send(fd, q.getRawData(), q.getSize()); };
                            for (const auto& [id, m] : g_dbGraph.guilds)
                                for (const auto& [u, r] : m)
                                {
                                    { DGS::Packet q; q.pack(S::delta(DGS::SOCIAL_GUILD_JOIN, u, id)); send(q); }
                                    { DGS::Packet q; q.pack(S::delta(DGS::SOCIAL_GUILD_RANK, u, id, r)); send(q); }
                                }
                            for (const auto& [u, fr] : g_dbGraph.friends)
                                for (uint32_t o : fr) { DGS::Packet q; q.pack(S::delta(DGS::SOCIAL_FRIEND_ADD, u, o)); send(q); }
                            for (const auto& [id, name] : g_dbGuilds) { DGS::Packet q; S::packGuildInfo(q, { id, name, 0 }); send(q); }
                            for (const auto& [id, raw] : g_dbContracts) { DGS::Packet q; q.setBuffer(raw.data(), raw.size()); send(q); }
                            DGS::Packet end; end.pack(DGS::PKT_NONE); send(end);
                            break;
                        }
                        default: break;
                    }
                } catch (...) {}
            }
            s.closeClient(fd);
        });
    }
    for (auto& t : conns) t.join();
}

static pid_t spawnSocial(const char* bin)
{
    std::fflush(stdout);
    const pid_t p = fork();
    if (p != 0) return p;
    if (!std::getenv("SOCIAL_LAW_VERBOSE")) { std::freopen("/dev/null", "w", stdout); std::freopen("/dev/null", "w", stderr); }
    setenv("SOCIAL_TCP_PORT", std::to_string(kSocialNode).c_str(), 1);
    setenv("SOCIAL_PLAYER_PORT", std::to_string(kSocialPlayer).c_str(), 1);
    setenv("PERSISTENCE_HOST", "127.0.0.1", 1);
    setenv("PERSISTENCE_PORT", std::to_string(kPers).c_str(), 1);
    char tmpl[] = "/tmp/dgs_social_law_XXXXXX";
    if (const char* d = mkdtemp(tmpl)) { if (chdir(d) != 0) {} }
    execl(bin, bin, (char*)nullptr);
    _exit(127);
}
static void stop(pid_t p) { if (p > 0) { kill(p, SIGTERM); waitpid(p, nullptr, 0); } }

static uint64_t wallMs()
{
    return (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

/// One connection to the social node, and everything it has heard.
struct Peer
{
    DGS::TCPSocket sock;
    std::vector<DGS::Packet> heard;
    uint32_t reqId = 0;

    bool dialPlayer(uint32_t uuid)
    {
        sock.setPlayerFacing(true);
        bool up = false;
        for (int i = 0; i < 200 && !up; ++i) { up = sock.connect("127.0.0.1", kSocialPlayer, 1000); if (!up) std::this_thread::sleep_for(std::chrono::milliseconds(25)); }
        if (!up) return false;
        if (uuid) { DGS::Packet t; DGS::packPlayerAuth(t, DGS::makeTicket(uuid, wallMs() + 60000)); send(t); }
        return true;
    }
    bool dialNode()
    {
        bool up = false;
        for (int i = 0; i < 200 && !up; ++i) { up = sock.connect("127.0.0.1", kSocialNode, 1000); if (!up) std::this_thread::sleep_for(std::chrono::milliseconds(25)); }
        return up && DGS::sendAuth(sock);
    }
    void send(const DGS::Packet& p) { sock.send(sock.getSocketFD(), p.getRawData(), p.getSize()); }

    /// Reads for up to `ms` until `want` matches something heard (already, or new).
    bool waitFor(int ms, const std::function<bool(DGS::Packet&)>& want)
    {
        for (auto& p : heard) if (want(p)) return true;
        timeval tv{ 0, 50000 }; setsockopt(sock.getSocketFD(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        std::vector<uint8_t> buf(DGS::MAX_PACKET_SIZE);
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (std::chrono::steady_clock::now() < until)
        {
            const int n = sock.receive(sock.getSocketFD(), buf.data(), buf.size());
            if (n == 0) return false;
            if (n < 0) continue;
            DGS::Packet p; p.setBuffer(buf.data(), (size_t)n);
            heard.push_back(p);
            if (want(heard.back())) return true;
        }
        return false;
    }
    void drain(int ms) { waitFor(ms, [](DGS::Packet&) { return false; }); }

    /// Sends a request and waits for ITS reply.
    S::Reply ask(S::Request r, int ms = 2000)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(60));   // under the node's 20/s per uuid
        r.reqId = ++reqId;
        DGS::Packet p; S::packRequest(p, r); send(p);
        S::Reply got; got.error = "(sin respuesta)";
        waitFor(ms, [&](DGS::Packet& q) {
            S::Reply x;
            if (q.getType() == DGS::PKT_SOCIAL_REPLY && S::unpackReply(q, x) && x.reqId == r.reqId) { got = x; return true; }
            return false;
        });
        return got;
    }
};

static bool isNotice(DGS::Packet& p, uint8_t kind, uint32_t from, uint32_t scope = 0)
{
    S::Notice n;
    return p.getType() == DGS::PKT_SOCIAL_NOTICE && S::unpackNotice(p, n) && n.kind == kind && n.from == from && (scope == 0 || n.scope == scope);
}
static bool isDelta(DGS::Packet& p, uint8_t kind, uint32_t target, uint32_t scope)
{
    if (p.getType() != DGS::PKT_SOCIAL_DELTA) return false;
    try { DGS::Packet c = p; const auto d = c.unpackSocialDelta(); return d.kind == kind && d.targetUuid == target && d.scopeUuid == scope; }
    catch (...) { return false; }
}
static bool contractIs(DGS::Packet& p, uint64_t id, const std::function<bool(const L::Contract&)>& f)
{
    L::Contract c;
    return p.getType() == DGS::PKT_LAW_CONTRACT && L::unpackContract(p, c) && c.id == id && f(c);
}
static bool anyContract(Peer& who, int ms)
{
    return who.waitFor(ms, [](DGS::Packet& p) { return p.getType() == DGS::PKT_LAW_CONTRACT; });
}

int main(int argc, char** argv)
{
    signal(SIGPIPE, SIG_IGN);
    char abs[PATH_MAX];
    const char* bin = realpath(argc > 1 ? argv[1] : "./build/social_node", abs);
    if (!bin) { std::printf("usage: social_law_e2e_test <social_node>\n"); return 2; }
    setenv("DGS_CLUSTER_SECRET", kSecret, 1);   // tickets (makeTicket) and node auth, for us and the node

    std::thread pers(fakePersistence);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    pid_t node = spawnSocial(bin);

    Peer anon, ana, bea, car, dan, server;
    check(ana.dialPlayer(ANA) && bea.dialPlayer(BEA) && car.dialPlayer(CAR) && dan.dialPlayer(DAN) && anon.dialPlayer(0),
          "cinco jugadores conectan al puerto de jugador (cuatro con ticket)");
    check(server.dialNode(), "el servidor del juego conecta como nodo");
    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    // ── A ──
    {
        S::Request r; r.op = S::FRIEND_ASK; r.target = BEA;
        const S::Reply rep = anon.ask(r);
        check(!rep.ok && rep.error.find("identidad") != std::string::npos, "A · sin ticket no se pide nada: \"" + rep.error + "\"");
    }

    // ── B ──
    {
        S::Request r; r.op = S::FRIEND_ASK; r.target = BEA;
        check(ana.ask(r).ok, "B · Ana pide amistad a Bea");
        check(bea.waitFor(1500, [](DGS::Packet& p) { return isNotice(p, S::NOTICE_FRIEND_ASKED, ANA); }), "B · a Bea le llega la peticion de Ana");
        r.op = S::FRIEND_ACCEPT; r.target = ANA;
        check(bea.ask(r).ok, "B · Bea acepta");
        check(ana.waitFor(1500, [](DGS::Packet& p) { return isDelta(p, DGS::SOCIAL_FRIEND_ADD, ANA, BEA); }), "B · Ana se entera: amigas");
        check(server.waitFor(1500, [](DGS::Packet& p) { return isDelta(p, DGS::SOCIAL_FRIEND_ADD, BEA, ANA); }), "B · el nodo lo ve todo");
        check(!car.waitFor(500, [](DGS::Packet& p) { return p.getType() == DGS::PKT_SOCIAL_DELTA; }),
              "B · y Carla, que no tiene que ver, NO se entera (antes cada jugador recibia las amistades de todos)");
        r.op = S::FRIEND_ASK; r.target = ANA;
        const S::Reply again = bea.ask(r);
        check(!again.ok, "B · ya amigas: no se vuelve a pedir (\"" + again.error + "\")");
    }

    // ── C ──
    uint32_t G = 0;
    {
        S::Request r; r.op = S::GUILD_CREATE; r.text = "Latoneros";
        const S::Reply rep = ana.ask(r);
        G = (uint32_t)rep.id;
        check(rep.ok && G != 0, "C · Ana crea el gremio Latoneros (id " + std::to_string(G) + ")");
        check(dan.waitFor(1500, [&](DGS::Packet& p) { S::GuildInfo g; return p.getType() == DGS::PKT_GUILD_INFO && S::unpackGuildInfo(p, g) && g.id == G && g.name == "Latoneros"; }),
              "C · su NOMBRE es publico: le llega hasta a Dani");
        r = {}; r.op = S::GUILD_INVITE; r.scope = G; r.target = BEA;
        check(ana.ask(r).ok, "C · Ana invita a Bea");
        check(bea.waitFor(1500, [&](DGS::Packet& p) { return isNotice(p, S::NOTICE_GUILD_INVITED, ANA, G); }), "C · a Bea le llega la invitacion");
        r = {}; r.op = S::GUILD_INVITE; r.scope = G; r.target = DAN;
        const S::Reply noInv = bea.ask(r);
        check(!noInv.ok, "C · Bea aun no es del gremio: no invita (\"" + noInv.error + "\")");
        r = {}; r.op = S::GUILD_ACCEPT; r.scope = G;
        check(bea.ask(r).ok, "C · Bea acepta");
        check(bea.waitFor(1500, [&](DGS::Packet& p) { return isDelta(p, DGS::SOCIAL_GUILD_RANK, ANA, G); }),
              "C · y recibe la lista del gremio (Ana, con su rango)");
        check(ana.waitFor(1500, [&](DGS::Packet& p) { return isDelta(p, DGS::SOCIAL_GUILD_JOIN, BEA, G); }), "C · Ana ve entrar a Bea");
    }

    // ── D ──
    uint64_t K = 0;
    {
        L::Contract c;
        c.title = "Alianza del puerto"; c.templateName = "alianza";
        c.parties = { { L::PARTY_GUILD, G }, { L::PARTY_PLAYER, CAR } };
        c.clauses = { { "no_aggression", "", "pierde la fianza", "", L::BINDS_ALL },
                      { "mutual_defense", "{\"radio_m\":500}", "expulsion", "parte del botin", L::BINDS_ALL } };
        c.durationS = 3600; c.proposer = 0;
        DGS::Packet cp; L::packContract(cp, c);
        S::Request r; r.op = S::LAW_PROPOSE; r.blob.assign((const char*)cp.getRawData(), cp.getSize());
        const S::Reply byBea = bea.ask(r);
        check(!byBea.ok, "D · Bea (miembro raso) no propone por el gremio (\"" + byBea.error + "\")");
        const S::Reply rep = ana.ask(r);
        K = rep.id;
        check(rep.ok && K != 0, "D · Ana (lider) propone la alianza gremio ↔ Carla");
        check(car.waitFor(1500, [&](DGS::Packet& p) { return contractIs(p, K, [](const L::Contract& k) { return k.state == L::PROPOSED; }); }),
              "D · a Carla (la otra parte) le llega");
        check(bea.waitFor(1500, [&](DGS::Packet& p) { return contractIs(p, K, [](const L::Contract&) { return true; }); }),
              "D · y a Bea, porque su gremio es parte");
        check(!anyContract(dan, 500), "D · Dani no es parte: NO le llega");

        S::Request s; s.op = S::LAW_SIGN; s.id = K; s.party = 0;
        check(!car.ask(s).ok, "D · Carla no firma por el gremio");
        s.party = 1;
        check(car.ask(s).ok, "D · Carla firma lo suyo");
        check(ana.waitFor(1500, [&](DGS::Packet& p) { return contractIs(p, K, [](const L::Contract& k) { return k.state == L::ACTIVE && k.endsMs > k.activeMs; }); }),
              "D · todas las firmas: en vigor, con su fin a una hora");

        S::Request b; b.op = S::LAW_RECORD; b.id = K; b.party = 0; b.kind = L::REC_BREACH; b.about = 1; b.clause = 0; b.text = "nos ataco en el muelle";
        check(!bea.ask(b).ok, "D · Bea no registra en nombre del gremio");
        check(ana.ask(b).ok, "D · Ana registra que Carla rompio la no agresion");
        check(car.waitFor(1500, [&](DGS::Packet& p) {
                  return contractIs(p, K, [](const L::Contract& k) {
                      const auto& r = k.records.back();
                      return k.state == L::ACTIVE && r.kind == L::REC_BREACH && r.party == 1 && r.clause == 0 && r.actor == ANA &&
                             k.clauses[0].penalty == "pierde la fianza";
                  });
              }), "D · queda escrito (quien, que clausula, su penalizacion) y el contrato sigue en vigor: la Law registra");
    }

    // ── E ──
    uint64_t F = 0;
    {
        L::Contract c;
        c.title = "Paso por Karsk"; c.parties = { { L::PARTY_FACTION, 7 }, { L::PARTY_PLAYER, CAR } };
        c.clauses = { { "access", "{\"zona\":\"karsk\"}", "", "", L::BINDS_ALL } };
        c.proposer = 1;
        DGS::Packet cp; L::packContract(cp, c);
        S::Request r; r.op = S::LAW_PROPOSE; r.blob.assign((const char*)cp.getRawData(), cp.getSize());
        const S::Reply rep = car.ask(r);
        F = rep.id;
        check(rep.ok, "E · Carla propone un paso al imperio (faccion 7)");
        S::Request s; s.op = S::LAW_SIGN; s.id = F; s.party = 0;
        check(!car.ask(s).ok, "E · un jugador no firma por un imperio");
        s.actor = 0;
        const S::Reply bySrv = server.ask(s);
        check(bySrv.ok, "E · el servidor del juego si, por el imperio");
        check(car.waitFor(1500, [&](DGS::Packet& p) { return contractIs(p, F, [](const L::Contract& k) { return k.state == L::ACTIVE; }); }),
              "E · y a Carla le llega en vigor");
    }

    // ── F ──
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(400));   // the write-through lands
        stop(node);
        node = spawnSocial(bin);

        Peer ana2, car2, dan2;
        check(ana2.dialPlayer(ANA) && car2.dialPlayer(CAR) && dan2.dialPlayer(DAN), "F · el nodo social vuelve y los jugadores reconectan");
        check(ana2.waitFor(4000, [&](DGS::Packet& p) {
                  return contractIs(p, K, [](const L::Contract& k) { return k.state == L::ACTIVE && k.records.back().kind == L::REC_BREACH; });
              }), "F · Ana recupera la alianza, con su registro entero");
        check(ana2.waitFor(1500, [](DGS::Packet& p) { return isDelta(p, DGS::SOCIAL_FRIEND_ADD, ANA, BEA); }), "F · y su amistad con Bea");
        check(ana2.waitFor(1500, [&](DGS::Packet& p) { return isDelta(p, DGS::SOCIAL_GUILD_RANK, ANA, G); }), "F · y su gremio (con su rango)");
        check(car2.waitFor(1500, [&](DGS::Packet& p) { return contractIs(p, F, [](const L::Contract&) { return true; }); }),
              "F · Carla recupera tambien su paso por Karsk");
        dan2.drain(800);
        int foreign = 0;
        for (auto& p : dan2.heard) foreign += p.getType() == DGS::PKT_LAW_CONTRACT || p.getType() == DGS::PKT_SOCIAL_DELTA;
        check(foreign == 0, "F · y a Dani, al conectar, no le llega nada de nadie (" + std::to_string(dan2.heard.size()) + " paquetes, todos publicos)");

        // After the restore, new decisions still go: the ids do not collide with the restored ones.
        S::Request s; s.op = S::LAW_RECORD; s.id = K; s.party = 1; s.kind = L::REC_FULFILLED; s.about = 1; s.clause = 1; s.text = "vino a defender";
        check(car2.ask(s).ok, "F · tras volver, se sigue registrando en el mismo contrato");
        L::Contract c; c.title = "Otro"; c.parties = { { L::PARTY_PLAYER, CAR }, { L::PARTY_PLAYER, DAN } };
        c.clauses = { { "payment", "", "", "", L::BINDS_ALL } }; c.proposer = 0;
        DGS::Packet cp; L::packContract(cp, c);
        S::Request r; r.op = S::LAW_PROPOSE; r.blob.assign((const char*)cp.getRawData(), cp.getSize());
        const S::Reply rep = car2.ask(r);
        check(rep.ok && rep.id != K && rep.id != F, "F · un contrato nuevo no pisa el id de uno restaurado");
    }

    stop(node);
    g_done = true;
    pers.join();
    std::printf("\n== social_law_e2e: %d OK · %d FAILED ==\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
