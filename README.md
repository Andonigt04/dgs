# DGS — Distributed Game Server

A high-performance distributed game server in **C++17**, aimed at large scale of objects.
Microservices over **epoll** (Linux), TCP/UDP, Kubernetes orchestration, and a real-time anti-cheat
**validator**. The design motto is *"one owner per data type"*: every entity has a single owner that
simulates it, and the rest of the world sees it as a *ghost*.

## Why this exists

DGS is written to be watched while it works. The point is a pair of eyes on the world: the engine's
**debug client** (`<game> --debug-client`, in haruka-cpp) connects to the head, draws every zone as a
box, and fills it with the entities that are actually moving — real ones as points, ghosts as hollow
boxes, anything a zone does not cover in red. You do not
reason about splits, handoffs and traffic; you see them, and the features that stayed are the ones that
showed in that window.

That watchability is the demo: `tools/demo_cluster.sh` up, the debug client on a corner screen, and the
system introduces itself. What is left to complete is in [What is missing](#what-is-missing); why the
code is the way it is, in [docs/history/](docs/history/README.md).

---

## Architecture

The central idea is **ownership, not broadcast**: for each entity there is exactly one authoritative
node (the one holding the *lease*), and its neighbours project it as a ghost in the meantime. The
`validador_node` is the arbiter: the owner predicts, the validator confirms.

---

## Features

- **Authority handoff with leases** — every entity has an owner *until* (`entityOwnedUntil`),
  renewable (`ENTITY_LEASE_MS`). On expiry or reassignment, authority is handed over with
  `PKT_REASSIGN` and the new owner promotes it. No "two nodes simulating the same thing".
- **Ghost → real promotion with the edge cases resolved** — the entity a neighbour saw as a ghost is
  promoted to real when it takes the lease: (a) **without duplicating it** if we already held it, and
  (b) **without letting a stale ghost clobber a real entity** during the handoff (`zone_node.cpp:673`).
- **Owner-predicts / validator-arbitrates** — the owner predicts the movement and sends a
  `ValidateRequest` correlated by `requestId` (a per-sender seq → idempotency + anti-replay). The
  validator answers `ValidateAck` with a verdict and a weight. Latency is compensated with
  `radius = v·Δt + scale`.
- **Per-project rules module with a C ABI and `dlopen`** — each game ships its
  `lib<project>_rules.so` exporting `dgs_game_module_v1()`; the core delegates `step()` at a fixed tick
  over the entities it owns. Versioned ABI: if it changes, `dgs_game_module_v2()` is added and the core
  is not edited.
- **Determinism test by double `dlopen`** — `robust_test.cpp` loads the same `.so` **twice** (two
  instances with separate state), applies the same sequence of actions and compares `serializeRegion`
  **byte for byte**. That is real determinism, not a test comparing itself against itself.
- **Drain protocol** — `PKT_DRAIN`/`ZoneLifecycle` with `requestId` + ack: when a zone is degraded or
  reassigned, its state is drained before it is cut. **Reassignment on a failed metric** (P6): a zone
  that stops reporting health triggers `LIFECYCLE_REASSIGN` and a handoff to a healthy neighbour.
- **Load-based scaling** — the orchestrator calls the Kubernetes API to scale `zone-node` (HPA) when
  the RAM/CPU threshold is exceeded.
- **Delta compression** — `EntityTransfer.dataSize` serialises only the used bytes of `data[4096]`.
- **Dynamic chunk system** — `int32_t` coordinates plus a local `float` position (millimetre
  precision); chunk dimensions arrive from the head at start-up.
- **Terraform with a module per node** — `terraform/modules/{network,k8s,mongodb,zone_node,validador,
  social}/main.tf` + `terraform/main.tf`. Plus a **CLI** (`tools/dgs_cli.cpp`):
  `run/install/up/down/status/logs`, against the cluster or locally.
- **Social node** — `social_node` owns the **non-spatial** plane (guilds, parties, friends, bans,
  guild economy): the same one-owner rule, outside of space.
- **Anti-cheat by module** — validation uses the project's rules module (`validateMove`), not a fixed
  formula in the core.
- **Perception, not broadcast** — `include/dgs/perception.h`: a client is sent what it can SEE; what it
  can only HEAR arrives as anonymous sound points snapped to a cell (`PKT_SOUND_POINTS`), never as the
  entity, and what drops out of reach is announced once with `PKT_ENTITY_GONE`. A wall or an unscanned
  ship is not on the client's wire at all, so a wallhack has nothing to read.
- **Groups as one ownership unit** — `include/dgs/group.h`: objects JOINed together (a truck and its
  parts) are owned, simulated and handed off as ONE (`PKT_GROUP_HANDOFF`, routed by the root's chunk,
  up to `MAX_GROUP_MEMBERS`). Verbs `JOIN / SPLIT / CONTROL / RELEASE`. Nothing is "inside" anything:
  parts are components of the group.
- **Identity on every datagram** — with `DGS_UDP_MASTER` set, each session seals with its own key
  (HMAC of the master and the session id, which IS the account uuid), and the zone binds each uplink to
  the session that sealed it: a player can only speak for its own entity. TCP player ports take a signed
  ticket (`include/dgs/ticket.h`, `PKT_PLAYER_AUTH`).
- **Real login** — `login_node` (HTTPS, port 24443): scrypt-hashed accounts, per-IP and per-account
  throttling, and a login response carrying the session, its UDP key, the group key and the world clock.
- **Every link encrypted** — mutual TLS 1.3 on TCP when `DGS_TLS_CERT/KEY/CA` are set (the connector checks
  the peer names the host it dialled; handshake bounded by `DGS_TLS_HANDSHAKE_MS`); UDP sealed with
  AES-256-GCM, group key for the zone broadcast (sealed once per frame), per-session key for each uplink,
  adopted from the login ([history](docs/history/2026-09-04-udp-game-plane-encrypted.md), [TLS](docs/history/2026-09-04-tls-on-every-link.md), [keys](docs/history/2026-09-07-login-session-keys.md)).
- **Node authentication** — `DGS_CLUSTER_SECRET`: `PKT_AUTH` with nonce, timestamp and HMAC; a captured
  credential does not work twice. Unset = open, and every node says which on start-up ([history](docs/history/2026-09-04-node-authentication.md)).
- **Framing** — one `send` is one `receive` (4-byte prefix, one `writev`); an oversized message is
  consumed and dropped without desynchronising the stream ([history](docs/history/2026-09-04-one-send-one-receive.md), [Nagle](docs/history/2026-09-07-nagle-and-chat-on-head.md)).
- **Interest management** — a player is sent what is within `INTEREST_RADIUS_M` (0 = everybody), always
  their own entity; observers are never filtered ([history](docs/history/2026-09-04-interest-management-measured.md)).
- **At-least-once handoff** — `EntityReassign.ack` (0 request, 1 routed, 2 keep); the ceding zone keeps the
  entity until told `1`. The client keeps reporting to the zone it leaves for `ZONE_ANNOUNCE_MS` before
  asking the head; state travels in one `sendState(...)` ([history](docs/history/2026-09-04-handoff-at-least-once.md)).
- **World-owned entities** — `STATE_WORLD_OWNED` exempts an entity (a crate on the ground) from the lease
  GC; it is still broadcast, persisted and handed over ([history](docs/history/2026-09-07-world-owned-entities.md)).
- **Client receives the world** — `DGS::Client` reads the zone's UDP broadcast on its own thread into a
  bounded queue (`pollEntities`, `pollGhosts`); the zone echoes your own entity back ([history](docs/history/2026-09-07-client-never-read-udp.md)).
- **Chat by audience** — `LOCAL` by the zone (interest radius, ban list), `GUILD` by the social node to
  members only, `TRADE`/`GLOBAL` by the social node; nothing on the head ([history](docs/history/2026-09-07-chat-channels.md)).
- **Players ask, the social node decides** — friends (ask/accept/decline/remove), guilds (create, invite,
  ranks, kick, leave) and **the Law**: contracts between players, guilds and factions (a faction signs
  only through a node), with clauses that each carry their penalty and reward, signatures, a duration and
  a record that only grows (breaches, fulfilments). An alliance is a contract. The Law records; the game
  decides consequences. Templates are game data or written by guilds/players
  (`include/dgs/social_graph.h`, `include/dgs/law.h`). Each player is sent only its own corner of the
  plane ([history](docs/history/2026-12-18-social-graph-leak.md)).
- **Social state persists** — guilds with rank, friendships, bans and permissions stored and restored;
  state replayed to every subscriber; no subscribers until loaded (`SOCIAL_RESTORE_MS`) ([history](docs/history/2026-09-04-bans-survive-restart.md)).
- **Zones persist and restore** — the owner writes every `ZONE_PERSIST_MS` (10 s) what it holds the lease on,
  and reads its chunks once at start-up (`PKT_PERSIST_RANGE`), off the tick thread ([history](docs/history/2026-09-04-restoring-a-zone.md)).
- **Nodes start in any order** — the validator takes its chunk size from the environment and validates
  without persistence ([history](docs/history/2026-09-04-validator-waited-for-command.md), [second](docs/history/2026-09-07-validator-needed-persistence.md)).
- **Metrics everywhere** — every node serves Prometheus text (`include/dgs/metrics.h`, port 9464),
  including one histogram per phase of the zone tick (`dgs_zone_phase_{udp,val,head,sim,xfer,bcast,rest}_ms`)
  so "the tick is slow" comes with "and it is THIS part". Prometheus, Grafana and Falco in `k8s/`.

---

## Node Overview

| Node | Protocol | Default port(s) | Role |
|------|----------|-----------------|------|
| `head_server_node` | TCP | node 24424 · players 24434 | Orchestration, zone routing, zone queries, scaling hooks |
| `zone_node` | TCP + UDP | UDP 24425 (node TCP is local/ephemeral in current setup) | Entity simulation/leases, ghosts, handoffs, observer feed, zone broadcast |
| `validador_node` | UDP + TCP | UDP 24427 · TCP 24428 | Movement/action validation arbiter; forwards accepted state to persistence |
| `persistance_node` | TCP | 24429 | MongoDB entity state (upsert/read-back/range), async CSV log, social state persistence |
| `social_node` | TCP | node 24430 · players 24440 | Non-spatial plane: guilds/friends/bans/permissions/chat, contracts (the Law) |
| `world_node` | TCP | node 24431 · players 24441 | World clock and world description (`WorldInfo`) for zones/clients |
| `login_node` | HTTPS | 24443 | Accounts (scrypt), throttling, session/ticket issuance, world/group key bootstrap |
| `DGS::Client` (`src/client.cpp`, library) | HTTPS + TCP + UDP | — | Game-side client: login, zone discovery, UDP state, chat, actions, polling |

"Players" ports are served by `include/dgs/player_listener.h`: server-authenticated TLS, a fixed
packet allowlist, and handshake work off the node event loop. Node ports are for DGS node traffic.
All default DGS ports are in the 244xx range to avoid Linux ephemeral-port collisions.

---

## Technology Stack & Setup

### Summary

DGS is a C++17 distributed game-server stack built with CMake, running on Linux networking primitives (epoll, POSIX sockets, TCP/UDP), with optional MongoDB persistence, OpenSSL/TLS crypto, Docker/Kubernetes deployment assets, and a C-ABI rules plugin model. Most components are optional at runtime/build time: you can build and test core nodes without MongoDB, run without TLS/node auth, or deploy locally before using Kubernetes/Terraform.

| Area | Technology | Used for | Main setup |
|------|------------|----------|------------|
| Language/runtime | C++17, Linux/POSIX | Nodes, client library, tools, tests | Build on Linux with a C++17 compiler; epoll is Linux-specific. |
| Build | CMake ≥ 3.14, Ninja/Make, GCC/Clang | Configure/build targets, tests, sanitizers, fuzz | `cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j$(nproc)` |
| Networking | TCP/UDP sockets, epoll, custom packet framing | Node control plane, game UDP plane, player ports | Open 244xx ports as needed; run nodes with env vars/defaults. |
| Security/crypto | OpenSSL (`libssl`, `libcrypto`) | mTLS for TCP, AES-256-GCM UDP sealing, HMAC auth/tickets | Install `libssl-dev`; generate certs with `./tools/tls/make_certs.sh /tmp/dgs-tls`; set `DGS_TLS_*` / `DGS_CLUSTER_SECRET` / UDP key env vars. |
| Persistence | MongoDB + mongocxx/bsoncxx | `persistance_node`, entity/social durable state | Optional. Provide mongocxx (`CI: 3.11.0`, Docker base: `r4.0.0`), run MongoDB, set `MONGO_URI`/`MONGO_DB`. |
| HTTP/API | cpp-httplib (header-only, `third_party/`) | Login/API/client HTTP(S) helpers, fake login API | No external install; linked in CMake where needed. |
| Game rules | `dlopen`/`dlsym`, C ABI (`dgs_game_module_v1`) | Per-project validation/simulation rules | Build a `.so` exporting `dgs_game_module_v1()`; pass module path via node/tool args/env (e.g. `GAME_MODULE_SO`). |
| Containers | Docker, multi-stage Dockerfiles | Reproducible node images | `docker build -f docker/Dockerfile.base -t dgs-base .` then build node Dockerfiles. |
| Orchestration | Kubernetes manifests, minikube, cert-manager, RBAC/HPA/NetworkPolicy | Cluster deployment | Install kubectl/minikube/cert-manager; run `./k8s/deploy.sh` or apply manifests manually. |
| Infra provisioning | Terraform modules (`terraform/`) | Optional network/k8s/mongodb/node infra | `terraform init/apply` in `terraform/`; optional, not required for local/standalone runs. |
| Observability | Prometheus text metrics, Grafana, Falco | Node metrics, dashboards, runtime rules | Enable metrics ports/env as configured; deploy `k8s/monitoring` and optional Falco. |
| Quality/security CI | CTest, ASan/UBSan/TSan, libFuzzer, Boofuzz, testssl.sh, Trivy, Kubescape, Kyverno, gitleaks, toxiproxy | Regression, sanitizers, fuzzing, config/TLS/runtime checks | Use CMake options (`DGS_ASAN`, `DGS_TSAN`, `DGS_FUZZ`) and scripts under `tools/ci/`, `tools/fuzz/`, `tools/chaos/`. |

### Per-technology setup

#### C++17 / CMake

- **Purpose:** compiles all nodes, `dgs_client`, tools, and tests.
- **Requirements:** CMake ≥ 3.14, C++17 compiler, Linux for epoll-based runtime.
- **Setup:**
  ```bash
  sudo apt-get install -y cmake ninja-build build-essential libssl-dev pkg-config
  cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
  cmake --build build
  ```
- **Useful options:** `-DDGS_BUILD_NODES=ON|OFF`, `-DDGS_ASAN=ON`, `-DDGS_TSAN=ON`, `-DDGS_FUZZ=ON`, `-DCMAKE_PREFIX_PATH=<mongocxx-prefix>`.

#### OpenSSL / TLS / UDP crypto

- **Purpose:** mutual TLS for node TCP links, server-auth TLS for player ports, HMAC node/player auth, AES-256-GCM UDP sealing.
- **Requirements:** `libssl-dev` at build time; certificates/keys at runtime for TLS.
- **Local test cert setup:**
  ```bash
  ./tools/tls/make_certs.sh /tmp/dgs-tls
  export DGS_TLS_CERT=/tmp/dgs-tls/node.crt
  export DGS_TLS_KEY=/tmp/dgs-tls/node.key
  export DGS_TLS_CA=/tmp/dgs-tls/ca.crt
  ```
- **Notes:** TCP TLS is enabled only when cert/key/CA are all set. Player ports can use `DGS_PLAYER_TLS_CERT/KEY/CA`. UDP uses `DGS_UDP_KEY` (group) and `DGS_UDP_MASTER`/session keys for per-session uplink identity.

#### MongoDB / mongocxx (optional)

- **Purpose:** durable entity and social state in `persistance_node`.
- **Requirements:** MongoDB server + mongocxx/bsoncxx for building `persistance_node`.
- **Setup:**
  ```bash
  # MongoDB for local testing
  docker run -d --rm -p 27017:27017 mongo:7

  # Configure/build with mongocxx available
  cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH=/opt/mongocxx
  cmake --build build
  ```
- **Runtime env:** `MONGO_URI`, `MONGO_DB`. For tests: `MONGO_HOST`, `MONGO_PORT`, `DGS_REQUIRE_MONGO=1`.
- **Behavior when missing:** CMake skips `persistance_node` and Mongo-dependent tests if mongocxx is not found.

#### cpp-httplib

- **Purpose:** lightweight HTTP/HTTPS client/server support.
- **Setup:** vendored as header-only in `third_party/`; no package install required. OpenSSL support is enabled by CMake definitions/linking.

#### Rules module (`dlopen`)

- **Purpose:** game-specific rules/validation loaded by nodes without recompiling core.
- **Setup:** build a shared object exporting `dgs_game_module_v1()`; provide it to tools/nodes that load rules (for example validator/zone tests and local runs use `GAME_MODULE_SO`/CLI args depending on tool).
- **Check:** `tests/robust_test.cpp` validates determinism by loading the same module twice.

#### Docker

- **Purpose:** package node binaries with runtime dependencies.
- **Setup:**
  ```bash
  docker build -f docker/Dockerfile.base -t dgs-base .
  docker build -f docker/Dockerfile.head_server -t dgs-head-server:latest .
  # ...other docker/Dockerfile.<node> files
  ```
- **Notes:** base image is Ubuntu 22.04, installs build deps and mongocxx; runtime images run as non-root UID 10001 and expose node ports.

#### Kubernetes / minikube

- **Purpose:** deploy node workloads, services, RBAC, HPA, policies, monitoring.
- **Setup:**
  ```bash
  minikube start --driver=docker
  ./k8s/deploy.sh
  kubectl get pods -n dgs -w
  ```
- **Dependencies:** cert-manager CRDs/certs for TLS manifests; optional Kyverno/Falco/monitoring components. `k8s/deploy.sh` checks cert-manager and applies TLS before workloads.

#### Terraform (optional)

- **Purpose:** provision support infra (network, k8s cluster, MongoDB) and wire outputs for DGS deployment.
- **Setup:**
  ```bash
  cd terraform
  terraform init
  terraform apply
  ```
- **Notes:** optional by design; standalone/local/kubectl workflows do not require it. Credentials/config should come from environment/TF vars, not hardcoded secrets.

#### Observability & security tooling

- **Prometheus/Grafana:** metrics exposed by nodes (`include/dgs/metrics.h`), manifests under `k8s/monitoring/`.
- **Falco:** runtime rules under `k8s/security/`.
- **CI/security checks:** GitHub workflows in `.github/workflows/` run tests, sanitizers, fuzzing, TLS/config scans. Local helper scripts live in `tools/ci/`, `tools/fuzz/`, `tools/chaos/`.

---

## Project Structure

```
dgs/
├── include/dgs/
│   ├── types.h            # Shared structs, enums, packet IDs, wire caps
│   ├── packet.h           # Packet encoding/decoding
│   ├── network.h          # TCPSocket, UDPSocket, TLS, framing helpers
│   ├── client.h           # DGS::Client: login, zone discovery, sendState/action/chat, polling
│   ├── auth.h             # Node authentication (HMAC over cluster secret)
│   ├── event_loop.h       # Non-blocking packet framing for node loops
│   ├── game_module.h      # C ABI for per-project rules modules (dlopen)
│   ├── group.h            # Joined entities handed off as one unit
│   ├── logger.h           # Asynchronous CSV logger
│   ├── metrics.h          # Prometheus text metrics
│   ├── observer.h         # Read-only observer feed subscription
│   ├── orchestrator.h     # Zone topology, lifecycle, k8s scaling hooks
│   ├── perception.h       # SEEN/HEARD/NONE perception and sound/entity-gone packets
│   ├── player_listener.h  # Player-facing TLS ports with handshake offload
│   ├── thread_pool.h      # N-worker ThreadPool
│   ├── ticket.h           # Signed player tickets for TCP player ports
│   └── world_clock.h      # World time segment, sync packets, world info
├── nodes/
│   ├── head_server_node.cpp
│   ├── zone_node.cpp
│   ├── validador_node.cpp
│   ├── persistance_node.cpp
│   ├── social_node.cpp
│   ├── world_node.cpp
│   └── login_node.cpp
├── src/
│   ├── packet.cpp
│   ├── network.cpp
│   └── client.cpp
├── tests/
│   ├── auth_e2e.cpp              # Node authentication
│   ├── action_e2e.cpp            # Fail-closed action path
│   ├── client_*.cpp              # DGS::Client e2e (claims, clock, handoff, world, base)
│   ├── cli_test.cpp              # dgs CLI safety and behaviour
│   ├── dns_deadline_test.cpp     # DNS/connect deadline behaviour
│   ├── ghost_e2e.cpp             # Ghosts and authority handoff
│   ├── group_handoff_e2e.cpp     # Group/joint handoff
│   ├── handoff_e2e.cpp           # At-least-once border handoff
│   ├── head_routing_e2e.cpp      # Routing with two disjoint zones
│   ├── identity_e2e.cpp          # Session identity on the wire
│   ├── interest_e2e.cpp          # Interest management
│   ├── load_model.cpp            # Calibrated capacity projection (runs in CTest where registered)
│   ├── login_e2e.cpp             # Login node
│   ├── malformed_e2e.cpp         # Malformed/truncated packets do not kill nodes
│   ├── metrics_test.cpp          # Prometheus metrics
│   ├── net_degraded.cpp          # Degraded UDP path and false positives
│   ├── observer_e2e.cpp          # Read-only observer feed
│   ├── orchestrator_test.cpp     # Lifecycle, reassignment, lease eviction
│   ├── perception_*.cpp          # Perception rules and e2e
│   ├── persistence_e2e.cpp       # Persistence outage survival + live store/read
│   ├── place_action_e2e.cpp      # Place action through validator/server
│   ├── player_port_e2e.cpp       # Player-facing ports
│   ├── reconnect_e2e.cpp         # Reconnection and descriptor ownership
│   ├── restore_e2e.cpp           # Zone restore from persistence
│   ├── robust_test.cpp           # Double-dlopen determinism
│   ├── s1_jitter_e2e.cpp         # S1 jitter/bunched packets
│   ├── social_*.cpp              # Social/chat and persisted social state
│   ├── socket_framing_test.cpp   # One send is one receive
│   ├── spawn_parity_test.cpp     # Deterministic generation parity
│   ├── split_resize_e2e.cpp      # Zone resize/split handling
│   ├── thread_pool_test.cpp      # ThreadPool
│   ├── tls_test.cpp              # TLS confidentiality/identity/handshake deadlines
│   ├── udp_crypto_test.cpp       # UDP sealing and identity
│   ├── validator_e2e.cpp         # Validator arbiter e2e
│   ├── viewer_e2e.cpp            # Viewer/observer feed against a real zone
│   ├── wire_test.cpp             # Golden wire layout
│   ├── world_*e2e.cpp            # World clock/object/zone clock e2e
│   ├── zone_*.cpp                # Zone e2e, policy, clock
│   └── fuzz/                     # libFuzzer targets (packet, framer, auth)
├── tools/
│   ├── dgs_cli.cpp        # CLI: run/install/up/down/status/logs
│   ├── load_zone.cpp      # How many players one zone holds
│   ├── demo_player.cpp    # Synthetic crowd for a viewer
│   ├── demo_cluster.sh    # Two-zone local demo cluster
│   ├── fill_world.cpp     # Populate a live cluster through the head
│   ├── fake_login_api.cpp # Dev/test-only login stub (not for deployment)
│   ├── ci_test_summary.py # CTest JUnit -> job summary + annotations
│   ├── ci/                # Pinned CI/security helpers
│   ├── chaos/             # toxiproxy chaos checks
│   ├── fuzz/              # Boofuzz live-node fuzzing
│   ├── stress/            # stress_cluster.py and stress workflows support
│   └── tls/               # Local test certificate generation
├── terraform/
│   ├── main.tf
│   └── modules/{network,k8s,mongodb,zone_node,validador,social}/
├── docker/                # Dockerfile.base + one Dockerfile per node
├── k8s/                   # Kubernetes manifests
│   ├── namespace.yaml
│   ├── head-server/ login/ mongodb/ persistence/ social/ validador/ world/ zone-node/
│   ├── monitoring/        # Prometheus, Grafana, alert rules
│   ├── security/          # Falco rules
│   ├── policies/ network/ tls/
│   └── deploy.sh
└── third_party/
```

---

## Building

**Dependencies:**
- CMake ≥ 3.14
- GCC/Clang with C++17
- OpenSSL (`libssl-dev`)
- mongocxx driver — built and tested against **3.11.0** (with mongo-c-driver 1.30.2). Optional:
  without it every target except `persistance_node` is built, and `persistence_e2e` is not registered.
  Not packaged by every distribution; a local build works:
  `cmake -S . -B build -DCMAKE_PREFIX_PATH=<driver prefix>`

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(nproc)
```

Binaries land in `build/`.

---

## Tests

```bash
cd build && ctest --output-on-failure
```

Every test is registered with CTest and its exit status rules — none of them is wrapped in `|| true`.
They start the real nodes as child processes, drive them over the real protocol and assert on what the
nodes publish to the outside, never on their internals.

### The numbers, on the run's front page

CI writes a **job summary**: a table of every test with its verdict, time and check counts, the
text of any check that failed (no log to open), and the metrics the tests publish. The raw
`ctest.xml` is uploaded as an artifact for anyone who wants to compare two runs.

```bash
ctest --test-dir build --output-junit ctest.xml \
      --test-output-size-passed 1000000 --test-output-size-failed 1000000
python3 tools/ci_test_summary.py build/ctest.xml --title "Tests"
```

⚠️ **The two size limits are not optional.** CTest puts each test's output in the XML but clips it at
1024 bytes, from the end — exactly where a test prints its `== name: N OK · M FAILED ==` line and its
metrics. Without them `udp_crypto` arrived at the collector with `[This part of the test output was
removed…]` and not one figure.

A test publishes a number with `tests/metric.h`:

```cpp
dgsMetric("rtt_head_loopback", rttMs, "ms");   // METRIC rtt_head_loopback 0.115 ms
```

It sits **next to** the sentence the test already prints, and it decides nothing: the verdict stays
with the `check` that holds the threshold. A number that is published but cannot fail is a number you
can look at. The collector has a `--selftest` and runs as a test of its own (`ci_summary`) — a CI
parser with no test is the classic place where the panel says "all green" because the parser broke and
returned an empty list.

Two of them are worth calling out:

`robust_test` loads the rules module **twice** and demands that two instances with the same state emit
the same verdicts **and the same bytes** from `serializeRegion`. If the module used `rand()`, a wall
clock or global state, the test blows up.

`net_degraded` puts a user-space degrading proxy (loss, delay, reordering) in front of the validator
and measures **false positives on an honest player**. Every case carries a positive control: a
deliberate teleport is pushed through the same path and must come out flagged — otherwise a "0 false
positives" reading would be indistinguishable from "nothing is reaching the validator".

---

## Running Locally

Each node reads its configuration from environment variables. The defaults point at the Kubernetes DNS
names.

```bash
# HeadServer
./build/head_server_node

# ZoneNode (chunk range, in chunk units)
CHUNK_X_MIN=0 CHUNK_X_MAX=100 \
CHUNK_Y_MIN=0 CHUNK_Y_MAX=100 \
CHUNK_Z_MIN=0 CHUNK_Z_MAX=100 \
HEAD_SERVER_HOST=127.0.0.1 \
./build/zone_node

# Validator
HEAD_SERVER_HOST=127.0.0.1 PERSISTENCE_HOST=127.0.0.1 \
./build/validador_node

# Persistence
MONGO_URI=mongodb://localhost:27017 ./build/persistance_node
```

Or through the CLI (local or cluster):

```bash
./build/dgs_cli run zone_node CHUNK_X_MIN=0 CHUNK_X_MAX=10   # local
./build/dgs_cli up                                            # cluster (kubectl apply)
./build/dgs_cli status
```

### The whole thing, in one command

`dgs run` starts one of each node, and one zone cannot show the thing worth showing. For a demo — or
for looking at the system while it works — `tools/demo_cluster.sh` stands up **two** zones side by side
and sets the three variables that decide whether anything is visible:

```bash
./tools/demo_cluster.sh start     # head, persistence, validator, social, zone A (chunk 0), zone B (1..7)
./tools/demo_cluster.sh status
./tools/demo_cluster.sh stop
```

It prints what to run next: `fill_world` for the crowd, the engine's `--debug-client` for the panel, and a `tail` that
shows a handoff as it happens. The three variables are `INTEREST_RADIUS_M` (**0 by default = everybody
hears everybody**), `ENTITY_LEASE_MS` (3 s, which purges props) and `DGS_OBSERVE_TOKEN` (unset = the
zone refuses every observer). Zone A owns exactly one chunk so the first border a crosser reaches is a
**node** border, seconds in, rather than one of its own.

---

## Capacity

`tools/load_zone` ramps a real `zone_node` with real clients at 20 Hz until it stops keeping up, and
prints what gave way (`snap/s` = complete world snapshots each client receives; nominal 10). Loopback,
one machine: **one zone holds 64 players at its nominal tick**; with a 500 m interest radius and the
players spread out, **256 at 13 ms of a 100 ms tick**, and 1000-2000 served with `ZONE_UDP_DRAIN_MAX`
raised. The first wall is `ZONE_UDP_DRAIN_MAX` (256 datagrams per tick by default = 128 players at
20 Hz), then syscalls (`sendto` per datagram).

```bash
cmake -S . -B build -DDGS_LOAD_TESTS=ON
ctest --test-dir build -L load            # ~30 s
LOAD_MIN_N=1000 LOAD_HZ=20 LOAD_SPREAD_CHUNKS=100 LOAD_INTEREST_M=500 LOAD_DRAIN_MAX=4096 \
  ./build/load_zone ./build/zone_node ./build/stub_rules.so 1000 10
```

Not in CI (minutes, a thousand descriptors, and on a two-core runner they would measure the runner).
Measurements and how they were reached: [2026-09-04-capacity-measured.md](docs/history/2026-09-04-capacity-measured.md).

## Performance (GitHub Actions)

GitHub Actions also publishes performance/regression signals in the GitHub web UI: **Actions → workflow run → job/run Summary**. These are CI reports, not Prometheus runtime metrics.

| Workflow | What it measures | Where to see it | Main metrics |
|---|---|---|---|
| `ci.yml` | Test execution and regressions (Release/ASan/TSan/TLS jobs) | Job Summary + annotations | Per-test time, total time, checks OK/failed, failed checks, optional `METRIC <key> <value> [unit]` lines emitted by tests (`tests/metric.h`, parsed by `tools/ci_test_summary.py`) |
| `stress.yml` | Real-cluster capacity/correctness under load | Job Summary + artifact `dgs-stress-<scenario>` (`summary.md`, `results.json`, logs) | `players`, `handoffs acked`, `crossings`, `zone queries`, `still in the world`, `entities served`, `tick p99 (ms)`, `over budget`, `slowest phase (p99)`, `generator rate`, sustained players/verdict |
| `stress-curve.yml` | Degradation across fixed stages (keeps going) | Job Summary + artifact `dgs-curve` | Same stage metrics as stress, across configured player counts/payload/interest settings |

Notes:

- **Stress metrics meaning:** `tick p99` is zone tick tail latency against the 100 ms budget; `over budget` is the overrun ratio; `slowest phase` comes from `dgs_zone_phase_{udp,val,head,sim,xfer,bcast,rest}_ms`; `generator rate` shows whether the load harness kept up; `still in the world`/conservation catches dropped players.
- **Interpretation:** stress numbers are measured on a GitHub runner (single machine, loopback, runner limits). Use them for CI trend/regression; use `tools/load_zone` and the measured capacity section above for dedicated capacity measurements.
- **Correctness gate:** stress workflows fail on correctness problems (dead node, lost entities, missing handoffs), while reaching capacity is reported as a result.

---

## Persistence

One upserted document per entity (unique index on `uuid`, `updatedAtMs`, `stats` stored), read back with
`PKT_PERSIST_QUERY` / `PKT_PERSIST_RANGE`. A Mongo outage degrades the node instead of killing it.

```bash
podman run -d --rm -p 27017:27017 docker.io/library/mongo:7
./build/persistence_e2e_test                 # outage half + live half (restarts the node between write and read)
DGS_REQUIRE_MONGO=1 ctest --test-dir build   # a skipped live phase becomes a failure
```

Without a database the live half skips loudly; CI provides `mongo:7` and sets `DGS_REQUIRE_MONGO`. History: [2026-09-04-persistence-live.md](docs/history/2026-09-04-persistence-live.md).

## Filling a cluster that is already running

`load_zone` cannot do this. It stands up its own head, validator and zone, measures them and tears the
lot down — a benchmark that owns the world it measures, which is no use when you want sixty people in
a cluster you are already looking at.

`tools/fill_world` is the other half: it starts nothing and drives N players against a live head, the
way a client does. It **asks the head which zone each player belongs to**, and that is the point — a
filler with sixty sockets pointed at one UDP port populates the picture and hides the interesting part
of it, because nobody ever crosses anything.

```bash
FILL_SPREAD_CHUNKS=8 FILL_CHUNK_BASE=50 FILL_CROSSERS=2 ./build/fill_world 32
```

```
fill_world: 32/32 players placed by the head · 8 chunks from 50 · 2 crossers
  t= 19s  sent 672/s (target 640) · received 21785 · zone queries 40
```

It prints the rate it **achieved**, not the one it intended: a filler that cannot keep up is showing a
world that is not the one you think you are recording, and that looks identical to a zone dropping
people.

To see interest management do anything, the players have to be spread out and `INTEREST_RADIUS_M` has
to be set — it is **0 by default, meaning everybody hears everybody**. With 64 players over 8 chunks,
measured here: egress 2.67 → 0.17 MB/s and loop 28 808 → 1 980 µs.

---

## Stress testing in CI

`tools/stress/stress_cluster.py` starts a real cluster — head, N zones in a row on X, validator, world,
per-session UDP keys on — and drives it with `fill_world` processes (128 players each), **every player
crossing zone borders** at 150 m/s. For each stage it reports handoffs acknowledged, crossings, players
still in the world (each one checks its OWN echo, so a lost player is a real loss and not a duplicate
hiding it), the zone tick p99, the share of ticks over the 16.7 ms budget, the slowest tick phase and
whether the generator kept its rate (a harness-bound row says nothing about the cluster).

| Workflow | When | What |
|---|---|---|
| `.github/workflows/stress.yml` | every push to `main`, nightly, by hand | ramp doubling until the first limit; two scenarios in parallel: **worst-case** (4 zones, everybody sees everybody) and **realistic** (8 zones × 200 m, 200 m interest radius) |
| `.github/workflows/stress-curve.yml` | by hand | fixed stages (default `50,200,2000,20000,200000`), every stage measured (`--keep-going`), payload per update (`--data-bytes`, default 1 KB) |

It fails only on correctness — a dead node, lost players, no handoff while crossing — and reports
capacity instead of enforcing it. On a 12-core laptop (all loopback): worst case 64 players clean,
realistic 128 players crossing with 128/128 kept and 0.01 % ticks over budget; with 1 KB of payload the
curve bends between 50 and 200. Past a few hundred players one box runs out (loopback packets per
second, sockets): those stages measure the MACHINE, and a stage that cannot get its sockets is recorded
as "does not fit", not run. 20 000 players need the cluster distributed and the generators elsewhere.

Bugs it found while being written: [2026-11-29-stress-test-findings.md](docs/history/2026-11-29-stress-test-findings.md).

## Watching it run

The picture is drawn by the ENGINE, not by this repo: any Haruka game started with
`--debug-client [host[:port]]` skips the game and the scene and shows the cluster instead — zone boxes,
entities as points (coloured by the zone that owns them), ghosts (a neighbour's projection of something
it does not own) as hollow boxes, and anything sitting in a chunk no zone covers in red. No planet, no
sky, no water: lines only, so it starts at once and shows only what the feed says. What it knows comes from `DGS::Observer`
(`include/dgs/observer.h`), which IS here and is tested headless: `tests/observer_e2e.cpp` runs the
class, threads and all, against a real `zone_node`.

It watches through a **read-only subscription**: `PKT_OBSERVE` over UDP, which adds it to a zone's own
observer registry. It is not a client — an observer never gets a uuid, never takes a lease and never
becomes an entity — and the subscription is a lease, so a closed window stops costing the zone
bandwidth. `tests/viewer_e2e.cpp` and `tests/observer_e2e.cpp` drive all of that headless against a real `zone_node`.

**It is authenticated, and it has to be.** This feed is every entity's position ten times a second,
which is exactly what a wallhack wants. The zone requires the shared secret in `DGS_OBSERVE_TOKEN` and **fails closed** — with none configured there
are no observers at all, so forgetting to set it cannot leave the feed open. The token is compared
without returning early on the first wrong byte, and authenticated observers are capped
(`OBSERVER_MAX`, default 8) because each one multiplies a zone's egress by a whole extra client.

The honest limit: the token travels in clear inside the datagram. This closes *"anyone who can reach
the port"*, not *"anyone who can read the wire"* — on an untrusted path it is sniffable and replayable.
The answer to that is DTLS or a private network for the observer plane (see **What is missing**).

Both numbers on the debug client's panel are live, and they mean different things:

- **RTT** — the round trip of the observer's own HELLO (`PKT_OBSERVE` → `PKT_OBSERVE_ACK`, one
  probe per zone every ~2 s). It crosses the zone's socket under the crowd's real traffic, so it rises
  when a zone saturates — but it is the observer's probe, not a player's link (the cluster publishes no
  per-player latency; a real client measures its own via `Application::networkLinkStats`).
- **FEED** — the real traffic: every entity datagram the zones broadcast is counted per zone in a ~1 s
  window (dat/s and kB/s). That is what the clients generate; each zone's line in the panel shows its own
  dat/s next to its live entity count.

Parentheticals, because the picture is not the whole story: the crowd that produces that FEED is
`fill_world`, which does **not** log in (it talks directly with the group key), so the numbers are real
traffic of the same shape without the auth path; the feed is sealed, so the observer needs `DGS_UDP_KEY`
matching the zones' or it decodes garbage (a rejected observer shows as "RECHAZA" on the zone's line:
`DGS_OBSERVE_TOKEN` wrong or unset); the demo runs `INTEREST_RADIUS_M=0`
(everyone hears everyone — what makes the numbers interesting and the zone loop cost ~28 ms at 64
players); and the RTT probe ticks on the observer's 2 s lease cadence, so it is a floor for the demo,
not a throughput benchmark.

```bash
export DGS_OBSERVE_TOKEN=$(head -c 24 /dev/urandom | base64)   # same value for zones and debug client
export DGS_UDP_KEY=demo-group                                  # same value for zones, crowd and debug client

# a world with something in it
./build/head_server_node &
CHUNK_X_MIN=0 CHUNK_X_MAX=100 CHUNK_Y_MIN=0 CHUNK_Y_MAX=100 CHUNK_Z_MIN=0 CHUNK_Z_MAX=100 \
CHUNK_SIZE_X=1000 CHUNK_SIZE_Y=1000 CHUNK_SIZE_Z=1000 ZONE_UDP_PORT=24420 \
HEAD_SERVER_HOST=127.0.0.1 GAME_MODULE_SO=./build/stub_rules.so ./build/zone_node &

./build/demo_player 127.0.0.1 24420 8 &   # eight entities walking in circles
DGS_CHUNK_SIZE=1000 ../Survival/build/Survival --debug-client 127.0.0.1:24434
                                           # WASD/QE fly · right mouse look · F frame all · G ghosts
```

The debug client needs a game built with `-DHARUKA_NETWORK=ON`. `DGS_CHUNK_SIZE` (default 1000)
has to match the zone's `CHUNK_SIZE_*`, because chunk size is not on the wire — the head only hands it
to the nodes in their initial `Command`. `DGS_UDP_KEY` is not optional on the observer: the feed plane is
sealed with the group key, and an observer without it sends an unsigned HELLO the zone drops and parses
the sealed broadcast as garbage — an empty picture, no reprimand.

---

## Deploying to Kubernetes (minikube)

> Set `DGS_CLUSTER_SECRET` on **every** node or on none. A half-configured cluster is one where the
> unconfigured nodes still accept anybody, which is the worst of both: the operator believes it is
> closed and it is not. `k8s/zone-node/deployment.yaml` carries the secret block, commented, with the
> `kubectl create secret` line to go with it.

```bash
minikube start --driver=docker
./k8s/deploy.sh
kubectl get pods -n dgs -w
```

The HeadServer uses a `ServiceAccount` with a `Role` limited to *patching* the `zone-node` Deployment,
so it can scale nodes through the Kubernetes REST API when the load threshold is exceeded
(`RAM > 80%`).

---

## Coordinate System

A two-level world space, to reach galactic scale with millimetre precision:

```
global position = chunkIndex * chunkSize + localPos

chunkIndex  → int32_t   (chunk grid)
chunkSize   → float     (sent by the head at start-up, e.g. 1500.0)
localPos    → float     (sub-chunk offset)
```

Chunk sizes travel in the head's initial `Command` and are used as **metres** everywhere downstream
(`chunkX * chunkSizeX + pos[0]`), on both the client and the server, so the two predictions agree.

Zone bounds are defined per node as `[chunkXMin, chunkXMax] × [chunkYMin, chunkYMax] ×
[chunkZMin, chunkZMax]`.

---

## Anti-Cheat

The owner predicts the movement and asks for validation; the validator arbitrates:

```
radius = (maxSpeed × Δt) + SCALE + (LATENCY_COM × maxSpeed)
```

If the reported position falls outside the `radius`, the packet is discarded and the event is logged.
The validation itself (`validateMove`) is executed by the **project's rules module** loaded through
`dlopen`, not by a fixed formula in the core.

Samples arriving below a minimum interval (`VALIDADOR_MIN_DT_MS`, default 5 ms) are neither judged nor
used to update the baseline. That is the defence against UDP reordering: an old sample arriving after a
newer one carries a large distance and a near-zero `dt` — the exact signature of a teleport. Not updating the baseline is the other half: a cheater flooding closely spaced samples buys no
distance, which `net_degraded` verifies with a flood of 20 jumps of 100 m at 1 ms apart.

---

## Environment Variables

| Variable | Default | Used by |
|----------|---------|---------|
| `HEAD_SERVER_HOST` | `head-server` | zone_node, validator |
| `HEAD_SERVER_PORT` | `24424` | zone_node, validator |
| `PERSISTENCE_HOST` | `persistence` | validator |
| `PERSISTENCE_PORT` | `24429` | validator |
| `VALIDADOR_UDP_PORT` | `24427` | validator |
| `VALIDADOR_TCP_PORT` | `24428` | validator |
| `VALIDADOR_MIN_DT_MS` | `5` | validator (minimum-dt discard, anti-reordering) |
| `MONGO_URI` | `mongodb://mongodb:27017` | persistence |
| `MONGO_DB` | `dgs_persistance` | persistence (so a test does not touch live data) |
| `MONGO_HOST` / `MONGO_PORT` | `127.0.0.1` / `27017` | persistence_e2e (where to find a live database) |
| `DGS_REQUIRE_MONGO` | _(unset)_ | persistence_e2e, restore_e2e (turns the live-phase skip into a failure) |
| `ZONE_PERSIST_MS` | `10000` | zone_node (write-through period; 0 disables it) |
| `HANDOFF_RETRY_MS` | `1000` | zone_node (spacing between re-sends of an un-acked handoff) |
| `INTEREST_RADIUS_M` | `0` (= tell everyone everything) | zone_node (how far a player is told about) |
| `LOAD_SPREAD_CHUNKS` | `0` (= one chunk) | load_zone (spread the synthetic players over N chunks) |
| `ZONE_RESTORE` | _(unset = on)_ | zone_node (`0` starts with an empty world) |
| `ZONE_RESTORE_MS` | `2000` | zone_node (deadline for the restore answer) |
| `ZONE_RESTORE_MAX` | `1024` | zone_node (cap on entities asked for; the node caps at 4096 anyway) |
| `SOCIAL_RESTORE` | _(unset = on)_ | social_node (`0` starts with an empty social plane) |
| `SOCIAL_RESTORE_MS` | `2000` | social_node (deadline for the restore answer) |
| `DGS_CLUSTER_SECRET` | _(unset = ports open)_ | every node (shared secret for node authentication) |
| `DGS_TLS_CERT` / `DGS_TLS_KEY` / `DGS_TLS_CA` | _(unset = plain TCP)_ | every node (mutual TLS; all three or none) |
| `PLAYER_PORT` / `SOCIAL_PLAYER_PORT` / `WORLD_PLAYER_PORT` | 24434 / 24440 / 24441 (0 = off) | head / social_node / world_node: the **player port** (`include/dgs/player_listener.h`) — server-authenticated TLS, handshakes off the event loop, and a fixed packet list (head: zone query + zone list; social: chat + social requests; world: time request). Node packets there are ignored even with the cluster secret. Game clients connect HERE; the node ports are DGS-only |
| `DGS_PLAYER_TLS_CERT` / `DGS_PLAYER_TLS_KEY` | _(unset = the node's `DGS_TLS_CERT/KEY`)_ | the certificate a player port presents — one for the PUBLIC name players dial (clients check the name) |
| `DGS_PLAYER_TLS_CA` | _(unset = `DGS_TLS_CA`)_ | game client: the CA it verifies the nodes' player ports against (it presents no certificate) |
| `PLAYER_HANDSHAKE_MS` / `PLAYER_HANDSHAKES` | 2000 / 64 | player port: deadline per TLS handshake, and how many may run at once (beyond that a new connection is closed) |
| `DGS_TLS_HANDSHAKE_MS` | `5000` | every node (deadline for a TLS handshake, both directions) |
| `DGS_UDP_KEY` | _(unset = plain UDP)_ | zone, clients, debug client (group key: the broadcast) |
| `DGS_UDP_MASTER` | _(unset)_ | servers only (derives per-session uplink keys) |
| `DGS_UDP_SESSION` / `DGS_UDP_SESSION_KEY` | _(unset = group key)_ | a client's own session id and its 64-hex key |
| `ZONE_ANNOUNCE_MS` | `300` | client (how long a crossing player keeps reporting to the zone it leaves) |
| `VALIDATOR_COMMAND_MS` | `500` | validador_node (how long it looks for an initial `Command`) |
| `API_HOST` | `api` | client |
| `API_PORT` | `8080` | client |
| `HTTPS_ENABLE` | _(unset)_ | client |
| `CHUNK_X/Y/Z_MIN/MAX` | `0 / 100` | zone_node |
| `ENTITY_LEASE_MS` | `3000` | zone_node (per-entity lease duration) |
| `GHOST_TTL_MS` | `3000` | zone_node (ghost projection TTL) |
| `VALIDATOR_RETRY_MS` | `2000` | zone_node (spacing between validator reconnects) |
| `VALIDATOR_RETRY_MAX_MS` | `30000` | zone_node (cap of the reconnect backoff) |
| `VALIDATOR_CONNECT_MS` | `500` | zone_node (connect deadline, keeps the tick from freezing) |
| `ZONE_TICK_US` | `100000` | zone_node (tick period; the loop is fixed-period, not fixed-pause) |
| `ZONE_UDP_DRAIN_MAX` | `256` | zone_node (datagrams drained per tick, so a flood cannot starve it) |
| `DGS_OBSERVE_TOKEN` | _(unset → observers refused)_ | zone_node, engine `--debug-client` |
| `OBSERVER_LEASE_MS` | `5000` | zone_node (an observer must re-subscribe to keep being fed) |
| `OBSERVER_MAX` | `8` | zone_node (cap on authenticated observers) |

---

## Attacking it on purpose

Everything below runs on every push to every branch (`.github/workflows/ci.yml`, `security.yml`);
the tools are pinned by version and sha256 in `tools/ci/install_tools.sh` rather than pulled through
GitHub Actions tags, because a tag can be moved and a hash in this repository cannot.

| what | how | gate |
|---|---|---|
| the suite, plain / with mutual TLS / under ASan+UBSan / under TSan | `ci.yml` | every test; ASan fails on a report from ANY process (`log_path`), nodes included |
| the decoders, the framer, node auth | libFuzzer + ASan/UBSan (`tests/fuzz/`, `-DDGS_FUZZ=ON`) | 60 s per target per push, 200 s on a PR, 20 min weekly |
| the live nodes over their real ports | Boofuzz (`tools/fuzz/boofuzz_nodes.py`) against an ASan cluster | every node alive and the head still ANSWERING after every case |
| the TLS of a real node | `testssl.sh` (`tools/ci/testssl_node.sh`) | no HIGH/CRITICAL |
| links failing under a running zone | toxiproxy (`tools/chaos/toxiproxy_chaos.py`) | the zone keeps broadcasting through latency, a stalled validator and a dead head, and reconnects |
| static analysis | clang-tidy (`.clang-tidy`: analyzer + bugprone + cert, every enabled check an error) | zero findings |
| secrets | gitleaks over the whole history, and on staged changes (`.pre-commit-config.yaml`) | zero |
| Dockerfiles, k8s, Terraform | Trivy config/fs/image, Kubescape, Kyverno policies offline | no HIGH/CRITICAL; NSA/MITRE ≥ 80 %; every manifest admitted |

What these found, each now a test: [2026-11-29-attack-findings.md](docs/history/2026-11-29-attack-findings.md).

---

## What is missing

- **The login does not hand out the CA, and the player ports have no per-connection rate limit.**
  `login_node` authenticates for real now, but a client still has to be given the cluster's CA some
  other way to verify the player ports, and a connection that floods a player port is bounded only by
  the packet list, not by a rate.
- **No game currently serialises meaningful entity payload through `Client::sendState(..., data, size)`.** The path exists end to end — the client carries an opaque payload, the zone keeps it, and `dataSize == 0` means "unchanged" rather than "empty" — but no shipped game fills it with real state yet.
- **A player who only listens does not hear their guild.** The social node learns which uuid is behind
  a connection from the chat that connection SENDS — which is what the protocol already carries — so a
  player who has never spoken is unknown, and an unknown connection is not given a guild's
  conversation. Erring towards silence is deliberate (the alternative leaks), but the real answer is an
  identify packet the client sends on connecting, and that is not written.
- **`TRADE` and `GLOBAL` still go to every player.** Only `GUILD` is filtered by membership. There is
  no party channel at all: the social node keeps party state and `ChatChannel` has no value for it.
- **A payload cannot be CLEARED.** `dataSize == 0` now means "unchanged", which is what makes an
  inventory survive movement — and it leaves no way to say "mine is empty now". Nothing needs it today;
  it would need a signal of its own.
- **A full payload does not fit in one datagram.** `MAX_ENTITY_DATA` is 4096 bytes, so an entity
  carrying a full inventory is a ~4.2 kB UDP datagram: over a typical 1500-byte MTU, it fragments, and
  a single lost fragment loses the whole thing. Untested, because nothing sends one yet.
- **UDP replay is not prevented.** A captured datagram can be re-sent inside its lifetime; the
  validator's minimum-dt discard and S1 are what handle that today.
- **S1 measures `dt` from the arrival time of consecutive datagrams**, so its allowance
  (`maxSpeed * dt + 1 m`) collapses to the slack whenever packets bunch up — which they do the moment
  the machine or the network is busy. Measured on an idle box: 0 of 20 legitimate fast steps rejected.
  Under the full test suite: 8 of 20. Nothing in the system compensates for it, and a player on a
  jittery connection is punished for their link rather than for their speed. Flooring `dt` at the tick
  interval, or trusting a client timestamp bounded by the server's, would both work; neither is done.
- **The TLS handshake is still synchronous inside `accept()`.** Bounded (`DGS_TLS_HANDSHAKE_MS`, 5 s),
  but a peer that opens a TCP connection and never starts the handshake still costs a node's loop up to
  that long, once per connection. The frame reads no longer block (see *Attacking it on purpose*); the
  handshake needs the same treatment (a non-blocking state machine per connection).
- **The server certificate's identity is checked; the client's is not.** A connector verifies the
  peer is the host it dialled; a listener accepts any certificate the CA signed, so a compromised
  zone's certificate is still accepted by the validator as a *client*. Authorising by role (which
  certificate may send which packets) is not done.
- **`socket_framing` cannot run with TLS on** — it injects a corrupt length with a raw `::send`
  underneath the record layer, a plain-TCP property. Every other test runs both ways; the persistence
  tests need a plain socket to probe Mongo, so the TLS CI job has no database.
- **MongoDB has no authentication** in the manifests, and `MONGO_URI` carries no credentials. The
  NetworkPolicy lets only `persistence` reach it; that is the only thing standing in front of it.
- **It has never run on more than one machine.** Every number here is loopback on one box. The k8s and
  terraform manifests are checked statically (Trivy, Kubescape, Kyverno offline) but have not been
  exercised against a real cluster, and the Terraform has never met an AWS account.
- **The TLS and TSan CI jobs are red** (29-11-2026): every other job passes on GitHub — build and
  tests, ASan, images (built, scanned, pushed and Cosign-signed on `main`), Security, stress, CodeQL —
  but these two fail on the runner (Ubuntu 22.04, gcc 11, OpenSSL 3.0) and pass locally (TLS) or
  cannot be built locally (TSan). The test steps now publish each failed test and its sanitizer
  verdict as job ANNOTATIONS, so the next run says which one without a login to read the log.
- **Groups hand off at most `MAX_GROUP_MEMBERS` (8) objects** — a bigger assembly does not move as one.
- **One head.** Every handoff and zone query goes through a single, single-threaded head; with
  thousands of players crossing borders it is the next thing to give. Several heads, and how they
  split the world, are not designed.

---

## License

MIT
