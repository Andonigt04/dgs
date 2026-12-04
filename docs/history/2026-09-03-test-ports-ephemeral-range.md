# Test ports inside the ephemeral range

- **Date:** 2026-09-03
- **Component:** tests
- **Found by:** one flaky full run

## Problem
`net_degraded` could not bind 47502 because `reconnect_e2e` held it as the SOURCE port of a connection to 47453.

## Cause
Every e2e test listened on 47xxx, inside Linux's ephemeral range (`ip_local_port_range` 32768..60999); any client socket can be handed one as its source port, and `SO_REUSEADDR` does not help.

## Fix
Test ports in 21xxx (outside the range). The same reason later moved the cluster's own ports 424xx → 244xx (2026-11-29: a browser held 42434 and the head could not start).

## Where
`tests/*_e2e.cpp`
