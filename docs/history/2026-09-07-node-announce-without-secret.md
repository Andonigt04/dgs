# Without a secret a node could not be told from a player

- **Date:** 2026-09-07
- **Component:** auth, social_node
- **Found by:** measuring, after a filter that depended on it quietly did nothing

## Problem
After chat moved off the head, the social node sent the chat firehose down zones' links — where a zone drains one message per tick and waits for BANS — delaying the ban path by the whole backlog.

## Cause
`sendAuth` returned early when no secret was configured, so in the default configuration nothing distinguished a node from a player.

## Fix
`PKT_AUTH` is sent even with no secret (MAC = zeros): it SAYS "I am a node", the MAC PROVES it. An enforcing gate rejects a zero MAC. `isNode()` ("node or player?", for fan-out) is separate from `allows()` (permission).

## Where
`include/dgs/auth.h`, `nodes/social_node.cpp`
