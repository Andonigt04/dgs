# The client never read the zone's broadcast

- **Date:** 2026-09-07
- **Component:** client
- **Found by:** review

## Problem
The client had no code reading the zone's UDP broadcast: only the TCP head link was read.

## Cause
Half of the client did not exist.

## Fix
A separate receive thread for the zone's UDP plane (separate from `recvLoop`, since the two sockets block independently).

## Guarded by
`client_world_e2e`

## Where
`src/client.cpp` (UDP receive loop)

## Measurements
Against one live zone: the client sent 60 transforms and heard back 0 entities, while a raw UDP socket speaking the same protocol sent 320 and received 316 datagrams. The datagrams were arriving; nobody read them (`m_udp` was used only to send; `recvLoop` read the head's TCP link, and the head routes entity transfers to zones, not clients).
