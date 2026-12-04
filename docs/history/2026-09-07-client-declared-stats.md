# The zone believed what a client said about itself

- **Date:** 2026-09-07
- **Component:** zone_node
- **Found by:** security review

## Problem
Three trusted fields from the player's UDP link:
- `stats.speed` — THE number S1 judges with: the anti-cheat asked the suspect for the speed limit (`maxSpeed = 1e9` was never rejected);
- `type` — a player could declare itself ENT_ITEM;
- `state` — including STATE_WORLD_OWNED, which exempts from lease GC: a client could seed the world with objects that never expire.

## Cause
The datagram was taken whole.

## Fix
What arrives on a player's link IS a player, and the speed cap is the SERVER's (`CLIENT_MAX_SPEED_MPS`). Game-specific values travel in the opaque `data`.

## Where
`nodes/zone_node.cpp` (client update sanitising)
