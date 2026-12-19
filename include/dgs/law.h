#ifndef DGS_LAW_H
#define DGS_LAW_H
// ─────────────────────────────────────────────────────────────────────────────────────────────────
// LAW — the contracts of the world, and the record of what happened to them.
//
// An ALLIANCE is not a special kind of thing here: it is a CONTRACT whose clauses say "no aggression"
// and "mutual defence". So is a loan, a job for an empire, a right of way through a guild's land. The
// Law is the one interface for all of them:
//
//   · PARTIES: players, guilds (acting through their leader and officers) and factions (empires,
//     peoples — only the game's own server, a NODE, acts for them);
//   · CLAUSES: each one an opaque `kind` + `params` the game defines, with its own PENALTY and REWARD
//     sections. The DGS never interprets them: what "access" or "payment" means is game content;
//   · DURATION (0 = until rescinded), SIGNATURES (it binds nobody until every party has signed) and a
//     RECORD that only grows: proposed, signed, rejected, breached, fulfilled, rescinded, expired.
//
// THE LAW RECORDS, IT DOES NOT ENFORCE. A breach is written down with the clause it broke and who
// reported it, and the contract carries the penalty that clause names; what then happens (a fine paid
// from a bond, a bounty, a reputation) is the game's — and the record is what it reads. Nobody can
// erase a record: not the accused, not the accuser.
//
// TEMPLATES: a named set of clauses with a default duration. The game ships its own (alliance, mutual
// aid…) as data; a guild or player can write theirs through the Law and use them as often as they
// like. A contract COPIES its template's clauses: editing a template later never rewrites a signed
// contract.
//
// Pure: no sockets, no clock (callers pass `nowMs`, wall time, because contracts outlive restarts).
// ─────────────────────────────────────────────────────────────────────────────────────────────────
#include "include/dgs/packet.h"
#include "include/dgs/types.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace DGS::Law
{
    // Bounds keep one contract in one frame (< MAX_PACKET_SIZE) and out of the abuse business.
    static constexpr size_t   MAX_PARTIES        = 8;
    static constexpr size_t   MAX_CLAUSES        = 16;
    static constexpr size_t   MAX_TITLE          = 96;
    static constexpr size_t   MAX_KIND           = 32;
    static constexpr size_t   MAX_CLAUSE_TEXT    = 400;   // params / penalty / reward, each
    static constexpr size_t   MAX_RECORD_TEXT    = 200;
    static constexpr size_t   MAX_CONTRACT_BYTES = 16384; // the record grows until this; then it is FULL
    static constexpr size_t   MAX_TEMPLATES_PER_OWNER = 32;

    enum PartyKind : uint8_t { PARTY_PLAYER = 0, PARTY_GUILD = 1, PARTY_FACTION = 2 };

    struct Party
    {
        uint8_t  kind = PARTY_PLAYER;
        uint32_t id   = 0;
        bool operator==(const Party& o) const { return kind == o.kind && id == o.id; }
        bool operator<(const Party& o) const { return kind != o.kind ? kind < o.kind : id < o.id; }
    };

    static constexpr uint8_t BINDS_ALL = 0xFF;

    struct Clause
    {
        std::string kind;              ///< game-defined: "no_aggression", "mutual_defense", "payment", "access"…
        std::string params;            ///< game-defined (the game writes JSON; the Law stores text)
        std::string penalty;           ///< what breaking it costs — the game's words/data
        std::string reward;            ///< what keeping it earns
        uint8_t     binds = BINDS_ALL; ///< the party index it obliges, or every party
    };

    enum State : uint8_t
    {
        PROPOSED  = 0,   ///< waiting for signatures; binds nobody
        ACTIVE    = 1,   ///< every party signed
        ENDED     = 2,   ///< expired, rescinded by all, or left by one (the record says which)
        CANCELLED = 3    ///< rejected or withdrawn before it ever bound anybody
    };

    enum RecordKind : uint8_t
    {
        REC_PROPOSED  = 0,
        REC_SIGNED    = 1,
        REC_REJECTED  = 2,
        REC_WITHDRAWN = 3,   ///< the proposer took it back before it was active
        REC_ACTIVE    = 4,
        REC_RESCIND   = 5,   ///< a party agrees to end it; when all have, it ends
        REC_ENDED     = 6,   ///< rescinded by everybody
        REC_LEFT      = 7,   ///< one party walked out of an active contract (the record keeps it)
        REC_EXPIRED   = 8,
        REC_BREACH    = 9,   ///< `party` broke `clause` (reported by `actor`)
        REC_FULFILLED = 10,  ///< `party` kept `clause`
        REC_NOTE      = 11
    };

    struct Record
    {
        uint64_t    atMs   = 0;
        uint8_t     kind   = REC_NOTE;
        uint32_t    actor  = 0;            ///< player uuid, 0 = the server itself
        uint8_t     party  = BINDS_ALL;    ///< party index it concerns
        uint8_t     clause = BINDS_ALL;    ///< clause index it concerns
        std::string text;
    };

    struct Contract
    {
        uint64_t             id = 0;
        std::string          title;
        std::string          templateName;   ///< where its clauses came from ("" = written by hand)
        uint8_t              proposer = 0;   ///< party index that proposed it
        std::vector<Party>   parties;
        std::vector<Clause>  clauses;
        uint32_t             durationS = 0;  ///< from activation; 0 = until rescinded
        uint64_t             createdMs = 0, activeMs = 0, endsMs = 0;
        uint8_t              state = PROPOSED;
        std::vector<uint8_t> signedBy;       ///< per party
        std::vector<uint8_t> rescinds;       ///< per party
        std::vector<Record>  records;

        int partyIndex(const Party& p) const
        {
            for (size_t i = 0; i < parties.size(); ++i) if (parties[i] == p) return (int)i;
            return -1;
        }
    };

    struct Template
    {
        uint64_t            id = 0;
        std::string         name;
        Party               owner;           ///< who may edit it (and whose list it is in)
        std::vector<Clause> clauses;
        uint32_t            durationS = 0;
        uint8_t             deleted = 0;     ///< on the wire: "forget it"
    };

    // ── WIRE ────────────────────────────────────────────────────────────────────────────────────
    inline void writeClauses(Packet& p, const std::vector<Clause>& cs)
    {
        p.write<uint8_t>((uint8_t)std::min(cs.size(), MAX_CLAUSES));
        for (size_t i = 0; i < cs.size() && i < MAX_CLAUSES; ++i)
        {
            p.writeString(cs[i].kind); p.writeString(cs[i].params);
            p.writeString(cs[i].penalty); p.writeString(cs[i].reward);
            p.write<uint8_t>(cs[i].binds);
        }
    }
    inline bool readClauses(Packet& p, std::vector<Clause>& cs)
    {
        const uint8_t n = p.read<uint8_t>();
        if (n > MAX_CLAUSES) return false;
        cs.resize(n);
        for (auto& c : cs)
        {
            c.kind = p.readString(); c.params = p.readString();
            c.penalty = p.readString(); c.reward = p.readString();
            c.binds = p.read<uint8_t>();
        }
        return true;
    }

    inline void packContract(Packet& p, const Contract& c)
    {
        p.clear(); p.write<PacketType>(PKT_LAW_CONTRACT);
        p.write<uint64_t>(c.id); p.writeString(c.title); p.writeString(c.templateName);
        p.write<uint8_t>(c.proposer);
        p.write<uint8_t>((uint8_t)c.parties.size());
        for (const auto& pt : c.parties) { p.write<uint8_t>(pt.kind); p.write<uint32_t>(pt.id); }
        writeClauses(p, c.clauses);
        p.write<uint32_t>(c.durationS);
        p.write<uint64_t>(c.createdMs); p.write<uint64_t>(c.activeMs); p.write<uint64_t>(c.endsMs);
        p.write<uint8_t>(c.state);
        for (size_t i = 0; i < c.parties.size(); ++i)
        {
            p.write<uint8_t>(i < c.signedBy.size() ? c.signedBy[i] : 0);
            p.write<uint8_t>(i < c.rescinds.size() ? c.rescinds[i] : 0);
        }
        p.write<uint16_t>((uint16_t)c.records.size());
        for (const auto& r : c.records)
        {
            p.write<uint64_t>(r.atMs); p.write<uint8_t>(r.kind); p.write<uint32_t>(r.actor);
            p.write<uint8_t>(r.party); p.write<uint8_t>(r.clause); p.writeString(r.text);
        }
    }

    /// Bounds-checked: a malformed or hostile packet is refused, never half-read into state.
    inline bool unpackContract(Packet p, Contract& c)
    {
        if (p.getType() != PKT_LAW_CONTRACT) return false;
        c = Contract{};
        try {
            p.unpackPacketType();
            c.id = p.read<uint64_t>(); c.title = p.readString(); c.templateName = p.readString();
            c.proposer = p.read<uint8_t>();
            const uint8_t np = p.read<uint8_t>();
            if (np > MAX_PARTIES) return false;
            c.parties.resize(np);
            for (auto& pt : c.parties) { pt.kind = p.read<uint8_t>(); pt.id = p.read<uint32_t>(); }
            if (!readClauses(p, c.clauses)) return false;
            c.durationS = p.read<uint32_t>();
            c.createdMs = p.read<uint64_t>(); c.activeMs = p.read<uint64_t>(); c.endsMs = p.read<uint64_t>();
            c.state = p.read<uint8_t>();
            c.signedBy.resize(np); c.rescinds.resize(np);
            for (size_t i = 0; i < np; ++i) { c.signedBy[i] = p.read<uint8_t>(); c.rescinds[i] = p.read<uint8_t>(); }
            const uint16_t nr = p.read<uint16_t>();
            c.records.resize(nr);
            for (auto& r : c.records)
            {
                r.atMs = p.read<uint64_t>(); r.kind = p.read<uint8_t>(); r.actor = p.read<uint32_t>();
                r.party = p.read<uint8_t>(); r.clause = p.read<uint8_t>(); r.text = p.readString();
            }
        } catch (const std::exception&) { return false; }
        return c.state <= CANCELLED && c.proposer < c.parties.size();
    }

    inline void packTemplate(Packet& p, const Template& t)
    {
        p.clear(); p.write<PacketType>(PKT_LAW_TEMPLATE);
        p.write<uint64_t>(t.id); p.writeString(t.name);
        p.write<uint8_t>(t.owner.kind); p.write<uint32_t>(t.owner.id);
        writeClauses(p, t.clauses);
        p.write<uint32_t>(t.durationS); p.write<uint8_t>(t.deleted);
    }
    inline bool unpackTemplate(Packet p, Template& t)
    {
        if (p.getType() != PKT_LAW_TEMPLATE) return false;
        t = Template{};
        try {
            p.unpackPacketType();
            t.id = p.read<uint64_t>(); t.name = p.readString();
            t.owner.kind = p.read<uint8_t>(); t.owner.id = p.read<uint32_t>();
            if (!readClauses(p, t.clauses)) return false;
            t.durationS = p.read<uint32_t>(); t.deleted = p.read<uint8_t>();
        } catch (const std::exception&) { return false; }
        return true;
    }

    inline size_t wireSize(const Contract& c) { Packet p; packContract(p, c); return p.getSize(); }

    // ── WHO ACTS ────────────────────────────────────────────────────────────────────────────────
    /// Who is asking: a player (proven by its ticket) or a node (the game's own server, for factions).
    struct Actor { uint32_t uuid = 0; bool node = false; };

    /// May `a` act for `p`? The social node answers from its guild ranks; tests answer as they like.
    using Authority = std::function<bool(const Actor& a, const Party& p)>;

    // ── THE BOOK ────────────────────────────────────────────────────────────────────────────────
    /// Every contract and template. Each operation returns "" on success or the reason it was refused
    /// (the player sees it), and leaves the book untouched when refused.
    class Book
    {
    public:
        explicit Book(Authority auth) : m_auth(std::move(auth)) {}

        const Contract* contract(uint64_t id) const { auto it = m_contracts.find(id); return it == m_contracts.end() ? nullptr : &it->second; }
        const Template* findTemplate(uint64_t id) const { auto it = m_templates.find(id); return it == m_templates.end() ? nullptr : &it->second; }
        const std::map<uint64_t, Contract>& contracts() const { return m_contracts; }
        const std::map<uint64_t, Template>& templates() const { return m_templates; }

        /// Writes `c` down as PROPOSED, signed by its proposer (proposing IS signing your own side).
        /// The caller sets parties/clauses/title/duration/templateName/proposer; the rest is the Law's.
        std::string propose(Contract c, const Actor& a, uint64_t nowMs, uint64_t* outId = nullptr)
        {
            if (c.title.empty() || c.title.size() > MAX_TITLE) return "el contrato necesita un titulo (hasta 96 letras)";
            if (c.parties.size() < 2 || c.parties.size() > MAX_PARTIES) return "un contrato es entre 2 y 8 partes";
            for (size_t i = 0; i < c.parties.size(); ++i)
            {
                if (c.parties[i].id == 0 || c.parties[i].kind > PARTY_FACTION) return "parte no valida";
                for (size_t j = 0; j < i; ++j) if (c.parties[i] == c.parties[j]) return "una parte aparece dos veces";
            }
            if (c.clauses.empty() || c.clauses.size() > MAX_CLAUSES) return "entre 1 y 16 clausulas";
            for (const auto& cl : c.clauses)
            {
                if (cl.kind.empty() || cl.kind.size() > MAX_KIND) return "cada clausula necesita un tipo";
                if (cl.params.size() > MAX_CLAUSE_TEXT || cl.penalty.size() > MAX_CLAUSE_TEXT ||
                    cl.reward.size() > MAX_CLAUSE_TEXT) return "clausula demasiado larga";
                if (cl.binds != BINDS_ALL && cl.binds >= c.parties.size()) return "la clausula obliga a una parte que no esta";
            }
            if (c.proposer >= c.parties.size()) return "quien propone tiene que ser parte";
            if (!m_auth(a, c.parties[c.proposer])) return "no puedes firmar por esa parte";

            c.id = nextId();
            c.state = PROPOSED; c.createdMs = nowMs; c.activeMs = c.endsMs = 0;
            c.signedBy.assign(c.parties.size(), 0); c.rescinds.assign(c.parties.size(), 0);
            c.records.clear();
            c.signedBy[c.proposer] = 1;
            c.records.push_back({ nowMs, REC_PROPOSED, a.uuid, c.proposer, BINDS_ALL, "" });
            if (wireSize(c) > MAX_CONTRACT_BYTES) return "contrato demasiado grande";
            if (outId) *outId = c.id;
            m_contracts[c.id] = std::move(c);
            return "";
        }

        /// Signs for `party`. When the last party signs, the contract is ACTIVE (and its clock starts).
        std::string sign(uint64_t id, const Actor& a, uint8_t party, uint64_t nowMs)
        {
            Contract* c; std::string e = reach(id, a, party, c);
            if (!e.empty()) return e;
            if (c->state != PROPOSED) return "ese contrato ya no espera firmas";
            if (c->signedBy[party]) return "esa parte ya firmo";
            Contract n = *c;
            n.signedBy[party] = 1;
            n.records.push_back({ nowMs, REC_SIGNED, a.uuid, party, BINDS_ALL, "" });
            if (std::all_of(n.signedBy.begin(), n.signedBy.end(), [](uint8_t s) { return s != 0; }))
            {
                n.state = ACTIVE; n.activeMs = nowMs;
                n.endsMs = n.durationS ? nowMs + (uint64_t)n.durationS * 1000 : 0;
                n.records.push_back({ nowMs, REC_ACTIVE, 0, BINDS_ALL, BINDS_ALL, "" });
            }
            return commit(*c, std::move(n));
        }

        /// Refuses it for `party` (before it is active). One refusal cancels it: it binds nobody.
        std::string reject(uint64_t id, const Actor& a, uint8_t party, uint64_t nowMs, const std::string& why = "")
        {
            Contract* c; std::string e = reach(id, a, party, c);
            if (!e.empty()) return e;
            if (c->state != PROPOSED) return "solo se rechaza lo que aun no se firmo";
            Contract n = *c;
            n.state = CANCELLED;
            n.records.push_back({ nowMs, party == n.proposer ? REC_WITHDRAWN : REC_REJECTED, a.uuid, party,
                                  BINDS_ALL, clip(why) });
            return commit(*c, std::move(n));
        }

        /// Agrees to end an ACTIVE contract. When every party agrees it ENDS, with no one at fault.
        std::string rescind(uint64_t id, const Actor& a, uint8_t party, uint64_t nowMs)
        {
            Contract* c; std::string e = reach(id, a, party, c);
            if (!e.empty()) return e;
            if (c->state != ACTIVE) return "solo se rescinde un contrato en vigor";
            if (c->rescinds[party]) return "esa parte ya acepto rescindirlo";
            Contract n = *c;
            n.rescinds[party] = 1;
            n.records.push_back({ nowMs, REC_RESCIND, a.uuid, party, BINDS_ALL, "" });
            if (std::all_of(n.rescinds.begin(), n.rescinds.end(), [](uint8_t s) { return s != 0; }))
            {
                n.state = ENDED;
                n.records.push_back({ nowMs, REC_ENDED, 0, BINDS_ALL, BINDS_ALL, "" });
            }
            return commit(*c, std::move(n));
        }

        /// Walks out of an ACTIVE contract alone. Allowed — the Law does not hold anybody — and written
        /// down as such: the game decides what walking out costs (an `exit` clause's penalty, say).
        std::string leave(uint64_t id, const Actor& a, uint8_t party, uint64_t nowMs, const std::string& why = "")
        {
            Contract* c; std::string e = reach(id, a, party, c);
            if (!e.empty()) return e;
            if (c->state != ACTIVE) return "solo se abandona un contrato en vigor";
            Contract n = *c;
            n.state = ENDED;
            n.records.push_back({ nowMs, REC_LEFT, a.uuid, party, BINDS_ALL, clip(why) });
            return commit(*c, std::move(n));
        }

        /// Writes a breach, a fulfilment or a note into an ACTIVE contract. `reporter` is the party the
        /// actor speaks for; `about` the party the record concerns (the one that broke or kept it).
        std::string record(uint64_t id, const Actor& a, uint8_t reporter, uint8_t kind, uint8_t about,
                           uint8_t clause, uint64_t nowMs, const std::string& text)
        {
            Contract* c; std::string e = reach(id, a, reporter, c);
            if (!e.empty()) return e;
            if (c->state != ACTIVE) return "solo se registra en un contrato en vigor";
            if (kind != REC_BREACH && kind != REC_FULFILLED && kind != REC_NOTE) return "registro no valido";
            if (kind != REC_NOTE)
            {
                if (about >= c->parties.size()) return "esa parte no esta en el contrato";
                if (clause >= c->clauses.size()) return "esa clausula no existe";
                const uint8_t b = c->clauses[clause].binds;
                if (b != BINDS_ALL && b != about) return "esa clausula no obliga a esa parte";
            }
            Contract n = *c;
            n.records.push_back({ nowMs, kind, a.uuid, kind == REC_NOTE ? reporter : about,
                                  kind == REC_NOTE ? BINDS_ALL : clause, clip(text) });
            return commit(*c, std::move(n));
        }

        /// Expires what ran out of time. Returns the ids that changed.
        std::vector<uint64_t> tick(uint64_t nowMs)
        {
            std::vector<uint64_t> out;
            for (auto& [id, c] : m_contracts)
                if (c.state == ACTIVE && c.endsMs != 0 && nowMs >= c.endsMs)
                {
                    c.state = ENDED;
                    c.records.push_back({ nowMs, REC_EXPIRED, 0, BINDS_ALL, BINDS_ALL, "" });
                    out.push_back(id);
                }
            return out;
        }

        /// Creates (id 0) or replaces a template its owner writes.
        std::string putTemplate(Template t, const Actor& a, uint64_t* outId = nullptr)
        {
            if (t.name.empty() || t.name.size() > MAX_TITLE) return "la plantilla necesita un nombre";
            if (t.owner.id == 0 || t.owner.kind > PARTY_FACTION) return "duenyo no valido";
            if (!m_auth(a, t.owner)) return "no puedes escribir plantillas por esa parte";
            if (t.clauses.empty() || t.clauses.size() > MAX_CLAUSES) return "entre 1 y 16 clausulas";
            for (const auto& cl : t.clauses)
                if (cl.kind.empty() || cl.kind.size() > MAX_KIND || cl.params.size() > MAX_CLAUSE_TEXT ||
                    cl.penalty.size() > MAX_CLAUSE_TEXT || cl.reward.size() > MAX_CLAUSE_TEXT)
                    return "clausula no valida";
            if (t.id != 0)
            {
                auto it = m_templates.find(t.id);
                if (it == m_templates.end()) return "esa plantilla no existe";
                if (!(it->second.owner == t.owner)) return "una plantilla no cambia de duenyo";
            }
            else
            {
                size_t mine = 0;
                for (const auto& [_, o] : m_templates) mine += o.owner == t.owner;
                if (mine >= MAX_TEMPLATES_PER_OWNER) return "demasiadas plantillas";
                t.id = nextId();
            }
            t.deleted = 0;
            if (outId) *outId = t.id;
            m_templates[t.id] = std::move(t);
            return "";
        }

        std::string deleteTemplate(uint64_t id, const Actor& a)
        {
            auto it = m_templates.find(id);
            if (it == m_templates.end()) return "esa plantilla no existe";
            if (!m_auth(a, it->second.owner)) return "no es tuya";
            m_templates.erase(it);
            return "";
        }

        /// State coming BACK from persistence: taken as it was written, not re-validated as a new
        /// decision (the authority that signed it then may not hold now — the signature still stands).
        void restore(const Contract& c) { m_contracts[c.id] = c; m_lastId = std::max(m_lastId, c.id); }
        void restore(const Template& t) { m_templates[t.id] = t; m_lastId = std::max(m_lastId, t.id); }

        /// Every party `p` is in, any state.
        std::vector<const Contract*> of(const Party& p) const
        {
            std::vector<const Contract*> out;
            for (const auto& [_, c] : m_contracts) if (c.partyIndex(p) >= 0) out.push_back(&c);
            return out;
        }

    private:
        std::string reach(uint64_t id, const Actor& a, uint8_t party, Contract*& c)
        {
            auto it = m_contracts.find(id);
            if (it == m_contracts.end()) return "ese contrato no existe";
            c = &it->second;
            if (party >= c->parties.size()) return "esa parte no esta en el contrato";
            if (!m_auth(a, c->parties[party])) return "no puedes actuar por esa parte";
            return "";
        }
        std::string commit(Contract& c, Contract&& n)
        {
            if (wireSize(n) > MAX_CONTRACT_BYTES) return "el registro de ese contrato esta lleno";
            c = std::move(n);
            return "";
        }
        static std::string clip(const std::string& s) { return s.size() > MAX_RECORD_TEXT ? s.substr(0, MAX_RECORD_TEXT) : s; }
        uint64_t nextId() { return ++m_lastId; }

        Authority                    m_auth;
        std::map<uint64_t, Contract> m_contracts;
        std::map<uint64_t, Template> m_templates;
        uint64_t                     m_lastId = 0;
    };
}

#endif // DGS_LAW_H
