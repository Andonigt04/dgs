# A player who never arrived looked like a viewer bug

- **Date:** 2026-09-22
- **Component:** zone_node
- **Found by:** debugging "entities 0" in the viewer

## Problem
If a client's transform never reached the zone (wrong key, socket family, client pointing to another head), the zone said nothing, and "entities 0" looked like a viewer bug.

## Cause
No log on first appearance.

## Fix
The zone logs the first time a player appears in it.

## Where
`nodes/zone_node.cpp` (client update)
