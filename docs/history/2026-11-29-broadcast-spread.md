# The whole N×M broadcast went out in one tick

- **Date:** 2026-11-29
- **Component:** zone_node
- **Found by:** `tools/stress/stress_cluster.py`

## Problem
64 players seeing each other = 4096 `sendto` (~7 µs each, ~28 ms) in the broadcast tick: one tick in six blew the 16.7 ms budget (13% over budget with nobody crossing, 0.25% with one player), and every other tick re-sealed every entity's frame for nothing.

## Cause
Snapshot built every tick and sent to all recipients at once.

## Fix
The snapshot is built and sealed ONCE per period; recipients are spread over the period's ticks (one tick of slack). Later also `sendmmsg` (`UDPSocket::sendRawBatch`).

## Guarded by
stress workflow

## Where
`nodes/zone_node.cpp` (broadcast)
