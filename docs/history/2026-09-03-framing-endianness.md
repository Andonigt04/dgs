# Two incompatible TCP framings (endianness)

- **Date:** 2026-09-03
- **Component:** packet
- **Found by:** review against haruka-cpp's vendored copy

## Problem
A `PacketFramer` fed from a real node's stream read every length byte-swapped: a 34-byte packet announced 570425344 (> MAX_PACKET_SIZE), so the framer declared the stream corrupt and resynchronised for ever.

## Cause
`toFramed()`/`PacketFramer` lived only in the vendored copy in `haruka-cpp/external/dgs/` and used LITTLE-ENDIAN, while `TCPSocket::send` writes the prefix with `htonl`. The only users round-tripped against themselves, where any order agrees.

## Fix
Network byte order (`htonl`) everywhere.

## Guarded by
`socket_framing_test`, `fuzz_framer`

## Where
`include/dgs/packet.h`
