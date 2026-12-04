# The login's keys were thrown away

- **Date:** 2026-09-07
- **Component:** client
- **Found by:** wiring per-session UDP keys

## Problem
Per-session UDP keys "worked" but no client ever had one.

## Cause
The client checked the login's status code and nothing else, discarding the body — the only authenticated exchange in a session.

## Fix
`Client::applyLoginKeys` reads the session, UDP key and group key. A missing/malformed field falls back to the group key from the environment.

## Where
`src/client.cpp`
