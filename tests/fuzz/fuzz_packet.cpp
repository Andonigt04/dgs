// libFuzzer target: every decoder a node runs on bytes that came off the wire.
//
// The input is one packet exactly as a node holds it after framing/unsealing: byte 0 is the
// PacketType, the rest is whatever the sender chose. A node must survive ANY of these: the decoders
// throw `std::runtime_error` on a short or lying buffer and the callers catch it, so an exception is
// a correct outcome here. What is NOT correct, and what ASan/UBSan turn into a crash, is reading or
// writing outside a buffer, a misaligned access or signed overflow while decoding — the
// `EntityTransfer.dataSize = 60000` stack overflow (packet.cpp) is the bug this target exists to
// keep dead.
//
// After a successful decode the value is re-encoded and decoded again and must come back the same
// for the types whose wire form is canonical: a decoder that "succeeds" on garbage and produces a
// value its own encoder cannot reproduce is reading something other than what it thinks.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>

#include "include/dgs/packet.h"
#include "include/dgs/world_clock.h"

using namespace DGS;

namespace
{
    // Fresh packet over the input for every decoder: `read` moves a cursor and some decoders start
    // at `readPos = 1` themselves, others rely on it.
    Packet over(const uint8_t* d, size_t n)
    {
        Packet p;
        p.setBuffer(d, n);
        return p;
    }

    template <typename F>
    void tolerate(F&& f)
    {
        try { f(); }
        catch (const std::exception&) { /* rejected: the expected outcome for garbage */ }
    }

    void trap(bool ok)
    {
        if (!ok) __builtin_trap();
    }

    void roundTripEntity(const EntityTransfer& a)
    {
        Packet q;
        q.pack(a);
        EntityTransfer b{};
        trap(q.tryUnpackEntityTransfer(b));
        trap(a.uuid == b.uuid && a.type == b.type && a.dataSize == b.dataSize &&
             a.chunkX == b.chunkX && a.chunkY == b.chunkY && a.chunkZ == b.chunkZ &&
             std::memcmp(a.data, b.data, a.dataSize) == 0);
    }
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    if (size == 0 || size > MAX_PACKET_SIZE) return 0;

    // The non-throwing path the UDP ingest uses.
    {
        Packet p = over(data, size);
        EntityTransfer e{};
        if (p.tryUnpackEntityTransfer(e)) roundTripEntity(e);
    }

    // Every throwing decoder, regardless of the type byte: a node dispatches on byte 0, but a bug in
    // dispatch would hand a decoder the wrong type, so each must be safe on any input.
    tolerate([&] { over(data, size).unpackEntityTransfer(); });
    tolerate([&] { over(data, size).unpackCommand(); });
    tolerate([&] { over(data, size).unpackServerMetrics(); });
    tolerate([&] { over(data, size).unpackZoneQuery(); });
    tolerate([&] { over(data, size).unpackZoneResponse(); });
    tolerate([&] { over(data, size).unpackZoneListResponse(); });
    tolerate([&] { over(data, size).unpackGhostDelta(); });
    tolerate([&] { over(data, size).unpackChatMessage(); });
    tolerate([&] { over(data, size).unpackValidateRequest(); });
    tolerate([&] { over(data, size).unpackValidateAck(); });
    tolerate([&] { over(data, size).unpackValidatorStatus(); });
    tolerate([&] { over(data, size).unpackEntityReassign(); });
    tolerate([&] { over(data, size).unpackZoneLifecycle(); });
    tolerate([&] { over(data, size).unpackZoneRegion(); });
    tolerate([&] { over(data, size).unpackSocialDelta(); });
    tolerate([&] { over(data, size).unpackAccountAction(); });
    tolerate([&] { over(data, size).unpackPersistQuery(); });
    tolerate([&] { over(data, size).unpackPersistRange(); });

    {
        Packet p = over(data, size);
        ActionRequest r{};
        tolerate([&] { (void)p.tryUnpackActionRequest(r); });
    }
    {
        Packet p = over(data, size);
        ActionAck a{};
        tolerate([&] { (void)p.tryUnpackActionAck(a); });
    }
    {
        Packet p = over(data, size);
        uint32_t seq = 0; uint64_t t = 0;
        tolerate([&] { (void)p.tryUnpackPing(seq, t); });
    }
    {
        Packet p = over(data, size);
        uint8_t acc = 0; uint32_t lease = 0; std::string reason;
        tolerate([&] { (void)p.tryUnpackObserveAck(acc, lease, reason); });
    }
    {
        Packet p = over(data, size);
        int32_t x = 0, y = 0, z = 0;
        tolerate([&] { (void)p.tryUnpackRelocateZone(x, y, z); });
    }
    // The world node's packets (world_clock.h): the time a player is TOLD must not come from a
    // packet that only looked well-formed.
    {
        Packet p = over(data, size);
        uint32_t seq = 0; uint64_t echo = 0;
        (void)unpackWorldTimeReq(p, seq, echo);
        WorldTime t; (void)unpackWorldTime(p, t);
        int64_t ms = 0; double rate = 0; (void)unpackWorldTimeSet(p, ms, rate);
        WorldInfo wi;
        if (unpackWorldInfo(p, wi)) trap(wi.version == wi.computeVersion());
    }
    return 0;
}
