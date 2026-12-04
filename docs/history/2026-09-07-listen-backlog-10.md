# A listen backlog of 10 refused restarts

- **Date:** 2026-09-07
- **Component:** network
- **Found by:** 96 clients connecting at once

## Problem
96 clients connecting at once: the kernel refused most of them. A connection storm is not an attack — it is a restart.

## Cause
`listen` backlog of 10.

## Fix
A larger backlog (a node that accepts in a loop empties it quickly).

## Where
`src/network.cpp` (`listen`)
