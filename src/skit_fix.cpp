#include "skit_fix.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

void sub_00317A10_0x317a10(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // idle skits, once per field / world map tick

namespace toa::skit_fix
{
namespace
{
    constexpr uint32_t kIdleSkits = TOA_A(0x317A10u);
    constexpr uint32_t kRow = TOA_A(0x53A390u) + 273u * 0x1Cu; // the skit table, 0x1C bytes a row
    // The row as it is on both discs: type 4 (idle), story from / to, party 0x78 (Jade, Anise, Guy, Natalia) and map -9999
    // (any), no extra condition. The two words after it point to the title and the file and differ between the discs.
    constexpr uint32_t kExpected[5] = {4u, 3031110u, 3031110u, 0xD8F10078u, 0u};
    constexpr uint32_t kEnd = 2u, kNewEnd = 3031130u;

    bool g_logged = false;

    // Looked at in every tick, not once at the start: a save state brings back the table it was made with.
    void handler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (std::memcmp(rdram + kRow, kExpected, sizeof kExpected) == 0) // anything else is another image: left alone
        {
            std::memcpy(rdram + kRow + kEnd * 4u, &kNewEnd, sizeof kNewEnd);
            if (!g_logged)
                std::fprintf(stderr, "[skit-fix] skit 273: story window %u-%u -> %u-%u (TOA_SKIT_FIX=0 keeps the game's own)\n",
                             kExpected[1], kExpected[kEnd], kExpected[1], kNewEnd);
            g_logged = true;
        }
        sub_00317A10_0x317a10(rdram, ctx, runtime);
    }
}

void install(PS2Runtime &runtime)
{
    const char *value = std::getenv("TOA_SKIT_FIX");
    if (value && std::strcmp(value, "0") == 0)
    {
        std::fprintf(stderr, "[skit-fix] off (TOA_SKIT_FIX=0)\n");
        return;
    }
    if (!runtime.replaceFunction(kIdleSkits, &handler))
        std::fprintf(stderr, "[skit-fix] could not bind 0x%x: the skit \"Poor Thing\" stays out of reach (issue 34)\n", kIdleSkits);
}
}
