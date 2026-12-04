# ThreadPool wrote `stop` outside the mutex

- **Date:** 2026-09-03
- **Component:** thread_pool
- **Found by:** review / ThreadSanitizer

## Problem
Data race on `stop` (undefined behaviour) and a lost-wakeup window: a worker could block after `notify_all` and `join()` never return.

## Cause
`stop` is part of the `cv.wait` predicate (read with the mutex held) but was written without it.

## Fix
`stop` is written under the mutex.

## Measurements
20,000 construct/destroy cycles with 8 workers did NOT hang on x86-64 g++ -O2 (acquiring the mutex forces a re-read), so it was benign in practice — but the standard does not guarantee it and TSan flags it.

## Guarded by
`thread_pool_test`

## Where
`include/dgs/thread_pool.h`
