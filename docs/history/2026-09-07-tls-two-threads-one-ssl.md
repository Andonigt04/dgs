# One TLS connection driven by two threads

- **Date:** 2026-09-07
- **Component:** network (TLS), client
- **Found by:** documented hole, then `tls_test` phase F

## Problem
`Client` sends from the caller's thread and receives on `recvLoop` over one `TCPSocket`. With TLS both threads drive the SAME `SSL` (one record layer, one error state): undefined behaviour.

## Cause
No locking around `SSL_read`/`SSL_write` on a shared session.

## Fix
Two locks in `network.cpp` serialise reads and writes on a TLS session.

## Measurements
With the two locks commented out: 6 of 6 runs detected it — 3 SIGSEGV, 3 received only 37, 39 and 41 of 200 frames. With the locks: 200/200, 0 damaged, 20 consecutive runs.

## Guarded by
`tls_test` phase F

## Where
`src/network.cpp`
