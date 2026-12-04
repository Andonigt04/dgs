# TLS froze the cluster: poll ≠ application data

- **Date:** 2026-09-04
- **Component:** network (TLS)
- **Found by:** first time TLS was switched on

## Problem
The validator connected to the head, polled, saw "readable", and hung for ever with an empty log while the zone waited on it.

Follow-ups (2026-09-07):
- `pending()` said "no data" for a closed connection, so nodes never called `receive` and never got their 0: `zone_node` logged "Connection with HeadServer lost" instead of "HeadServer closed the connection" (orderly-close branch unreachable with TLS).
- `receive` with TLS did not report a peer that simply died as a close (`bytes == 0`), which the zone's head-reconnect keys on: `reconnect_e2e` went red with TLS on.
- `pending()` flipped O_NONBLOCK on and off around the peek — a race as soon as a second thread touched the descriptor.

## Cause
`poll` and TLS disagree both ways: OpenSSL can hold decrypted bytes the kernel no longer reports, and the kernel can report bytes that are not application data (TLS 1.3 `NewSessionTicket` after the handshake), so a blocking read waits for bytes that never come.

## Fix
`pending(fd)` asks OpenSSL (buffered plaintext, or a non-blocking peek that processes tickets). EOF counts as readable. A dead peer is reported as a close. The descriptor is non-blocking from the handshake on.

## Guarded by
TLS CI job, `reconnect_e2e`

## Where
`src/network.cpp` (`pending`, `receive`, `tlsIsClosed`)
