// Writes the seed corpus for the fuzz targets: one WELL-FORMED packet of every type, encoded by the
// same `Packet::pack` the nodes use. Starting the fuzzer from real packets instead of random bytes is
// what lets it reach the decoders' deep branches (a `dataSize` that is almost right, a string length
// one past the end) in minutes instead of never.
//
// Generated at build time rather than committed: a corpus checked into git rots the moment the wire
// format changes, and the encoder is the authority on what "well-formed" means today.
//
// usage: make_seeds <packet-dir> <framer-dir> <auth-dir>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "include/dgs/auth.h"
#include "include/dgs/packet.h"

using namespace DGS;

static int written = 0;

static void put(const std::string& dir, const std::string& name, const std::vector<uint8_t>& bytes)
{
    const std::string path = dir + "/" + name;
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) { std::perror(path.c_str()); return; }
    std::fwrite(bytes.data(), 1, bytes.size(), f);
    std::fclose(f);
    ++written;
}

static std::vector<uint8_t> bytesOf(const Packet& p)
{
    return std::vector<uint8_t>(p.getRawData(), p.getRawData() + p.getSize());
}

int main(int argc, char** argv)
{
    if (argc != 4) { std::fprintf(stderr, "usage: %s <packet-dir> <framer-dir> <auth-dir>\n", argv[0]); return 2; }
    const std::string pk = argv[1], fr = argv[2], au = argv[3];

    std::vector<std::vector<uint8_t>> all;
    auto add = [&](const char* name, const Packet& p) { put(pk, name, bytesOf(p)); all.push_back(bytesOf(p)); };

    Packet p;
    {
        EntityTransfer e{};
        e.uuid = 42; e.chunkX = 1; e.chunkY = -2; e.chunkZ = 3; e.pos[0] = 1.5f; e.dataSize = 8;
        std::memcpy(e.data, "payload!", 8);
        p.pack(e); add("entity_transfer", p);
        e.dataSize = 0; p.pack(e); add("entity_transfer_empty", p);
    }
    { Command c{}; std::strcpy(c.addr, "127.0.0.1"); c.port = 24420; c.chunkSizeX = 1000; p.pack(c); add("command", p); }
    { ActionRequest a{}; a.requestId = 7; p.pack(a); add("action_request", p); }
    { ActionAck a{}; a.requestId = 7; p.pack(a); add("action_ack", p); }
    { ServerMetrics m{}; m.performance = 12.5f; p.pack(m); add("metrics", p); }
    { ZoneQuery q{}; q.uuid = 1; q.chunkX = 4; p.pack(q); add("zone_query", p); }
    { ZoneResponse r{}; p.pack(r); add("zone_response", p); }
    { ZoneListResponse l{}; l.count = 2; p.pack(l); add("zone_list", p); }
    { GhostDelta g{}; p.pack(g); add("ghost_delta", p); }
    { ChatMessage c{}; std::strcpy(c.username, "player"); std::strcpy(c.text, "hello"); p.pack(c); add("chat", p); }
    { ValidateRequest v{}; v.requestId = 3; v.entity.dataSize = 0; p.pack(v); add("validate_req", p); }
    { ValidateAck v{}; v.requestId = 3; p.pack(v); add("validate_ack", p); }
    { ValidatorStatus s{}; p.pack(s); add("validator_status", p); }
    { EntityReassign r{}; p.pack(r); add("reassign", p); }
    { ZoneLifecycle l{}; l.requestId = 9; p.pack(l); add("drain", p); p.packDelete(l); add("delete_zone", p); }
    { ZoneRegion r{}; r.size = 16; p.pack(r); add("zone_region", p); }
    { SocialDelta s{}; s.targetUuid = 5; p.pack(s); add("social_delta", p); }
    { AccountAction a{}; p.pack(a); add("account", p); }
    { p.packPing(PKT_PING, 1, 123456789ull); add("ping", p); }
    { p.packObserveAck(1, 3000, "token"); add("observe_ack", p); }
    { p.packRelocateZone(1, 2, 3); add("relocate", p); }
    { p.packPersistQuery(42); add("persist_query", p); }
    { PersistRange r{}; r.chunkXMax = 10; r.limit = 100; p.packPersistRange(r); add("persist_range", p); }

    // Framer: byte 0 selects the mode (odd = frames, even = garbage). The "garbage" seed is a real
    // framed stream, which is the interesting thing to corrupt.
    {
        std::vector<uint8_t> stream{0};
        for (const auto& b : all) { Packet q; q.setBuffer(b.data(), b.size()); auto f = q.toFramed(); stream.insert(stream.end(), f.begin(), f.end()); }
        put(fr, "stream", stream);
        put(fr, "frames", {1, 4, 10, 0, 200, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 64, 0});
    }

    // Auth: a well-formed PKT_AUTH with a wrong MAC, and a truncated one.
    {
        Packet a;
        a.write<PacketType>(PKT_AUTH);
        uint8_t nonce[AUTH_NONCE_LEN] = {1, 2, 3};
        a.writeRaw(nonce, sizeof(nonce));
        a.write<uint64_t>(authNowMs());
        uint8_t mac[AUTH_MAC_LEN] = {};
        a.writeRaw(mac, sizeof(mac));
        auto b = bytesOf(a);
        put(au, "auth_bad_mac", b);
        b.resize(10);
        put(au, "auth_truncated", b);
    }

    std::printf("make_seeds: %d seeds\n", written);
    return written > 0 ? 0 : 1;
}
