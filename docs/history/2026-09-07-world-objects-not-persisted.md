# World objects vanished (GC) or were never saved

- **Date:** 2026-09-07
- **Component:** zone_node
- **Found by:** placing items

## Problem
- Three items placed once were gone 3 s later, restore or no restore: the lease GC purged them because nothing reports a crate on the ground.
- After STATE_WORLD_OWNED was added, the GC kept them alive by the BIT but the write-through decided by the LEASE, so not one world object reached the database ("I put something down and tomorrow it was gone").

## Cause
Two halves of the system disagreed on who owns a world object.

## Fix
ONE rule: an object with STATE_WORLD_OWNED is owned by the zone covering its chunk — in the GC and in the write-through.

## Where
`nodes/zone_node.cpp` (GC, write-through)
