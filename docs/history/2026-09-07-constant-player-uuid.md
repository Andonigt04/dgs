# Every client was the same player (uuid 1)

- **Date:** 2026-09-07
- **Component:** client, game
- **Found by:** two clients connected at once

## Problem
Two connected players could not see each other by construction: they overwrote each other's position in the zone, shared the chat rate limit, and each discarded the other as its own echo.

## Cause
The game identified itself with a constant `PLAYER_UUID = 1`, and the "that is me" filter compared against the same number.

## Fix
The uuid comes from the login: with login_node it IS the account's identity, stable across sessions, and what the zone enforces per datagram.

## Where
`src/client.cpp` (login)
