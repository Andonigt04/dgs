# 60 Hz tick; broadcast and telemetry decoupled from it

- **Date:** 2026-09-07
- **Component:** zone_node
- **Found by:** measuring the tick cost

## Problem
The 100 ms period was "by design" but no measurement supported it: the tick cost 0.095 ms median, 0.17 ms p99 — 0.1% of its budget. A neighbour at 5 m/s moved in 0.5 m strides, which reads as server latency although the server answers in 2 ms.

Broadcast and telemetry lived INSIDE the tick, so raising the tick to 60 Hz would have multiplied client traffic and head traffic/log size by six without anyone deciding it.

## Cause
Three different rates (simulate, send, measure) tied to one clock.

## Fix
Tick at 60 Hz (16.6 ms; the same work is 0.6% of budget). `ZONE_BROADCAST_MS` (default 100 ms, the old rate — separating clocks must not silently change what goes on the wire; 0 = every tick). Telemetry to the head on its own period (the orchestrator uses moving averages over tens of seconds).

## Where
`nodes/zone_node.cpp` (tick period, broadcast period, metrics period)
