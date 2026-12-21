#include "include/dgs/network.h"
#include "include/dgs/types.h"
#include "include/dgs/host.h"

#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/sha.h>
#include <openssl/rand.h>
#include <openssl/x509v3.h>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <string>
#include <thread>
#include <map>
#include <mutex>
#include <cstdlib>
#include <vector>
#include <cstring>

#include "include/dgs/os_socket.h"   // the sockets of each system (Linux, Windows)
#include <algorithm>
#include <filesystem>
#include <iostream>

namespace DGS
{

#ifdef HARUKA_IPV6
    using SocketAddrType = sockaddr_in6;
    constexpr int AF_FAMILY = AF_INET6;
#else
    using SocketAddrType = sockaddr_in;
    constexpr int AF_FAMILY = AF_INET;
#endif

    static SocketAddrType newAddress(int port)
    {
        SocketAddrType addr{};
#ifdef HARUKA_IPV6
        addr.sin6_family = AF_FAMILY;
        addr.sin6_port   = htons(port);
        addr.sin6_addr   = in6addr_any; // Linux constant for "any IP" over IPv6
#else
        addr.sin_family  = AF_FAMILY;
        addr.sin_port    = htons(port);
        addr.sin_addr.s_addr = INADDR_ANY;
#endif
        return addr;
    }

    namespace { int resolveCached(const std::string& host, int timeoutMs, std::vector<sockaddr_storage>& out); }

    /// One literal address into `dest`. False if it is not a literal of this build's family.
    static bool literalDest(const std::string& address, SocketAddrType& dest)
    {
#ifdef HARUKA_IPV6
        if (inet_pton(AF_INET6, address.c_str(), &dest.sin6_addr) == 1) return true;
        if (address.find(':') == std::string::npos)
        {
            const std::string mapped = "::ffff:" + address;
            if (inet_pton(AF_INET6, mapped.c_str(), &dest.sin6_addr) == 1) return true;
        }
        return false;
#else
        if (inet_pton(AF_INET, address.c_str(), &dest.sin_addr) == 1) return true;
        return address.rfind("::ffff:", 0) == 0 && inet_pton(AF_INET, address.c_str() + 7, &dest.sin_addr) == 1;
#endif
    }

    /// A NAME into `dest`, from the shared resolver cache, waiting at most 1 ms: a datagram is never
    /// held up by DNS. The first send to a new name finds the lookup still running and fails (or falls
    /// back to the next candidate); the next ones find it cached (30 s, like TCP's).
    static bool namedDest(const std::string& name, SocketAddrType& dest)
    {
        std::vector<sockaddr_storage> addrs;
        if (resolveCached(name, 1, addrs) != 0) return false;
        for (const sockaddr_storage& a : addrs)
        {
#ifdef HARUKA_IPV6
            if (a.ss_family == AF_INET6) { dest.sin6_addr = ((const sockaddr_in6&)a).sin6_addr; return true; }
#endif
        }
        for (const sockaddr_storage& a : addrs)
        {
            if (a.ss_family != AF_INET) continue;
#ifdef HARUKA_IPV6
            // A v4 answer on a dual-stack socket: the v4-mapped form, as for a literal.
            std::memset(&dest.sin6_addr, 0, sizeof(dest.sin6_addr));
            dest.sin6_addr.s6_addr[10] = 0xff; dest.sin6_addr.s6_addr[11] = 0xff;
            std::memcpy(&dest.sin6_addr.s6_addr[12], &((const sockaddr_in&)a).sin_addr, 4);
#else
            dest.sin_addr = ((const sockaddr_in&)a).sin_addr;
#endif
            return true;
        }
        return false;
    }

    /// ⚠️ EL `inet_pton` DE `send`/`sendRaw` SE LLAMABA SIN MIRAR SI FUNCIONABA, y ese es el fallo
    /// silencioso del que todos los demas sintomas eran humo. Si el literal prometido no parsea en la
    /// familia de ESTE socket — una zona anunciada en IPv6 (`MY_POD_IP`) contra un cliente build IPv4,
    /// o el "se conecta a ::1 y no ve nada" clasico — el destino quedaba a `0.0.0.0` y el datagrama se
    /// hundia SIN una sola linea en ningun log: ni en el cliente (solo no sube `txBytes`) ni en el
    /// servidor. Aqui devuelve false, el llamador ve "not sent", y hay una linea que dice QUE paso.
    /// @param dest ya con `family` y `port` puestos por el llamador.
    static bool resolveDest(const std::string& address, SocketAddrType& dest)
    {
        // The common case first and with nothing allocated: a zone answers its players at the literal
        // address their datagrams came from, many times per tick.
        if (address.find(',') == std::string::npos && literalDest(address, dest)) return true;

        // A host spec (host.h): a name, or a list with fallbacks. The first candidate that gives an
        // address wins; a name still being looked up lets the next one (usually its IP) carry this send.
        for (const std::string& c : hostCandidates(address))
            if (literalDest(c, dest) || namedDest(c, dest)) return true;

        // Logged once per address: a sender retries every tick and must not flood the log.
        static std::mutex m;
        static std::map<std::string, bool>* told = new std::map<std::string, bool>;
        std::lock_guard<std::mutex> g(m);
        if (!(*told)[address])
        {
            (*told)[address] = true;
#ifdef HARUKA_IPV6
            std::cerr << "[UDPSocket] send: '" << address << "' no resuelve (ni literal IPv6/v4 ni nombre; "
                         "un nombre nuevo tarda un envio en resolverse)" << std::endl;
#else
            std::cerr << "[UDPSocket] send: '" << address << "' no resuelve en IPv4"
                      << (address.find(':') != std::string::npos ? " (parece IPv6; este build es solo IPv4)" : "")
                      << " (un nombre nuevo tarda un envio en resolverse)" << std::endl;
#endif
        }
        return false;
    }

    UDPSocket::UDPSocket()
    {
        os::netStart();
        socketFD = (int)socket(AF_FAMILY, SOCK_DGRAM, 0);
        if (socketFD < 0) std::cerr << "Failed to create the socket" << std::endl;
        else os::tuneUdp(socketFD, AF_FAMILY);
    }

    UDPSocket::UDPSocket(UDPSocket&& other) noexcept : socketFD(other.socketFD)
    {
        other.socketFD = -1;
    }

    UDPSocket& UDPSocket::operator=(UDPSocket&& other) noexcept
    {
        if (this != &other)
        {
            if (socketFD >= 0) os::closeFd(socketFD);
            socketFD = other.socketFD;
            other.socketFD = -1;
        }
        return *this;
    }

    UDPSocket::~UDPSocket()
    {
        if (socketFD >= 0) os::closeFd(socketFD);
    }

    bool UDPSocket::bind(int port)
    {
        int opt = 1;
        if (os::setOpt(socketFD, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0) std::perror("setsockopt SO_REUSEADDR failed");
#ifdef SO_REUSEPORT
        if (os::setOpt(socketFD, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt)) < 0) std::perror("setsockopt SO_REUSEPORT failed");
#endif
        
        SocketAddrType addr = newAddress(port);

        if (::bind(socketFD, (struct sockaddr*)&addr, sizeof(addr)) < 0)
        {
            perror("bind failed");
            return false;
        }

        return true;
    }

    // ── THE GAME PLANE, ENCRYPTED ───────────────────────────────────────────────────────────────
    // TLS covers the TCP control plane, not the busiest and most personal traffic: every player's
    // position and the zone's broadcast of everyone else's. Unencrypted, anyone on the path reads it (a
    // wallhack feed) and, unauthenticated, can forge a position for somebody else's uuid.
    //
    // WHY NOT DTLS. A DTLS session is per peer, and a zone's broadcast is one payload to N peers: with
    // DTLS the zone would hold N sessions and encrypt the same snapshot N times, which throws away the
    // serialise-once-per-tick property that interest management and `dataSize` were measured against.
    // What fits this shape is a group cipher: one key, one encryption per frame, N sends.
    //
    // So each datagram is sealed with AES-256-GCM: `nonce(12) || ciphertext || tag(16)`, 28 bytes of
    // overhead. The tag is what makes forgery fail, not just eavesdropping.
    //
    // WHAT THIS IS NOT:
    //   · the GROUP key alone would let any client decrypt another client's uplink. That is what the
    //     per-session keys below are for, and the login now issues them.
    //   · REPLAY is not prevented here. A captured datagram can be re-sent within its lifetime. The
    //     anti-cheat layer above already deals with that for the traffic that matters: the validator's
    //     minimum-dt discard exists precisely to reject duplicated and reordered samples, and S1 throws
    //     out anything implausible. Saying it out loud because a reader would otherwise assume GCM's
    //     nonce gives replay protection, which it does not.
    //   · a client that was issued nothing falls back to `DGS_UDP_KEY`, one value for the whole world.
    // ── PER-SESSION KEYS ────────────────────────────────────────────────────────────────────────
    // ONE key for the whole world would let a client that captures another's uplink read it. For the
    // BROADCAST that changes nothing (everyone receives it, and one key lets the zone seal each frame
    // once), but what a player says about THEMSELVES must not be readable by the player next to them.
    // See docs/history/2026-09-07-udp-group-key-only.md
    //
    // So a datagram carries its session in the clear: `session(4) || nonce(12) || ct || tag(16)`,
    // and the session id is bound in as ADDITIONAL AUTHENTICATED DATA, so it cannot be swapped for
    // another without the tag failing.
    //   session 0  → the GROUP key (`DGS_UDP_KEY`): the zone's broadcast, and any client that has not
    //                been issued a session. Every client holds this one; it has to.
    //   session N  → HMAC-SHA256(`DGS_UDP_MASTER`, N). The SERVERS hold the master and derive; a
    //                client is issued only its own key and cannot derive anybody else's.
    //
    // The LOGIN issues both, and `Client::applyLoginKeys` adopts them through `setUdpSessionKey`, so a
    // player needs no key in their environment: the group key to read the world, their own to write.
    static const size_t UDP_SESSION = 4, UDP_NONCE = 12, UDP_TAG = 16;
    // The session of the last datagram this THREAD opened (see `udpLastSession`). Thread-local because
    // a node may open datagrams on several threads; each reads its own right after its own receive.
    static thread_local uint32_t t_lastSession = 0;
    static thread_local bool     t_lastSealed  = false;
    static const size_t UDP_OVERHEAD = UDP_SESSION + UDP_NONCE + UDP_TAG;

    // ── Keys handed out at runtime ──────────────────────────────────────────────────────────────
    // A node gets its keys from the environment, which is right for something an operator starts. A
    // PLAYER cannot: their session key exists precisely so the player beside them cannot read it, and a
    // value baked into the environment before the process starts is shared with everyone who can read
    // the unit file. `setUdpSessionKey` is where a login response lands.
    //
    // Consulted BEFORE the environment. The atomic is not decoration: a zone never sets one of these,
    // and this is on the path of every datagram it opens, so the common case must not touch the mutex.
    static std::atomic<bool>            g_runtimeKeysSet{false};
    static std::mutex                   g_runtimeKeyMtx;
    static std::map<uint32_t, std::array<uint8_t, 32>> g_runtimeKeys;

    /// 64 hex characters -> 32 bytes. @return false on anything else, including a passphrase: hashing
    /// one end and not the other produces two different keys from the same string, and the only symptom
    /// is that nothing arrives.
    static bool hexKey(const std::string& hex, uint8_t out[32])
    {
        if (hex.size() != 64) return false;
        auto nib = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        for (int i = 0; i < 32; ++i)
        {
            const int hi = nib(hex[i * 2]), lo = nib(hex[i * 2 + 1]);
            if (hi < 0 || lo < 0) return false;
            out[i] = (uint8_t)((hi << 4) | lo);
        }
        return true;
    }

    bool setUdpSessionKey(uint32_t session, const std::string& keyHex)
    {
        if (keyHex.empty())
        {
            std::lock_guard<std::mutex> g(g_runtimeKeyMtx);
            g_runtimeKeys.erase(session);
            g_runtimeKeysSet.store(!g_runtimeKeys.empty(), std::memory_order_release);
            return true;
        }

        std::array<uint8_t, 32> k{};
        if (!hexKey(keyHex, k.data())) return false;

        std::lock_guard<std::mutex> g(g_runtimeKeyMtx);
        g_runtimeKeys[session] = k;
        g_runtimeKeysSet.store(true, std::memory_order_release);
        return true;
    }

    /// The runtime key for `session`, if one was handed to us.
    static bool runtimeKeyFor(uint32_t session, uint8_t out[32])
    {
        if (!g_runtimeKeysSet.load(std::memory_order_acquire)) return false;
        std::lock_guard<std::mutex> g(g_runtimeKeyMtx);
        auto it = g_runtimeKeys.find(session);
        if (it == g_runtimeKeys.end()) return false;
        std::memcpy(out, it->second.data(), 32);
        return true;
    }

    /// The non-zero session this process was issued, if any. 0 means "we only hold the group key".
    static uint32_t runtimeOutSession()
    {
        if (!g_runtimeKeysSet.load(std::memory_order_acquire)) return 0;
        std::lock_guard<std::mutex> g(g_runtimeKeyMtx);
        for (const auto& kv : g_runtimeKeys) if (kv.first != 0) return kv.first;
        return 0;
    }

    static bool keyFromPassphrase(const char* env, uint8_t out[32])
    {
        const char* k = std::getenv(env);
        if (!k || !*k) return false;
        SHA256((const unsigned char*)k, std::strlen(k), out);
        return true;
    }

    /// The key for `session`. 0 is the group key; anything else is derived from the master, or is this
    /// process's own issued session key.
    static bool udpKeyFor(uint32_t session, uint8_t out[32])
    {
        // What a login handed us wins over what the environment was started with.
        if (runtimeKeyFor(session, out)) return true;

        if (session == 0) return keyFromPassphrase("DGS_UDP_KEY", out);

        uint8_t master[32];
        if (keyFromPassphrase("DGS_UDP_MASTER", master))
        {
            unsigned int len = 0;
            HMAC(EVP_sha256(), master, 32,
                 (const unsigned char*)&session, sizeof(session), out, &len);
            return len == 32;
        }
        // A client holds only its own session key, not the master. It arrives as the 64 hex
        // characters an API would hand out — decoded, NOT hashed, or the two sides would compute
        // different keys from the same string and the only symptom would be silence.
        const char* mine = std::getenv("DGS_UDP_SESSION");
        if (mine && (uint32_t)std::strtoul(mine, nullptr, 10) == session)
        {
            const char* k = std::getenv("DGS_UDP_SESSION_KEY");
            if (!k) return false;
            const size_t len = std::strlen(k);
            if (len == 64)
            {
                auto nib = [](char c) -> int {
                    if (c >= '0' && c <= '9') return c - '0';
                    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                    return -1;
                };
                for (int i = 0; i < 32; ++i)
                {
                    const int hi = nib(k[i * 2]), lo = nib(k[i * 2 + 1]);
                    if (hi < 0 || lo < 0) return keyFromPassphrase("DGS_UDP_SESSION_KEY", out);
                    out[i] = (uint8_t)((hi << 4) | lo);
                }
                return true;
            }
            return keyFromPassphrase("DGS_UDP_SESSION_KEY", out);
        }
        return false;
    }

    /// Which session this process seals with. 0 = the group key.
    static uint32_t udpOutSession()
    {
        if (const uint32_t rt = runtimeOutSession()) return rt;

        const char* s = std::getenv("DGS_UDP_SESSION");
        if (!s || !*s) return 0;
        const uint32_t id = (uint32_t)std::strtoul(s, nullptr, 10);
        uint8_t k[32];
        return (id != 0 && udpKeyFor(id, k)) ? id : 0;
    }

    static bool udpEnabled()
    {
        if (g_runtimeKeysSet.load(std::memory_order_acquire)) return true;
        uint8_t k[32];
        return keyFromPassphrase("DGS_UDP_KEY", k) || keyFromPassphrase("DGS_UDP_MASTER", k) ||
               keyFromPassphrase("DGS_UDP_SESSION_KEY", k);
    }

    /// session || nonce || ciphertext || tag. @return the sealed length, or 0 on failure.
    static size_t udpSealWith(uint32_t session, const uint8_t key[32], const uint8_t* in, size_t n,
                              uint8_t* out, size_t outCap);
    static size_t udpSeal(const uint8_t* in, size_t n, uint8_t* out, size_t outCap)
    {
        const uint32_t session = udpOutSession();
        uint8_t key[32];
        if (!udpKeyFor(session, key)) return 0;
        return udpSealWith(session, key, in, n, out, outCap);
    }

    static size_t udpSealWith(uint32_t session, const uint8_t key[32], const uint8_t* in, size_t n,
                              uint8_t* out, size_t outCap)
    {
        if (outCap < n + UDP_OVERHEAD) return 0;

        std::memcpy(out, &session, UDP_SESSION);
        uint8_t* nonce = out + UDP_SESSION;
        if (RAND_bytes(nonce, (int)UDP_NONCE) != 1) return 0;

        EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
        if (!ctx) return 0;
        size_t sealed = 0;
        int len = 0;
        bool ok = EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
                  EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, (int)UDP_NONCE, nullptr) == 1 &&
                  EVP_EncryptInit_ex(ctx, nullptr, nullptr, key, nonce) == 1 &&
                  // The session id travels in the clear, so it is bound in as AAD: swapping it for
                  // somebody else's makes the tag fail instead of silently re-labelling the datagram.
                  EVP_EncryptUpdate(ctx, nullptr, &len, out, (int)UDP_SESSION) == 1 &&
                  EVP_EncryptUpdate(ctx, out + UDP_SESSION + UDP_NONCE, &len, in, (int)n) == 1;
        if (ok)
        {
            sealed = UDP_SESSION + UDP_NONCE + (size_t)len;
            int fin = 0;
            ok = EVP_EncryptFinal_ex(ctx, out + sealed, &fin) == 1;
            sealed += (size_t)fin;
            if (ok) ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, (int)UDP_TAG,
                                             out + sealed) == 1;
            sealed += UDP_TAG;
        }
        EVP_CIPHER_CTX_free(ctx);
        return ok ? sealed : 0;
    }

    /// @return the plaintext length, or 0 when the datagram is not ours (wrong key, or tampered with).
    static size_t udpOpen(uint8_t* buf, size_t n)
    {
        if (n < UDP_OVERHEAD) return 0;

        uint32_t session = 0;
        std::memcpy(&session, buf, UDP_SESSION);
        uint8_t key[32];
        if (!udpKeyFor(session, key)) return 0;   // not a session this process can read

        const uint8_t* nonce = buf + UDP_SESSION;
        const size_t ctLen = n - UDP_OVERHEAD;
        std::vector<uint8_t> plain(ctLen ? ctLen : 1);

        EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
        if (!ctx) return 0;
        int len = 0;
        bool ok = EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
                  EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, (int)UDP_NONCE, nullptr) == 1 &&
                  EVP_DecryptInit_ex(ctx, nullptr, nullptr, key, nonce) == 1 &&
                  EVP_DecryptUpdate(ctx, nullptr, &len, buf, (int)UDP_SESSION) == 1 &&
                  EVP_DecryptUpdate(ctx, plain.data(), &len, buf + UDP_SESSION + UDP_NONCE,
                                    (int)ctLen) == 1 &&
                  EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, (int)UDP_TAG,
                                      (void*)(buf + UDP_SESSION + UDP_NONCE + ctLen)) == 1;
        int fin = 0;
        // ⚠️ THE RETURN OF `DecryptFinal` IS THE AUTHENTICATION. Ignoring it would leave a cipher that
        // hides the contents from a reader and accepts anything from a writer.
        if (ok) ok = EVP_DecryptFinal_ex(ctx, plain.data() + len, &fin) == 1;
        EVP_CIPHER_CTX_free(ctx);
        if (!ok) return 0;
        const size_t total = (size_t)len + (size_t)fin;
        std::memcpy(buf, plain.data(), total);
        t_lastSession = session;   // authenticated: whoever sealed this HOLDS that session's key
        t_lastSealed  = true;
        return total;
    }

    uint32_t udpLastSession() { return t_lastSealed ? t_lastSession : 0; }

    bool udpSessionKeyFromMaster(uint32_t session, uint8_t out[32])
    {
        uint8_t master[32];
        if (session == 0 || !keyFromPassphrase("DGS_UDP_MASTER", master)) return false;
        unsigned int len = 0;
        HMAC(EVP_sha256(), master, 32, (const unsigned char*)&session, sizeof(session), out, &len);
        return len == 32;
    }

    bool sealForUdpAs(uint32_t session, const uint8_t key[32], const uint8_t* data, size_t size,
                      std::vector<uint8_t>& out)
    {
        out.resize(size + UDP_OVERHEAD);
        const size_t n = udpSealWith(session, key, data, size, out.data(), out.size());
        out.resize(n);
        return n != 0;
    }
    bool     udpLastWasSealed() { return t_lastSealed; }
    bool     udpSessionsEnforced()
    {
        uint8_t k[32];
        return keyFromPassphrase("DGS_UDP_MASTER", k);
    }

    bool UDPSocket::send(const std::string& address, int port, const uint8_t* data, size_t size)
    {
        SocketAddrType destAddr{};

#ifdef HARUKA_IPV6
        destAddr.sin6_family = AF_FAMILY;
        destAddr.sin6_port = htons(port);
#else
        destAddr.sin_family = AF_FAMILY;
        destAddr.sin_port = htons(port);
#endif
        if (!resolveDest(address, destAddr)) return false;

        // Sealed when a key is configured. The zone encrypts each broadcast frame ONCE and sends the
        // same bytes to everybody, which is what keeps the N-fan-out affordable.
        uint8_t sealed[DGS::MAX_PACKET_SIZE];
        if (udpEnabled())
        {
            const size_t n = udpSeal(data, size, sealed, sizeof(sealed));
            if (n == 0) { std::cerr << "[UDPSocket] could not seal a datagram" << std::endl; return false; }
            data = sealed;
            size = n;
        }

        ssize_t sent = os::sendToFd(socketFD, data, size, (struct sockaddr*)&destAddr, sizeof(destAddr));
        
        return sent == (ssize_t)size;
    }

    bool UDPSocket::sendRaw(const std::string& address, int port, const uint8_t* data, size_t size)
    {
        SocketAddrType destAddr{};
#ifdef HARUKA_IPV6
        destAddr.sin6_family = AF_FAMILY;
        destAddr.sin6_port = htons(port);
#else
        destAddr.sin_family = AF_FAMILY;
        destAddr.sin_port = htons(port);
#endif
        if (!resolveDest(address, destAddr)) return false;
        const ssize_t sent = os::sendToFd(socketFD, data, size,
                                    (struct sockaddr*)&destAddr, sizeof(destAddr));
        return sent == (ssize_t)size;
    }

    size_t UDPSocket::sendRawBatch(const std::string& address, int port,
                                   const std::vector<std::pair<const uint8_t*, size_t>>& frames)
    {
        if (frames.empty()) return 0;
        SocketAddrType destAddr{};
#ifdef HARUKA_IPV6
        destAddr.sin6_family = AF_FAMILY;
        destAddr.sin6_port = htons(port);
#else
        destAddr.sin_family = AF_FAMILY;
        destAddr.sin_port = htons(port);
#endif
        if (!resolveDest(address, destAddr)) return 0;
        size_t sent = 0;
#ifndef __linux__
        for (const auto& f : frames)   // no `sendmmsg`: only the zone, which runs on Linux, sends in bulk
        {
            if (os::sendToFd(socketFD, f.first, f.second, (struct sockaddr*)&destAddr, sizeof(destAddr)) != (ssize_t)f.second) break;
            ++sent;
        }
#else
        constexpr size_t kBatch = 64;
        mmsghdr msgs[kBatch];
        iovec   iov[kBatch];
        for (size_t base = 0; base < frames.size(); base += kBatch)
        {
            const size_t n = std::min(kBatch, frames.size() - base);
            for (size_t i = 0; i < n; ++i)
            {
                iov[i].iov_base = const_cast<uint8_t*>(frames[base + i].first);
                iov[i].iov_len  = frames[base + i].second;
                std::memset(&msgs[i], 0, sizeof(mmsghdr));
                msgs[i].msg_hdr.msg_name    = &destAddr;
                msgs[i].msg_hdr.msg_namelen = sizeof(destAddr);
                msgs[i].msg_hdr.msg_iov     = &iov[i];
                msgs[i].msg_hdr.msg_iovlen  = 1;
            }
            const int r = sendmmsg(socketFD, msgs, (unsigned)n, 0);
            if (r <= 0) break;
            sent += (size_t)r;
            if ((size_t)r < n) break;   // the kernel took fewer (buffer full): the rest is dropped, like UDP
        }
#endif
        return sent;
    }

    bool udpCryptoEnabled() { return udpEnabled(); }

    size_t udpWireSize(size_t size) { return udpEnabled() ? size + UDP_OVERHEAD : size; }

    bool sealForUdp(const uint8_t* data, size_t size, std::vector<uint8_t>& out)
    {
        if (!udpEnabled()) { out.assign(data, data + size); return false; }
        out.resize(size + UDP_OVERHEAD);
        const size_t n = udpSeal(data, size, out.data(), out.size());
        if (n == 0) { out.assign(data, data + size); return false; }
        out.resize(n);
        return true;
    }

    int UDPSocket::receive(uint8_t* buffer, size_t size, std::string& outAddress, int& outPort)
    {
        t_lastSealed = false; t_lastSession = 0;   // until this datagram opens, it proves nothing
        SocketAddrType fromAddr{};
        socklen_t fromLen = sizeof(fromAddr);

        int bytesRecived = (int)os::recvFromFd(socketFD, buffer, size, (struct sockaddr*)&fromAddr, &fromLen);

        if (bytesRecived > 0 && udpEnabled())
        {
            // A datagram that does not authenticate is not ours: wrong key, or somebody editing bytes
            // on the path. It is dropped, and the caller sees "nothing arrived" rather than plaintext
            // that has been tampered with.
            const size_t plain = udpOpen(buffer, (size_t)bytesRecived);
            if (plain == 0) return -1;
            bytesRecived = (int)plain;
        }

        if (bytesRecived >= 0)
        {
#ifdef HARUKA_IPV6
            char ipStr[INET6_ADDRSTRLEN] = {0};
            inet_ntop(AF_INET6, &fromAddr.sin6_addr, ipStr, sizeof(ipStr));  // inet_ntoa is IPv4-only
            outAddress = ipStr;
            outPort = ntohs(fromAddr.sin6_port);
#else
            outAddress = inet_ntoa(fromAddr.sin_addr);
            outPort = ntohs(fromAddr.sin_port);
#endif
        }

        return bytesRecived;
    }

    std::string TCPSocket::localAddress(int fd) const
    {
        struct sockaddr_storage sa{};
        socklen_t len = sizeof(sa);
        if (::getsockname(fd, (struct sockaddr*)&sa, &len) != 0) return {};

        char host[INET6_ADDRSTRLEN] = {0};
#ifdef HARUKA_IPV6
        if (sa.ss_family == AF_INET6)
        {
            sockaddr_in6* s6 = (sockaddr_in6*)&sa;
            // ⚠️ UN PEER IPv4 SOBRE UN LISTENER DUAL-STACK SE VE COMO "::ffff:a.b.c.d". Mandar eso
            // como respuesta rompe `ZoneResponse.addr[MAX_ADDR_LEN]=16` — la forma v4-mapeada no cabe
            // y se truncaba a "::ffff:192.168.0." silenciosamente. Para el DESTINO vale la v4 pelada:
            // tanto el cliente build-IPv4 como el IPv6 (que la reenvuelve en `resolveDest`) la usan.
            if (IN6_IS_ADDR_V4MAPPED(&s6->sin6_addr))
            {
                if (!inet_ntop(AF_INET, &s6->sin6_addr.s6_addr[12], host, sizeof(host))) return {};
            }
            else
            {
                if (IN6_IS_ADDR_UNSPECIFIED(&s6->sin6_addr)) return {};
                if (!inet_ntop(AF_INET6, &s6->sin6_addr, host, sizeof(host))) return {};
            }
        }
        else if (sa.ss_family == AF_INET)
        {
            sockaddr_in* s4 = (sockaddr_in*)&sa;
            if (!inet_ntop(AF_INET, &s4->sin_addr, host, sizeof(host))) return {};
        }
        else return {};
#else
        if (sa.ss_family != AF_INET) return {};
        sockaddr_in* s4 = (sockaddr_in*)&sa;
        if (s4->sin_addr.s_addr == htonl(INADDR_ANY)) return {};
        if (!inet_ntop(AF_INET, &s4->sin_addr, host, sizeof(host))) return {};
#endif
        // "255.255.255.255"+null es lo maximo que un `ZoneResponse.addr[16]` puede llevar; una IPv6
        // global (hasta 46 chars) NO cabe y no debe anunciarse por ahí: en ese caso se devuelve vacio
        // y el head conserva la ruta que la propia zona anuncio.
        if (std::strlen(host) + 1 > DGS::MAX_ADDR_LEN) return {};
        return host;
    }
    
    // ── TLS ─────────────────────────────────────────────────────────────────────────────────────
    // Node authentication decided who may connect; this decides what anyone on the path can read or
    // change, which until now was everything. Off unless all three of DGS_TLS_CERT / DGS_TLS_KEY /
    // DGS_TLS_CA are set, and then it is MUTUAL: the listener demands a client certificate signed by
    // that CA and the connector verifies the server against the same one.
    static const char* tlsEnv(const char* n) { const char* v = std::getenv(n); return (v && *v) ? v : nullptr; }

    static bool tlsConfigured()
    {
        return tlsEnv("DGS_TLS_CERT") && tlsEnv("DGS_TLS_KEY") && tlsEnv("DGS_TLS_CA");
    }

    static void tlsInitOnce()
    {
        static bool done = false;
        if (done) return;
        done = true;
        SSL_library_init();
        SSL_load_error_strings();
    }

    static void tlsReport(const char* what)
    {
        unsigned long e = ERR_get_error();
        char buf[256] = {0};
        if (e) ERR_error_string_n(e, buf, sizeof(buf));
        std::cerr << "[TCPSocket] TLS " << what << " failed: " << (e ? buf : "no detail") << std::endl;
    }

    // ── One connection, two threads ─────────────────────────────────────────────────────────────
    // ⚠️ THIS WAS A LATENT UNDEFINED BEHAVIOUR AND IT WAS WRITTEN DOWN BEFORE IT WAS FIXED. `Client`
    // sends from the caller's thread (`sendChat`, the query inside `sendTransform`) and receives on
    // `recvLoop`, both over the same descriptor. On plain TCP that is fine — the kernel serialises two
    // `send`s and a concurrent `recv` touches nothing the writer touches. On TLS it is not: `SSL_read`
    // and `SSL_write` share ONE record layer, one sequence number and one error queue, so running them
    // at once corrupts the stream or the SSL object itself. Switching TLS on would not have produced a
    // message ordering bug, it would have produced undefined behaviour.
    //
    // Two locks, because they answer two different questions:
    //   · `io`    — at most one OpenSSL call on this `SSL` at a time. Held only around the call, NEVER
    //               across a wait: a writer parked on a full socket buffer must not stop the reader
    //               from draining the other direction, which is the classic way to deadlock TLS.
    //   · `tx`    — one whole FRAME (4-byte length + payload) at a time. `send` writes two pieces, so
    //               without this two writers interleave and the peer reads one message's length
    //               followed by another message's bytes. It also keeps `SSL_write`'s retry contract:
    //               after WANT_WRITE, OpenSSL demands the retry use the same buffer, which is only
    //               true while no other thread can write in between.
    // The map is guarded separately and only for the lookup, so a slow connection cannot block the
    // accept path. A plain link gets a `Conn` too (with `ssl == nullptr`) so that `tx` applies there
    // as well: the interleaving problem is not TLS-specific, it was simply never reachable before.
    struct Conn
    {
        SSL*       ssl = nullptr;   // nullptr on a plain link
        std::mutex io;
        std::mutex tx;
        // ⚠️ A GROWING BUFFER, NOT A FIXED ONE, and the difference is 65 MB. The first version of the
        // single-write fix gave every connection a `MAX_PACKET_SIZE + 4` array — 65 540 bytes each,
        // which on a head holding a thousand players is 65 MB of send buffers for frames that are
        // typically seventy bytes. It is only needed on the TLS path (`SSL_write` takes one buffer);
        // the plain path uses `writev` and copies nothing at all.
        std::vector<uint8_t> txBuf;
    };

    static void freeConn(void* p)
    {
        Conn* c = (Conn*)p;
        if (!c) return;
        if (c->ssl) SSL_free(c->ssl);
        delete c;
    }

    void* TCPSocket::linkFor(int fd, bool create) const
    {
        std::lock_guard<std::mutex> g(m_connMtx);
        auto it = m_conn.find(fd);
        if (it != m_conn.end()) return it->second;
        if (!create) return nullptr;
        Conn* c = new Conn();
        m_conn[fd] = c;
        return c;
    }

    /// After the handshake the descriptor stops being blocking, ON PURPOSE.
    ///
    /// A blocking `SSL_read` would hold `io` for as long as the peer stays quiet — which is for ever on
    /// an idle link — and the writer sharing that connection would never get in. Non-blocking plus an
    /// explicit `poll` outside the lock gives the caller the same blocking API with none of that.
    static void setNonBlocking(int fd)
    {
        os::setNonBlocking(fd, true);
    }

    /// INSURANCE: the latency fix is the one-write framing in `send` (measured, `TCP_NODELAY` adds
    /// nothing on top of it). It stays because it is one setsockopt per connection against a 40 ms stall.
    /// See docs/history/2026-09-07-nagle-two-writes.md
    ///
    /// Right for THIS plane and wrong for a bulk one: these are small messages whose latency is the
    /// product. The UDP game plane never comes through here.
    static void setNoDelay(int fd)
    {
        int one = 1;
        os::setOpt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    }

    /// The deadline the CALLER configured, as a poll timeout.
    ///
    /// TLS descriptors are non-blocking now, so `SO_RCVTIMEO`/`SO_SNDTIMEO` no longer reach the kernel
    /// — and half this repository sets them and expects `receive` to give up after that long (the
    /// client's receive loop checks `m_running` between timeouts; without this it would never check it
    /// again). So the value is read back and honoured here instead. 0 means "no timeout" -> block.
    static int soTimeoutMs(int fd, int which)
    {
        return os::timeoutMs(fd, which);
    }

    static bool waitFd(int fd, short events, int timeoutMs)
    {
        pollfd p{};
        p.fd = fd; p.events = events;
        return os::pollFd(&p, timeoutMs) > 0;
    }

    /// A HANDSHAKE WITH A DEADLINE, for the same reason `connectWithDeadline` exists.
    ///
    /// ⚠️ TLS PUT BACK THE FREEZE THAT FUNCTION WAS WRITTEN TO REMOVE. `connect(host, port, timeoutMs)`
    /// promises to come back within `timeoutMs`; it bounded the TCP handshake and then called
    /// `SSL_connect` on a BLOCKING descriptor, which waits for a peer that may never answer. A service
    /// that accepts and then says nothing — an overloaded node, a hung arbiter, a port held by
    /// something that is not us — froze the caller for ever, and the caller is a node's tick.
    ///
    /// The listener had the worse half of it: `accept()` runs `SSL_accept` on the node's own loop, so
    /// ANY peer could connect, send nothing, and stop that node accepting anybody else. No credentials
    /// needed, one socket, no traffic. That is a denial of service reachable from the network, and the
    /// bound below is what makes it a 5-second nuisance instead.
    static int tlsHandshakeMs()
    {
        const char* v = std::getenv("DGS_TLS_HANDSHAKE_MS");
        const int ms = v ? std::atoi(v) : 0;
        return ms > 0 ? ms : 5000;
    }

    static bool tlsHandshake(SSL* ssl, int fd, bool server, int timeoutMs)
    {
        // Non-blocking BEFORE the handshake, and it stays that way afterwards — which is what the I/O
        // path wants anyway.
        setNonBlocking(fd);
        const auto deadline = std::chrono::steady_clock::now()
                            + std::chrono::milliseconds(timeoutMs > 0 ? timeoutMs : tlsHandshakeMs());
        for (;;)
        {
            const int r = server ? SSL_accept(ssl) : SSL_connect(ssl);
            if (r == 1) return true;

            const int err = SSL_get_error(ssl, r);
            short ev = 0;
            if      (err == SSL_ERROR_WANT_READ)  ev = POLLIN;
            else if (err == SSL_ERROR_WANT_WRITE) ev = POLLOUT;
            else return false;

            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) return false;
            const int left = (int)std::chrono::duration_cast<std::chrono::milliseconds>(
                                 deadline - now).count();
            if (!waitFd(fd, ev, left ? left : 1)) return false;
        }
    }

    /// Does this failed SSL call mean the CONNECTION IS OVER, as opposed to "nothing yet"?
    ///
    /// Three spellings of the same event. `close_notify` is what a polite peer sends and is the only
    /// one that looks like an orderly close; a node that is KILLED sends nothing and the socket simply
    /// ends, which OpenSSL 3 reports as `unexpected eof while reading` and OpenSSL 1 as a syscall
    /// error with an empty queue. Treating only the first as a close is what made a dead peer
    /// indistinguishable from a quiet one — the exact bug `receive` already documents for plain TCP.
    static bool tlsIsClosed(int err, unsigned long reason)
    {
        if (err == SSL_ERROR_ZERO_RETURN) return true;
#ifdef SSL_R_UNEXPECTED_EOF_WHILE_READING
        if (err == SSL_ERROR_SSL && ERR_GET_REASON(reason) == SSL_R_UNEXPECTED_EOF_WHILE_READING)
            return true;
#endif
        return err == SSL_ERROR_SYSCALL && reason == 0;
    }

    /// The connector's half of WHO it is talking to.
    ///
    /// Verifying the chain only answers "did our CA sign this?". With one certificate per node that is
    /// not enough: the zone's own certificate is signed by the same CA, so without a name check a
    /// compromised zone could answer as the head, the validator or persistence and every connector
    /// would accept it. The certificate must carry the name (or IP) the caller DIALLED in its SAN.
    /// `tools/tls/make_certs.sh` and the cert-manager `Certificate`s (k8s/tls/) issue them that way.
    static bool tlsExpectPeer(SSL* ssl, const std::string& address)
    {
        in_addr a4{};
        in6_addr a6{};
        if (inet_pton(AF_INET, address.c_str(), &a4) == 1 || inet_pton(AF_INET6, address.c_str(), &a6) == 1)
            return X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl), address.c_str()) == 1;

        SSL_set_hostflags(ssl, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
        return SSL_set_tlsext_host_name(ssl, address.c_str()) == 1 &&   // SNI, for a proxy in front
               X509_VERIFY_PARAM_set1_host(SSL_get0_param(ssl), address.c_str(), 0) == 1;
    }

    bool TCPSocket::tlsEnabled() const { return m_ctx != nullptr; }

    static const char* tlsEnvOr(const char* a, const char* b) { const char* v = tlsEnv(a); return v ? v : tlsEnv(b); }

    /// Does this socket, in this role, have what it needs for TLS?
    bool TCPSocket::tlsWanted(bool server) const
    {
        if (!m_playerFacing) return tlsConfigured();
        if (server) return tlsEnvOr("DGS_PLAYER_TLS_CERT", "DGS_TLS_CERT") && tlsEnvOr("DGS_PLAYER_TLS_KEY", "DGS_TLS_KEY");
        return tlsEnvOr("DGS_PLAYER_TLS_CA", "DGS_TLS_CA") != nullptr;
    }

    /// When were these certificate, key and CA files last changed? 0 if any cannot be read.
    /// Only compared for equality, so it mixes the times in UNSIGNED arithmetic: the file clock of
    /// libstdc++ counts from 2174, so today's times are large negative nanoseconds and adding them as
    /// signed overflowed (undefined behaviour, caught by UBSan). Unsigned wraps by definition, and
    /// multiplying before adding also tells a swapped pair of times apart.
    static long long tlsFilesStamp(const std::string (&files)[3])
    {
        unsigned long long mix = 0;
        for (const auto& f : files)
        {
            if (f.empty()) continue;   // a player-facing context uses only cert+key, or only the CA
            std::error_code ec;
            const auto when = std::filesystem::last_write_time(f, ec);
            if (ec) return 0;
            mix = mix * 1000003ULL + (unsigned long long)std::chrono::duration_cast<std::chrono::nanoseconds>(when.time_since_epoch()).count();
        }
        return mix == 0 ? 1 : (long long)mix;   // 0 means "cannot be read"; the cast is modulo 2^64 (GCC, Clang, MSVC; the rule from C++20)
    }

    /// Builds (or REBUILDS) the TLS context.
    ///
    /// ROTATION: certificates are short-lived (90 days from make_certs.sh, hours from cert-manager), so
    /// the files are re-checked on every `accept`/`connect` (three `stat`s) and a change rebuilds the
    /// context. A half-rotated pair (new cert, old key) does not load and the old context is kept.
    /// See docs/history/2026-11-29-tls-cert-rotation.md
    /// Connections already established are unaffected: a TLS session does not need the certificate
    /// after its handshake, and each `SSL` holds its own reference to the context it came from.
    bool TCPSocket::ensureContext(bool server)
    {
        // The PATHS are read from the environment once, when the context is first built, and a reload
        // re-reads THOSE files. Re-reading the environment instead would let a listener pick up a
        // different identity mid-life if anything in the process changed DGS_TLS_* — which is exactly
        // what `tls_test` does, with client and server in one process (it caught that).
        if (!m_ctx)
        {
            if (!tlsWanted(server)) return false;
            if (!m_playerFacing) {
                m_tlsFiles[0] = tlsEnv("DGS_TLS_CERT");
                m_tlsFiles[1] = tlsEnv("DGS_TLS_KEY");
                m_tlsFiles[2] = tlsEnv("DGS_TLS_CA");
            } else if (server) {   // presents its identity, asks for none
                m_tlsFiles[0] = tlsEnvOr("DGS_PLAYER_TLS_CERT", "DGS_TLS_CERT");
                m_tlsFiles[1] = tlsEnvOr("DGS_PLAYER_TLS_KEY", "DGS_TLS_KEY");
                m_tlsFiles[2].clear();
            } else {               // presents nothing, verifies the server
                m_tlsFiles[0].clear(); m_tlsFiles[1].clear();
                m_tlsFiles[2] = tlsEnvOr("DGS_PLAYER_TLS_CA", "DGS_TLS_CA");
            }
        }
        const long long stamp = tlsFilesStamp(m_tlsFiles);
        if (m_ctx && (stamp == m_ctxStamp || stamp == 0)) return true;   // unchanged, or mid-swap
        tlsInitOnce();

        SSL_CTX* ctx = SSL_CTX_new(server ? TLS_server_method() : TLS_client_method());
        if (!ctx) { tlsReport("context"); return false; }
        // TLS 1.3 ONLY. Every peer is this code (nodes and `DGS::Client`), so there is nothing older to
        // stay compatible with, and 1.2 was what let the CBC/SHA-1 suites through: `testssl.sh`
        // against a node with the 1.2 floor listed them. 1.3 has only AEAD suites and always forward
        // secrecy, so there is no cipher list to get wrong.
        SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION);

        const bool haveId = !m_tlsFiles[0].empty(), haveCa = !m_tlsFiles[2].empty();
        if ((haveId && (SSL_CTX_use_certificate_chain_file(ctx, m_tlsFiles[0].c_str()) != 1 ||
                        SSL_CTX_use_PrivateKey_file(ctx, m_tlsFiles[1].c_str(), SSL_FILETYPE_PEM) != 1 ||
                        SSL_CTX_check_private_key(ctx) != 1)) ||
            (haveCa && SSL_CTX_load_verify_locations(ctx, m_tlsFiles[2].c_str(), nullptr) != 1))
        {
            tlsReport(m_ctx ? "certificates (reload; keeping the previous ones)" : "certificates");
            SSL_CTX_free(ctx);
            return m_ctx != nullptr;
        }
        // MUTUAL. A server that encrypts but accepts any client has swapped one open door for a
        // private one; both ends present a certificate and both are checked against the same CA.
        // PLAYER-FACING listener: verifies NOBODY (a player has no certificate; it logs in at the API),
        // and that is the only context where the peer goes unverified. A player-facing connector still
        // verifies the server — encryption with an unverified server is encryption with whoever answers.
        if (m_playerFacing && server) SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, nullptr);
        else if (m_playerFacing)      SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);
        else SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, nullptr);
        if (m_ctx)
        {
            std::cout << "[TCPSocket] TLS certificates changed on disk -> reloaded" << std::endl;
            SSL_CTX_free((SSL_CTX*)m_ctx);   // live `SSL`s keep their own reference
        }
        m_ctx = ctx;
        m_ctxStamp = stamp;
        return true;
    }

    void TCPSocket::dropTls(int fd)
    {
        void* c = nullptr;
        {
            std::lock_guard<std::mutex> g(m_connMtx);
            auto it = m_conn.find(fd);
            if (it == m_conn.end()) return;
            c = it->second;
            m_conn.erase(it);
        }
        // ⚠️ The caller must not be doing I/O on this descriptor from another thread. That is not a new
        // rule introduced by the locks: `closeClient` also calls `os::closeFd(fd)`, and reading from a
        // descriptor another thread has just closed is a use-after-close with or without TLS.
        freeConn(c);
    }

    /// Is there APPLICATION data to read on this descriptor right now?
    ///
    /// THIS IS NOT THE SAME QUESTION AS `poll`. They disagree both ways:
    ///   · OpenSSL can hold DECRYPTED bytes the kernel no longer has (`poll` says "nothing");
    ///   · the kernel can have bytes that are not application data — TLS 1.3 `NewSessionTicket` after the
    ///     handshake — so `poll` says "readable" and a blocking read waits for bytes that never come.
    /// See docs/history/2026-09-04-tls-poll-vs-pending.md
    /// So this asks OpenSSL, which is the only layer that knows: buffered plaintext, or a non-blocking
    /// peek that processes tickets and reports only real data.
    bool TCPSocket::pending(int fd) const
    {
        Conn* c = (Conn*)linkFor(fd, /*create*/ false);
        if (!c || !c->ssl) return false;

        std::lock_guard<std::mutex> g(c->io);
        if (SSL_pending(c->ssl) > 0) return true;
        // The descriptor is already non-blocking (set right after the handshake), so the peek returns
        // immediately; toggling O_NONBLOCK here would race other threads on the same descriptor.
        char probe = 0;
        const int k = SSL_peek(c->ssl, &probe, 1);
        if (k > 0) return true;

        // A CLOSED CONNECTION IS ALSO SOMETHING TO READ: the readiness gates ask `poll(fd) && pending(fd)`,
        // and if this said "no data" on EOF the caller would never call `receive` and never get its 0.
        // The question this answers is "will a read make progress", and the end of the connection is
        // progress: the caller reads, gets 0, and tears the link down.
        const int err = SSL_get_error(c->ssl, k);
        return tlsIsClosed(err, (err == SSL_ERROR_SSL || err == SSL_ERROR_SYSCALL) ? ERR_peek_error() : 0);
    }

    TCPSocket::TCPSocket()
    {
        os::netStart();
        socketFD = (int)socket(AF_FAMILY, SOCK_STREAM, 0);
        if (socketFD < 0) std::cerr << "Failed to create the socket" << std::endl;
    }

    TCPSocket::TCPSocket(TCPSocket&& other) noexcept : socketFD(other.socketFD)
    {
        other.socketFD = -1;
        m_ctx = other.m_ctx; other.m_ctx = nullptr; m_ctxStamp = other.m_ctxStamp;
        for (int i = 0; i < 3; ++i) m_tlsFiles[i] = std::move(other.m_tlsFiles[i]);
        m_playerFacing = other.m_playerFacing;
        // The mutexes are NOT moved (they cannot be): the moved-to object gets fresh ones. A move is
        // only ever done on a socket nobody else is using — `zone_node` reassigns its head link while
        // reconnecting — so there is nothing to hand over.
        m_conn = std::move(other.m_conn); other.m_conn.clear();
    }

    TCPSocket& TCPSocket::operator=(TCPSocket&& other) noexcept
    {
        if (this != &other)
        {
            for (auto& kv : m_conn) freeConn(kv.second);
            m_conn.clear();
            if (m_ctx) SSL_CTX_free((SSL_CTX*)m_ctx);
            if (socketFD >= 0) os::closeFd(socketFD);
            socketFD = other.socketFD;
            other.socketFD = -1;
            m_ctx = other.m_ctx; other.m_ctx = nullptr; m_ctxStamp = other.m_ctxStamp;
        for (int i = 0; i < 3; ++i) m_tlsFiles[i] = std::move(other.m_tlsFiles[i]);
            m_playerFacing = other.m_playerFacing;
            m_conn = std::move(other.m_conn); other.m_conn.clear();
        }
        return *this;
    }

    TCPSocket::~TCPSocket()
    {
        for (auto& kv : m_conn) freeConn(kv.second);
        m_conn.clear();
        if (m_ctx) SSL_CTX_free((SSL_CTX*)m_ctx);
        if (socketFD >= 0) os::closeFd(socketFD);
    }

    bool TCPSocket::listen(int port)
    {
        int opt = 1;
        if (os::setOpt(socketFD, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0) std::perror("setsockopt SO_REUSEADDR failed");

        os::tuneListen(socketFD, AF_FAMILY);
        SocketAddrType addr = newAddress(port);

        if (::bind(socketFD, (struct sockaddr*)&addr, sizeof(addr)) < 0)
        {
            perror("bind failed");
            return false;
        }

        // A generous backlog: a connection storm is not an attack, it is a restart.
        // See docs/history/2026-09-07-listen-backlog-10.md
        if (::listen(socketFD, 512) < 0)
        {
            perror("listen failed");
            return false;
        }

        if (tlsWanted(/*server*/ true) && !ensureContext(/*server*/ true))
        {
            std::cerr << "[TCPSocket] TLS is configured but the certificates could not be loaded"
                      << std::endl;
            return false;
        }

        return true;
    }

    int TCPSocket::accept()
    {
        SocketAddrType clientAddr;
        socklen_t addrLen = sizeof(clientAddr);

        int clientFD = (int)::accept(socketFD, (struct sockaddr*)&clientAddr, &addrLen);
        if (clientFD < 0) { std::perror("[TCPSocket] accept failed"); return clientFD; }
        setNoDelay(clientFD);

        if (m_ctx)
        {
            ensureContext(/*server*/ true);   // picks up a rotated certificate (see ensureContext)
            SSL* ssl = SSL_new((SSL_CTX*)m_ctx);
            if (!ssl || SSL_set_fd(ssl, clientFD) != 1 ||
                !tlsHandshake(ssl, clientFD, /*server*/ true, 0))
            {
                // A peer without a certificate this CA signed is not a peer. Closed here rather than
                // handed to the node, which would otherwise read an empty stream and call it a hangup.
                tlsReport("handshake (accept)");
                if (ssl) SSL_free(ssl);
                os::closeFd(clientFD);
                return -1;
            }
            Conn* c = (Conn*)linkFor(clientFD, /*create*/ true);
            // A descriptor NUMBER can come back: if this one was closed without `closeClient` the
            // system reuses it, and the entry left behind would hold a dead `SSL`.
            if (c->ssl) SSL_free(c->ssl);
            c->ssl = ssl;
        }
        return clientFD;
    }

    int TCPSocket::acceptRaw()
    {
        SocketAddrType clientAddr;
        socklen_t addrLen = sizeof(clientAddr);
        const int fd = (int)::accept(socketFD, (struct sockaddr*)&clientAddr, &addrLen);
        if (fd >= 0) setNoDelay(fd);
        return fd;
    }

    bool TCPSocket::handshakeAccepted(int fd, int timeoutMs)
    {
        SSL* ssl = nullptr;
        {
            // Several handshake workers run at once, and `ensureContext` may REBUILD the context on a
            // certificate rotation: building it and taking an `SSL` from it are one critical section.
            std::lock_guard<std::mutex> g(m_ctxMtx);
            if (!m_ctx) return true;                 // plain TCP: nothing to negotiate
            ensureContext(/*server*/ true);
            ssl = SSL_new((SSL_CTX*)m_ctx);          // holds its own reference to the context
        }
        if (!ssl || SSL_set_fd(ssl, fd) != 1)
        {
            if (ssl) SSL_free(ssl);
            return false;
        }
        // The handshake runs OUTSIDE the lock, bounded: a silent peer costs this worker the deadline.
        if (!tlsHandshake(ssl, fd, /*server*/ true, timeoutMs > 0 ? timeoutMs : 2000))
        {
            tlsReport("handshake (player accept)");
            SSL_free(ssl);
            return false;
        }
        Conn* c = (Conn*)linkFor(fd, /*create*/ true);
        if (c->ssl) SSL_free(c->ssl);
        c->ssl = ssl;
        return true;
    }

    void* TCPSocket::releaseConn(int fd)
    {
        std::lock_guard<std::mutex> g(m_connMtx);
        auto it = m_conn.find(fd);
        if (it == m_conn.end()) return nullptr;
        void* c = it->second;
        m_conn.erase(it);
        return c;
    }

    void TCPSocket::adoptConn(int fd, void* conn)
    {
        if (!conn) return;
        void* old = nullptr;
        {
            std::lock_guard<std::mutex> g(m_connMtx);
            auto& slot = m_conn[fd];
            old = slot;
            slot = conn;
        }
        if (old && old != conn) freeConn(old);   // a stale entry for a reused descriptor number
    }

    /// A bounded `::connect`. Returns 0 on success, -1 on failure or deadline expiry.
    ///
    /// The socket is made NON-BLOCKING only for the duration of the handshake and restored on the way
    /// out: every other call site expects a blocking descriptor driven by SO_RCVTIMEO, and handing one
    /// back in a different mode would turn every `receive` into a silent EAGAIN.
    static int connectWithDeadline(int fd, const sockaddr* sa, socklen_t slen, int timeoutMs)
    {
        if (timeoutMs <= 0) return ::connect(fd, sa, slen) == 0 ? 0 : -1;

        if (!os::setNonBlocking(fd, true))
            return ::connect(fd, sa, slen) == 0 ? 0 : -1;   // without it no deadline is possible

        int result = -1;
        if (::connect(fd, sa, slen) == 0)
            result = 0;                                      // loopback usually connects immediately
        else if (os::connecting(os::lastError()))
        {
            pollfd pfd{};
            pfd.fd = fd; pfd.events = POLLOUT;
            if (os::pollFd(&pfd, timeoutMs) > 0)
            {
                // POLLOUT only says the attempt FINISHED, not that it succeeded: the real error is in
                // SO_ERROR.
                int err = 0; socklen_t elen = sizeof(err);
                if (os::getOpt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) == 0 && err == 0)
                    result = 0;
            }
        }

        os::setNonBlocking(fd, false);   // always blocking on the way in: the socket has just been made
        return result;
    }

    // ── NAME RESOLUTION WITH A DEADLINE ────────────────────────────────────────────────────────────
    //
    // `connect(host, port, timeoutMs)` bounds the WHOLE call, name resolution included: the lookup runs
    // on its own thread and fills a cache, and the caller waits at most what is LEFT of its deadline. A
    // slow name fails THIS attempt in time (callers retry with backoff) and the lookup keeps going, so the
    // next attempt finds it resolved. Numeric addresses never touch the resolver. `timeoutMs <= 0` (an
    // unbounded caller) blocks. See docs/history/2026-11-29-dns-in-zone-tick.md
    namespace
    {
        struct ResolvedAddr
        {
            int family = 0, socktype = 0, protocol = 0;
            sockaddr_storage addr{};
            socklen_t len = 0;
        };
        struct ResolveEntry
        {
            std::mutex mtx;
            std::condition_variable cv;
            bool pending = false;
            int  rc = 0;
            std::vector<ResolvedAddr> addrs;
            std::chrono::steady_clock::time_point expires{};
        };
        // Leaked on purpose: a lookup thread that is still running at exit must not touch a destroyed
        // static (detached threads outlive static destruction).
        std::mutex& resolveMapMtx() { static auto* m = new std::mutex; return *m; }
        std::map<std::string, std::shared_ptr<ResolveEntry>>& resolveMap()
        {
            static auto* m = new std::map<std::string, std::shared_ptr<ResolveEntry>>;
            return *m;
        }

        std::vector<ResolvedAddr> copyAddrs(addrinfo* res)
        {
            std::vector<ResolvedAddr> out;
            for (addrinfo* a = res; a; a = a->ai_next)
            {
                if (a->ai_addrlen > sizeof(sockaddr_storage)) continue;
                ResolvedAddr r;
                r.family = a->ai_family; r.socktype = a->ai_socktype; r.protocol = a->ai_protocol;
                std::memcpy(&r.addr, a->ai_addr, a->ai_addrlen);
                r.len = (socklen_t)a->ai_addrlen;
                out.push_back(r);
            }
            return out;
        }

        /// @return 0 and `out` filled, or a gai error code (EAI_AGAIN when the deadline ran out first).
        int resolveWithDeadline(const std::string& host, int port, int timeoutMs, std::vector<ResolvedAddr>& out)
        {
            addrinfo hints{}, *res = nullptr;
            hints.ai_family   = AF_UNSPEC;
            hints.ai_socktype = SOCK_STREAM;
            const std::string service = std::to_string(port);

            // A literal address: no resolver involved, nothing to wait for.
            hints.ai_flags = AI_NUMERICHOST | AI_NUMERICSERV;
            if (getaddrinfo(host.c_str(), service.c_str(), &hints, &res) == 0 && res)
            {
                out = copyAddrs(res);
                freeaddrinfo(res);
                return out.empty() ? EAI_NONAME : 0;
            }
            hints.ai_flags = 0;

            if (timeoutMs <= 0)   // unbounded caller: the old blocking path
            {
                const int rc = getaddrinfo(host.c_str(), service.c_str(), &hints, &res);
                if (rc != 0 || !res) return rc ? rc : EAI_NONAME;
                out = copyAddrs(res);
                freeaddrinfo(res);
                return out.empty() ? EAI_NONAME : 0;
            }

            const std::string key = host + ":" + service;
            std::shared_ptr<ResolveEntry> e;
            {
                std::lock_guard<std::mutex> g(resolveMapMtx());
                auto& slot = resolveMap()[key];
                if (!slot) slot = std::make_shared<ResolveEntry>();
                e = slot;
            }
            std::unique_lock<std::mutex> lk(e->mtx);
            const auto now = std::chrono::steady_clock::now();
            if (!e->pending && now >= e->expires)
            {
                // Start (or restart, after expiry) the lookup on its own thread.
                e->pending = true;
                std::thread([e, host, service] {
                    addrinfo h{}, *r = nullptr;
                    h.ai_family = AF_UNSPEC; h.ai_socktype = SOCK_STREAM;
                    const int rc = getaddrinfo(host.c_str(), service.c_str(), &h, &r);
                    std::vector<ResolvedAddr> v;
                    if (rc == 0 && r) { v = copyAddrs(r); freeaddrinfo(r); }
                    std::lock_guard<std::mutex> g(e->mtx);
                    e->rc = (rc == 0 && v.empty()) ? EAI_NONAME : rc;
                    e->addrs = std::move(v);
                    e->pending = false;
                    // Good answers live 30 s (a rescheduled pod gets a new IP); failures 5 s, so a name
                    // that appears later (a node starting) is picked up soon without hammering DNS.
                    e->expires = std::chrono::steady_clock::now() +
                                 std::chrono::seconds(e->rc == 0 ? 30 : 5);
                    e->cv.notify_all();
                }).detach();
            }
            if (e->pending)
                e->cv.wait_for(lk, std::chrono::milliseconds(timeoutMs), [&] { return !e->pending; });
            if (e->pending) return EAI_AGAIN;   // still resolving: this attempt fails IN TIME
            if (e->rc != 0) return e->rc;
            out = e->addrs;
            return 0;
        }

        // The same cache for a datagram's destination (namedDest): only the addresses are wanted.
        int resolveCached(const std::string& host, int timeoutMs, std::vector<sockaddr_storage>& out)
        {
            std::vector<ResolvedAddr> v;
            const int rc = resolveWithDeadline(host, 0, timeoutMs, v);
            out.clear();
            for (const ResolvedAddr& a : v) out.push_back(a.addr);
            return rc;
        }
    }

    bool TCPSocket::connect(const std::string& address, int port, int timeoutMs)
    {
        // ⚠️ AF_UNSPEC, NOT `AF_FAMILY`. With `HARUKA_IPV6` — which is ON by default — this asked for
        // AF_INET6, and `getaddrinfo("127.0.0.1", ..., AF_INET6)` **fails**: an IPv4 literal has no
        // IPv6 representation. Which means the default build COULD NOT CONNECT TO ANY IPv4 ADDRESS —
        // not the loopback, not a node's IP. The server side never suffered it: an AF_INET6 socket
        // bound to `in6addr_any` accepts IPv4 as v4-mapped, so the failure was client-only and
        // invisible from outside.
        //
        // Resolved without pinning a family, trying each candidate by creating the socket with THAT
        // candidate's family. The constructor's socket has a fixed family, so it cannot serve both.
        const auto t0 = std::chrono::steady_clock::now();

        // A HOST SPEC WITH FALLBACKS (host.h): "login.florem.net,192.168.0.22". Each candidate is a whole
        // connect of its own, TLS name check included: the certificate must carry the name or the IP
        // that was actually dialled, so the fallback is as safe as the first choice. They share the
        // caller's deadline, but the last one always gets at least a second of its own.
        if (address.find(',') != std::string::npos)
        {
            const std::vector<std::string> cands = hostCandidates(address);
            for (size_t i = 0; i < cands.size(); ++i)
            {
                int budget = timeoutMs;
                if (timeoutMs > 0)
                {
                    const int spent = (int)std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0).count();
                    const int left = std::max(0, timeoutMs - spent);
                    budget = (i + 1 == cands.size()) ? std::max(1000, left)
                                                     : std::max(1, left / (int)(cands.size() - i));
                }
                if (connect(cands[i], port, budget))
                {
                    if (i > 0) std::cerr << "[TCPSocket] " << cands[0] << " no contesto: conectado por el respaldo "
                                         << cands[i] << ":" << port << std::endl;
                    return true;
                }
            }
            return false;
        }

        // What is left of the caller's deadline: resolution, TCP connect and TLS share ONE budget.
        auto remaining = [&]() -> int {
            if (timeoutMs <= 0) return timeoutMs;
            const int spent = (int)std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count();
            return std::max(1, timeoutMs - spent);
        };

        std::vector<ResolvedAddr> addrs;
        const int rc = resolveWithDeadline(address, port, timeoutMs, addrs);
        if (rc != 0)
        {
            std::cerr << "[TCPSocket] Could not resolve: " << address << " ("
                      << (rc == EAI_AGAIN ? "still resolving after the deadline; retry later" : gai_strerror(rc))
                      << ")" << std::endl;
            return false;
        }

        bool ok = false;
        for (const ResolvedAddr& ra : addrs)
        {
            if (ok) break;
            const ResolvedAddr* a = &ra;
            const int fd = (int)::socket(a->family, a->socktype, a->protocol);
            if (fd < 0) continue;
            if (connectWithDeadline(fd, (const sockaddr*)&a->addr, a->len, remaining()) == 0)
            {
                // `socketFD != fd` is not paranoia: if the object was carrying an already-closed
                // descriptor, the system may have reassigned THAT VERY NUMBER to the freshly created
                // socket, and closing it here would leave a "successful" connection on a dead fd.
                // `dropTls` goes with the `close`: the per-connection state is keyed by descriptor, and
                // leaving the old one behind both leaks it and hands a REUSED number a stale entry.
                if (socketFD >= 0 && socketFD != fd) { dropTls(socketFD); os::closeFd(socketFD); }
                socketFD = fd;
                setNoDelay(fd);
                ok = true;

                if (tlsWanted(/*server*/ false))
                {
                    if (!ensureContext(/*server*/ false)) { ok = false; }
                    else
                    {
                        SSL* ssl = SSL_new((SSL_CTX*)m_ctx);
                        // The caller's deadline covers the WHOLE connect, TLS included: it asked for a
                        // bounded call, not for a bounded first half of one.
                        if (!ssl || SSL_set_fd(ssl, fd) != 1 || !tlsExpectPeer(ssl, address) ||
                            !tlsHandshake(ssl, fd, /*server*/ false, remaining()))
                        {
                            tlsReport("handshake (connect)");
                            if (ssl) SSL_free(ssl);
                            ok = false;
                        }
                        else
                        {
                            Conn* c = (Conn*)linkFor(fd, /*create*/ true);
                            if (c->ssl) SSL_free(c->ssl);
                            c->ssl = ssl;
                        }
                    }
                    if (!ok) { os::closeFd(fd); socketFD = -1; }
                }
            }
            else os::closeFd(fd);
        }
        if (!ok) std::cerr << "[TCPSocket] connect failed to " << address << ":" << port << std::endl;
        return ok;
    }

    // Writes exactly `n` bytes, through TLS when this descriptor has it. `SSL_write` can return a
    // short count for the same reasons `send` can, so it loops.
    //
    // ⚠️ THE LOCK IS TAKEN AROUND THE CALL AND NOT AROUND THE WAIT. Holding `io` while parked in
    // `poll` would mean a writer blocked on a full send buffer stops the reader on the other thread —
    // and the peer, which is waiting for us to read before it reads, would never drain it. That is a
    // deadlock built out of two correct-looking locks, so the wait happens with the lock released.
    static bool writeAll(Conn* c, int fd, const void* buf, size_t n)
    {
        SSL* const ssl = c ? c->ssl : nullptr;
        const uint8_t* p = (const uint8_t*)buf;
        size_t done = 0;
        const int tmo = ssl ? soTimeoutMs(fd, SO_SNDTIMEO) : -1;

        while (done < n)
        {
            if (!ssl)
            {
                const ssize_t w = os::sendFd(fd, p + done, n - done);
                if (w <= 0) return false;
                done += (size_t)w;
                continue;
            }

            int w = 0, err = 0;
            {
                std::lock_guard<std::mutex> g(c->io);
                w = SSL_write(ssl, p + done, (int)(n - done));
                if (w <= 0) err = SSL_get_error(ssl, w);   // must be read before another thread's call
            }
            if (w > 0) { done += (size_t)w; continue; }

            // WANT_READ on a write is not a contradiction: TLS 1.3 can need to process a post-handshake
            // message before it can send. Both retries re-issue `SSL_write` with the SAME pointer and
            // length, which is what OpenSSL requires — and what `tx` in `send()` guarantees stays true.
            if (err == SSL_ERROR_WANT_WRITE) { if (!waitFd(fd, POLLOUT, tmo)) return false; continue; }
            if (err == SSL_ERROR_WANT_READ)  { if (!waitFd(fd, POLLIN,  tmo)) return false; continue; }
            return false;
        }
        return true;
    }

    /// Writes both pieces of a frame as ONE segment, and keeps writing until they are gone.
    ///
    /// A partial `writev` is rare on a blocking socket but not impossible (a signal, a full buffer),
    /// and getting the resume wrong would put the length prefix on the wire twice — a desynchronised
    /// stream, which is the failure `receive` carries its longest comment about. So the leftover is
    /// advanced across the vectors rather than assumed away.
    static bool writevAll(int fd, os::IoVec* iov, int n)
    {
        while (n > 0)
        {
            const ssize_t w = os::writeV(fd, iov, n);
            if (w <= 0) return false;

            size_t left = (size_t)w;
            while (n > 0 && left >= os::ioLen(iov[0]))
            {
                left -= os::ioLen(iov[0]);
                ++iov; --n;
            }
            if (n > 0 && left > 0)
            {
                os::ioSkip(iov[0], left);
            }
        }
        return true;
    }

    bool TCPSocket::send(int fd, const uint8_t* data, size_t size)
    {
        if (fd < 0) return false;
        Conn* c = (Conn*)linkFor(fd, /*create*/ true);

        // One whole frame at a time. Without this two threads sending on the same descriptor produce a
        // length prefix followed by somebody else's payload — a stream the peer cannot resynchronise,
        // which is exactly the failure `receive()` further down was fixed for.
        std::lock_guard<std::mutex> frame(c->tx);

        const uint32_t len = htonl((uint32_t)size);

        // ONE WRITE PER FRAME, never prefix-then-payload: two small writes are the write-write-read pattern
        // Nagle + delayed ACK punish with ~40 ms per direction. `writev` on the plain path (copies nothing),
        // one assembled buffer under TLS (`SSL_write` takes one pointer).
        // See docs/history/2026-09-07-nagle-two-writes.md
        if (!c->ssl)
        {
            os::IoVec iov[2] = { os::ioVec(&len, 4), os::ioVec(data, size) };
            return writevAll(fd, iov, size ? 2 : 1);
        }

        c->txBuf.resize(4 + size);
        std::memcpy(c->txBuf.data(), &len, 4);
        if (size) std::memcpy(c->txBuf.data() + 4, data, size);
        return writeAll(c, fd, c->txBuf.data(), c->txBuf.size());
    }

    static ssize_t recvAll(Conn* c, int fd, void* buf, size_t n)
    {
        SSL* const ssl = c ? c->ssl : nullptr;
        size_t got = 0;
        const int tmo = ssl ? soTimeoutMs(fd, SO_RCVTIMEO) : -1;

        while (got < n)
        {
            if (!ssl)
            {
                const ssize_t r = os::recvFd(fd, static_cast<char*>(buf) + got, n - got);
                if (r <= 0) return r;
                got += (size_t)r;
                continue;
            }

            int k = 0, err = 0;
            unsigned long reason = 0;
            {
                std::lock_guard<std::mutex> g(c->io);
                k = SSL_read(ssl, static_cast<char*>(buf) + got, (int)(n - got));
                if (k <= 0)
                {
                    err = SSL_get_error(ssl, k);
                    if (err == SSL_ERROR_SSL || err == SSL_ERROR_SYSCALL) reason = ERR_peek_error();
                }
            }
            if (k > 0) { got += (size_t)k; continue; }

            // Nothing decrypted yet: wait on the descriptor, NOT holding the lock, so the writer on the
            // other thread can keep working while this side is idle. `tmo` reproduces the SO_RCVTIMEO
            // the caller set, which a non-blocking descriptor no longer honours by itself.
            if (err == SSL_ERROR_WANT_READ)  { if (!waitFd(fd, POLLIN,  tmo)) return -1; continue; }
            if (err == SSL_ERROR_WANT_WRITE) { if (!waitFd(fd, POLLOUT, tmo)) return -1; continue; }

            // A clean TLS shutdown is an orderly close, like recv() returning 0; anything else is an error.
            //
            // A PEER THAT SIMPLY DIES COUNTS AS A CLOSE too (see `tlsIsClosed`): `zone_node` keys its
            // head-reconnect on `bytes == 0`, and TLS must keep that property of the plain path.
            return tlsIsClosed(err, reason) ? 0 : -1;
        }
        return (ssize_t)got;
    }

    int TCPSocket::receiveSome(int fd, uint8_t* buffer, size_t size)
    {
        Conn* c = (Conn*)linkFor(fd, /*create*/ false);
        SSL* const ssl = c ? c->ssl : nullptr;
        if (!ssl)
        {
            const ssize_t r = os::recvNow(fd, buffer, size);
            if (r > 0) return (int)r;
            if (r == 0) return 0;
            return os::wouldBlock(os::lastError()) ? -1 : 0;
        }
        // The descriptor is non-blocking after the handshake, so SSL_read returns at once.
        std::lock_guard<std::mutex> g(c->io);
        const int k = SSL_read(ssl, buffer, (int)size);
        if (k > 0) return k;
        const int err = SSL_get_error(ssl, k);
        if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) return -1;
        // Anything else — an orderly close, a peer that died, a broken record — ends the connection:
        // after a TLS error the record layer cannot be trusted to carry the next frame.
        ERR_clear_error();
        return 0;
    }

    int TCPSocket::receive(int fd, uint8_t* buffer, size_t size)
    {
        Conn* c = (Conn*)linkFor(fd, /*create*/ false);

        uint32_t netLen;
        // 0 means ORDERLY CLOSE, -1 means "nothing yet, or an error". Collapsing both into -1 (which is
        // what this did) makes a dead peer indistinguishable from a quiet one — and `zone_node` keys its
        // head-reconnect on `bytes == 0`, a value this function could never return. That branch was
        // unreachable: a head that hung up was only ever noticed later, via a failed `send`.
        const ssize_t head = recvAll(c, fd, &netLen, 4);
        if (head == 0) return 0;
        if (head != 4) return -1;
        uint32_t len = ntohl(netLen);

        // A LENGTH THAT DOES NOT FIT FINISHES THE CONNECTION: returning -1 without consuming the payload
        // would make the next call read a length from the middle of it (desync for ever, garbage presented as
        // packets). It is reported as a close so the caller tears down and reconnects.
        // See docs/history/2026-09-04-oversized-length-desync.md
        if (len == 0 || len > DGS::MAX_PACKET_SIZE)
        {
            std::cerr << "[TCPSocket] corrupt frame length " << len
                      << " -> dropping the connection" << std::endl;
            return 0;
        }

        // Too big for THIS caller's buffer, but a legal message: consume it so the stream stays in
        // step, and report the loss of that one message rather than of everything after it.
        if (len > size)
        {
            uint8_t sink[4096];
            uint32_t left = len;
            while (left > 0)
            {
                const size_t chunk = left < sizeof(sink) ? (size_t)left : sizeof(sink);
                const ssize_t r = recvAll(c, fd, sink, chunk);
                if (r <= 0) return (int)r;
                left -= (uint32_t)chunk;
            }
            std::cerr << "[TCPSocket] message of " << len << " B does not fit a " << size
                      << " B buffer -> discarded, stream kept in sync" << std::endl;
            return -1;
        }

        ssize_t r = recvAll(c, fd, buffer, len);

        // ⚠️ A DETECTOR, not a fix. Each message is written as two `SSL_write` calls (prefix, payload)
        // and read back at exactly those sizes, so every TLS record is consumed whole and OpenSSL
        // should never be left holding decrypted bytes. If that assumption is ever wrong, `epoll` on
        // the raw descriptor would stop reporting a peer that HAS sent something and the port would go
        // quiet under load — the hardest kind of TLS bug to see. So it says so, once, instead of
        // silently becoming true. (`pending()` is the same question asked by the readiness gates.)
        if (c && c->ssl)
        {
            std::lock_guard<std::mutex> g(c->io);
            const int left = SSL_pending(c->ssl);
            static std::atomic<bool> said{false};
            if (left > 0 && !said.exchange(true))
                std::cerr << "[TCPSocket] TLS left " << left
                          << " bytes buffered after a complete message: readiness gates that only "
                             "poll the descriptor can now miss data" << std::endl;
        }
        return (int)r;
    }

    void TCPSocket::closeClient(int fd)
    {
        dropTls(fd);
        os::closeFd(fd);
    }
};