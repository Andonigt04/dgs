#include "include/dgs/item_tally.h"
#include "include/dgs/player_stats.h"
#include "include/dgs/log_entity.h"
#include <unordered_set>
#include "include/dgs/network.h"
#include "include/dgs/world_clock.h"
#include "include/dgs/packet.h"
#include "include/dgs/auth.h"
#include "include/dgs/game_module.h"
#include "include/dgs/perception.h"
#include "include/dgs/zone_field_wire.h"
#include "include/dgs/group.h"
#include "include/dgs/metrics.h"

#include <iostream>
#include <fstream>
#include <unistd.h>
#include <chrono>
#include <ctime>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <string>
#include <algorithm>
#include <map>
#include <dlfcn.h>
#include <csignal>
#include <csetjmp>
#include <atomic>
#include <memory>
#include <mutex>
#include <thread>
#include <poll.h>
#include <fcntl.h>
#include <sys/socket.h>

static uint64_t nowMs()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

// Monotonic bandwidth counters for the node (accumulated since start-up, P3 §4.1).
// Incremented at the real send/receive points; the orchestrator derives the rate with Δ/EWMA.
static uint64_t g_bytesRx = 0;
static uint64_t g_bytesTx = 0;

// ------------------------------------------------------------------------------------------------
// The PROJECT's RULES MODULE loaded into the ZONE (P4, §3.6: C4 — the owning zone SIMULATES its
// entities). The DGS is generic: it does not know the physics; if the project ships
// lib<project>_rules.so it is loaded and `step` advances the entities THIS zone owns at a fixed tick
// (local physical authority); with no module (or a null / crashing `step`) the zone is just a
// forwarding chokepoint plus S1, and the world advances from client updates.
static const DGS::GameModule* z_mod   = nullptr;   // null → do not simulate
static DGS::WorldQuery        z_wq{};              // read-only world lent to the module
static DGS::WorldClockFollower z_world;            // world time for z_wq (world_node)
static DGS::ZoneHandle        z_zone  = nullptr;   // zone created by the module (authoritative state)
// OPTIONAL perception rule (perception.h). Null = radius only. It needs `z_zone`, so a module that has
// perception but no `step` still gets its zone created — it just does not simulate.
static const DGS::PerceptionModule* z_perc = nullptr;
static std::atomic<bool>     z_susPerc{false};   // crashed once → radius only from then on
// OPTIONAL field (zone_field.h): world state the module simulates as a whole and sends to each player. Null = none.
static const DGS::ZoneField* z_field = nullptr;
static std::atomic<bool>     z_susField{false};  // crashed once → no field from then on

static volatile int g_draining = 0;   // §3.9: while DRAINING we claim no new ownership (we are retiring)

// Crash guard for the `.so` (§3.5): a SIGSEGV inside `step`/`validateMove` would kill the whole node.
static sigjmp_buf            z_sigJmp;
static volatile sig_atomic_t z_inModule = 0;
static std::atomic<bool>     z_susStep{false};

static void z_crashHandler(int sig)
{
    if (z_inModule)
    {
        z_inModule = 0;
        z_susStep.store(true);
        siglongjmp(z_sigJmp, 1);
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

static void z_installCrashGuard()
{
    static uint8_t altStack[64 * 1024] __attribute__((aligned(16)));
    stack_t ss{};
    ss.ss_sp   = altStack;
    ss.ss_size = sizeof(altStack);
    sigaltstack(&ss, nullptr);

    struct sigaction sa{};
    sa.sa_flags   = SA_ONSTACK | SA_NODEFER;
    sa.sa_handler = z_crashHandler;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGBUS,  &sa, nullptr);
    sigaction(SIGFPE,  &sa, nullptr);
    sigaction(SIGILL,  &sa, nullptr);
}

// Loads the module and creates the zone. Returns true if a usable `step` is available.
static void loadZoneModule()
{
    // Read-only world: chunk size in the host's units, THE SAME `CHUNK_SIZE_*` this node de-quantises with (and the
    // validator gives its module). It used to read `DGS_CHUNK_KM` (default 1.0), which no deployment sets: with
    // 1000 m chunks the module put every entity `chunk * 1 + pos` from the planet's centre in `step`.
    z_wq = DGS::WorldQuery{};
    z_wq.chunkSizeX = (float)std::atof(DGS::envOr("CHUNK_SIZE_X", "1.0"));
    z_wq.chunkSizeY = (float)std::atof(DGS::envOr("CHUNK_SIZE_Y", "1.0"));
    z_wq.chunkSizeZ = (float)std::atof(DGS::envOr("CHUNK_SIZE_Z", "1.0"));

    const char* so = DGS::envOr("GAME_MODULE_SO", "libharuka_rules.so");
    void* h = dlopen(so, RTLD_NOW);
    if (!h)
    {
        std::cout << "[ZoneNode] no rules module (" << so << "): " << dlerror()
                  << " -> no simulation (S1 only)" << std::endl;
        return;
    }
    auto entry = (const DGS::GameModule* (*)())dlsym(h, "dgs_game_module_v1");
    if (!entry || !(z_mod = entry()) || z_mod->abiVersion != DGS::GAME_MODULE_ABI)
    {
        std::cout << "[ZoneNode] invalid module / ABI != " << DGS::GAME_MODULE_ABI << " -> no simulation" << std::endl;
        dlclose(h); z_mod = nullptr; return;
    }
    if (auto pe = (const DGS::PerceptionModule* (*)())dlsym(h, "dgs_game_perception_v1"))
    {
        const DGS::PerceptionModule* pm = pe();
        if (pm && pm->abiVersion == DGS::PERCEPTION_ABI && pm->perceive) z_perc = pm;
        else std::cout << "[ZoneNode] perception table invalid / ABI != " << DGS::PERCEPTION_ABI
                       << " -> radius only" << std::endl;
    }
    if (auto fe = (const DGS::ZoneField* (*)())dlsym(h, "dgs_game_field_v1"))
    {
        const DGS::ZoneField* zf = fe();
        if (zf && zf->abiVersion == DGS::ZONE_FIELD_ABI && zf->stepField && zf->fieldFor && zf->fieldAction) z_field = zf;
        else std::cout << "[ZoneNode] field table invalid / ABI != " << DGS::ZONE_FIELD_ABI << " -> no field" << std::endl;
    }
    if (!z_mod->step && !z_perc)
    {
        std::cout << "[ZoneNode] module has neither `step` nor perception -> nothing to do with it" << std::endl;
        dlclose(h); z_mod = nullptr; return;
    }
    if (z_mod->createZone) z_zone = z_mod->createZone(&z_wq);
    if (!z_zone)
    {
        std::cout << "[ZoneNode] createZone failed -> no simulation, radius only" << std::endl;
        dlclose(h); z_mod = nullptr; z_perc = nullptr; return;
    }
    std::cout << "[ZoneNode] rules module '" << (z_mod->name ? z_mod->name : "?")
              << "' ABI=" << z_mod->abiVersion
              << (z_mod->step ? " -> zone simulation active" : " -> no `step`, no simulation")
              << (z_perc ? " · perception rule active" : " · radius only")
              << (z_field ? " · field active" : "") << std::endl;
}

float getRAM()
{
    long pages, rss;
    std::ifstream stat_file("/proc/self/statm");
    stat_file >> pages >> rss;
    stat_file.close();

    long total_bytes = rss * sysconf(_SC_PAGESIZE);
    float limit = 512.f * 1024.f * 1024.f;
    return (float)total_bytes / limit;
}

bool isNearBorder(const DGS::EntityTransfer& e,
                  int32_t xMin, int32_t xMax,
                  int32_t yMin, int32_t yMax,
                  int32_t zMin, int32_t zMax,
                  int32_t threshold)
{
    return e.chunkX <= xMin + threshold || e.chunkX >= xMax - threshold ||
           e.chunkY <= yMin + threshold || e.chunkY >= yMax - threshold ||
           e.chunkZ <= zMin + threshold || e.chunkZ >= zMax - threshold;
}

static void angleToQuat(uint16_t angle, float rot[4])
{
    float yaw     = angle * (3.14159265f / 32767.5f);
    float halfYaw = yaw * 0.5f;
    rot[0] = 0.0f;
    rot[1] = sinf(halfYaw);
    rot[2] = 0.0f;
    rot[3] = cosf(halfYaw);
}

// AT-LEAST-ONCE handoff: the entity stays here, owned and simulated, until the head answers
// `ack = 1` ("routed, you may let go"). `ack = 2` means no zone covers that chunk, so it is kept.
// Un-acked handoffs are re-sent on a throttle. See docs/history/2026-09-04-handoff-ack.md
// The joints between the entities this zone owns (group.h): a tractor and its trailer cross zones as
// ONE unit. Global like the module state above — the free functions of the tick need it.
static DGS::JointGraph g_joints;
// WHO DRIVES WHAT (ACTION_CONTROL): group root (or lone world object) -> the player who holds the
// controls. Only that player's updates for those uuids are accepted (see the client update path).
static std::map<uint32_t, uint32_t> g_controllers;

/// Hands the WHOLE group of `root` to the head in one PKT_GROUP_HANDOFF, routed by the root's chunk.
static bool sendGroupHandoff(DGS::TCPSocket& tcp, const std::vector<DGS::EntityTransfer>& entities, uint32_t root)
{
    DGS::GroupHandoff g;
    g.ack = 0; g.root = root;
    auto ctl = g_controllers.find(root);
    g.controller = ctl == g_controllers.end() ? 0u : ctl->second;   // the driver crosses with it
    const std::set<uint32_t> members = g_joints.component(root);
    for (const auto& e : entities)
    {
        if (!members.count(e.uuid)) continue;
        g.members.push_back(e);
        if (e.uuid == root) { g.chunkX = e.chunkX; g.chunkY = e.chunkY; g.chunkZ = e.chunkZ; }
    }
    // Only joints between members we actually HAVE: a member that vanished must not make the
    // receiving zone adopt a joint to nothing (unpackGroupHandoff would refuse the whole packet).
    std::set<uint32_t> have;
    for (const auto& m : g.members) have.insert(m.uuid);
    for (const auto& j : g_joints.jointsOf(root)) if (have.count(j.a) && have.count(j.b)) g.joints.push_back(j);
    DGS::Packet p; DGS::packGroupHandoff(p, g);
    g_bytesTx += p.getSize();
    return tcp.send(tcp.getSocketFD(), p.getRawData(), p.getSize());
}

void checkAndTransfer(DGS::TCPSocket& tcp, std::vector<DGS::EntityTransfer>& entities,
                      std::map<uint32_t, uint64_t>& ownedUntil,
                      std::map<uint32_t, uint64_t>& handoffLastTry,
                      uint64_t retryMs,
                      int32_t xMin, int32_t xMax,
                      int32_t yMin, int32_t yMax,
                      int32_t zMin, int32_t zMax)
{
    for (auto it = entities.begin(); it != entities.end();)
    {
        bool out = it->chunkX < xMin || it->chunkX > xMax ||
                   it->chunkY < yMin || it->chunkY > yMax ||
                   it->chunkZ < zMin || it->chunkZ > zMax;

        // A JOINED member never moves zone on its own: the group goes when its ROOT leaves (group.h).
        if (out && g_joints.isFollower(it->uuid)) { ++it; continue; }

        if (out)
        {
            // Throttle: an un-acked handoff is retried, not spammed once per tick.
            const uint64_t now = nowMs();
            auto lt = handoffLastTry.find(it->uuid);
            if (lt != handoffLastTry.end() && now - lt->second < retryMs) { ++it; continue; }
            const bool first = (lt == handoffLastTry.end());
            handoffLastTry[it->uuid] = now;

            std::cout << "[ZoneNode] Entity " << it->uuid
                      << (first ? " out of bounds. Transferring..." : " handoff not acked yet, re-sending")
                      << std::endl;

            // A group root — or a lone vehicle someone is DRIVING: its controller must cross with it,
            // and only the group packet carries that.
            if (g_joints.isRoot(it->uuid) || g_controllers.count(it->uuid))
            {
                const bool ok = sendGroupHandoff(tcp, entities, it->uuid);
                std::cout << "[ZoneNode] group of " << it->uuid << " ("
                          << g_joints.component(it->uuid).size() << " members) handed off as ONE unit"
                          << (ok ? "" : " -- WRITE FAILED, will retry") << std::endl;
                ++it;   // kept until the head says it landed (PKT_GROUP_HANDOFF ack=1)
                continue;
            }

            // §3.6 handoff: the entity crosses into a neighbouring zone → we cede AUTHORITY explicitly.
            // The head routes it to the new owner by chunk (PKT_REASSIGN), which promotes it (ghost→real).
            DGS::EntityReassign ra{};
            ra.entityUuid = it->uuid;
            ra.chunkX     = it->chunkX;
            ra.chunkY     = it->chunkY;
            ra.chunkZ     = it->chunkZ;
            ra.fromZone   = 0;   // the head fills it in if needed
            ra.toZone     = 0;   // 0 = let the head resolve it by chunk
            ra.ack = 0;   // a REQUEST; the head answers 1 (routed) or 2 (nobody covers that chunk)
            DGS::Packet pRa; pRa.pack(ra);
            const bool okRa = tcp.send(tcp.getSocketFD(), pRa.getRawData(), pRa.getSize());
            g_bytesTx += pRa.getSize();

            // The full state travels too (the new owner needs the complete EntityTransfer).
            DGS::Packet p;
            p.pack(*it);
            const bool okEnt = okRa && tcp.send(tcp.getSocketFD(), p.getRawData(), p.getSize());
            g_bytesTx += p.getSize();

            if (!okRa || !okEnt)
                std::cout << "[ZoneNode] handoff WRITE FAILED for uuid=" << it->uuid
                          << " (keeping it; will retry)" << std::endl;

            // WE KEEP IT. Ownership is only given up when the head says it landed somewhere.
            ++it;
        }
        else ++it;
    }
}

void emitGhostDeltas(DGS::TCPSocket& tcp,
                     const std::vector<DGS::EntityTransfer>& entities,
                     std::map<uint32_t, DGS::EntityTransfer>& lastSnapshot,
                     int32_t xMin, int32_t xMax,
                     int32_t yMin, int32_t yMax,
                     int32_t zMin, int32_t zMax,
                     int32_t threshold)
{
    static DGS::LogBroadcast logs;
    for (const auto& e : entities)
    {
        if (!isNearBorder(e, xMin, xMax, yMin, yMax, zMin, zMax, threshold)) continue;
        const bool log = (e.state & DGS::STATE_WORLD_OWNED) && DGS::isLog(e.data, e.dataSize);
        if (log && !logs.due(e.uuid, e.dataSize, nowMs())) continue;

        DGS::GhostDelta delta{};
        delta.uuid   = e.uuid;
        delta.chunkX = e.chunkX;
        delta.chunkY = e.chunkY;
        delta.chunkZ = e.chunkZ;

        auto it = lastSnapshot.find(e.uuid);
        bool isNew = it == lastSnapshot.end();

        if (isNew ||
            fabsf(e.pos[0] - it->second.pos[0]) > 0.1f ||
            fabsf(e.pos[1] - it->second.pos[1]) > 0.1f ||
            fabsf(e.pos[2] - it->second.pos[2]) > 0.1f ||
            e.angle != it->second.angle)
        {
            delta.dirtyMask |= DGS::DIRTY_TRANSFORM;
            delta.pos[0] = e.pos[0];
            delta.pos[1] = e.pos[1];
            delta.pos[2] = e.pos[2];
            angleToQuat(e.angle, delta.rot);
        }

        // Byte comparison ON PURPOSE (a dirty check, not equality): both sides were memcpy'd off the
        // wire, padding included, and a NaN that did not change must not count as a change.
        if (isNew || std::memcmp(&e.stats, &it->second.stats, sizeof(DGS::Stats)) != 0) // NOLINT(bugprone-suspicious-memory-comparison,cert-exp42-c,cert-flp37-c)
        {
            delta.dirtyMask |= DGS::DIRTY_STATS;
            delta.stats = e.stats;
        }

        if (log)   // a log never moves: all it has to tell is what is written in it
        {
            delta.dirtyMask |= DGS::DIRTY_TRANSFORM | DGS::DIRTY_INVENTORY;
            for (int i = 0; i < 3; ++i) delta.pos[i] = e.pos[i];
            delta.dataSize = e.dataSize;
            std::memcpy(delta.data, e.data, e.dataSize);
        }

        if (delta.dirtyMask == 0) continue;

        DGS::Packet p;
        p.pack(delta);
        tcp.send(tcp.getSocketFD(), p.getRawData(), p.getSize());
        g_bytesTx += p.getSize();
        lastSnapshot[e.uuid] = e;
    }

    for (auto it = lastSnapshot.begin(); it != lastSnapshot.end();)
    {
        bool exists = false;
        for (const auto& e : entities)
            if (e.uuid == it->first) { exists = true; break; }
        it = exists ? std::next(it) : lastSnapshot.erase(it);
    }
}

// The broadcast packs with `dataSize` (a moving player's empty 4 KB blob does not travel), every
// datagram carries its `PacketType` in byte 0, and the snapshot is serialised ONCE per tick.
// See docs/history/2026-09-04-broadcast-full-struct.md
//
// A player is sent what is NEAR them (`INTEREST_RADIUS_M`; 0 = tell everybody about everything).
// This buys scale for a world that is SPREAD OUT, not for a crowd in one place: a hundred players in
// a square is still a hundred squared. See docs/history/2026-09-04-interest-management.md
struct BroadcastFrames
{
    struct Frame
    {
        std::vector<uint8_t> bytes;
        uint32_t uuid;
        float    gx, gy, gz;    // global position, for deciding who is near enough to care
        bool     ground = false;   // a log (log_entity.h): part of the place, not something a character sees or not
    };
    std::vector<Frame> frames;
};

static BroadcastFrames buildBroadcast(const std::vector<DGS::EntityTransfer>& entities,
                                      const std::map<uint32_t, DGS::GhostDelta>& ghosts,
                                      float csX, float csY, float csZ)
{
    BroadcastFrames out;
    out.frames.reserve(entities.size() + ghosts.size());
    static DGS::LogBroadcast logs;
    const uint64_t now = nowMs();

    for (const auto& e : entities)
    {
        if ((e.state & DGS::STATE_WORLD_OWNED) && DGS::isLog(e.data, e.dataSize) && !logs.due(e.uuid, e.dataSize, now)) continue;
        DGS::Packet p;
        p.pack(e);                       // honours dataSize, tags with PKT_ENTITY_TRANSFER
        // Sealed HERE, once, not once per recipient: the same snapshot goes to everybody, and
        // encrypting it N times cost +37 % of loop time at 256 players when it was done inside `send`.
        std::vector<uint8_t> wire;
        DGS::sealForUdp(p.getRawData(), p.getSize(), wire);
        out.frames.push_back({ std::move(wire),
                               e.uuid,
                               e.chunkX * csX + e.pos[0],
                               e.chunkY * csY + e.pos[1],
                               e.chunkZ * csZ + e.pos[2],
                               (e.state & DGS::STATE_WORLD_OWNED) && DGS::isLog(e.data, e.dataSize) });
    }

    for (const auto& [uuid, ghost] : ghosts)
    {
        if (DGS::isLog(ghost.data, ghost.dataSize) && !logs.due((uint32_t)ghost.uuid, ghost.dataSize, now)) continue;
        DGS::Packet p;
        p.pack(ghost);
        std::vector<uint8_t> wire;
        DGS::sealForUdp(p.getRawData(), p.getSize(), wire);
        out.frames.push_back({ std::move(wire),
                               (uint32_t)ghost.uuid,
                               ghost.chunkX * csX + ghost.pos[0],
                               ghost.chunkY * csY + ghost.pos[1],
                               ghost.chunkZ * csZ + ghost.pos[2],
                               DGS::isLog(ghost.data, ghost.dataSize) });
    }
    return out;
}

/// Sends the already-serialised snapshot to one recipient.
///
/// `radiusM <= 0` means everything — which is what an OBSERVER gets: a viewer exists to see the whole
/// zone, and one that only saw a corner of it would be a viewer that lies.
void broadcastToClient(DGS::UDPSocket& udp,
                       const std::string& addr, int port,
                       const BroadcastFrames& snapshot,
                       float radiusM = 0.0f,
                       bool haveCentre = false,
                       float cx = 0, float cy = 0, float cz = 0,
                       uint32_t selfUuid = 0)
{
    const bool filtered = radiusM > 0.0f && haveCentre;
    const float r2 = radiusM * radiusM;

    // BATCHED: one `sendmmsg` per 64 datagrams instead of one `sendto` each (and the address resolved
    // once, not per frame). The broadcast is N×M datagrams a period and the per-datagram syscall was
    // its whole cost: stress_cluster.py had the broadcast phase at p99 33 ms with 128 players.
    static thread_local std::vector<std::pair<const uint8_t*, size_t>> batch;
    batch.clear();
    for (const auto& f : snapshot.frames)
    {
        if (filtered && f.uuid != selfUuid)
        {
            // Its own entity always goes: a player who stopped being told where THEY are would be
            // watching someone else's world.
            const float dx = f.gx - cx, dy = f.gy - cy, dz = f.gz - cz;
            if (dx * dx + dy * dy + dz * dz > r2) continue;
        }
        batch.push_back({ f.bytes.data(), f.bytes.size() });
        g_bytesTx += f.bytes.size();   // already the WIRE size: the frame was sealed when it was built
    }
    udp.sendRawBatch(addr, port, batch);
}

// ── PERCEPTION (perception.h) ────────────────────────────────────────────────────────────────────
// The module's answer for one pair, behind the same crash guard as `step`. A crash suspends the rule
// for good (radius only from then on) — and, since the guard is shared, the module's simulation too:
// a module that segfaulted is not trusted with either.
static int perceiveGuarded(const DGS::PerceiveEntity& o, const DGS::PerceiveEntity& t, float marginM,
                           DGS::PerceiveResult& r)
{
    if (!z_perc || !z_zone || z_susPerc.load()) return 0;
    int ok = 0;
    if (sigsetjmp(z_sigJmp, 1) == 0)
    {
        z_inModule = 1;
        ok = z_perc->perceive(z_zone, &o, &t, marginM, &z_wq, &r);
        z_inModule = 0;
    }
    else
    {
        z_inModule = 0;
        z_susPerc.store(true);
        std::cout << "[ZoneNode] CRASH in the module during perceive -> radius only from now on" << std::endl;
        return 0;
    }
    return ok;
}

// The field's calls, behind the same crash guard: a crash turns the field off for good (entities go on).
static void stepFieldGuarded(uint64_t nowMs)
{
    if (!z_field || !z_zone || z_susField.load()) return;
    if (sigsetjmp(z_sigJmp, 1) == 0)
    {
        z_inModule = 1;
        z_field->stepField(z_zone, &z_wq, nowMs);
        z_inModule = 0;
    }
    else
    {
        z_inModule = 0;
        z_susField.store(true);
        std::cout << "[ZoneNode] CRASH in the module during stepField -> no field from now on" << std::endl;
    }
}

// A player on a new endpoint: the module starts its field over (optional in the table).
static void fieldJoinedGuarded(uint32_t player)
{
    if (!z_field || !z_field->playerJoined || !z_zone || z_susField.load()) return;
    if (sigsetjmp(z_sigJmp, 1) == 0)
    {
        z_inModule = 1;
        z_field->playerJoined(z_zone, player);
        z_inModule = 0;
    }
    else
    {
        z_inModule = 0;
        z_susField.store(true);
        std::cout << "[ZoneNode] CRASH in the module during playerJoined -> no field from now on" << std::endl;
    }
}

// An ACTION_INTERACT the validator accepted, applied by the zone's own module.
static int fieldActionGuarded(uint32_t actor, const double at[3], const uint8_t* payload, uint16_t n)
{
    if (!z_field || !z_zone || z_susField.load()) return 0;
    int ok = 0;
    if (sigsetjmp(z_sigJmp, 1) == 0)
    {
        z_inModule = 1;
        ok = z_field->fieldAction(z_zone, actor, at, payload, n, &z_wq);
        z_inModule = 0;
    }
    else
    {
        z_inModule = 0;
        z_susField.store(true);
        std::cout << "[ZoneNode] CRASH in the module during fieldAction -> no field from now on" << std::endl;
    }
    return ok;
}

// Up to MAX_FIELD_PER_PLAYER_TICK datagrams of the field for one player, each sealed for it like any other packet.
static void sendFieldTo(DGS::UDPSocket& udp, const std::string& addr, int port, uint32_t player)
{
    if (!z_field || !z_zone || z_susField.load()) return;
    uint8_t buf[DGS::MAX_FIELD_BYTES];
    for (int k = 0; k < DGS::MAX_FIELD_PER_PLAYER_TICK; ++k)
    {
        size_t n = 0;
        if (sigsetjmp(z_sigJmp, 1) == 0)
        {
            z_inModule = 1;
            n = z_field->fieldFor(z_zone, player, buf, sizeof(buf));
            z_inModule = 0;
        }
        else
        {
            z_inModule = 0;
            z_susField.store(true);
            std::cout << "[ZoneNode] CRASH in the module during fieldFor -> no field from now on" << std::endl;
            return;
        }
        if (n == 0 || n > sizeof(buf)) return;
        DGS::Packet p;
        DGS::packFieldState(p, buf, (uint16_t)n);
        std::vector<uint8_t> wire;
        DGS::sealForUdp(p.getRawData(), p.getSize(), wire);
        udp.sendRaw(addr, port, wire.data(), wire.size());
        g_bytesTx += wire.size();
    }
}

static DGS::PerceptionConfig perceptionConfigFromEnv()
{
    DGS::PerceptionConfig c;
    c.evalMs     = (uint32_t)std::max(1, std::atoi(DGS::envOr("PERCEPTION_EVAL_MS", "200")));
    c.holdMs     = (uint32_t)std::max(0, std::atoi(DGS::envOr("PERCEPTION_HOLD_MS", "300")));
    c.marginM    = (float)std::atof(DGS::envOr("PERCEPTION_MARGIN_M", "2"));
    c.soundCellM = (float)std::atof(DGS::envOr("PERCEPTION_SOUND_CELL_M", "10"));
    if (!(c.soundCellM > 0.0f)) c.soundCellM = 10.0f;
    return c;
}

/// One player's view of the snapshot through the perception rule: the frames it perceives, ONE datagram
/// with every anonymous sound point, and the uuids it must stop drawing.
static void broadcastPerceived(DGS::UDPSocket& udp, const std::string& addr, int port,
                               const BroadcastFrames& snapshot,
                               const std::vector<DGS::PerceiveEntity>& all,
                               const std::unordered_map<uint32_t, size_t>& frameOf,
                               size_t observerIdx, float radiusM,
                               DGS::PerceptionFilter& filter, uint64_t now)
{
    const DGS::PerceiveEntity& obs = all[observerIdx];
    const uint32_t selfUuid = obs.uuid;

    const double r2 = (double)radiusM * radiusM;
    std::vector<DGS::PerceiveEntity> cand;
    for (const auto& t : all)
    {
        if (t.uuid == selfUuid) continue;
        if (radiusM > 0.0f) {
            const double dx = t.g[0] - obs.g[0], dy = t.g[1] - obs.g[1], dz = t.g[2] - obs.g[2];
            if (dx * dx + dy * dy + dz * dz > r2) continue;
        }
        cand.push_back(t);
    }

    // What the observer DRIVES (ACTION_CONTROL) — the vehicle and its whole group — is always SEEN: a
    // driver who lost sight of their own trailer behind a wall would be steering something invisible.
    auto fn = [](const DGS::PerceiveEntity& o, const DGS::PerceiveEntity& t, float m, DGS::PerceiveResult& r) {
        auto c = g_controllers.find(g_joints.rootOf(t.uuid));
        if (c != g_controllers.end() && c->second == o.uuid) { r.level = DGS::PERCEIVE_SEEN; r.loudness = 0; return 1; }
        return perceiveGuarded(o, t, m, r);
    };
    const DGS::PerceptionFilter::Decision d = filter.evaluate(obs, cand, now, fn);

    static thread_local std::vector<std::pair<const uint8_t*, size_t>> batch;
    batch.clear();
    for (uint32_t u : d.seen)
    {
        auto it = frameOf.find(u);
        if (it == frameOf.end()) continue;
        const auto& f = snapshot.frames[it->second];
        batch.push_back({ f.bytes.data(), f.bytes.size() });
        g_bytesTx += f.bytes.size();
    }
    // The GROUND does not hide: whoever did not know of the pit behind the wall would fall through nothing.
    for (const auto& f : snapshot.frames)
    {
        if (!f.ground) continue;
        const double dx = f.gx - obs.g[0], dy = f.gy - obs.g[1], dz = f.gz - obs.g[2];
        if (radiusM > 0.0f && dx * dx + dy * dy + dz * dz > r2) continue;
        batch.push_back({ f.bytes.data(), f.bytes.size() });
        g_bytesTx += f.bytes.size();
    }
    udp.sendRawBatch(addr, port, batch);
    auto sendSealed = [&](const DGS::Packet& p) {
        std::vector<uint8_t> wire;
        DGS::sealForUdp(p.getRawData(), p.getSize(), wire);   // per recipient: these differ per player
        udp.sendRaw(addr, port, wire.data(), wire.size());
        g_bytesTx += wire.size();
    };
    if (d.soundsChanged) { DGS::Packet p; DGS::packSoundPoints(p, d.sounds); sendSealed(p); }
    for (size_t i = 0; i < d.gone.size(); i += DGS::MAX_GONE_PER_PKT)
    {
        DGS::Packet p;
        DGS::packEntityGone(p, d.gone.data() + i,
                            (uint16_t)std::min<size_t>(DGS::MAX_GONE_PER_PKT, d.gone.size() - i));
        sendSealed(p);
    }
}

struct PendingValidation
{
    uint64_t   deadlineMs;
    uint32_t   retries;
    DGS::EntityTransfer entity;
    float      maxSpeed;
    uint32_t   ownerZone;
    // ⚠️ UNA ACCION SOLO OCURRE SI SE ACEPTA, y esa es toda la diferencia con el movimiento. Una
    // posicion ya esta en `entities` cuando se pregunta —falla abierto, y un sitio mal aceptado se
    // corrige en el siguiente paquete—; una accion CREA algo, y lo creado no se deshace. Asi que la
    // entidad propuesta espera aqui y solo entra en el mundo con el veredicto bueno. Sin validador,
    // sin modulo o con el interruptor abierto, nunca entra: eso es fallar cerrado.
    bool       applyOnAccept = false;
    uint16_t   pendingAction  = 0;   ///< ActionKind, cuando `applyOnAccept`
    uint32_t   actor          = 0;   ///< a quien hay que contestarle
    uint32_t   clientReqId    = 0;   ///< el numero con el que EL reconoce su peticion
    uint32_t   joinOther      = 0;   ///< JOIN/SPLIT: la otra entidad de la union (0 en SPLIT = todas)
};

// Last known GLOBAL position of each entity (baseline for the S1 pre-check and for the REQ).
struct LastPosition
{
    float    gx, gy, gz;
    float    maxSpeed;
    uint64_t tsMs;
    // Metros de margen ACUMULADOS y todavia sin gastar. Ver `s1Plausible`.
    float    budgetM = 0.0f;
};

// Local S1 pre-check (generic, module-agnostic): a fast teleport/speed filter.
// It is the same computation as the validator's fallback, applied BEFORE sending the REQ so the
// network is not saturated. The sender here is the owning zone → this is a plausibility step, not an
// authority one.
/// The margin is a BUCKET in metres that fills at `maxSpeed` m/s of real time; each accepted step
/// spends its distance. Judging per packet (`maxSpeed * dt` between ARRIVALS) would punish packets that
/// bunch up on a busy server or network. The bucket is CAPPED (half a second), so standing still does
/// not bank teleport distance. See docs/history/2026-09-07-s1-judged-the-connection.md
static bool s1Plausible(const DGS::EntityTransfer& e, float csX, float csY, float csZ,
                        LastPosition& last, float dt)
{
    // No early `return true` for `dt <= 0` or a long gap: no elapsed time means no margin, and a long
    // wait cannot exceed the bucket's cap.
    static const float burstS = [] {
        const char* v = std::getenv("S1_BURST_S");
        const float f = v ? (float)std::atof(v) : 0.5f;
        return (f > 0.0f && f < 5.0f) ? f : 0.5f;
    }();

    const float dx = (e.chunkX * csX + e.pos[0]) - last.gx;
    const float dy = (e.chunkY * csY + e.pos[1]) - last.gy;
    const float dz = (e.chunkZ * csZ + e.pos[2]) - last.gz;
    const float dist = std::sqrt(dx*dx + dy*dy + dz*dz);

    last.budgetM += last.maxSpeed * (dt > 0.0f ? dt : 0.0f);
    const float cap = last.maxSpeed * burstS + 1.0f;   // el metro de holgura de siempre
    if (last.budgetM > cap) last.budgetM = cap;

    if (dist > last.budgetM) return false;
    last.budgetM -= dist;
    return true;
}

int main()
{
    // A peer hanging up must not kill the node: SIGPIPE's default action is to terminate. With it
    // ignored, `send` returns EPIPE and the reconnect paths handle it.
    // See docs/history/2026-09-03-sigpipe-kills-nodes.md
    std::signal(SIGPIPE, SIG_IGN);

    // GET /metrics (metrics.h), off unless METRICS_PORT is set.
    DGS::Metrics::init("zone");
    auto& M = DGS::Metrics::Registry::get();
    auto& mTick       = M.histogram("dgs_zone_tick_ms", "Time spent in one zone tick (work, not the sleep)",
                                    { 0.1, 0.25, 0.5, 1, 2, 4, 8, 16.7, 33, 66, 100 });
    auto& mOverrun    = M.counter("dgs_zone_tick_overrun_total", "Ticks whose work exceeded ZONE_TICK_US");
    auto& mEntities   = M.gauge("dgs_zone_entities", "Entities this zone serves");
    auto& mClients    = M.gauge("dgs_zone_clients", "Players this zone broadcasts to");
    auto& mObservers  = M.gauge("dgs_zone_observers", "Read-only observers subscribed");
    auto& mGhosts     = M.gauge("dgs_zone_ghosts", "Ghost entities from neighbour zones");
    auto& mRx         = M.counter("dgs_bytes_rx_total", "Bytes received");
    auto& mTx         = M.counter("dgs_bytes_tx_total", "Bytes sent");
    auto& mS1         = M.counter("dgs_zone_s1_blocked_total", "Updates discarded by the zone's own S1 check (teleport / speed)");
    auto& mValSent    = M.counter("dgs_zone_validations_sent_total", "Validation requests sent to the validator");
    auto& mValTimeout = M.counter("dgs_zone_validation_timeouts_total", "Validation requests that timed out");
    auto& mViolations = M.counter("dgs_zone_violations_total", "Updates the validator rejected");
    auto& mValState   = M.gauge("dgs_zone_validator_state", "0 = no validator (fail-open, S1 only), 1 = ok, 2 = breaker open");
    auto& mHeadUp     = M.gauge("dgs_zone_head_connected", "1 while the link to the head server is up");
    auto& mModCrash   = M.gauge("dgs_module_crashed", "1 once the rules module crashed (simulation/perception suspended)");
    auto& mPercActive = M.gauge("dgs_perception_active", "1 while a perception rule filters what players are sent");
    auto& mPercPairs  = M.gauge("dgs_perception_pairs", "Observer/target pairs the perception filter tracks");
    // WHERE A SLOW TICK GOES. One histogram per phase of the tick, so "the tick is over budget" comes
    // with "and it is THIS part" (the stress test needed it: no profiler is attachable everywhere).
    const std::vector<double> phaseBuckets{ 0.1, 0.25, 0.5, 1, 2, 4, 8, 16.7, 33, 66, 100 };
    auto& mPhUdp   = M.histogram("dgs_zone_phase_udp_ms",   "Tick phase: reading/processing client UDP", phaseBuckets);
    auto& mPhVal   = M.histogram("dgs_zone_phase_val_ms",   "Tick phase: validator verdicts + timeouts", phaseBuckets);
    auto& mPhHead  = M.histogram("dgs_zone_phase_head_ms",  "Tick phase: messages from the head", phaseBuckets);
    auto& mPhSim   = M.histogram("dgs_zone_phase_sim_ms",   "Tick phase: GC + module step", phaseBuckets);
    auto& mPhXfer  = M.histogram("dgs_zone_phase_xfer_ms",  "Tick phase: handoffs + ghost deltas", phaseBuckets);
    auto& mPhBcast = M.histogram("dgs_zone_phase_bcast_ms", "Tick phase: broadcast to clients/observers", phaseBuckets);
    auto& mPhRest  = M.histogram("dgs_zone_phase_rest_ms",  "Tick phase: metrics/status to the head", phaseBuckets);

    DGS::UDPSocket udp_zone_node;
    DGS::TCPSocket tcp_zone_node;

    std::vector<DGS::EntityTransfer>          entities;
    std::map<uint32_t, DGS::EntityTransfer>   lastSnapshot;
    std::map<uint32_t, DGS::GhostDelta>       ghostEntities;
    std::map<uint32_t, uint64_t>              ghostLastSeen;  // uuid → last time we saw its ghost (promotion TTL)
    std::map<uint32_t, std::pair<std::string, int>> clientMap; // uuid → {addr, port}
    std::map<uint32_t, uint64_t>              entityOwnedUntil; // uuid → until when I AM the owner (lease §3.6)
    std::map<uint32_t, uint64_t>              lastActiveSeen;   // uuid → last time the client reported (GC)
    std::map<uint32_t, uint64_t>              handoffLastTry;   // uuid → last handoff attempt (at-least-once)
    uint64_t lastStepMs = 0;

    const char* headHost  = DGS::envOr("HEAD_SERVER_HOST", "head-server");
    int         headPort  = std::atoi(DGS::envOr("HEAD_SERVER_PORT", "24424"));
    // What players are told to send to. With ZONE_PUBLIC_HOST (the orchestrator sets it when the
    // cluster has DGS_PUBLIC_DOMAIN) it is "zone-N.<domain>,<ip>": the name, and the IP as the fallback
    // when DNS does not answer (host.h). Without it, the IP alone, as always.
    const std::string zoneAnnounce = [] {
        const std::string ip  = DGS::envOr("MY_POD_IP", "127.0.0.1");
        const std::string pub = DGS::envOr("ZONE_PUBLIC_HOST", "");
        return pub.empty() ? ip : pub + "," + ip;
    }();
    const char* zoneAddr  = zoneAnnounce.c_str();
    int         udpPort   = std::atoi(DGS::envOr("ZONE_UDP_PORT", "24425"));
    int32_t     threshold = std::atoi(DGS::envOr("GHOST_THRESHOLD", "1"));

    if (!udp_zone_node.bind(udpPort))
    {
        std::cerr << "[ZoneNode] Failed to bind UDP on port " << udpPort << std::endl;
        return 1;
    }
    std::cout << "[ZoneNode] UDP listening on :" << udpPort << std::endl;

    // NON-BLOCKING UDP: ingest only takes what is already queued (bounded by time); the tick's own sleep
    // paces the loop. A receive timeout would make the drain chase live traffic.
    // See docs/history/2026-11-29-zone-udp-nonblocking.md
    {
        const int ufd = udp_zone_node.getSocketFD();
        fcntl(ufd, F_SETFL, fcntl(ufd, F_GETFL, 0) | O_NONBLOCK);
    }

    auto connectToHead = [&]() -> bool {
        tcp_zone_node = DGS::TCPSocket();
        for (int attempt = 1; ; ++attempt)
        {
            if (tcp_zone_node.connect(headHost, headPort))
            {
                DGS::sendAuth(tcp_zone_node);   // the head will not register a zone without it
                struct timeval tvTCP { 0, 100000 };
                setsockopt(tcp_zone_node.getSocketFD(), SOL_SOCKET, SO_RCVTIMEO, &tvTCP, sizeof(tvTCP));
                std::cout << "[ZoneNode] Connected to HeadServer (attempt " << attempt << ")" << std::endl;
                return true;
            }
            std::cerr << "[ZoneNode] Retrying connection to HeadServer..." << std::endl;
            sleep(3);
        }
    };

    connectToHead();   // start-up only: a zone with no head has never been told anything, so it waits

    // The world clock, followed in the background (never blocks the tick; see world_clock.h).
    z_world.start(DGS::envOr("WORLD_HOST", "world"), std::atoi(DGS::envOr("WORLD_PORT", "24431")), "ZoneNode");

    // Reconnecting to the head must not stop the tick: one bounded attempt (`HEAD_CONNECT_MS`) per
    // `HEAD_RETRY_MS`, on a background thread, backing off to 30 s; the tick carries on in between.
    // See docs/history/2026-11-28-head-reconnect-stops-tick.md
    const int      HEAD_CONNECT_MS   = std::atoi(DGS::envOr("HEAD_CONNECT_MS", "300"));
    const uint64_t HEAD_RETRY_MS     = (uint64_t)std::atoi(DGS::envOr("HEAD_RETRY_MS", "1000"));
    const uint64_t HEAD_RETRY_MAX_MS = 30000;
    bool     headUp        = true;
    uint64_t headNextTryMs = 0;
    uint64_t headBackoffMs = HEAD_RETRY_MS;
    auto headLost = [&](const char* why) {
        if (!headUp) return;
        std::cerr << "[ZoneNode] " << why << " -> reconnecting in the background (the tick goes on)" << std::endl;
        headUp = false;
        headNextTryMs = 0;
        headBackoffMs = HEAD_RETRY_MS;
    };
    auto tryReconnectHead = [&]() {
        if (headUp || nowMs() < headNextTryMs) return;
        tcp_zone_node = DGS::TCPSocket();
        if (tcp_zone_node.connect(headHost, headPort, HEAD_CONNECT_MS))
        {
            DGS::sendAuth(tcp_zone_node);
            struct timeval tvTCP { 0, 100000 };
            setsockopt(tcp_zone_node.getSocketFD(), SOL_SOCKET, SO_RCVTIMEO, &tvTCP, sizeof(tvTCP));
            std::cout << "[ZoneNode] Reconnected to HeadServer" << std::endl;
            headUp = true;
            return;
        }
        headNextTryMs = nowMs() + headBackoffMs;
        headBackoffMs = std::min(headBackoffMs * 2, HEAD_RETRY_MAX_MS);
    };

    // ---- P2: validation request-ack against the VALIDATOR ----
    const char* validHost = DGS::envOr("VALIDATOR_HOST", "validador");
    int         validPort = std::atoi(DGS::envOr("VALIDATOR_TCP_PORT", "24428"));
    DGS::TCPSocket tcp_validator;

    // BOUNDED AND SPACED retry: an unbounded reconnect on every timeout can fill the validator's accept
    // queue and block the node. See docs/history/2026-09-03-validator-circuit-breaker.md
    uint64_t lastValidatorTryMs = 0;
    const uint64_t VALIDATOR_RETRY_MS =
        (uint64_t)std::atoi(DGS::envOr("VALIDATOR_RETRY_MS", "2000"));
    // Wait between retries: grows on failure, resets on success. Without the growth an UNREACHABLE
    // validator (packets dropped, not refused) costs `VALIDATOR_CONNECT_MS` every `VALIDATOR_RETRY_MS`
    // forever — 25 % of the tick thrown away indefinitely.
    uint64_t validatorRetryMs = VALIDATOR_RETRY_MS;
    const uint64_t VALIDATOR_RETRY_MAX_MS = (uint64_t)std::atoi(
        DGS::envOr("VALIDATOR_RETRY_MAX_MS", "30000"));
    // 500 ms: a deadline that is actually short. This `connect` lives INSIDE the tick, so its worst case
    // is time the node spends serving nobody.
    const int VALIDATOR_CONNECT_MS =
        std::atoi(DGS::envOr("VALIDATOR_CONNECT_MS", "500"));

    std::unordered_set<uint32_t> toldValidator;   // world objects THIS validator connection knows (see ACT_RESTORE)
    auto connectToValidator = [&]() -> bool {
        lastValidatorTryMs = nowMs();
        tcp_validator = DGS::TCPSocket();
        if (tcp_validator.connect(validHost, validPort, VALIDATOR_CONNECT_MS))
        {
            DGS::sendAuth(tcp_validator);   // first thing on the wire, before any request
            struct timeval tvVAL { 0, 5000 };   // 5 ms: does not stall the simulation tick
            setsockopt(tcp_validator.getSocketFD(), SOL_SOCKET, SO_RCVTIMEO, &tvVAL, sizeof(tvVAL));
            std::cout << "[ZoneNode] P2: connected to Validator " << validHost << ":" << validPort << std::endl;
            validatorRetryMs = VALIDATOR_RETRY_MS;
            toldValidator.clear();
            return true;
        }
        validatorRetryMs = std::min(validatorRetryMs * 2, VALIDATOR_RETRY_MAX_MS);
        std::cout << "[ZoneNode] P2: Validator unavailable at " << validHost << ":" << validPort
                  << " (fail-open: local S1; next attempt in " << validatorRetryMs << " ms)" << std::endl;
        return false;
    };
    bool validated = connectToValidator();
    // THE CONNECTION IS GONE (the validator closed it, or a send failed): say so, and let the spaced reconnect below
    // take over. Before, only an UNANSWERED validation noticed; a validator that restarted (a k8s rollout) left the zone
    // holding a dead socket, and every action ended as "could not send" until the zone itself restarted.
    auto validatorLost = [&](const char* why) {
        if (!validated) return;
        validated = false;
        std::cout << "[ZoneNode] P2: lost the Validator (" << why << ") -> reconnecting, next attempt in "
                  << validatorRetryMs << " ms" << std::endl;
    };

    // ---- P7 (§3.7): the ZONE subscribes to the social node. The zone NEVER decides account matters:
    // it applies what the social node tells it (bans/permissions → banned players are blocked at entry).
    // The local chat channel is emitted by the zone through spatial interest; every other channel is
    // routed by the social node (subscription fan-out).
    const char* socialHost = DGS::envOr("SOCIAL_HOST", "social");
    int         socialPort = std::atoi(DGS::envOr("SOCIAL_TCP_PORT", "24430"));
    DGS::TCPSocket tcp_social;
    if (tcp_social.connect(socialHost, socialPort))
    {
        DGS::sendAuth(tcp_social);
        struct timeval tvSOC { 0, 5000 };
        setsockopt(tcp_social.getSocketFD(), SOL_SOCKET, SO_RCVTIMEO, &tvSOC, sizeof(tvSOC));
        std::cout << "[ZoneNode] P7: subscribed to the social node " << socialHost << ":" << socialPort << std::endl;
    }
    else
        std::cout << "[ZoneNode] P7: social node unavailable at " << socialHost << ":"
                  << socialPort << " (no local bans)" << std::endl;

    z_installCrashGuard();       // crash containment for the .so (§3.5)
    loadZoneModule();            // the project's rules module (or no simulation)

    std::map<uint32_t, LastPosition>  lastPosition;       // uuid → baseline
    std::map<uint32_t, uint64_t>      lastChatAt;         // uuid → last LOCAL chat (anti-spam)
    std::map<uint32_t, PendingValidation> pendingValid;   // requestId -> in flight
    std::map<uint32_t, uint64_t>      lastReqMs;          // uuid → last REQ sent (throttle)

    // Read-only observers: "addr:port" → { endpoint, lease deadline }. Kept apart from `clientMap` on
    // purpose (see the PKT_OBSERVE branch below).
    struct ObserverEntry { std::pair<std::string, int> endpoint; uint64_t leaseUntilMs; };
    std::map<std::string, ObserverEntry> observers;
    const uint64_t OBSERVER_LEASE_MS =
        (uint64_t)std::atoi(DGS::envOr("OBSERVER_LEASE_MS", "5000"));
    // Shared secret an observer must present. NO DEFAULT ON PURPOSE: a default would be published in
    // this file and would therefore be no secret, and an operator who never sets one would be running
    // with the feed wide open while believing it was protected. Unset means observers are refused.
    const std::string observeToken =
        DGS::envOr("DGS_OBSERVE_TOKEN", "");
    const size_t OBSERVER_MAX =
        (size_t)std::atoi(DGS::envOr("OBSERVER_MAX", "8"));
    std::cout << "[ZoneNode] observers: "
              << (observeToken.empty() ? "DISABLED (DGS_OBSERVE_TOKEN unset)"
                                       : "token required, max " + std::to_string(OBSERVER_MAX))
              << std::endl;
    std::map<uint32_t, uint64_t>      bannedUntilMs;      // P7: uuid → blocked until (0 = forever)

    // How long an un-acked handoff waits before being re-sent. It is a retry, not a spin: the entity
    // stays owned and simulated here in the meantime.
    const uint64_t HANDOFF_RETRY_MS =
        (uint64_t)std::atoi(DGS::envOr("HANDOFF_RETRY_MS", "1000"));

    // How far a player is told about. 0 = tell everybody about everything, which is what the capacity
    // numbers in the README were measured against.
    // Same as the social node's per-uuid limit: one person, one voice, at a human rate.
    const uint64_t LOCAL_CHAT_RATE_MS =
        (uint64_t)std::atoi(DGS::envOr("CHAT_RATE_MS", "500"));

    // El techo de velocidad de un JUGADOR, en metros por segundo, y es del servidor porque el cliente
    // no puede declarar el numero con el que se le juzga (ver la nota en la entrada UDP). Por defecto
    // 150: por encima de correr, saltar y caer —la gravedad llega a ~50 m/s en cinco segundos— y muy
    // por debajo de un teleport. Un juego con vehiculos tendra que subirlo, y ese es exactamente el
    // tipo de decision que pertenece al despliegue y no al jugador.
    const float CLIENT_MAX_SPEED_MPS =
        (float)std::atof(DGS::envOr("CLIENT_MAX_SPEED_MPS", "150"));

    const float INTEREST_RADIUS_M =
        (float)std::atof(DGS::envOr("INTEREST_RADIUS_M", "0"));

    uint32_t reqSeq      = 1;
    uint32_t statSent    = 0;
    uint32_t statTimeout = 0;
    uint32_t statViolations = 0;
    uint32_t statRejected   = 0;   // violations caught by S1 (never even emitted)
    uint64_t lastStatusMs  = 0;
    uint8_t  cbState       = 0;    // 0=CLOSED, 1=OPEN (temporary eviction)
    uint64_t cbOpenUntil   = 0;
    uint32_t cbOpenCount   = 0;
    constexpr uint32_t CB_MAX_OPEN = 3;              // how many trips before we fail closed
    constexpr uint64_t CB_OPEN_MS  = 2000;           // how long it stays OPEN before retrying

    auto circuitBreakerOk = [&]() -> bool {
        if (!validated) return true;                       // fail-open: S1 only
        if (cbState == 1 && nowMs() < cbOpenUntil) return false;
        return true;
    };

    // ONE `poll` decides which sockets have something, and only those are read: an empty socket costs
    // nothing instead of its timeout. `poll` before a blocking read keeps `recvAll` safe (non-blocking
    // sockets could return EAGAIN mid-message and desynchronise the stream).
    // It also asks TLS: OpenSSL may hold decrypted bytes the kernel no longer reports as readable.
    // See docs/history/2026-09-04-tick-blocking-waits.md
    auto readable = [](DGS::TCPSocket& s, int fd, int timeoutMs) -> bool {
        if (fd < 0) return false;
        if (s.pending(fd)) return true;                     // already decrypted and waiting
        pollfd p{ fd, POLLIN, 0 };
        if (!(::poll(&p, 1, timeoutMs) > 0 && (p.revents & POLLIN))) return false;
        // Readable at the kernel is not the same as readable at the application once TLS is on: a
        // TLS 1.3 `NewSessionTicket` arriving after the handshake looks exactly like data here, and
        // the blocking read that follows would wait for a message nobody sent. Ask the layer that
        // can tell the difference.
        return s.tlsEnabled() ? s.pending(fd) : true;
    };

    // The region this zone serves, and the size of a chunk. Read ONCE (they cannot change inside a
    // process); the restore below needs them to know what to ask for.
    //
    // The default is "the whole world", so the orchestrator's model — start with one zone covering
    // everything and let SPLIT subdivide it under load — works without guessing spawn points.
    // See docs/history/2026-09-07-zone-default-region.md
    //
    // Why ±1e6 chunks and not INT32_MIN..INT32_MAX: three places do arithmetic on these bounds that
    // would overflow at the extremes — `isNearBorder` computes `xMax - threshold`, the drain computes
    // `(xMin + xMax) / 2` and `xMax - xMin`, and the region hash computes `xMin * 31 + yMin * 17`.
    // ±1e6 keeps every one of those inside int32 and is still 2000000 km across at 1 km chunks, which
    // is 50x the circumference of the Earth.
    // ⚠️ THE MAXIMA ARE NOT const: CMD_TRANSFER_SERVER (a SPLIT) shrinks one of them at runtime, and
    // which one depends on the axis the orchestrator chose. See the PKT_COMMAND handler.
    int32_t       xMin = std::atoi(DGS::envOr("CHUNK_X_MIN", "-1000000"));
    int32_t       xMax = std::atoi(DGS::envOr("CHUNK_X_MAX", "1000000"));
    int32_t       yMin = std::atoi(DGS::envOr("CHUNK_Y_MIN", "-1000000"));
    int32_t       yMax = std::atoi(DGS::envOr("CHUNK_Y_MAX", "1000000"));
    int32_t       zMin = std::atoi(DGS::envOr("CHUNK_Z_MIN", "-1000000"));
    int32_t       zMax = std::atoi(DGS::envOr("CHUNK_Z_MAX", "1000000"));
    const float   csX  = (float)std::atof(DGS::envOr("CHUNK_SIZE_X", "1.0"));
    const float   csY  = (float)std::atof(DGS::envOr("CHUNK_SIZE_Y", "1.0"));
    const float   csZ  = (float)std::atof(DGS::envOr("CHUNK_SIZE_Z", "1.0"));

    // ── RESTORE FROM PERSISTENCE ────────────────────────────────────────────────────────────────
    // One PKT_PERSIST_RANGE for exactly the chunks this zone serves; the answer is a stream of entities
    // ended by a PKT_NONE. BEST EFFORT: a zone must come up with no persistence node at all, so a failure
    // here is a log line, not a refusal to start. Restored entities take an ORDINARY LEASE: the restore
    // repopulates the world, it does not pin it. See docs/history/2026-09-04-zone-restore-and-write-through.md
    // ── THE PERSISTENCE LINK ────────────────────────────────────────────────────────────────────
    // NOTHING HERE MAY RUN ON THE TICK THREAD — not the connect, and above all not the name resolution
    // before it. Every connect happens on a worker; the loop only touches an already-connected socket.
    // A zone must start, and keep ticking, whether or not there is a database.
    // See docs/history/2026-09-04-blocking-connect-dns.md
    const char* persHost = DGS::envOr("PERSISTENCE_HOST", "persistence");
    const int   persPort = std::atoi(DGS::envOr("PERSISTENCE_PORT", "24429"));
    const bool  restoreEnabled = !(std::string(DGS::envOr("ZONE_RESTORE", "")) == "0");

    DGS::TCPSocket tcp_persistence;
    bool     persistenceUp = false;
    uint64_t lastPersistMs = 0;
    DGS::ItemTally itemTally;               // what the players of this zone obtained, all together
    DGS::PlayerStatsCounter playerStats;   // play time, distance, pieces: what THIS zone accepted
    uint64_t lastStatsMs = 0;
    uint64_t lastLinkTryMs = 0;

    std::mutex                        linkMtx;
    std::unique_ptr<DGS::TCPSocket>   linkReady;        // connected by the worker, taken by the loop
    std::vector<DGS::EntityTransfer>  restorePending;   // what the region query brought back
    std::atomic<bool>                 linkPending{false};
    bool                              restoreMerged = !restoreEnabled;
    std::thread                       linkThread;

    // Connects on a worker thread and, the first time, asks for this zone's region. The socket is left
    // connected and handed to the loop; the loop never resolves or connects anything itself.
    auto spawnLink = [&](bool doRestore) {
        if (linkPending.load()) return;
        if (linkThread.joinable()) linkThread.join();
        linkPending = true;
        lastLinkTryMs = nowMs();
        linkThread = std::thread([&, doRestore]() {
            auto sock = std::unique_ptr<DGS::TCPSocket>(new DGS::TCPSocket());
            if (sock->connect(persHost, persPort, 500)) DGS::sendAuth(*sock);
            else
            {
                if (doRestore)
                    std::cout << "[ZoneNode] no persistence at " << persHost << ":" << persPort
                              << " -> starting with an empty world" << std::endl;
                linkPending = false;
                return;
            }

            if (doRestore)
            {
                DGS::PersistRange range{};
                range.chunkXMin = xMin; range.chunkXMax = xMax;
                range.chunkYMin = yMin; range.chunkYMax = yMax;
                range.chunkZMin = zMin; range.chunkZMax = zMax;
                range.limit     = (uint32_t)std::atoi(DGS::envOr("ZONE_RESTORE_MAX", "1024"));

                DGS::Packet req; req.packPersistRange(range);
                sock->send(sock->getSocketFD(), req.getRawData(), req.getSize());

                // Read answers until the PKT_NONE terminator or the deadline. The terminator is what
                // lets "this region is empty" be an ANSWER instead of a timeout. One receive is one
                // packet: `TCPSocket` length-prefixes every message.
                const int restoreMs = std::atoi(DGS::envOr("ZONE_RESTORE_MS", "2000"));
                uint8_t buf[8192];
                const uint64_t deadline = nowMs() + (uint64_t)restoreMs;
                bool done = false;
                std::vector<DGS::EntityTransfer> got;

                while (!done && nowMs() < deadline)
                {
                    pollfd pfd{ sock->getSocketFD(), POLLIN, 0 };
                    if (!sock->pending(sock->getSocketFD()))
                    {
                        if (::poll(&pfd, 1, 50) <= 0 || !(pfd.revents & POLLIN)) continue;
                        if (sock->tlsEnabled() && !sock->pending(sock->getSocketFD())) continue;
                    }
                    const int n = sock->receive(sock->getSocketFD(), buf, sizeof(buf));
                    if (n <= 0) break;

                    {
                        DGS::Packet p; p.setBuffer(buf, (size_t)n);
                        if (p.getType() == DGS::PKT_NONE) { done = true; break; }

                        DGS::EntityTransfer e{};
                        if (!p.tryUnpackEntityTransfer(e)) continue;

                        // Trust the bounds we ASKED for, not the answer: a document outside this zone
                        // belongs to a neighbour, and claiming it would give one entity two owners —
                        // the single thing this architecture exists to prevent.
                        if (e.chunkX < xMin || e.chunkX > xMax ||
                            e.chunkY < yMin || e.chunkY > yMax ||
                            e.chunkZ < zMin || e.chunkZ > zMax) continue;

                        got.push_back(e);
                    }
                }
                std::cout << "[ZoneNode] restored " << got.size() << " entities from persistence"
                          << (done ? "" : " (answer incomplete: deadline or closed connection)")
                          << std::endl;
                { std::lock_guard<std::mutex> lk(linkMtx); restorePending = std::move(got); }
            }

            { std::lock_guard<std::mutex> lk(linkMtx); linkReady = std::move(sock); }
            linkPending = false;
        });
    };

    if (!restoreEnabled) std::cout << "[ZoneNode] restore disabled (ZONE_RESTORE=0)" << std::endl;
    spawnLink(restoreEnabled);

    while (true)
    {
        const auto tickStart = std::chrono::steady_clock::now();
        auto phaseT = tickStart;
        auto phase = [&phaseT](DGS::Metrics::Histogram& h) {
            const auto n = std::chrono::steady_clock::now();
            h.observe(std::chrono::duration<double, std::milli>(n - phaseT).count());
            phaseT = n;
        };

        // The connected socket, and the restored world, arrive here — whenever the worker got round to
        // them. Taking them costs a mutex and nothing else: no resolving, no connecting, no waiting.
        {
            std::lock_guard<std::mutex> lk(linkMtx);
            if (linkReady)
            {
                tcp_persistence = std::move(*linkReady);
                linkReady.reset();
                persistenceUp = true;
            }
        }

        if (!restoreMerged && !linkPending.load())
        {
            restoreMerged = true;

            std::vector<DGS::EntityTransfer> incoming;
            { std::lock_guard<std::mutex> lk(linkMtx); incoming.swap(restorePending); }   // defined-empty afterwards, unlike a moved-from vector

            const uint64_t lease = (uint64_t)std::atoi(DGS::envOr("ENTITY_LEASE_MS", "3000"));
            int merged = 0, skipped = 0;
            for (const auto& e : incoming)
            {
                // A client already talking about this entity is newer than anything stored. Restoring
                // over it would drag a connected player back to their last save.
                if (lastActiveSeen.count(e.uuid)) { ++skipped; continue; }
                if (DGS::isLog(e.data, e.dataSize) && DGS::restoreLog(entities, e)) { toldValidator.erase(e.uuid); ++merged; continue; }

                entities.push_back(e);
                entityOwnedUntil[e.uuid] = nowMs() + lease;
                lastActiveSeen[e.uuid]   = nowMs();
                lastPosition[e.uuid] = { e.chunkX * csX + e.pos[0],
                                         e.chunkY * csY + e.pos[1],
                                         e.chunkZ * csZ + e.pos[2],
                                         e.stats.speed[0], nowMs() };
                ++merged;
            }
            if (merged > 0 || skipped > 0)
                std::cout << "[ZoneNode] merged " << merged << " restored entities"
                          << (skipped ? " (" + std::to_string(skipped) + " already live, kept)" : "")
                          << std::endl;
        }

        // Receive UDP from clients — DRAIN the socket, do not take one datagram per tick.
        //
        // A `continue` inside this loop skips THIS datagram only, never the rest of the tick.
        // See docs/history/2026-09-03-udp-one-datagram-per-tick.md
        //
        // Bounded on purpose: a flood must not let ingest starve the rest of the tick.
        const int UDP_DRAIN_MAX =
            std::atoi(DGS::envOr("ZONE_UDP_DRAIN_MAX", "256"));
        const auto udpDrainUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(4);
        for (int drained = 0; drained < UDP_DRAIN_MAX && std::chrono::steady_clock::now() < udpDrainUntil; ++drained)
        {
            uint8_t udpBuf[sizeof(DGS::EntityTransfer)];
            std::string clientAddr;
            int clientPort = 0;
            int udpBytes = udp_zone_node.receive(udpBuf, sizeof(udpBuf), clientAddr, clientPort);
            if (udpBytes <= 0) break;               // nothing left waiting: on with the tick
            g_bytesRx += (uint64_t)udpBytes;

            // ── WHO IS TALKING ───────────────────────────────────────────────────────────────────
            // With per-session keys (DGS_UDP_MASTER) the datagram says who sealed it: the session id (== the
            // player's uuid, issued by the login) is bound into the AEAD tag. An uplink may only speak for ITS
            // session's uuid (and the vehicles that uuid drives); the GROUP key, which every client holds to read
            // the broadcast, proves nothing and is refused for anything a player says. Without DGS_UDP_MASTER the
            // zone cannot tell players apart and says so once at start-up (dev clusters only).
            // See docs/history/2026-11-29-udp-identity.md
            static const bool enforceSessions = DGS::udpSessionsEnforced();
            static const bool saidOnce = [] {
                if (!DGS::udpSessionsEnforced())
                    std::cout << "[ZoneNode] ⚠ DGS_UDP_MASTER unset: uplinks are NOT bound to a session -- "
                                 "any client can speak for any uuid (dev only)" << std::endl;
                return true;
            }();
            (void)saidOnce;
            const uint32_t speaker = DGS::udpLastSession();   // 0 = group key / clear: nobody in particular
            auto speaksFor = [&](uint32_t uuid) -> bool {
                if (!enforceSessions) return true;
                return speaker != 0 && speaker == uuid;
            };

            // ⚠️ QUE LLEGA, cuando hay que averiguar por que algo no pasa. Un datagrama de un tipo
            // que esta cadena no reconoce se ignora en silencio, asi que "no llego" y "llego y no lo
            // entendi" se ven exactamente igual desde fuera. Con `ZONE_TRACE_UDP=1` se distinguen.
            // Apagado por defecto: son diez lineas por segundo y por jugador.
            {
                static const bool traceUdp = std::getenv("ZONE_TRACE_UDP") != nullptr;
                if (traceUdp)
                    std::cout << "[ZoneNode] udp tipo=" << (int)udpBuf[0] << " " << udpBytes
                              << " bytes de " << clientAddr << ":" << clientPort << std::endl;
            }

            // READ-ONLY OBSERVER (viewer / ops tooling). A PKT_OBSERVE datagram subscribes the sender
            // to the same stream the zone already broadcasts to its clients. It is deliberately NOT
            // routed through the client path: an observer never lands in `clientMap`, never gets a
            // uuid, never takes a lease and never becomes an entity — subscribing must not be a way to
            // put something into the world. And it is a LEASE, refreshed by re-sending: a viewer that
            // closes its window stops being fed instead of collecting 10 datagrams a second for ever.
            //
            // It carries a token and the zone FAILS CLOSED: with `DGS_OBSERVE_TOKEN` unset there are no
            // observers at all, so forgetting to configure it cannot leave the feed open.
            // See docs/history/2026-09-04-observer-unauthenticated.md
            //
            // What this does NOT do, and it must be said: the token travels in clear in a datagram.
            // It closes "anyone who can reach the port", not "anyone who can read the wire" — on an
            // untrusted path it is sniffable and replayable. The real answer is DTLS or a private
            // network for the observer plane; this is the floor, not the ceiling.
            if (udpBytes >= 1 && udpBuf[0] == DGS::PKT_OBSERVE)
            {
                // Every outcome (accepted, bad token, observer cap) answers a PKT_OBSERVE_ACK over the same sealed
                // plane as the feed, so the viewer can tell a refusal from "nothing to see".
                auto observeAck = [&](uint8_t accepted, uint32_t leaseMs, const std::string& reason) {
                    DGS::Packet ack; ack.packObserveAck(accepted, leaseMs, reason);
                    std::vector<uint8_t> wire;
                    DGS::sealForUdp(ack.getRawData(), ack.getSize(), wire);
                    udp_zone_node.sendRaw(clientAddr, clientPort, wire.data(), wire.size());
                };
                if (observeToken.empty())
                {
                    statRejected++;
                    observeAck(0, 0, "no token");   // fail closed...
                    continue;
                }

                std::string offered;
                try {
                    DGS::Packet op;
                    op.setBuffer(udpBuf, (size_t)udpBytes);
                    op.unpackPacketType();
                    offered = op.readString();
                } catch (const std::exception&) { statRejected++; continue; }

                // Length first, then a comparison that does not return early on the first wrong byte.
                bool ok = offered.size() == observeToken.size();
                if (ok) {
                    unsigned char diff = 0;
                    for (size_t i = 0; i < offered.size(); ++i)
                        diff |= (unsigned char)(offered[i] ^ observeToken[i]);
                    ok = (diff == 0);
                }
                const std::string key = clientAddr + ":" + std::to_string(clientPort);
                if (!ok)
                {
                    statRejected++;
                    std::cout << "[ZoneNode] observer REJECTED (bad token) " << key << std::endl;
                    observeAck(0, 0, "token");
                    continue;
                }
                // A cap even for authenticated observers: each one multiplies the zone's egress by a
                // whole extra client, so a leaked token must not turn into an amplifier.
                if (!observers.count(key) && observers.size() >= OBSERVER_MAX)
                {
                    statRejected++;
                    std::cout << "[ZoneNode] observer REJECTED (limit " << OBSERVER_MAX << ") "
                              << key << std::endl;
                    observeAck(0, 0, "limit");
                    continue;
                }
                if (!observers.count(key))
                    std::cout << "[ZoneNode] observer subscribed " << key << std::endl;
                observers[key] = { { clientAddr, clientPort }, nowMs() + OBSERVER_LEASE_MS };
                observeAck(1, OBSERVER_LEASE_MS, "");
            }
            // ── LOCAL CHAT (§3.7 `CHAT_LOCAL`) ──────────────────────────────────────────────────
            // It belongs here because "local" means WHO IS NEAR YOU, and the zone is the only process that knows
            // (it decides exactly that every tick for the broadcast).
            // See docs/history/2026-09-07-local-chat-unimplemented.md
            //
            // So it travels the plane it belongs to: the client's UDP link, sealed like everything else
            // on it, filtered by the same interest radius, and never touching the social node or the
            // head. Nothing else in the system has to grow a subscription model for it.
            else if (udpBuf[0] == DGS::PKT_CHAT)
            {
                DGS::ChatMessage cm{};
                try {
                    DGS::Packet cp;
                    cp.setBuffer(udpBuf, (size_t)udpBytes);
                    cm = cp.unpackChatMessage();
                } catch (const std::exception&) { statRejected++; continue; }

                if (cm.channel != DGS::CHAT_LOCAL) { statRejected++; continue; }   // not ours
                if (!speaksFor(cm.uuid)) { statRejected++; continue; }               // chatting as someone else

                // The ban list this zone already keeps for movement applies to speech as well: a
                // banned player who cannot enter the world has no business being heard in it.
                auto bIt = bannedUntilMs.find(cm.uuid);
                if (bIt != bannedUntilMs.end() && (bIt->second == 0 || nowMs() < bIt->second))
                { statRejected++; continue; }

                // Same rate as the social node's, and for the same reason: one uuid must not be able
                // to make the zone fan out faster than a person can type.
                const uint64_t nowChat = nowMs();
                auto lc = lastChatAt.find(cm.uuid);
                if (lc != lastChatAt.end() && nowChat - lc->second < LOCAL_CHAT_RATE_MS)
                { statRejected++; continue; }
                lastChatAt[cm.uuid] = nowChat;

                // Where the speaker is. Without a position we cannot say who is near them, and
                // shouting to the whole zone would be the opposite of what this channel means.
                auto sp = lastPosition.find(cm.uuid);
                if (sp == lastPosition.end()) { statRejected++; continue; }

                cm.timestampMs = (uint32_t)nowChat;
                DGS::Packet outChat; outChat.pack(cm);

                // Sealed ONCE for everybody, exactly as the entity broadcast is: the alternative is
                // encrypting the same sentence once per listener.
                std::vector<uint8_t> sealed;
                DGS::sealForUdp(outChat.getRawData(), outChat.getSize(), sealed);

                int heard = 0;
                for (const auto& [ouuid, endpoint] : clientMap)
                {
                    if (ouuid == cm.uuid) continue;              // you do not need to be told what you said
                    auto op = lastPosition.find(ouuid);
                    if (op == lastPosition.end()) continue;
                    if (INTEREST_RADIUS_M > 0.0f)
                    {
                        const float dx = op->second.gx - sp->second.gx;
                        const float dy = op->second.gy - sp->second.gy;
                        const float dz = op->second.gz - sp->second.gz;
                        if (dx*dx + dy*dy + dz*dz > INTEREST_RADIUS_M * INTEREST_RADIUS_M) continue;
                    }
                    udp_zone_node.sendRaw(endpoint.first, endpoint.second, sealed.data(), sealed.size());
                    g_bytesTx += DGS::udpWireSize(outChat.getSize());
                    ++heard;
                }
                std::cout << "[ZoneNode] local chat uuid=" << cm.uuid << " heard by " << heard
                          << std::endl;
            }
            // A client's position update. Recognised by its TYPE BYTE, not by its size (an entity's
            // size varies with `dataSize`). See docs/history/2026-09-04-validator-exact-size-drop.md
            else if (udpBuf[0] == DGS::PKT_ACTION)
            {
                // Player requests go to the validator as `kind = 1` (action, fails CLOSED), not `kind = 0`
                // (movement, fails open). See docs/history/2026-09-07-player-actions-path.md
                DGS::ActionRequest a{};
                DGS::Packet ap;
                ap.setBuffer(udpBuf, (size_t)udpBytes);
                // A discarded action is never silent: each exit logs why (not arrived, not understood, not allowed,
                // validator unreachable).
                if (!ap.tryUnpackActionRequest(a))
                {
                    std::cout << "[ZoneNode] ACCION RECHAZADA: datagrama ilegible (" << udpBytes
                              << " bytes)" << std::endl;
                    statRejected++; continue;
                }

                // Record where the request came from: a request is not an entity, and without this a player who has
                // not moved yet has no address for the verdict.
                if (!speaksFor(a.actor))
                {
                    std::cout << "[ZoneNode] ACCION RECHAZADA: actor " << a.actor << " no es quien la sella (sesion "
                              << speaker << ")" << std::endl;
                    statRejected++; continue;
                }
                clientMap[a.actor] = { clientAddr, clientPort };

                // Un baneado no pide nada.
                auto banA = bannedUntilMs.find(a.actor);
                if (banA != bannedUntilMs.end() && (banA->second == 0 || nowMs() < banA->second))
                {
                    std::cout << "[ZoneNode] ACCION RECHAZADA: " << a.actor << " esta baneado"
                              << std::endl;
                    statRejected++; continue;
                }

                // ONLY COUNTED: nothing in the world changes, so there is nothing to ask the validator.
                if (a.action == DGS::ACTION_OBTAIN)
                {
                    DGS::ActionAck ack{};
                    ack.requestId = a.requestId; ack.action = a.action;
                    ack.accepted  = itemTally.add(a.actor, a.data, a.dataSize, nowMs()) ? 1 : 0;
                    DGS::Packet pAck; pAck.pack(ack);
                    std::vector<uint8_t> sealedAck;
                    DGS::sealForUdp(pAck.getRawData(), pAck.getSize(), sealedAck);
                    udp_zone_node.sendRaw(clientAddr, clientPort, sealedAck.data(), sealedAck.size());
                    g_bytesTx += DGS::udpWireSize(pAck.getSize());
                    if (!ack.accepted) statRejected++;
                    continue;
                }

                if (a.action != DGS::ACTION_PLACE &&
                    a.action != DGS::ACTION_DROP &&
                    a.action != DGS::ACTION_REMOVE &&
                    a.action != DGS::ACTION_MOVE &&
                    a.action != DGS::ACTION_JOIN &&
                    a.action != DGS::ACTION_SPLIT &&
                    a.action != DGS::ACTION_CONTROL &&
                    a.action != DGS::ACTION_RELEASE &&
                    a.action != DGS::ACTION_APPEND &&
                    a.action != DGS::ACTION_INTERACT)
                {
                    std::cout << "[ZoneNode] ACCION RECHAZADA: verbo " << a.action << " desconocido"
                              << std::endl;
                    statRejected++; continue;
                }
                // DROP y PLACE CREAN; REMOVE y MOVE operan sobre algo que ya existe.
                const bool append  = (a.action == DGS::ACTION_APPEND);
                // INTERACT creates NOTHING, but its proposal is built like a creation (from the request's point and
                // payload): accepted, it goes to the module's field (`ZoneField::fieldAction`), not to `entities`.
                const bool interact = (a.action == DGS::ACTION_INTERACT);
                const bool creates = append || interact || (a.action == DGS::ACTION_PLACE || a.action == DGS::ACTION_DROP);

                // ⚠️ SOBRE ALGO QUE EXISTE Y QUE ES DEL MUNDO. REMOVE y MOVE llevan un uuid elegido
                // por quien pide —no hay otra forma de decir cual—, asi que el servidor comprueba
                // ANTES de preguntarle a nadie que ese objeto existe aqui y que es un objeto del
                // mundo. Sin esto, un uuid inventado se convierte en una peticion valida sobre la
                // entidad de otro: bastaria con acertar un numero para borrar a un jugador.
                DGS::EntityTransfer* victim = nullptr;
                const bool joint = (a.action == DGS::ACTION_JOIN || a.action == DGS::ACTION_SPLIT);
                const bool control = (a.action == DGS::ACTION_CONTROL || a.action == DGS::ACTION_RELEASE);
                uint32_t joinOther = 0;
                if (control)
                {
                    // TOMAR LOS MANDOS de un objeto del mundo (y de su grupo). Lo que se conduce es un
                    // objeto del mundo; quien conduce es un jugador que ESTA aqui, junto a el; y unos
                    // mandos los tiene una sola persona a la vez.
                    static const float CONTROL_MAX_M = (float)std::atof(DGS::envOr("CONTROL_MAX_M", "10"));
                    const DGS::EntityTransfer* me = nullptr;
                    for (auto& ent : entities)
                    {
                        if (ent.uuid == a.target) victim = &ent;
                        if (ent.uuid == a.actor) me = &ent;
                    }
                    const uint32_t key = victim ? g_joints.rootOf(victim->uuid) : 0;
                    auto held = g_controllers.find(key);
                    const char* why = nullptr;
                    if (!victim || !(victim->state & DGS::STATE_WORLD_OWNED)) why = "no es un objeto del mundo de esta zona";
                    else if (a.action == DGS::ACTION_RELEASE)
                    {
                        if (held == g_controllers.end() || held->second != a.actor) why = "no tiene esos mandos";
                    }
                    else if (!me) why = "quien conduce no esta en esta zona";
                    else if (held != g_controllers.end() && held->second != a.actor) why = "otro ya tiene los mandos";
                    else
                    {
                        const double dx = (double)(me->chunkX - victim->chunkX) * csX + me->pos[0] - victim->pos[0];
                        const double dy = (double)(me->chunkY - victim->chunkY) * csY + me->pos[1] - victim->pos[1];
                        const double dz = (double)(me->chunkZ - victim->chunkZ) * csZ + me->pos[2] - victim->pos[2];
                        if (dx * dx + dy * dy + dz * dz > (double)CONTROL_MAX_M * CONTROL_MAX_M) why = "demasiado lejos de los mandos";
                    }
                    if (why)
                    {
                        std::cout << "[ZoneNode] ACCION RECHAZADA: " << (a.action == DGS::ACTION_CONTROL ? "CONTROL " : "RELEASE ")
                                  << a.target << " por " << a.actor << ": " << why << std::endl;
                        statRejected++;
                        continue;
                    }
                }
                else if (joint)
                {
                    // UNIR / SEPARAR (group.h). Lo que se une son CUERPOS — un vehiculo es UNA entidad
                    // con sus piezas dentro de su payload — y un jugador no es pieza de nada. Las dos
                    // tienen que existir AQUI (las dos son de esta zona), y estar cerca: enganchar un
                    // remolque que esta en la otra punta del mapa no es enganchar.
                    if (a.dataSize >= 4) std::memcpy(&joinOther, a.data, 4);
                    DGS::EntityTransfer* other = nullptr;
                    for (auto& ent : entities)
                    {
                        if (ent.uuid == a.target) victim = &ent;
                        if (joinOther && ent.uuid == joinOther) other = &ent;
                    }
                    const char* why = nullptr;
                    if (!victim) why = "el objetivo no existe aqui";
                    else if (victim->type == DGS::ENT_PLAYER) why = "un jugador no es parte de nada";
                    else if (a.action == DGS::ACTION_JOIN)
                    {
                        static const float JOIN_MAX_M = (float)std::atof(DGS::envOr("JOIN_MAX_M", "20"));
                        if (!other) why = "la otra entidad no existe aqui";
                        else if (other->type == DGS::ENT_PLAYER || other->uuid == victim->uuid) why = "union invalida";
                        else
                        {
                            const double dx = (double)(other->chunkX - victim->chunkX) * csX + other->pos[0] - victim->pos[0];
                            const double dy = (double)(other->chunkY - victim->chunkY) * csY + other->pos[1] - victim->pos[1];
                            const double dz = (double)(other->chunkZ - victim->chunkZ) * csZ + other->pos[2] - victim->pos[2];
                            if (dx * dx + dy * dy + dz * dz > (double)JOIN_MAX_M * JOIN_MAX_M) why = "demasiado lejos para unirse";
                            else if (g_joints.component(victim->uuid).size() + g_joints.component(other->uuid).size()
                                     > DGS::MAX_GROUP_MEMBERS && !g_joints.component(victim->uuid).count(other->uuid))
                                why = "el grupo seria demasiado grande";
                        }
                    }
                    else if (!g_joints.isGrouped(victim->uuid)) why = "no esta unido a nada";
                    if (why)
                    {
                        std::cout << "[ZoneNode] ACCION RECHAZADA: " << (a.action == DGS::ACTION_JOIN ? "JOIN " : "SPLIT ")
                                  << a.target << "/" << joinOther << ": " << why << std::endl;
                        statRejected++;
                        continue;
                    }
                }
                else if (!creates && !control)
                {
                    for (auto& ent : entities)
                        if (ent.uuid == a.target) { victim = &ent; break; }
                    if (!victim || !(victim->state & DGS::STATE_WORLD_OWNED))
                    {
                        std::cout << "[ZoneNode] ACCION RECHAZADA: " << a.target
                                  << (victim ? " no es un objeto del mundo" : " no existe aqui")
                                  << std::endl;
                        statRejected++;
                        continue;
                    }
                }

                // A log belongs to everybody who wrote in it: nobody moves it or deletes it whole.
                if (victim && DGS::isLog(victim->data, victim->dataSize)) { statRejected++; continue; }
                // And the other way round: what opens a log is APPEND, never a PLACE/DROP with a forged payload.
                if (creates && !append && DGS::isLog(a.data, a.dataSize)) { statRejected++; continue; }

                // ⚠️ EL UUID LO PONE EL SERVIDOR. Si lo eligiera quien pide, acertar un numero
                // bastaria para sobrescribir el objeto de otro. Se deriva del sitio y de lo que es,
                // asi que pedir dos veces lo mismo en el mismo punto no crea gemelos, y el bit alto
                // separa los objetos del mundo del espacio de los jugadores.
                uint64_t h = 1469598103934665603ull;
                auto mix = [&h](const void* p, size_t n) {
                    const uint8_t* b = (const uint8_t*)p;
                    for (size_t i = 0; i < n; ++i) { h ^= b[i]; h *= 1099511628211ull; }
                };
                const int32_t qx = (int32_t)std::llround(a.pos[0] * 10.0f);
                const int32_t qz = (int32_t)std::llround(a.pos[2] * 10.0f);
                mix(&a.chunkX, sizeof(a.chunkX)); mix(&a.chunkY, sizeof(a.chunkY));
                mix(&a.chunkZ, sizeof(a.chunkZ)); mix(&qx, sizeof(qx)); mix(&qz, sizeof(qz));
                if (a.dataSize) mix(a.data, a.dataSize);
                const uint32_t newUuid = 0x80000000u | (uint32_t)(h & 0x7FFFFFFFu);

                // Lo que se PROPONE. En PLACE es un objeto nuevo; en REMOVE y MOVE es el que ya
                // existe, con el cambio pedido — el validador tiene que ver sobre que decide.
                DGS::EntityTransfer prop{};
                if (!creates)
                {
                    prop = *victim;
                    if (a.action == DGS::ACTION_MOVE)
                    {
                        prop.chunkX = a.chunkX; prop.chunkY = a.chunkY; prop.chunkZ = a.chunkZ;
                        prop.pos[0] = a.pos[0]; prop.pos[1] = a.pos[1]; prop.pos[2] = a.pos[2];
                        prop.angle  = a.angle;
                    }
                }
                else
                {
                prop.uuid   = newUuid;
                prop.type   = DGS::ENT_ITEM;
                prop.state  = DGS::STATE_WORLD_OWNED;   // lo pone el SERVIDOR, no el cliente
                prop.chunkX = a.chunkX; prop.chunkY = a.chunkY; prop.chunkZ = a.chunkZ;
                prop.pos[0] = a.pos[0]; prop.pos[1] = a.pos[1]; prop.pos[2] = a.pos[2];
                prop.angle  = a.angle;
                prop.dataSize = a.dataSize;
                if (a.dataSize) std::memcpy(prop.data, a.data, a.dataSize);
                }

                if (interact) prop.uuid = 0;   // never an object
                if (append)
                {
                    prop.uuid = 0;   // not an object yet: its log is chosen when it is accepted
                    const DGS::LogAppend r = DGS::appendToLog(entities, prop, /*dryRun*/ true);
                    if (r != DGS::LogAppend::Added)
                    {
                        // Already written = our answer was lost: say yes again, without asking the rules twice.
                        DGS::ActionAck ack{};
                        ack.requestId = a.requestId; ack.action = a.action;
                        ack.accepted  = r == DGS::LogAppend::AlreadyThere ? 1 : 0;
                        DGS::Packet pAck; pAck.pack(ack);
                        std::vector<uint8_t> sealedAck;
                        DGS::sealForUdp(pAck.getRawData(), pAck.getSize(), sealedAck);
                        udp_zone_node.sendRaw(clientAddr, clientPort, sealedAck.data(), sealedAck.size());
                        g_bytesTx += DGS::udpWireSize(pAck.getSize());
                        if (!ack.accepted) statRejected++;
                        continue;
                    }
                }

                // Sin validador alcanzable no se coloca nada. Es lo contrario del movimiento, y a
                // proposito: una posicion mal aceptada se corrige sola en el siguiente paquete, un
                // objeto creado de mas se queda.
                if (!circuitBreakerOk())
                {
                    std::cout << "[ZoneNode] ACCION RECHAZADA (sin validador): actor=" << a.actor
                              << std::endl;
                    statRejected++;
                    continue;
                }

                // ⚠️ EL BLOB QUE EL MODULO ESPERA, no el que a mi me venia bien. El ABI lo tiene
                // escrito: `validateAction(zone, actor, blob, n, world)` con el blob = `ActionHeader`
                // + el payload del juego. Y el validador pasa `r.entityUuid` como ACTOR — asi que ese
                // campo lleva QUIEN pide, no el objeto propuesto, o el modulo no puede escribir una
                // sola regla sobre quien hace las cosas.
                //
                // La entidad que se VALIDA y la que se APLICA no son la misma: la primera lleva el
                // blob de la accion, la segunda el payload limpio del juego (el modelo). Mezclarlas
                // haria que la mesa que acaba en el mundo llevara dentro la cabecera de la peticion.
                DGS::EntityTransfer forValidation = prop;
                {
                    DGS::ActionHeader hdr{};
                    hdr.verb   = a.action;                 // mismos numeros que ActionVerb
                    hdr.flags  = 0;
                    hdr.target = a.target;
                    hdr.at[0]  = prop.chunkX * csX + prop.pos[0];
                    hdr.at[1]  = prop.chunkY * csY + prop.pos[1];
                    hdr.at[2]  = prop.chunkZ * csZ + prop.pos[2];
                    hdr.amount = 1.0f;

                    const uint16_t hdrN = (uint16_t)sizeof(hdr);
                    // REMOVE: what is being destroyed, from the zone's OWN copy, so the rules can free its place.
                    const bool removing = a.action == DGS::ACTION_REMOVE;
                    const uint8_t* pay  = removing ? prop.data : a.data;
                    const uint16_t payN = (uint16_t)std::min<size_t>(removing ? prop.dataSize : a.dataSize,
                                              DGS::MAX_ENTITY_DATA - hdrN);
                    std::memcpy(forValidation.data, &hdr, hdrN);
                    if (payN) std::memcpy(forValidation.data + hdrN, pay, payN);
                    forValidation.dataSize = (uint16_t)(hdrN + payN);
                }

                DGS::ValidateRequest req{};
                req.requestId  = reqSeq++;
                req.entityUuid = a.actor;    // el ABI lo recibe como `actor`
                req.ownerZone  = (uint32_t)(xMin * 31 + yMin * 17 + zMin);
                req.moduleId   = 0;
                req.kind       = 1;          // ACCION: la ruta que falla cerrado
                req.entity     = forValidation;
                req.maxSpeed   = 0.0f;
                req.dtSeconds  = 0.0f;

                DGS::Packet pReq; pReq.pack(req);
                // With the connection known lost it is not even tried: an action FAILS CLOSED (phase C of
                // place_action_e2e), and a first write to a dead socket can still "succeed" and then wait for nothing.
                if (validated && tcp_validator.send(tcp_validator.getSocketFD(), pReq.getRawData(), pReq.getSize()))
                {
                    g_bytesTx += pReq.getSize();
                    PendingValidation pv{};
                    pv.deadlineMs    = nowMs() + 500;
                    pv.entity        = prop;
                    pv.ownerZone     = req.ownerZone;
                    pv.applyOnAccept = true;
                    pv.pendingAction = a.action;
                    pv.actor         = a.actor;
                    pv.clientReqId   = a.requestId;
                    pv.joinOther     = joinOther;
                    pendingValid[req.requestId] = pv;
                    statSent++;
                    std::cout << "[ZoneNode] ACCION " << a.action << " pedida por " << a.actor
                              << " -> validando (uuid " << prop.uuid << ")" << std::endl;
                }
                else
                {
                    std::cout << "[ZoneNode] ACCION RECHAZADA: no se pudo enviar al validador"
                              << std::endl;
                    statRejected++;
                    validatorLost("a send failed");
                    // The one who asked hears NO: a request with no answer at all looks like a lost packet forever.
                    DGS::ActionAck ack{};
                    ack.requestId = a.requestId; ack.action = a.action; ack.accepted = 0;
                    DGS::Packet pAck; pAck.pack(ack);
                    std::vector<uint8_t> sealedAck;
                    DGS::sealForUdp(pAck.getRawData(), pAck.getSize(), sealedAck);
                    udp_zone_node.sendRaw(clientAddr, clientPort, sealedAck.data(), sealedAck.size());
                    g_bytesTx += DGS::udpWireSize(pAck.getSize());
                }
                continue;
            }
            // ── PING DE LATENCIA ─────────────────────────────────────────────────────────────
            // Eco del mismo payload, sellado, al remitente. El sello ya se comprobo al recibir (un
            // datagrama que no lo abre no llega aqui), asi que no es un amplificador abierto: solo
            // contesta a quien tiene la clave de la zona, y con el mismo tamaño que recibio.
            else if (udpBuf[0] == DGS::PKT_PING)
            {
                DGS::Packet ping; ping.setBuffer(udpBuf, (size_t)udpBytes);
                uint32_t seq = 0; uint64_t tNs = 0;
                if (!ping.tryUnpackPing(seq, tNs)) { statRejected++; continue; }
                DGS::Packet pong; pong.packPing(DGS::PKT_PONG, seq, tNs);
                std::vector<uint8_t> sealedPong;
                DGS::sealForUdp(pong.getRawData(), pong.getSize(), sealedPong);
                udp_zone_node.sendRaw(clientAddr, clientPort, sealedPong.data(), sealedPong.size());
                g_bytesTx += DGS::udpWireSize(pong.getSize());
                continue;
            }
            else if (udpBuf[0] == DGS::PKT_ENTITY_TRANSFER)
            {
                DGS::EntityTransfer e{};
                DGS::Packet ep;
                ep.setBuffer(udpBuf, (size_t)udpBytes);
                if (!ep.tryUnpackEntityTransfer(e))
                {
                    // Malformed, truncated, or a lying `dataSize`. It costs this datagram and nothing
                    // else: a node must not die on what a stranger sends it.
                    statRejected++;
                    continue;
                }
                // Log a player's FIRST appearance in this zone, so "entities 0" in a viewer can be told apart from
                // "nobody arrived". See docs/history/2026-09-22-silent-new-player.md
                // ── DRIVING A WORLD OBJECT ────────────────────────────────────────────────────────────
                // An update for a world object's uuid is accepted ONLY from the endpoint of the player who holds its
                // controls (ACTION_CONTROL, for the object's group), judged against the VEHICLE speed cap, and it
                // stays a world object. From anyone else it is rejected.
                // See docs/history/2026-11-29-world-object-takeover.md
                {
                    DGS::EntityTransfer* obj = nullptr;
                    for (auto& ent : entities)
                        if (ent.uuid == e.uuid && (ent.state & DGS::STATE_WORLD_OWNED)) { obj = &ent; break; }
                    if (obj)
                    {
                        static const float VEHICLE_MAX_SPEED_MPS = (float)std::atof(DGS::envOr("VEHICLE_MAX_SPEED_MPS", "120"));
                        auto ctl = g_controllers.find(g_joints.rootOf(e.uuid));
                        auto cep = ctl == g_controllers.end() ? clientMap.end() : clientMap.find(ctl->second);
                        if (cep == clientMap.end() || cep->second.first != clientAddr || cep->second.second != clientPort ||
                            !speaksFor(ctl->second))
                        {
                            static uint64_t said = 0;
                            if (said++ < 16)
                                std::cout << "[ZoneNode] update for world object " << e.uuid
                                          << " from someone who does not drive it -> rejected" << std::endl;
                            statRejected++;
                            continue;
                        }
                        e.type  = obj->type;                                     // it stays what the server says
                        e.state = (DGS::EntityState)(e.state | DGS::STATE_WORLD_OWNED);
                        e.stats = obj->stats;
                        e.stats.speed[0] = e.stats.speed[1] = e.stats.speed[2] = VEHICLE_MAX_SPEED_MPS;
                        const uint64_t nowV = nowMs();
                        auto lp = lastPosition.find(e.uuid);
                        if (lp != lastPosition.end())
                        {
                            const float dtV = (nowV - lp->second.tsMs) / 1000.0f;
                            if (!s1Plausible(e, csX, csY, csZ, lp->second, dtV))
                            {
                                statRejected++;
                                std::cout << "[ZoneNode] S1 blocked VEHICLE uuid=" << e.uuid << std::endl;
                                continue;
                            }
                        }
                        const float keepBudget = lp != lastPosition.end() ? lp->second.budgetM : 0.0f;
                        lastPosition[e.uuid] = { e.chunkX * csX + e.pos[0], e.chunkY * csY + e.pos[1],
                                                 e.chunkZ * csZ + e.pos[2], VEHICLE_MAX_SPEED_MPS, nowV, keepBudget };
                        if (e.dataSize == 0) { e.dataSize = obj->dataSize; std::memcpy(e.data, obj->data, obj->dataSize); }
                        *obj = e;
                        entityOwnedUntil[e.uuid] = nowV + (uint64_t)std::atoi(DGS::envOr("ENTITY_LEASE_MS", "3000"));
                        continue;
                    }
                }

                if (!speaksFor(e.uuid))
                {
                    static uint64_t said = 0;
                    if (said++ < 16)
                        std::cout << "[ZoneNode] update for uuid " << e.uuid << " sealed by session " << speaker
                                  << " -> rejected (a client speaks only for itself)" << std::endl;
                    statRejected++;
                    continue;
                }
                // An update from outside this zone's box for a player it does not have is NOT adopted: that player
                // belongs to whoever owns the chunk (the client keeps reporting here for a moment after crossing).
                // See docs/history/2026-11-29-readoption-handoff-loop.md
                {
                    const bool outside = e.chunkX < xMin || e.chunkX > xMax || e.chunkY < yMin ||
                                         e.chunkY > yMax || e.chunkZ < zMin || e.chunkZ > zMax;
                    if (outside)
                    {
                        bool have = false;
                        for (const auto& ent : entities) if (ent.uuid == e.uuid) { have = true; break; }
                        if (!have) { statRejected++; continue; }
                    }
                }
                const auto known = clientMap.find(e.uuid);
                const bool isNewPlayer = known == clientMap.end();
                // A NEW endpoint (first contact, or the same player reconnecting from another port): the field it was
                // sent went to a client that is gone, so the module starts it over (zone_field.h, playerJoined).
                const bool newEndpoint = isNewPlayer || known->second.first != clientAddr || known->second.second != clientPort;
                clientMap[e.uuid] = { clientAddr, clientPort };
                if (newEndpoint) fieldJoinedGuarded(e.uuid);
                if (isNewPlayer)
                    std::cout << "[ZoneNode] player 0x" << std::hex << e.uuid << std::dec
                              << " registered (" << clientAddr << ":" << clientPort << ")" << std::endl;

                // What a client declares about itself is not trusted: whatever arrives on a player's UDP link IS a
                // player (`type`), the speed cap S1 judges with is the SERVER's (`stats.speed`), and it cannot set
                // `STATE_WORLD_OWNED` (which exempts from lease GC). Game-specific values travel in the opaque `data`.
                // See docs/history/2026-09-07-client-declared-stats.md
                e.type  = DGS::ENT_PLAYER;
                e.state = (DGS::EntityState)(e.state & ~DGS::STATE_WORLD_OWNED);
                e.stats.speed[0] = e.stats.speed[1] = e.stats.speed[2] = CLIENT_MAX_SPEED_MPS;

                // ---- P7 (§3.7): the zone applies what the social node decides (it NEVER decides).
                // A banned account → ENTRY is blocked (the client keeps sending positions, but the zone
                // neither serves nor simulates them). The zone does NOT judge: it applies the ban.
                auto banIt = bannedUntilMs.find(e.uuid);
                if (banIt != bannedUntilMs.end() && (banIt->second == 0 || nowMs() < banIt->second))
                {
                    statRejected++;
                    continue;   // banned: not propagated
                }

                // ---- P2: local S1 pre-check + validation request ----
                uint64_t now = nowMs();
                auto pit = lastPosition.find(e.uuid);
                if (pit != lastPosition.end())
                {
                    float dt = (now - pit->second.tsMs) / 1000.0f;
                    if (!s1Plausible(e, csX, csY, csZ, pit->second, dt))
                    {
                        // S1 travellers (teleport / impossible speed): discarded in the zone.
                        statRejected++;
                        std::cout << "[ZoneNode] S1 blocked uuid=" << e.uuid << std::endl;
                        continue;   // neither propagated nor sent for validation
                    }

                    // Breaker closed and a validator present: ask for a verdict.
                    auto lastReq = lastReqMs.find(e.uuid);
                    bool shouldAsk = circuitBreakerOk() &&
                                     (lastReq == lastReqMs.end() || (now - lastReq->second) >= 30);
                    if (shouldAsk)
                    {
                        DGS::ValidateRequest req{};
                        req.requestId  = reqSeq++;
                        req.entityUuid = e.uuid;
                        req.ownerZone  = (uint32_t)(xMin * 31 + yMin * 17 + zMin);
                        req.moduleId   = 0;       // project-defined (SAME via GAME_MODULE_SO)
                        req.kind       = 0;       // move
                        req.entity     = e;
                        req.entity.dataSize = 0;  // a MOVE is judged on position/speed: the payload stays home
                        req.lastGX     = pit->second.gx;
                        req.lastGY     = pit->second.gy;
                        req.lastGZ     = pit->second.gz;
                        req.maxSpeed   = pit->second.maxSpeed;
                        req.dtSeconds  = dt;

                        DGS::Packet pReq; pReq.pack(req);
                        if (tcp_validator.send(tcp_validator.getSocketFD(), pReq.getRawData(), pReq.getSize()))
                        {
                            g_bytesTx += pReq.getSize();
                            pendingValid[req.requestId] = { now + 500, 0, e, pit->second.maxSpeed, req.ownerZone };
                            lastReqMs[e.uuid] = now;
                            statSent++;
                        }
                        else validatorLost("a send failed");
                    }
                }

                playerStats.seen(e.uuid, (double)e.chunkX * csX + e.pos[0], (double)e.chunkY * csY + e.pos[1],
                                 (double)e.chunkZ * csZ + e.pos[2], now);

                // ALWAYS update the baseline (fail-open included) with the last accepted state.
                //
                // Keep `budgetM` when assigning the struct: resetting it to zero on every accepted packet would
                // empty the S1 bucket before it could serve. See docs/history/2026-09-07-s1-judged-the-connection.md
                {
                    const float keepBudget = lastPosition.count(e.uuid) ? lastPosition[e.uuid].budgetM : 0.0f;
                    lastPosition[e.uuid] = {
                        e.chunkX * csX + e.pos[0],
                        e.chunkY * csY + e.pos[1],
                        e.chunkZ * csZ + e.pos[2],
                        e.stats.speed[0],
                        now,
                        keepBudget
                    };
                }

                // Update or add the entity (§3.9: while DRAINING we stop claiming entities — the
                // orchestrator's topology already routes them to the survivor).
                if (!g_draining)
                {
                    bool found = false;
                    for (auto& existing : entities)
                    {
                        if (existing.uuid == e.uuid)
                        {
                            // `dataSize == 0` means "I have nothing new to say about my payload", not "my payload is empty":
                            // an ordinary movement update does not re-send the blob. Everything else (position, stats, state)
                            // replaces what was there. ⚠️ There is no way to CLEAR a payload on purpose; nothing needs it yet.
                            // See docs/history/2026-09-07-payload-wiped.md
                            const uint16_t keepSize = e.dataSize == 0 ? existing.dataSize : 0;
                            uint8_t keep[DGS::MAX_ENTITY_DATA];
                            if (keepSize) std::memcpy(keep, existing.data, keepSize);

                            existing = e;

                            if (keepSize)
                            {
                                existing.dataSize = keepSize;
                                std::memcpy(existing.data, keep, keepSize);
                            }
                            found = true;
                            break;
                        }
                    }
                    if (!found) entities.push_back(e);

                    // §3.6: I AM the owning zone of this entity (I cover its chunk) while it reports.
                    entityOwnedUntil[e.uuid] = now + (uint64_t)std::atoi(DGS::envOr("ENTITY_LEASE_MS", "3000"));
                    lastActiveSeen[e.uuid]   = now;
                }
            }
        }

        phase(mPhUdp);
        // Receive the Validator's ACK (request-ack P2)
        // DRAINED each tick, bounded by time like the head's: one verdict per tick lets answers pile up and
        // expire as UNANSWERED. See docs/history/2026-11-29-one-message-per-tick.md
        const auto valDrainUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(2);
        for (int valMsgs = 0; validated && valMsgs < 1024; ++valMsgs)
        {
            DGS::Packet ackP;
            uint8_t ackBuf[128];
            int av = readable(tcp_validator, tcp_validator.getSocketFD(), 0)
                     ? tcp_validator.receive(tcp_validator.getSocketFD(), ackBuf, sizeof(ackBuf))
                     : -1;
            if (av > 0) g_bytesRx += (uint64_t)av;
            if (av == 0) { validatorLost("it closed the connection"); break; }   // readable + 0 bytes = closed
            if (av < 0) break;
            if (std::chrono::steady_clock::now() > valDrainUntil) valMsgs = 1023;   // last one this tick
            {
                ackP.setBuffer(ackBuf, av);
                if (ackP.getType() == DGS::PKT_VALIDATE_ACK)
                {
                    auto ack_ = ackP.unpackValidateAck();
                    auto it = pendingValid.find(ack_.requestId);
                    if (it != pendingValid.end())
                    {
                        uint32_t uuid = it->second.entity.uuid;
                        const bool     it2Apply  = it->second.applyOnAccept;
                        const uint16_t it2Action = it->second.pendingAction;
                        const uint32_t it2Actor  = it->second.actor;
                        const uint32_t it2ReqId  = it->second.clientReqId;
                        const uint32_t it2Other  = it->second.joinOther;
                        const DGS::EntityTransfer appliedEntity = it->second.entity;
                        pendingValid.erase(it);

                        // Answer the client: it already shows the result optimistically, and must learn whether it happened
                        // or its world diverges from everyone else's.
                        if (it2Apply)
                        {
                            auto cli = clientMap.find(it2Actor);
                            if (cli != clientMap.end())
                            {
                                DGS::ActionAck ack{};
                                ack.requestId = it2ReqId;
                                ack.action    = it2Action;
                                ack.accepted  = (ack_.verdict == 0) ? 0 : 1;
                                ack.uuid      = (ack_.verdict == 0) ? 0u : appliedEntity.uuid;
                                DGS::Packet pAck; pAck.pack(ack);
                                std::vector<uint8_t> sealedAck;
                                DGS::sealForUdp(pAck.getRawData(), pAck.getSize(), sealedAck);
                                udp_zone_node.sendRaw(cli->second.first, cli->second.second,
                                                      sealedAck.data(), sealedAck.size());
                                g_bytesTx += DGS::udpWireSize(pAck.getSize());
                            }
                        }
                        if (ack_.verdict == 0)
                        {
                            std::cout << "[ZoneNode] VALIDATOR: VIOLATION uuid=" << uuid
                                      << " weight=" << ack_.weight << std::endl;
                            statViolations++;
                            // Evict from the local registry
                            g_joints.removeAll(uuid);
                            for (auto ite = entities.begin(); ite != entities.end();)
                                if (ite->uuid == uuid) ite = entities.erase(ite);
                                else ++ite;
                            lastPosition.erase(uuid);
                        }
                        else
                        {
                            // Una accion pendiente: AHORA existe, y no antes.
                            if (it2Apply && (it2Action == DGS::ACTION_CONTROL || it2Action == DGS::ACTION_RELEASE))
                            {
                                const uint32_t key = g_joints.rootOf(appliedEntity.uuid);
                                if (it2Action == DGS::ACTION_CONTROL) g_controllers[key] = it2Actor;
                                else
                                {
                                    auto h = g_controllers.find(key);
                                    if (h != g_controllers.end() && h->second == it2Actor) g_controllers.erase(h);
                                }
                                std::cout << "[ZoneNode] ACCION ACEPTADA: " << (it2Action == DGS::ACTION_CONTROL ? "CONTROL " : "RELEASE ")
                                          << key << " por " << it2Actor << std::endl;
                            }
                            else if (it2Apply && it2Action == DGS::ACTION_JOIN)
                            {
                                const uint32_t ra = g_joints.rootOf(appliedEntity.uuid), rb = g_joints.rootOf(it2Other);
                                const bool ok = g_joints.join(appliedEntity.uuid, it2Other);
                                // The controls belong to the GROUP (its root): if a joined group had a
                                // driver under its old root, they move to the new root.
                                const uint32_t nr = g_joints.rootOf(appliedEntity.uuid);
                                for (uint32_t old : { ra, rb })
                                {
                                    auto h = g_controllers.find(old);
                                    if (ok && old != nr && h != g_controllers.end())
                                    {
                                        if (!g_controllers.count(nr)) g_controllers[nr] = h->second;
                                        g_controllers.erase(h);
                                    }
                                }
                                std::cout << "[ZoneNode] ACCION ACEPTADA: JOIN " << appliedEntity.uuid << " + " << it2Other
                                          << (ok ? " -> grupo de raiz " : " -> NO unidos (limite) raiz ")
                                          << g_joints.rootOf(appliedEntity.uuid) << std::endl;
                            }
                            else if (it2Apply && it2Action == DGS::ACTION_SPLIT)
                            {
                                if (it2Other) g_joints.split(appliedEntity.uuid, it2Other);
                                else          g_joints.removeAll(appliedEntity.uuid);
                                std::cout << "[ZoneNode] ACCION ACEPTADA: SPLIT " << appliedEntity.uuid << std::endl;
                            }
                            else if (it2Apply && it2Action == DGS::ACTION_INTERACT)
                            {
                                const double at[3] = { appliedEntity.chunkX * (double)csX + appliedEntity.pos[0],
                                                       appliedEntity.chunkY * (double)csY + appliedEntity.pos[1],
                                                       appliedEntity.chunkZ * (double)csZ + appliedEntity.pos[2] };
                                const int ok = fieldActionGuarded(it2Actor, at, appliedEntity.data, appliedEntity.dataSize);
                                std::cout << "[ZoneNode] ACCION ACEPTADA: INTERACT de " << it2Actor
                                          << (ok ? " -> aplicada al campo" : " -> el campo no la aplica") << std::endl;
                            }
                            else if (it2Apply)
                            {
                                if (it2Action == DGS::ACTION_REMOVE)
                                {
                                    g_joints.removeAll(appliedEntity.uuid);
                                    for (auto ie = entities.begin(); ie != entities.end();)
                                        if (ie->uuid == appliedEntity.uuid) ie = entities.erase(ie);
                                        else ++ie;
                                    lastPosition.erase(appliedEntity.uuid);
                                    playerStats.removed(it2Actor);
                                    std::cout << "[ZoneNode] ACCION ACEPTADA: destruido uuid="
                                              << appliedEntity.uuid << std::endl;
                                }
                                else if (it2Action == DGS::ACTION_APPEND)
                                {
                                    uint32_t logId = 0;
                                    if (DGS::appendToLog(entities, appliedEntity, false, &logId) == DGS::LogAppend::Added)
                                    {
                                        toldValidator.insert(logId);
                                        entityOwnedUntil[logId] = nowMs() + (uint64_t)std::atoi(DGS::envOr("ENTITY_LEASE_MS", "3000"));
                                    }
                                }
                                else
                                {
                                    toldValidator.insert(appliedEntity.uuid);
                                    // PLACE crea; MOVE reemplaza al que ya estaba por la version
                                    // movida. Los dos acaban igual: la entidad que el validador
                                    // aprobo, y ninguna otra.
                                    bool replaced = false;
                                    for (auto& ie : entities)
                                        if (ie.uuid == appliedEntity.uuid) { ie = appliedEntity; replaced = true; break; }
                                    if (!replaced) entities.push_back(appliedEntity);
                                    if (!replaced && it2Action == DGS::ACTION_PLACE) playerStats.placed(it2Actor);
                                    // Un lease normal, no `now + 0`. El bit es lo que lo mantiene
                                    // vivo y lo que lo hace persistible; el lease solo tiene que no
                                    // nacer caducado, o toda comprobacion de propiedad dice que no.
                                    entityOwnedUntil[appliedEntity.uuid] = nowMs() + (uint64_t)std::atoi(
                                        DGS::envOr("ENTITY_LEASE_MS", "3000"));
                                    std::cout << "[ZoneNode] ACCION ACEPTADA: "
                                              << (replaced ? "movido" : "creado") << " uuid="
                                              << appliedEntity.uuid << std::endl;
                                }
                            }
                            // Good verdict → close the breaker.
                            // AND RESET THE TRIP COUNTER: it counts CONSECUTIVE failures, not ones accumulated since start-up.
                            // See docs/history/2026-09-03-validator-circuit-breaker.md
                            cbState = 0; cbOpenUntil = 0; cbOpenCount = 0;
                        }
                    }
                }
            }
        }

        // HALF-OPEN: probe the arbiter again every so often, so a validator that recovers is used again.
        //
        // A breaker open past its window is ALSO a reason to re-dial: a `connect` that lands in an accept
        // queue nobody serves looks healthy from here while every `send` fails. "Connected" is not
        // "working", and only re-dialling tells them apart.
        // See docs/history/2026-09-03-validator-circuit-breaker.md
        const bool stuckOpen = validated && cbState == 1 && nowMs() >= cbOpenUntil;
        if ((!validated || stuckOpen) && nowMs() - lastValidatorTryMs >= validatorRetryMs)
        {
            validated = connectToValidator();
            if (validated) { cbState = 0; cbOpenUntil = 0; cbOpenCount = 0; }
        }

        // ── WHAT THE WORLD ALREADY HAD ──────────────────────────────────────────────────────────
        // The rules module judges against what it has accepted, and that is in ITS memory: after a restart (its own or
        // ours) it would reject building on yesterday's floor and throw out whoever stands in yesterday's pit.
        {
            static uint64_t lastTellMs = 0;
            if (validated && cbState == 0 && nowMs() - lastTellMs >= 250)
            {
                lastTellMs = nowMs();
                int told = 0;
                for (const auto& e : entities)
                {
                    if (!(e.state & DGS::STATE_WORLD_OWNED) || e.dataSize == 0 || toldValidator.count(e.uuid)) continue;
                    DGS::ActionHeader hdr{};
                    hdr.verb = DGS::ACT_RESTORE; hdr.target = e.uuid;
                    hdr.at[0] = e.chunkX * csX + e.pos[0]; hdr.at[1] = e.chunkY * csY + e.pos[1]; hdr.at[2] = e.chunkZ * csZ + e.pos[2];
                    DGS::ValidateRequest req{};
                    req.requestId = reqSeq++;   // never in `pendingValid`: its answer changes nothing
                    req.ownerZone = (uint32_t)(xMin * 31 + yMin * 17 + zMin);
                    req.kind      = 1;
                    req.entity    = e;
                    const size_t n = std::min<size_t>(e.dataSize, DGS::MAX_ENTITY_DATA - sizeof(hdr));
                    std::memcpy(req.entity.data, &hdr, sizeof(hdr));
                    std::memcpy(req.entity.data + sizeof(hdr), e.data, n);
                    req.entity.dataSize = (uint16_t)(sizeof(hdr) + n);
                    DGS::Packet pReq; pReq.pack(req);
                    if (!tcp_validator.send(tcp_validator.getSocketFD(), pReq.getRawData(), pReq.getSize())) { validatorLost("a send failed"); break; }
                    g_bytesTx += pReq.getSize();
                    toldValidator.insert(e.uuid);
                    if (++told >= 256) break;
                }
                if (told) std::cout << "[ZoneNode] told the rules about " << told << " world objects it did not know" << std::endl;
            }
        }

        // P7 (§3.7): receive from the social node (bans/permissions). The zone only APPLIES.
        {
            uint8_t socBuf[8192];
            int sv = readable(tcp_social, tcp_social.getSocketFD(), 0)
                     ? tcp_social.receive(tcp_social.getSocketFD(), socBuf, sizeof(socBuf))
                     : -1;
            if (sv > 0)
            {
                DGS::Packet sp;
                sp.setBuffer(socBuf, sv);
                if (sp.getType() == DGS::PKT_ACCOUNT)
                {
                    auto a = sp.unpackAccountAction();
                    if (a.action == DGS::ACC_BAN)
                        bannedUntilMs[a.targetUuid] = a.durationS ? nowMs() + (uint64_t)a.durationS * 1000 : 0;
                    else if (a.action == DGS::ACC_UNBAN)
                        bannedUntilMs.erase(a.targetUuid);
                    std::cout << "[ZoneNode] P7: account ban/permissions uuid=" << a.targetUuid
                              << " action=" << (int)a.action << std::endl;
                }
            }
        }

        // Timeout/expiry of pending REQs + resend (capped backoff)
        if (!pendingValid.empty())
        {
            uint64_t now = nowMs();
            for (auto it = pendingValid.begin(); it != pendingValid.end();)
            {
                if (now >= it->second.deadlineMs)
                {
                    // Never an ACTION: the retry asks `kind=0` (movement), whose yes would apply it without its rule.
                    // Its client asks again.
                    if (it->second.retries < 2 && !it->second.applyOnAccept)
                    {
                        DGS::ValidateRequest req{};
                        req.requestId  = reqSeq++;
                        req.entityUuid = it->second.entity.uuid;
                        req.ownerZone  = it->second.ownerZone;
                        req.moduleId   = 0;
                        req.kind       = 0;
                        req.entity     = it->second.entity;
                        req.maxSpeed   = it->second.maxSpeed;
                        req.dtSeconds  = 0;   // retry: no trustworthy dt
                        DGS::Packet pReq; pReq.pack(req);
                        if (tcp_validator.send(tcp_validator.getSocketFD(), pReq.getRawData(), pReq.getSize()))
                        {
                            g_bytesTx += pReq.getSize();
                            it->second.retries++;
                            it->second.deadlineMs = now + 500;
                            ++it;
                            continue;
                        }
                        statTimeout++;
                    }
                    else
                    {
                        statTimeout++;
                        // Reconnect ONLY once the spacing has elapsed, never on every timeout and never sleeping on the
                        // tick (no metrics, heartbeat or broadcast while asleep).
                        if (nowMs() - lastValidatorTryMs >= validatorRetryMs)
                            validated = connectToValidator();
                    }
                    // A verdict that never arrives is operational information, not noise: without this
                    // line a hung validator is indistinguishable from a healthy one in the logs.
                    std::cout << "[ZoneNode] validation UNANSWERED uuid=" << it->second.entity.uuid
                              << " (timeouts=" << statTimeout << " trips=" << cbOpenCount + 1
                              << ")" << std::endl;
                    cbOpenCount++;
                    if (cbOpenCount >= CB_MAX_OPEN) { cbState = 0; validated = false; }   // fail-closed → fail-open by exhaustion
                    else
                    {
                        // Open the breaker: this is what makes `circuitBreakerOk()` false and lets the head see
                        // `ValidatorStatus::state = 2`. See docs/history/2026-09-03-validator-circuit-breaker.md
                        cbState     = 1;
                        cbOpenUntil = now + CB_OPEN_MS;
                    }
                    it = pendingValid.erase(it);
                }
                else ++it;
            }
        }

        phase(mPhVal);
        // Receive TCP from the HeadServer
        //
        // The queue is DRAINED each tick, bounded by time so a flood cannot stretch the tick; the buffer
        // fits a PKT_GROUP_HANDOFF (8 vehicles > 30 KB). See docs/history/2026-11-29-one-message-per-tick.md
        static std::vector<uint8_t> tcpBufV(DGS::MAX_PACKET_SIZE);
        uint8_t* tcpBuf = tcpBufV.data();
        const auto headDrainUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(3);
        for (int headMsgs = 0; headMsgs < 512; ++headMsgs)
        {
            // The head is the one that cost half the tick rate: 100 ms of waiting, every tick, for a
            // socket that is silent almost all the time.
            int bytes = readable(tcp_zone_node, tcp_zone_node.getSocketFD(), 0)
                        ? tcp_zone_node.receive(tcp_zone_node.getSocketFD(), tcpBuf, tcpBufV.size())
                        : -1;
            if (bytes > 0) g_bytesRx += (uint64_t)bytes;
            if (bytes == 0 && headUp) headLost("HeadServer closed the connection");
            if (headMsgs == 0) tryReconnectHead();   // no-op while the link is up; one bounded attempt per retry period
            if (bytes <= 0) break;
            if (std::chrono::steady_clock::now() > headDrainUntil) headMsgs = 511;   // last one this tick
            {
                DGS::Packet pRecv;
                pRecv.setBuffer(tcpBuf, bytes);

                switch (pRecv.getType())
                {
                    case DGS::PKT_GROUP_HANDOFF:
                    {
                        DGS::GroupHandoff g;
                        if (!DGS::unpackGroupHandoff(pRecv, g)) break;   // malformed: drop it, stay up
                        if (g.ack == 1)
                        {
                            // It reached its new owner: let go of the WHOLE group, at once.
                            const std::set<uint32_t> members = g_joints.component(g.root);
                            for (uint32_t u : members)
                            {
                                for (auto eit = entities.begin(); eit != entities.end();)
                                    if (eit->uuid == u) eit = entities.erase(eit); else ++eit;
                                entityOwnedUntil.erase(u);
                                handoffLastTry.erase(u);
                                lastPosition.erase(u);
                            }
                            for (uint32_t u : members) g_joints.removeAll(u);
                            g_controllers.erase(g.root);
                            std::cout << "[ZoneNode] group handoff ACKED for root " << g.root << " -> released "
                                      << members.size() << " members" << std::endl;
                        }
                        else if (g.ack == 2)
                            std::cout << "[ZoneNode] group of " << g.root << " has NO OWNER -> keeping it" << std::endl;
                        else
                        {
                            // A group crossing INTO this zone: all of it, or (malformed) none of it.
                            const uint64_t lease = nowMs() + (uint64_t)std::atoi(DGS::envOr("ENTITY_LEASE_MS", "3000"));
                            for (const auto& m : g.members)
                            {
                                ghostEntities.erase(m.uuid);
                                ghostLastSeen.erase(m.uuid);
                                bool found = false;
                                for (auto& existing : entities)
                                    if (existing.uuid == m.uuid) { existing = m; found = true; break; }
                                if (!found) entities.push_back(m);
                                entityOwnedUntil[m.uuid] = lease;
                            }
                            g_joints.adopt(g.root, g.joints);
                            if (g.controller) g_controllers[g.root] = g.controller;   // the driver came with it
                            std::cout << "[ZoneNode] group of root " << g.root << " ARRIVED: " << g.members.size()
                                      << " members, " << g.joints.size() << " joints" << std::endl;
                        }
                        break;
                    }
                    case DGS::PKT_ENTITY_TRANSFER:
                    {
                        DGS::EntityTransfer e{};
                        // A malformed packet costs the packet, not the node: the throwing decode
                        // would take the whole zone down with an uncaught exception, and this one
                        // arrives over the network from a peer we do not control.
                        if (!pRecv.tryUnpackEntityTransfer(e)) break;

                        // Handoff PROMOTION (P4 §3.6): this entity crossed the border into MY zone.
                        // If we were already projecting it as a ghost (seeing it while its owner
                        // simulated it), we promote it to a REAL entity: drop the ghost so it is not
                        // duplicated.
                        bool wasGhost = ghostEntities.count(e.uuid) != 0;
                        ghostEntities.erase(e.uuid);
                        ghostLastSeen.erase(e.uuid);

                        // Do not duplicate: if we already held it as a real entity, just update it.
                        bool found = false;
                        for (auto& existing : entities)
                            if (existing.uuid == e.uuid) { existing = e; found = true; break; }
                        if (!found) entities.push_back(e);
                        std::cout << "[ZoneNode] Handoff: entity " << e.uuid
                                  << " promoted to real (was a ghost? " << (wasGhost ? "yes" : "no")
                                  << ")" << std::endl;

                        // §3.6: on receiving the reassigned entity, I AM the new owner (lease).
                        entityOwnedUntil[e.uuid] = nowMs() + (uint64_t)std::atoi(
                            DGS::envOr("ENTITY_LEASE_MS", "3000"));
                        lastActiveSeen[e.uuid]   = nowMs();
                        break;
                    }
                    case DGS::PKT_GHOST_DELTA:
                    {
                        auto ghost = pRecv.unpackGhostDelta();

                        // Do not shadow: if this uuid is ALREADY a real entity of ours (handoff in
                        // flight) the ghost is stale → ignore it rather than clobber authoritative data.
                        bool isReal = false;
                        for (const auto& ent : entities)
                            if (ent.uuid == ghost.uuid) { isReal = true; break; }
                        if (isReal) break;

                        ghostEntities[ghost.uuid] = ghost;
                        ghostLastSeen[ghost.uuid] = nowMs();
                        break;
                    }
                    case DGS::PKT_RELOCATE_ZONE:
                    {
                        // EL HEAD nos pide cubrir un chunk que ningun nodo cubria (ver el handler de
                        // PKT_ZONE_QUERY en head_server_node). ESTIRAMOS la caja por ejes hasta incluir
                        // ese chunk — la misma aritmetica (min/max) que el head aplico a su copia en
                        // `relocateZoneTo`, asi que su ruta ya no miente. Solo se estira, nunca se
                        // encoge: expandir no desaloja lo que esta caja ya sirve, y el siguiente
                        // PKT_METRICS le ensena al head los numeros reales (que coinciden).
                        // Un chunk que YA estaba dentro no ocurre (el head no pide lo que cubre), pero
                        // si llega, no hay nada que hacer.
                        int32_t rx = 0, ry = 0, rz = 0;
                        if (!pRecv.tryUnpackRelocateZone(rx, ry, rz)) break;
                        const bool inside = rx >= xMin && rx <= xMax &&
                                            ry >= yMin && ry <= yMax &&
                                            rz >= zMin && rz <= zMax;
                        if (!inside)
                        {
                            xMin = std::clamp(std::min(xMin, rx), -DGS::CHUNK_COORD_LIMIT, DGS::CHUNK_COORD_LIMIT);
                            xMax = std::clamp(std::max(xMax, rx), -DGS::CHUNK_COORD_LIMIT, DGS::CHUNK_COORD_LIMIT);
                            yMin = std::clamp(std::min(yMin, ry), -DGS::CHUNK_COORD_LIMIT, DGS::CHUNK_COORD_LIMIT);
                            yMax = std::clamp(std::max(yMax, ry), -DGS::CHUNK_COORD_LIMIT, DGS::CHUNK_COORD_LIMIT);
                            zMin = std::clamp(std::min(zMin, rz), -DGS::CHUNK_COORD_LIMIT, DGS::CHUNK_COORD_LIMIT);
                            zMax = std::clamp(std::max(zMax, rz), -DGS::CHUNK_COORD_LIMIT, DGS::CHUNK_COORD_LIMIT);
                            std::cout << "[ZoneNode] relocating to cover chunk=(" << rx << "," << ry
                                      << "," << rz << ") · box now X[" << xMin << ".." << xMax
                                      << "] Y[" << yMin << ".." << yMax << "] Z[" << zMin
                                      << ".." << zMax << "]" << std::endl;
                        }
                        break;
                    }
                    case DGS::PKT_COMMAND:
                    {
                        // Shrinking is what makes a SPLIT real: entities now outside the box are handed off by
                        // `checkAndTransfer` on the next tick, the ghost border moves with `isNearBorder`, and the head learns
                        // the new box from the next PKT_METRICS (it overwrites its copy with what the zone reports).
                        // See docs/history/2026-09-07-split-noop.md
                        auto cmd = pRecv.unpackCommand();
                        if (cmd.purpose != DGS::CMD_TRANSFER_SERVER) break;

                        // WHICH bound is being cut: any axis, so a crowd standing in one place can be divided.
                        const char  name   = (cmd.resizeAxis == DGS::AXIS_Y) ? 'Y'
                                           : (cmd.resizeAxis == DGS::AXIS_Z) ? 'Z' : 'X';
                        int32_t&    bound  = (cmd.resizeAxis == DGS::AXIS_Y) ? yMax
                                           : (cmd.resizeAxis == DGS::AXIS_Z) ? zMax : xMax;
                        int32_t&    low    = (cmd.resizeAxis == DGS::AXIS_Y) ? yMin
                                           : (cmd.resizeAxis == DGS::AXIS_Z) ? zMin : xMin;
                        const int32_t newMax = cmd.chunkX;   // rango nuevo EN ESE EJE
                        const int32_t newMin = cmd.chunkY;

                        // A resize may GROW too (a MERGE survivor takes over the victim's region). The HEAD decides boxes —
                        // it sees the whole topology and refuses merges whose union is not a rectangle (`mergeableAxis`).
                        // Here only a range that makes no sense by itself (inverted) is rejected.
                        if (newMin > newMax)
                        {
                            std::cout << "[ZoneNode] RESIZE " << name << "[" << newMin << ".." << newMax
                                      << "] RECHAZADO: rango invertido" << std::endl;
                            break;
                        }

                        std::cout << "[ZoneNode] RESIZE: " << name << " [" << low << ".." << bound
                                  << "] -> [" << newMin << ".." << newMax << "]" << std::endl;
                        low   = newMin;
                        bound = newMax;
                        break;
                    }
                    case DGS::PKT_REASSIGN:
                    {
                        auto ra = pRecv.unpackEntityReassign();

                        // An ANSWER to a handoff WE asked for, not an entity being given to us.
                        // ack=1: it reached its new owner, we may finally let go.
                        // ack=2: no zone covers that chunk — the head could not route it. Letting go
                        //        would erase the entity from the world, so we keep it and keep trying.
                        if (ra.ack != 0)
                        {
                            const uint32_t uuid = (uint32_t)ra.entityUuid;
                            if (ra.ack == 1)
                            {
                                for (auto eit = entities.begin(); eit != entities.end();)
                                    if (eit->uuid == uuid) eit = entities.erase(eit); else ++eit;
                                entityOwnedUntil.erase(uuid);
                                handoffLastTry.erase(uuid);
                                std::cout << "[ZoneNode] handoff ACKED for " << uuid
                                          << " -> released" << std::endl;
                            }
                            else
                            {
                                std::cout << "[ZoneNode] handoff for " << uuid
                                          << " has NO OWNER (head could not route the chunk)"
                                          << " -> keeping it" << std::endl;
                            }
                            break;
                        }

                        // §3.6: the head confirms we are the new owning zone. If we already have the
                        // entity (its EntityTransfer arrived first) we renew the lease; otherwise we
                        // wait for the full state.
                        auto itEnt = std::find_if(entities.begin(), entities.end(),
                                                  [&](const DGS::EntityTransfer& e){ return e.uuid == ra.entityUuid; });
                        if (itEnt != entities.end())
                        {
                            entityOwnedUntil[ra.entityUuid] = nowMs() + (uint64_t)std::atoi(
                                DGS::envOr("ENTITY_LEASE_MS", "3000"));
                            std::cout << "[ZoneNode] REASSIGN: we now own " << ra.entityUuid << std::endl;
                        }
                        else
                        {
                            std::cout << "[ZoneNode] REASSIGN " << ra.entityUuid
                                      << " received before the full state" << std::endl;
                        }
                        break;
                    }
                    case DGS::PKT_DRAIN:
                    {
                        // §3.9: the orchestrator asks us to drain (we are merging / scaling down).
                        auto lc = pRecv.unpackZoneLifecycle();
                        g_draining = 1;
                        std::cout << "[ZoneNode] DRAIN requested (requestId=" << lc.requestId
                                  << ") -> no longer claiming entities" << std::endl;

                        // Serialise the region's authoritative state and hand it over: the module
                        // extracts it with `serializeRegion` → head → the survivor folds it in with
                        // `mergeRegion`.
                        if (z_mod && z_mod->serializeRegion && z_zone)
                        {
                            double center[3] = {
                                ((xMin + xMax) / 2.0) * csX * 1000.0,
                                ((yMin + yMax) / 2.0) * csY * 1000.0,
                                ((zMin + zMax) / 2.0) * csZ * 1000.0
                            };
                            double span = (double)std::max(xMax - xMin, std::max(yMax - yMin, zMax - zMin));
                            double radius = (span / 2.0) * csX * 1000.0;

                            DGS::ZoneRegion reg{};
                            size_t n = z_mod->serializeRegion(z_zone, center, radius, reg.data, sizeof(reg.data));
                            if (n > sizeof(reg.data))
                            {
                                std::cout << "[ZoneNode] Region excede cap (" << n
                                          << "b > " << sizeof(reg.data) << "b) -> no blob" << std::endl;
                            }
                            else
                            {
                                reg.chunkX  = (xMin + xMax) / 2;
                                reg.chunkY  = (yMin + yMax) / 2;
                                reg.chunkZ  = (zMin + zMax) / 2;
                                reg.srcZone = (uint32_t)(xMin * 31 + yMin * 17 + zMin);
                                reg.size    = (uint32_t)n;
                                DGS::Packet pReg; pReg.pack(reg);
                                tcp_zone_node.send(tcp_zone_node.getSocketFD(), pReg.getRawData(), pReg.getSize());
                                g_bytesTx += pReg.getSize();
                            }
                        }

                        // Cede ownership of what we serve: publish our state to the head so the
                        // orchestrator's topology reroutes it to the surviving neighbour.
                        for (auto it = entityOwnedUntil.begin(); it != entityOwnedUntil.end();)
                        {
                            for (auto& ent : entities)
                                if (ent.uuid == it->first)
                                {
                                    DGS::Packet pEnt; pEnt.pack(ent);
                                    tcp_zone_node.send(tcp_zone_node.getSocketFD(), pEnt.getRawData(), pEnt.getSize());
                                    g_bytesTx += pEnt.getSize();
                                    break;
                                }
                            entityOwnedUntil.erase(it);   // we surrender the lease
                            it = entityOwnedUntil.begin();
                        }

                        // Confirm: ack=1 with the same requestId.
                        DGS::ZoneLifecycle resp{ lc.requestId, 1 };
                        DGS::Packet pAck; pAck.pack(resp);
                        tcp_zone_node.send(tcp_zone_node.getSocketFD(), pAck.getRawData(), pAck.getSize());
                        g_bytesTx += pAck.getSize();
                        break;
                    }
                    case DGS::PKT_DELETE_ZONE:
                    {
                        // §3.9: draining finished → authoritatively destroy the module's zone and exit.
                        auto lc = pRecv.unpackZoneLifecycle();
                        std::cout << "[ZoneNode] DELETE_ZONE (requestId=" << lc.requestId
                                  << ") -> destroying the module zone and exiting" << std::endl;
                        if (z_mod && z_mod->destroyZone) z_mod->destroyZone(z_zone);
                        z_zone = nullptr;
                        exit(0);
                    }
                    case DGS::PKT_ZONE_REGION:
                    {
                        // §3.9 Merge/handoff: the ceding neighbour sends us its region's serialised
                        // state → we fold it into OUR zone with mergeRegion.
                        auto region = pRecv.unpackZoneRegion();
                        if (z_mod && z_mod->mergeRegion && z_zone)
                        {
                            int r = z_mod->mergeRegion(z_zone, region.data, region.size);
                            std::cout << "[ZoneNode] MERGE region srcZone=" << region.srcZone
                                      << " bytes=" << region.size << " -> " << (r == 0 ? "ok" : "fail")
                                      << std::endl;
                        }
                        else
                        {
                            std::cout << "[ZoneNode] PKT_ZONE_REGION with no module/mergeRegion -> ignoring blob ("
                                      << region.size << "b)" << std::endl;
                        }
                        break;
                    }
                    default: break;
                }
            }
        }

        auto start = std::chrono::high_resolution_clock::now();

        // Ghost TTL cleanup: if a ghost gets no update within GHOST_TTL_MS and was not promoted (its
        // owner stopped emitting it: the entity left our neighbourhood or the source vanished), it is
        // dropped so we do not project ownerless phantom entities.
        {
            uint64_t now = nowMs();
            uint64_t ghostTTL = (uint64_t)std::atoi(DGS::envOr("GHOST_TTL_MS", "3000"));
            for (auto it = ghostLastSeen.begin(); it != ghostLastSeen.end();)
            {
                auto g = ghostEntities.find(it->first);
                const bool log = g != ghostEntities.end() && DGS::isLog(g->second.data, g->second.dataSize);
                if (now - it->second > (log ? std::max<uint64_t>(ghostTTL, 3 * DGS::LogBroadcast::kRefreshMs) : ghostTTL))
                {
                    ghostEntities.erase(it->first);
                    it = ghostLastSeen.erase(it);
                }
                else ++it;
            }
        }

        // ── WRITE-THROUGH TO PERSISTENCE ────────────────────────────────────────────────────────
        // The zone is the writer: it is the OWNER, the only node that knows the current state. Periodic,
        // not per update (a world changes far more slowly than it is observed). `ZONE_PERSIST_MS` = 0 turns
        // it off. See docs/history/2026-09-04-zone-restore-and-write-through.md
        {
            const uint64_t now = nowMs();
            const uint64_t persistEvery = (uint64_t)std::atoi(
                DGS::envOr("ZONE_PERSIST_MS", "10000"));

            if (persistEvery > 0 && now - lastPersistMs >= persistEvery)
            {
                lastPersistMs = now;

                // A dropped connection is ordinary: ask a worker to reconnect and carry on ticking (a reconnect
                // here would put name resolution on the tick).
                if (!persistenceUp) spawnLink(/*doRestore*/ false);

                if (persistenceUp)
                {
                    int written = 0;
                    for (const auto& e : entities)
                    {
                        // Only what we OWN. Writing a ghost would mean persisting a neighbour's
                        // entity from our stale projection of it — two writers for one state.
                        //
                        // EXCEPT WORLD OBJECTS: nothing reports a crate, so `STATE_WORLD_OWNED` marks it. ONE rule, here
                        // and in the GC: with the bit, the zone covering its chunk owns it.
                        // See docs/history/2026-09-07-world-objects-not-persisted.md
                        const bool worldOwned = (e.state & DGS::STATE_WORLD_OWNED) != 0;
                        if (!worldOwned)
                        {
                            auto ownIt = entityOwnedUntil.find(e.uuid);
                            if (ownIt == entityOwnedUntil.end() || now >= ownIt->second) continue;
                        }

                        DGS::Packet p; p.pack(e);
                        if (!tcp_persistence.send(tcp_persistence.getSocketFD(),
                                                  p.getRawData(), p.getSize()))
                        {
                            persistenceUp = false;
                            std::cout << "[ZoneNode] persistence link lost while writing" << std::endl;
                            break;
                        }
                        g_bytesTx += p.getSize();
                        ++written;
                    }
                    if (written > 0)
                        std::cout << "[ZoneNode] persisted " << written << " owned entities" << std::endl;
                }
            }
        }

        // ── PLAYER STATS ────────────────────────────────────────────────────────────────────────
        // Increments, every ZONE_STATS_MS (0 = off). With no link they wait here and go out later.
        {
            static const uint64_t statsEvery = (uint64_t)std::atoi(DGS::envOr("ZONE_STATS_MS", "10000"));
            const uint64_t now = nowMs();
            if (statsEvery > 0 && now - lastStatsMs >= statsEvery)
            {
                lastStatsMs = now;
                if (!persistenceUp) spawnLink(/*doRestore*/ false);
                else if (!playerStats.flush(now, [&](const DGS::PlayerStatsDelta& d) {
                             DGS::Packet p; p.packPlayerStats(d);
                             if (!tcp_persistence.send(tcp_persistence.getSocketFD(), p.getRawData(), p.getSize())) return false;
                             g_bytesTx += p.getSize();
                             return true;
                         }) ||
                         !itemTally.flush(now, [&](const std::string& kind, uint64_t n) {
                             DGS::Packet p; p.packItemTally(kind, n);
                             if (!tcp_persistence.send(tcp_persistence.getSocketFD(), p.getRawData(), p.getSize())) return false;
                             g_bytesTx += p.getSize();
                             return true;
                         }))
                {
                    persistenceUp = false;
                    std::cout << "[ZoneNode] persistence link lost while writing player stats" << std::endl;
                }
            }
        }

        // Entity GC (§3.5/§3.6): if an entity I own stops reporting past its lease I purge it, so we
        // do not serve them forever (a leak of `entities`/`lastPosition`/ownership in long sessions).
        {
            uint64_t now = nowMs();
            uint64_t lease = (uint64_t)std::atoi(DGS::envOr("ENTITY_LEASE_MS", "3000"));
            for (auto it = lastActiveSeen.begin(); it != lastActiveSeen.end();)
            {
                if (now - it->second > lease)
                {
                    // A CRATE IS NOT A PLAYER WHO LEFT: the lease is for disconnected clients; `STATE_WORLD_OWNED`
                    // says "the world vouches for this one" and the GC leaves it alone.
                    bool worldOwned = false;
                    for (const auto& ent : entities)
                        if (ent.uuid == it->first) { worldOwned = (ent.state & DGS::STATE_WORLD_OWNED) != 0; break; }
                    if (worldOwned) { ++it; continue; }

                    entityOwnedUntil.erase(it->first);
                    lastPosition.erase(it->first);
                    lastSnapshot.erase(it->first);
                    g_joints.removeAll(it->first);
                    for (auto c = g_controllers.begin(); c != g_controllers.end();)   // a driver who left lets go
                        if (c->second == it->first) c = g_controllers.erase(c); else ++c;
                    // remove it from `entities` if still there (owner died / left the world)
                    for (auto eit = entities.begin(); eit != entities.end();)
                        if (eit->uuid == it->first) eit = entities.erase(eit);
                        else ++eit;
                    it = lastActiveSeen.erase(it);
                }
                else ++it;
            }
        }

        phase(mPhHead);
        // Local SIMULATION (§3.6, C4): the owning zone advances ITS entities with module->step at a
        // fixed tick. Only what is under our lease is simulated; the rest is broadcast as ghosts. If the
        // module crashes (crash guard) it is marked suspect and simulation stops without killing the node.
        {
            uint64_t now  = nowMs();
            uint64_t stepMs = (uint64_t)std::atoi(DGS::envOr("ZONE_STEP_MS", "100"));
            if (now - lastStepMs >= stepMs && z_mod && z_mod->step && z_zone && !z_susStep.load())
            {
                lastStepMs = now;
                float dt = stepMs / 1000.0f;
                DGS::fillWorldQuery(z_wq, z_world, "ZoneNode");   // world time + description (world_clock.h)
                for (auto& e : entities)
                {
                    auto ownIt = entityOwnedUntil.find(e.uuid);
                    if (ownIt == entityOwnedUntil.end() || now >= ownIt->second) continue;
                    if (sigsetjmp(z_sigJmp, 1) == 0)
                    {
                        z_inModule = 1;
                        z_mod->step(z_zone, &e, dt, &z_wq);
                        z_inModule = 0;
                    }
                    else
                    {
                        z_inModule = 0;
                        std::cout << "[ZoneNode] CRASH in the module during step -> suspending local simulation" << std::endl;
                        break;
                    }
                }
                // The field, once per tick, after the entities (the module has just seen where each player is).
                stepFieldGuarded(now);
            }
        }

        phase(mPhSim);
        checkAndTransfer(tcp_zone_node, entities, entityOwnedUntil, handoffLastTry, HANDOFF_RETRY_MS,
                         xMin, xMax, yMin, yMax, zMin, zMax);
        // GHOSTS AT THE BROADCAST RATE, not the tick's. A neighbour's client only sees the world every
        // ZONE_BROADCAST_MS, so ghost deltas at 60 Hz were six times the traffic anybody could use — and
        // with narrow zones (everybody near a border) they were a large share of the tick (stress test:
        // 13 % of ticks over budget with 100 m zones vs 4 % with 1 km ones, same players). The delta is
        // against the last EMITTED snapshot, so nothing is lost by emitting less often.
        {
            static uint64_t lastGhostMs = 0;
            static const uint64_t ghostEveryMs = (uint64_t)std::atoi(
                DGS::envOr("ZONE_GHOST_MS", DGS::envOr("ZONE_BROADCAST_MS", "100")));
            if (ghostEveryMs == 0 || nowMs() - lastGhostMs >= ghostEveryMs)
            {
                lastGhostMs = nowMs();
                emitGhostDeltas(tcp_zone_node, entities, lastSnapshot, xMin, xMax, yMin, yMax, zMin, zMax, threshold);
            }
        }

        // Simulation rate and broadcast rate are separate knobs: more Hz makes the simulation smoother,
        // bandwidth (the scarce resource here, not CPU) is decided by `ZONE_BROADCAST_MS`. Default 100 ms;
        // raising it is what makes neighbours move smoothly without client smoothing, at linear bandwidth
        // cost. 0 = every tick. See docs/history/2026-09-07-tick-60hz-and-decoupled-rates.md
        phase(mPhXfer);
        static uint64_t lastBroadcastMs = 0;
        const uint64_t  bcastEveryMs = (uint64_t)std::atoi(
            DGS::envOr("ZONE_BROADCAST_MS", "100"));
        const bool toca = (bcastEveryMs == 0) || (nowMs() - lastBroadcastMs >= bcastEveryMs);

        // The snapshot is built and sealed ONCE per period and the recipients are SPREAD over the period's
        // ticks: each client still gets one snapshot every `ZONE_BROADCAST_MS`, no single tick carries the
        // N×M. One tick of slack is kept so the last slice still leaves inside the period.
        // See docs/history/2026-11-29-broadcast-spread.md
        static BroadcastFrames snapshot;
        static int slice = 0, slices = 1;
        static DGS::PerceptionFilter perception(perceptionConfigFromEnv());
        static std::vector<DGS::PerceiveEntity> pAll;
        static std::unordered_map<uint32_t, size_t> pFrameOf, pEntOf;
        const bool perceiving = z_perc && z_zone && !z_susPerc.load();
        if (toca)
        {
            lastBroadcastMs = nowMs();
            snapshot = buildBroadcast(entities, ghostEntities, csX, csY, csZ);
            const uint64_t tickMs = std::max<uint64_t>(1, (uint64_t)std::atoi(DGS::envOr("ZONE_TICK_US", "16666")) / 1000);
            slices = bcastEveryMs == 0 ? 1 : (int)std::clamp<uint64_t>(bcastEveryMs / tickMs, 2, 32) - 1;
            slice = 0;
            if (perceiving)
            {
                DGS::fillWorldQuery(z_wq, z_world, "ZoneNode");
                std::unordered_map<uint32_t, const DGS::EntityTransfer*> fullOf;
                for (const auto& e : entities) fullOf[e.uuid] = &e;
                pAll.clear(); pFrameOf.clear(); pEntOf.clear();
                pAll.reserve(snapshot.frames.size());
                for (size_t i = 0; i < snapshot.frames.size(); ++i)
                {
                    const auto& f = snapshot.frames[i];
                    if (f.ground) continue;   // sent by distance (broadcastPerceived)
                    if (!pFrameOf.emplace(f.uuid, i).second) continue;   // a ghost shadowing a local entity
                    DGS::PerceiveEntity pe;
                    pe.uuid = f.uuid; pe.g[0] = f.gx; pe.g[1] = f.gy; pe.g[2] = f.gz;
                    auto fe = fullOf.find(f.uuid);
                    if (fe != fullOf.end()) { pe.full = fe->second; pe.type = (uint8_t)fe->second->type; }
                    pAll.push_back(pe);
                }
                // `pAll` skips duplicates, so its indices are not frame indices: `pFrameOf` maps uuid →
                // frame (for sending), `pEntOf` uuid → position in `pAll` (for the observer).
                for (size_t i = 0; i < pAll.size(); ++i) pEntOf[pAll[i].uuid] = i;
            }
        }
        mPercPairs.set((double)perception.pairCount());

        if (slice < slices)
        {
            const uint64_t pnow = nowMs();
            size_t idx = 0;
            for (const auto& [uuid, endpoint] : clientMap)
            {
                if ((int)(idx++ % (size_t)slices) != slice) continue;   // this client's slice is another tick
                sendFieldTo(udp_zone_node, endpoint.first, endpoint.second, uuid);   // its ground, whatever it sees
                if (perceiving)
                {
                    // With a perception rule each player gets what their character perceives (perception.h).
                    // No position for this player yet → nothing (in radius mode the zone sends everything
                    // on that first tick; here that would be exactly the leak this exists to stop).
                    auto self = pEntOf.find(uuid);
                    if (self == pEntOf.end()) continue;
                    broadcastPerceived(udp_zone_node, endpoint.first, endpoint.second, snapshot, pAll, pFrameOf,
                                       self->second, INTEREST_RADIUS_M, perception, pnow);
                    continue;
                }
                // The recipient's own position is the centre of its interest. Until we have one — the
                // very first tick after it appears — it is sent everything, because guessing where
                // somebody is in order to decide what they may see is worse than a moment of extra data.
                bool haveCentre = false;
                float cx = 0, cy = 0, cz = 0;
                for (const auto& f : snapshot.frames)
                    if (f.uuid == uuid) { cx = f.gx; cy = f.gy; cz = f.gz; haveCentre = true; break; }
                broadcastToClient(udp_zone_node, endpoint.first, endpoint.second, snapshot,
                                  INTEREST_RADIUS_M, haveCentre, cx, cy, cz, uuid);
            }
        }

        // ...and to the observers, from the SAME snapshot (a viewer that showed something different from
        // what the players are being sent would be worse than no viewer at all), in the first slice: at
        // the players' rate, not every tick. The lease expiry is still checked every tick (cheap).
        {
            const uint64_t now = nowMs();
            for (auto it = observers.begin(); it != observers.end();)
            {
                if (now >= it->second.leaseUntilMs)
                {
                    std::cout << "[ZoneNode] observer lease expired " << it->first << std::endl;
                    it = observers.erase(it);
                    continue;
                }
                if (slice == 0)
                    broadcastToClient(udp_zone_node, it->second.endpoint.first,
                                      it->second.endpoint.second, snapshot);
                ++it;
            }
        }
        if (slice < slices) ++slice;

        phase(mPhBcast);
        DGS::ServerMetrics metrics{};
        metrics.ramUsage       = getRAM();
        metrics.node.chunkXMin = xMin; metrics.node.chunkXMax = xMax;
        metrics.node.chunkYMin = yMin; metrics.node.chunkYMax = yMax;
        metrics.node.chunkZMin = zMin; metrics.node.chunkZMax = zMax;
        std::strncpy(metrics.node.addr, zoneAddr, sizeof(metrics.node.addr) - 1);
        metrics.node.port = udpPort;

        // WHERE the load is, one coarse histogram per axis over this zone's own box. The orchestrator
        // has never had this: it knew the box and one entity COUNT, so a split could only cut the box
        // down the middle — and a crowd standing in chunk 3 of a 0..100 zone got a cut at 50 that left
        // them all on one side. See ServerMetrics for what it deliberately does not capture.
        //
        // Bucketing is over the CURRENT box, which the same packet carries, so the head can invert it
        // without agreeing on anything else. A box of one chunk collapses to bucket 0, which is right:
        // there is nothing to divide.
        {
            auto bucket = [](int32_t v, int32_t lo, int32_t hi) -> uint32_t {
                const int64_t span = (int64_t)hi - (int64_t)lo + 1;
                if (span <= 1) return 0;
                int64_t b = ((int64_t)v - (int64_t)lo) * (int64_t)DGS::MAX_SPLIT_BUCKETS / span;
                if (b < 0) b = 0;
                if (b >= (int64_t)DGS::MAX_SPLIT_BUCKETS) b = DGS::MAX_SPLIT_BUCKETS - 1;
                return (uint32_t)b;
            };
            for (const auto& e : entities)
            {
                // Saturating: a bucket with more than 65535 entities in it is already far past
                // anything a zone can serve, and wrapping would point the cut at the wrong place.
                uint16_t& bx = metrics.popX[bucket(e.chunkX, xMin, xMax)];
                uint16_t& by = metrics.popY[bucket(e.chunkY, yMin, yMax)];
                uint16_t& bz = metrics.popZ[bucket(e.chunkZ, zMin, zMax)];
                if (bx < 0xFFFF) ++bx;
                if (by < 0xFFFF) ++by;
                if (bz < 0xFFFF) ++bz;
            }
        }
        metrics.startTimeS      = (uint64_t)std::time(nullptr);
        metrics.bytesRx         = g_bytesRx;
        metrics.bytesTx         = g_bytesTx;
        metrics.failedTransfers = statTimeout;
        metrics.activeEntities  = (uint32_t)entities.size();

        mEntities.set((double)entities.size());
        mClients.set((double)clientMap.size());
        mObservers.set((double)observers.size());
        mGhosts.set((double)ghostEntities.size());
        mRx.setTotal(g_bytesRx); mTx.setTotal(g_bytesTx);
        mS1.setTotal(statRejected); mValSent.setTotal(statSent);
        mValTimeout.setTotal(statTimeout); mViolations.setTotal(statViolations);
        mValState.set(validated ? (cbState == 1 ? 2 : 1) : 0);
        mHeadUp.set(headUp ? 1 : 0);
        mModCrash.set((z_susStep.load() || z_susPerc.load()) ? 1 : 0);
        mPercActive.set((z_perc && z_zone && !z_susPerc.load()) ? 1 : 0);

        // Validation STATUS heartbeat towards the head (P2) — every 5 s.
        if (nowMs() - lastStatusMs > 5000)
        {
            DGS::ValidatorStatus st{};
            st.state      = (int8_t)(validated ? (cbState == 1 ? 2 : 1) : 0);  // 0=no validator, 1=ok, 2=breaker open
            st.reqSent    = statSent;
            st.reqTimeout = statTimeout;
            st.bytesRecv  = g_bytesRx;
            st.failedTransfers = statViolations;
            st.activeEntities  = (uint32_t)entities.size();
            st.timestampMs     = nowMs();
            DGS::Packet pSt; pSt.pack(st);
            tcp_zone_node.send(tcp_zone_node.getSocketFD(), pSt.getRawData(), pSt.getSize());
            g_bytesTx += pSt.getSize();
            lastStatusMs = nowMs();
        }

        auto end = std::chrono::high_resolution_clock::now();
        metrics.performance = std::chrono::duration<float, std::milli>(end - start).count();

        // Telemetry has its own period, not the tick's: the orchestrator decides on moving averages over
        // tens of seconds. How often we MEASURE and how often we SIMULATE are different questions.
        {
            static uint64_t lastMetricsMs = 0;
            const uint64_t everyMs = (uint64_t)std::atoi(
                DGS::envOr("ZONE_METRICS_MS", "100"));
            if (nowMs() - lastMetricsMs >= everyMs)
            {
                lastMetricsMs = nowMs();
                DGS::Packet p;
                p.pack(metrics);
                g_bytesTx += p.getSize();
                if (headUp && !tcp_zone_node.send(tcp_zone_node.getSocketFD(), p.getRawData(), p.getSize()))
                    headLost("Connection with HeadServer lost");
            }
        }

        // A FIXED PERIOD, not a fixed pause: sleep only the remainder, so a real overrun shows as a rate
        // drop instead of silently stretching the period.
        //
        // 60 Hz: the tick costs ~0.1 ms (0.6% of a 16.6 ms budget), and a faster tick is what makes a
        // neighbour's position update often enough. What scales with Hz is broadcast bandwidth, which the
        // interest radius and `ZONE_BROADCAST_MS` bound, not the clock.
        // See docs/history/2026-09-07-tick-60hz-and-decoupled-rates.md
        {
            phase(mPhRest);
            const int64_t spentUs = std::chrono::duration_cast<std::chrono::microseconds>(
                                        std::chrono::steady_clock::now() - tickStart).count();
            const int64_t budgetUs = (int64_t)std::atoi(
                DGS::envOr("ZONE_TICK_US", "16666"));
            mTick.observe((double)spentUs / 1000.0);
            if (spentUs >= budgetUs) mOverrun.inc();
            if (spentUs < budgetUs) usleep((useconds_t)(budgetUs - spentUs));
        }
    }

    return 0;
}
