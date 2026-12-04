# Local chat was implemented by nobody

- **Date:** 2026-09-07
- **Component:** zone_node, social_node
- **Found by:** review

## Problem
A message on CHAT_LOCAL went nowhere: the social node returned early with "the owning zone emits it", and the zone had zero mentions of chat.

## Cause
Each side assumed the other.

## Fix
The zone handles it: "local" means who is near you, which only the zone knows. It travels the client's sealed UDP link, filtered by the interest radius, never touching social or head.

## Where
`nodes/zone_node.cpp` (LOCAL CHAT)
