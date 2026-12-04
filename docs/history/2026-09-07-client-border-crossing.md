# The client made zone handoffs unreachable

- **Date:** 2026-09-07
- **Component:** client
- **Found by:** real client + real head + two real zone_nodes

## Problem
Walking uuid 4242 from chunk 0 (zone A) to chunk 1 (zone B): "out of bounds. Transferring" ×0, "handoff ACKED" ×0, "promoted to real" ×0. The owner zone never learned the player left; the lease GC dropped them seconds later — no REASSIGN, no ghost promotion, NO SERVER-SIDE STATE TRANSFERRED (the new zone rebuilt the entity from the client's datagram, making the client the source of truth for its own stats at every border). `handoff_e2e` passed because it announced the crossing to the old zone, which the client did not do.

Earlier (2026-09-03): a failed zone query was cached as done, so a player crossing a border went on talking to the zone they had just left, permanently.

## Cause
The client re-queried the head the instant the chunk changed and sent to the NEW zone; and cached the chunk even when the query failed.

## Fix
Announce first: keep reporting the NEW chunk to the CURRENT owner for a moment, let it hand the player over, then ask the head. Authority moves when the servers agree. The chunk is cached only if the query succeeded.

## Guarded by
`client_handoff_e2e`

## Where
`src/client.cpp` (`sendTransform`)

## How it was found
`tools/fill_world` was the first to model border crossing; its first version also re-queried the head first, and across 20 s of crossings not one zone logged a handoff. That led to the client bug.
