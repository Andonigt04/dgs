# Blocking connect + DNS stalled nodes (social, zone)

- **Date:** 2026-09-04
- **Component:** social_node, zone_node
- **Found by:** measurement with an unresolvable host; e2e tests going red

## Problem
With an unresolvable `PERSISTENCE_HOST`:
- the social node listened but accepted nobody for 11.2 s;
- the zone, restoring inline before the main loop, delayed its FIRST TICK by 11 s, turning four unrelated e2e tests red by starving its metrics;
- then the zone's write-through periodic reconnect did it again from INSIDE the loop, freezing the tick 11 s every retry (`zone_policy_e2e`: "the tick freezes"; `viewer_e2e`: a lease that would not expire). With `ZONE_PERSIST_MS=0` both went green, which identified it.

## Cause
A blocking `connect` on the loop's path. `connect` bounds the TCP handshake but not the name resolution before it. (The same mistake was made twice in the zone.)

## Fix
Every persistence connect runs on a worker thread with a deadline; the loop only touches an already-connected socket. A node starts and keeps ticking whether or not there is a database. On 2026-11-29 `TCPSocket::connect(host, port, timeoutMs)` started bounding resolution too (`resolveWithDeadline`, `src/network.cpp`).

## Measurements
11.2 s lost per attempt on the dev machine.

## Guarded by
`dns_deadline_test`, `zone_policy_e2e`

## Where
`nodes/social_node.cpp`, `nodes/zone_node.cpp` (persistence link), `src/network.cpp`
