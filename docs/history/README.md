# History

Why the code is the way it is: problems found, how they were found, what was measured before and
after, and which test guards each fix. Code comments say what the code does and link here for the why.

One file per problem, named `YYYY-MM-DD-topic.md`, so `ls` sorts them by date. The date is when
the fix was committed (from `git blame`) unless a closer date was known.

Each file has: **Problem · Cause · Fix · Measurements · Guarded by · Where**.

| Date | Problem | Component |
|---|---|---|
| 2026-09-03 | [chunkSize documented as km, used as metres](2026-09-03-chunk-size-units.md) | game_module ABI, stub_rules |
| 2026-09-03 | [Two threads read the client's head socket](2026-09-03-client-two-readers-one-socket.md) | client |
| 2026-09-03 | [strncpy past a std::string's buffer](2026-09-03-client-zone-addr-strncpy.md) | client |
| 2026-09-03 | [Two incompatible TCP framings (endianness)](2026-09-03-framing-endianness.md) | packet |
| 2026-09-03 | [The logger lost everything on shutdown](2026-09-03-logger-member-order.md) | logger |
| 2026-09-03 | [currentReplicas drifted negative and disabled merge/failover](2026-09-03-orchestrator-replica-count-drift.md) | orchestrator (head) |
| 2026-09-03 | [A node died when a peer hung up (SIGPIPE)](2026-09-03-sigpipe-kills-nodes.md) | all nodes |
| 2026-09-03 | [TCPSocket reconnection: rule of three and receive() == 0](2026-09-03-tcpsocket-rule-of-three.md) | network, zone_node |
| 2026-09-03 | [Test ports inside the ephemeral range](2026-09-03-test-ports-ephemeral-range.md) | tests |
| 2026-09-03 | [Tests that could not fail](2026-09-03-tests-that-could-not-fail.md) | tests, CI |
| 2026-09-03 | [ThreadPool wrote `stop` outside the mutex](2026-09-03-thread-pool-stop-race.md) | thread_pool |
| 2026-09-03 | [The zone read one UDP datagram per tick](2026-09-03-udp-one-datagram-per-tick.md) | zone_node |
| 2026-09-03 | [UDP reordering looked like teleports](2026-09-03-udp-reorder-false-violations.md) | validador_node |
| 2026-09-03 | [The zone's validator circuit breaker never worked](2026-09-03-validator-circuit-breaker.md) | zone_node |
| 2026-09-04 | [Blocking connect + DNS stalled nodes (social, zone)](2026-09-04-blocking-connect-dns.md) | social_node, zone_node |
| 2026-09-04 | [The UDP broadcast sent 4 KB per entity](2026-09-04-broadcast-full-struct.md) | zone_node |
| 2026-09-04 | [Remote stack overflow via EntityTransfer.dataSize](2026-09-04-entity-datasize-overflow.md) | packet |
| 2026-09-04 | [Entity handoffs could lose the entity](2026-09-04-handoff-ack.md) | zone_node, head_server_node |
| 2026-09-04 | [Every client got every entity (N×N egress)](2026-09-04-interest-management.md) | zone_node |
| 2026-09-04 | [Nothing between the nodes was authenticated](2026-09-04-node-auth.md) | auth, all nodes |
| 2026-09-04 | [The observer feed was one unauthenticated byte](2026-09-04-observer-unauthenticated.md) | zone_node |
| 2026-09-04 | [An oversized frame desynchronised the connection for ever](2026-09-04-oversized-length-desync.md) | network |
| 2026-09-04 | [Persistence grew forever and dropped stats](2026-09-04-persistence-upsert-and-stats.md) | persistance_node |
| 2026-09-04 | [Restarting the social node unbanned every account](2026-09-04-social-restart-unbanned-all.md) | social_node, persistance_node |
| 2026-09-04 | [Zones that connected late never learned bans](2026-09-04-social-state-replay.md) | social_node |
| 2026-09-04 | [The tick was a queue of blocking waits](2026-09-04-tick-blocking-waits.md) | zone_node |
| 2026-09-04 | [TLS froze the cluster: poll ≠ application data](2026-09-04-tls-poll-vs-pending.md) | network (TLS) |
| 2026-09-04 | [bytesTx counted plaintext, not the wire](2026-09-04-udp-bytes-tx-plaintext.md) | network |
| 2026-09-04 | [The validator silently dropped truncated datagrams](2026-09-04-validator-exact-size-drop.md) | validador_node |
| 2026-09-04 | [The validator never started in a real cluster](2026-09-04-validator-never-started.md) | validador_node |
| 2026-09-04 | [Nothing ever wrote or restored an entity](2026-09-04-zone-restore-and-write-through.md) | zone_node, persistance_node |
| 2026-09-04 | [Capacity, measured (zone load ramp, 1000/2000 players)](2026-09-04-capacity-measured.md) | zone_node, tools/load_zone |
| 2026-09-04 | [Persistence, live: the node only ever wrote](2026-09-04-persistence-live.md) | persistance_node |
| 2026-09-04 | [A node that would not start (validator waited for a Command)](2026-09-04-validator-waited-for-command.md) | validador_node |
| 2026-09-04 | [Running the CI without a runner](2026-09-04-ci-never-ran.md) | CI (ci.yml, tsan) |
| 2026-09-04 | [The game plane, encrypted (AES-256-GCM)](2026-09-04-udp-game-plane-encrypted.md) | network (UDP crypto) |
| 2026-09-04 | [What anyone on the path can read (mutual TLS, poll vs TLS, two threads, handshake deadline)](2026-09-04-tls-on-every-link.md) | network (TCPSocket TLS) |
| 2026-09-04 | [Who is allowed to be a node (DGS_CLUSTER_SECRET)](2026-09-04-node-authentication.md) | all nodes |
| 2026-09-04 | [Bans that survive a restart](2026-09-04-bans-survive-restart.md) | social_node, persistance_node |
| 2026-09-04 | [One send is one receive (oversized message desynchronised the stream)](2026-09-04-one-send-one-receive.md) | network (TCPSocket) |
| 2026-09-04 | [A node that was removed: cache_node](2026-09-04-cache-node-removed.md) | cache_node (removed) |
| 2026-09-04 | [The dgs tool: injection, pkill -f, constant status](2026-09-04-dgs-cli-defects.md) | tools/dgs_cli |
| 2026-09-04 | [Interest management, measured](2026-09-04-interest-management-measured.md) | zone_node |
| 2026-09-04 | [Handing an entity over (lost entities, client never triggered handoff, zeroed Stats)](2026-09-04-handoff-at-least-once.md) | zone_node, client |
| 2026-09-04 | [Restoring a zone (both ends of persistence orphaned)](2026-09-04-restoring-a-zone.md) | zone_node, persistance_node |
| 2026-09-07 | [Chat on the head blocked zone queries](2026-09-07-chat-moved-off-head.md) | head_server_node, social_node |
| 2026-09-07 | [The client made zone handoffs unreachable](2026-09-07-client-border-crossing.md) | client |
| 2026-09-07 | [The zone believed what a client said about itself](2026-09-07-client-declared-stats.md) | zone_node |
| 2026-09-07 | [The client never read the zone's broadcast](2026-09-07-client-never-read-broadcast.md) | client |
| 2026-09-07 | [Every client was the same player (uuid 1)](2026-09-07-constant-player-uuid.md) | client, game |
| 2026-09-07 | [Guild chat was sent to every player online](2026-09-07-guild-chat-leak.md) | social_node |
| 2026-09-07 | [A listen backlog of 10 refused restarts](2026-09-07-listen-backlog-10.md) | network |
| 2026-09-07 | [Local chat was implemented by nobody](2026-09-07-local-chat-unimplemented.md) | zone_node, social_node |
| 2026-09-07 | [The login's keys were thrown away](2026-09-07-login-keys-discarded.md) | client |
| 2026-09-07 | [A zone query cost 80 ms (Nagle + two writes)](2026-09-07-nagle-two-writes.md) | network |
| 2026-09-07 | [Without a secret a node could not be told from a player](2026-09-07-node-announce-without-secret.md) | auth, social_node |
| 2026-09-07 | [The split cut was off by one chunk](2026-09-07-orchestrator-bucket-off-by-one.md) | orchestrator (head) |
| 2026-09-07 | [Splits cut the empty half of the zone](2026-09-07-orchestrator-geometric-cut.md) | orchestrator (head), zone_node |
| 2026-09-07 | [The split signal demanded that a zone be FAST](2026-09-07-orchestrator-load-signal-backwards.md) | orchestrator (head) |
| 2026-09-07 | [A queued MERGE blocked every later SPLIT](2026-09-07-orchestrator-merge-blocks-split.md) | orchestrator (head) |
| 2026-09-07 | [A no-op merge froze a one-zone cluster](2026-09-07-orchestrator-settle-on-noop.md) | orchestrator (head) |
| 2026-09-07 | [A zone at the one-chunk floor spun the split queue](2026-09-07-orchestrator-split-floor.md) | orchestrator (head) |
| 2026-09-07 | [Idle zones were told to split (tx/rx ratio)](2026-09-07-orchestrator-txrx-ratio-idle.md) | orchestrator (head) |
| 2026-09-07 | [Clients refused to connect if nobody owned chunk 0](2026-09-07-origin-probe-fatal.md) | client |
| 2026-09-07 | [Each movement update wiped the entity's payload](2026-09-07-payload-wiped.md) | zone_node |
| 2026-09-07 | [Player actions had no path, no reply and no logs](2026-09-07-player-actions-path.md) | zone_node |
| 2026-09-07 | [S1 judged the connection, not the speed](2026-09-07-s1-judged-the-connection.md) | zone_node |
| 2026-09-07 | [SPLIT and MERGE did not actually move zone boundaries](2026-09-07-split-noop.md) | zone_node, head_server_node |
| 2026-09-07 | [60 Hz tick; broadcast and telemetry decoupled from it](2026-09-07-tick-60hz-and-decoupled-rates.md) | zone_node |
| 2026-09-07 | [One TLS connection driven by two threads](2026-09-07-tls-two-threads-one-ssl.md) | network (TLS), client |
| 2026-09-07 | [One UDP key for the whole world](2026-09-07-udp-group-key-only.md) | network |
| 2026-09-07 | [The validator exited if persistence was not up yet](2026-09-07-validator-dies-without-persistence.md) | validador_node |
| 2026-09-07 | [Every client had its own world clock](2026-09-07-world-clock-per-client.md) | client, engine |
| 2026-09-07 | [World objects vanished (GC) or were never saved](2026-09-07-world-objects-not-persisted.md) | zone_node |
| 2026-09-07 | [The default zone covered 100 metres](2026-09-07-zone-default-region.md) | zone_node |
| 2026-09-07 | [A zone query for unserved space failed in silence](2026-09-07-zone-query-silent-miss.md) | head_server_node, client |
| 2026-09-07 | [A second node that would not start (validator needed persistence)](2026-09-07-validator-needed-persistence.md) | validador_node |
| 2026-09-07 | [A world with things in it (lease purged props)](2026-09-07-world-owned-entities.md) | zone_node |
| 2026-09-07 | [The other half of the client (UDP never read)](2026-09-07-client-never-read-udp.md) | client |
| 2026-09-07 | [Two things on one wire (82 ms zone query, chat blocking the head)](2026-09-07-nagle-and-chat-on-head.md) | network, head_server_node, social_node |
| 2026-09-07 | [Each chat channel where its audience lives](2026-09-07-chat-channels.md) | zone_node, social_node |
| 2026-09-07 | [A key a player was never handed (keys from the login)](2026-09-07-login-session-keys.md) | client, login |
| 2026-09-07 | [fill_world: what it taught by being wrong first](2026-09-07-fill-world-notes.md) | tools/fill_world |
| 2026-09-22 | [A player who never arrived looked like a viewer bug](2026-09-22-silent-new-player.md) | zone_node |
| 2026-11-28 | [Reconnecting to the head froze the zone's tick](2026-11-28-head-reconnect-stops-tick.md) | zone_node |
| 2026-11-28 | [One truncated packet killed a node](2026-11-28-malformed-packet-terminate.md) | head, validator, social |
| 2026-11-28 | [Half a frame froze a node's whole event loop (slowloris)](2026-11-28-slowloris-half-frame.md) | head, social, persistence, validator (every epoll loop) |
| 2026-11-28 | [PKT_ZONE_LIST wrote past a stack buffer after 16 zones](2026-11-28-zone-list-overflow.md) | head_server_node |
| 2026-11-29 | [The whole N×M broadcast went out in one tick](2026-11-29-broadcast-spread.md) | zone_node |
| 2026-11-29 | [Anybody could chat as anybody](2026-11-29-chat-impersonation.md) | social_node |
| 2026-11-29 | [Slow DNS froze the zone's tick](2026-11-29-dns-in-zone-tick.md) | network, zone_node |
| 2026-11-29 | [The head dumped raw packets to its log](2026-11-29-head-log-binary-dump.md) | head_server_node |
| 2026-11-29 | [Observer ACKs never matched their zone (::ffff:)](2026-11-29-ipv4-mapped-ack.md) | observer |
| 2026-11-29 | [A MongoDB outage killed the persistence node](2026-11-29-mongo-outage-terminate.md) | persistance_node |
| 2026-11-29 | [The zone read one head/validator message per tick](2026-11-29-one-message-per-tick.md) | zone_node |
| 2026-11-29 | [Perception kept sending positions from behind the wall](2026-11-29-perception-hold-leak.md) | perception |
| 2026-11-29 | [~6 handoffs per border crossing](2026-11-29-readoption-handoff-loop.md) | zone_node |
| 2026-11-29 | [Nodes kept serving expired certificates](2026-11-29-tls-cert-rotation.md) | network (TLS) |
| 2026-11-29 | [A client could speak for any uuid](2026-11-29-udp-identity.md) | zone_node |
| 2026-11-29 | [Validation requests sent 4 KB of raw struct](2026-11-29-validate-req-raw-struct.md) | packet, zone_node |
| 2026-11-29 | [Any client could take over a world object](2026-11-29-world-object-takeover.md) | zone_node |
| 2026-11-29 | [The zone's UDP drain chased live traffic](2026-11-29-zone-udp-nonblocking.md) | zone_node |
| 2026-11-29 | [What writing the stress test found](2026-11-29-stress-test-findings.md) | zone_node, validador_node |
| 2026-11-29 | [What fuzzing, Boofuzz and the scanners found](2026-11-29-attack-findings.md) | all nodes, images, k8s |
