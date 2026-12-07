# A node that would not start (validator waited for a Command)

- **Date:** 2026-09-04
- **Component:** validador_node
- **Found by:** see below (moved verbatim from the README)

`validador_node` did a **blocking read for an initial `Command` from the head and `return 1` if it did
not arrive** — and the head does not send one to an ordinary connection. The only `Command` anywhere in
the system is `Orchestrator::sendResizeCommand`, on a resize, and it did not even carry chunk sizes:
it built `DGS::Command cmd;` **uninitialised**, so `chunkSize*` and `addr` would have gone on the wire
as whatever was on the stack — straight into the field the validator was waiting for.

So in a real cluster the validator never came up. It sat blocked on that read with an empty log, which
is exactly how it looked while I was probing something else and wondered why it answered nothing.

It takes its chunk size from the environment now, like every other node, and still accepts a `Command`
that overrides it if one arrives within `VALIDATOR_COMMAND_MS`. A node must not depend on a message
nobody sends. (And `sendResizeCommand` is zero-initialised.)
