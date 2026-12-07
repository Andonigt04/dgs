# Restoring a zone (both ends of persistence orphaned)

- **Date:** 2026-09-04
- **Component:** zone_node, persistance_node
- **Found by:** see below (moved verbatim from the README)

A zone used to start **empty, always**, and nothing could be done about it, because **both ends of
persistence were orphaned**:

- nothing could **read** — `insert_one` and no `find` anywhere in the repository;
- nothing ever **wrote**, either. The write path was reachable only by sending the persistence node a
  raw `PKT_ENTITY_TRANSFER` over TCP, and in the live chain nobody does: the zone sends the validator a
  `PKT_VALIDATE_REQ`, the validator answers an ACK and forwards nothing, and the `cache_node` that
  would have relayed one had no client at all (it has since been removed — see below). Measured with
  head + validator + persistence + zone + four players running for five seconds: **`Entity stored` 0,
  documents in Mongo 0**.

Neither half was worth adding alone: restoring from a database nothing writes to is theatre, and
writing to one nothing reads from is a slow delete. So the loop is closed at both ends.

**The zone writes.** It is the owner, so it is the only node that knows the current state. Periodic
(`ZONE_PERSIST_MS`, default 10 s), not per update — at 10 Hz a zone of 64 players would be 640 upserts
a second to describe a world that changes far more slowly than it is observed. Only entities it holds
the lease on: writing a ghost would mean persisting a neighbour's entity from a stale projection.

**Neither the connect nor the read happens on the tick thread**, and that was learned the hard way,
twice. `connect`'s deadline covers the TCP handshake and *not* the name resolution before it: a
`PERSISTENCE_HOST` that does not resolve cost **11.2 seconds**. Doing the restore inline before the
main loop delayed the zone's first tick by that much and turned four unrelated end-to-end tests red by
starving its metrics; moving it to a thread but leaving the write-through's periodic reconnect inside
the loop froze the tick for 11 s on every retry — `zone_policy_e2e` caught that as "the tick freezes",
which is exactly the failure it exists to catch. Every connect now happens on a worker and the loop
only ever touches a socket that is already connected.

**The zone reads, once, at start-up.** One `PKT_PERSIST_RANGE` for exactly the chunks it serves; the
answer is a stream of entities ended by a bare `PKT_NONE`, so "this region is empty" is an *answer*
rather than a timeout. It is best effort: a zone must come up with no persistence node at all, so a
failure there is a log line, not a refusal to start. Restored entities take an **ordinary lease** — a
player who does not come back is purged by the same GC as anyone else. It repopulates the world, it
does not pin it.

```
players -> zone A -> persistence -> Mongo -> [zone A killed] -> zone B -> broadcast
```

`tests/restore_e2e.cpp` drives exactly that: the zone that reads is a **different process** from the
one that wrote, **no client ever connects to it**, and an outside observer confirms it is broadcasting
the four entities rather than merely counting them. The counter-proof is a third zone covering a
region that does not contain them — same database, same node, same query path, and it must come up
empty. With `ZONE_RESTORE=0` the test goes 3 OK · 3 FAILED, which is what makes the green mean
something.

**A correction, kept here because it is the more useful half of the story.** I first "fixed" this link
by adding length framing to it, on the strength of a measurement that showed the persistence node
storing **6 of 7** entities. That measurement was an artefact of my own probe: it wrote two packets in
a single `send`, and `TCPSocket::send` already length-prefixes every message, so the socket layer
framed those two packets as ONE message — the reader correctly saw one message and decoded the first
packet in it. No node ever writes two packets in one send, and the five sent one at a time all
arrived, which was the number that actually mattered.

So **one `recv` IS one packet here**, and it is a property of the transport rather than luck:
`TCPSocket::send` writes a 4-byte `htonl` prefix and `TCPSocket::receive` reads exactly one message
with `recvAll`. A multi-packet answer — the region query above — is simply N sends read by N receives.
The extra framing was removed again; what remains is this paragraph, because a claim published on a
bad measurement is worth more as a correction than as a deletion.
