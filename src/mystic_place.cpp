#include "mystic_place.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern const uint32_t g_ps2RecompiledFunctionTableBase_btl;
extern const uint32_t g_ps2RecompiledFunctionTableEnd_btl;
extern PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable_btl[];

// The battle has four places for the data of an arte (B+0xC7430, 0x238 each, bit 0 of +0x18 = in use): 0-2 for all artes,
// 3 for the Mystic Artes. A Mystic Arte clears place 3 in its end function (actor +0xC, 0x68FC50(3)). Radiant Howl
// (0x69F7D0) and Final Fury (0x6B66C0) go over into their extension in the middle, which loads into place 1 / 2 and sets an
// end function of its own: that one clears only place 1 (0x6C07B0) / 2 (0x6AB680), and nobody clears 3 before the end of the
// fight. The strike Mystic Artes load into place 3 whether it is free or not; the two that are cast (0x658B60, arte flag
// 0x20) wait until it is free, so the caster stands there and nothing comes. Fortune's Arc clears place 3 by a timer before
// its extension begins and is not touched. The Japanese release sets that timer for Final Fury too and has no extension of
// Radiant Howl, so it does not have the fault (seen in a run) and nothing is installed there.
//
// The cure: the call 0x68FC50(1 / 2) of those two end functions runs a second time. The first run gets place 3 instead and
// returns to the call itself, which then runs as on the disc: the same function, at the same moment as the end of a Mystic
// Arte without its extension. Nothing is host state, so a save state in between loads correctly.
namespace toa::mystic_place
{
#ifdef TOA_REGION_JP
void install() {}
#else
namespace
{
    constexpr uint32_t kClear = TOA_A(0x68FC50u); // 0x68FC50(place)
    constexpr uint32_t kBattlePtr = TOA_A(0x5D86E0u);
    struct End { uint32_t place, call; }; // the jal in the end function of an extension
    constexpr End kEnds[] = {{1u, TOA_A(0x6C07E4u)}, {2u, TOA_A(0x6AB698u)}};
    constexpr uint32_t kUse3 = 0xC7430u + 3u * 0x238u + 0x18u;
    PS2Runtime::RecompiledFunction g_clear = nullptr;

    void clear(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t ra = GPR_U32(ctx, 31), place = GPR_U32(ctx, 4);
        for (const End &end : kEnds)
        {
            if (ra != end.call + 8u || place != end.place)
                continue;
            uint32_t battle = 0u, use = 0u;
            std::memcpy(&battle, rdram + kBattlePtr, 4u);
            battle &= 0x1FFFFFFFu;
            if (battle == 0u || battle >= 0x2000000u - kUse3 - 4u)
                break;
            std::memcpy(&use, rdram + battle + kUse3, 4u);
            if ((use & 1u) == 0u)
                break; // also the second time
            std::fprintf(stderr, "[mystic-place] the Mystic Artes' load place is free again after an extension\n");
            SET_GPR_U32(ctx, 4, 3u);
            SET_GPR_U32(ctx, 31, end.call);
            break;
        }
        g_clear(rdram, ctx, runtime);
    }
}

void install()
{
    const char *value = std::getenv("PS2X_MYSTIC_PLACE");
    if (value && std::strcmp(value, "0") == 0)
        return;
    const uint32_t base = g_ps2RecompiledFunctionTableBase_btl;
    if (kClear < base || kClear >= g_ps2RecompiledFunctionTableEnd_btl)
        return;
    PS2Runtime::RecompiledFunction *slot = &g_ps2RecompiledFunctionTable_btl[(kClear - base) >> 2];
    if (!*slot || *slot == &clear)
        return;
    g_clear = *slot;
    *slot = &clear;
    std::fprintf(stderr, "[mystic-place] on: a Mystic Arte extension lets the Mystic Artes' load place go\n");
}
#endif
}
