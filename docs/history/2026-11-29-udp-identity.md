# A client could speak for any uuid

- **Date:** 2026-11-29
- **Component:** zone_node
- **Found by:** security review

## Problem
Every uplink carried a uuid the client chose, and the zone believed it: send another player's uuid and you moved THEM, chatted and acted as them.

## Cause
No binding between a datagram and a player.

## Fix
With per-session keys (`DGS_UDP_MASTER`) the AEAD tag binds the session id (== the account uuid, issued by the login). An uplink may only speak for ITS session's uuid (and the vehicles it drives); the GROUP key, which every client holds to read the broadcast, is refused for uplinks. Without `DGS_UDP_MASTER` the zone says once that it cannot tell players apart (dev only).

## Guarded by
`identity_e2e`

## Where
`nodes/zone_node.cpp` ("WHO IS TALKING")
