# The tick was a queue of blocking waits

- **Date:** 2026-09-04
- **Component:** zone_node
- **Found by:** `tools/load_zone`

## Problem
The zone delivered 4.6 snapshots/s where the design said 10, at EVERY population (one idle player included), while its own `performance` metric reported 211 µs of work — nothing in its telemetry could show it.

## Cause
Waits stacked up per tick: 100 ms `usleep` + 100 ms receive timeout on the head socket + 5 + 5 for validator and social + 10 for the last empty UDP read ≈ 220 ms. Also `usleep()` slept the whole budget ON TOP of the work, so the period was always longer than designed and grew with load.

## Fix
ONE `poll` decides which sockets have something; only those are read (an empty socket costs nothing). `poll` before a blocking read keeps `recvAll` safe (non-blocking sockets would let a partial read return EAGAIN mid-message). It also asks TLS: OpenSSL may hold decrypted bytes the kernel no longer reports as readable (`SSL_pending`). The loop sleeps only the REMAINDER of the period, so an overrun shows as a rate drop.

## Measurements
Making only the fake head chatter every 20 ms (removing its 100 ms wait): 4.6 → 8.7 Hz, player latency 142 → 37 ms.

## Where
`nodes/zone_node.cpp` (tick loop)
