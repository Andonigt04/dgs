# Validation requests sent 4 KB of raw struct

- **Date:** 2026-11-29
- **Component:** packet, zone_node
- **Found by:** `tools/stress/stress_cluster.py` per-phase histograms

## Problem
At 64 players ~9 MB/s per zone went to the validator, the zone's `send` blocked, and the tick's UDP phase went to p99 33 ms.

## Cause
`ValidateRequest` carried the raw `EntityTransfer` (~4.2 KB, 4 KB of it payload buffer), ~33 requests/s per player.

## Fix
The entity is packed honouring `dataSize`; a movement request carries no payload.

## Guarded by
stress workflow

## Where
`src/packet.cpp` (ValidateRequest)
