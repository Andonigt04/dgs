#pragma once
/**
 * @file log_entity.h
 * @brief AN APPEND-ONLY LOG AS WORLD OBJECTS: many small facts about one place (dug ground, footprints, marks) that would
 *        be thousands of entities one by one.
 *
 * A client asks ACTION_APPEND with ONE record; the rules module judges it; the zone adds it to the object that holds the
 * log for that `key` in that chunk, and opens the next `segment` when it is full. The zone never reads the key or the
 * records. Being ordinary world objects, logs persist, restore and cross zones with no code of their own. They are NOT
 * re-sent every broadcast period (see `LogBroadcast`): nothing in them moves.
 *
 * Payload: LogHead · key[keyLen] · record[recLen] × n.
 */
#include "include/dgs/types.h"

#include <cstring>
#include <unordered_map>
#include <vector>

namespace DGS
{
    struct LogHead
    {
        uint16_t magic;      ///< kLogMagic: no model path starts like this (0x06 is not text)
        uint8_t  keyLen;
        uint8_t  recLen;
        uint16_t segment;    ///< 0, 1, 2… in the order they were filled. 0 in a request
        uint16_t reserved;
    };
    static_assert(sizeof(LogHead) == 8, "wire format");

    static constexpr uint16_t kLogMagic    = 0xD106;
    static constexpr size_t   kLogMaxBytes = 1100;   ///< one segment fits in one datagram, unfragmented
    static constexpr uint32_t kLogMaxSegments = 256; ///< per key and chunk: a bound on what one spot can hold

    struct LogView
    {
        LogHead        head{};
        const uint8_t* key = nullptr;
        const uint8_t* records = nullptr;
        size_t         count = 0;
        const uint8_t* record(size_t i) const { return records + i * head.recLen; }
    };

    inline bool parseLog(const uint8_t* data, size_t n, LogView& v)
    {
        if (!data || n < sizeof(LogHead) || n > kLogMaxBytes) return false;
        std::memcpy(&v.head, data, sizeof(LogHead));
        const size_t fixed = sizeof(LogHead) + v.head.keyLen;
        if (v.head.magic != kLogMagic || v.head.recLen == 0 || n < fixed || (n - fixed) % v.head.recLen) return false;
        v.key     = data + sizeof(LogHead);
        v.records = data + fixed;
        v.count   = (n - fixed) / v.head.recLen;
        return true;
    }
    inline bool isLog(const uint8_t* data, size_t n) { LogView v; return parseLog(data, n, v); }

    /// Same chunk + same key + same segment = same object, on any zone.
    inline uint32_t logUuid(int32_t cx, int32_t cy, int32_t cz, const LogView& v, uint32_t segment)
    {
        uint64_t h = 1469598103934665603ull;
        auto mix = [&h](const void* p, size_t n) {
            const uint8_t* b = (const uint8_t*)p;
            for (size_t i = 0; i < n; ++i) { h ^= b[i]; h *= 1099511628211ull; }
        };
        mix(&cx, 4); mix(&cy, 4); mix(&cz, 4);
        mix(v.key, v.head.keyLen);
        mix(&segment, 4);
        return 0x80000000u | (uint32_t)(h & 0x7FFFFFFFu);
    }

    enum class LogAppend { Added, AlreadyThere, Full, Malformed };

    /// Adds the ONE record of `ask` (payload of an ACTION_APPEND) to its log. With `dryRun` nothing changes: it only says
    /// what would happen. A record that is already there is not repeated: the client re-sends what got no answer.
    inline LogAppend appendToLog(std::vector<EntityTransfer>& entities, const EntityTransfer& ask, bool dryRun, uint32_t* uuid = nullptr)
    {
        LogView a;
        if (!parseLog(ask.data, ask.dataSize, a) || a.count != 1) return LogAppend::Malformed;
        for (uint32_t seg = 0; seg < kLogMaxSegments; ++seg)
        {
            const uint32_t id = logUuid(ask.chunkX, ask.chunkY, ask.chunkZ, a, seg);
            EntityTransfer* e = nullptr;
            for (auto& ent : entities) if (ent.uuid == id) { e = &ent; break; }
            if (!e)
            {
                if (dryRun) return LogAppend::Added;
                EntityTransfer fresh = ask;
                fresh.uuid = id;
                LogHead h = a.head; h.segment = (uint16_t)seg;
                std::memcpy(fresh.data, &h, sizeof(h));
                entities.push_back(fresh);
                if (uuid) *uuid = id;
                return LogAppend::Added;
            }
            LogView v;
            if (!parseLog(e->data, e->dataSize, v) || v.head.recLen != a.head.recLen) return LogAppend::Malformed;
            for (size_t i = 0; i < v.count; ++i)
                if (std::memcmp(v.record(i), a.records, a.head.recLen) == 0) { if (uuid) *uuid = id; return LogAppend::AlreadyThere; }
            if ((size_t)e->dataSize + a.head.recLen > kLogMaxBytes) continue;   // full: the next one
            if (!dryRun)
            {
                std::memcpy(e->data + e->dataSize, a.records, a.head.recLen);
                e->dataSize = (uint16_t)(e->dataSize + a.head.recLen);
            }
            if (uuid) *uuid = id;
            return LogAppend::Added;
        }
        return LogAppend::Full;
    }

    /// A log read from storage, when this zone has already opened one with that uuid (somebody wrote before the stored world
    /// came back): the stored records go first and the live ones after them. @return false if there was no live one.
    inline bool restoreLog(std::vector<EntityTransfer>& entities, const EntityTransfer& stored)
    {
        EntityTransfer* e = nullptr;
        for (auto& ent : entities) if (ent.uuid == stored.uuid) { e = &ent; break; }
        LogView v;
        if (!e || !parseLog(e->data, e->dataSize, v)) return false;
        const EntityTransfer live = *e;
        *e = stored;
        parseLog(live.data, live.dataSize, v);
        for (size_t i = 0; i < v.count; ++i)
        {
            EntityTransfer one = live;
            const size_t fixed = sizeof(LogHead) + v.head.keyLen;
            std::memcpy(one.data + fixed, v.record(i), v.head.recLen);
            one.dataSize = (uint16_t)(fixed + v.head.recLen);
            appendToLog(entities, one, false);
        }
        return true;
    }

    /// WHEN A LOG IS SENT: a few times right after it grows (a datagram may be lost) and then every `kRefreshMs`, for who
    /// arrives later. Every period, a trench would cost what a hundred players do.
    class LogBroadcast
    {
    public:
        static constexpr uint64_t kRefreshMs = 4000;
        static constexpr int      kRepeats   = 3;
        bool due(uint32_t uuid, uint16_t dataSize, uint64_t nowMs)
        {
            auto [it, fresh] = m_seen.try_emplace(uuid, State{ 0, 0, 0 });
            State& s = it->second;
            if (s.size != dataSize) { s.size = dataSize; s.burst = kRepeats; }
            if (s.burst > 0) --s.burst;
            else if (nowMs < s.nextMs) return false;
            s.nextMs = nowMs + kRefreshMs + uuid % 512;   // spread: not all in the same period
            return true;
        }
    private:
        struct State { uint16_t size; int burst; uint64_t nextMs; };
        std::unordered_map<uint32_t, State> m_seen;
    };
}
