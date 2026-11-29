// ─────────────────────────────────────────────────────────────────────────────────────────────────
// perception_test — the host's perception filter and its two packets, without sockets.
//
// Each property comes with the case that would pass on a broken filter if it stood alone:
//   · SEEN is sent, NONE is not — and a filter that sent nothing would fail the first.
//   · HEARD gives an anonymous point and NOT the entity; two in one cell are ONE point (loudest),
//     two cells are two points — so "one point" is merging, not a cap of one.
//   · Hiding is immediate (nothing new is sent); `gone` waits holdMs and fires ONCE.
//   · The module is asked at most every evalMs per pair — and IS asked again after it.
//   · A rule that cannot answer means SEEN (the radius still bounds the leak; the world must not
//     vanish because a module failed).
//   · A target that leaves the candidates is `gone` and forgotten (the map does not grow).
//   · Wire round trip, plus truncated / oversized / NaN rejected.
// ─────────────────────────────────────────────────────────────────────────────────────────────────
#include "include/dgs/perception.h"

#include <cstdio>
#include <cstring>
#include <limits>
#include <map>

static int g_pass = 0, g_fail = 0;
static void check(bool ok, const char* msg)
{
    if (ok) { ++g_pass; std::printf("  [ok]   %s\n", msg); }
    else    { ++g_fail; std::printf("  [FAIL] %s\n", msg); }
}

using namespace DGS;

static PerceiveEntity ent(uint32_t u, double x, double y = 0, double z = 0)
{
    PerceiveEntity e; e.uuid = u; e.g[0] = x; e.g[1] = y; e.g[2] = z; return e;
}
static bool has(const std::vector<uint32_t>& v, uint32_t u)
{
    for (uint32_t x : v) if (x == u) return true;
    return false;
}

int main()
{
    PerceptionConfig cfg; cfg.evalMs = 200; cfg.holdMs = 300; cfg.marginM = 2.0f; cfg.soundCellM = 10.0f;

    // A table of answers the test controls: target uuid → (level, loudness).
    std::map<uint32_t, PerceiveResult> rule;
    int calls = 0;
    float marginSeen = -1;
    PerceptionFilter::Fn fn = [&](const PerceiveEntity&, const PerceiveEntity& t, float m, PerceiveResult& r) {
        ++calls; marginSeen = m;
        auto it = rule.find(t.uuid);
        if (it == rule.end()) return 0;            // "cannot answer"
        r = it->second; return 1;
    };
    auto set = [&](uint32_t u, uint8_t lvl, float loud = 0) { PerceiveResult r; r.level = lvl; r.loudness = loud; rule[u] = r; };

    const PerceiveEntity me = ent(1, 0);

    // ── 1. SEEN / NONE / HEARD ──────────────────────────────────────────────────────────────────
    {
        PerceptionFilter f(cfg);
        set(2, PERCEIVE_SEEN); set(3, PERCEIVE_NONE); set(4, PERCEIVE_HEARD, 0.7f);
        auto d = f.evaluate(me, { ent(2, 5), ent(3, 6), ent(4, 23, 1, 1) }, 1000, fn);
        check(has(d.seen, 1), "the observer is always told about ITSELF");
        check(has(d.seen, 2), "SEEN target is sent");
        check(!has(d.seen, 3) && !has(d.seen, 4), "NONE and HEARD targets are NOT sent as entities");
        check(d.sounds.size() == 1 && d.sounds[0].loudness == 0.7f, "HEARD gives one anonymous sound point");
        check(d.sounds.size() == 1 && d.sounds[0].g[0] == 25.0 && d.sounds[0].g[1] == 5.0,
              "the point is the CELL CENTRE (x=23 → 25 with 10 m cells), not the target's position");
        check(marginSeen == 2.0f, "the module receives the reveal margin");
        check(d.gone.empty(), "nothing was sent before, so nothing is gone");
    }

    // ── 2. Merging per cell: one point per cell, the loudest; two cells → two points ────────────
    {
        PerceptionFilter f(cfg);
        set(10, PERCEIVE_HEARD, 0.2f); set(11, PERCEIVE_HEARD, 0.9f); set(12, PERCEIVE_HEARD, 0.5f);
        auto d = f.evaluate(me, { ent(10, 31), ent(11, 38), ent(12, 75) }, 1000, fn);
        check(d.sounds.size() == 2, "two heard things in one cell + one elsewhere = TWO points (merging, not a cap)");
        check(!d.sounds.empty() && d.sounds[0].loudness == 0.9f, "the merged point keeps the LOUDEST, loudest first");
    }

    // ── 3. Lazy hiding, exactly one `gone` ──────────────────────────────────────────────────────
    {
        PerceptionFilter f(cfg);
        set(20, PERCEIVE_SEEN);
        auto d0 = f.evaluate(me, { ent(20, 5) }, 1000, fn);
        check(has(d0.seen, 20), "t=0 seen → sent");
        set(20, PERCEIVE_NONE);
        auto d1 = f.evaluate(me, { ent(20, 5) }, 1250, fn);     // re-evaluated (≥ evalMs), now NONE
        check(!has(d1.seen, 20), "once the module says NOT seen, no new position is sent (no fresh leak from behind the wall)");
        check(d1.gone.empty(), "...but it is not `gone` yet: the client keeps it frozen for the hold (300 ms)");
        auto d2 = f.evaluate(me, { ent(20, 5) }, 1320, fn);
        check(!has(d2.seen, 20) && has(d2.gone, 20), "after the hold it is not sent and is GONE");
        auto d3 = f.evaluate(me, { ent(20, 5) }, 1400, fn);
        check(!has(d3.seen, 20) && !has(d3.gone, 20), "`gone` fires once, not every broadcast");
        set(20, PERCEIVE_SEEN);
        auto d4 = f.evaluate(me, { ent(20, 5) }, 1700, fn);
        check(has(d4.seen, 20), "revealing again is immediate (on the next evaluation)");
    }

    // ── 4. Rate of questions ────────────────────────────────────────────────────────────────────
    {
        PerceptionFilter f(cfg);
        set(30, PERCEIVE_NONE);
        calls = 0;
        f.evaluate(me, { ent(30, 5) }, 1000, fn);
        f.evaluate(me, { ent(30, 5) }, 1050, fn);
        f.evaluate(me, { ent(30, 5) }, 1100, fn);
        check(calls == 1, "the module is asked ONCE inside evalMs, not every broadcast");
        f.evaluate(me, { ent(30, 5) }, 1200, fn);
        check(calls == 2, "...and IS asked again once evalMs has passed");
        set(30, PERCEIVE_SEEN);
        auto d = f.evaluate(me, { ent(30, 5) }, 1250, fn);
        check(!has(d.seen, 30), "between evaluations the cached answer stands (cost bound, not a leak)");
    }

    // ── 5. No answer → SEEN ─────────────────────────────────────────────────────────────────────
    {
        PerceptionFilter f(cfg);
        rule.erase(40);
        auto d = f.evaluate(me, { ent(40, 5) }, 1000, fn);
        check(has(d.seen, 40), "a rule that cannot answer → SEEN (falls back to the radius)");
        PerceptionFilter g(cfg);
        auto e = g.evaluate(me, { ent(40, 5) }, 1000, PerceptionFilter::Fn{});
        check(has(e.seen, 40), "no rule at all → SEEN");
    }

    // ── 6. Leaving the candidates ───────────────────────────────────────────────────────────────
    {
        PerceptionFilter f(cfg);
        set(50, PERCEIVE_SEEN); set(51, PERCEIVE_NONE);
        f.evaluate(me, { ent(50, 5), ent(51, 6) }, 1000, fn);
        check(f.pairCount() == 2, "two pairs tracked");
        auto d = f.evaluate(me, {}, 1100, fn);
        check(has(d.gone, 50) && !has(d.gone, 51), "a SENT target that left the radius is gone; an unsent one is not");
        check(f.pairCount() == 0, "and both pairs are forgotten (no unbounded growth)");
    }

    // ── 7. soundsChanged ────────────────────────────────────────────────────────────────────────
    {
        PerceptionFilter f(cfg);
        set(60, PERCEIVE_HEARD, 0.5f);
        auto a = f.evaluate(me, { ent(60, 5) }, 1000, fn);
        auto b = f.evaluate(me, {}, 1100, fn);
        auto c = f.evaluate(me, {}, 1200, fn);
        check(a.soundsChanged && b.soundsChanged && b.sounds.empty(),
              "sounds are sent while there are any, and ONE empty set when they stop (client clears)");
        check(!c.soundsChanged, "silence is not re-sent every broadcast");
    }

    // ── 8. Wire ─────────────────────────────────────────────────────────────────────────────────
    {
        std::vector<SoundPoint> in(3);
        for (int i = 0; i < 3; ++i) { in[i].g[0] = 1e7 + i; in[i].g[1] = -5; in[i].g[2] = 0.25; in[i].loudness = 0.1f * i; }
        Packet p; packSoundPoints(p, in);
        std::vector<SoundPoint> out;
        check(unpackSoundPoints(p, out) && out.size() == 3 && out[2].g[0] == 1e7 + 2 && out[2].loudness == in[2].loudness,
              "sound points round-trip (doubles: no precision lost at 10 000 km)");

        Packet t; t.setBuffer(p.getRawData(), p.getSize() - 5);
        check(!unpackSoundPoints(t, out) && out.empty(), "a truncated PKT_SOUND_POINTS is rejected");

        Packet big; big.clear(); big.write<PacketType>(PKT_SOUND_POINTS); big.write<uint16_t>(MAX_SOUND_POINTS + 1);
        check(!unpackSoundPoints(big, out), "a count above MAX_SOUND_POINTS is rejected before reading");

        std::vector<SoundPoint> nan(1); nan[0].g[0] = std::numeric_limits<double>::quiet_NaN();
        Packet pn; packSoundPoints(pn, nan);
        check(!unpackSoundPoints(pn, out), "NaN positions are rejected");

        const uint32_t ids[] = { 7, 8, 4000000000u };
        Packet g; packEntityGone(g, ids, 3);
        std::vector<uint32_t> gi;
        check(unpackEntityGone(g, gi) && gi.size() == 3 && gi[2] == 4000000000u, "PKT_ENTITY_GONE round-trips");
        Packet gt; gt.setBuffer(g.getRawData(), g.getSize() - 1);
        check(!unpackEntityGone(gt, gi), "a truncated PKT_ENTITY_GONE is rejected");
        check(!unpackEntityGone(p, gi), "a sound packet is not read as GONE");
    }

    std::printf("\n== perception_test: %d OK · %d FAILED ==\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
