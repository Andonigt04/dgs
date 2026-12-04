# Idle zones were told to split (tx/rx ratio)

- **Date:** 2026-09-07
- **Component:** orchestrator (head)
- **Found by:** measurement

## Problem
A zone with one player and a 0.02 ms tick was told to split, repeatedly, until it hit the one-chunk floor. This is what caused the splits that looked like the load signal working.

## Cause
`txEWMA > 0 && txEWMA/(rxEWMA+1) > 4`: a zone's egress/ingress ratio is disproportionate BY DESIGN (one transform in per player, the world out to all), and an idle zone sending only metrics against rx ≈ 0 scores in the hundreds.

## Fix
The ratio only counts above an absolute egress floor of 1 MB/s (64 players cost 2.67 MB/s before interest management, 0.17 MB/s after: 1 MB/s is above a healthy busy zone and below the pathological one).

## Where
`include/dgs/orchestrator.h` (`evaluateServer`)
