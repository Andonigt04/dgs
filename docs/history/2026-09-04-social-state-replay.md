# Zones that connected late never learned bans

- **Date:** 2026-09-04
- **Component:** social_node
- **Found by:** review

## Problem
Bans and guild changes were broadcast once, when they happened. A zone that started afterwards — or reconnected, or was scaled up — served a banned account, and restoring the social node's state from the database changed nothing in the world for the same reason.

## Cause
No replay of state to new subscribers.

## Fix
`sendStateTo` replays the DURABLE plane (bans, permissions, guild membership, friendships) to each subscriber that connects — only to that one. Chat is not state; parties are session-scoped.

## Where
`nodes/social_node.cpp` (`sendStateTo`)
