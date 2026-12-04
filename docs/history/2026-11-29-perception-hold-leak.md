# Perception kept sending positions from behind the wall

- **Date:** 2026-11-29
- **Component:** perception
- **Found by:** `perception_e2e`

## Problem
For 200-300 ms after the module said "not seen", the zone kept sending fresh positions from behind the wall — the very leak perception exists to stop (A was sent B at 700, on the far side).

## Cause
The hold kept SENDING the target for `holdMs`.

## Fix
The hold delays the `gone`, not the hiding: no new position leaves once hidden; the client keeps it frozen for `holdMs`, then removes it (so a target flickering at a corner does not churn).

## Guarded by
`perception_e2e`

## Where
`include/dgs/perception.h`
