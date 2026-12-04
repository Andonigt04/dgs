# A no-op merge froze a one-zone cluster

- **Date:** 2026-09-07
- **Component:** orchestrator (head)
- **Found by:** review

## Problem
A cluster of one zone re-queued a no-op merge forever and spent its whole life inside a 30 s settle window.

## Cause
The settle timestamp was stamped unconditionally, even when `tryMergeDown` returned false (only one zone — the common case).

## Fix
The settle is stamped only when an operation actually did something.

## Where
`include/dgs/orchestrator.h` (lifecycle queue)
