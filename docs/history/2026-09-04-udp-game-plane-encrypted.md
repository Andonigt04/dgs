# The game plane, encrypted (AES-256-GCM)

- **Date:** 2026-09-04
- **Component:** network (UDP crypto)
- **Found by:** see below (moved verbatim from the README)

TLS covers the TCP control plane. It left the busiest and most personal traffic in the system in clear:
**every player's position, twenty times a second, and the zone's broadcast of everyone else's** —
exactly the feed the observer token exists to protect, readable by anyone on the path, and forgeable
because nothing authenticated it either.

Each UDP datagram is sealed with **AES-256-GCM**: `session(4) || nonce(12) || ciphertext || tag(16)`,
32 bytes of overhead (measured: a 53-byte packet leaves as 85). The tag is what makes forgery fail
rather than only eavesdropping — flipping **one bit** makes the receiver drop it — and the session id,
which travels in the clear, is bound in as additional authenticated data so it cannot be swapped for
somebody else's.

**Not DTLS, and the reason is measured.** A DTLS session is per peer, and a zone's broadcast is one
payload to N recipients: the zone would hold N sessions and encrypt the same snapshot N times, throwing
away the serialise-once-per-tick property that `dataSize` and interest management were measured
against. So it is a group cipher — one key, one seal per frame, N sends.

That distinction is not theoretical. The first version sealed inside `send`, i.e. **once per
recipient**, and the load ramp showed it immediately:

| 256 players, spread, 500 m radius | loop |
|---|---|
| no encryption | 13 383 µs |
| sealed per recipient | 18 301 µs (**+37 %**) |
| sealed once per frame | **13 263 µs** |

Encryption is effectively free at this scale once the frame is sealed where it is built. The same run
also caught the node's own `bytesTx` still counting the **plaintext** size, so its bandwidth metric
under-reported by 28 bytes per datagram the moment encryption was switched on — a capacity number
quietly measuring something other than the wire.

**Two kinds of key, because the broadcast and the uplink are different problems.**

| | key | why |
|---|---|---|
| the zone's **broadcast** | the group key, `DGS_UDP_KEY`, session 0 | the same payload goes to N recipients; one key is what lets the zone seal each frame **once** instead of once per recipient |
| a client's **uplink** | `HMAC-SHA256(DGS_UDP_MASTER, session)` | the servers hold the master and derive; a client is issued only its own key, so it cannot read the player next to it |

The group key alone was the obvious hole: every client holds it, so any client that could capture
another's uplink could read it. That is closed. **What is still missing is the plumbing, not the
mechanism**: the login API already authenticates and returns a token, and that is where the session id
and its key belong — `tests/udp_crypto_test.cpp` computes them exactly as that endpoint would, which is
the honest way to say the mechanism works and the front door is not wired to it yet.

And **replay is not prevented**: a captured datagram can be re-sent inside its lifetime. The
layer above already handles that for the traffic that matters — the validator's minimum-dt discard
exists to reject duplicated and reordered samples — but it is said out loud because a reader would
otherwise assume GCM's nonce covers replay, and it does not.

`tests/udp_crypto_test.cpp` reads what actually travels off a plain socket with no key: with the key
set the marker is **absent** from the wire, without it the marker is **present** — the second line is
what makes the first mean anything. `tests/interest_e2e.cpp` then proves it end to end against a real
zone: with the key a player and a viewer still receive the world, and without it they get nothing
usable.
