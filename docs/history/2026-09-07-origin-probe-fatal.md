# Clients refused to connect if nobody owned chunk 0

- **Date:** 2026-09-07
- **Component:** client
- **Found by:** demo cluster aimed at the game's real spawn chunk (146089)

## Problem
Login OK, world clock OK, "DGS connect -> FAILED": a player in a world perfectly willing to serve them.

## Cause
`connect` probed the head for chunk (0,0,0) — where the player is NOT — and refused to connect when nobody owned it. It became fatal when `applyZone` started refusing empty responses (see 2026-09-07-zone-query-silent-miss.md).

## Fix
Only a transport failure (no answer) is fatal. "Nobody covers chunk 0" is not `connect`'s business: callers ask `hasZone()`, and `sendTransform` re-queries once the real chunk is known.

## Where
`src/client.cpp` (`connect`)
