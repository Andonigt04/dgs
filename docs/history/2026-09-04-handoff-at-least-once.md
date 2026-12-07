# Handing an entity over (lost entities, client never triggered handoff, zeroed Stats)

- **Date:** 2026-09-04
- **Component:** zone_node, client
- **Found by:** see below (moved verbatim from the README)

An entity crossing a zone border used to be able to **vanish**. `checkAndTransfer` wrote the reassign
and the state to the head and then erased the entity **unconditionally**, ignoring both `send`
results. Three ways for it to end up owned by nobody:

- the head is down or reconnecting — the writes fail, the entity is erased anyway;
- the head cannot route the chunk (`targetFD == -1`) — it drops the reassign right there, in silence;
- the forward to the new owner fails — same silence.

Afterwards no zone owned it, no counter had moved, and the last line in the log was `Transferring...`.
This was never a UDP problem: that hop is TCP and always was. It was an ignored error and a missing
acknowledgement.

The handoff is **at-least-once** now. `EntityReassign` carries an `ack`: `0` is the request, `1` means
*routed, you may let go*, `2` means *no zone covers that chunk, keep it*. The ceding zone holds the
entity — owned, simulated, broadcast — until it is told `1`, and re-sends on a throttle
(`HANDOFF_RETRY_MS`) until then. The failure mode changed from "the entity disappears" to "the entity
lingers in the wrong zone for a moment", which is visible, recoverable, and bounded by the ordinary
lease.

`tests/handoff_e2e.cpp` drives the three cases against a real `zone_node`, and each is the others'
counter-proof: with `ack=1` the zone must **release** (otherwise "the entity stays" would also pass on
a zone that never hands anything off), with `ack=2` it must **keep**, and with the head killed
mid-handoff the entity must still be there — and the handoff must complete once the head returns.
Reverting the fix turns exactly those two cases red.

> The test's own first version was wrong in a way worth recording: it watched the zone's broadcast
> with a 5-second TTL, so an entity erased a moment after the window opened still read as present.
> The counter-proof caught it — with the fix reverted, that phase stayed **green**. It was measuring
> "was it there at some point" rather than "is it there now".

## And then nobody ever asked for one

All of the above was correct, tested, and **unreachable from the shipped client**.

Only the OWNER can start a handoff: `checkAndTransfer` walks the entities a zone owns and cedes the
ones whose chunk has left its bounds. So the crossing has to be reported to the zone you are leaving.
`handoff_e2e` does exactly that — it sends the out-of-bounds chunk to the zone that owns the entity —
which is why it passes.

The old `Client::sendTransform` did the opposite. On a chunk change it asked the head **first** and sent the
next datagram to the new zone, so the previous owner never heard the player had left. It simply
stopped receiving updates and the lease GC dropped them a few seconds later. Measured with the real
client, a real head and two real `zone_node`s, walking a player from chunk 0 into chunk 1:

| | |
|---|---|
| `out of bounds. Transferring` | **0** |
| `handoff ACKED` | **0** |
| `promoted to real` | **0** |

Nothing was broken. Nothing was reached. And the consequence is worse than a missing log line: with no
handoff, **no server-side state moves**. The new zone rebuilds the entity from the client's own
datagram, which quietly makes the client the source of truth for its own stats at every border it
crosses — in a system whose whole third layer exists to stop exactly that.

The client now **announces**: it keeps reporting to the zone it is leaving, carrying the new chunk,
for `ZONE_ANNOUNCE_MS` (300 ms — six datagrams at 20 Hz, so losing one to UDP does not lose the
handoff), and only then asks the head. Authority moves when the servers agree it has, not when the
client decides. `tests/client_handoff_e2e.cpp` measures the whole chain through the real `DGS::Client`
and its counter-proof is a player who never crosses, who must cause none.

> `client_e2e` had pinned the old order — *"moving to another chunk DOES re-query the head"* — and it
> was green throughout. A test can hold a contract in place long after the contract became the bug.

## Two more packets that contradicted the last one

Found while writing that test, both silent, both in the same family (this is historical context; the
current client API is `sendState(...)`, which carries position/rotation and an opaque payload in one
call):

- **The old `sendTransform` sent a zeroed `Stats`.** The zone's S1 filter allows `maxSpeed * dt + 1 m` and
  believes the most recent packet, so `maxSpeed` was 0 and the 1 m of slack was the only thing letting
  anyone move: about **20 m/s at 20 Hz**, for every player in the engine. Anything faster was discarded
  without a word — indistinguishable from packet loss. The old `sendStats` could declare a speed and the very
  next transform erased it.
- **The old `sendStats` and `sendInventory` sent a zeroed position**, teleporting the player to the origin of
  their chunk. S1 rejected them, correctly, so declaring stats was itself unreliable.

The client now carries state through one `sendState(...)` call, and phase C of `client_handoff_e2e`
measures the speed-declaration case: a player who declares 400 m/s gets 16+ of 20 fast steps accepted,
one who declares nothing gets 18 of 20 **rejected**.

> That check is a comparison rather than a zero on purpose. S1 measures `dt` from the **arrival time**
> of consecutive datagrams, so when packets bunch — which they do the moment the machine is busy — two
> updates 9 m apart can arrive 1 ms apart and the allowance collapses to the slack no matter how fast
> the player is entitled to go. Idle: 0 of 20 rejected. Under the full suite: 8 of 20. That jitter
> sensitivity is S1's own, and it is still there.
