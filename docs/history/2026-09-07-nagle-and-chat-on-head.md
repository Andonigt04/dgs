# Two things on one wire (82 ms zone query, chat blocking the head)

- **Date:** 2026-09-07
- **Component:** network, head_server_node, social_node
- **Found by:** see below (moved verbatim from the README)

## 80 ms of nothing, at every border a player crosses

The question was whether chat could cost the head its job as orchestrator. Answering it needed a
baseline — how long a zone query takes with the head idle — and the baseline came back at **82 ms on
loopback**. That was not load. It was `send` writing the 4-byte length prefix and the payload as two
separate calls: the textbook write-write-read that Nagle's algorithm exists to punish, with the peer's
delayed-ACK timer sitting on it for 40 ms in each direction.

| | zone query, p50 |
|---|---|
| two writes | **82.0 ms** |
| one end fixed | 41.0 ms |
| both | **0.07 ms** |

**1170×**, on the path a player takes every time they change chunk. `TCP_NODELAY` was added too and
then measured to contribute *nothing* on top — the framing was all of it — so it stays only as
insurance and is not credited with the win. There is no two-write path left at all: the plain link uses
`writev` (one segment, no copy) and TLS assembles one buffer, because a fallback that wrote twice would
have left the 40 ms stall waiting for the first message big enough to reach it.

> The first version of that fix gave every connection a fixed 64 kB assembly buffer — 65 MB on a head
> holding a thousand players, for frames that are seventy bytes. `writev` copies nothing.

## And then the answer to the question

With a real baseline, chat load against the head:

| chatters | msg/s | head CPU | zone query p50 | p95 |
|---|---|---|---|---|
| 0 | 0 | ~0 % | 0.07 ms | 0.13 |
| 48 | 963 | 3.3 % | 0.06 ms | **5.14** |
| 96 | 1618 | **11.4 %** | **43.60 ms** | 47.10 |

A **600× degradation with the head at eleven per cent of one core**. It never runs out of CPU: it is
head-of-line blocking. The head's `PKT_CHAT` handler fanned every message to every connection it held —
other players, and also every zone and validator, which received a packet they do not handle and
dropped it — so the answer a player waits for arrives *behind* everyone else's conversation on the same
TCP stream. The probe read **74 chat packets per query** to find its own reply.

Chat now goes to `social_node`, which had the channels, the per-uuid rate limit, the ban list and the
subscriber fan-out all along, and which nothing was talking to. The client opens its own link there; the
head has no chat handler left. Same load, measured again:

| | head p50 | head CPU | a listening player | a NODE |
|---|---|---|---|---|
| chat through the head | 43.60 ms | 11.4 % | — | received all of it |
| chat through social | **0.05 ms** | **0.1 %** | 192 messages | **0** |

That last column is the part that nearly made things worse. A zone holds a link to the social node to
receive **bans**, and it drains that link *one message per tick* — so fanning chat down it would have
put a ban behind the entire backlog, which is a worse place for it than the head it just left. Chat is
sent only to connections that never announced themselves as nodes.

> Which needed a fix of its own: `sendAuth` returned early when no secret was configured, so in the
> default configuration **nothing ever announced itself** and the filter quietly did nothing. It now
> always sends the packet — that is the "I am a node" part — with the MAC, the part that proves it,
> zeroed when there is no secret. Found by measuring, not by reading.

> Also found on the way: the listen backlog was **10**. Ninety-six clients connecting at once — which is
> a restart, not an attack — and the kernel refused most of them.
