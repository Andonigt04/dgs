# The default zone covered 100 metres

- **Date:** 2026-09-07
- **Component:** zone_node
- **Found by:** a game spawning players elsewhere

## Problem
A game that spawned players outside a 100 m box got an empty ZoneResponse and no zone at all, silently.

## Cause
The default region was 0..100 on every axis with `CHUNK_SIZE_*` defaulting to 1.0. The region was also re-read from the environment every tick (nine `getenv` + `atoi`).

## Fix
Default = "the whole world" (±1e6 chunks), so the orchestrator's model (one zone, SPLIT under load) works without guessing spawn points. Read ONCE at start-up.

## Where
`nodes/zone_node.cpp` (region set-up)
