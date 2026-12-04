# The observer feed was one unauthenticated byte

- **Date:** 2026-09-04
- **Component:** zone_node
- **Found by:** security review

## Problem
Anyone who could reach the zone's UDP port got every entity's position ten times a second — the exact feed a wallhack needs, with no trace. Later (2026-09-22): a rejected observer (empty/wrong token, observer cap) only produced a line on the ZONE's stdout; the viewer kept counting "observing N" from its own hellos and could not tell a refusal from "nothing to see".

## Cause
PKT_OBSERVE was a single byte with no token, and rejections had no reply.

## Fix
A token, FAIL CLOSED (no `DGS_OBSERVE_TOKEN` = no observers). Every outcome answers a PKT_OBSERVE_ACK over the sealed plane. Limit: the token travels in clear — it closes "anyone who can reach the port", not "anyone who can read the wire" (DTLS or a private network is the real answer).

## Guarded by
`viewer_e2e`, `observer_e2e`

## Where
`nodes/zone_node.cpp` (PKT_OBSERVE)
