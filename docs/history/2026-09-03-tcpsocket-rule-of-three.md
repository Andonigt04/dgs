# TCPSocket reconnection: rule of three and receive() == 0

- **Date:** 2026-09-03
- **Component:** network, zone_node
- **Found by:** `reconnect_e2e`

## Problem
- The zone's head-reconnect path (`tcp_zone_node = DGS::TCPSocket();`) had no test and hit two `TCPSocket` defects: a pinned family in `connect`, and the rule of three unimplemented (descriptor leak, unusable descriptor left behind).
- `receive` collapsed "the peer hung up" and "nothing arrived yet" into -1, so the zone's `if (bytes == 0)` branch was unreachable: a head that closed was only noticed later through a failed `send`.

## Cause
Copy/move semantics missing on a resource-owning class; ambiguous return value.

## Fix
Move semantics (rule of three/five); `receive` returns 0 on an orderly close. Note: removing move semantics still leaves the reconnect cycle green (`connect()` creates a fresh descriptor each attempt) — only counting descriptors catches the leak.

## Guarded by
`reconnect_e2e` (`testDescriptorLeak`, orderly-close log line)

## Where
`src/network.cpp`, `nodes/zone_node.cpp`
