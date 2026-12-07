# Persistence, live: the node only ever wrote

- **Date:** 2026-09-04
- **Component:** persistance_node
- **Found by:** see below (moved verbatim from the README)

`persistence_e2e` has two halves that need opposite things. The first points the node at a closed port
and checks an outage **degrades** the service instead of killing it — `insert_one` throws, and an
uncaught exception is `std::terminate`, so a Mongo outage used to take the whole node down with the
first entity that arrived. The second needs a database that is actually there.

That second half did not exist for a long time, and standing it up found that **the node only ever
wrote**: `insert_one` and nothing else, no `find` anywhere in the repository. A persistence node that
cannot restore anything is not persisting. Measured against a live Mongo, before anything was changed:

| | before | now |
|---|---|---|
| documents after 6 updates of ONE entity | 6 | 1 (upsert) |
| indexes on the collection | `_id_` only — lookup by uuid is a full scan | unique on `uuid` |
| timestamp on the document | none, so "the latest" was not expressible | `updatedAtMs` |
| `stats` (health, speed, damage) | **never stored at all** | stored |
| reading one back | impossible | `PKT_PERSIST_QUERY` → the entity, or `PKT_NONE` |

The health one is the point of doing this: it went into the packet, crossed the validator, reached the
node and was dropped on the floor. An entity restored from the database came back at zero health, and
no amount of testing the write path could have shown it, because nothing ever read.

**The test restarts the node between writing and reading**, so what comes back cannot be anything the
process was holding in memory. Its counter-proof is asking for a uuid that was never stored: it must
come back as nothing, or every check above would also pass on a node that echoed the question.

```bash
podman run -d --rm -p 27017:27017 docker.io/library/mongo:7
./build/persistence_e2e_test          # runs both halves
DGS_REQUIRE_MONGO=1 ctest --test-dir build   # a skipped live phase becomes a failure
```

Without a database the live half **skips loudly** and says how to get one. CI provides a `mongo:7`
service and sets `DGS_REQUIRE_MONGO`, because where the database is guaranteed a skip is a regression.

What this does **not** do: nothing calls the read path yet. A zone still starts empty. Restoring a
zone's entities on start-up is the obvious next step and it is not done.
