#ifndef DGS_EVENT_LOOP_H
#define DGS_EVENT_LOOP_H

// Reading TCP connections from a single-threaded epoll loop WITHOUT ever blocking on one peer.
//
// ⚠️ Every node's loop used to call `TCPSocket::receive`, which reads a WHOLE frame and waits until it
// has it. A connection that sent a length prefix and half a payload — and then simply held the socket
// open — froze that node for everybody else, indefinitely. Found by `tools/fuzz/boofuzz_nodes.py` on the
// head (case 703: `00 00 00 02 07`, five bytes, no credentials needed) and then confirmed by hand on the
// social node too, whose port is open to players. `tests/malformed_e2e.cpp` pins it for every node.
//
// `drainFrames` reads what is THERE (`receiveSome`, non-blocking), keeps a partial frame in the
// connection's own `PacketFramer`, and hands over only complete packets.

#include "include/dgs/network.h"
#include "include/dgs/packet.h"
#include "include/dgs/metrics.h"

#include <cstdint>
#include <iostream>
#include <vector>

namespace DGS
{
    /// Drains `fd` and calls `onPacket(Packet&)` for each COMPLETE packet.
    ///
    /// @param again  receives `fd` when OpenSSL still holds decrypted bytes after this call: epoll
    ///               reports the KERNEL's buffer and will not wake for them, so the caller must come
    ///               back to it (poll with timeout 0 while `again` is not empty).
    /// @return false when the connection is finished — the peer closed, a fatal error, or a corrupt
    ///         length (not resynchronised on a node link: the stream is broken or hostile, and
    ///         `TCPSocket::receive` has always treated it as the end). The caller drops the peer.
    ///
    /// Bounded per call (64 reads), with packets dispatched BETWEEN reads, so one fast peer can neither
    /// monopolise the loop nor grow its buffer beyond one frame.
    template <typename OnPacket>
    inline bool drainFrames(TCPSocket& s, int fd, PacketFramer& fr, std::vector<int>& again,
                            const char* who, OnPacket&& onPacket)
    {
        // Every epoll node reads through here, so these two series exist on all of them for free.
        static auto& mBytes  = Metrics::Registry::get().counter("dgs_tcp_rx_bytes_total", "Bytes read from TCP peers");
        static auto& mFrames = Metrics::Registry::get().counter("dgs_tcp_frames_rx_total", "Complete frames received from TCP peers");
        static auto& mCorrupt = Metrics::Registry::get().counter("dgs_tcp_corrupt_drops_total",
                                                                 "Peers dropped for corrupt framing (fuzzing, attack, or a bug)");
        uint8_t buffer[16384];
        std::vector<uint8_t> frame;
        bool gone = false;
        for (int round = 0; round < 64; ++round)
        {
            const int r = s.receiveSome(fd, buffer, sizeof(buffer));
            if (r > 0)       { fr.feed(buffer, (size_t)r); mBytes.inc((uint64_t)r); }
            else if (r == 0) gone = true;
            while (!gone && fr.next(frame))
            {
                Packet p;
                p.setBuffer(frame.data(), frame.size());
                mFrames.inc();
                onPacket(p);
            }
            if (r <= 0) break;
        }
        if (fr.discards() > 0)
        {
            std::cerr << "[" << who << "] corrupt framing from fd=" << fd << " -> dropping the connection"
                      << std::endl;
            mCorrupt.inc();
            gone = true;
        }
        if (!gone && s.tlsEnabled() && s.pending(fd)) again.push_back(fd);
        return !gone;
    }
}

#endif // DGS_EVENT_LOOP_H
