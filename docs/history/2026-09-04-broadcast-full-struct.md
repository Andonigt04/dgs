# The UDP broadcast sent 4 KB per entity

- **Date:** 2026-09-04
- **Component:** zone_node
- **Found by:** bandwidth measurement

## Problem
The broadcast sent `sizeof(EntityTransfer)` = 4160 bytes per entity, 4096 of them the `data[]` blob that is EMPTY for a player who is only moving. Receivers also recognised an entity BY ITS EXACT SIZE (how `net_degraded` once dropped everything silently — see 2026-09-04-validator-exact-size-drop.md). Serialisation was done once per client.

## Cause
The UDP path bypassed `Packet::pack(EntityTransfer)` (which honours `dataSize`) with a raw memcpy of the struct.

## Fix
Pack with `dataSize`; every datagram carries its `PacketType` in byte 0; serialise ONCE PER TICK (the same snapshot goes to everybody).

## Measurements
With `dataSize = 0`: 4160 B → 62 B (67× less). At 64 players the zone's egress was 174 MB/s and 21 Mbit/s DOWN per client — the wire, not the simulation, was the wall.

## Where
`nodes/zone_node.cpp` (broadcast)

## Client uplink
The client also memcpy'd the whole struct: 4160 bytes per update at 20 Hz = 83 KB/s of UPLOAD per player. It now uses `Packet::pack` (honours `dataSize`, tags the type byte).
