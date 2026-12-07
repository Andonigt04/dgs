# Who is allowed to be a node (DGS_CLUSTER_SECRET)

- **Date:** 2026-09-04
- **Component:** all nodes
- **Found by:** see below (moved verbatim from the README)

Nothing between the nodes was authenticated. **Anyone who could reach the head's TCP port could send
one `PKT_METRICS` and be registered as a zone** — and the head then routes entities to it:
reassignments, entity state, region blobs. The same everywhere else: connect to the validator and ask
it to bless a movement, to persistence and write the world (and, since it can now be read, read it
back), to the social node and ban any account. Not one of those ports asked a single question.

A node proves it holds `DGS_CLUSTER_SECRET` by sending, immediately after connecting, a `PKT_AUTH`
carrying a random nonce, a timestamp and `HMAC-SHA256(secret, nonce || timestamp)`. The secret never
travels. The listener checks the MAC, that the timestamp is inside a 30-second window, and that the
nonce has not been used before — so **a captured credential does not work twice**, which a bare
bearer token would.

**The head's port serves clients too**, and a player's client has no business holding the cluster
secret, so there the gate is on the *privileged packets* rather than on the connection: registering a
zone, moving authority, draining, region blobs. Zone queries stay open — clients authenticate against
the login API. The validator, persistence and social ports are node-only and gated wholesale.

What this is **not**, and it matters more than what it is:

- **it is not TLS.** The rest of the connection is in clear: anyone on the path still reads every
  packet and can modify them. This decides who may connect, not what is confidential.
- it authenticates the **connection**, not each packet; someone who can inject into an established TCP
  stream is not stopped by it.
- the replay window is bounded by a timestamp and a nonce cache rather than by a challenge. A full
  challenge-response would be stronger.

**`DGS_CLUSTER_SECRET` unset means disabled**, and that is a deliberate, uncomfortable choice.
Fail-closed is right for the observer feed — an optional debug stream, where refusing costs nothing —
and wrong here, where refusing means no cluster starts at all: a default that bricks every existing
deployment on upgrade is an outage, not a security improvement. So every node **says which of the two
it is** on the line right after it starts listening:

```
[HeadServer] ⚠ node authentication DISABLED: anyone who can reach this port can act as a node
[HeadServer] node authentication REQUIRED (DGS_CLUSTER_SECRET)
```

`tests/auth_e2e.cpp` checks the four cases against a real head, each the counter-proof of the next: a
node **with** the secret registers and gets served (otherwise "the impostor was refused" would also
pass on a head that refuses everybody), the same registration **without** it is refused, a **captured
credential replayed** is refused, and with no secret configured the port is open as documented.
Removing the gate turns exactly the middle two red.
