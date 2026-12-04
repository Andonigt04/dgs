# UDP reordering looked like teleports

- **Date:** 2026-09-03
- **Component:** validador_node
- **Found by:** `net_degraded` (degrading proxy)

## Problem
Honest players on a bad route were accused of cheating.

## Cause
When an old sample arrives after a newer one it carries a large distance and near-zero `dt` — the signature of a teleport.

## Fix
Minimum-dt discard: a sample below the threshold is neither judged NOR used to update `lastKnown`. Not judging removes the false positive; not updating the baseline means a cheater flooding back-to-back samples gains no distance. The threshold sits well below any real cadence (20 Hz = 50 ms, 100 Hz = 10 ms).

## Measurements
13 false violations out of 14 reordering events before the fix.

## Guarded by
`net_degraded`

## Where
`nodes/validador_node.cpp` (movement validation)
