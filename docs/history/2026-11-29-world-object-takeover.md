# Any client could take over a world object

- **Date:** 2026-11-29
- **Component:** zone_node
- **Found by:** driving work (vehicles as world objects)

## Problem
An update carrying a world object's uuid was registered under the sender, turned into ENT_PLAYER and stripped of STATE_WORLD_OWNED: any client that knew a crate's or truck's uuid could take it over.

## Cause
The update path treated every uuid a client reported as the client's own player.

## Fix
Such an update is accepted ONLY from the endpoint of the player holding the object's controls (ACTION_CONTROL, per group), judged against the VEHICLE speed cap (`VEHICLE_MAX_SPEED_MPS`), and it stays a world object.

## Where
`nodes/zone_node.cpp` ("DRIVING A WORLD OBJECT")
