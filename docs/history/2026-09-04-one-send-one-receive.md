# One send is one receive (oversized message desynchronised the stream)

- **Date:** 2026-09-04
- **Component:** network (TCPSocket)
- **Found by:** see below (moved verbatim from the README)

`TCPSocket::send` writes a 4-byte `htonl` length prefix and `TCPSocket::receive` reads exactly one
message with `recvAll`. That is why every node can decode a packet straight out of a read instead of
accumulating a stream. Nothing tested it, and the one place the contract broke took the rest of the
connection with it.

**A message too big for the reader's buffer used to desynchronise the connection permanently.**
`receive` returned `-1` *without consuming the payload*, so the next call read four bytes from the
middle of that payload and took them for a length. Measured with a 277-byte message sent into a
256-byte reader followed by three ordinary ones:

```
read -1     the oversized one, correctly refused — but its bytes are still in the stream
read -1     four bytes of payload read as a length
read 255    <- 255 BYTES OF GARBAGE HANDED BACK AS A VALID PACKET
read -1
```

The three innocent messages behind it were lost, and a node would have decoded arbitrary bytes as a
typed packet. Now the payload is consumed and discarded: one message is lost and the stream stays in
step — the same probe gives `-1 24 24 24`, the three chats intact and in order. A length beyond
`MAX_PACKET_SIZE` cannot be skipped safely (those bytes may not exist, and the peer may be hostile), so
it is reported as a dead connection and the caller's existing teardown runs.

`tests/socket_framing_test.cpp` pins all of it. Reverting the fix takes it to **2 OK · 3 FAILED**.
