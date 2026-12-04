# A zone at the one-chunk floor spun the split queue

- **Date:** 2026-09-07
- **Component:** orchestrator (head)
- **Found by:** load ramp

## Problem
A zone drowning at 700 ms a tick re-enqueued the same doomed SPLIT on every metrics sample (ten times a second), and the only trace was a line that read like an ordinary skip.

## Cause
A zone's box is in whole chunks and the routing key is a chunk, so a one-chunk zone cannot be split; the orchestrator kept trying.

## Fix
The zone is marked (`atSplitFloor`), the condition is reported once (and then on a throttle) with what to do about it, and no further SPLIT is queued. The real limit stays: lifting it needs a routing key finer than a chunk (a protocol change, not done).

## Measurements
One zone, 1000 m chunk, INTEREST_RADIUS_M=500: 60 players → 16 ms, 70 → 56 ms, 80 → 111 ms. Any 1000 m of world holding more than ~70 players is beyond what splitting can fix; a town square of 500 people needs ~350 m chunks (`CHUNK_SIZE_*`, a deploy-time decision).

## Where
`include/dgs/orchestrator.h` (`trySplitDown`, `evaluateServer`)
