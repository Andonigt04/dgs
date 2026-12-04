# Player actions had no path, no reply and no logs

- **Date:** 2026-09-07
- **Component:** zone_node
- **Found by:** building the action path; an afternoon of probes

## Problem
- The validator distinguished `kind=0` (movement, fail-open) from `kind=1` (action, fail CLOSED) and `action_e2e` covered it, but the zone hard-coded `kind = 0`: no game could reach the safe path.
- Every rejection exit was a silent `continue`: "the object does not appear" could not tell not-arrived / not-understood / not-allowed / validator-unreachable apart.
- A client's address was registered only when its ENTITY arrived; a player asking before moving did not exist in the client map, so the verdict had nowhere to go (measured: the rejection never arrived).
- The client predicted the placement optimistically and NEVER learned the verdict: on a rejection the object stayed in its world and nobody else's.

## Cause
Path never wired end to end.

## Fix
Actions go with `kind = 1`; every discard logs; the sender's address is recorded on any request; every verdict is answered to the client.

## Guarded by
`action_e2e`

## Where
`nodes/zone_node.cpp` (actions)
