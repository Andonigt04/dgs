# SPLIT and MERGE did not actually move zone boundaries

- **Date:** 2026-09-07
- **Component:** zone_node, head_server_node
- **Found by:** review (`orchestrator_test` only asserted the command was sent)

## Problem
- `trySplitDown` sent the parent `CMD_TRANSFER_SERVER` with a new xMax and nothing read it (`xMax` was const). The head overwrites its copy of the box with what the zone reports, so parent [0..100] and child [51..100] both claimed 51..100 forever; `findTargetNode` returned the parent (first registered). The cluster scaled up on paper only.
- A split could only cut on X: a zone could only become thinner, and a crowd in one place could not be divided.
- "A resize may only shrink" made MERGE impossible: the survivor must GROW; measured, `findTargetNode` returned -1 100 ms after merging.

## Cause
No handler; X-only axis; shrink-only rule.

## Fix
The zone handles the resize on any axis; entities outside the new box are handed off on the next tick, ghost borders follow, and the head learns the box from the next PKT_METRICS. The HEAD decides boxes (refuses merges whose union is not a rectangle, `mergeableAxis`); the zone only rejects an inverted range.

## Guarded by
`split_resize_e2e`

## Where
`nodes/zone_node.cpp` (PKT_COMMAND handler)

## Head side
The resize command sent only the new maximum, which made MERGE impossible (the survivor must grow and could not know how far). It now sends the full range.
