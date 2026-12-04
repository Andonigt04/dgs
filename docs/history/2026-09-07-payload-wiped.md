# Each movement update wiped the entity's payload

- **Date:** 2026-09-07
- **Component:** zone_node
- **Found by:** measurement

## Problem
A client sent a 64-byte inventory, the zone broadcast `dataSize = 64`, and one second of ordinary transforms later it broadcast 0.

## Cause
`existing = e` replaced the whole struct, and an ordinary movement update carries `dataSize = 0`.

## Fix
`dataSize == 0` means "nothing new about my payload", not "empty payload". Everything else in the update still replaces. Known gap: a client cannot clear a payload on purpose (would need its own signal; nothing needs it yet).

## Where
`nodes/zone_node.cpp` (client update merge)
