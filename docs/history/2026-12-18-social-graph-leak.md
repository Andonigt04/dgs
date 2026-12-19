# Every player was sent everybody's friends and guilds

- **Date:** 2026-12-18
- **Component:** social_node
- **Found by:** review, while adding player requests (friends, guilds, the Law)

## Problem
A player connecting to the social node's player port was replayed the WHOLE durable plane, every
friendship and every guild membership in the world, and then received every social delta as it
happened. It was the same kind of leak the guild chat had (2026-09-07-guild-chat-leak.md), on the
state instead of on the chat.

## Cause
`sendStateTo` and the delta fan-out (`broadcast`) did not tell a player's connection from a node's:
both sent everything to every subscriber.

## Fix
NODE connections (the node port: zones, the game's servers) still see the whole plane. A PLAYER
connection gets account state at connect and, once its ticket (`PKT_PLAYER_AUTH`) says who it is, only
its own corner (`sendPlayerState`): its friendships, pending asks and invites to it, its guild's roster,
the contracts it or its guild is party to, its templates. Live deltas, contracts and templates go to the
players they concern (`toPlayers`); guild NAMES are public.

A player with no verified identity receives none of it, and cannot ask for anything.

## Where
`nodes/social_node.cpp` (`sendStateTo`, `sendPlayerState`, `commitDelta`, `toPlayers`).
Test: `tests/social_law_e2e.cpp` (B: an outsider does not hear a friendship; F: a reconnecting
player is sent only its own state).
