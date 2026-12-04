# One UDP key for the whole world

- **Date:** 2026-09-07
- **Component:** network
- **Found by:** security review

## Problem
With a single world key every client could read every other client's uplink. Before that, the game plane (every position, 20×/s) was in clear and unauthenticated: anyone on the path could read it or forge a position for another uuid.

## Cause
Group key only.

## Fix
Per-session keys: `session(4) || nonce(12) || ct || tag(16)`, session id bound as AAD; session N key = HMAC-SHA256(`DGS_UDP_MASTER`, N), held by servers, the client gets only its own. Session 0 = group key, for the broadcast.

## Guarded by
`client_world_e2e` (counter-proof: forgetting the keys mid-run makes the client deaf), `udp_crypto_test`

## Where
`src/network.cpp`

## Sealing once per frame
Sealing inside `send` (once per recipient) measured +37% of loop time at 256 players; the zone seals each frame once with `sealForUdp` and sends the result to everybody (`sendRaw`).
