# An oversized frame desynchronised the connection for ever

- **Date:** 2026-09-04
- **Component:** network
- **Found by:** `socket_framing_test`

## Problem
A 277-byte message into a 256-byte reader followed by three ordinary ones: the three were lost AND one read returned 255 bytes of garbage presented as a valid packet.

## Cause
`receive` returned -1 WITHOUT consuming the payload, so the next call read a length from the middle of it.

## Fix
A length that does not fit (or exceeds MAX_PACKET_SIZE) means the stream is finished: reported as a close so the caller tears down and reconnects.

## Guarded by
`socket_framing_test`

## Where
`src/network.cpp` (`receive`)
