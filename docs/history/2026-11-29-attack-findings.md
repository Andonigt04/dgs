# What fuzzing, Boofuzz and the scanners found

- **Date:** 2026-11-29
- **Component:** all nodes, images, k8s
- **Found by:** see below (moved verbatim from the README)

What they found, in the order they found it — each one is now a test:

- **`ZoneListResponse.count` came off the wire and was trusted** (libFuzzer, under a second): 0..255
  entries written into a 16-entry stack array. The head's side had the same bug from the other end —
  the 17th registered zone overflowed it — plus a `std::cout << uint8_t*` that read past the buffer
  looking for a NUL.
- **Five bytes killed the head** (Boofuzz, case 2): a frame holding only the byte `PKT_ZONE_QUERY`.
  The decoder threw — correctly — and nothing between it and the epoll loop caught it. Zone queries are
  open to players, so node authentication does not stand in front of it. The validator and the social
  node died the same way (`tests/malformed_e2e.cpp`, which sends every type truncated to every port).
- **Five bytes FROZE the head** (Boofuzz, case 703): a length prefix promising 2 bytes, one byte, and
  the connection held open. Every node read whole frames with a blocking `receive` inside its only
  loop; the head answered nobody for as long as that peer stayed connected. Every node now reads
  non-blocking into a per-connection `PacketFramer` (`include/dgs/event_loop.h`).
- **A head outage stopped the zone's broadcast.** The zone reconnected to the head with an unbounded
  `connect` + `sleep(3)` loop inside its tick. Invisible while a hung head's port completed TCP from the
  kernel backlog; TLS made it visible (`handoff_e2e` C saw 0 entities broadcast). Now a bounded attempt
  per retry period, with backoff, and the tick goes on.
- **TLS checked the CA, not the name.** Any certificate our CA signed was accepted as any node. The
  connector now requires the certificate to name the host it dialled (`tls_test` H, with its
  counter-proof). TLS 1.3 only; the context reloads rotated certificate files (`tls_test` I), which is
  what lets cert-manager issue 24 h certificates (`k8s/tls/`).
- **Four of the "undiagnosed" TLS failures were the harnesses**, not the nodes: fake servers that
  served one connection at a time (invisible over TCP, fatal once a handshake needs the listener inside
  `accept`), and a spare `TCPSocket` writing plaintext into another socket's TLS stream.
- **The validator's image could not start** (no `libssl3`); every container ran as root; the security
  group put the validator, persistence and the social node on the internet.
