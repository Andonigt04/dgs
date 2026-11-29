// libFuzzer target: `PacketFramer`, the code that turns a node's raw TCP stream into packets.
//
// It is the first thing every byte from a peer goes through, before any authentication, so it must
// hold under an adversary who controls both the bytes and how the kernel splits them. Two modes,
// chosen by the first input byte:
//
//   GARBAGE — the rest of the input is the stream, fed in pieces whose sizes come from the input too.
//             Nothing to compare against; what must hold is memory safety (ASan) and that the framer
//             never delivers an impossible frame or hoards more than one maximal frame of pending
//             bytes (a peer must not be able to grow a node's memory without bound).
//
//   FRAMES  — the input is turned into a sequence of WELL-FORMED frames, then split at
//             input-chosen points. Every frame must come out, in order, byte for byte, however the
//             stream was cut. That is the property `socket_framing_test` checks on a few hand-picked
//             splits; here the splits are adversarial.

#include <cstddef>
#include <cstdint>
#include <vector>

#include "include/dgs/packet.h"

using namespace DGS;

namespace
{
    void trap(bool ok)
    {
        if (!ok) __builtin_trap();
    }

    // Small byte-reader over the fuzz input.
    struct Cursor
    {
        const uint8_t* d; size_t n; size_t i = 0;
        bool   more() const { return i < n; }
        uint8_t u8()        { return i < n ? d[i++] : 0; }
        uint16_t u16()      { uint16_t a = u8(); return (uint16_t)(a | (u8() << 8)); }
    };

    // Invariant after any `next` that returned false: what is held is at most one maximal frame plus
    // its prefix and the next prefix being looked at.
    constexpr size_t HOARD_LIMIT = MAX_PACKET_SIZE + 8;

    void garbage(Cursor c)
    {
        PacketFramer f;
        std::vector<uint8_t> out;
        while (c.more())
        {
            const size_t piece = 1 + c.u8() % 64;
            std::vector<uint8_t> buf;
            for (size_t k = 0; k < piece && c.more(); ++k) buf.push_back(c.u8());
            f.feed(buf.data(), buf.size());
            while (f.next(out))
                trap(!out.empty() && out.size() <= MAX_PACKET_SIZE);
            trap(f.buffered() < HOARD_LIMIT);
        }
    }

    void frames(Cursor c)
    {
        // Build the frames. Sizes are kept modest so one input yields many frames.
        std::vector<std::vector<uint8_t>> sent;
        std::vector<uint8_t> stream;
        const size_t count = 1 + c.u8() % 16;
        for (size_t k = 0; k < count; ++k)
        {
            const size_t len = 1 + c.u16() % 2048;
            std::vector<uint8_t> payload(len);
            for (auto& b : payload) b = c.u8();
            Packet p;
            p.setBuffer(payload.data(), payload.size());
            const std::vector<uint8_t> framed = p.toFramed();
            stream.insert(stream.end(), framed.begin(), framed.end());
            sent.push_back(std::move(payload));
        }

        // Split it where the remaining input says, and collect what comes out.
        PacketFramer f;
        std::vector<std::vector<uint8_t>> got;
        std::vector<uint8_t> out;
        size_t at = 0;
        while (at < stream.size())
        {
            size_t piece = c.more() ? 1 + c.u16() % 4096 : stream.size() - at;
            if (piece > stream.size() - at) piece = stream.size() - at;
            f.feed(stream.data() + at, piece);
            at += piece;
            while (f.next(out)) got.push_back(out);
        }

        trap(got.size() == sent.size());
        for (size_t k = 0; k < sent.size(); ++k) trap(got[k] == sent[k]);
        trap(f.buffered() == 0 && f.discards() == 0);
    }
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    if (size < 1) return 0;
    Cursor c{data + 1, size - 1};
    if (data[0] & 1) frames(c);
    else             garbage(c);
    return 0;
}
