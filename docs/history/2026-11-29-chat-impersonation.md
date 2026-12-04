# Anybody could chat as anybody

- **Date:** 2026-11-29
- **Component:** social_node
- **Found by:** security review (player ports work)

## Problem
A `ChatMessage` carries the uuid the client WROTE. The social port also became reachable by players, not only nodes.

## Cause
No binding between the connection and the uuid.

## Fix
With a cluster secret, the player presents a ticket (`PKT_PLAYER_AUTH`) and chat must come from the uuid that connection proved; without a secret the node cannot tell and says so. The port serves both nodes and players, so only what CHANGES social state (bans, guild edits) is gated by the cluster secret; chat stays open to players, rate-limited per uuid and checked against the ban list.

## Guarded by
`player_port_e2e` (impersonation counter-proof)

## Where
`nodes/social_node.cpp`, `include/dgs/ticket.h`
