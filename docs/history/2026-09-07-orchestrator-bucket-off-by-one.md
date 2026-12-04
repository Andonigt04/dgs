# The split cut was off by one chunk

- **Date:** 2026-09-07
- **Component:** orchestrator (head)
- **Found by:** measurement

## Problem
A town in chunks 0..10 was cut at 2 (22/58) instead of 6 (50/30).

## Cause
The last chunk of bucket b was computed as `lo + (b+1)*span/B - 1`, not the exact inverse of the zone's `(v - lo) * B / span` (span=101, B=32: chunk 3 lands in bucket 0 but the formula ended bucket 0 at chunk 2).

## Fix
Exact inverse of the zone's bucketing.

## Where
`include/dgs/orchestrator.h` (split cut)
