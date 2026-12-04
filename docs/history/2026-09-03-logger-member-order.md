# The logger lost everything on shutdown

- **Date:** 2026-09-03
- **Component:** logger
- **Found by:** measurement

## Problem
The log file kept the header and NOTHING else — exactly at shutdown, when the log matters most.

## Cause
Members are destroyed in reverse declaration order: with `pool` before `file`, the `ofstream` was closed FIRST and `~ThreadPool` then drained tasks into a destroyed stream (undefined behaviour).

## Fix
`file` is declared before `pool`, so the pool drains while the stream is alive.

## Guarded by
`logger_test`

## Where
`include/dgs/logger.h`
