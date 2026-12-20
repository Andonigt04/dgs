cmake_minimum_required(VERSION 3.14)
project(DGS)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(NOT TARGET OpenSSL::SSL)   # brought by whoever includes this project (the engine builds it), or the system's
    find_package(OpenSSL REQUIRED)
endif()
find_package(Threads REQUIRED)
add_library(httplib INTERFACE)
# ⚠️ CMAKE_CURRENT_SOURCE_DIR y no CMAKE_SOURCE_DIR: como subproyecto (FetchContent del motor/juego),
# CMAKE_SOURCE_DIR apunta a la raiz del proyecto CONSUMIDOR y third_party dejaba de existir.
target_include_directories(httplib INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/third_party)
target_compile_definitions(httplib INTERFACE CPPHTTPLIB_OPENSSL_SUPPORT)
target_link_libraries(httplib INTERFACE OpenSSL::SSL OpenSSL::Crypto)
add_library(httplib::httplib ALIAS httplib)

include_directories(.)

# Mongo is used by ONE node (`persistance_node`) and nothing else. Requiring it as REQUIRED here made
# it impossible to CONFIGURE the whole project without the driver installed: `head_server_node` — which
# only links httplib — could not be built, and therefore no network test could run on a clean machine.
# Its CI went as far as compiling mongo-cxx-driver from source just to launch a packet-format test.
# It is optional now: without it, everything except that node is built.
find_package(mongocxx QUIET)
find_package(bsoncxx QUIET)
set(DGS_HAVE_MONGO FALSE)
if (mongocxx_FOUND AND bsoncxx_FOUND)
    set(DGS_HAVE_MONGO TRUE)
else()
    message(STATUS "DGS: no mongocxx -> `persistance_node` is NOT built (everything else is)")
endif()

# ThreadSanitizer. The `ThreadPool::stop` race (writing the `cv.wait` predicate's flag without the
# mutex) does NOT reproduce by hand: 20,000 construct/destroy cycles with 8 workers passed without
# hanging on x86-64 -O2, because acquiring the mutex forces the flag to be re-read. TSan sees it on the
# first try. A concurrency bug that only shows up "sometimes" is not caught by staring at it; it is
# caught with this option.
option(DGS_TSAN "Build with ThreadSanitizer" OFF)
if (DGS_TSAN)
    add_compile_options(-fsanitize=thread -g -O1)
    add_link_options(-fsanitize=thread)
    message(STATUS "DGS: ThreadSanitizer ENABLED")
endif()

# AddressSanitizer + UndefinedBehaviorSanitizer over the WHOLE suite (nodes included: the e2e tests
# spawn the real binaries, so an overflow inside `zone_node` fails the test that drove it). Separate
# from TSan because the two cannot share a process. `-fno-sanitize-recover` makes UB fatal: a UBSan
# report that only prints is a finding nobody reads.
option(DGS_ASAN "Build with AddressSanitizer + UndefinedBehaviorSanitizer" OFF)
if (DGS_ASAN)
    if (DGS_TSAN)
        message(FATAL_ERROR "DGS_ASAN and DGS_TSAN cannot be combined")
    endif()
    add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=undefined
                        -fno-omit-frame-pointer -g -O1)
    add_link_options(-fsanitize=address,undefined)
    message(STATUS "DGS: AddressSanitizer + UBSan ENABLED")
endif()

# libFuzzer targets for everything that parses bytes from the network before (or without) trusting
# them: the packet decoders, the TCP framer and the node-auth handshake. Clang only. See tests/fuzz/.
option(DGS_FUZZ "Build libFuzzer targets (needs Clang)" OFF)

option(HARUKA_USE_IPV6 "Activate network support for IPv6" ON)
if (HARUKA_USE_IPV6)
    add_compile_definitions(HARUKA_IPV6)
endif()

# Server side vs client-only. `dgs_client` (+ `httplib`) es TODO lo que consume el juego/motor; los
# nodos, tools, viewer y tests son del lado server. El juego trae este proyecto via FetchContent con
# esto OFF (lo fuerza el CMake del motor) para que su build compile SOLO la libreria del cliente.
option(DGS_BUILD_NODES "Build server nodes, tools, viewer and tests" ON)

set(COMMON_SRCS src/packet.cpp src/network.cpp)

# `network.cpp` speaks TLS now, so every target that links it needs OpenSSL. Declared once here rather
# than remembered at each of the twenty-odd targets, which is how one gets forgotten.
link_libraries(OpenSSL::SSL OpenSSL::Crypto)

if (DGS_BUILD_NODES)

add_executable(head_server_node nodes/head_server_node.cpp ${COMMON_SRCS})
target_link_libraries(head_server_node httplib::httplib OpenSSL::Crypto)   # HMAC for node auth

add_executable(zone_node nodes/zone_node.cpp ${COMMON_SRCS})
target_link_libraries(zone_node ${CMAKE_DL_LIBS} OpenSSL::Crypto)   # dlopen of the rules module; HMAC for node auth

if (DGS_HAVE_MONGO)
    add_executable(persistance_node nodes/persistance_node.cpp ${COMMON_SRCS})
    target_link_libraries(persistance_node
        mongo::mongocxx_shared
        mongo::bsoncxx_shared
        OpenSSL::Crypto
    )
endif()

add_executable(world_node nodes/world_node.cpp ${COMMON_SRCS})     # the world clock (and, next, the slow world state)
target_link_libraries(world_node OpenSSL::Crypto)
add_executable(login_node nodes/login_node.cpp)   # the real front door: accounts (scrypt), sessions, tickets
target_link_libraries(login_node httplib OpenSSL::SSL OpenSSL::Crypto Threads::Threads)
add_executable(social_node nodes/social_node.cpp ${COMMON_SRCS})   # §3.7 social/account plane (P7)
target_link_libraries(social_node OpenSSL::Crypto)
add_executable(validador_node nodes/validador_node.cpp ${COMMON_SRCS})
target_link_libraries(validador_node ${CMAKE_DL_LIBS} OpenSSL::Crypto)   # dlopen of the rules module; HMAC for node auth

add_executable(dgs tools/dgs_cli.cpp)   # §3.8 (P8): installer/deployer/CLI (run/install/up/status/logs)

# Something for the viewer to look at: a crowd of entities walking through a zone as real clients do.
# A cluster with nobody in it is a correct but empty picture, and an empty picture cannot tell a
# working viewer from a broken one.
add_executable(demo_player tools/demo_player.cpp ${COMMON_SRCS})

# How many players ONE zone actually holds, and what gives way first.
add_executable(load_zone tools/load_zone.cpp ${COMMON_SRCS})
target_link_libraries(load_zone Threads::Threads)

# The other half of `load_zone`: it starts nothing and populates a cluster that is already up, asking
# the head which zone each player belongs to so that crossing a border is a real handoff.
add_executable(fill_world tools/fill_world.cpp ${COMMON_SRCS})
target_link_libraries(fill_world Threads::Threads)

# ⚠️ A STUB THAT ACCEPTS EVERY PASSWORD, and a separate binary precisely so it cannot end up inside a
# node by accident. `Client::connect` refuses to proceed without a 200 from `/api/auth/login`, and
# nothing in this repository implements that endpoint — so no real client can reach a real cluster.
# This unblocks development and recording; it is in no Dockerfile and no k8s manifest, and it must
# stay that way.
add_executable(fake_login_api tools/fake_login_api.cpp)
target_link_libraries(fake_login_api httplib::httplib OpenSSL::Crypto Threads::Threads)

endif() # DGS_BUILD_NODES

add_library(dgs_client STATIC src/client.cpp ${COMMON_SRCS})
target_link_libraries(dgs_client httplib::httplib)
if(WIN32)
    target_link_libraries(dgs_client ws2_32 crypt32)
endif()
set_target_properties(dgs_client PROPERTIES POSITION_INDEPENDENT_CODE ON)

# The SDK, only from this project's own build: inside a game it would end up in what the player downloads.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    install(TARGETS dgs_client ARCHIVE DESTINATION external/dgs/sdk)
    install(DIRECTORY include/ DESTINATION external/dgs/include)
endif()

if (DGS_BUILD_NODES)

# The observer feed (include/dgs/observer.h) has no window here: the picture is the engine's
# `--debug-client` (haruka-cpp). The feed itself is tested headless by `viewer_e2e` and `observer_e2e`.

# TESTS
add_executable(ping_pong_test tests/ping_pong.cpp ${COMMON_SRCS})
add_executable(thread_pool_test tests/thread_pool_test.cpp ${COMMON_SRCS})
# The social plane a player can touch, without sockets: friends, guilds and the Law (contracts).
add_executable(law_test tests/law_test.cpp ${COMMON_SRCS})
add_executable(logger_test tests/logger_test.cpp ${COMMON_SRCS})
# The transport's own contract: one send is one receive, and a message that does not fit must not take
# the rest of the connection down with it.
# Who is allowed to be a node: nothing between them was authenticated at all.
# `dgs`, the tool an operator types: it had a command injection and a status that lied.
add_executable(cli_test tests/cli_test.cpp)

# What anyone on the path can read. Needs certificates: `./tools/tls/make_certs.sh /tmp/dgs-tls`.
# The UDP game plane (positions and the zone's broadcast) is sealed.
add_executable(udp_crypto_test tests/udp_crypto_test.cpp ${COMMON_SRCS})
target_link_libraries(udp_crypto_test Threads::Threads)

add_executable(tls_test tests/tls_test.cpp ${COMMON_SRCS})
target_link_libraries(tls_test Threads::Threads)

add_executable(auth_e2e_test tests/auth_e2e.cpp ${COMMON_SRCS})
target_link_libraries(auth_e2e_test Threads::Threads OpenSSL::Crypto)

add_executable(socket_framing_test tests/socket_framing_test.cpp ${COMMON_SRCS})
target_link_libraries(socket_framing_test Threads::Threads)

add_executable(wire_test tests/wire_test.cpp ${COMMON_SRCS})
add_executable(robust_test tests/robust_test.cpp ${COMMON_SRCS})
target_link_libraries(robust_test ${CMAKE_DL_LIBS})   # dlopen of the rules module (determinism)
add_executable(spawn_parity_test tests/spawn_parity_test.cpp)   # §3.8 (P8): backend parity
target_link_libraries(spawn_parity_test httplib::httplib)

# The orchestrator's DECISION logic: lifecycle queue and priorities, handoff on a failed metric, lease
# eviction, the drain fail-safe and the drain ack. It is the largest single piece of the system and the
# one that decides for the whole cluster; `spawn_parity_test` only covered two pure config helpers.
add_executable(orchestrator_test tests/orchestrator_test.cpp ${COMMON_SRCS})
target_link_libraries(orchestrator_test httplib::httplib OpenSSL::SSL OpenSSL::Crypto)

# `DGS::Client` — the other half of the protocol. Nothing named it: every other test drives the
# servers, and a client that sent its packets to the wrong place would look identical to silence.
add_executable(client_e2e_test tests/client_e2e.cpp src/client.cpp ${COMMON_SRCS})
target_link_libraries(client_e2e_test httplib::httplib OpenSSL::SSL OpenSSL::Crypto Threads::Threads)

# The viewer's feed, driven headless against a real `zone_node`: the read-only observer subscription,
# what it shows, and — the one that matters — that watching does not put anything into the world.
add_executable(viewer_e2e_test tests/viewer_e2e.cpp ${COMMON_SRCS})
target_link_libraries(viewer_e2e_test Threads::Threads)

find_package(SFML 2.5 COMPONENTS graphics window system)
if(SFML_FOUND)
    add_executable(visual_client_test tests/visual_client_test.cpp ${COMMON_SRCS})
    target_link_libraries(visual_client_test sfml-graphics sfml-window sfml-system)
endif()

# The validator end to end. `stub_rules.so` is a TOY rules module from this same repo: if the test
# needed the game's module (`libharuka_rules.so`), the network project would stop being testable on its
# own, which is the opposite of why it is kept separate.
add_library(stub_rules SHARED tests/stub_rules.cpp)
set_target_properties(stub_rules PROPERTIES PREFIX "" SUFFIX ".so")

# The SAME module, but WITH an action rule. Two binaries rather than an environment variable because
# what has to be distinguished is a NULL `validateAction` pointer (the host's fail-closed) from one that
# exists and answers — two different paths through the validator.
add_library(stub_rules_actions SHARED tests/stub_rules.cpp)
target_compile_definitions(stub_rules_actions PRIVATE STUB_WITH_ACTIONS)
set_target_properties(stub_rules_actions PROPERTIES PREFIX "" SUFFIX ".so")

# `step` stamps the WorldQuery world time into the payload: proves the world clock reaches the module.
add_library(stub_rules_clock SHARED tests/stub_rules.cpp)
target_compile_definitions(stub_rules_clock PRIVATE STUB_WITH_STEP)
set_target_properties(stub_rules_clock PROPERTIES PREFIX "" SUFFIX ".so")
add_executable(zone_clock_e2e_test tests/zone_clock_e2e.cpp ${COMMON_SRCS})

# Perception (perception.h): ONE wall at x = 50 500 m → same side SEEN, other side < 1 km HEARD, else NONE.
add_library(stub_rules_perception SHARED tests/stub_rules.cpp)
target_compile_definitions(stub_rules_perception PRIVATE STUB_WITH_PERCEPTION)
set_target_properties(stub_rules_perception PROPERTIES PREFIX "" SUFFIX ".so")
add_executable(perception_e2e_test tests/perception_e2e.cpp ${COMMON_SRCS})
target_link_libraries(perception_e2e_test Threads::Threads)
add_executable(perception_test tests/perception_test.cpp ${COMMON_SRCS})
add_executable(metrics_test tests/metrics_test.cpp)
add_executable(dns_deadline_test tests/dns_deadline_test.cpp ${COMMON_SRCS})
add_executable(player_port_e2e_test tests/player_port_e2e.cpp ${COMMON_SRCS})
add_executable(group_handoff_e2e_test tests/group_handoff_e2e.cpp ${COMMON_SRCS})
add_executable(login_e2e_test tests/login_e2e.cpp)
target_link_libraries(login_e2e_test httplib OpenSSL::SSL OpenSSL::Crypto Threads::Threads)
add_executable(identity_e2e_test tests/identity_e2e.cpp ${COMMON_SRCS})
target_link_libraries(identity_e2e_test Threads::Threads)
target_link_libraries(group_handoff_e2e_test Threads::Threads)
target_link_libraries(player_port_e2e_test Threads::Threads)
target_link_libraries(dns_deadline_test Threads::Threads ${CMAKE_DL_LIBS})
add_executable(observer_e2e_test tests/observer_e2e.cpp ${COMMON_SRCS})
target_link_libraries(observer_e2e_test Threads::Threads)
target_link_libraries(metrics_test Threads::Threads)

add_executable(validator_e2e_test tests/validator_e2e.cpp ${COMMON_SRCS})
target_link_libraries(validator_e2e_test Threads::Threads)

# The ZONE end to end: the other half of the anti-cheat. `validator_e2e` proves the arbiter answers;
# this proves the zone ASKS and OBEYS.
add_executable(zone_e2e_test tests/zone_e2e.cpp ${COMMON_SRCS})
target_link_libraries(zone_e2e_test Threads::Threads)

# Reconnection: the path broken by the rule-of-three violation in `TCPSocket`. Fixing it without a test
# that exercises it is a promise, not a guarantee.
add_executable(reconnect_e2e_test tests/reconnect_e2e.cpp ${COMMON_SRCS})
target_link_libraries(reconnect_e2e_test Threads::Threads)

# Actions (kind=1): the validator's FAIL-CLOSED path, which is direct attack surface.
add_executable(action_e2e_test tests/action_e2e.cpp ${COMMON_SRCS})
target_link_libraries(action_e2e_test Threads::Threads)

# Ghosts and authority handoff between zones: what separates a distributed world from a single server.
# An entity crossing a border must not be able to vanish: the handoff is at-least-once.
# A player is told about what is near them (interest management).
add_executable(interest_e2e_test tests/interest_e2e.cpp ${COMMON_SRCS})
target_link_libraries(interest_e2e_test Threads::Threads)

add_executable(handoff_e2e_test tests/handoff_e2e.cpp ${COMMON_SRCS})
target_link_libraries(handoff_e2e_test Threads::Threads)

add_executable(world_object_e2e_test tests/world_object_e2e.cpp ${COMMON_SRCS})
target_link_libraries(world_object_e2e_test Threads::Threads)

# A real zone_node against a fake head that resizes it: the other side of the wire from
# `orchestrator_test`, which only checks that the resize is SENT.
add_executable(split_resize_e2e_test tests/split_resize_e2e.cpp ${COMMON_SRCS})
target_link_libraries(split_resize_e2e_test Threads::Threads)

# Lo que un cliente declara sobre si mismo, contra una zona real.
add_executable(client_claims_e2e_test tests/client_claims_e2e.cpp ${COMMON_SRCS})
target_link_libraries(client_claims_e2e_test Threads::Threads)

# Colocar como ACCION: el cliente pide, el validador decide, el servidor crea.
add_executable(place_action_e2e_test tests/place_action_e2e.cpp ${COMMON_SRCS})
target_link_libraries(place_action_e2e_test Threads::Threads)

# S1 juzgaba la CONEXION y no la velocidad: paquetes agolpados = pasos legitimos rechazados.
add_executable(s1_jitter_e2e_test tests/s1_jitter_e2e.cpp ${COMMON_SRCS})
target_link_libraries(s1_jitter_e2e_test Threads::Threads)

# The real `DGS::Client` against a real head and two real zones: it needs the login API, hence httplib.
add_executable(client_handoff_e2e_test tests/client_handoff_e2e.cpp src/client.cpp ${COMMON_SRCS})
target_link_libraries(client_handoff_e2e_test httplib::httplib Threads::Threads)

# Can a player see anybody else? The client read only its TCP link, so the answer was no.
add_executable(client_world_e2e_test tests/client_world_e2e.cpp src/client.cpp ${COMMON_SRCS})
target_link_libraries(client_world_e2e_test httplib::httplib Threads::Threads)

add_executable(world_clock_e2e_test tests/world_clock_e2e.cpp ${COMMON_SRCS})
add_executable(client_clock_e2e_test tests/client_clock_e2e.cpp src/client.cpp ${COMMON_SRCS})
target_link_libraries(client_clock_e2e_test httplib::httplib Threads::Threads)
add_executable(malformed_e2e_test tests/malformed_e2e.cpp ${COMMON_SRCS})   # no packet takes a node down
add_executable(ghost_e2e_test tests/ghost_e2e.cpp ${COMMON_SRCS})
target_link_libraries(ghost_e2e_test Threads::Threads)


# `social_node`: chat, guilds and accounts. 221 lines with no coverage.
add_executable(social_e2e_test tests/social_e2e.cpp ${COMMON_SRCS})
target_link_libraries(social_e2e_test Threads::Threads)
# Players asking for friends, guilds and contracts (the Law) over the player port, with tickets, and
# all of it back after the social node restarts.
add_executable(social_law_e2e_test tests/social_law_e2e.cpp ${COMMON_SRCS})
target_link_libraries(social_law_e2e_test Threads::Threads)

# The validator's UDP path + MEASUREMENT with a degraded network. The whole system had always been
# tested over loopback, the most benevolent network in existence.
add_executable(net_degraded_test tests/net_degraded.cpp ${COMMON_SRCS})
target_link_libraries(net_degraded_test Threads::Threads)

# The zone's three POLICIES: ban, lease expiry and the circuit breaker. They are not features, they are
# decisions — and a fail-open with no test is a decision nobody knows has been taken.
add_executable(zone_policy_e2e_test tests/zone_policy_e2e.cpp ${COMMON_SRCS})
target_link_libraries(zone_policy_e2e_test Threads::Threads)

# The head with TWO zones: its real job. With only one you cannot tell routing from echoing.
add_executable(head_routing_e2e_test tests/head_routing_e2e.cpp ${COMMON_SRCS})
target_link_libraries(head_routing_e2e_test Threads::Threads)

# `persistance_node`: that a database outage does NOT take the node down. Only built and registered
# when the Mongo driver is present — without it the node does not exist, so a test of it could not mean
# anything.
if (DGS_HAVE_MONGO)
    add_executable(persistence_e2e_test tests/persistence_e2e.cpp ${COMMON_SRCS})
    target_link_libraries(persistence_e2e_test Threads::Threads)

    # A zone that comes back with its world still in it: players -> zone A -> persistence -> Mongo ->
    # [zone A killed] -> zone B. Lives under the mongo guard because it needs a real database; it skips
    # loudly without one, and DGS_REQUIRE_MONGO turns that skip into a failure where CI provides it.
    add_executable(restore_e2e_test tests/restore_e2e.cpp ${COMMON_SRCS})
    target_link_libraries(restore_e2e_test Threads::Threads)

    # What a player has done reaches the database and adds up across zones.
    add_executable(player_stats_e2e_test tests/player_stats_e2e.cpp ${COMMON_SRCS})
    target_link_libraries(player_stats_e2e_test mongo::mongocxx_shared mongo::bsoncxx_shared Threads::Threads)

    # What the game keeps about a player reaches the database untouched, and only its owner can change it.
    add_executable(player_profile_e2e_test tests/player_profile_e2e.cpp ${COMMON_SRCS})
    target_link_libraries(player_profile_e2e_test mongo::mongocxx_shared mongo::bsoncxx_shared Threads::Threads)

    # A ban must survive a restart of the social node.
    add_executable(social_persist_e2e_test tests/social_persist_e2e.cpp ${COMMON_SRCS})
    target_link_libraries(social_persist_e2e_test Threads::Threads)
endif()

# ── TESTS ────────────────────────────────────────────────────────────────────────────────────────
# ⚠️ These were not registered with CTest: they were executables launched by hand, and in CI three of
# the four ended in `|| true`, so their verdict was thrown away. A test whose result is discarded covers
# nothing; it only creates the feeling of coverage. Now `ctest` runs them and their exit status RULES.
#
# `ping_pong_test` starts the node itself, so it needs to know where the binary is and that it
# haya construido antes.
enable_testing()

add_test(NAME cli COMMAND cli_test $<TARGET_FILE:dgs>)
set_tests_properties(cli PROPERTIES TIMEOUT 60)

add_test(NAME udp_crypto COMMAND udp_crypto_test)
set_tests_properties(udp_crypto PROPERTIES TIMEOUT 60)

add_test(NAME tls COMMAND tls_test)
set_tests_properties(tls PROPERTIES TIMEOUT 90)

add_test(NAME auth_e2e COMMAND auth_e2e_test $<TARGET_FILE:head_server_node>)
set_tests_properties(auth_e2e PROPERTIES RUN_SERIAL TRUE TIMEOUT 120)
add_test(NAME socket_framing COMMAND socket_framing_test)
add_test(NAME wire        COMMAND wire_test)
add_test(NAME perception  COMMAND perception_test)
add_test(NAME metrics     COMMAND metrics_test $<TARGET_FILE:zone_node>)
add_test(NAME dns_deadline COMMAND dns_deadline_test)
add_test(NAME player_port_e2e COMMAND player_port_e2e_test
         $<TARGET_FILE:head_server_node> $<TARGET_FILE:world_node> $<TARGET_FILE:social_node>)
set_tests_properties(player_port_e2e PROPERTIES RUN_SERIAL TRUE TIMEOUT 90)
add_test(NAME group_handoff_e2e COMMAND group_handoff_e2e_test
         $<TARGET_FILE:zone_node> $<TARGET_FILE:validador_node> $<TARGET_FILE:stub_rules_actions>)
set_tests_properties(group_handoff_e2e PROPERTIES RUN_SERIAL TRUE TIMEOUT 90)   # several processes + timed asserts: flaky under -j load (seen in the TLS pass)
add_test(NAME login_e2e COMMAND login_e2e_test $<TARGET_FILE:login_node>)
add_test(NAME identity_e2e COMMAND identity_e2e_test $<TARGET_FILE:zone_node>)
add_test(NAME observer_e2e COMMAND observer_e2e_test $<TARGET_FILE:zone_node>)
add_test(NAME perception_e2e COMMAND perception_e2e_test
         $<TARGET_FILE:zone_node> $<TARGET_FILE:stub_rules_perception> $<TARGET_FILE:stub_rules>)
add_test(NAME robust      COMMAND robust_test)
add_test(NAME thread_pool COMMAND thread_pool_test)
add_test(NAME law         COMMAND law_test)
add_test(NAME logger      COMMAND logger_test)
add_test(NAME ping_pong   COMMAND ping_pong_test $<TARGET_FILE:head_server_node>)
# `spawn_parity_test` was ALREADY a real test (CHECK + a non-zero exit on failure). Simply nobody ran
# it: CTest did not register it and CI did not build it.
add_test(NAME spawn_parity COMMAND spawn_parity_test)
add_test(NAME orchestrator COMMAND orchestrator_test)
add_test(NAME client_e2e COMMAND client_e2e_test)
add_test(NAME viewer_e2e COMMAND viewer_e2e_test
         $<TARGET_FILE:zone_node> $<TARGET_FILE:stub_rules>)
add_test(NAME validator_e2e COMMAND validator_e2e_test
         $<TARGET_FILE:validador_node> $<TARGET_FILE:stub_rules>)
add_test(NAME zone_e2e COMMAND zone_e2e_test
         $<TARGET_FILE:zone_node> $<TARGET_FILE:stub_rules>)
add_test(NAME reconnect_e2e COMMAND reconnect_e2e_test
         $<TARGET_FILE:zone_node> $<TARGET_FILE:stub_rules>)
add_test(NAME action_e2e COMMAND action_e2e_test
         $<TARGET_FILE:validador_node> $<TARGET_FILE:stub_rules>
         $<TARGET_FILE:stub_rules_actions>)
add_test(NAME interest_e2e COMMAND interest_e2e_test $<TARGET_FILE:zone_node>)
set_tests_properties(interest_e2e PROPERTIES RUN_SERIAL TRUE TIMEOUT 120)

add_test(NAME handoff_e2e COMMAND handoff_e2e_test $<TARGET_FILE:zone_node>)
set_tests_properties(handoff_e2e PROPERTIES RUN_SERIAL TRUE TIMEOUT 120)

add_test(NAME world_object_e2e COMMAND world_object_e2e_test $<TARGET_FILE:zone_node>)
set_tests_properties(world_object_e2e PROPERTIES RUN_SERIAL TRUE TIMEOUT 60)

add_test(NAME split_resize_e2e COMMAND split_resize_e2e_test $<TARGET_FILE:zone_node>)
set_tests_properties(split_resize_e2e PROPERTIES RUN_SERIAL TRUE TIMEOUT 90)

add_test(NAME client_claims_e2e COMMAND client_claims_e2e_test $<TARGET_FILE:zone_node>)
set_tests_properties(client_claims_e2e PROPERTIES RUN_SERIAL TRUE TIMEOUT 60)

add_test(NAME place_action_e2e COMMAND place_action_e2e_test
         $<TARGET_FILE:validador_node> $<TARGET_FILE:zone_node> $<TARGET_FILE:stub_rules_actions>)
set_tests_properties(place_action_e2e PROPERTIES RUN_SERIAL TRUE TIMEOUT 120)

add_test(NAME s1_jitter_e2e COMMAND s1_jitter_e2e_test $<TARGET_FILE:zone_node>)
set_tests_properties(s1_jitter_e2e PROPERTIES RUN_SERIAL TRUE TIMEOUT 90)

add_test(NAME client_handoff_e2e COMMAND client_handoff_e2e_test
         $<TARGET_FILE:head_server_node> $<TARGET_FILE:zone_node>)
set_tests_properties(client_handoff_e2e PROPERTIES RUN_SERIAL TRUE TIMEOUT 240)

add_test(NAME client_world_e2e COMMAND client_world_e2e_test
         $<TARGET_FILE:head_server_node> $<TARGET_FILE:zone_node>)
set_tests_properties(client_world_e2e PROPERTIES RUN_SERIAL TRUE TIMEOUT 120)

add_test(NAME world_clock_e2e COMMAND world_clock_e2e_test $<TARGET_FILE:world_node>)
set_tests_properties(world_clock_e2e PROPERTIES RUN_SERIAL TRUE TIMEOUT 60)
add_test(NAME client_clock_e2e COMMAND client_clock_e2e_test $<TARGET_FILE:world_node>)
add_test(NAME zone_clock_e2e COMMAND zone_clock_e2e_test
         $<TARGET_FILE:head_server_node> $<TARGET_FILE:zone_node> $<TARGET_FILE:world_node>
         $<TARGET_FILE:stub_rules_clock>)
set_tests_properties(zone_clock_e2e PROPERTIES RUN_SERIAL TRUE TIMEOUT 90)
set_tests_properties(client_clock_e2e PROPERTIES RUN_SERIAL TRUE TIMEOUT 60)
add_test(NAME malformed_e2e COMMAND malformed_e2e_test
         $<TARGET_FILE:head_server_node> $<TARGET_FILE:validador_node> $<TARGET_FILE:social_node>
         $<TARGET_FILE:zone_node> $<TARGET_FILE:stub_rules>)
set_tests_properties(malformed_e2e PROPERTIES RUN_SERIAL TRUE TIMEOUT 120)
add_test(NAME ghost_e2e COMMAND ghost_e2e_test
         $<TARGET_FILE:zone_node> $<TARGET_FILE:stub_rules>)
add_test(NAME social_e2e COMMAND social_e2e_test $<TARGET_FILE:social_node>)
add_test(NAME social_law_e2e COMMAND social_law_e2e_test $<TARGET_FILE:social_node>)
add_test(NAME net_degraded COMMAND net_degraded_test
         $<TARGET_FILE:validador_node> $<TARGET_FILE:stub_rules>)
add_test(NAME zone_policy_e2e COMMAND zone_policy_e2e_test
         $<TARGET_FILE:zone_node> $<TARGET_FILE:stub_rules>)
add_test(NAME head_routing_e2e COMMAND head_routing_e2e_test $<TARGET_FILE:head_server_node>)
if (DGS_HAVE_MONGO)
    add_test(NAME persistence_e2e COMMAND persistence_e2e_test $<TARGET_FILE:persistance_node>)
    set_tests_properties(persistence_e2e PROPERTIES RUN_SERIAL TRUE TIMEOUT 120)

    add_test(NAME restore_e2e COMMAND restore_e2e_test
             $<TARGET_FILE:zone_node> $<TARGET_FILE:persistance_node>)
    set_tests_properties(restore_e2e PROPERTIES RUN_SERIAL TRUE TIMEOUT 180)

    add_test(NAME player_stats_e2e COMMAND player_stats_e2e_test
             $<TARGET_FILE:zone_node> $<TARGET_FILE:persistance_node>)
    set_tests_properties(player_stats_e2e PROPERTIES RUN_SERIAL TRUE TIMEOUT 120)

    add_test(NAME player_profile_e2e COMMAND player_profile_e2e_test
             $<TARGET_FILE:social_node> $<TARGET_FILE:persistance_node>)
    set_tests_properties(player_profile_e2e PROPERTIES RUN_SERIAL TRUE TIMEOUT 120)

    add_test(NAME social_persist_e2e COMMAND social_persist_e2e_test
             $<TARGET_FILE:social_node> $<TARGET_FILE:persistance_node>)
    set_tests_properties(social_persist_e2e PROPERTIES RUN_SERIAL TRUE TIMEOUT 120)
endif()

# The round trip opens a fixed port (24424): two at once would collide. `RUN_SERIAL` prevents it.
# Both spawn processes that bind fixed ports: in parallel they would collide with each other.
set_tests_properties(ping_pong validator_e2e zone_e2e reconnect_e2e action_e2e ghost_e2e social_e2e social_law_e2e net_degraded zone_policy_e2e head_routing_e2e
                     PROPERTIES RUN_SERIAL TRUE TIMEOUT 180)
set_tests_properties(wire socket_framing robust thread_pool logger spawn_parity law PROPERTIES TIMEOUT 60)

endif() # DGS_BUILD_NODES

if (DGS_FUZZ)
    if (NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "DGS_FUZZ needs Clang (libFuzzer): -DCMAKE_CXX_COMPILER=clang++")
    endif()
    enable_testing()

    # Seeds are generated from the real encoders at build time (see make_seeds.cpp for why they are
    # not committed).
    add_executable(fuzz_make_seeds tests/fuzz/make_seeds.cpp ${COMMON_SRCS})
    set(DGS_FUZZ_CORPUS ${CMAKE_CURRENT_BINARY_DIR}/fuzz-corpus)
    add_custom_command(OUTPUT ${DGS_FUZZ_CORPUS}/.stamp
        COMMAND ${CMAKE_COMMAND} -E make_directory ${DGS_FUZZ_CORPUS}/packet ${DGS_FUZZ_CORPUS}/framer ${DGS_FUZZ_CORPUS}/auth
        COMMAND fuzz_make_seeds ${DGS_FUZZ_CORPUS}/packet ${DGS_FUZZ_CORPUS}/framer ${DGS_FUZZ_CORPUS}/auth
        COMMAND ${CMAKE_COMMAND} -E touch ${DGS_FUZZ_CORPUS}/.stamp
        DEPENDS fuzz_make_seeds
        COMMENT "Generating fuzz seed corpus")
    add_custom_target(fuzz_seeds ALL DEPENDS ${DGS_FUZZ_CORPUS}/.stamp)

    foreach(t packet framer auth)
        add_executable(fuzz_${t} tests/fuzz/fuzz_${t}.cpp ${COMMON_SRCS})
        target_compile_options(fuzz_${t} PRIVATE -fsanitize=fuzzer,address,undefined
                               -fno-sanitize-recover=undefined -fno-omit-frame-pointer -g -O1)
        target_link_options(fuzz_${t} PRIVATE -fsanitize=fuzzer,address,undefined)
        add_dependencies(fuzz_${t} fuzz_seeds)
        # Short, deterministic smoke run so `ctest` exercises the targets on every build; the long
        # campaign (10 min per PR) lives in CI (`.github/workflows/security.yml`).
        add_test(NAME fuzz_${t}_smoke COMMAND fuzz_${t} -seed=1 -runs=20000 -max_len=8192
                 ${DGS_FUZZ_CORPUS}/${t})
        set_tests_properties(fuzz_${t}_smoke PROPERTIES TIMEOUT 300)
    endforeach()
endif()

# PLAYER PORTS (include/dgs/player_listener.h): head, social_node and world_node open one by default
# (24434, 24440, 24441). Every test starts with them OFF and the tests that exercise one set their own,
# in the 21xxx range: tests that start several nodes in parallel would fight over a fixed port.
# (DGS ports are 244xx, outside Linux's ephemeral range 32768-60999, so an outgoing connection can
# never be holding one. See docs/history/2026-09-03-test-ports-ephemeral-range.md)
get_property(_dgs_all_tests DIRECTORY PROPERTY TESTS)
set_property(TEST ${_dgs_all_tests} APPEND PROPERTY ENVIRONMENT "PLAYER_PORT=0;WORLD_PLAYER_PORT=0;SOCIAL_PLAYER_PORT=0")
