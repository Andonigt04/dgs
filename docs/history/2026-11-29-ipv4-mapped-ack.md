# Observer ACKs never matched their zone (::ffff:)

- **Date:** 2026-11-29
- **Component:** observer
- **Found by:** `observer_e2e`

## Problem
No RTT and every zone "neither acked nor rejected". The old dgs_viewer had the same bug, unnoticed.

## Cause
Zone datagrams arrive from an IPv4-MAPPED address (`::ffff:127.0.0.1`) on a dual-stack socket while keys come from the head's list in plain IPv4.

## Fix
`plainAddr()` strips the mapping before matching.

## Guarded by
`observer_e2e`

## Where
`include/dgs/observer.h`
