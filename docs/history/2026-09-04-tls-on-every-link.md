# What anyone on the path can read (mutual TLS, poll vs TLS, two threads, handshake deadline)

- **Date:** 2026-09-04
- **Component:** network (TCPSocket TLS)
- **Found by:** see below (moved verbatim from the README)

Node authentication decided *who* may connect. It did nothing about the fact that **every packet on
every link travelled in clear**: player positions, verdicts, bans, the entity state one zone hands to
its neighbour. Anyone with a tap read all of it, and anyone able to inject into the stream changed it.

`TCPSocket` speaks TLS when `DGS_TLS_CERT`, `DGS_TLS_KEY` and `DGS_TLS_CA` are all set, and it is
**mutual**: the listener demands a client certificate signed by that CA and the connector verifies the
server against the same one. Encryption without identity is only a private conversation with a
stranger. Unset means plain TCP, for the same reason node auth defaults open — a transport change that
bricks every deployment on upgrade is an outage, not a fix.

`tests/tls_test.cpp` puts a **man-in-the-middle socket between the two ends** and checks what actually
travels, rather than asking the socket whether it believes it is encrypted:

```
TLS on : the tap captured 8861 bytes; the plaintext is absent
TLS off: the tap captured  120 bytes; the plaintext is PRESENT
```

The second line is what makes the first mean anything. A certificate from a different CA is refused
(`certificate verify failed` / `tlsv1 alert unknown ca`), which is what separates "encrypted" from
"encrypted for anybody".

**Two ways `poll` and TLS disagree, and both bite.** This is the part that cost the most:

- OpenSSL can hold **decrypted bytes the kernel no longer has**, so `poll` says "nothing" while a
  message is already in hand.
- and the kernel can have bytes that are **not application data** — a TLS 1.3 server sends
  `NewSessionTicket` right after the handshake — so `poll` says "readable" and the blocking read that
  follows waits for four bytes that never come.

The second one froze the whole cluster the first time TLS was switched on: the validator connected to
the head, polled, saw "readable", and hung there for ever **with an empty log**, while the zone waited
on it and logged nothing either. Neither node said anything was wrong. `TCPSocket::pending()` asks
OpenSSL — buffered plaintext, or a non-blocking `SSL_peek` that processes tickets and reports only real
data — and every readiness gate and epoll loop in the repository asks it before reading.

The suite runs with TLS **off**, so that was found by standing the real cluster up with certificates
and watching it: head, persistence, validator, social, zone and four players, which now completes the
chain end to end with **4 documents in Mongo and no handshake failures**.

**A third disagreement, found later: a closed connection is not "no data".** The readiness gates ask
`poll(fd) && pending(fd)`. When a peer *dies*, `poll` reports the descriptor readable — that is what
EOF looks like — and `pending()` answered "no application data", so the node **never called `receive`**
and never got its 0. `zone_node` then noticed the head was gone only later, through a failed `send`:
exactly the blindness that [One `send` is one `receive`](#one-send-is-one-receive) records for plain
TCP, restored by TLS through a different door. Measured with certificates on, `reconnect_e2e` went red
on "it detects the hang-up as a CLEAN CLOSE". `pending()` now answers *"will a read make progress"*,
and the end of a connection is progress.

Three spellings of that end, incidentally: `close_notify` is what a polite peer sends, while a node
that is **killed** sends nothing and the socket just stops — which OpenSSL 3 calls `unexpected eof
while reading` and OpenSSL 1 an `SSL_ERROR_SYSCALL` with an empty error queue. Only the first looked
like a close.

## One connection, two threads

`Client` sends from the caller's thread and receives on `recvLoop`, over the **same** `TCPSocket`.
Without TLS the kernel serialises that and it is correct. With TLS it is not: `SSL_read` and
`SSL_write` share one record layer, one sequence number and one error queue, and running them at once
is undefined behaviour — not a lost message. This was written down as a known trap before it was
fixed, which turned out to understate it. With the locks removed and nothing else changed:

| | |
|---|---|
| 6 runs of `tls_test` phase F | **6 detected it** |
| of those | **3 exited with SIGSEGV** mid-exchange |
| the other 3 | red, having received **37, 39 and 41** of 200 frames |
| with the locks in place | 200/200, 0 damaged, over **20 consecutive runs**, and clean under ThreadSanitizer |

Two locks per connection, because they answer different questions: one so that at most one OpenSSL
call touches an `SSL` at a time, and one so that a whole **frame** (length prefix + payload) is
written before another writer starts — without the second, two senders produce one message's length
followed by another message's bytes, and the peer cannot resynchronise. The plain path gets the frame
lock too; the interleaving problem was never TLS-specific, it was simply unreachable before.

Neither lock is ever held across a wait. A writer parked on a full socket buffer must not stop the
reader from draining the other direction, or two correct-looking locks build a deadlock. That is why
TLS descriptors are made **non-blocking** after the handshake and the waiting happens in `poll`, with
the caller's `SO_RCVTIMEO` read back and honoured — the client's receive loop checks `m_running`
between timeouts, and without that it would never check it again.

## A handshake with no deadline

`connect(host, port, timeoutMs)` promises to return within `timeoutMs`. It bounded the TCP handshake
and then called `SSL_connect` on a blocking descriptor: a service that accepts and then says nothing —
an overloaded node, a hung arbiter, a port held by something that is not us — froze the caller for
ever, and the caller is a node's tick. This is the same lesson `connectWithDeadline` was written for,
walked back in by TLS.

The listener had the worse half. `accept()` ran `SSL_accept` on the node's own loop, so **any** peer
could open a socket, send nothing, and stop that node accepting anybody else. No credentials, no
traffic, one connection — node authentication does not help, because the handshake happens *before*
anyone gets to prove who they are. Both are now bounded (`DGS_TLS_HANDSHAKE_MS`, 5 s by default), and
`tls_test` phase G measures it against a real silent peer: a legitimate client is served **657 ms**
later. Its counter-proof raises the listener's patience to 2.5 s and confirms an 800 ms client is
then *not* served — so the deadline is doing the work, not luck.
