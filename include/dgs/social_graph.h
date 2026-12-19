#ifndef DGS_SOCIAL_GRAPH_H
#define DGS_SOCIAL_GRAPH_H
// ─────────────────────────────────────────────────────────────────────────────────────────────────
// THE SOCIAL GRAPH — friends and guilds, and what a PLAYER may ask of them.
//
// Until this existed every change here was privileged: only a node could make two players friends or
// put somebody in a guild, so a player could not ask, accept or refuse anything. Now a player sends a
// REQUEST and the social node decides by these rules:
//
//   · FRIENDS are not a contract: ask, the other accepts or declines, either removes it. Asking
//     somebody who already asked you IS accepting. Both sides are written (A→B and B→A).
//   · GUILDS: create one (you lead it), invite (officers and the leader), accept or decline the
//     invite, leave, kick (only somebody of a lower rank), rank (the leader; naming another leader
//     hands leadership over). One guild per player. The last member out disbands it; the leader
//     cannot walk out of a guild with people in it without handing it over first.
//   · CONTRACTS (alliances, mutual aid, payments…) are the Law's: law.h.
//
// Pure: no sockets. An operation either refuses (the reason, for the player) or says what CHANGES —
// as SocialDeltas the node applies through the one `apply` every other path uses (live, restored,
// node-issued), so there is a single implementation of what a delta means.
//
// Pending asks and invites are SESSION state, like parties: a restart of the social node forgets
// them (the asker asks again). Friendships, guilds and contracts are durable.
// ─────────────────────────────────────────────────────────────────────────────────────────────────
#include "include/dgs/packet.h"
#include "include/dgs/types.h"

#include <algorithm>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace DGS::Social
{
    enum Rank : uint8_t { RANK_MEMBER = 0, RANK_OFFICER = 1, RANK_LEADER = 2, RANK_NONE = 0xFF };

    static constexpr size_t MAX_GUILD_NAME   = 32;
    static constexpr size_t MAX_PENDING_ASKS = 64;   // per asker: an anti-spam bound, not a design limit

    enum Op : uint8_t
    {
        FRIEND_ASK = 1, FRIEND_ACCEPT = 2, FRIEND_DECLINE = 3, FRIEND_REMOVE = 4,
        GUILD_CREATE = 10, GUILD_INVITE = 11, GUILD_ACCEPT = 12, GUILD_DECLINE = 13,
        GUILD_LEAVE = 14, GUILD_KICK = 15, GUILD_RANK = 16,
        LAW_PROPOSE = 20, LAW_SIGN = 21, LAW_REJECT = 22, LAW_RESCIND = 23, LAW_LEAVE = 24,
        LAW_RECORD = 25, LAW_TEMPLATE_PUT = 26, LAW_TEMPLATE_DELETE = 27
    };

    enum NoticeKind : uint8_t
    {
        NOTICE_FRIEND_ASKED    = 0,   ///< `from` wants to be your friend
        NOTICE_FRIEND_DECLINED = 1,   ///< `from` declined (or withdrew) the ask
        NOTICE_GUILD_INVITED   = 2,   ///< `from` invites you into guild `scope`
        NOTICE_GUILD_DECLINED  = 3    ///< `from` declined the invite into `scope`
    };

    /// PKT_SOCIAL_REQUEST. Which fields matter depends on `op` (see the node's dispatcher).
    struct Request
    {
        uint32_t    reqId  = 0;      ///< echoed in the reply
        uint8_t     op     = 0;
        uint32_t    actor  = 0;      ///< NODES ONLY: whom the server acts as (0 = itself). Ignored from a player
        uint32_t    target = 0;      ///< a player
        uint32_t    scope  = 0;      ///< a guild
        uint64_t    id     = 0;      ///< a contract / template
        uint8_t     party  = 0;      ///< party index the actor speaks for
        uint8_t     kind   = 0;      ///< Law record kind
        uint8_t     about  = 0;      ///< party index a record concerns
        uint8_t     clause = 0;
        uint8_t     rank   = 0;
        std::string text;            ///< a name, a reason, a record's words
        std::string blob;            ///< a whole contract / template (its own packet's bytes)
    };

    struct Reply  { uint32_t reqId = 0; uint8_t ok = 0; uint64_t id = 0; std::string error; };
    struct Notice { uint8_t kind = 0; uint32_t from = 0; uint32_t scope = 0; std::string text; uint32_t to = 0; /* to: not on the wire */ };
    struct GuildInfo { uint32_t id = 0; std::string name; uint8_t deleted = 0; };

    // ── WIRE ────────────────────────────────────────────────────────────────────────────────────
    inline void packRequest(Packet& p, const Request& r)
    {
        p.clear(); p.write<PacketType>(PKT_SOCIAL_REQUEST);
        p.write<uint32_t>(r.reqId); p.write<uint8_t>(r.op); p.write<uint32_t>(r.actor);
        p.write<uint32_t>(r.target); p.write<uint32_t>(r.scope); p.write<uint64_t>(r.id);
        p.write<uint8_t>(r.party); p.write<uint8_t>(r.kind); p.write<uint8_t>(r.about);
        p.write<uint8_t>(r.clause); p.write<uint8_t>(r.rank);
        p.writeString(r.text.substr(0, 512)); p.writeString(r.blob);
    }
    inline bool unpackRequest(Packet p, Request& r)
    {
        if (p.getType() != PKT_SOCIAL_REQUEST) return false;
        r = Request{};
        try {
            p.unpackPacketType();
            r.reqId = p.read<uint32_t>(); r.op = p.read<uint8_t>(); r.actor = p.read<uint32_t>();
            r.target = p.read<uint32_t>(); r.scope = p.read<uint32_t>(); r.id = p.read<uint64_t>();
            r.party = p.read<uint8_t>(); r.kind = p.read<uint8_t>(); r.about = p.read<uint8_t>();
            r.clause = p.read<uint8_t>(); r.rank = p.read<uint8_t>();
            r.text = p.readString(); r.blob = p.readString();
        } catch (const std::exception&) { return false; }
        return r.text.size() <= 512;
    }
    inline void packReply(Packet& p, const Reply& r)
    {
        p.clear(); p.write<PacketType>(PKT_SOCIAL_REPLY);
        p.write<uint32_t>(r.reqId); p.write<uint8_t>(r.ok); p.write<uint64_t>(r.id); p.writeString(r.error);
    }
    inline bool unpackReply(Packet p, Reply& r)
    {
        if (p.getType() != PKT_SOCIAL_REPLY) return false;
        try { p.unpackPacketType(); r.reqId = p.read<uint32_t>(); r.ok = p.read<uint8_t>(); r.id = p.read<uint64_t>(); r.error = p.readString(); }
        catch (const std::exception&) { return false; }
        return true;
    }
    inline void packNotice(Packet& p, const Notice& n)
    {
        p.clear(); p.write<PacketType>(PKT_SOCIAL_NOTICE);
        p.write<uint8_t>(n.kind); p.write<uint32_t>(n.from); p.write<uint32_t>(n.scope); p.writeString(n.text);
    }
    inline bool unpackNotice(Packet p, Notice& n)
    {
        if (p.getType() != PKT_SOCIAL_NOTICE) return false;
        try { p.unpackPacketType(); n.kind = p.read<uint8_t>(); n.from = p.read<uint32_t>(); n.scope = p.read<uint32_t>(); n.text = p.readString(); }
        catch (const std::exception&) { return false; }
        return true;
    }
    inline void packGuildInfo(Packet& p, const GuildInfo& g)
    {
        p.clear(); p.write<PacketType>(PKT_GUILD_INFO);
        p.write<uint32_t>(g.id); p.writeString(g.name); p.write<uint8_t>(g.deleted);
    }
    inline bool unpackGuildInfo(Packet p, GuildInfo& g)
    {
        if (p.getType() != PKT_GUILD_INFO) return false;
        try { p.unpackPacketType(); g.id = p.read<uint32_t>(); g.name = p.readString(); g.deleted = p.read<uint8_t>(); }
        catch (const std::exception&) { return false; }
        return g.name.size() <= MAX_GUILD_NAME;
    }

    /// What an operation changes. The node applies `deltas` (and broadcasts/persists them), publishes
    /// `guilds` and delivers `notices`.
    struct Effects
    {
        std::vector<SocialDelta> deltas;
        std::vector<GuildInfo>   guilds;
        std::vector<Notice>      notices;
    };

    inline SocialDelta delta(uint8_t kind, uint32_t target, uint32_t scope, uint8_t rank = 0)
    {
        SocialDelta d{}; d.kind = kind; d.targetUuid = target; d.scopeUuid = scope; d.rank = rank;
        return d;
    }

    class Graph
    {
    public:
        std::map<uint32_t, std::map<uint32_t, uint8_t>> guilds;    // guildId → {member → rank}
        std::map<uint32_t, std::string>                 names;     // guildId → name
        std::map<uint32_t, std::set<uint32_t>>          friends;   // uuid → {friend}
        std::set<std::pair<uint32_t, uint32_t>>         asks;      // (from, to): pending friend asks
        std::set<std::pair<uint32_t, uint32_t>>         invites;   // (guild, uuid): pending invites

        /// THE meaning of a delta. Every path (live, node-issued, restored) goes through here.
        void apply(const SocialDelta& d)
        {
            switch (d.kind)
            {
                case SOCIAL_GUILD_JOIN:    guilds[d.scopeUuid][d.targetUuid] = RANK_MEMBER; invites.erase({ d.scopeUuid, d.targetUuid }); break;
                case SOCIAL_GUILD_LEAVE:   { auto it = guilds.find(d.scopeUuid); if (it != guilds.end()) { it->second.erase(d.targetUuid); if (it->second.empty()) guilds.erase(it); } } break;
                case SOCIAL_GUILD_RANK:    { auto it = guilds.find(d.scopeUuid); if (it != guilds.end() && it->second.count(d.targetUuid)) it->second[d.targetUuid] = d.rank; } break;
                case SOCIAL_GUILD_DISBAND: guilds.erase(d.scopeUuid); names.erase(d.scopeUuid);
                                           for (auto it = invites.begin(); it != invites.end();) it = it->first == d.scopeUuid ? invites.erase(it) : std::next(it);
                                           break;
                case SOCIAL_FRIEND_ADD:    friends[d.targetUuid].insert(d.scopeUuid); asks.erase({ d.targetUuid, d.scopeUuid }); asks.erase({ d.scopeUuid, d.targetUuid }); break;
                case SOCIAL_FRIEND_REMOVE: { auto it = friends.find(d.targetUuid); if (it != friends.end()) { it->second.erase(d.scopeUuid); if (it->second.empty()) friends.erase(it); } } break;
                default: break;
            }
        }
        void apply(const GuildInfo& g) { if (g.deleted) names.erase(g.id); else names[g.id] = g.name; }

        uint8_t rankOf(uint32_t guild, uint32_t uuid) const
        {
            auto g = guilds.find(guild);
            if (g == guilds.end()) return RANK_NONE;
            auto m = g->second.find(uuid);
            return m == g->second.end() ? RANK_NONE : m->second;
        }
        uint32_t guildOf(uint32_t uuid) const
        {
            for (const auto& [id, m] : guilds) if (m.count(uuid)) return id;
            return 0;
        }
        bool areFriends(uint32_t a, uint32_t b) const { auto it = friends.find(a); return it != friends.end() && it->second.count(b); }
        bool guildExists(uint32_t g) const { return guilds.count(g) != 0; }

        // ── FRIENDS ─────────────────────────────────────────────────────────────────────────────
        std::string friendAsk(uint32_t me, uint32_t other, Effects& fx)
        {
            if (other == 0 || other == me) return "no puedes pedirte amistad a ti";
            if (areFriends(me, other)) return "ya sois amigos";
            if (asks.count({ other, me })) return friendAccept(me, other, fx);   // they asked first: that is a yes
            if (asks.count({ me, other })) return "ya se lo pediste";
            size_t mine = 0;
            for (const auto& a : asks) mine += a.first == me;
            if (mine >= MAX_PENDING_ASKS) return "tienes demasiadas peticiones sin contestar";
            asks.insert({ me, other });
            fx.notices.push_back({ NOTICE_FRIEND_ASKED, me, 0, "", other });
            return "";
        }
        std::string friendAccept(uint32_t me, uint32_t from, Effects& fx)
        {
            if (!asks.count({ from, me })) return "esa persona no te pidio amistad";
            asks.erase({ from, me });
            fx.deltas.push_back(delta(SOCIAL_FRIEND_ADD, me, from));
            fx.deltas.push_back(delta(SOCIAL_FRIEND_ADD, from, me));
            return "";
        }
        /// Declines an ask TO me, or withdraws one FROM me.
        std::string friendDecline(uint32_t me, uint32_t other, Effects& fx)
        {
            if (asks.erase({ other, me })) { fx.notices.push_back({ NOTICE_FRIEND_DECLINED, me, 0, "", other }); return ""; }
            if (asks.erase({ me, other })) { fx.notices.push_back({ NOTICE_FRIEND_DECLINED, me, 0, "", other }); return ""; }
            return "no hay ninguna peticion entre vosotros";
        }
        std::string friendRemove(uint32_t me, uint32_t other, Effects& fx)
        {
            if (!areFriends(me, other) && !areFriends(other, me)) return "no sois amigos";
            fx.deltas.push_back(delta(SOCIAL_FRIEND_REMOVE, me, other));
            fx.deltas.push_back(delta(SOCIAL_FRIEND_REMOVE, other, me));
            return "";
        }

        // ── GUILDS ──────────────────────────────────────────────────────────────────────────────
        std::string guildCreate(uint32_t me, const std::string& name, Effects& fx, uint32_t* outId = nullptr)
        {
            if (name.empty() || name.size() > MAX_GUILD_NAME) return "el gremio necesita un nombre (hasta 32 letras)";
            if (guildOf(me)) return "ya estas en un gremio";
            for (const auto& [_, n] : names) if (n == name) return "ya hay un gremio con ese nombre";
            uint32_t id = 1;
            if (!guilds.empty()) id = std::max(id, guilds.rbegin()->first + 1);
            if (!names.empty())  id = std::max(id, names.rbegin()->first + 1);
            fx.guilds.push_back({ id, name, 0 });
            fx.deltas.push_back(delta(SOCIAL_GUILD_JOIN, me, id));
            fx.deltas.push_back(delta(SOCIAL_GUILD_RANK, me, id, RANK_LEADER));
            if (outId) *outId = id;
            return "";
        }
        std::string guildInvite(uint32_t me, uint32_t guild, uint32_t who, Effects& fx)
        {
            const uint8_t r = rankOf(guild, me);
            if (r == RANK_NONE || r < RANK_OFFICER) return "solo el lider y los oficiales invitan";
            if (who == 0 || rankOf(guild, who) != RANK_NONE) return "ya es del gremio";
            if (invites.count({ guild, who })) return "ya esta invitado";
            invites.insert({ guild, who });
            fx.notices.push_back({ NOTICE_GUILD_INVITED, me, guild, nameOf(guild), who });
            return "";
        }
        std::string guildAccept(uint32_t me, uint32_t guild, Effects& fx)
        {
            if (!invites.count({ guild, me })) return "no tienes invitacion de ese gremio";
            if (!guildExists(guild)) { invites.erase({ guild, me }); return "ese gremio ya no existe"; }
            if (guildOf(me)) return "ya estas en un gremio: sal antes";
            fx.deltas.push_back(delta(SOCIAL_GUILD_JOIN, me, guild));
            return "";
        }
        std::string guildDecline(uint32_t me, uint32_t guild, Effects& fx)
        {
            if (!invites.erase({ guild, me })) return "no tienes invitacion de ese gremio";
            // The officers hear it from the guild itself: tell every leader/officer online.
            if (auto g = guilds.find(guild); g != guilds.end())
                for (const auto& [m, r] : g->second)
                    if (r >= RANK_OFFICER) fx.notices.push_back({ NOTICE_GUILD_DECLINED, me, guild, nameOf(guild), m });
            return "";
        }
        std::string guildLeave(uint32_t me, uint32_t guild, Effects& fx)
        {
            const uint8_t r = rankOf(guild, me);
            if (r == RANK_NONE) return "no eres de ese gremio";
            const size_t n = guilds[guild].size();
            if (n == 1)
            {
                fx.deltas.push_back(delta(SOCIAL_GUILD_LEAVE, me, guild));
                fx.deltas.push_back(delta(SOCIAL_GUILD_DISBAND, 0, guild));
                fx.guilds.push_back({ guild, nameOf(guild), 1 });
                return "";
            }
            if (r == RANK_LEADER) return "pasa el liderazgo antes de salir";
            fx.deltas.push_back(delta(SOCIAL_GUILD_LEAVE, me, guild));
            return "";
        }
        std::string guildKick(uint32_t me, uint32_t guild, uint32_t who, Effects& fx)
        {
            const uint8_t r = rankOf(guild, me), w = rankOf(guild, who);
            if (r == RANK_NONE || r < RANK_OFFICER) return "solo el lider y los oficiales expulsan";
            if (w == RANK_NONE) return "no es del gremio";
            if (who == me) return "para irte, sal del gremio";
            if (w >= r) return "solo a alguien de rango menor";
            fx.deltas.push_back(delta(SOCIAL_GUILD_LEAVE, who, guild));
            return "";
        }
        /// The leader sets ranks. Naming another LEADER hands it over (the old one becomes officer).
        std::string guildRank(uint32_t me, uint32_t guild, uint32_t who, uint8_t rank, Effects& fx)
        {
            if (rankOf(guild, me) != RANK_LEADER) return "solo el lider da rangos";
            if (rankOf(guild, who) == RANK_NONE) return "no es del gremio";
            if (who == me) return "el lider no se cambia el rango: nombra a otro lider";
            if (rank > RANK_LEADER) return "rango no valido";
            fx.deltas.push_back(delta(SOCIAL_GUILD_RANK, who, guild, rank));
            if (rank == RANK_LEADER) fx.deltas.push_back(delta(SOCIAL_GUILD_RANK, me, guild, RANK_OFFICER));
            return "";
        }

        std::string nameOf(uint32_t guild) const { auto it = names.find(guild); return it == names.end() ? std::string() : it->second; }
    };
}

#endif // DGS_SOCIAL_GRAPH_H
