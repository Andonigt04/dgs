// ================================================================================================
// social_node — SOCIAL/ACCOUNT PLANE (§3.7, P7).
//
// A single social/account node owns the NON-spatial plane (guilds, parties, friends, bans, guild
// economy): rule 1 of §3.7 ("one owner per data type"). Zones and the head only read ids. It receives
// escalated validation events from the head (validator → head → social → every zone sees "uuid
// banned") and social deltas from clients; it keeps the small state in memory and broadcasts events by
// SEQUENCE (seq per channel — GhostDelta-style, but per channel rather than per chunk) to the
// subscribed ONLINE members.
//
// This node is also the CHAT SERVICE: routing per channel and subscription per uuid (not by
// proximity), a per-channel rate limit (CHAT_RATE_MS per uuid) and an ordering seq per channel, all
// BEFORE the fan-out (anti-spam/anti-abuse — NOT physics → it never reaches the validator, §3.7).
//
// Account states (bans/permissions) are applied here and forwarded to the connected zones so they can
// block entry. Write-through persistence → persistance_node (MongoDB) over TCP (PERSISTENCE_*).
// ================================================================================================
#include "include/dgs/player_listener.h"
#include "include/dgs/ticket.h"
#include "include/dgs/metrics.h"
#include "include/dgs/network.h"
#include "include/dgs/store_link.h"
#include "include/dgs/event_loop.h"
#include "include/dgs/packet.h"
#include "include/dgs/auth.h"
#include "include/dgs/types.h"
#include "include/dgs/social_graph.h"   // friends and guilds a player can ask for
#include "include/dgs/law.h"            // contracts: alliances, mutual aid, payments…
#include <chrono>
#include <csignal>
#include <poll.h>
#include <atomic>
#include <thread>
#include <mutex>
#include <memory>

#include <sys/epoll.h>
#include <map>
#include <set>
#include <vector>
#include <cstring>
#include <cstdlib>
#include <ctime>
#include <iostream>

static uint64_t nowMs()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/// Wall time: contracts expire by it and outlive restarts, which a monotonic clock does not.
static uint64_t wallMs()
{
    return (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

// THE PLAYER PORT (include/dgs/player_listener.h). File scope: its threads outlive any scope, and the
// fan-out below has to tell a player's connection from a node's.
static DGS::PlayerListener g_players;

/// May `a` act for `p` in the Law? A player for itself; a guild through its leader and officers; a
/// faction (an empire, a people) only through a NODE — the game's own server, never a player.
static bool actsFor(const DGS::Social::Graph& g, const DGS::Law::Actor& a, const DGS::Law::Party& p)
{
    switch (p.kind)
    {
        case DGS::Law::PARTY_PLAYER:  return !a.node && a.uuid != 0 && a.uuid == p.id;
        case DGS::Law::PARTY_GUILD:   { const uint8_t r = g.rankOf(p.id, a.uuid);
                                        return !a.node && r != DGS::Social::RANK_NONE && r >= DGS::Social::RANK_OFFICER; }
        case DGS::Law::PARTY_FACTION: return a.node;
        default:                      return false;
    }
}

// In-memory state of the social plane (source of truth for this session; write-through to persistence).
struct SocialState
{
    SocialState() : law([this](const DGS::Law::Actor& a, const DGS::Law::Party& p) { return actsFor(graph, a, p); }) {}
    SocialState(const SocialState&) = delete;
    SocialState& operator=(const SocialState&) = delete;

    // Guilds (with ranks and names), friends, pending asks and invites: social_graph.h.
    DGS::Social::Graph graph;
    // partyId → members
    std::map<uint32_t, std::set<uint32_t>> parties;
    // banned uuid → {until (0 = permanent), reason}
    std::map<uint32_t, std::pair<uint64_t, std::string>> banned;
    // permissions per account
    std::map<uint32_t, uint32_t> perms;
    // seq per channel (ordering/fan-out)
    std::map<uint8_t, uint64_t> seqByChannel;
    // Contracts and templates: law.h. Declared after `graph`, which its authority reads.
    DGS::Law::Book law;
};

static void broadcast(int fd, DGS::TCPSocket& s, const std::set<int>& subscribers, const uint8_t* raw, size_t n)
{
    for (int sub : subscribers)
        if (sub != fd) s.send(sub, raw, n);
}

/// Who is on the other end of each player connection, learned from what they say.
///
/// Their ticket says it on connecting. Without one (no cluster secret), a connection that has SPOKEN is
/// identified by its chat; one that has only listened is not, and does not receive a guild's chat until it
/// says something — erring towards silence on purpose (a leak is worse than a missed message). See docs/history/2026-09-07-guild-chat-leak.md
static std::map<int, uint32_t> g_fdUuid;

/// Do these two share a guild? Scanned rather than indexed: a guild list is small and this runs once
/// per recipient per message, which the per-uuid rate limit already caps at two a second.
static bool sharesGuild(const SocialState& st, uint32_t a, uint32_t b)
{
    for (const auto& g : st.graph.guilds)
        if (g.second.count(a) && g.second.count(b)) return true;
    return false;
}

/// Chat goes to PLAYERS. A zone subscribes here to receive BANS, and it drains that link one message
/// per tick — so putting the chat firehose in the same queue would push a ban behind the entire
/// backlog, which is a worse place for it than the head it just came from. Nodes announce themselves
/// (`AuthGate::isNode`); players do not.
static void broadcastToPlayers(int fd, DGS::TCPSocket& s, const std::set<int>& subscribers,
                               const DGS::AuthGate& gate, const uint8_t* raw, size_t n)
{
    for (int sub : subscribers)
        if (sub != fd && !gate.isNode(sub)) s.send(sub, raw, n);
}

/// Is this player party to the contract, in person or through their guild?
static bool inContract(const SocialState& st, const DGS::Law::Contract& c, uint32_t who)
{
    const uint32_t guild = st.graph.guildOf(who);
    for (const auto& p : c.parties)
        if ((p.kind == DGS::Law::PARTY_PLAYER && p.id == who) || (p.kind == DGS::Law::PARTY_GUILD && guild && p.id == guild)) return true;
    return false;
}

/// WHO TAKES PART in a conversation that is not everybody's, the speaker included: the same question
/// decides who may speak in it and who hears it.
static bool takesPart(const SocialState& st, const DGS::ChatMessage& c, uint32_t who)
{
    switch (c.channel)
    {
        case DGS::CHAT_GUILD:  return sharesGuild(st, c.uuid, who);
        case DGS::CHAT_FRIEND:
        {
            auto f = st.graph.friends.find(c.uuid);
            return (who == c.uuid || who == c.to) && f != st.graph.friends.end() && f->second.count((uint32_t)c.to);
        }
        case DGS::CHAT_ALLIANCE:
        {
            auto it = st.law.contracts().find(c.to);
            return it != st.law.contracts().end() && it->second.state == DGS::Law::ACTIVE && inContract(st, it->second, who);
        }
        default: return true;
    }
}

/// Chat that only some players may hear: sending it to everybody is a privacy leak, not a bandwidth question.
static void broadcastToParty(int fd, DGS::TCPSocket& s, const std::set<int>& subscribers,
                             const DGS::AuthGate& gate, const SocialState& st, const DGS::ChatMessage& c,
                             const uint8_t* raw, size_t n)
{
    for (int sub : subscribers)
    {
        if (sub == fd || gate.isNode(sub)) continue;
        auto it = g_fdUuid.find(sub);
        if (it == g_fdUuid.end()) continue;              // no ticket and never spoken: we cannot know, so we do not send
        if (!takesPart(st, c, it->second)) continue;
        s.send(sub, raw, n);
    }
}

// State is replayed to whoever subscribes, so a zone that starts, reconnects or scales up late still
// learns the bans. See docs/history/2026-09-04-social-state-replay.md
//
// Only the DURABLE plane is replayed (bans, permissions, guild membership, friendships). Chat is not
// state and parties are session-scoped. It goes to that one subscriber, not to everybody.
static void sendStateTo(DGS::TCPSocket& s, int fd, const SocialState& st, bool player = false)
{
    int sent = 0;
    for (const auto& [uuid, ban] : st.banned)
    {
        // A ban whose deadline has already passed is not replayed: the clock released it.
        if (ban.first != 0 && nowMs() >= ban.first) continue;
        DGS::AccountAction a{};
        a.targetUuid = uuid;
        a.action     = DGS::ACC_BAN;
        a.durationS  = ban.first == 0 ? 0u : (uint32_t)((ban.first - nowMs()) / 1000 + 1);
        std::snprintf(a.reason, sizeof(a.reason), "%s", ban.second.c_str());
        DGS::Packet p; p.pack(a);
        s.send(fd, p.getRawData(), p.getSize());
        ++sent;
    }
    for (const auto& [uuid, flags] : st.perms)
    {
        DGS::AccountAction a{};
        a.targetUuid = uuid; a.action = DGS::ACC_SET_PERM; a.permFlags = flags;
        DGS::Packet p; p.pack(a);
        s.send(fd, p.getRawData(), p.getSize());
        ++sent;
    }
    // A PLAYER is not told everybody's guilds and friendships: only its own, once its ticket says who
    // it is (sendPlayerState). Before, every player connection got the whole graph — the same leak the
    // guild chat had. See docs/history/2026-12-18-social-graph-leak.md
    if (!player)
    {
    for (const auto& [guildId, names] : st.graph.names)
    {
        DGS::Packet p; DGS::Social::packGuildInfo(p, { guildId, names, 0 });
        s.send(fd, p.getRawData(), p.getSize()); ++sent;
    }
    for (const auto& [guildId, members] : st.graph.guilds)
        for (const auto& [uuid, rank] : members)
        {
            DGS::SocialDelta d{};
            d.scopeUuid = guildId; d.targetUuid = uuid;
            d.kind = DGS::SOCIAL_GUILD_JOIN;
            { DGS::Packet p; p.pack(d); s.send(fd, p.getRawData(), p.getSize()); ++sent; }
            d.kind = DGS::SOCIAL_GUILD_RANK; d.rank = rank;
            { DGS::Packet p; p.pack(d); s.send(fd, p.getRawData(), p.getSize()); ++sent; }
        }
    for (const auto& [uuid, fr] : st.graph.friends)
        for (uint32_t other : fr)
        {
            DGS::SocialDelta d{};
            d.targetUuid = uuid; d.scopeUuid = other; d.kind = DGS::SOCIAL_FRIEND_ADD;
            DGS::Packet p; p.pack(d); s.send(fd, p.getRawData(), p.getSize()); ++sent;
        }
    for (const auto& [id, c] : st.law.contracts())
    {
        DGS::Packet p; DGS::Law::packContract(p, c); s.send(fd, p.getRawData(), p.getSize()); ++sent;
    }
    for (const auto& [id, t] : st.law.templates())
    {
        DGS::Packet p; DGS::Law::packTemplate(p, t); s.send(fd, p.getRawData(), p.getSize()); ++sent;
    }
    }
    if (sent > 0)
        std::cout << "[Social] replayed " << sent << " state records to FD=" << fd << std::endl;
}

// ── FAN-OUT OF THE SOCIAL PLANE ─────────────────────────────────────────────────────────────────
// NODES (the node port: zones, the game's own servers) see the whole plane. A PLAYER sees what concerns
// it: its friendships, its guild, the contracts it or its guild is party to. Guild NAMES are public.
static void toNodes(DGS::TCPSocket& s, const std::set<int>& subscribers, int except, const DGS::Packet& p)
{
    for (int sub : subscribers)
        if (sub != except && !g_players.isPlayer(sub)) s.send(sub, p.getRawData(), p.getSize());
}
template <class Pred>
static void toPlayers(DGS::TCPSocket& s, const std::set<int>& subscribers, const DGS::Packet& p, Pred&& wants)
{
    for (int sub : subscribers)
    {
        if (!g_players.isPlayer(sub)) continue;
        const uint32_t who = g_players.identity(sub);
        if (who != 0 && wants(who)) s.send(sub, p.getRawData(), p.getSize());
    }
}
static std::set<uint32_t> membersOf(const SocialState& st, uint32_t guild)
{
    std::set<uint32_t> out;
    auto it = st.graph.guilds.find(guild);
    if (it != st.graph.guilds.end()) for (const auto& [m, r] : it->second) out.insert(m);
    return out;
}
/// The players a contract concerns: player parties, and every member of a guild party.
static std::set<uint32_t> audienceOf(const SocialState& st, const std::vector<DGS::Law::Party>& parties)
{
    std::set<uint32_t> out;
    for (const auto& pt : parties)
    {
        if (pt.kind == DGS::Law::PARTY_PLAYER) out.insert(pt.id);
        else if (pt.kind == DGS::Law::PARTY_GUILD) { auto m = membersOf(st, pt.id); out.insert(m.begin(), m.end()); }
    }
    return out;
}

/// Applies a social delta (through the graph's one `apply`), fans it out with a seq (§3.7) and writes
/// it through to persistence. Every delta — a node's, or one a player's request produced — comes here.
static void commitDelta(DGS::TCPSocket& s, const std::set<int>& subscribers, int fromFd,
                        DGS::SocialDelta d, SocialState& st, DGS::StoreLink& persistence)
{
    d.seq = ++st.seqByChannel[DGS::PKT_SOCIAL_DELTA];

    // Who hears it is decided on BOTH sides of the change: a kicked member must learn it was kicked,
    // and a guild that disbands has no members left afterwards to tell.
    std::set<uint32_t> who{ d.targetUuid };
    const bool guildDelta = d.kind <= DGS::SOCIAL_GUILD_DISBAND;
    const bool partyDelta = d.kind == DGS::SOCIAL_PARTY_JOIN || d.kind == DGS::SOCIAL_PARTY_LEAVE;
    if (guildDelta) { auto m = membersOf(st, d.scopeUuid); who.insert(m.begin(), m.end()); }
    if (partyDelta) { auto it = st.parties.find(d.scopeUuid); if (it != st.parties.end()) who.insert(it->second.begin(), it->second.end()); }
    if (d.kind == DGS::SOCIAL_FRIEND_ADD || d.kind == DGS::SOCIAL_FRIEND_REMOVE) who.insert(d.scopeUuid);

    switch (d.kind)
    {
        case DGS::SOCIAL_PARTY_JOIN:  st.parties[d.scopeUuid].insert(d.targetUuid); break;
        case DGS::SOCIAL_PARTY_LEAVE: st.parties[d.scopeUuid].erase(d.targetUuid); break;
        case DGS::SOCIAL_ZONE_UPDATE: break;   // routing info; opaque to the social plane
        default: st.graph.apply(d); break;
    }
    if (guildDelta) { auto m = membersOf(st, d.scopeUuid); who.insert(m.begin(), m.end()); }
    if (partyDelta) { auto it = st.parties.find(d.scopeUuid); if (it != st.parties.end()) who.insert(it->second.begin(), it->second.end()); }
    who.erase(0u);

    DGS::Packet out; out.pack(d);
    toNodes(s, subscribers, fromFd, out);
    if (d.kind != DGS::SOCIAL_ZONE_UPDATE) toPlayers(s, subscribers, out, [&](uint32_t u) { return who.count(u) != 0; });

    // A NEW MEMBER learns the guild it joined: who is in it, and the contracts and templates the guild
    // is party to (they now bind it too).
    if (d.kind == DGS::SOCIAL_GUILD_JOIN && d.targetUuid != 0)
    {
        auto toNew = [&](uint32_t u) { return u == d.targetUuid; };
        if (auto g = st.graph.guilds.find(d.scopeUuid); g != st.graph.guilds.end())
            for (const auto& [m, r] : g->second)
                if (m != d.targetUuid)
                {
                    { DGS::Packet j; j.pack(DGS::Social::delta(DGS::SOCIAL_GUILD_JOIN, m, d.scopeUuid)); toPlayers(s, subscribers, j, toNew); }
                    { DGS::Packet k; k.pack(DGS::Social::delta(DGS::SOCIAL_GUILD_RANK, m, d.scopeUuid, r)); toPlayers(s, subscribers, k, toNew); }
                }
        const DGS::Law::Party guild{ DGS::Law::PARTY_GUILD, d.scopeUuid };
        for (const DGS::Law::Contract* c : st.law.of(guild))
        { DGS::Packet cp; DGS::Law::packContract(cp, *c); toPlayers(s, subscribers, cp, toNew); }
        for (const auto& [id, t] : st.law.templates())
            if (t.owner == guild) { DGS::Packet tp; DGS::Law::packTemplate(tp, t); toPlayers(s, subscribers, tp, toNew); }
    }

    // Write-through of guild/economy state → persistance_node (best-effort; if it is down we go on).
    persistence.send(out);

    std::cout << "[Social] delta kind=" << (int)d.kind
              << " target=" << d.targetUuid << " scope=" << d.scopeUuid
              << " seq=" << d.seq << std::endl;
}

// A node's delta (privileged: the node port, behind the cluster secret).
static void applySocialDelta(DGS::TCPSocket& s, const std::set<int>& subscribers,
                             int fd, DGS::Packet& p, SocialState& st, DGS::StoreLink& persistence)
{
    commitDelta(s, subscribers, fd, p.unpackSocialDelta(), st, persistence);
}

static void commitGuildInfo(DGS::TCPSocket& s, const std::set<int>& subscribers,
                            const DGS::Social::GuildInfo& g, SocialState& st, DGS::StoreLink& persistence)
{
    st.graph.apply(g);
    DGS::Packet out; DGS::Social::packGuildInfo(out, g);
    toNodes(s, subscribers, -1, out);
    toPlayers(s, subscribers, out, [](uint32_t) { return true; });   // a guild's NAME is public
    persistence.send(out);
}

/// A contract as it now stands: to its parties (and nodes), and written through. `extra` are players
/// who must hear it although they are no longer in its audience (a member who just left a guild).
static void commitContract(DGS::TCPSocket& s, const std::set<int>& subscribers, uint64_t id,
                           SocialState& st, DGS::StoreLink& persistence)
{
    const DGS::Law::Contract* c = st.law.contract(id);
    if (!c) return;
    DGS::Packet out; DGS::Law::packContract(out, *c);
    const std::set<uint32_t> who = audienceOf(st, c->parties);
    toNodes(s, subscribers, -1, out);
    toPlayers(s, subscribers, out, [&](uint32_t u) { return who.count(u) != 0; });
    persistence.send(out);
    std::cout << "[Social] law contract " << id << " state=" << (int)c->state
              << " records=" << c->records.size() << " (" << out.getSize() << " B)" << std::endl;
}

static void commitTemplate(DGS::TCPSocket& s, const std::set<int>& subscribers,
                           const DGS::Law::Template& t, SocialState& st, DGS::StoreLink& persistence)
{
    DGS::Packet out; DGS::Law::packTemplate(out, t);
    const std::set<uint32_t> who = audienceOf(st, { t.owner });
    toNodes(s, subscribers, -1, out);
    toPlayers(s, subscribers, out, [&](uint32_t u) { return who.count(u) != 0; });
    persistence.send(out);
}

/// What a player is told once its ticket says who it is: its own corner of the plane.
static void sendPlayerState(DGS::TCPSocket& s, int fd, uint32_t me, const SocialState& st)
{
    auto send = [&](const DGS::Packet& p) { s.send(fd, p.getRawData(), p.getSize()); };
    for (const auto& [id, name] : st.graph.names)
    { DGS::Packet p; DGS::Social::packGuildInfo(p, { id, name, 0 }); send(p); }
    if (auto f = st.graph.friends.find(me); f != st.graph.friends.end())
        for (uint32_t other : f->second)
        { DGS::Packet p; p.pack(DGS::Social::delta(DGS::SOCIAL_FRIEND_ADD, me, other)); send(p); }
    for (const auto& [from, to] : st.graph.asks)
        if (to == me) { DGS::Packet p; DGS::Social::packNotice(p, { DGS::Social::NOTICE_FRIEND_ASKED, from, 0, "", me }); send(p); }
    for (const auto& [guild, who] : st.graph.invites)
        if (who == me) { DGS::Packet p; DGS::Social::packNotice(p, { DGS::Social::NOTICE_GUILD_INVITED, 0, guild, st.graph.nameOf(guild), me }); send(p); }
    const uint32_t guild = st.graph.guildOf(me);
    if (guild)
        for (const auto& [m, r] : st.graph.guilds.at(guild))
        {
            { DGS::Packet p; p.pack(DGS::Social::delta(DGS::SOCIAL_GUILD_JOIN, m, guild)); send(p); }
            { DGS::Packet p; p.pack(DGS::Social::delta(DGS::SOCIAL_GUILD_RANK, m, guild, r)); send(p); }
        }
    for (const auto& [id, c] : st.law.contracts())
        if (audienceOf(st, c.parties).count(me)) { DGS::Packet p; DGS::Law::packContract(p, c); send(p); }
    for (const auto& [id, t] : st.law.templates())
        if (audienceOf(st, { t.owner }).count(me)) { DGS::Packet p; DGS::Law::packTemplate(p, t); send(p); }
}

/// A REQUEST: a player asking (proven by its ticket) or a node acting (for a faction, or as a player
/// named in `actor`). The node decides by social_graph.h / law.h, applies what changed, tells whoever
/// it concerns and answers THIS request — ok, or the reason it was refused.
static void handleRequest(DGS::TCPSocket& s, const std::set<int>& subscribers, int fd, DGS::Packet& p,
                          SocialState& st, DGS::StoreLink& persistence)
{
    namespace S = DGS::Social; namespace L = DGS::Law;
    S::Request r;
    if (!S::unpackRequest(p, r)) return;

    S::Reply reply; reply.reqId = r.reqId; reply.id = r.id;
    auto answer = [&](const std::string& err) {
        reply.ok = err.empty(); reply.error = err;
        DGS::Packet out; S::packReply(out, reply);
        s.send(fd, out.getRawData(), out.getSize());
    };

    L::Actor a;
    if (g_players.isPlayer(fd)) { a.uuid = g_players.identity(fd); a.node = false; }
    else                        { a.uuid = r.actor;                a.node = true;  }
    if (g_players.isPlayer(fd) && a.uuid == 0) { answer("sin identidad: el servidor no ha visto tu ticket"); return; }

    // A request is a decision, not chat, but it is still somebody typing: 20 a second per uuid at most.
    static std::map<uint32_t, uint64_t> lastAt;
    if (!a.node)
    {
        const uint64_t t = nowMs();
        auto it = lastAt.find(a.uuid);
        if (it != lastAt.end() && t - it->second < 50) { answer("demasiado rapido"); return; }
        lastAt[a.uuid] = t;
    }

    const uint32_t me = a.uuid;   // friend/guild ops: the player (a node names it in `actor`)
    const uint64_t now = wallMs();
    S::Effects fx;
    std::string err;
    std::vector<uint64_t> contractsChanged;
    const bool socialOp = r.op < S::LAW_PROPOSE;
    if (socialOp && me == 0) { answer("falta quien lo pide"); return; }

    switch (r.op)
    {
        case S::FRIEND_ASK:     err = st.graph.friendAsk(me, r.target, fx); break;
        case S::FRIEND_ACCEPT:  err = st.graph.friendAccept(me, r.target, fx); break;
        case S::FRIEND_DECLINE: err = st.graph.friendDecline(me, r.target, fx); break;
        case S::FRIEND_REMOVE:  err = st.graph.friendRemove(me, r.target, fx); break;
        case S::GUILD_CREATE:   { uint32_t g = 0; err = st.graph.guildCreate(me, r.text, fx, &g); reply.id = g; break; }
        case S::GUILD_INVITE:   err = st.graph.guildInvite(me, r.scope, r.target, fx); break;
        case S::GUILD_ACCEPT:   err = st.graph.guildAccept(me, r.scope, fx); break;
        case S::GUILD_DECLINE:  err = st.graph.guildDecline(me, r.scope, fx); break;
        case S::GUILD_LEAVE:    err = st.graph.guildLeave(me, r.scope, fx); break;
        case S::GUILD_KICK:     err = st.graph.guildKick(me, r.scope, r.target, fx); break;
        case S::GUILD_RANK:     err = st.graph.guildRank(me, r.scope, r.target, r.rank, fx); break;

        case S::LAW_PROPOSE:
        {
            DGS::Packet cp; cp.setBuffer(reinterpret_cast<const uint8_t*>(r.blob.data()), r.blob.size());
            L::Contract c;
            if (!L::unpackContract(cp, c)) { err = "contrato mal formado"; break; }
            for (const auto& pt : c.parties)
                if (pt.kind == L::PARTY_GUILD && !st.graph.guildExists(pt.id)) { err = "ese gremio no existe"; break; }
            if (!err.empty()) break;
            uint64_t id = 0;
            err = st.law.propose(std::move(c), a, now, &id);
            if (err.empty()) { reply.id = id; contractsChanged.push_back(id); }
            break;
        }
        case S::LAW_SIGN:    err = st.law.sign(r.id, a, r.party, now); contractsChanged.push_back(r.id); break;
        case S::LAW_REJECT:  err = st.law.reject(r.id, a, r.party, now, r.text); contractsChanged.push_back(r.id); break;
        case S::LAW_RESCIND: err = st.law.rescind(r.id, a, r.party, now); contractsChanged.push_back(r.id); break;
        case S::LAW_LEAVE:   err = st.law.leave(r.id, a, r.party, now, r.text); contractsChanged.push_back(r.id); break;
        case S::LAW_RECORD:  err = st.law.record(r.id, a, r.party, r.kind, r.about, r.clause, now, r.text); contractsChanged.push_back(r.id); break;
        case S::LAW_TEMPLATE_PUT:
        {
            DGS::Packet tp; tp.setBuffer(reinterpret_cast<const uint8_t*>(r.blob.data()), r.blob.size());
            L::Template t;
            if (!L::unpackTemplate(tp, t)) { err = "plantilla mal formada"; break; }
            uint64_t id = 0;
            err = st.law.putTemplate(std::move(t), a, &id);
            if (err.empty()) { reply.id = id; commitTemplate(s, subscribers, *st.law.findTemplate(id), st, persistence); }
            break;
        }
        case S::LAW_TEMPLATE_DELETE:
        {
            const L::Template* t = st.law.findTemplate(r.id);
            L::Template gone = t ? *t : L::Template{};
            err = st.law.deleteTemplate(r.id, a);
            if (err.empty()) { gone.deleted = 1; commitTemplate(s, subscribers, gone, st, persistence); }
            break;
        }
        default: err = "peticion desconocida"; break;
    }

    if (err.empty())
    {
        for (const auto& g : fx.guilds) commitGuildInfo(s, subscribers, g, st, persistence);
        for (const auto& d : fx.deltas) commitDelta(s, subscribers, fd, d, st, persistence);
        for (const auto& n : fx.notices)
        {
            DGS::Packet out; S::packNotice(out, n);
            toPlayers(s, subscribers, out, [&](uint32_t u) { return u == n.to; });
        }
        for (uint64_t id : contractsChanged) commitContract(s, subscribers, id, st, persistence);
    }
    answer(err);
    std::cout << "[Social] request op=" << (int)r.op << " by " << (a.node ? "node" : "player") << " " << a.uuid
              << (err.empty() ? " ok" : " REFUSED: " + err) << std::endl;
}

// Chat service: per-channel routing + per-uuid rate limit + ordering seq (§3.7).
static void handleChat(DGS::TCPSocket& s, const std::set<int>& subscribers, const DGS::AuthGate& gate,
                       int fd, DGS::Packet& p, SocialState& st, DGS::StoreLink& persistence)
{
    auto c = p.unpackChatMessage();

    static const uint32_t RATE_MS = 500;   // max 2 msgs/s per uuid (anti-spam)
    static std::map<uint32_t, uint64_t> lastChatAt;

    uint64_t now = nowMs();
    auto last = lastChatAt.find(c.uuid);
    if (last != lastChatAt.end() && now - last->second < RATE_MS)
    {
        std::cout << "[Social] chat rate-limit uuid=" << c.uuid
                  << " (" << (now - last->second) << "ms ago)" << std::endl;
        return;   // dropped (anti-spam) — never reaches the fan-out
    }
    lastChatAt[c.uuid] = now;
    g_fdUuid[fd] = c.uuid;   // this connection has now identified itself, by speaking

    // Local channel → routed by the zone through spatial interest; the rest by subscription here (§3.7).
    if (c.channel == DGS::CHAT_LOCAL) return;   // the owning zone emits it, not the social node
    if (c.channel > DGS::CHAT_ALLIANCE || !c.text[0]) return;
    if (auto b = st.banned.find(c.uuid); b != st.banned.end() && (b->second.first == 0 || now < b->second.first)) return;
    if (c.channel == DGS::CHAT_GUILD) c.to = st.graph.guildOf(c.uuid);
    else if (c.channel == DGS::CHAT_TRADE || c.channel == DGS::CHAT_GLOBAL) c.to = 0;
    if (!takesPart(st, c, c.uuid)) return;      // not their guild, friend or alliance

    c.seq = ++st.seqByChannel[DGS::PKT_CHAT];
    c.timestampMs = (uint32_t)std::time(nullptr);

    DGS::Packet out; out.pack(c);
    if (c.channel == DGS::CHAT_TRADE || c.channel == DGS::CHAT_GLOBAL)
        broadcastToPlayers(fd, s, subscribers, gate, out.getRawData(), out.getSize());
    else
        broadcastToParty(fd, s, subscribers, gate, st, c, out.getRawData(), out.getSize());
    // Kept for some days: the website shows these same conversations (persistance_node, survival-api).
    persistence.send(out);

    std::cout << "[Social] chat channel=" << (int)c.channel << " uuid=" << c.uuid
              << " seq=" << c.seq << std::endl;
}

// Account action (ban/permissions): applied here and forwarded to every connected zone.
static void handleAccount(DGS::TCPSocket& s, const std::set<int>& subscribers,
                          int fd, DGS::Packet& p, SocialState& st, DGS::StoreLink& persistence)
{
    auto a = p.unpackAccountAction();

    switch (a.action)
    {
        case DGS::ACC_BAN:
            st.banned[a.targetUuid] = { a.durationS ? nowMs() + (uint64_t)a.durationS * 1000 : 0,
                                        std::string(a.reason) };
            break;
        case DGS::ACC_UNBAN: st.banned.erase(a.targetUuid); break;
        case DGS::ACC_SET_PERM: st.perms[a.targetUuid] = a.permFlags; break;
        default: return;
    }

    DGS::Packet out; out.pack(a);
    broadcast(fd, s, subscribers, out.getRawData(), out.getSize());
    persistence.send(out);

    std::cout << "[Social] account action=" << (int)a.action
              << " target=" << a.targetUuid << (a.action == DGS::ACC_BAN ? " BAN" : "") << std::endl;
}

int main()
{
    // A peer hanging up must not kill the node: SIGPIPE's default action is to terminate. With it
    // ignored, `send` returns EPIPE and the reconnect paths handle it.
    // See docs/history/2026-09-03-sigpipe-kills-nodes.md
    std::signal(SIGPIPE, SIG_IGN);
    DGS::Metrics::init("social");   // GET /metrics when METRICS_PORT is set (metrics.h)
    DGS::TCPSocket socialSocket;
    const int socialPort = std::atoi(DGS::envOr("SOCIAL_TCP_PORT", "24430"));
    if (!socialSocket.listen(socialPort))
    {
        std::cerr << "[Social] Failed to listen on 24430" << std::endl;
        return 1;
    }
    std::cout << "[Social] Listening on TCP:24430 (social/account plane + chat)" << std::endl;

    // Write-through to persistence, and the RESTORE on start-up: `SocialState` is a plain local
    // variable, so without it a restart would forget every ban, guild and friendship.
    // See docs/history/2026-09-04-social-restart-unbanned-all.md
    //
    // The connect happens on a WORKER, with a deadline, so a slow or unresolvable PERSISTENCE_HOST
    // never keeps the epoll loop from accepting. See docs/history/2026-09-04-blocking-connect-dns.md
    DGS::StoreLink persistence;
    const char* persHost = DGS::envOr("PERSISTENCE_HOST", "persistence");
    int         persPort = std::atoi(DGS::envOr("PERSISTENCE_PORT", "24429"));

    std::mutex                     linkMtx;
    std::unique_ptr<DGS::TCPSocket> linkReady;
    std::vector<DGS::Packet>       restorePackets;
    std::atomic<bool>              linkPending{true};
    bool                           restoreMerged = false;

    const uint64_t startedMs = nowMs();
    const int restoreDeadlineMs = std::atoi(DGS::envOr("SOCIAL_RESTORE_MS", "2000")) + 1500;

    std::thread linkThread([&]{
        auto sock = std::unique_ptr<DGS::TCPSocket>(new DGS::TCPSocket());
        if (sock->connect(persHost, persPort, 500)) DGS::sendAuth(*sock);
        else
        {
            std::cout << "[Social] Persistence unavailable at " << persHost << ":" << persPort
                      << " -> in-memory state only" << std::endl;
            linkPending = false;
            return;
        }

        std::vector<DGS::Packet> got;
        if (!(std::string(DGS::envOr("SOCIAL_RESTORE", "")) == "0"))
        {
            DGS::Packet q; q.pack(DGS::PKT_SOCIAL_QUERY);
            sock->send(sock->getSocketFD(), q.getRawData(), q.getSize());

            const int restoreMs = std::atoi(DGS::envOr("SOCIAL_RESTORE_MS", "2000"));
            const uint64_t deadline = nowMs() + (uint64_t)restoreMs;
            // A WHOLE FRAME: a contract is larger than 8 KB, and `receive` drops what does not fit.
            std::vector<uint8_t> bufv(DGS::MAX_PACKET_SIZE);
            uint8_t* buf = bufv.data();
            bool done = false;
            while (!done && nowMs() < deadline)
            {
                pollfd pfd{ sock->getSocketFD(), POLLIN, 0 };
                if (::poll(&pfd, 1, 50) <= 0 || !(pfd.revents & POLLIN)) continue;
                const int n = sock->receive(sock->getSocketFD(), buf, bufv.size());
                if (n <= 0) break;
                DGS::Packet p; p.setBuffer(buf, (size_t)n);
                if (p.getType() == DGS::PKT_NONE) { done = true; break; }
                got.push_back(p);
            }
            std::cout << "[Social] restored " << got.size() << " social records"
                      << (done ? "" : " (answer incomplete)") << std::endl;
        }

        { std::lock_guard<std::mutex> lk(linkMtx);
          restorePackets = std::move(got);
          linkReady = std::move(sock); }
        linkPending = false;
    });

    // NODE-ONLY PORT: zones subscribe here to learn bans and guild changes, and a subscriber can also
    // ISSUE a ban. Unauthenticated, anyone who could reach it could ban any account in the world.
    DGS::AuthGate gate("Social");
    gate.announce();

    int epollFD = epoll_create1(0);
    epoll_event ev;
    ev.events  = EPOLLIN;
    ev.data.fd = socialSocket.getSocketFD();
    epoll_ctl(epollFD, EPOLL_CTL_ADD, socialSocket.getSocketFD(), &ev);

    epoll_event events[64];
    std::set<int> subscribers;
    SocialState st;

    // THE PLAYER PORT (SOCIAL_PLAYER_PORT, default 24440; 0 = off — include/dgs/player_listener.h). The
    // game's chat comes here; with mutual TLS on the port above a player could not connect at all. On
    // this port a player may only CHAT (and receives what is broadcast to subscribers); bans and guild
    // edits are refused there even with the cluster secret. Armed in the loop only once the restored
    // state is merged — the same "not ready, leave it waiting" the node port gets from its backlog.
    DGS::PlayerListener& players = g_players;
    if (!players.start(std::atoi(DGS::envOr("SOCIAL_PLAYER_PORT", "24440")), "Social")) return 1;
    bool playersArmed = false;

    std::map<int, DGS::PacketFramer> framers;   // one per connection (event_loop.h)
    std::vector<int> again;                      // TLS fds with decrypted bytes epoll cannot see
    while (true)
    {
        // A BOUNDED WAIT: the restored state arrives on a worker and is merged here, on the thread that
        // owns `st`. With `-1` a node nobody talks to would never restore.
        int n = epoll_wait(epollFD, events, 64, again.empty() ? 200 : 0);
        for (int rfd : again) { if (n < 64) { events[n].data.fd = rfd; events[n].events = EPOLLIN; ++n; } }
        again.clear();

        // The restored social plane, applied exactly once, through the SAME handlers that apply a live
        // delta. Replaying it any other way would be a second implementation of the rules, free to
        // disagree with the first.
        // DO NOT SERVE STATE YOU HAVE NOT LOADED: a subscriber accepted before the restore would be
        // told "nobody is banned", and live deltas would be applied with persistence not yet connected
        // (lost writes). Connections wait in the listen backlog, which is what a backlog is for.
        //
        // Bounded, though: a database that never answers must not keep the social plane offline for
        // ever. Past the deadline the node starts serving and says plainly that its state may be
        // incomplete, rather than pretending.
        if (!restoreMerged && linkPending.load() && nowMs() - startedMs > (uint64_t)restoreDeadlineMs)
        {
            std::cerr << "[Social] persistence did not answer in " << restoreDeadlineMs
                      << " ms -> serving WITHOUT restored state (bans may be missing)" << std::endl;
            restoreMerged = true;
            persistence.start(persHost, persPort, nullptr);
        }

        if (!restoreMerged && !linkPending.load())
        {
            restoreMerged = true;
            std::vector<DGS::Packet> pending;
            { std::lock_guard<std::mutex> lk(linkMtx);
              pending.swap(restorePackets);   // swap, not move: restorePackets is left defined-empty
              persistence.start(persHost, persPort, std::move(linkReady)); }

            int applied = 0;
            for (auto& p : pending)
            {
                // Applied to the local state only: this is state coming BACK, not new decisions, so it
                // is neither re-broadcast nor written through again.
                try {
                    if (p.getType() == DGS::PKT_SOCIAL_DELTA)
                    {
                        const DGS::SocialDelta d = p.unpackSocialDelta();
                        if (d.kind == DGS::SOCIAL_GUILD_JOIN || d.kind == DGS::SOCIAL_GUILD_RANK ||
                            d.kind == DGS::SOCIAL_FRIEND_ADD)
                            st.graph.apply(d);   // the ONE meaning of a delta (social_graph.h)
                        ++applied;
                    }
                    else if (p.getType() == DGS::PKT_GUILD_INFO)
                    {
                        DGS::Social::GuildInfo g;
                        if (DGS::Social::unpackGuildInfo(p, g)) { st.graph.apply(g); ++applied; }
                    }
                    else if (p.getType() == DGS::PKT_LAW_CONTRACT)
                    {
                        DGS::Law::Contract c;
                        if (DGS::Law::unpackContract(p, c)) { st.law.restore(c); ++applied; }
                    }
                    else if (p.getType() == DGS::PKT_LAW_TEMPLATE)
                    {
                        DGS::Law::Template t;
                        if (DGS::Law::unpackTemplate(p, t) && !t.deleted) { st.law.restore(t); ++applied; }
                    }
                    else if (p.getType() == DGS::PKT_ACCOUNT)
                    {
                        const DGS::AccountAction a = p.unpackAccountAction();
                        if (a.action == DGS::ACC_BAN)
                            st.banned[a.targetUuid] = { a.durationS ? nowMs() + (uint64_t)a.durationS * 1000 : 0,
                                                        std::string(a.reason) };
                        else if (a.action == DGS::ACC_SET_PERM)
                            st.perms[a.targetUuid] = a.permFlags;
                        ++applied;
                    }
                } catch (const std::exception&) { /* malformed record: skip it, stay up */ }
            }
            if (applied > 0)
                std::cout << "[Social] applied " << applied << " restored records ("
                          << st.banned.size() << " bans, " << st.graph.guilds.size() << " guilds, "
                          << st.law.contracts().size() << " contracts)" << std::endl;
        }

        // THE LAW'S CLOCK: contracts that ran out of time end, and their parties hear it. Once a second
        // is enough for a duration counted in seconds, and keeps the scan off every 200 ms wake-up.
        static uint64_t lastLawTick = 0;
        if (restoreMerged && nowMs() - lastLawTick >= 1000)
        {
            lastLawTick = nowMs();
            for (uint64_t id : st.law.tick(wallMs())) commitContract(socialSocket, subscribers, id, st, persistence);
        }

        if (restoreMerged && !playersArmed && players.eventFd() >= 0)
        {
            ev.data.fd = players.eventFd();
            epoll_ctl(epollFD, EPOLL_CTL_ADD, players.eventFd(), &ev);
            playersArmed = true;
        }

        for (int i = 0; i < n; i++)
        {
            int fd = events[i].data.fd;

            if (fd == players.eventFd())
            {
                players.drain(socialSocket, [&](int c) {
                    subscribers.insert(c);
                    ev.data.fd = c;
                    epoll_ctl(epollFD, EPOLL_CTL_ADD, c, &ev);
                    std::cout << "[Social] Player connected FD=" << c << std::endl;
                    sendStateTo(socialSocket, c, st, /*player*/ true);
                }, &again);
                continue;
            }

            if (fd == socialSocket.getSocketFD())
            {
                // Not ready yet: leave it in the backlog rather than answer with an empty world.
                if (!restoreMerged) continue;
                int newFD = socialSocket.accept();
                if (newFD < 0) continue;
                subscribers.insert(newFD);
                ev.data.fd = newFD;
                epoll_ctl(epollFD, EPOLL_CTL_ADD, newFD, &ev);
                std::cout << "[Social] Subscriber connected FD=" << newFD << std::endl;
                sendStateTo(socialSocket, newFD, st);   // what it missed before it arrived
            }
            else if (subscribers.count(fd))
            {
                // Non-blocking, framed per connection (include/dgs/event_loop.h): a peer holding half a
                // frame cannot freeze this loop. See docs/history/2026-11-28-slowloris-half-frame.md
                if (!DGS::drainFrames(socialSocket, fd, framers[fd], again, "Social", [&](DGS::Packet& p) {

                    // PLAYER PORT: a ticket, then chat — and no `gate` (a cluster secret grants nothing here).
                    if (players.isPlayer(fd))
                    {
                        if (p.getType() == DGS::PKT_PLAYER_AUTH)
                        {
                            std::string ticket, profile; uint32_t who = 0;
                            if (DGS::unpackPlayerAuth(p, ticket, &profile) && DGS::verifyTicket(ticket, (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count(), who))
                            {
                                players.bindIdentity(fd, who);
                                g_fdUuid[fd] = who;
                                sendPlayerState(socialSocket, fd, who, st);   // now we know whose corner to send
                                if (!profile.empty())
                                {
                                    DGS::Packet out; out.packPlayerProfile(who, profile);
                                    persistence.send(out);
                                }
                            }
                            else
                                std::cerr << "[Social] player fd=" << fd << ": invalid or expired ticket" << std::endl;
                            return;
                        }
                        // A player may CHAT and ASK (befriend, guilds, the Law). It never writes the plane
                        // directly: the node decides every request (social_graph.h, law.h).
                        if (p.getType() == DGS::PKT_SOCIAL_REQUEST)
                        {
                            try { handleRequest(socialSocket, subscribers, fd, p, st, persistence); }
                            catch (const std::exception& ex) { std::cerr << "[Social] bad request dropped: " << ex.what() << std::endl; }
                            return;
                        }
                        if (p.getType() != DGS::PKT_CHAT) { players.forbidden(fd, (int)p.getType()); return; }
                        // A ChatMessage carries the uuid the client WROTE. With tickets (a cluster secret to
                        // verify them) it must match the uuid this connection proved; without a secret the
                        // node cannot tell, and says so. See docs/history/2026-11-29-chat-impersonation.md
                        uint8_t tk[32];
                        if (DGS::ticketKey(tk))
                        {
                            DGS::ChatMessage peek{};
                            try { DGS::Packet cp = p; peek = cp.unpackChatMessage(); } catch (...) { return; }
                            const uint32_t who = players.identity(fd);
                            if (who == 0 || peek.uuid != who)
                            {
                                players.forbidden(fd, (int)p.getType());
                                return;
                            }
                        }
                    }
                    if (!players.isPlayer(fd) && gate.consume(fd, p)) return;

                    // THIS PORT SERVES BOTH NODES AND PLAYERS, so it cannot be gated wholesale —
                    // the same split the head already makes for the same reason. A player's client sends
                    // chat here and has no business holding the cluster secret; what stays privileged is
                    // everything that CHANGES the world's social state: banning somebody, editing a guild.
                    //
                    // Chat arriving from a stranger is not a hole in the way an unauthenticated ban would
                    // be: it is rate-limited per uuid, it is checked against the ban list, and it is the
                    // one thing this node exists to carry for players.
                    const DGS::PacketType t = p.getType();
                    const bool privileged = t == DGS::PKT_SOCIAL_DELTA || t == DGS::PKT_ACCOUNT ||
                                            t == DGS::PKT_SOCIAL_REQUEST;   // a NODE acting (for a faction)
                    if (privileged && !gate.allows(fd)) { gate.refuse(fd, (int)t); return; }

                    // The handlers decode with the throwing `unpack*`: a bad packet costs that packet, not
                    // the node. See docs/history/2026-11-28-malformed-packet-terminate.md
                    try {
                        switch (t)
                        {
                            case DGS::PKT_SOCIAL_DELTA: applySocialDelta(socialSocket, subscribers, fd, p, st, persistence); break;
                            case DGS::PKT_CHAT:         handleChat(socialSocket, subscribers, gate, fd, p, st, persistence); break;
                            case DGS::PKT_ACCOUNT:      handleAccount(socialSocket, subscribers, fd, p, st, persistence); break;
                            case DGS::PKT_SOCIAL_REQUEST: handleRequest(socialSocket, subscribers, fd, p, st, persistence); break;
                            default: break;
                        }
                    } catch (const std::exception& ex) {
                        std::cerr << "[Social] malformed packet type " << (int)t << " (" << p.getSize()
                                  << " B) from fd=" << fd << " dropped: " << ex.what() << std::endl;
                    }
                }))
                {
                    epoll_ctl(epollFD, EPOLL_CTL_DEL, fd, nullptr);
                    socialSocket.closeClient(fd);
                    subscribers.erase(fd);
                    gate.forget(fd);
                    players.forget(fd);
                    framers.erase(fd);
                    g_fdUuid.erase(fd);
                }
            }
        }
    }

    return 0;
}
