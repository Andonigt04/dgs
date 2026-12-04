# Guild chat was sent to every player online

- **Date:** 2026-09-07
- **Component:** social_node
- **Found by:** review

## Problem
`GUILD` chat was broadcast to everybody — a privacy leak, not a bandwidth question.

## Cause
The node did not know which player was on each connection.

## Fix
`g_fdUuid` learns each connection's uuid from the chat it sends (the protocol already carries the sender uuid). A connection that has only listened is not identified and does not receive guild chat until it speaks — erring towards silence is deliberate. The proper answer would be an identify packet on connect (later partly covered by `PKT_PLAYER_AUTH` tickets).

## Where
`nodes/social_node.cpp` (`g_fdUuid`, guild fan-out)
