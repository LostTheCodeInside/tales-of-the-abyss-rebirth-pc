#include "world_camera.h"

#include "region/region.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_input_options.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

extern const uint32_t g_ps2RecompiledFunctionTableBase_field;
extern const uint32_t g_ps2RecompiledFunctionTableEnd_field;
extern PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable_field[];

// The world map's manager is M = *0x5D9008, its camera in use the slot M + n * 0x138 with n = M+0x158. 0x682A10 reads the
// right stick once per tick on foot: it turns the wanted angle (slot+0x1B4) by one degree, however far the stick is pushed,
// and 0x695520 lets the camera's own angle (slot+0x18C) follow it with a limited step. The mouse turns both by the same
// angle before that, so nothing lags behind the hand, and the stick and the keys go on as before.
//
// 0x682A10 also runs while the map opens and while a place is entered. The player has control in step 1 (M+0x84ABF), with
// none of the flags set that stop the stick there. On the ship and on the Albiore the camera looks where the craft goes:
// no mouse. Seen from straight above (M+0x84C41, M+0x104C): none either.
namespace toa::world_camera
{
namespace
{
    constexpr uint32_t kTurn = TOA_A(0x682A10u), kWorld = TOA_A(0x5D9008u);
    constexpr uint32_t kSlot = 0x158u, kSlotSize = 0x138u, kSlots = 16u, kAngle = 0x18Cu, kWanted = 0x1B4u, kToNorth = 0x28Cu;
    constexpr uint32_t kCraft = 0x550u, kHeld = 0x553u;
#if TOA_REGION_JP
    constexpr uint32_t kLower = 0x10u; // from about +0x670 on
#else
    constexpr uint32_t kLower = 0u;
#endif
    constexpr uint32_t kFar = 0x104Cu - kLower, kStep = 0x84ABFu - kLower, kLeaving = 0x84AC3u - kLower, kChanging = 0x84AC4u - kLower,
                       kAbove = 0x84C41u - kLower;
    constexpr uint8_t kWalking = 1u;

    PS2Runtime::RecompiledFunction g_turn = nullptr;

    template <class T>
    T load(const uint8_t *at)
    {
        T value;
        std::memcpy(&value, at, sizeof value);
        return value;
    }
    void turn(uint8_t *at, float degrees) // the game keeps angles in (-180, 180]
    {
        const float angle = load<float>(at);
        if (!std::isfinite(angle))
            return;
        float now = std::remainder(angle + degrees, 360.0f);
        if (now <= -180.0f)
            now += 360.0f;
        std::memcpy(at, &now, sizeof now);
    }

    void mouse(uint8_t *rdram)
    {
        const uint32_t world = load<uint32_t>(rdram + kWorld) & 0x1FFFFFFFu;
        if (world == 0u || (world & 3u) != 0u || world >= PS2_RAM_SIZE - kAbove - 4u)
            return;
        uint8_t *const m = rdram + world;
        const uint32_t slot = load<uint32_t>(m + kSlot);
        if (slot >= kSlots || m[kStep] != kWalking || m[kCraft] != 0u || m[kHeld] != 0u || m[kLeaving] == 1u || m[kChanging] == 1u ||
            m[kAbove] != 0u || load<uint32_t>(m + kFar) != 0u)
            return;
        const float degrees = -ps2_host_input::takeMouseTurn(); // to the right as the stick does: the angle gets smaller
        uint8_t *const camera = m + slot * kSlotSize;
        if (degrees == 0.0f || load<float>(camera + kToNorth) != 0.0f) // on its way to where the player asked it to look
            return;
        turn(camera + kWanted, degrees);
        turn(camera + kAngle, degrees);
    }

    void turnHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kTurn)
            mouse(rdram);
        g_turn(rdram, ctx, runtime);
    }
}

void install()
{
    const uint32_t base = g_ps2RecompiledFunctionTableBase_field;
    PS2Runtime::RecompiledFunction *const entry =
        kTurn >= base && kTurn < g_ps2RecompiledFunctionTableEnd_field ? &g_ps2RecompiledFunctionTable_field[(kTurn - base) >> 2] : nullptr;
    if (entry && *entry)
        g_turn = *entry, *entry = &turnHandler;
    else
        std::fprintf(stderr, "[world-camera] NOT bound: the mouse turns no camera\n");
}
}
