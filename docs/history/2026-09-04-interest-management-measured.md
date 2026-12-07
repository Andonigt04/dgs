# Interest management, measured

- **Date:** 2026-09-04
- **Component:** zone_node
- **Found by:** see below (moved verbatim from the README)

Every client was sent every entity, so a zone's egress grew as N². That is the wall the capacity table
runs into, twice: first in **bytes** (175 MB/s out of one zone at 64 players, 21 Mbit/s down per
client, before `dataSize` was honoured) and then, once the bytes were small, in **datagram count** —
about 7 µs of `sendto` each, 16384 per tick at 128 players, which put the tick 14 % over budget. Both
are the same mistake: telling everybody about everything.

A player is now sent what is near them (`INTEREST_RADIUS_M`; `0` keeps the old behaviour, which is what
the earlier numbers were measured against). Their own entity always goes — a player who stopped being
told where *they* are is watching somebody else's world — and an **observer is never filtered**,
because a viewer exists to see the whole zone.

**It buys nothing for a crowd, and the measurement says so.** With all 64 players standing in one
chunk, a 500 m radius changes nothing at all: 2.60 MB/s and 32.4 ms of loop, identical to no filtering.
A hundred players in a market square is still a hundred squared. What it buys is scale for a world
that is *spread out*, which is why `tools/load_zone` grew a `LOAD_SPREAD_CHUNKS` knob and both cases
are reported:

| players spread over 40 chunks | without | with a 500 m radius |
|---|---|---|
| N=64 · egress | 2.60 MB/s | **0.07 MB/s** |
| N=64 · loop | 33 617 µs | **997 µs** |
| N=128 · snap/s | 8.4 (over budget) | **10.2** |
| N=128 · loop | 113 992 µs | **3 429 µs** |
| N=256 | did not reach it | **256 served, 13 383 µs, at nominal tick** |

So the same machine goes from breaking at 128 players to carrying **256 with 13 ms of a 100 ms
budget**. (The `snap/s` of 12.0 printed at N=256 is above nominal and is noise in the counting window,
not a 12 Hz tick.)

> The harness itself had to be corrected to measure this. `snap/s` was computed as datagrams divided by
> N twice — sound only while every client received every entity — so under interest management it read
> **0.5 Hz** and printed "the zone is behind" about a zone that was ticking perfectly. It counts each
> client's own entity coming back now, which is one datagram per tick whatever the radius is. A harness
> that measures a world the server no longer implements is worse than no harness.

`tests/interest_e2e.cpp` pins four cases, each the counter-proof of the others: 20 km apart with a
radius, A is **not** told about B; with **no** radius it **is** (otherwise "A heard nothing" would also
pass on a zone that broadcasts nothing); in the **same place** with a radius it **is** (otherwise it
would pass on a zone that only sends you yourself); and an observer sees both throughout.
