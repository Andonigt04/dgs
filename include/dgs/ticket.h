#ifndef DGS_TICKET_H
#define DGS_TICKET_H
// ─────────────────────────────────────────────────────────────────────────────────────────────────
// PLAYER TICKETS — who a player IS, on the TCP player ports.
//
// The UDP plane already knows: each datagram is sealed with the player's session key and carries its
// session id (== the player's uuid), so the zone binds every uplink to it (zone_node "WHO IS TALKING").
// The TCP player ports (social chat) had nothing of the kind: a ChatMessage carries a uuid the client
// writes, so anybody could chat as anybody.
//
// The login (login_node) issues a TICKET with the session: "uuid.expiresMs.mac", the mac being
// HMAC-SHA256 over "uuid.expiresMs" with a key derived from the cluster secret. A node that holds the
// secret verifies it with no round trip to the login; a client cannot forge one or stretch its expiry.
// The client presents it first thing on a player port (PKT_PLAYER_AUTH); the node binds that
// connection to the uuid and refuses anything that claims another.
// ─────────────────────────────────────────────────────────────────────────────────────────────────
#include "include/dgs/packet.h"
#include "include/dgs/types.h"

#include <openssl/crypto.h>
#include <openssl/hmac.h>
#include <openssl/sha.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

namespace DGS
{
    static constexpr uint64_t TICKET_TTL_MS = 12ull * 3600 * 1000;   // a play session, not forever

    /// The ticket key: HMAC(SHA256(DGS_CLUSTER_SECRET), "dgs-player-ticket-v1"). false = no secret.
    inline bool ticketKey(uint8_t out[32])
    {
        const char* secret = std::getenv("DGS_CLUSTER_SECRET");
        if (!secret || !*secret) return false;
        uint8_t sk[32];
        SHA256((const unsigned char*)secret, std::strlen(secret), sk);
        static const char label[] = "dgs-player-ticket-v1";
        unsigned int len = 0;
        HMAC(EVP_sha256(), sk, 32, (const unsigned char*)label, sizeof(label) - 1, out, &len);
        return len == 32;
    }

    inline std::string ticketMac(const std::string& body)
    {
        uint8_t key[32], mac[32];
        if (!ticketKey(key)) return "";
        unsigned int len = 0;
        HMAC(EVP_sha256(), key, 32, (const unsigned char*)body.data(), body.size(), mac, &len);
        static const char* hex = "0123456789abcdef";
        std::string s;
        for (unsigned i = 0; i < len; ++i) { s += hex[mac[i] >> 4]; s += hex[mac[i] & 0xF]; }
        return s;
    }

    /// "uuid.expiresMs.mac", or "" when there is no cluster secret to sign with.
    inline std::string makeTicket(uint32_t uuid, uint64_t expiresMs)
    {
        const std::string body = std::to_string(uuid) + "." + std::to_string(expiresMs);
        const std::string mac = ticketMac(body);
        return mac.empty() ? "" : body + "." + mac;
    }

    /// Checks signature AND expiry. Constant-time compare of the mac.
    inline bool verifyTicket(const std::string& t, uint64_t nowMs, uint32_t& uuid)
    {
        if (t.size() > 128) return false;
        const size_t a = t.find('.'), b = (a == std::string::npos) ? a : t.find('.', a + 1);
        if (a == std::string::npos || b == std::string::npos) return false;
        const std::string body = t.substr(0, b), mac = t.substr(b + 1);
        const std::string want = ticketMac(body);
        if (want.empty() || mac.size() != want.size() || CRYPTO_memcmp(mac.data(), want.data(), mac.size()) != 0)
            return false;
        char* end = nullptr;
        const unsigned long u = std::strtoul(t.c_str(), &end, 10);
        if (end != t.c_str() + a || u == 0 || u > 0xFFFFFFFFul) return false;
        const unsigned long long exp = std::strtoull(t.c_str() + a + 1, &end, 10);
        if (end != t.c_str() + b || exp < nowMs) return false;
        uuid = (uint32_t)u;
        return true;
    }

    /// Bytes a game may keep per player (Client::setProfile).
    static constexpr size_t MAX_PLAYER_PROFILE = 512;

    /// PKT_PLAYER_AUTH: the ticket, first thing on a player port, and the player's profile: optional bytes
    /// that belong to the game (a client with nothing to say, or an older one, sends only the ticket).
    inline void packPlayerAuth(Packet& p, const std::string& ticket, const std::string& profile = "")
    {
        p.clear(); p.write<PacketType>(PKT_PLAYER_AUTH); p.writeString(ticket.substr(0, 128));
        if (!profile.empty() && profile.size() <= MAX_PLAYER_PROFILE) p.writeString(profile);
    }
    inline bool unpackPlayerAuth(Packet p, std::string& ticket, std::string* profile = nullptr)
    {
        if (p.getType() != PKT_PLAYER_AUTH) return false;
        try { p.unpackPacketType(); ticket = p.readString(); } catch (const std::exception&) { return false; }
        if (profile)
        {
            try { *profile = p.readString(); } catch (const std::exception&) { profile->clear(); }
            if (profile->size() > MAX_PLAYER_PROFILE) profile->clear();
        }
        return ticket.size() <= 128;
    }
}

#endif // DGS_TICKET_H
