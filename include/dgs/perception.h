// ─────────────────────────────────────────────────────────────────────────────────────────────────
// PERCEPTION — a player is sent what their character can PERCEIVE, not what is near them.
//
// The interest radius (`INTEREST_RADIUS_M`) cuts bandwidth, but everything inside it still reaches the
// client: the ship behind the asteroid, the player behind the wall, their inventory. The server is
// authoritative, so the client does not need any of that — and what it does not receive, a modified
// client cannot draw (wallhack) or list (ESP). So, per (observer, target) pair, the project's rules
// module says one of three things:
//
//   · SEEN   → the entity is sent as before.
//   · HEARD  → only an ANONYMOUS sound point: a position snapped to a cell, and a loudness. No uuid,
//              no type, and several heard things in the same cell are ONE point — you know something
//              is making noise over there, not what or how many. All of them travel in ONE datagram.
//   · NONE   → nothing.
//
// The DGS does not know what a wall or a sensor is; that is game rules. The module exports an
// OPTIONAL extra symbol, `dgs_game_perception_v1`, next to `dgs_game_module_v1`. It is a separate
// symbol and not a field appended to `GameModule` so the ABI does not move: a module without it keeps
// working exactly as before (radius only).
//
// Costs and popping: the module is asked at most every `evalMs` per pair (a ray against terrain and
// walls is not free, and there are N×M pairs) — so a target that just went behind a wall can still be
// sent for up to evalMs: that is the price of the cost bound, and the only leak there is. Once hidden,
// no new position leaves; the `gone` waits `holdMs` (the client keeps it frozen meanwhile), so a target
// flickering at a corner does not churn remove/create. `marginM`
// is passed to the module so it can reveal slightly EARLY (treat the target as a sphere of that
// radius): the user chose "a small margin" over pop-in with the network's latency.
//
// When a target stops being sent, the observer gets its uuid in a PKT_ENTITY_GONE, so the client
// removes it at once instead of leaving it frozen at its last position until it expires. It carries
// nothing the client did not already have.
// ─────────────────────────────────────────────────────────────────────────────────────────────────
#ifndef DGS_PERCEPTION_H
#define DGS_PERCEPTION_H

#include "include/dgs/game_module.h"
#include "include/dgs/packet.h"
#include "include/dgs/types.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <map>
#include <unordered_map>
#include <vector>

namespace DGS
{
    static constexpr uint32_t PERCEPTION_ABI = 1;

    enum PerceptionLevel : uint8_t
    {
        PERCEIVE_NONE  = 0,
        PERCEIVE_HEARD = 1,
        PERCEIVE_SEEN  = 2,
    };

    static constexpr uint8_t PERCEIVE_TYPE_UNKNOWN = 0xFF;   // a ghost from a neighbour zone (no type)

    /// One side of a pair. `full` is the zone's own record when it has one (null for ghosts), so the
    /// module can use state/stats (crouching is quieter, a cloaked ship is not SEEN).
    struct PerceiveEntity
    {
        uint32_t              uuid = 0;
        uint8_t               type = PERCEIVE_TYPE_UNKNOWN;
        double                g[3] = {0, 0, 0};   // global position, metres
        const EntityTransfer* full = nullptr;
    };

    struct PerceiveResult
    {
        uint8_t level    = PERCEIVE_NONE;
        float   loudness = 0.0f;   // HEARD only; the module's scale (the client maps it to volume)
    };

    /// The optional module table. A null `perceive` = no rule (radius only).
    struct PerceptionModule
    {
        uint32_t abiVersion;   // MUST == PERCEPTION_ABI
        /// 1 = answered (`out` filled), 0 = could not answer (the host treats the pair as SEEN: a
        /// rule that fails must not make the world vanish — the radius already bounds what leaks).
        int (*perceive)(ZoneHandle z, const PerceiveEntity* observer, const PerceiveEntity* target,
                        float marginM, const WorldQuery* w, PerceiveResult* out);
    };

    // ── Wire ─────────────────────────────────────────────────────────────────────────────────────
    struct SoundPoint
    {
        double g[3]     = {0, 0, 0};   // centre of the cell, global metres
        float  loudness = 0.0f;
    };

    static constexpr uint16_t MAX_SOUND_POINTS = 64;    // 64 × 28 B: one datagram, always
    static constexpr uint16_t MAX_GONE_PER_PKT = 256;

    /// PKT_SOUND_POINTS: the WHOLE set this observer hears now (replaces the previous one).
    inline void packSoundPoints(Packet& p, const std::vector<SoundPoint>& pts)
    {
        const uint16_t n = (uint16_t)std::min<size_t>(pts.size(), MAX_SOUND_POINTS);
        p.clear(); p.write<PacketType>(PKT_SOUND_POINTS); p.write<uint16_t>(n);
        for (uint16_t i = 0; i < n; ++i) {
            p.write<double>(pts[i].g[0]); p.write<double>(pts[i].g[1]); p.write<double>(pts[i].g[2]);
            p.write<float>(pts[i].loudness);
        }
    }
    inline bool unpackSoundPoints(Packet p, std::vector<SoundPoint>& out)
    {
        if (p.getType() != PKT_SOUND_POINTS) return false;
        out.clear();
        try {
            p.unpackPacketType();
            const uint16_t n = p.read<uint16_t>();
            if (n > MAX_SOUND_POINTS) return false;
            out.resize(n);
            for (auto& s : out) {
                s.g[0] = p.read<double>(); s.g[1] = p.read<double>(); s.g[2] = p.read<double>();
                s.loudness = p.read<float>();
                if (!std::isfinite(s.g[0]) || !std::isfinite(s.g[1]) || !std::isfinite(s.g[2]) ||
                    !std::isfinite(s.loudness)) return false;
            }
        } catch (const std::exception&) { out.clear(); return false; }
        return true;
    }

    /// PKT_ENTITY_GONE: uuids this observer must stop drawing now.
    inline void packEntityGone(Packet& p, const uint32_t* ids, uint16_t n)
    {
        if (n > MAX_GONE_PER_PKT) n = MAX_GONE_PER_PKT;
        p.clear(); p.write<PacketType>(PKT_ENTITY_GONE); p.write<uint16_t>(n);
        for (uint16_t i = 0; i < n; ++i) p.write<uint32_t>(ids[i]);
    }
    inline bool unpackEntityGone(Packet p, std::vector<uint32_t>& out)
    {
        if (p.getType() != PKT_ENTITY_GONE) return false;
        out.clear();
        try {
            p.unpackPacketType();
            const uint16_t n = p.read<uint16_t>();
            if (n > MAX_GONE_PER_PKT) return false;
            out.resize(n);
            for (auto& u : out) u = p.read<uint32_t>();
        } catch (const std::exception&) { out.clear(); return false; }
        return true;
    }

    // ── The host's filter (pure: no sockets, no clock of its own → unit-testable) ────────────────
    struct PerceptionConfig
    {
        uint32_t evalMs     = 200;    // ask the module at most this often per pair
        uint32_t holdMs     = 300;    // wait this long after it stops being seen before `gone` (nothing new is sent)
        float    marginM    = 2.0f;   // reveal early: the module treats the target as this big
        float    soundCellM = 10.0f;  // heard things are snapped to (and merged in) cells this size
    };

    class PerceptionFilter
    {
    public:
        /// Returns 1 and fills `out`, or 0 = no answer (→ SEEN, see PerceptionModule::perceive).
        using Fn = std::function<int(const PerceiveEntity& obs, const PerceiveEntity& tgt,
                                     float marginM, PerceiveResult& out)>;

        struct Decision
        {
            std::vector<uint32_t>   seen;     // uuids to send in full (always includes the observer)
            std::vector<SoundPoint> sounds;   // anonymous, merged per cell
            std::vector<uint32_t>   gone;     // were being sent, are not any more
            bool soundsChanged = false;       // send PKT_SOUND_POINTS (also when it went to empty)
        };

        explicit PerceptionFilter(PerceptionConfig c = {}) : m_cfg(c) {}
        const PerceptionConfig& config() const { return m_cfg; }

        /// `candidates` = what the observer COULD be told about (already radius-filtered by the host).
        Decision evaluate(const PerceiveEntity& observer, const std::vector<PerceiveEntity>& candidates,
                          uint64_t nowMs, const Fn& fn)
        {
            Decision d;
            Observer& o = m_obs[observer.uuid];
            ++o.epoch;
            d.seen.push_back(observer.uuid);   // a player is always told where THEY are

            std::map<std::array<int64_t, 3>, float> cells;
            for (const PerceiveEntity& t : candidates)
            {
                if (t.uuid == observer.uuid) continue;
                Pair& s = o.pairs[t.uuid];
                s.epoch = o.epoch;
                if (nowMs >= s.evalAt)
                {
                    PerceiveResult r;
                    if (!fn || !fn(observer, t, m_cfg.marginM, r)) { r.level = PERCEIVE_SEEN; r.loudness = 0; }
                    s.level = r.level; s.loudness = r.loudness;
                    // Spread the re-evaluations: pairs created on the same tick would otherwise all
                    // come due on the same later tick and make it the expensive one.
                    s.evalAt = nowMs + m_cfg.evalMs - (uint32_t)(t.uuid % (m_cfg.evalMs / 4 + 1));
                    if (r.level == PERCEIVE_SEEN) s.lastSeenMs = nowMs;
                }
                if (s.level == PERCEIVE_SEEN)
                {
                    d.seen.push_back(t.uuid);
                    s.sent = true;
                    continue;
                }
                // ⚠️ THE HOLD DELAYS THE `gone`, NOT THE HIDING. It used to keep SENDING the target for
                // holdMs after the module said "not seen" — i.e. 200-300 ms of fresh positions from
                // behind the wall, which is the very leak this exists to stop (seen in perception_e2e:
                // A was sent B at 700, on the far side). Now no new position leaves once it is hidden;
                // the client keeps it frozen where it was last seen for holdMs, and only then is told
                // to remove it — so a target flickering at a corner does not churn remove/create.
                if (s.sent)
                {
                    if (nowMs - s.lastSeenMs < m_cfg.holdMs) continue;   // frozen on the client: no sound either
                    d.gone.push_back(t.uuid);
                    s.sent = false;
                }
                if (s.level == PERCEIVE_HEARD)
                {
                    const double c = m_cfg.soundCellM > 0 ? m_cfg.soundCellM : 1.0;
                    std::array<int64_t, 3> k{ (int64_t)std::floor(t.g[0] / c), (int64_t)std::floor(t.g[1] / c),
                                              (int64_t)std::floor(t.g[2] / c) };
                    float& l = cells[k];
                    l = std::max(l, s.loudness);
                }
            }
            // Whatever was being sent and is no longer even a candidate (left the radius, left the
            // zone, was purged) is gone too — and forgotten, so the map does not grow forever.
            for (auto it = o.pairs.begin(); it != o.pairs.end();)
            {
                if (it->second.epoch == o.epoch) { ++it; continue; }
                if (it->second.sent) d.gone.push_back(it->first);
                it = o.pairs.erase(it);
            }

            const double c = m_cfg.soundCellM > 0 ? m_cfg.soundCellM : 1.0;
            // Loudest first, so the cap drops the faint ones.
            std::vector<std::pair<float, std::array<int64_t, 3>>> byLoud;
            for (const auto& [k, l] : cells) byLoud.push_back({ l, k });
            std::sort(byLoud.begin(), byLoud.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
            for (const auto& [l, k] : byLoud)
            {
                if (d.sounds.size() >= MAX_SOUND_POINTS) break;
                SoundPoint sp;
                for (int i = 0; i < 3; ++i) sp.g[i] = ((double)k[i] + 0.5) * c;
                sp.loudness = l;
                d.sounds.push_back(sp);
            }
            d.soundsChanged = !d.sounds.empty() || o.hadSounds;
            o.hadSounds = !d.sounds.empty();
            return d;
        }

        void forget(uint32_t observer) { m_obs.erase(observer); }
        size_t pairCount() const { size_t n = 0; for (const auto& [k, o] : m_obs) n += o.pairs.size(); return n; }

    private:
        struct Pair
        {
            uint8_t  level = PERCEIVE_NONE;
            float    loudness = 0.0f;
            uint64_t evalAt = 0, lastSeenMs = 0, epoch = 0;
            bool     sent = false;
        };
        struct Observer
        {
            std::unordered_map<uint32_t, Pair> pairs;
            uint64_t epoch = 0;
            bool     hadSounds = false;
        };
        PerceptionConfig                       m_cfg;
        std::unordered_map<uint32_t, Observer> m_obs;
    };
}

/// OPTIONAL: a module that wants perception exports this too.
extern "C" const DGS::PerceptionModule* dgs_game_perception_v1(void);

#endif // DGS_PERCEPTION_H
