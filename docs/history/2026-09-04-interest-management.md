# Every client got every entity (N×N egress)

- **Date:** 2026-09-04
- **Component:** zone_node
- **Found by:** load ramp (`tools/load_zone`)

## Problem
A zone's egress grew as N×N. After the `dataSize` fix it was 2.6 MB/s at 64 players — better, but still quadratic, and the tick went over budget at 128 players because of the NUMBER of datagrams.

## Cause
Telling everybody about everything.

## Fix
A player is sent what is NEAR them (`INTEREST_RADIUS_M`; 0 = old behaviour, what the measurements compare against). It does NOT fix a crowd in one place: a hundred players in a square is still a hundred squared. Interest management buys scale for a world that is SPREAD OUT; any number quoted must say which case was measured.

## Measurements
64 players: 175 MB/s out of one zone, 21 Mbit/s down per client before `dataSize`; 2.6 MB/s after. At 128: ~7 µs of `sendto` each, 16384 per tick.

## Guarded by
`interest_e2e`

## Where
`nodes/zone_node.cpp` (broadcast, interest radius)
