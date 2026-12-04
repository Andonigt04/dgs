# bytesTx counted plaintext, not the wire

- **Date:** 2026-09-04
- **Component:** network
- **Found by:** review after enabling encryption

## Problem
With encryption on, the bandwidth metric under-reported by 28 bytes per datagram.

## Cause
`bytesTx` counted the PLAINTEXT size.

## Fix
`udpWireSize(size)` gives what the payload actually costs on the wire, and the metric uses it.

## Where
`include/dgs/network.h`
