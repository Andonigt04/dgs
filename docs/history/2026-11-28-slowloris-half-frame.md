# Half a frame froze a node's whole event loop (slowloris)

- **Date:** 2026-11-28
- **Component:** head, social, persistence, validator (every epoll loop)
- **Found by:** boofuzz (`tools/fuzz/boofuzz_nodes.py`, case 703: `00 00 00 02 07`), confirmed by hand

## Problem
A connection that sent a length prefix and half a payload and then held the socket open froze the node for every other node and player, indefinitely, with no credentials needed. On the head, zone queries went unanswered for as long as the 5-byte peer stayed connected.

## Cause
The loop called `receive`, which reads a WHOLE frame and blocks until it has it.

## Fix
Each connection has its own `PacketFramer`: the loop reads what is there (`TCPSocket::receiveSome`, non-blocking), keeps the partial frame and dispatches only complete ones (`include/dgs/event_loop.h`, `drainFrames`).

## Guarded by
boofuzz job in `security.yml`; `metrics_test` slowloris case for the metrics exporter

## Where
`include/dgs/event_loop.h`, `nodes/*_node.cpp` main loops
