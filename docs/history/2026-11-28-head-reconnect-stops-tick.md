# Reconnecting to the head froze the zone's tick

- **Date:** 2026-11-28
- **Component:** zone_node
- **Found by:** TLS e2e (`handoff_e2e` C)

## Problem
When the head went away, the zone stopped simulating and stopped broadcasting to its players until the head came back.

## Cause
Both in-tick reconnect paths called `connectToHead()` — an UNBOUNDED loop of `connect` + `sleep(3)`. Hidden in plain TCP because a hung head (or a test fake that stops reading) still completes the handshake from the kernel backlog, so `connect` "succeeded" at once. TLS made it visible: the handshake needs the head inside `accept()`, so each attempt took the full 3 s deadline, and `handoff_e2e` C saw the zone broadcast 0 entities while the head was down.

## Fix
One bounded attempt (`HEAD_CONNECT_MS`) per `HEAD_RETRY_MS`, on a background thread, backing off to 30 s; the tick carries on in between.

## Guarded by
`handoff_e2e` (phase C), TLS CI job

## Where
`nodes/zone_node.cpp` (head link)
