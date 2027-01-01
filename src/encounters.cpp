#include "encounters.h"

#include "option_rows.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"

#include <cstdint>
#include <cstdio>
#include <cstring>

extern const uint32_t g_ps2RecompiledFunctionTableBase_field;
extern const uint32_t g_ps2RecompiledFunctionTableEnd_field;
extern PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable_field[];

// Towns and dungeons: sub_002BB140(symbol) is the contact test of an enemy walking there (called once per field from 0x2BC9A4,
// result unused). On contact it starts the map script event in symbol +0x86C. The ordinary ones all name event 2499, the same
// battle script in every map; an enemy of the story has 2498 or 2497, an event of its own map (disc scan 2026-12-15, 635
// scripts; on the Japanese disc in the same maps). Only 2499 is left out, the way the game skips the test during the grace
// time after a battle. Battles that scripts start themselves never come through here.
//
// The world map: 0x6A53D0(enemy) in the field overlay decides what a touch means, for each enemy near the party. Where the
// party gets away, it leaves the enemy in state 3 with a rest of 60 and the party's own grace time at 120: that is what every
// touch does with the switch off. An enemy marked 0x7777777 always fights.
namespace toa::encounters
{
namespace
{
    constexpr uint32_t kContact = TOA_A(0x2BB140u), kSymbolSize = 0x898u, kSymbolEvent = 0x86Cu, kOrdinaryEvent = 2499u;

    constexpr uint32_t kWorldTouch = TOA_A(0x6A53D0u), kWorld = TOA_A(0x5D9008u);
    constexpr uint32_t kGrace = 0x56Cu, kEnemySize = 0xCF0u, kMostEnemies = 16u;
#if TOA_REGION_JP
    constexpr uint32_t kState = 0x4BB0u, kRest = 0x4C40u, kMark = 0x5684u;
#else
    constexpr uint32_t kState = 0x4BC0u, kRest = 0x4C50u, kMark = 0x5694u;
#endif
    constexpr uint32_t kAlwaysFights = 0x7777777u, kSixty = 0x42700000u; // 60.0f

    PS2Runtime::RecompiledFunction g_contact = nullptr, g_touch = nullptr;

    bool inRam(uint32_t a, uint32_t size) { return a != 0u && (a & 3u) == 0u && a < PS2_RAM_SIZE && size <= PS2_RAM_SIZE - a; }
    uint32_t load(const uint8_t *rdram, uint32_t a)
    {
        uint32_t v = 0u;
        std::memcpy(&v, rdram + a, 4u);
        return v;
    }
    void store(uint8_t *rdram, uint32_t a, uint32_t v) { std::memcpy(rdram + a, &v, 4u); }

    void contactHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t symbol = GPR_U32(ctx, 4) & 0x1FFFFFFFu;
        if (ctx->pc == kContact && !options::on(options::Encounters) && inRam(symbol, kSymbolSize) && load(rdram, symbol + kSymbolEvent) == kOrdinaryEvent)
        {
            SET_GPR_U32(ctx, 2, 0u); // "no contact"
            ctx->pc = GPR_U32(ctx, 31);
            return;
        }
        g_contact(rdram, ctx, runtime);
    }
    void touchHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t enemy = GPR_U32(ctx, 4), world = load(rdram, kWorld) & 0x1FFFFFFFu;
        if (ctx->pc == kWorldTouch && !options::on(options::Encounters) && enemy < kMostEnemies && inRam(world, kMark + kMostEnemies * kEnemySize))
        {
            const uint32_t at = world + enemy * kEnemySize;
            if (load(rdram, at + kMark) != kAlwaysFights)
            {
                rdram[at + kState] = 3u;
                store(rdram, at + kRest, kSixty);
                store(rdram, world + kGrace, 120u);
                ctx->pc = GPR_U32(ctx, 31);
                return;
            }
        }
        g_touch(rdram, ctx, runtime);
    }
}

void install(PS2Runtime &runtime)
{
    // Bound in any case: the switch is in the game's Config page and works at once.
    g_contact = runtime.lookupFunction(kContact);
    const bool contact = runtime.hasFunction(kContact) && runtime.replaceFunction(kContact, &contactHandler);
    const uint32_t base = g_ps2RecompiledFunctionTableBase_field;
    PS2Runtime::RecompiledFunction *slot = kWorldTouch >= base && kWorldTouch < g_ps2RecompiledFunctionTableEnd_field ? &g_ps2RecompiledFunctionTable_field[(kWorldTouch - base) >> 2] : nullptr;
    const bool touch = slot && *slot;
    if (touch)
        g_touch = *slot, *slot = &touchHandler;
    if (!contact || !touch)
        std::fprintf(stderr, "[encounters] NOT bound:%s%s\n", contact ? "" : " towns and dungeons", touch ? "" : " world map");
}
}
