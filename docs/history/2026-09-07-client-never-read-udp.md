# The other half of the client (UDP never read)

- **Date:** 2026-09-07
- **Component:** client
- **Found by:** see below (moved verbatim from the README)

A player could connect, be routed to a zone, send their position — and stand in an empty world.

`DGS::Client` used its UDP socket to **send** and nothing else. `recvLoop` read the TCP link to the
head; `m_udp` appeared exactly once in `client.cpp`, inside `sendEntityUDP`. So `pollEntities()` and
`pollGhosts()` — which is what an engine renders other players from — were fed by nothing, because in a
real cluster the head routes entity transfers to **zones**, not to clients. The zone's broadcast, the
entire game plane that interest management and the AEAD sealing were built for, had no reader.

Measured against one live zone at one moment:

| | sent | received |
|---|---|---|
| the real `DGS::Client` | 60 transforms | **0 entities, 0 ghosts** |
| `fill_world`, a raw UDP socket on the same protocol | 320 transforms | **316 datagrams** |

The datagrams were arriving. Nobody read them. Same client, same zone, after the fix: **31 entities**.

Why it stayed invisible: every test that touches the client stands up its own fake and hands it an
entity over TCP, which pins the plumbing rather than the path. `tests/client_world_e2e.cpp` asks the
question a player would — *can I see anybody?* — with the counter-proof built in: a player 20 m away
must show up, one 4 km away must not. Without the second, the first would also pass on a zone shouting
everything at everybody, and it pins interest management from the only side that matters, the receiving
one.

> A third thing it pins, because it is a trap rather than a bug: **you hear yourself**. The zone echoes
> the sender's own entity back, so a game that spawns a remote avatar for every uuid it polls will
> duplicate its own player.

The reading runs on its own thread. The two sockets block independently — a quiet head must not delay
the world, and a quiet world must not delay a zone response — and the queue it fills is bounded, because
it is fed by the whole neighbourhood at 10 Hz and drained by a game that might be paused or loading.
