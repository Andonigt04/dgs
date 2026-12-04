# The validator silently dropped truncated datagrams

- **Date:** 2026-09-04
- **Component:** validador_node
- **Found by:** `net_degraded` experiment

## Problem
A proxy truncating at 2048 bytes produced datagrams the validator dropped without a word, while every counter upstream reported success — a whole experiment discarded in silence.

## Cause
Recognition required an EXACT size match.

## Fix
Recognition is by type byte; a decode that fails is logged.

## Guarded by
`net_degraded`

## Where
`nodes/validador_node.cpp` (UDP receive)
