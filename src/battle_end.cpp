#include "battle_end.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern const uint32_t g_ps2RecompiledFunctionTableBase_btl;
extern const uint32_t g_ps2RecompiledFunctionTableEnd_btl;
extern PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable_btl[];

// Once a battle is lost (0x64D340) or won (0x64D4F0) the USA release takes every enemy's arte away, on every frame
// (0x65ED20: actor +0x2B44, +0x2B48, +0x2B50, +0x2B54 = 0), while the enemies still move. An enemy in action 7 whose arte is 0
// counts as making a plain attack, and that has only the steps 0 to 2 (table 0x6C1070). A spell has a step 3, the moment it is
// let go: the game then took the empty entry behind those three and jumped to 0. The Japanese release does not take the
// artes away, so nothing is installed there.
//
// The cure: an enemy in such a step keeps its arte until the step is over (action 8), and loses it on the next frame.
// Nothing is host state, so a save state in between loads correctly.
namespace toa::battle_end
{
#ifdef TOA_REGION_JP
void install() {}
#else
namespace
{
    constexpr uint32_t kTake = TOA_A(0x65ED20u); // 0x65ED20(actor)
    constexpr uint32_t kLostCall = TOA_A(0x64D440u), kWonCall = TOA_A(0x64D5E8u); // the jal in the two handlers
    constexpr uint32_t kPlainSteps = 3u;
    PS2Runtime::RecompiledFunction g_take = nullptr;

    void take(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t ra = GPR_U32(ctx, 31), actor = GPR_U32(ctx, 4) & 0x1FFFFFFFu;
        if ((ra == kLostCall + 8u || ra == kWonCall + 8u) && actor < PS2_RAM_SIZE - 8u &&
            rdram[actor + 4u] == 7u && rdram[actor + 5u] >= kPlainSteps)
        {
            static int lines = 0;
            if (lines < 20)
            {
                ++lines;
                std::fprintf(stderr, "[battle-end] an enemy keeps its arte until its spell is out\n");
            }
            ctx->pc = ra;
            return;
        }
        g_take(rdram, ctx, runtime);
    }
}

void install()
{
    const char *value = std::getenv("PS2X_BATTLE_END");
    if (value && std::strcmp(value, "0") == 0)
        return;
    const uint32_t base = g_ps2RecompiledFunctionTableBase_btl;
    if (kTake < base || kTake >= g_ps2RecompiledFunctionTableEnd_btl)
        return;
    PS2Runtime::RecompiledFunction *slot = &g_ps2RecompiledFunctionTable_btl[(kTake - base) >> 2];
    if (!*slot || *slot == &take)
        return;
    g_take = *slot;
    *slot = &take;
    std::fprintf(stderr, "[battle-end] on: a battle can end while an enemy lets a spell go\n");
}
#endif
}
