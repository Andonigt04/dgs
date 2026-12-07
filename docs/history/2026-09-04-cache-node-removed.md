# A node that was removed: cache_node

- **Date:** 2026-09-04
- **Component:** cache_node (removed)
- **Found by:** see below (moved verbatim from the README)

It existed for a good reason that stopped being true. Entity positions used to reach the validator over
**UDP**, and a TCP queue alongside it was meant to guarantee what UDP dropped: zones pushed entities in,
the validator pulled them out.

The protocol moved on. The zone talks to the validator over **TCP** with a `PKT_VALIDATE_REQ`
correlated by `requestId` and answered with a verdict — reliable, correlated, and with a circuit
breaker in front of it. No node has sent UDP to the validator for a long time; only tests do, and only
to measure behaviour under a degraded network. The remaining UDP hops are client↔zone position
streams, where a lost sample is superseded by the next one 50 ms later and reliability would actively
hurt (head-of-line blocking on a stream of positions).

Which left the queue with no job, three defects and no client:

- **no correlation** — the validator popped one entity per request, with no `requestId` and no way to
  return a verdict to the zone that owns it;
- **one FIFO shared by every zone**, which is the opposite of one-owner-per-entity;
- **`pop` before delivery, unbounded** — the entity left the queue before the send, so a validator that
  died took it with it, and nothing capped the queue's growth.

The last idea worth testing was to repurpose it as the validator's shared baseline, since `lastKnown`
is per-process: a restart or a second replica would then be judging against its own history. **Measured
before writing anything, and the idea was wrong**: a validator holding no state at all judges its very
first request correctly (a plausible move → verdict 1, a teleport → verdict 0), because the baseline
travels inside the `ValidateRequest`. `lastKnown` is only read on the UDP and raw-TCP paths, and those
have no sender.

So the node was deleted, along with its Dockerfile, its k8s manifests and its test. What it was built
to guarantee — that a transfer cannot be lost — is now guaranteed where the loss actually was: in the
handoff, one section down.
