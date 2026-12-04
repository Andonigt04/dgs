# The zone's validator circuit breaker never worked

- **Date:** 2026-09-03
- **Component:** zone_node
- **Found by:** probing the zone↔validator link with a silent arbiter

## Problem
Five separate faults in the same mechanism:
1. **Dead code:** `cbState` was never set to 1 (open), so `circuitBreakerOk()` could never return false and the head never learned the arbiter stopped answering. With the validator accepting and silent for 9 s, the zone kept reporting "ok".
2. **Trip counter never reset:** `cbOpenCount` only grew; 3 timeouts over the whole process life exhausted it FOREVER and the node fell through to fail-open and reconnected in a loop. 11 unanswered validations in a row and the head still saw `state = 1`.
3. **No half-open:** nothing set `validated` back to true, so a validator that recovered was never used again (`state = 0` forever). A breaker that cannot close is a fuse.
4. **Stuck in the accept queue (2026-09-04):** a `connect` landing in a listening socket's accept queue succeeds even if nobody accepts; `validated` stays true, every `send` fails silently, the breaker stays OPEN for ever (`reqSent` frozen at 67, `state = 2` at t = 20, 25, 30 s in 2 of 3 runs).
5. **Reconnect storm:** it reconnected on EVERY timeout with an unbounded `connect`, plus a `sleep(3)` (three seconds with no metrics, heartbeat or broadcast). With the arbiter accepting but never answering: 11 reconnections in 9 s filled the validator's accept queue and the TWELFTH blocked ~2 min — during which the head received no metrics at all.

## Cause
See each item.

## Fix
Breaker opens after `CB_MAX_OPEN` CONSECUTIVE failures, a good verdict closes it and resets the counter, a half-open probe re-dials periodically, a breaker open past its window is also a reason to re-dial ("connected" ≠ "working"), and reconnects are bounded and spaced without sleeping on the tick.

## Where
`nodes/zone_node.cpp` (validator link, circuit breaker)

## Why connect needs a deadline
A blocking `::connect` against a service that LISTENS but does not accept (a full accept queue — what an overloaded node has) does not fail: the kernel drops the SYN and retries for ~127 s (`tcp_syn_retries` = 6). Probe: backlog 10, nobody accepting — the first 11 connects take 0.1 ms each and the TWELFTH was still blocked after 50 s. A refused connect (RST) returns fast, which is why "validator switched off" tested fine and this stayed invisible.
