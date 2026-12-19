#ifndef DGS_PLAYER_STATS_H
#define DGS_PLAYER_STATS_H

// ─────────────────────────────────────────────────────────────────────────────────────────────────
// What each player does in ONE zone, counted from what the zone ACCEPTED. Pending increments stay
// here until persistence takes them: a database that is down delays the numbers, it does not lose them.
// ─────────────────────────────────────────────────────────────────────────────────────────────────
#include "include/dgs/types.h"

#include <cmath>
#include <cstdint>
#include <map>

namespace DGS
{
    class PlayerStatsCounter
    {
    public:
        /// A longer silence is an absence, not play time.
        static constexpr uint64_t MAX_GAP_MS = 3000;
        /// Distance is counted in steps of this much from a fixed anchor: the tremble of somebody
        /// standing still, sixty times a second, would otherwise add up to kilometres.
        static constexpr double   STEP_M     = 0.5;

        /// An accepted position update. Metres in DOUBLE: a float on a planet-sized world resolves ~0.5 m.
        void seen(uint32_t uuid, double x, double y, double z, uint64_t nowMs)
        {
            P& p = m_players[uuid];
            p.d.uuid = uuid;
            const bool fresh = p.lastMs == 0 || nowMs < p.lastMs || nowMs - p.lastMs > MAX_GAP_MS;
            if (!fresh) p.d.playMs += (uint32_t)(nowMs - p.lastMs);
            p.lastMs = nowMs;

            const double dx = x - p.x, dy = y - p.y, dz = z - p.z;
            const double step = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (fresh || step >= STEP_M)
            {
                if (!fresh) p.d.distanceM += step;
                p.x = x; p.y = y; p.z = z;
            }
        }
        void placed (uint32_t uuid) { P& p = m_players[uuid]; p.d.uuid = uuid; ++p.d.placed; }
        void removed(uint32_t uuid) { P& p = m_players[uuid]; p.d.uuid = uuid; ++p.d.removed; }

        /// Hands every pending increment to `send(delta) -> bool`. What it takes is cleared; on the first
        /// refusal it stops and the rest waits. Players gone and settled are forgotten.
        template <class Send>
        bool flush(uint64_t nowMs, Send&& send)
        {
            for (auto it = m_players.begin(); it != m_players.end();)
            {
                P& p = it->second;
                if (p.d.playMs || p.d.placed || p.d.removed || p.d.distanceM > 0.0)
                {
                    if (!send(p.d)) return false;
                    p.d = PlayerStatsDelta{ it->first, 0, 0.0, 0, 0 };
                }
                if (nowMs > p.lastMs + MAX_GAP_MS) it = m_players.erase(it); else ++it;
            }
            return true;
        }
        size_t size() const { return m_players.size(); }

    private:
        struct P { PlayerStatsDelta d{}; double x = 0, y = 0, z = 0; uint64_t lastMs = 0; };
        std::map<uint32_t, P> m_players;
    };
}
#endif // DGS_PLAYER_STATS_H
