# The zone read one head/validator message per tick

- **Date:** 2026-11-29
- **Component:** zone_node
- **Found by:** `tools/stress/stress_cluster.py`

## Problem
- Head link: 32 players crossing every ~0.7 s; the head had answered 1826 REASSIGNs and the zones had read ~50 acks. The rest waited in the socket, zones re-sent every 300 ms, tick p99 33 ms. The 8 KB buffer could not hold a PKT_GROUP_HANDOFF (8 vehicles > 30 KB).
- Validator link: the zone asks up to ~33×/s per player and read 60 answers/s total; with 32 players verdicts expired as UNANSWERED (1302 in 8 s), tripped the breaker, tick p99 33 ms.

## Cause
One read per tick on each TCP link.

## Fix
Both queues are DRAINED each tick, bounded by time (3 ms head, 2 ms validator); head buffer 64 KB.

## Guarded by
stress workflow

## Where
`nodes/zone_node.cpp` (head and validator receive)
