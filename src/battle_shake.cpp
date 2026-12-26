#include "battle_shake.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern const uint32_t g_ps2RecompiledFunctionTableBase_btl;
extern const uint32_t g_ps2RecompiledFunctionTableEnd_btl;
extern PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable_btl[];

// A hit or an arte starts the shake with a height and a length (0x652510: camera +0x40, +0x44); 0x652450 counts it down once
// a tick and leaves the height of this tick at +0x34. Only 0x652570 reads that, once, before its first call: it moves the eye
// and the point looked at by it and makes the view from them. A scripted camera (the Mystic Artes) takes another way there
// and has no shake. So the height is halved for that function alone and put back after it. What the game works out from the view
// follows it while a shake runs: the matrices of the drawing and each fighter's place on the screen (+0x2878), whose x (under
// half a pixel off) tells left from right of the target.
namespace toa::battle_shake
{
namespace
{
    constexpr uint32_t kView = TOA_A(0x652570u); // 0x652570(camera)
    constexpr uint32_t kHeight = 0x34u;
    PS2Runtime::RecompiledFunction g_view = nullptr;

    void view(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t camera = GPR_U32(ctx, 4) & 0x1FFFFFFFu;
        float height = 0.0f;
        if (camera < PS2_RAM_SIZE - kHeight - 4u)
            std::memcpy(&height, rdram + camera + kHeight, 4u);
        if (height == 0.0f)
            return g_view(rdram, ctx, runtime);
        const float half = height * 0.5f;
        std::memcpy(rdram + camera + kHeight, &half, 4u);
        g_view(rdram, ctx, runtime);
        std::memcpy(rdram + camera + kHeight, &height, 4u);
    }
}

void install()
{
    if (const char *soft = std::getenv("PS2X_SOFT_SHAKE"); soft && std::strcmp(soft, "0") == 0)
        return; // nothing is bound
    const uint32_t base = g_ps2RecompiledFunctionTableBase_btl;
    if (kView < base || kView >= g_ps2RecompiledFunctionTableEnd_btl)
        return;
    PS2Runtime::RecompiledFunction *slot = &g_ps2RecompiledFunctionTable_btl[(kView - base) >> 2];
    if (!*slot || *slot == &view)
        return;
    g_view = *slot;
    *slot = &view;
    std::fprintf(stderr, "[battle-shake] on: the battle camera shakes half as high\n");
}
}
