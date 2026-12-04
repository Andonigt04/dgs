# PKT_ZONE_LIST wrote past a stack buffer after 16 zones

- **Date:** 2026-11-28
- **Component:** head_server_node
- **Found by:** libFuzzer (ZoneListResponse count) + review of the head side

## Problem
With node auth disabled (the default) anyone can register zones. The 17th registration made every PKT_ZONE_LIST reply write past a stack `ZoneListResponse`, and the reply carried stack garbage in every byte the copy did not touch.

## Cause
`zones` holds MAX_ZONES (16); the loop ran to `activeZones.size()`.

## Fix
The loop is capped at MAX_ZONES and the response is zero-initialised. The list is truncated, not refused: a viewer seeing 16 zones of 20 is a display limit, a head that cannot answer is an outage.

## Guarded by
fuzz target `tests/fuzz` (packet)

## Where
`nodes/head_server_node.cpp` (PKT_ZONE_LIST handler), `include/dgs/packet.h`

## Decoder side
The decoder trusted `count` (0..255) against `zones[MAX_ZONES=16]`: `count = 0x85` wrote 117 `ZoneInfoPublic` past a stack `ZoneListResponse`. Found by `tests/fuzz/fuzz_packet.cpp` in under a second ("stack-buffer-overflow ... WRITE of size 44"). Reachable from whoever answers an observer's PKT_ZONE_LIST (a rogue head or anyone on the path). `count` is now clamped.
