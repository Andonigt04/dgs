# A queued MERGE blocked every later SPLIT

- **Date:** 2026-09-07
- **Component:** orchestrator (head)
- **Found by:** 80 players in one zone, shipped defaults, 25 s

## Problem
The head printed "Umbral alcanzado ... -> encolado SPLIT" 217 times and spawned ZERO children; the queue kept postponing the merge inside its settle window. A zone could never scale up once it had been idle.

## Cause
`pendingLifecycle` holds one op per fd and MERGE outranked SPLIT, so a MERGE queued while the zone was empty sat in the slot and every later SPLIT was discarded.

## Fix
MERGE vs SPLIT on the same zone is a contradiction, not a priority: the newest wins (both come from the same evaluation). Crash and reassign still outrank both.

## Where
`include/dgs/orchestrator.h` (lifecycle queue)
