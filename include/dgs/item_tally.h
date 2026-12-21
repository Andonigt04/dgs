#ifndef DGS_ITEM_TALLY_H
#define DGS_ITEM_TALLY_H
// ─────────────────────────────────────────────────────────────────────────────────────────────────
// WHAT THE WORLD OBTAINS, in total: how many of each thing all the players together have got. Never who:
// nothing here or in the database says which player it was.
//
// Harvesting and crafting happen in the player's own game, so the zone cannot check the amount; it can refuse
// the absurd, count each message once (the game repeats it until it is answered) and add it up. Good for a
// chart, NOT for deciding what somebody owns.
//
// Payload of ACTION_OBTAIN: uint32 number of the message (other than the last one of that player), uint16 how
// many, and the game's name for the thing.
// ─────────────────────────────────────────────────────────────────────────────────────────────────
#include <cstdint>
#include <cstring>
#include <map>
#include <string>

namespace DGS
{
    class ItemTally
    {
    public:
        static constexpr uint16_t MOST_AT_ONCE = 1000;
        static constexpr size_t   MAX_KIND     = 48;
        static constexpr uint64_t EVERY_MS     = 250;     // per player
        static constexpr size_t   MOST_KINDS   = 20000;   // waiting here for the database

        /// @return true if the player can forget this message: counted now, or already before.
        bool add(uint32_t player, const uint8_t* data, size_t size, uint64_t nowMs)
        {
            if (size < 7 || size > 6 + MAX_KIND) return false;
            uint32_t number; uint16_t n;
            std::memcpy(&number, data, 4); std::memcpy(&n, data + 4, 2);
            const std::string kind((const char*)data + 6, size - 6);
            if (!n || n > MOST_AT_ONCE || !isName(kind)) return false;
            auto seen = m_last.find(player);
            if (seen != m_last.end() && seen->second.number == number) return true;
            if (seen != m_last.end() && nowMs < seen->second.atMs + EVERY_MS) return false;
            if (m_waiting.size() >= MOST_KINDS && !m_waiting.count(kind)) return false;
            m_last[player] = { number, nowMs };
            m_waiting[kind] += n;
            return true;
        }

        /// Hands everything to `send(kind, n) -> bool`; on the first refusal the rest waits.
        template <class Send>
        bool flush(uint64_t nowMs, Send&& send)
        {
            for (auto it = m_waiting.begin(); it != m_waiting.end(); it = m_waiting.erase(it))
                if (!send(it->first, it->second)) return false;
            for (auto it = m_last.begin(); it != m_last.end();)
                if (nowMs > it->second.atMs + 600000) it = m_last.erase(it); else ++it;
            return true;
        }

        static bool isName(const std::string& s)
        {
            if (s.empty() || s.size() > MAX_KIND) return false;
            for (char c : s) if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) return false;
            return true;
        }

    private:
        struct Last { uint32_t number; uint64_t atMs; };
        std::map<uint32_t, Last>        m_last;
        std::map<std::string, uint64_t> m_waiting;
    };
}
#endif // DGS_ITEM_TALLY_H
