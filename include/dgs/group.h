#ifndef DGS_GROUP_H
#define DGS_GROUP_H
// ─────────────────────────────────────────────────────────────────────────────────────────────────
// GROUPS — entities JOINED together cross zones as ONE unit.
//
// A vehicle in the engine is one rigid body made of its parts (`Physics/Machine/VehicleDef.h`: every
// part is a box of the same body; pivots and wheels move relative to it), so in the DGS a vehicle is
// ONE entity, its moving parts' state in its opaque payload. Nothing is "inside" anything. What does
// span several entities is a JOINT between bodies — the truck is a tractor and a semitrailer, two
// vehicles, hinged at the fifth wheel (Survival `spawnTruck`). Generic on purpose: a hitch, a coupling
// between wagons, a towed boat; the DGS knows "these entities are joined", never what they are.
//
// The bug this fixes: every entity was handed off ALONE, by ITS OWN chunk. A truck crossing a border
// left its trailer in the old zone — two zones simulating the two halves of one hinge — or both were
// handed off separately and for a few ticks belonged to different owners.
//
// Rules:
//   · joints are made and broken by ACTION_JOIN / ACTION_SPLIT, validated like any action (the server
//     decides, a client cannot hitch itself to something across the map);
//   · a GROUP is a connected component of joints; its ROOT is whoever started it (the `target` of the
//     first JOIN — the tractor that hitched the trailer). A member that is not the root never moves
//     zone on its own: the group moves when its root's chunk leaves the zone;
//   · the handoff is ATOMIC: one PKT_GROUP_HANDOFF carries every member and every joint, routed by the
//     ROOT's chunk; the new zone takes all of it, the old one lets go of all of it on one ack.
// ─────────────────────────────────────────────────────────────────────────────────────────────────
#include "include/dgs/packet.h"
#include "include/dgs/types.h"

#include <algorithm>
#include <cstdint>
#include <map>
#include <set>
#include <vector>

namespace DGS
{
    static constexpr uint16_t MAX_GROUP_MEMBERS = 8;   // a road train, not a fleet: keeps one handoff in one frame

    struct GroupJoint { uint32_t a = 0, b = 0; };

    /// The joints a zone knows, and the groups they make. Pure: no sockets.
    class JointGraph
    {
    public:
        /// Joins `a` and `b`. The group's root: if either is already in a group, that group's root
        /// (a's first); otherwise `a`. Refused (false) if it would exceed MAX_GROUP_MEMBERS, or a == b.
        bool join(uint32_t a, uint32_t b)
        {
            if (a == 0 || b == 0 || a == b) return false;
            if (joined(a, b)) return true;
            std::set<uint32_t> ca = component(a), cb = component(b);
            if (ca.count(b)) { m_adj[a].insert(b); m_adj[b].insert(a); return true; }   // a cycle in one group
            if (ca.size() + cb.size() > MAX_GROUP_MEMBERS) return false;
            const uint32_t root = isGrouped(a) ? rootOf(a) : (isGrouped(b) ? rootOf(b) : a);
            m_adj[a].insert(b); m_adj[b].insert(a);
            for (uint32_t u : component(a)) m_root[u] = root;
            return true;
        }

        /// Breaks the joint a–b. The piece that no longer reaches the root gets its own root (its
        /// lowest uuid) — or none, if it is now a single entity.
        void split(uint32_t a, uint32_t b)
        {
            if (!joined(a, b)) return;
            const uint32_t oldRoot = rootOf(a);
            erase(a, b);
            regroup(a, oldRoot);
            regroup(b, oldRoot);
        }

        /// Breaks every joint of `u` (it left the world, or was split off entirely).
        void removeAll(uint32_t u)
        {
            auto it = m_adj.find(u);
            if (it == m_adj.end()) { m_root.erase(u); return; }
            const uint32_t oldRoot = rootOf(u);
            const std::set<uint32_t> nb = it->second;
            for (uint32_t v : nb) erase(u, v);
            m_root.erase(u);
            for (uint32_t v : nb) regroup(v, oldRoot);
        }

        bool joined(uint32_t a, uint32_t b) const
        {
            auto it = m_adj.find(a);
            return it != m_adj.end() && it->second.count(b);
        }
        bool isGrouped(uint32_t u) const { auto it = m_adj.find(u); return it != m_adj.end() && !it->second.empty(); }
        uint32_t rootOf(uint32_t u) const { auto it = m_root.find(u); return it == m_root.end() ? u : it->second; }
        bool isRoot(uint32_t u) const { return isGrouped(u) && rootOf(u) == u; }
        /// A member that must NOT be handed off on its own.
        bool isFollower(uint32_t u) const { return isGrouped(u) && rootOf(u) != u; }

        std::set<uint32_t> component(uint32_t u) const
        {
            std::set<uint32_t> seen{ u };
            std::vector<uint32_t> st{ u };
            while (!st.empty()) {
                const uint32_t x = st.back(); st.pop_back();
                auto it = m_adj.find(x);
                if (it == m_adj.end()) continue;
                for (uint32_t y : it->second) if (seen.insert(y).second) st.push_back(y);
            }
            return seen;
        }
        /// The joints inside `u`'s group, each once (a < b).
        std::vector<GroupJoint> jointsOf(uint32_t u) const
        {
            std::vector<GroupJoint> out;
            for (uint32_t x : component(u)) {
                auto it = m_adj.find(x);
                if (it == m_adj.end()) continue;
                for (uint32_t y : it->second) if (x < y) out.push_back({ x, y });
            }
            return out;
        }
        /// Adopts a whole group arriving from another zone, with its root.
        void adopt(uint32_t root, const std::vector<GroupJoint>& joints)
        {
            for (const auto& j : joints) { m_adj[j.a].insert(j.b); m_adj[j.b].insert(j.a); }
            for (const auto& j : joints) { m_root[j.a] = root; m_root[j.b] = root; }
        }
        size_t groupedCount() const { size_t n = 0; for (const auto& [u, s] : m_adj) n += !s.empty(); return n; }

    private:
        void erase(uint32_t a, uint32_t b)
        {
            auto ia = m_adj.find(a); if (ia != m_adj.end()) { ia->second.erase(b); if (ia->second.empty()) m_adj.erase(ia); }
            auto ib = m_adj.find(b); if (ib != m_adj.end()) { ib->second.erase(a); if (ib->second.empty()) m_adj.erase(ib); }
        }
        void regroup(uint32_t u, uint32_t oldRoot)
        {
            const std::set<uint32_t> c = component(u);
            if (c.size() <= 1) { m_root.erase(u); return; }
            const uint32_t root = c.count(oldRoot) ? oldRoot : *c.begin();
            for (uint32_t x : c) m_root[x] = root;
        }

        std::map<uint32_t, std::set<uint32_t>> m_adj;
        std::map<uint32_t, uint32_t>           m_root;
    };

    /// PKT_GROUP_HANDOFF. ack: 0 = request (zone→head→new zone), 1 = routed (head→old zone: let go),
    /// 2 = nobody covers the root's chunk (head→old zone: KEEP it). Same at-least-once contract as
    /// PKT_REASSIGN: the old zone re-sends until 1, the new zone applies it idempotently.
    struct GroupHandoff
    {
        uint8_t  ack = 0;
        uint32_t root = 0;
        int32_t  chunkX = 0, chunkY = 0, chunkZ = 0;   // the ROOT's chunk: what it is routed by
        uint32_t controller = 0;   // who DRIVES it (ACTION_CONTROL), 0 = nobody: control crosses with it
        std::vector<EntityTransfer> members;
        std::vector<GroupJoint>     joints;
    };

    inline void packGroupHandoff(Packet& p, const GroupHandoff& g)
    {
        p.clear(); p.write<PacketType>(PKT_GROUP_HANDOFF);
        p.write<uint8_t>(g.ack); p.write<uint32_t>(g.root);
        p.write<int32_t>(g.chunkX); p.write<int32_t>(g.chunkY); p.write<int32_t>(g.chunkZ);
        p.write<uint32_t>(g.controller);
        const uint16_t n = (uint16_t)std::min<size_t>(g.members.size(), MAX_GROUP_MEMBERS);
        p.write<uint16_t>(n);
        for (uint16_t i = 0; i < n; ++i) {
            Packet e; e.pack(g.members[i]);   // honours dataSize, like every entity on the wire
            p.write<uint16_t>((uint16_t)e.getSize());
            p.writeRaw(e.getRawData(), e.getSize());
        }
        const uint16_t nj = (uint16_t)std::min<size_t>(g.joints.size(), (size_t)MAX_GROUP_MEMBERS * MAX_GROUP_MEMBERS);
        p.write<uint16_t>(nj);
        for (uint16_t i = 0; i < nj; ++i) { p.write<uint32_t>(g.joints[i].a); p.write<uint32_t>(g.joints[i].b); }
    }

    inline bool unpackGroupHandoff(Packet p, GroupHandoff& g)
    {
        if (p.getType() != PKT_GROUP_HANDOFF) return false;
        g = GroupHandoff{};
        try {
            p.unpackPacketType();
            g.ack = p.read<uint8_t>(); g.root = p.read<uint32_t>();
            g.chunkX = p.read<int32_t>(); g.chunkY = p.read<int32_t>(); g.chunkZ = p.read<int32_t>();
            g.controller = p.read<uint32_t>();
            const uint16_t n = p.read<uint16_t>();
            if (n > MAX_GROUP_MEMBERS || g.ack > 2) return false;
            for (uint16_t i = 0; i < n; ++i) {
                const uint16_t len = p.read<uint16_t>();
                std::vector<uint8_t> raw(len);
                for (uint16_t k = 0; k < len; ++k) raw[k] = p.read<uint8_t>();   // bounds-checked
                Packet e; e.setBuffer(raw.data(), raw.size());
                EntityTransfer et{};
                if (!e.tryUnpackEntityTransfer(et)) return false;
                g.members.push_back(et);
            }
            const uint16_t nj = p.read<uint16_t>();
            if (nj > MAX_GROUP_MEMBERS * MAX_GROUP_MEMBERS) return false;
            for (uint16_t i = 0; i < nj; ++i) { GroupJoint j; j.a = p.read<uint32_t>(); j.b = p.read<uint32_t>(); g.joints.push_back(j); }
        } catch (const std::exception&) { return false; }
        // A request must carry its root, and every joint must be between members it carries.
        if (g.ack == 0) {
            std::set<uint32_t> ids;
            for (const auto& m : g.members) ids.insert(m.uuid);
            if (!ids.count(g.root)) return false;
            for (const auto& j : g.joints) if (!ids.count(j.a) || !ids.count(j.b) || j.a == j.b) return false;
        }
        return true;
    }
}

#endif // DGS_GROUP_H
