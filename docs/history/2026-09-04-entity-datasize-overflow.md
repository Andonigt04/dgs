# Remote stack overflow via EntityTransfer.dataSize

- **Date:** 2026-09-04
- **Component:** packet
- **Found by:** AddressSanitizer

## Problem
One crafted packet declaring `dataSize = 60000` (with the bytes behind it) wrote 60000 bytes past a stack `EntityTransfer`. Reachable over TCP (zone↔zone handoff) and UDP (client ingest) from an unauthenticated sender — remote code execution territory.

## Cause
`dataSize` came off the wire and went straight to `readRaw`, whose only guard is that the SOURCE has the bytes; it never knew `data` is 4096 long. `MAX_PACKET_SIZE` is 65536.

## Fix
`dataSize` is checked against `sizeof(data)` before reading.

## Measurements
ASan: "stack-buffer-overflow ... WRITE of size 60000" through that line.

## Guarded by
fuzz targets (`tests/fuzz/fuzz_packet.cpp`)

## Where
`src/packet.cpp` (`unpackEntityTransfer`)
