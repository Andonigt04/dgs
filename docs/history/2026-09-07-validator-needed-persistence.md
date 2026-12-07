# A second node that would not start (validator needed persistence)

- **Date:** 2026-09-07
- **Component:** validador_node
- **Found by:** see below (moved verbatim from the README)

`validador_node` did `return 1` if it could not reach the persistence node at start-up. Nothing
guarantees an order in a cluster — Kubernetes starts pods as it pleases, `docker compose up` starts
them all at once — and `tools/demo_cluster.sh` reproduced it **every single time**: persistence needs a
moment to reach Mongo, the validator gave up inside that window and died, and the cluster ran with no
anti-cheat at all and a validator log two lines long. Five of six processes alive, and the missing one
was the one that judges.

The rule the rest of the system already follows is written in `zone_node`: *a node must start, and keep
ticking, whether or not there is a database*. Persistence is where a validator FORWARDS accepted state;
losing it costs durability, not validation, and validation is what the process is for. It now starts,
says so on one line, and validates.

> Measured: with no persistence at all it comes up, announces `Persistence unavailable -> validating
> anyway, accepted state is NOT forwarded`, and keeps running. And **reconnection is not implemented** —
> if persistence appears later this node will not notice until it is restarted, which is why the demo
> script waits for persistence before starting it.
