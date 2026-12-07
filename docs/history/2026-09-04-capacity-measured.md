# Capacity, measured (zone load ramp, 1000/2000 players)

- **Date:** 2026-09-04
- **Component:** zone_node, tools/load_zone
- **Found by:** see below (moved verbatim from the README)

`tools/load_zone` ramps a real `zone_node` with real clients at 20 Hz until it stops keeping up, and
prints what gave way. `snap/s` is the rate of complete world snapshots each client actually receives;
nominal is 10 (the 100 ms tick), and it falling is the zone losing the ability to keep its players
current. Loopback, one machine, no validator in the path:

```
     N  served   sent/s   want/s  snap/s  MB/s cli  MB/s out  lat p50  lat p95     loop
     1       1       20       20    10.2     0.001      0.00       40       42      98us
     2       2       40       40    10.2     0.001      0.00       43       45     107us
     4       4       80       80    10.2     0.003      0.01       45       47     229us
     8       8      160      160    10.2     0.005      0.04       48       49     602us
    16      16      320      320    10.2     0.010      0.16       49       50    1995us
    32      32      640      640    10.2     0.020      0.65       11       50    7139us
    64      64     1280     1280    10.2     0.041      2.60       46       47   27970us
   128     128     2560     2560     8.4     0.067      8.57       47       74  113992us
```

**One zone holds 64 players at its nominal tick, and at 128 it is late but no longer collapsing.**

The first version of this table was measured before the broadcast honoured `dataSize`, and the
difference is the reason the section exists:

| N | snap/s | egress MB/s | latency p95 | loop |
|---|---|---|---|---|
| 32 | 10.2 → 10.2 | 43.66 → **0.65** | 62 → 50 ms | 8670 → 7139 µs |
| 64 | 10.2 → 10.2 | 174.65 → **2.60** | 100 → 47 ms | 31565 → 27970 µs |
| 128 | **5.6 → 8.4** | 381.44 → **8.57** | **2148 → 74 ms** | 122322 → 113992 µs |

The zone sends every entity to every client, so egress grows as N². Each datagram used to be a whole
`EntityTransfer` — **4160 bytes, of which 4096 are the `data[]` payload that is almost always empty** —
because the UDP paths memcpy'd the struct instead of using `Packet::pack`, which has honoured
`dataSize` all along on the TCP paths. The format was never missing; the hot path was bypassing it.
An entity with no payload is now **62 bytes instead of 4160, 67×**, measured end to end at the far side
of a real zone by `tests/viewer_e2e.cpp`. At N=64 that is 2.6 MB/s out of a zone instead of 175, and
0.3 Mbit/s down per client instead of 21 — the difference between "needs a datacentre link" and "works
on a domestic line".

## 1000 players, and twice the load

Measured, not projected (25-09, 16 cores, loopback). Players spread with a 500 m interest radius,
`ZONE_UDP_DRAIN_MAX` raised to 4096, harness sending every datagram it aimed for, so the rows are the
zone's and not the harness's. All three served **every** player without losing one:

| | served | snap/s | loop | egress | lat p95 |
|---|---|---|---|---|---|
| 1000 @ 20 Hz · 100 chunks | 1000/1000 | 8.9 | 68.8 ms | 5.53 MB/s | 95 ms |
| 1000 @ 40 Hz · 100 chunks (twice the **rate**) | 1000/1000 | 8.9 | 70.7 ms | 5.52 MB/s | 36 ms |
| 2000 @ 20 Hz · 300 chunks (twice the **people**) | 2000/2000 | 6.9 | 107.6 ms | 5.86 MB/s | 142 ms |

**Doubling the client rate costs the broadcast nothing** (68.8 → 70.7 ms): the zone broadcasts at its
own tick, not the client's. Doubling the *population* is what hurts, and it hurts as N² — 2000 needs
three times the spread to stay near budget and still ends over it.

⚠️ **The wall you hit first is neither bytes nor N².** `zone_node` drains at most
`ZONE_UDP_DRAIN_MAX` datagrams **per tick** (256 by default) — 2560/s for the whole zone, which is
**128 players at 20 Hz, or 64 at 40 Hz**, whatever the spread or the interest radius. With the
default, 1000 clients send eight times what the zone can take out of the socket and the rest queues
in the kernel. It is suspicious that this ceiling lands exactly where the old capacity table started
falling behind, but that has not been separated from the N² cost — the runs above raise the cap, so
they do not answer it.

```bash
cmake -S . -B build -DDGS_LOAD_TESTS=ON
ctest --test-dir build -L load            # the three rows above, ~30 s
# or by hand, any population:
LOAD_MIN_N=1000 LOAD_HZ=20 LOAD_SPREAD_CHUNKS=100 LOAD_INTEREST_M=500 LOAD_DRAIN_MAX=4096 \
  ./build/load_zone ./build/zone_node ./build/stub_rules.so 1000 10
```

They are **not** in CI: they take minutes, want a thousand file descriptors, and on a two-core runner
they would measure the runner. `tests/load_model.cpp` contains the calibrated projection model for
these measurements; it is useful as a sanity model, but it is not currently registered as a CTest in
`CMakeLists.txt`, so treat `tools/load_zone` / stress workflows as the measured paths.

**The remaining wall is syscalls, not bytes.** Loop time barely moved (31.6 → 28.0 ms at N=64) while
the bytes fell 67×, and it is almost exactly proportional to the number of DATAGRAMS: 6.8 µs each at
N=64 (4096 of them), 7.0 µs at N=128 (16384). At 128 players the tick spends 114 ms of its 100 ms
budget in `sendto`. Batching them (`sendmmsg`) or sending each client only what is near it — interest
management, which this does not have — is where the next factor lives. That is measured, not done.

Getting to any of these numbers first required fixing the tick itself: it ran at **4.6 Hz, not 10**, at
every population including a single idle player, because its per-tick blocking waits stacked to
~220 ms — and the node's own `performance` metric reported 211 µs of work, so nothing in its telemetry
could ever show it. One `poll` over its sockets plus a fixed-period tick took it to 10.2 Hz and player
latency from 142 ms to 44. `tests/viewer_e2e.cpp` pins the rate so it cannot rot back.
