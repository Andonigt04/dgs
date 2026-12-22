#ifndef DGS_ZONE_FIELD_H
#define DGS_ZONE_FIELD_H
// ─────────────────────────────────────────────────────────────────────────────────────────────────
// ZONE FIELD — state of the WORLD ITSELF (the ground's snow, ash, heat…) that the zone simulates once per tick and
// sends to each player, apart from entities.
//
// Entities are many small moving things the zone owns one by one. A field is the opposite: one big state that changes
// slowly everywhere (in Haruka, one step per minute of world time), simulated as a WHOLE by the game's rules module and
// sent to each player around them. The DGS does not know what is in it: it calls the module once per simulation tick
// (`stepField`) and, at the broadcast rate, asks it for the next datagram for each player (`fieldFor`) and sends it as
// PKT_FIELD_STATE. Each datagram is complete by itself (the module's format), so a lost one only delays those cells:
// the module re-sends everything every few steps.
//
// Like perception, an OPTIONAL extra symbol next to `dgs_game_module_v1`, so `GameModule` and its ABI do not move: a
// module without it works exactly as before. This header is ONLY the ABI (a module needs nothing else); the packet
// that carries the datagrams is in zone_field_wire.h.
// ─────────────────────────────────────────────────────────────────────────────────────────────────
#include "include/dgs/game_module.h"

#include <cstdint>
#include <cstddef>

namespace DGS
{
    static constexpr uint32_t ZONE_FIELD_ABI = 1;
    static constexpr size_t   MAX_FIELD_BYTES = 1100;   ///< one datagram, unfragmented (like a log segment)

    struct ZoneField
    {
        uint32_t abiVersion;   ///< MUST == ZONE_FIELD_ABI
        /// Once per simulation tick, after the entities' `step`. `nowMs` = host clock.
        void   (*stepField)(ZoneHandle z, const WorldQuery* w, uint64_t nowMs);
        /// The next datagram for `observer` (a player's entity uuid): bytes written to `out`, 0 = nothing pending.
        size_t (*fieldFor)(ZoneHandle z, uint32_t observer, uint8_t* out, size_t cap);
        /// An ACTION_INTERACT the validator ACCEPTED (`validateAction` judged it there, without the zone's state): the
        /// zone hands it to its own module to apply. `at` = the action's point (m, GLOBAL); `payload` = the game's, as
        /// the client sent it. The module may still refuse what only the zone can know (is the actor near?): 0.
        int    (*fieldAction)(ZoneHandle z, uint32_t actor, const double at[3], const uint8_t* payload, uint16_t n,
                              const WorldQuery* w);
        /// OPTIONAL (may be null): `player` has just (re)appeared on this node from a NEW endpoint — first contact or a
        /// reconnection (a new UDP port). Whatever the module sent before went to a client that is gone: start over.
        void   (*playerJoined)(ZoneHandle z, uint32_t player);
    };

}

/// OPTIONAL: a module that simulates a field exports this too.
extern "C" const DGS::ZoneField* dgs_game_field_v1(void);

#endif // DGS_ZONE_FIELD_H
