# Slow DNS froze the zone's tick

- **Date:** 2026-11-29
- **Component:** network, zone_node
- **Found by:** /metrics tick counter while testing the engine's --debug-client

## Problem
`getaddrinfo("validador")` (a k8s service name, unknown outside the cluster) took 8 s, and the zone resolves validator/social/persistence INSIDE its tick: it did not tick once in 8 s. In a real cluster: a CoreDNS pod restarting.

## Cause
`connect(host, port, timeoutMs)` bounded the TCP connect but not the `getaddrinfo` before it.

## Fix
`resolveWithDeadline`: the lookup runs on its own thread and fills a cache (30 s ok / 5 s failure); the caller waits at most what is LEFT of its deadline; numeric addresses skip the resolver; `timeoutMs <= 0` keeps the blocking behaviour.

## Measurements
Zone with 8 s DNS: 0 ticks in 8 s before; ~60 Hz after ~3 s of start-up.

## Guarded by
`dns_deadline_test` (interposes getaddrinfo; counter-proof without deadline blocks)

## Where
`src/network.cpp` (`resolveWithDeadline`)
