# Every client had its own world clock

- **Date:** 2026-09-07
- **Component:** client, engine
- **Found by:** review of the engine's time

## Problem
Two players who started the game five minutes apart were in two different worlds: one at noon, one at midnight, watching different storms.

## Cause
The engine's `m_simulationTime` starts at 0 and accumulates local frame `dt`; orbits (so planet rotation, day/night), weather fronts and tides are all analytic functions of it.

## Fix
The login hands out an anchor (epoch, rate, server clock reading); each client advances the same number at the same rate from the same origin, measured with a steady clock. Later (2026-11-29) the world_node took over the clock (`DGS::WorldClock`, min-RTT Cristian estimator).

## Where
`src/client.cpp`, `include/dgs/world_clock.h`
