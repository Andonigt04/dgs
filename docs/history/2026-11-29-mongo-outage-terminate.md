# A MongoDB outage killed the persistence node

- **Date:** 2026-11-29
- **Component:** persistance_node
- **Found by:** review

## Problem
The first entity that arrived while MongoDB was down killed the whole persistence node.

## Cause
The Mongo call throws when the database does not answer, and nothing caught it → `std::terminate`.

## Fix
The call is in a `try`: the node keeps accepting and serving, and the loss is recorded.

## Where
`nodes/persistance_node.cpp` (entity write)
