# A world with things in it (lease purged props)

- **Date:** 2026-09-07
- **Component:** zone_node
- **Found by:** see below (moved verbatim from the README)

"There are no objects in my database" turned out to be a question about the **lease**, not about
persistence. Every entity in a zone is leased to whoever reports it, and the GC purges anything not
heard from within `ENTITY_LEASE_MS` — 3 seconds by default. For a player who disconnects that is the
point. For a crate on the ground it is fatal: nothing reports a crate.

Measured, three `ENT_ITEM`s placed once through the front door and never touched again:

| | default lease (3 s) | `ENTITY_LEASE_MS=600000` |
|---|---|---|
| served at t=1 s | 3 | 3 |
| served at t=3 s | **0** | 3 |
| served at t=8 s | 0 | **3** |

Persistence was never the problem. The same items were in Mongo in under a second, and a **fresh
zone** — nothing injected, nobody connected — restored all three from the database and served them.
Then lost them again three seconds later, for the same reason.

What was missing was a way to say that an entity belongs to the WORLD rather than to a client.
`STATE_WORLD_OWNED` is that word: an entity carrying the bit is exempt from the lease GC, and is still
broadcast, still persisted, still handed over when it crosses a border. The bit is an ordinary field
of the stored document (`state: 64`), so it survives a restart the way a position does — verified by
restoring from Mongo into a new zone and watching the items outlive the lease.

`tests/world_object_e2e.cpp` pins both halves, and the second is the first's counter-proof: an item
**without** the bit is purged on schedule. Without that, "the crate is still there" would also pass on
a zone whose GC had simply stopped working, which is the more likely bug of the two.
