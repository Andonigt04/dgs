# A zone query cost 80 ms (Nagle + two writes)

- **Date:** 2026-09-07
- **Component:** network
- **Found by:** measuring zone query latency on loopback

## Problem
A zone query (what a player does at every chunk border) took ~80 ms.

## Cause
`send` wrote the 4-byte prefix and the payload as two separate calls — the write-write-read Nagle punishes: the second segment waits for the ACK, which the peer's delayed-ACK holds 40 ms, in both directions.

## Fix
One write per frame: `writev` on the plain path, one assembled buffer under TLS (`SSL_write` takes one pointer). `TCP_NODELAY` is set too, as insurance only (measured: it adds nothing on top).

## Measurements
82 ms → 41 ms with one end fixed → 0.07 ms with both (1170×). With `TCP_NODELAY` disabled again: still 0.07 ms.

## Where
`src/network.cpp` (`TCPSocket::send`, socket options)
