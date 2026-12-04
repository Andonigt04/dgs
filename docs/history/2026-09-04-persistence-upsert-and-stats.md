# Persistence grew forever and dropped stats

- **Date:** 2026-09-04
- **Component:** persistance_node
- **Found by:** measured against a live Mongo; reading a document back for the first time

## Problem
1. Every update was an `insert_one`: one moving entity produced one document per update, forever.
2. `stats` (health, speed, damage) were never stored: an entity restored from Mongo came back at zero health.

## Cause
1. Insert instead of upsert; only the `_id_` index (lookups by uuid were full scans); no timestamp, so no way to tell which document was latest (ObjectId's clock has 1 s resolution, writes are 10-20 Hz per player).
2. The write path dropped them, and nothing ever read back, so it could not show.

## Fix
One document per entity, upserted, with the time it was written, and stats included. Storage is proportional to the number of entities, not to time. The audit trail lives separately in the CSV `Logger`.

## Measurements
Six updates of the same uuid left six documents.

## Where
`nodes/persistance_node.cpp` (entity storage)
