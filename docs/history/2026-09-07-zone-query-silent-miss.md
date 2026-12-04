# A zone query for unserved space failed in silence

- **Date:** 2026-09-07
- **Component:** head_server_node, client
- **Found by:** e2e testing

## Problem
`findZoneResponse` returns a zeroed ZoneResponse when no zone covers the chunk, and the handler shipped it without a log line or counter. The client got addr="" port=0, stored it, and sent its position nowhere.

## Cause
No error path for a miss on either side.

## Fix
The client refuses an empty response; the head logs why. Later (2026-09-22) a miss stopped being an answer at all: the head stretches a zone's box to cover the chunk, tells it with `PKT_RELOCATE_ZONE`, and answers with the route immediately (`relocateZoneTo` applies the same min/max arithmetic the zone will).

## Where
`nodes/head_server_node.cpp` (PKT_ZONE_QUERY), `src/client.cpp`

## Client side
The client stored the all-zero `ZoneResponse` (address "", port 0) and sent its position to nowhere; the only trace was `[Client] ZoneNode: :0` in a start-up log. Real case: a player spawning 146 000 chunks from the origin against a demo cluster covering chunks 0 to 7. `applyZone` now refuses an empty response and keeps the previous zone (wrong but visible, instead of vanishing).
