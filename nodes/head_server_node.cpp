#include "include/dgs/metrics.h"
#include "include/dgs/network.h"
#include "include/dgs/event_loop.h"
#include "include/dgs/packet.h"
#include "include/dgs/auth.h"
#include "include/dgs/orchestrator.h"
#include "include/dgs/player_listener.h"
#include "include/dgs/group.h"
#include "include/dgs/logger.h"
#include <csignal>

#include <map>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <atomic>
#include <mutex>
#include <set>
#include <thread>
#include <utility>
#include <vector>
#include <algorithm>
#include <ctime>
#include <cstring>
#include <cstdlib>
#include <string>

int main()
{
    // ⚠️ A NODE MUST NOT DIE BECAUSE A PEER HUNG UP. Writing to a socket whose other end has closed
    // raises SIGPIPE, and its default action is to KILL the process. No node installed this, and the
    // whole suite stayed green anyway: every test calls `signal(SIGPIPE, SIG_IGN)` before `fork()`, and
    // a child INHERITS an ignored disposition — so under CTest the nodes survived, and started from a
    // shell, systemd, Docker or `dgs run` they died the first time a peer disconnected.
    // Measured with the same binary and the same environment: parent ignoring SIGPIPE -> ran the full
    // 6 s; ordinary parent -> exit 141 (128 + SIGPIPE) within seconds of the head closing.
    // A closed peer is an ordinary event: `send` returns EPIPE and the reconnect paths handle it.
    std::signal(SIGPIPE, SIG_IGN);
    DGS::Metrics::init("head");   // GET /metrics when METRICS_PORT is set (metrics.h)
    DGS::TCPSocket serverSocket;
    DGS::Orchestrator orchestrator(serverSocket);
    DGS::PacketDispatcher dispatcher;
    DGS::Logger logger("headserver_log.csv");
    std::vector<int> nodeClients;

    dispatcher.registerHandler(DGS::PKT_ZONE_LIST, [&](int fd, DGS::Packet& p)
    {
        // ⚠️ `zones` holds MAX_ZONES (16) and `activeZones` is however many zones have registered —
        // which, with node auth disabled (the default), is however many anyone cared to register. The
        // loop used to run to `activeZones.size()`, so the 17th registration made every PKT_ZONE_LIST
        // write past a stack `ZoneListResponse`. Zero-initialised too: it was sent with stack garbage
        // in every byte the copy below does not touch. The list is truncated, not refused: a viewer
        // seeing 16 zones of 20 is a display limit, a head that cannot answer is an outage.
        DGS::ZoneListResponse r{};
        const size_t n = std::min<size_t>(orchestrator.activeZones.size(), DGS::MAX_ZONES);

        for (size_t i = 0; i < n; i++)
        {
            r.zones[i].chunkXMin = orchestrator.activeZones[i].chunkXMin;
            r.zones[i].chunkXMax = orchestrator.activeZones[i].chunkXMax;
            r.zones[i].chunkYMin = orchestrator.activeZones[i].chunkYMin;
            r.zones[i].chunkYMax = orchestrator.activeZones[i].chunkYMax;
            r.zones[i].chunkZMin = orchestrator.activeZones[i].chunkZMin;
            r.zones[i].chunkZMax = orchestrator.activeZones[i].chunkZMax;
            
            std::strncpy(r.zones[i].addr, orchestrator.activeZones[i].addr, sizeof(r.zones[i].addr));
            r.zones[i].port = orchestrator.activeZones[i].port;

        }

        r.count = (uint8_t)n;
        DGS::Packet resp;
        resp.pack(r);

        // (A `std::cout << resp.getRawData()` used to be here: a `uint8_t*` is printed as a C string,
        // so it dumped binary to the log and READ PAST THE BUFFER looking for a NUL that a packet
        // does not have.)
        serverSocket.send(fd, resp.getRawData(), resp.getSize());
    });
    
    dispatcher.registerHandler(DGS::PKT_ZONE_QUERY, [&](int fd, DGS::Packet& p)
    {
        auto q = p.unpackZoneQuery();
        DGS::ZoneResponse r = orchestrator.findZoneResponse(q.chunkX, q.chunkY, q.chunkZ);

        // ⚠️ A MISS USED TO BE COMPLETELY SILENT. `findZoneResponse` returns a zeroed ZoneResponse
        // when no zone covers the chunk, and this handler shipped it without a word — so a player
        // standing in unserved space produced no log line, no counter, nothing. The client got
        // addr="" port=0 and, for a long time, stored it and sent its position nowhere.
        // The client now refuses an empty response; this is the other half, the server saying why.
        if (r.port == 0 || r.addr[0] == '\0')
        {
            // ⚠️ "LA ZONA VIENE A DONDE ESTA EL JUGADOR": un miss ya no es un "vete a otro sitio".
            // El head estira la caja de una zona hasta cubrir el chunk, se lo dice con
            // `PKT_RELOCATE_ZONE` y contesta LA RUTA YA — `relocateZoneTo` actualiza la copia local
            // con la misma aritmetica (min/max) que aplicara la zona, asi que la respuesta no miente.
            const int relocated = orchestrator.relocateZoneTo(q.chunkX, q.chunkY, q.chunkZ);
            if (relocated >= 0)
            {
                DGS::Packet rel; rel.packRelocateZone(q.chunkX, q.chunkY, q.chunkZ);
                serverSocket.send(relocated, rel.getRawData(), rel.getSize());
                r = orchestrator.findZoneResponse(q.chunkX, q.chunkY, q.chunkZ);
                static uint64_t relocates = 0;
                ++relocates;
                std::cout << "[HeadServer] chunk=(" << q.chunkX << "," << q.chunkY << ","
                          << q.chunkZ << ") uuid=" << q.uuid
                          << " not covered by any zone: RELOCATED a zone to serve it"
                          << " (fd=" << relocated << ", relocates=" << relocates << ")" << std::endl;
            }
            else
            {
                static uint64_t misses = 0;
                ++misses;
                std::cout << "[HeadServer] NO ZONE covers chunk=(" << q.chunkX << "," << q.chunkY
                          << "," << q.chunkZ << ")  uuid=" << q.uuid
                          << "  activeZones=" << orchestrator.activeZones.size()
                          << "  misses=" << misses << std::endl;
            }
        }

        // ➡️ "LA ZONA DEBE RESPONDER POR LA MISMA DIRECCION POR LA QUE EL CLIENTE TE LLEGO".
        // En un clúster de un solo host, zona, head y login viven en la misma máquina: la dirección
        // con la que el CLIENTE llegó a este head es, por construcción, una por la que la zona le
        // responde tambien. El `MY_POD_IP` que anunció la zona puede ser OTRO interfaz del host (un
        // portatil con Wi-Fi + Ethernet tiene dos IPs, y el `ip route get 1.1.1.1` del demo elige una)
        // — y entonces el cliente manda sus datagramas a una IP que no es por la que le llega nada.
        // Silencio total: la zona loguea "no player registered", el cliente "zona no me oye", y ni
        // firewall ni rutas lo explican porque ambas IPs son del mismo host.
        // Solo se pisotea la ruta anunciada cuando la zona está EN ESTE host (anuncia la misma IP que
        // yo, o un loopback pelado): un clúster distribuido, donde cada zona anuncia su propia IP,
        // conserva su ruta. También se aplica a una zona que acabe de RELOCATARSE a este bloque: el
        // caso típico del spawn, donde el head estira una zona para servir a un jugador nuevo.
        if (r.port > 0 && r.addr[0] != '\0')
        {
            const char* pod  = std::getenv("MY_POD_IP");
            const std::string mine = (pod && *pod) ? pod : "127.0.0.1";
            const bool headAddr     = mine != "127.0.0.1" && std::string(r.addr) == mine;
            const bool bareLoopback = std::string(r.addr) == "127.0.0.1" || std::string(r.addr) == "::1";
            if (headAddr || bareLoopback)
            {
                const std::string local = serverSocket.localAddress(fd);
                if (!local.empty())
                {
                    std::strncpy(r.addr, local.c_str(), sizeof(r.addr) - 1);
                    r.addr[sizeof(r.addr) - 1] = '\0';
                    std::cout << "[HeadServer] zona para uuid=" << q.uuid
                              << " contestada en " << local
                              << " (la direccion que el cliente uso para el head)" << std::endl;
                }
            }
        }

        DGS::Packet resp;
        resp.pack(r);
        serverSocket.send(fd, resp.getRawData(), resp.getSize());
    });

    dispatcher.registerHandler(DGS::PKT_METRICS, [&](int fd, DGS::Packet& p)
    {
        auto m = p.unpackServerMetrics();
        // The three numbers the SPLIT decision is actually made of. Without them a cluster that never
        // scales (or scales constantly) gives you nothing to reason from — and `performance` in
        // particular is the one whose units were wrong in the struct comment for a long time: it is the
        // zone's TICK TIME IN MILLISECONDS against its 100 ms budget.
        std::cout << "[HeadServer] PKT_METRICS fd=" << fd
                  << " zones=" << orchestrator.activeZones.size()
                  << " tick=" << m.performance << "ms"
                  << " ram=" << m.ramUsage
                  << " entities=" << m.activeEntities << std::endl;
        orchestrator.updateNodeTopology(fd, m);
        orchestrator.evaluateServer(m, fd);

        DGS::LogEntry entry{};
        entry.time_stamp  = (uint64_t)std::time(nullptr);
        entry.type        = DGS::LOG_METRICS;
        entry.fd          = fd;
        entry.ramUsage    = m.ramUsage;
        entry.performance = m.performance;

        logger.log(entry);
    });

    // ⚠️ THE CHAT HANDLER THAT USED TO BE HERE COST THE ORCHESTRATOR ITS DAY JOB. It fanned every
    // message out to EVERY connection this node holds — other players, and also every zone, validator
    // and social node, which received a packet they do not handle and dropped it — with no channel, no
    // rate limit, no ban check and no ordering. All of it on the single thread that also routes
    // authority handoffs and answers "which zone covers my chunk?".
    //
    // And it did not need to saturate anything to hurt. Measured on loopback, a zone query — what a
    // player does at every chunk border — against chat load on the same head:
    //
    //     chatters   msg/s    head CPU   query p50
    //            0       0         ~0%     0.07 ms
    //           48     963        3.3%     0.06 ms   (p95 already 5.1 ms)
    //           96    1618       11.4%    43.60 ms
    //
    // A 600x degradation with the head at ELEVEN PER CENT of one core: it was never CPU, it was
    // head-of-line blocking. The answer a player is waiting for arrives behind everyone else's
    // conversation in the same TCP stream — the probe had to read 74 chat packets per query to find
    // its own reply.
    //
    // Chat belongs to `social_node`, which already had the channels, the per-uuid rate limit, the ban
    // list and the subscriber fan-out, and which nothing was using. The client talks to it directly.

    dispatcher.registerHandler(DGS::PKT_VALIDATOR_STATUS, [&](int fd, DGS::Packet& p)
    {
        auto st = p.unpackValidatorStatus();
        std::cout << "[HeadServer] PKT_VALIDATOR_STATUS fd=" << fd
                  << " state=" << (int)st.state
                  << " req=" << st.reqSent
                  << " timeouts=" << st.reqTimeout
                  << " viol=" << st.failedTransfers << std::endl;

        // P6 (F1): state=2 = validator down / breaker open in that zone → the master reassigns its
        // region to a healthy neighbour (handoff on a failed metric) so nothing is served unvalidated.
        if (st.state == 2)
            orchestrator.notifyValidatorDown(fd, st);

        DGS::LogEntry entry{};
        entry.time_stamp  = (uint64_t)std::time(nullptr);
        entry.type        = DGS::LOG_METRICS;
        entry.fd          = fd;
        entry.ramUsage    = st.state == 2 ? 1.0f : 0.0f;   // breaker open → critical load
        entry.performance = st.state == 2 ? 0.0f : 1.0f;
        logger.log(entry);
    });

    dispatcher.registerHandler(DGS::PKT_GHOST_DELTA, [&](int fd, DGS::Packet& p)
    {
        auto neighbors = orchestrator.findNeighbors(fd);
        for (int neighborFD : neighbors)
            serverSocket.send(neighborFD, p.getRawData(), p.getSize());
    });

    dispatcher.registerHandler(DGS::PKT_REASSIGN, [&](int fd, DGS::Packet& p)
    {
        auto ra = p.unpackEntityReassign();

        // §3.6 handoff: reassign an entity's authority to the zone covering its chunk. Authority is
        // resolved by the orchestrator per chunk (never trust the sender's logical ids).
        int targetFD = orchestrator.findTargetNode(ra.chunkX, ra.chunkY, ra.chunkZ);

        std::cout << "[HeadServer] PKT_REASSIGN uuid=" << ra.entityUuid
                  << " chunk=(" << ra.chunkX << "," << ra.chunkY << "," << ra.chunkZ << ")"
                  << " targetFD=" << targetFD << std::endl;

        // ⚠️ ANSWER THE ZONE THAT GAVE IT UP. Without this the handoff was fire-and-forget: the ceding
        // zone erased the entity the moment it wrote the packet, so a chunk this head cannot route
        // (`targetFD == -1`, dropped right here in silence) or a forward that fails made the entity
        // cease to exist anywhere at all. The ack is what lets the zone hold on until it is safe.
        bool routed = false;
        if (targetFD != -1 && targetFD != fd)
            routed = serverSocket.send(targetFD, p.getRawData(), p.getSize());

        DGS::EntityReassign answer = ra;
        answer.ack    = routed ? 1 : 2;
        answer.toZone = routed ? (uint32_t)targetFD : 0u;
        DGS::Packet pa; pa.pack(answer);
        serverSocket.send(fd, pa.getRawData(), pa.getSize());
        if (!routed)
            std::cout << "[HeadServer] PKT_REASSIGN uuid=" << ra.entityUuid
                      << " NOT routed -> telling fd=" << fd << " to keep it" << std::endl;
    });

    // GROUPS (group.h): joined entities — a tractor and its trailer — cross as ONE unit, routed by the
    // ROOT's chunk (a member's own chunk can still be on this side of the border). Same contract as
    // PKT_REASSIGN: forward the whole packet to the new owner, answer the ceding zone 1 (let go) or 2
    // (keep it), and the ceding zone re-sends until it hears 1.
    dispatcher.registerHandler(DGS::PKT_GROUP_HANDOFF, [&](int fd, DGS::Packet& p)
    {
        DGS::GroupHandoff g;
        if (!DGS::unpackGroupHandoff(p, g) || g.ack != 0) return;   // malformed, or not a request
        const int targetFD = orchestrator.findTargetNode(g.chunkX, g.chunkY, g.chunkZ);
        bool routed = false;
        if (targetFD != -1 && targetFD != fd)
            routed = serverSocket.send(targetFD, p.getRawData(), p.getSize());
        std::cout << "[HeadServer] PKT_GROUP_HANDOFF root=" << g.root << " members=" << g.members.size()
                  << " chunk=(" << g.chunkX << "," << g.chunkY << "," << g.chunkZ << ") targetFD=" << targetFD
                  << (routed ? " routed" : " NOT routed -> keep it") << std::endl;
        DGS::GroupHandoff answer;
        answer.ack = routed ? 1 : 2;
        answer.root = g.root;
        answer.chunkX = g.chunkX; answer.chunkY = g.chunkY; answer.chunkZ = g.chunkZ;
        DGS::Packet pa; DGS::packGroupHandoff(pa, answer);
        serverSocket.send(fd, pa.getRawData(), pa.getSize());
    });

        dispatcher.registerHandler(DGS::PKT_ZONE_REGION, [&](int fd, DGS::Packet& p)
    {
        // §3.9 Merge/handoff: the ceding zone serialised its region; we route it by anchor to the zone
        // covering that chunk (which folds it in with mergeRegion).
        auto reg = p.unpackZoneRegion();
        int targetFD = orchestrator.findTargetNode(reg.chunkX, reg.chunkY, reg.chunkZ);
        std::cout << "[HeadServer] PKT_ZONE_REGION src=" << reg.srcZone
                  << " bytes=" << reg.size << " targetFD=" << targetFD << std::endl;
        if (targetFD != -1 && targetFD != fd)
            serverSocket.send(targetFD, p.getRawData(), p.getSize());
    });

    dispatcher.registerHandler(DGS::PKT_DRAIN, [&](int fd, DGS::Packet& p)
    {
        // §3.9: the zone_node confirms its drain (ack=1). The orchestrator destroys the zone (pod +
        // topology + replicas) and sends it PKT_DELETE_ZONE. Requests (ack=0) go orchestrator → zone
        // and never arrive here.
        auto lc = p.unpackZoneLifecycle();
        if (lc.ack == 1)
        {
            std::cout << "[HeadServer] PKT_DRAIN ack fd=" << fd << " requestId=" << lc.requestId << std::endl;
            orchestrator.handleZoneLifecycle(fd, lc);
        }
    });

    dispatcher.registerHandler(DGS::PKT_ENTITY_TRANSFER, [&](int fd, DGS::Packet& p)
    {
        DGS::EntityTransfer e{};
        if (!p.tryUnpackEntityTransfer(e)) return;   // malformed: drop it, stay up
        std::cout << "[HeadServer] Entity received uuid=" << e.uuid
                  << " chunk=(" << e.chunkX << "," << e.chunkY << ") from fd=" << fd << std::endl;

        int targetFD = orchestrator.findTargetNode(e.chunkX, e.chunkY, e.chunkZ);
        std::cout << "[HeadServer] active zones: " << orchestrator.activeZones.size()
                  << " targetFD=" << targetFD << std::endl;

        if (targetFD != -1)
        {
            bool ok = serverSocket.send(targetFD, p.getRawData(), p.getSize());
            std::cout << "[HeadServer] Echo sent to fd=" << targetFD << " ok=" << ok << std::endl;

            DGS::LogEntry entry{};
            entry.time_stamp = (uint64_t)std::time(nullptr);
            entry.type       = DGS::LOG_TRANSFER;
            entry.entityType = e.type;
            entry.uuid       = e.uuid;
            entry.fd         = fd;
            entry.bytes      = (uint32_t)p.getSize();
            logger.log(entry);
        }
        else
            std::cout << "[HeadServer] No valid destination found for the entity" << std::endl;
    });

    // ⚠️ THIS PORT SERVES BOTH NODES AND CLIENTS, so it cannot be closed wholesale: a player's client
    // asks it which zone covers a chunk and has no business holding the cluster secret. What is gated
    // is the PRIVILEGED half — registering as a zone, moving authority, draining, region blobs — which
    // is what an unauthenticated stranger could do here: send one `PKT_METRICS` and have the head
    // start routing other people's entities to them.
    DGS::AuthGate gate("HeadServer");

    if (!serverSocket.listen(24424))
    {
        std::cerr << "[HeadServer] Failed to start the server. Port already in use?" << std::endl;
        return 1;
    }
    std::cout << "[HeadServer] Listening..." << std::endl;
    gate.announce();

    // ── THE PLAYER PORT (PLAYER_PORT, default 24434; 0 = off) — include/dgs/player_listener.h ────────
    // With TLS on, the port above is MUTUAL and a player has no certificate: players get their own
    // port, server-authenticated TLS, handshakes off this loop, and a ROLE — here the head answers zone
    // queries and the zone list and NOTHING else, not even with the cluster secret.
    static DGS::PlayerListener players;
    if (!players.start(std::atoi(DGS::envOr("PLAYER_PORT", "24434")), "HeadServer")) return 1;

    int epollFD = epoll_create1(0);

    epoll_event ev;
    ev.events = EPOLLIN;
    ev.data.fd = serverSocket.getSocketFD();
    epoll_ctl(epollFD, EPOLL_CTL_ADD, serverSocket.getSocketFD(), &ev);
    if (players.eventFd() >= 0) { ev.events = EPOLLIN; ev.data.fd = players.eventFd(); epoll_ctl(epollFD, EPOLL_CTL_ADD, players.eventFd(), &ev); }

    epoll_event events[64];

    // ⚠️ THE LOOP NEVER BLOCKS ON ONE PEER. It used to call `receive`, which reads a WHOLE frame and
    // waits until it has it — so a connection that sent a length prefix and half a payload, and then
    // simply held the socket open, froze the head for every other node and player, indefinitely.
    // Found by `tools/fuzz/boofuzz_nodes.py` (case 703: `00 00 00 02 07`), confirmed by hand: zone
    // queries went unanswered for as long as the 5-byte peer stayed connected, with no credentials
    // needed. Now each connection has its own `PacketFramer`: the loop reads what is THERE
    // (`receiveSome`, non-blocking), keeps the partial frame, and dispatches only complete ones.
    std::map<int, DGS::PacketFramer> framers;
    std::vector<int> again;   // TLS fds whose OpenSSL buffer still holds data epoll cannot see

    auto dropPeer = [&](int fd) {
        epoll_ctl(epollFD, EPOLL_CTL_DEL, fd, nullptr);
        serverSocket.closeClient(fd);
        gate.forget(fd);
        framers.erase(fd);
        players.forget(fd);
        auto it = std::find(nodeClients.begin(), nodeClients.end(), fd);
        if (it != nodeClients.end()) nodeClients.erase(it);
    };

    auto handleFrame = [&](int fd, DGS::Packet& p) {

        // PLAYER PORT: a fixed, short list — and no `gate`, so a cluster secret presented here grants
        // nothing. Everything else is ignored and counted (a player client never sends it; something
        // that does is probing).
        if (players.isPlayer(fd))
        {
            const DGS::PacketType pt = p.getType();
            if (pt == DGS::PKT_ZONE_QUERY || pt == DGS::PKT_ZONE_LIST) dispatcher.dispatch(fd, p);
            else players.forbidden(fd, (int)pt);
            return;
        }

        if (gate.consume(fd, p)) return;   // it was the credential, not a request

        // The privileged half. A client's zone query and zone list stay open: clients
        // authenticate against the login API, not against this.
        const DGS::PacketType t = p.getType();
        const bool privileged = t == DGS::PKT_METRICS       || t == DGS::PKT_REASSIGN ||
                                t == DGS::PKT_GROUP_HANDOFF ||
                                t == DGS::PKT_ZONE_REGION   || t == DGS::PKT_DRAIN    ||
                                t == DGS::PKT_DELETE_ZONE   || t == DGS::PKT_VALIDATOR_STATUS ||
                                t == DGS::PKT_ENTITY_TRANSFER;
        if (privileged && !gate.allows(fd)) { gate.refuse(fd, (int)t); return; }

        dispatcher.dispatch(fd, p);
    };

    auto handleReadable = [&](int fd) {
        if (!DGS::drainFrames(serverSocket, fd, framers[fd], again, "HeadServer",
                              [&](DGS::Packet& p) { handleFrame(fd, p); }))
            dropPeer(fd);
    };

    while (true)
    {
        int n = epoll_wait(epollFD, events, 64, again.empty() ? -1 : 0);
        {
            // Refreshed when the loop wakes — zones report at ~10 Hz, so an idle head is still current.
            static auto& mZones = DGS::Metrics::Registry::get().gauge("dgs_head_zones", "Zones registered with the head");
            static auto& mConns = DGS::Metrics::Registry::get().gauge("dgs_head_connections", "Open TCP connections (zones, players, nodes)");
            mZones.set((double)orchestrator.activeZones.size());
            mConns.set((double)framers.size());
        }

        std::vector<int> retry;
        retry.swap(again);
        for (int fd : retry)
            if (framers.count(fd)) handleReadable(fd);

        for (int i = 0; i < n; i++)
        {
            int fd = events[i].data.fd;
            if (fd == players.eventFd())
            {
                players.drain(serverSocket, [&](int pfd) {
                    ev.events = EPOLLIN;
                    ev.data.fd = pfd;
                    epoll_ctl(epollFD, EPOLL_CTL_ADD, pfd, &ev);
                    framers[pfd];
                }, &again);
                continue;
            }
            if (fd == serverSocket.getSocketFD())
            {
                int newFD = serverSocket.accept();
                if (newFD < 0) continue;
                ev.events = EPOLLIN;
                ev.data.fd = newFD;
                epoll_ctl(epollFD, EPOLL_CTL_ADD, newFD, &ev);
                nodeClients.push_back(newFD);
                framers[newFD];
                std::cout << "[HeadServer] New zone connected. FD: " << newFD << std::endl;
            }
            else if (framers.count(fd))
            {
                handleReadable(fd);
            }
        }
    }

    return 0;
}