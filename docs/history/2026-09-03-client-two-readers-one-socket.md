# Two threads read the client's head socket

- **Date:** 2026-09-03
- **Component:** client
- **Found by:** zone queries timing out

## Problem
Zone queries timed out (6 of 9 runs), and two threads could split one message between them and desynchronise the stream for good.

## Cause
`queryZone` read `m_tcp` directly while `recvLoop` read the same descriptor from another thread; `recvLoop` discarded PKT_ZONE_RESPONSE in its `default:`.

## Fix
One reader per socket: `recvLoop` owns the descriptor and hands the response over (mutex + condition variable).

## Where
`include/dgs/client.h`, `src/client.cpp` (`queryZone`, `recvLoop`)
