// libFuzzer target: `AuthGate::consume`, the listener side of node authentication.
//
// The PKT_AUTH packet is the ONE thing an unauthenticated peer is allowed to send to a node-only
// port, so its parser is the whole pre-auth attack surface. Two properties:
//
//   1. memory safety on any input (ASan/UBSan);
//   2. NO INPUT AUTHENTICATES. The fuzzer does not know the secret, so a descriptor that ends up
//      `allows()`-ed after consuming fuzz bytes means the gate accepted something other than a valid
//      HMAC — a forgery. (Guessing a 256-bit MAC by chance is not a thing that happens.)
//
// A positive control runs once at start-up: a packet built with the real secret MUST authenticate,
// or property 2 would also hold on a gate that refuses everybody.

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#include "include/dgs/auth.h"

using namespace DGS;

namespace
{
    constexpr const char* SECRET = "fuzz-cluster-secret-not-a-real-one";

    void trap(bool ok)
    {
        if (!ok) __builtin_trap();
    }

    Packet validAuth()
    {
        uint8_t nonce[AUTH_NONCE_LEN];
        for (size_t i = 0; i < AUTH_NONCE_LEN; ++i) nonce[i] = (uint8_t)(i * 37 + 1);
        const uint64_t ts = authNowMs();
        uint8_t mac[AUTH_MAC_LEN];
        authMac(SECRET, nonce, ts, mac);
        Packet p;
        p.write<PacketType>(PKT_AUTH);
        p.writeRaw(nonce, sizeof(nonce));
        p.write<uint64_t>(ts);
        p.writeRaw(mac, sizeof(mac));
        return p;
    }

    AuthGate& gate()
    {
        static AuthGate* g = [] {
            setenv("DGS_CLUSTER_SECRET", SECRET, 1);
            auto* gg = new AuthGate("fuzz");
            trap(gg->enabled());
            // Positive control on a descriptor the fuzz loop never uses.
            Packet ok = validAuth();
            gg->consume(-1, ok);
            trap(gg->allows(-1));
            return gg;
        }();
        return *g;
    }
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    AuthGate& g = gate();
    if (size == 0 || size > MAX_PACKET_SIZE) return 0;

    Packet p;
    p.setBuffer(data, size);
    const int fd = 7;
    g.forget(fd);
    g.consume(fd, p);
    trap(!g.allows(fd));
    return 0;
}
