#include "npc_unstick.h"
#include "whole_call.h"

#include "field60.h"
#include "field60_rules.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>


namespace toa::npc_unstick
{
namespace
{
    constexpr uint32_t kMover = TOA_A(0x28E3E0u);      // oCNpc move step, once per tick per NPC ($a0 = the NPC)
    constexpr uint32_t kCurrentMap = TOA_A(0x5D7AE0u); // the field's current map
    constexpr uint32_t kVarTable = TOA_A(0x5F4FC0u);   // pointer to the script variables: 8 B each, int value at +4
    constexpr uint32_t kStoryVar = 0x88u;              // story progress
    // oCNpc fields (the mover's reads): position, walk target, move mode (1 = walk to the target), busy (the script
    // waits on it), distance kind (bit 6: 3D, else x/z)
    constexpr uint32_t kPos = 0x18u, kTarget = 0x6D4u, kMode = 0x6CEu, kBusy = 0x6CDu, kKind = 0x780u;
    constexpr uint32_t kSpeed = 0x6C0u; // the walk's step per tick (field60.h walkSpeeds30: of a 30-rate tick, else half at 60 ticks)
    constexpr float kNear = 6.0f, kFar = 32.0f, kStep = 0.05f;
    constexpr int kStillCalls = 30; // ~1 s at 30 ticks
    constexpr int kSlots = 16;

    PS2Runtime::RecompiledFunction g_orig = nullptr;
    // EE thread only (the mover runs on it)
    struct Watch { uint32_t obj; float d; int still; };
    Watch g_watch[kSlots] = {};
    bool g_any = false;
    unsigned g_snaps = 0, g_wholes = 0, g_blocked = 0;

    bool inRam(uint32_t a, uint32_t n) { return a < PS2_RAM_SIZE && n <= PS2_RAM_SIZE - a; }
    uint32_t load32(const uint8_t *rdram, uint32_t a)
    {
        uint32_t v = 0;
        if (inRam(a, 4))
            std::memcpy(&v, rdram + a, 4);
        return v;
    }
    float loadf(const uint8_t *rdram, uint32_t a)
    {
        const uint32_t v = load32(rdram, a);
        float f;
        std::memcpy(&f, &v, 4);
        return f;
    }
    void storef(uint8_t *rdram, uint32_t a, float f)
    {
        if (inRam(a, 4))
            std::memcpy(rdram + a, &f, 4);
    }

    bool held(const uint8_t *rdram)
    {
        const uint32_t vars = load32(rdram, kVarTable);
        return vars != 0u && field60::rules::hold30(load32(rdram, kCurrentMap), load32(rdram, vars + kStoryVar * 8u + 4u));
    }

    uint32_t story(const uint8_t *rdram) { return load32(rdram, load32(rdram, kVarTable) + kStoryVar * 8u + 4u); }

    // Distance to the walk target as the mover measures it; -1: the NPC is not on a scripted walk.
    float targetDistance(const uint8_t *rdram, uint32_t obj)
    {
        if (!inRam(obj, kKind + 1u) || rdram[obj + kMode] != 1u)
            return -1.0f;
        const float dx = loadf(rdram, obj + kTarget) - loadf(rdram, obj + kPos);
        const float dy = (rdram[obj + kKind] & 0x40u) != 0u ? loadf(rdram, obj + kTarget + 4u) - loadf(rdram, obj + kPos + 4u) : 0.0f;
        const float dz = loadf(rdram, obj + kTarget + 8u) - loadf(rdram, obj + kPos + 8u);
        const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
        return std::isfinite(d) ? d : -1.0f;
    }

    void check(uint8_t *rdram, uint32_t obj)
    {
        if (!inRam(obj, kKind + 1u) || rdram[obj + kMode] != 1u || rdram[obj + kBusy] == 0u)
        {
            for (Watch &s : g_watch) // not walking (arrived, idle, another move): a later walk starts its count afresh
                if (s.obj == obj)
                    s = {};
            return;
        }
        const bool d3 = (rdram[obj + kKind] & 0x40u) != 0u;
        const float dx = loadf(rdram, obj + kTarget) - loadf(rdram, obj + kPos);
        const float dy = d3 ? loadf(rdram, obj + kTarget + 4u) - loadf(rdram, obj + kPos + 4u) : 0.0f;
        const float dz = loadf(rdram, obj + kTarget + 8u) - loadf(rdram, obj + kPos + 8u);
        const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
        Watch *w = nullptr, *free = nullptr;
        for (Watch &s : g_watch)
        {
            if (s.obj == obj)
                w = &s;
            else if (!free && s.obj == 0u)
                free = &s;
        }
        // near = one 30-tick step (the game's own last step puts the NPC on the target from there)
        const float full = loadf(rdram, obj + kSpeed) * (field60::at60() && !field60::walkSpeeds30() ? 2.0f : 1.0f);
        const float near = std::max(kNear, full < kFar ? full : kFar);
        if (!(d >= 1.0f) || !std::isfinite(d))
        {
            if (w)
                *w = {};
            return;
        }
        if (!w)
        {
            if (!free)
                return;
            *free = {obj, d, 0};
            g_any = true;
            return;
        }
        w->still = w->d - d > kStep ? 0 : w->still + 1;
        w->d = d;
        if (w->still < kStillCalls * (field60::at60() ? 2 : 1))
            return;
        if (!(d < near)) // blocked far from the target: left alone, only told
        {
            if (w->still == kStillCalls * 2 && g_blocked++ < 16u)
                std::fprintf(stderr, "[npc-unstick] obj %08x map %u story %u: blocked %.1f from its walk target (step %.1f)\n", obj,
                             load32(rdram, kCurrentMap), story(rdram), d, full);
            return;
        }
        // put it on the target; the original then takes its own arrival path (busy 0, idle animation, facing)
        storef(rdram, obj + kPos, loadf(rdram, obj + kTarget));
        if (d3)
            storef(rdram, obj + kPos + 4u, loadf(rdram, obj + kTarget + 4u));
        storef(rdram, obj + kPos + 8u, loadf(rdram, obj + kTarget + 8u));
        *w = {};
        if (g_snaps++ < 32u)
            std::fprintf(stderr, "[npc-unstick] obj %08x map %u story %u: stood %.1f short of its walk target, put on it\n", obj,
                         load32(rdram, kCurrentMap), story(rdram), d);
    }

    // At 60: the walker stands where it stood at its last call, and that call took a half step (so every second call at most).
    struct Half { uint32_t obj; float x, z; bool taken; };
    Half g_half[kSlots] = {};
    unsigned g_halfNext = 0;
    bool heldBack(const uint8_t *rdram, uint32_t obj)
    {
        const float x = loadf(rdram, obj + kPos), z = loadf(rdram, obj + kPos + 8u);
        Half *h = nullptr;
        for (Half &e : g_half)
            if (e.obj == obj)
                h = &e;
        if (!h)
        {
            g_half[g_halfNext++ % kSlots] = {obj, x, z, rdram[obj + kBusy] != 0u};
            return false;
        }
        const bool blocked = h->taken && h->x == x && h->z == z && rdram[obj + kBusy] != 0u;
        *h = {obj, x, z, !blocked && rdram[obj + kBusy] != 0u};
        return blocked;
    }

    struct SpeedKeep
    {
        uint32_t obj;
        float speed, whole;
    };
    Whole<SpeedKeep> g_call;
    void mover(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kMover)
        {
            if (field60::sceneOn() || held(rdram))
                check(rdram, GPR_U32(ctx, 4));
            else if (g_any)
            {
                for (Watch &s : g_watch)
                    s = {};
                g_any = false;
            }
        }
        // The collision test takes a whole step or none. At 60 ticks a scripted walk steps half as far, and where the NPC
        // touches another body that is not enough: at the start (Mieu on map 304, story 3029010: a step of 16 gets free, 8
        // never does) it runs on the spot, at the end (Sheridan, map 395) it stops short of the target and is pushed back.
        // The scene then waits for ever. So a blocked half step is added to the next one (= one 30-tick step), and from one
        // full step away the rest is walked in one tick, as at 30.
        const auto part = [&]
        {
            g_call.run(
                g_orig, rdram, ctx, runtime, [&](const SpeedKeep &k) { storef(rdram, k.obj + kSpeed, k.whole); },
                [&](const SpeedKeep &k)
                {
                    if (loadf(rdram, k.obj + kSpeed) == k.whole) // a value the arrival code wrote stays
                        storef(rdram, k.obj + kSpeed, k.speed);
                    else
                        g_call.open = false;
                });
        };
        if (ctx->pc != kMover) // the rest of a call that stopped
            return part();
        g_call.open = false;
        const uint32_t obj = GPR_U32(ctx, 4);
        const bool walks = obj != 0u && inRam(obj, kKind + 1u) && rdram[obj + kMode] != 0u && field60::at60() && field60::sceneOn();
        const bool stored30 = field60::walkSpeeds30();
        const float speed = walks ? loadf(rdram, obj + kSpeed) * (stored30 ? 0.5f : 1.0f) : 0.0f; // of this tick
        if (!(speed > 0.0f && speed <= kFar))
        {
            g_orig(rdram, ctx, runtime);
            return;
        }
        const float d = targetDistance(rdram, obj);
        const bool blocked = heldBack(rdram, obj);
        const bool lands = d > speed && d <= 2.0f * speed;
        if (!blocked && !lands)
        {
            g_orig(rdram, ctx, runtime);
            return;
        }
        const float whole = lands ? d : 2.0f * speed;
        if (stored30)
        {
            field60::wholeStep(obj); // the game's own step is min(stored speed, distance left): both cases
            g_orig(rdram, ctx, runtime);
        }
        else
        {
            g_call.begin(ctx, {obj, speed, whole});
            part();
        }
        if (g_wholes++ < 8u)
            std::fprintf(stderr, "[npc-unstick] obj %08x map %u story %u: whole step %.1f at 60 (%s, half step %.1f, %.1f to go)\n", obj,
                         load32(rdram, kCurrentMap), story(rdram), whole, blocked ? "the last one was blocked" : "arrives", speed, d);
    }
}

void install(PS2Runtime &runtime)
{
    const char *value = std::getenv("TOA_NPC_UNSTICK");
    if (value && std::strcmp(value, "0") == 0)
        return;
    const uint32_t base = g_ps2RecompiledFunctionTableBase, end = g_ps2RecompiledFunctionTableEnd;
    PS2Runtime::RecompiledFunction *slot =
        kMover >= base && kMover < end ? &g_ps2RecompiledFunctionTable[(kMover - base) >> 2] : nullptr;
    if (!slot || !*slot || *slot == &mover)
    {
        std::fprintf(stderr, "[npc-unstick] off: the mover is missing from the table\n");
        return;
    }
    g_orig = *slot;
    bindEntries(runtime, kMover, &mover);
}
}
