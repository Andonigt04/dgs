# The split signal demanded that a zone be FAST

- **Date:** 2026-09-07
- **Component:** orchestrator (head)
- **Found by:** reading what zone_node actually reports

## Problem
The load signal was `ramUsage > EVAL_LOAD_RAM && performance < EVAL_LOAD_PERF` (0.36). `ServerMetrics::performance` was documented 0..1, but zone_node puts THE TICK TIME IN MILLISECONDS there. So it said "and its tick took less than 0.36 ms": a zone that had fallen behind (40 ms of a 100 ms budget) was disqualified from splitting by the fact that it was struggling.

## Cause
A wrong comment on `performance` (types.h) and a signal written to match it.

## Fix
Load = tick time against its own budget OR RAM (either is enough). The tick time already accounts for entities, interest, validation and broadcast.

The threshold was first a fixed 60 ms (fires at ~72 players, too late: a split takes ~30 s to land — cooldown + settle + spawn — and the zone keeps climbing), then 25 ms (~63 players). With the tick at 60 Hz (16.6 ms period) a fixed 25 ms meant "a zone that already cannot keep up", so it became a FRACTION of `ZONE_TICK_US`: 70%, which moves with the clock.

## Measurements
One zone, one 1000 m chunk, INTEREST_RADIUS_M=500 (a crowd), players at 20 Hz, tick time from its own metrics:

| players | 25 | 50 | 60 | 70 | 80 | 100 | 150 | 200 |
|---|---|---|---|---|---|---|---|---|
| tick p50 (ms) | 3.2 | 21.3 | 16.0 | 55.7 | 111.3 | 103.7 | 308.2 | 692.7 |

Quadratic with a sharp knee. Below ~20 ms the numbers are in the noise of an idle zone. ~64 players per chunk on this hardware.

## Where
`include/dgs/orchestrator.h` (`evaluateServer`), `include/dgs/types.h` (`ServerMetrics::performance`)

## Test side
`orchestrator_test` fed `performance = 0.01f` as "way over every threshold", which under the inverted signal meant an idle 0.01 ms tick counted as overloaded. It now feeds 90 ms of a 100 ms budget.
