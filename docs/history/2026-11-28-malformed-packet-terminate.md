# One truncated packet killed a node

- **Date:** 2026-11-28
- **Component:** head, validator, social
- **Found by:** boofuzz + `tests/malformed_e2e.cpp`

## Problem
A 1-byte or truncated packet terminated the node: on the social node a truncated PKT_CHAT (which any player may send, authenticated or not); on the validator one truncated PKT_VALIDATE_REQ killed the arbiter.

## Cause
Handlers decode with the throwing `unpack*` and nothing caught the exception → `std::terminate`.

## Fix
Decoding is wrapped: a bad packet costs that packet, the node keeps running.

## Guarded by
`malformed_e2e`

## Where
`nodes/social_node.cpp`, `nodes/validador_node.cpp`, `nodes/head_server_node.cpp`

## Head (boofuzz)
boofuzz's SECOND test case — a frame of length 1 holding the single byte PKT_ZONE_QUERY (5 bytes on the wire, from anyone: zone queries are open to clients) — took the head down: the decoder's exception unwound out of the epoll loop. libFuzzer could not see it (in-process, the throw IS the correct outcome; the bug was the caller). `PacketFramer`'s dispatch now catches and reports a rejected packet.
