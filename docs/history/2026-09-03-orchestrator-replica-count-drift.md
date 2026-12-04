# currentReplicas drifted negative and disabled merge/failover

- **Date:** 2026-09-03
- **Component:** orchestrator (head)
- **Found by:** probe

## Problem
Three self-registered zones evicted took `currentReplicas` from 1 to -2, and it stayed at -2 while two healthy zones rejoined. `tryMergeDown` and `tryReassign` guard on `currentReplicas <= EVAL_MIN_REPLICAS`, so merging AND handoff-on-failure were silently disabled for the whole cluster for the life of the process.

## Cause
Incremented only for zones the orchestrator spawned, decremented for EVERY zone that leaves (a zone can join on its own).

## Fix
`routableZoneCount()`: derived from `activeZones` (the topology), so no bookkeeping can rot.

## Where
`include/dgs/orchestrator.h`

## How it was found
`orchestrator_test` phase (4) failed the first time it ran; phase (9) pins it. The counter is still reported outward, so it is also kept out of negative territory.
