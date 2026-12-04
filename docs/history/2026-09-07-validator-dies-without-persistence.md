# The validator exited if persistence was not up yet

- **Date:** 2026-09-07
- **Component:** validador_node
- **Found by:** `tools/demo_cluster.sh` (every run)

## Problem
A validator whose persistence node was not up YET exited. Nothing guarantees start order (Kubernetes, `docker compose up`), and the demo reproduced it every time: persistence needs a moment to reach Mongo, the validator gave up in that window — the whole demo ran with no anti-cheat and a two-line log.

## Cause
`return 1` when the persistence connect failed.

## Fix
The validator starts without persistence. Persistence is where it FORWARDS accepted state; losing it costs durability, not validation. **Not done:** reconnection — if persistence appears later, forwarding stays off until restart.

## Where
`nodes/validador_node.cpp` (start-up)
