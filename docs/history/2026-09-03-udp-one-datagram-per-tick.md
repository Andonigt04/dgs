# The zone read one UDP datagram per tick

- **Date:** 2026-09-03
- **Component:** zone_node
- **Found by:** the viewer showed an entity frozen while the client moved

## Problem
- The zone read EXACTLY ONE datagram per 100 ms tick: 10 datagrams/s for the whole zone. A single 20 Hz client overran it; the rest piled up in the socket and arrived seconds late until dropped.
- The `continue`s inside that bare block skipped the WHOLE TICK (simulation, broadcast, ghosts, validation timeouts, metrics): one banned player or S1-rejected datagram froze everyone. A cheater sending junk could hold the zone still.

## Cause
One `recv` per tick; `continue` in the main loop's scope.

## Fix
Drain loop, bounded (`ZONE_UDP_DRAIN_MAX` and time) so a flood cannot starve the tick; `continue` now skips only that datagram.

## Where
`nodes/zone_node.cpp` (UDP ingest)
