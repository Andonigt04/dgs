# ~6 handoffs per border crossing

- **Date:** 2026-11-29
- **Component:** zone_node
- **Found by:** `tools/stress/stress_cluster.py`

## Problem
Each border crossing caused about six handoffs (3998 for 666 crossings).

## Cause
A client keeps reporting to the zone it is leaving for a moment after crossing. Once the zone handed the player off and let go, the NEXT report re-created it there — out of bounds — so it was handed off again.

## Fix
A zone does not adopt, from outside its box, a player it does not have: that player belongs to whoever owns the chunk.

## Guarded by
`ghost_e2e` (adapted: the entity enters and then leaves)

## Where
`nodes/zone_node.cpp` (client update)
