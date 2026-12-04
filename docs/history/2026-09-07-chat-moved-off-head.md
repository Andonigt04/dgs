# Chat on the head blocked zone queries

- **Date:** 2026-09-07
- **Component:** head_server_node, social_node
- **Found by:** load measurement on loopback

## Problem
The head had a chat handler that fanned every message out to EVERY connection it held — players, and also every zone, validator and social node (which dropped it) — with no channel, rate limit, ban check or ordering, on the same thread that routes handoffs and answers zone queries.

## Cause
Head-of-line blocking, not CPU: a player's zone-query reply arrived behind everyone else's conversation in the same TCP stream (the probe had to read 74 chat packets per query to find its reply).

## Fix
Chat removed from the head. It belongs to `social_node`, which already had channels, per-uuid rate limit, ban list and subscriber fan-out. The client talks to it directly.

## Measurements
Zone query latency against chat load on the same head (loopback):

| chatters | msg/s | head CPU | query p50 |
|---:|---:|---:|---:|
| 0 | 0 | ~0% | 0.07 ms |
| 48 | 963 | 3.3% | 0.06 ms (p95 already 5.1 ms) |
| 96 | 1618 | 11.4% | 43.60 ms |

A 600× degradation with the head at 11% of one core.

## Where
`nodes/head_server_node.cpp`, `nodes/social_node.cpp`

## Client side
The client got its own TCP link to the social node (`m_social`) instead of sending chat through the head.
