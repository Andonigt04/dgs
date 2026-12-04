# The zone's UDP drain chased live traffic

- **Date:** 2026-11-29
- **Component:** zone_node
- **Found by:** per-phase tick histograms (`tools/stress/stress_cluster.py`)

## Problem
With players sending continuously, the UDP phase was p99 33 ms with 64 players and the tick 20% over budget.

## Cause
The socket had `SO_RCVTIMEO` 10 ms. A receive that WAITS for the next datagram turns "drain what is queued" into "follow the traffic in real time": the queue is never empty for 10 ms, so each tick's drain kept waiting, up to `ZONE_UDP_DRAIN_MAX` datagrams.

## Fix
Non-blocking socket with a time cap (4 ms). The tick's own sleep paces the loop; ingest only takes what is already there.

## Measurements
UDP phase p99 33 ms → 2 ms at 64 players; 0% ticks over budget.

## Guarded by
stress workflow (`.github/workflows/stress.yml`)

## Where
`nodes/zone_node.cpp` (UDP socket set-up, ingest)
