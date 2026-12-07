# Bans that survive a restart

- **Date:** 2026-09-04
- **Component:** social_node, persistance_node
- **Found by:** see below (moved verbatim from the README)

`SocialState` was a plain local variable: every guild, ban, friendship and permission lived only in
that process. The node *did* send its deltas to the persistence node — its own comment calls that node
*"source of truth for bans/guilds"* — and that node understood nothing but entities and dropped them
without a word. The consequence was concrete: **restarting the social node unbanned every account.** A
moderator's decision, undone by an operator restarting a service.

Three things had to be true, and the third only became visible once the first two existed:

1. **persistence stores the social plane** — guild membership *with its rank*, friendships, and
   account state (ban deadline, reason, permissions), one upserted document per fact so a delta never
   needs a read-modify-write. **Parties are deliberately not stored**: they are session-scoped, and
   pretending they survive would be worse than losing them. Nor is `SOCIAL_ZONE_UPDATE`, which is
   routing rather than state.
2. **the social node asks for it back** on start-up, and applies it through the same code paths a live
   delta goes through, so there is no second implementation of the rules free to disagree with the
   first.
3. **state is replayed to whoever connects.** It never was: bans were broadcast at the instant they
   happened and never again, so a zone that started afterwards — or reconnected, or was scaled up —
   served a banned account happily. Without this, restoring state into memory changes nothing in the
   world.

And the node **does not accept subscribers until its state has loaded**. Serving during that window
means telling a zone "nobody is banned", and it also meant applying live deltas through a persistence
socket that was not connected yet — measured: the ban reached neither the database nor the subscriber.
Connections wait in the listen backlog. It is bounded: past `SOCIAL_RESTORE_MS` + 1.5 s the node starts
serving anyway and says plainly that its state may be incomplete, because a database that never answers
must not keep the social plane offline for ever.

> Two side effects worth recording, because both were the readiness gate doing its job. `social_e2e`'s
> fake persistence never answered the state query — a stub that stays silent is a database that never
> answers, so the node correctly waited out its deadline and that test's 1.5-second expectations
> expired first; the fake speaks the protocol now, and an empty answer is still an answer. And when
> that check failed, `social_e2e` unpacked the packet it had *not* received, threw `Packet read
> overflow` out of `main` and **aborted**: every later check silently never ran and the output ended in
> a core dump instead of a verdict. It only unpacks what arrived now.

`tests/social_persist_e2e.cpp` separates the mechanisms so a pass says *which* one works: a subscriber
on the same live node hears a ban issued before it arrived (replay, no database involved), then the
node is killed and a **new process** must still announce it (store + restore). Its counter-proof is an
account that was never banned, which must not be announced to anyone. With `SOCIAL_RESTORE=0` the live
replay stays green and only the restart phase goes red — exactly the separation the phases promise.
