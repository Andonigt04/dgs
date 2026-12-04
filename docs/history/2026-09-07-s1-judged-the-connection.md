# S1 judged the connection, not the speed

- **Date:** 2026-09-07
- **Component:** zone_node
- **Found by:** measurement under load

## Problem
Honest steps were rejected depending on how busy the SERVER was. Also two back doors:
- `dt <= 0` — four datagrams read in the same millisecond give dt = 0 and skipped the filter entirely; since the reference advances with each accepted one, sixty steps in a row move a player 300 m in a millisecond. No protocol knowledge needed: just don't sleep between sends.
- `dt > 2 s` — wait three seconds and teleport anywhere.

## Cause
`maxDist = maxSpeed * dt + 1 m` with `dt` measured between the ARRIVALS of two datagrams. When packets bunch up (busy machine or network), two arriving 1 ms apart get `maxSpeed * 0.001 + 1 m` for a step the player took over 50 ms.

## Fix
A token bucket in metres: it fills at `maxSpeed` m/s of real time and each accepted step spends its distance. A burst of four packets spends what filled during the 200 ms of silence before it. The bucket is CAPPED (half a second — what the old formula granted for a half-second gap), so standing still for 10 s does not bank 10 s of teleport. Both back doors disappear: no time passed → no margin.

Follow-up the same day: updating the baseline assigned the whole struct, resetting `budgetM` to zero on every accepted packet — undoing the fix (measured: the same 12 vs 6 as before). The budget is now preserved.

## Measurements
0 of 20 legitimate steps rejected on an idle machine, 8 of 20 under the full suite — same player, same movement.

## Where
`nodes/zone_node.cpp` (`s1Check`, baseline update)
