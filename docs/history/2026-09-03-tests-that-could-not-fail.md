# Tests that could not fail

- **Date:** 2026-09-03
- **Component:** tests, CI
- **Found by:** review of CI

## Problem
`thread_pool_test`, `logger_test` and `ping_pong` were scripts, not tests:
- thread_pool: enqueued 10 tasks that printed, slept 100 ms and returned 0 — green even if the pool dropped every task;
- logger: wrote 10 entries, slept and returned 0 without reopening the file; it also wrote to `server_logs.csv` in the cwd in APPEND mode, so rows piled up between runs;
- ping_pong: needed a server started by hand and returned 0 even when nothing arrived.

CI ran them as `timeout 5 ./x || true`: verdicts thrown away.

Later (2026-09-04): thread_pool's concurrency check asserted that more than one thread id appeared over 500 trivial tasks — a SCHEDULING OUTCOME, not a pool property. It went red under load; pinning the process to one core reproduced it 40/40.

## Cause
No assertions; CI ignoring exit codes.

## Fix
Each asserts what the component promises: the pool's destructor drains the queue and workers run concurrently (a barrier of `kWorkers` threads — deterministic even on one core); the logger writes the header and every entry in order with its fields (own file, removed first); ping_pong starts the head itself, retries the port, checks the echoed uuid/chunk and has a counter-proof (an entity outside the zone must not come back). CI runs `ctest` with no `|| true`.

## Where
`tests/thread_pool_test.cpp`, `tests/logger_test.cpp`, `tests/ping_pong.cpp`, `.github/workflows/ci.yml`
