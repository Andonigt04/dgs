# Nothing ever wrote or restored an entity

- **Date:** 2026-09-04
- **Component:** zone_node, persistance_node
- **Found by:** running head + validator + persistence + zone + 4 players for 5 s

## Problem
A zone always started EMPTY: the persistence node only wrote, and nothing could read an entity back, let alone a region — a restart lost the world. And in a running cluster nothing ever WROTE an entity either: `Entity stored` 0, documents in Mongo 0.

## Cause
The write path was reachable only by a raw PKT_ENTITY_TRANSFER over TCP, and nobody sent one: the zone sent PKT_VALIDATE_REQ to the validator, which forwarded nowhere, and the `cache_node` that would have relayed had no client in the repository.

## Fix
Restore: one PKT_PERSIST_RANGE for the zone's chunks at start-up, best effort (a zone must come up without persistence); restored entities take an ordinary lease. Write-through: the zone is the OWNER, so it writes, periodically (`ZONE_PERSIST_MS`, 0 = off), not per update (64 players at 10 Hz would be 640 upserts/s for a world that changes far more slowly).

## Where
`nodes/zone_node.cpp` (restore, write-through)
