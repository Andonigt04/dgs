# A node died when a peer hung up (SIGPIPE)

- **Date:** 2026-09-03
- **Component:** all nodes
- **Found by:** running nodes outside CTest

## Problem
Started from a shell, systemd, Docker or `dgs run`, every node died the first time a peer disconnected.

## Cause
Writing to a socket whose other end has closed raises SIGPIPE, whose default action kills the process. No node ignored it. The suite stayed green because every test calls `signal(SIGPIPE, SIG_IGN)` before `fork()`, and a child inherits an ignored disposition — so under CTest the nodes survived.

## Fix
Every node calls `std::signal(SIGPIPE, SIG_IGN)` at start-up. A closed peer is an ordinary event: `send` returns EPIPE and the reconnect paths handle it.

## Measurements
Same binary, same environment: parent ignoring SIGPIPE → ran the full 6 s; ordinary parent → exit 141 (128 + SIGPIPE) within seconds of the head closing.

## Guarded by
Every forking test ignores SIGPIPE too (`tests/validator_e2e.cpp` was missing it until 2026-12-04: it died with SIGPIPE in CI/TLS instead of reporting a failed check).

## Where
`nodes/*_node.cpp` (start of `main`)
