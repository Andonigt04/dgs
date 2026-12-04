# Entity handoffs could lose the entity

- **Date:** 2026-09-04
- **Component:** zone_node, head_server_node
- **Found by:** review of the handoff path

## Problem
The zone sent the reassign and the state and then erased the entity UNCONDITIONALLY, ignoring both `send` results. Three ways for an entity to cease to exist anywhere:
- the head is down or reconnecting: the writes fail, the entity is erased anyway;
- the head cannot route the chunk (`targetFD == -1`): it drops the reassign without a word;
- the forward to the new owner fails: nobody is told.

Nothing owned it afterwards, no counter moved, and the logs said "Transferring...".

## Cause
Fire-and-forget handoff: no acknowledgement from the head.

## Fix
AT-LEAST-ONCE: the entity stays in the ceding zone, owned and simulated, until the head answers `ack = 1` (routed, let go). `ack = 2` = no zone covers that chunk, so it is kept. Un-acked handoffs are re-sent on a throttle (`HANDOFF_RETRY_MS`). The failure mode went from "the entity vanishes" to "the entity lingers in the wrong zone for a moment" — visible, recoverable, bounded by the lease.

## Guarded by
`handoff_e2e`

## Where
`nodes/zone_node.cpp` (`checkAndTransfer`, pending handoffs), `nodes/head_server_node.cpp` (PKT_ENTITY_TRANSFER)
