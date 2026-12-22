#ifndef DGS_ZONE_FIELD_WIRE_H
#define DGS_ZONE_FIELD_WIRE_H
// PKT_FIELD_STATE: one datagram of a zone field (zone_field.h), zone → player. The bytes are the module's, opaque here.
#include "include/dgs/packet.h"
#include "include/dgs/types.h"
#include "include/dgs/zone_field.h"

#include <cstdint>
#include <vector>

namespace DGS
{
    static constexpr int MAX_FIELD_PER_PLAYER_TICK = 4;   ///< datagrams per player per broadcast slice

    inline void packFieldState(Packet& p, const uint8_t* data, uint16_t n)
    {
        p.clear(); p.write<PacketType>(PKT_FIELD_STATE); p.write<uint16_t>(n); p.writeRaw(data, n);
    }
    inline bool unpackFieldState(Packet p, std::vector<uint8_t>& out)
    {
        if (p.getType() != PKT_FIELD_STATE) return false;
        try {
            p.unpackPacketType();
            const uint16_t n = p.read<uint16_t>();
            if (n == 0 || n > MAX_FIELD_BYTES) return false;
            out.resize(n);
            p.readRaw(out.data(), n);
            return true;
        } catch (...) { return false; }
    }
}

#endif // DGS_ZONE_FIELD_WIRE_H
