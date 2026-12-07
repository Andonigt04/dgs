# What writing the stress test found

- **Date:** 2026-11-29
- **Component:** zone_node, validador_node
- **Found by:** see below (moved verbatim from the README)

Writing it found real bugs, each fixed and each measured by the per-phase histograms: the zone read ONE
message from the head per tick (handoff acks piled up, retries looped) and one validator verdict per
tick; a blocking UDP receive turned "drain the queue" into "follow the traffic" (UDP phase p99 33 → 2 ms);
the whole N×M broadcast went out in one tick and its snapshot was re-sealed every tick (now built once
per period, spread over the ticks and sent with `sendmmsg`); ghost deltas at 60 Hz for clients that
look 10 times a second; `ValidateRequest` carried the raw 4.2 KB struct; and a zone re-adopted players
it had just handed off (6 handoffs per crossing → 1).
