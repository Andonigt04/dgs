# Splits cut the empty half of the zone

- **Date:** 2026-09-07
- **Component:** orchestrator (head), zone_node
- **Found by:** `orchestrator_test`

## Problem
With a town in chunks 0..10 of a 0..100 zone, the cut landed at 50: the child got 51..100 (empty) and the parent kept every player. It cost a process and relieved nothing; about five generations (~2.5 min at one split per 30 s) to walk the cut down to the players.

## Cause
The orchestrator knew only the box and one entity COUNT, so it cut at the geometric middle.

## Fix
Zones report a coarse population histogram per axis; the cut goes where the population divides in half (see also 2026-09-07-orchestrator-bucket-off-by-one.md).

## Guarded by
`orchestrator_test` phase (3c): skewed vs flat population, each the other's counter-proof

## Where
`include/dgs/orchestrator.h`, `nodes/zone_node.cpp` (histogram)
