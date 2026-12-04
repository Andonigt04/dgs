# The validator never started in a real cluster

- **Date:** 2026-09-04
- **Component:** validador_node
- **Found by:** probing something else: the validator's log stayed empty

## Problem
The validator sat blocked forever at start-up.

## Cause
It did a BLOCKING read for an initial `Command` and `return 1` if it did not arrive — and the head never sends one to an ordinary connection (the only `Command` is `Orchestrator::sendResizeCommand`, on a resize, without chunk sizes).

## Fix
Chunk size comes from the environment like every other node; a `Command` that does arrive may still override it.

## Where
`nodes/validador_node.cpp` (start-up)
