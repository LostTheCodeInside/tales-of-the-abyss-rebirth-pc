#include "wm_tiles.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern const uint32_t g_ps2RecompiledFunctionTableBase_field;
extern const uint32_t g_ps2RecompiledFunctionTableEnd_field;
extern PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable_field[];

namespace toa::wm_tiles
{
namespace
{
    constexpr uint32_t kTiles = TOA_A(0x67F5F0u), kTilesBytes = 0x1800u;     // FIELD sub_0067F5F0: loads, makes and drops tiles, once a tick
    constexpr uint32_t kSectors = TOA_A(0x6B21E0u), kSectorsBytes = 0x2580u; // FIELD sub_006B21E0, before it: which are in view; drops those of a sector left behind
    constexpr uint32_t kManager = TOA_A(0x5D9008u);                      // the world map's object
#if defined(TOA_REGION_JP) && TOA_REGION_JP
    constexpr uint32_t kShift = 0x10u; // the Japanese object is 0x10 bytes shorter before all of these
#else
    constexpr uint32_t kShift = 0u;
#endif
    constexpr uint32_t kTile = 0x8A60u - kShift, kTileSize = 0x354u, kTileCount = 0x140u;
    constexpr uint32_t kActive = 0x181u, kState = 0x182u, kListed = 0x183u, kFar = 0x2F4u; // in a sector's first tile: in use; 3 = loaded; among the sectors in view; its distance, never negative
    constexpr uint32_t kMade = 0x18Cu, kWanted = 0x18Du; // in a tile: its models are there; it is in view (kState 5: its sector is left behind)
    constexpr uint32_t kDropsATick = 0x8E304u - kShift;       // how many tiles may be dropped in one tick
    constexpr uint32_t kGameDrops = 4u;
#if defined(TOA_REGION_JP) && TOA_REGION_JP
    constexpr int32_t kPools = -23768, kPool = -32368; // from the gp: the table of memory pools, which one is in use
#else
    constexpr int32_t kPools = -21728, kPool = -27716;
#endif
    constexpr uint32_t kRoom = 3u * 1024u * 1024u; // the game itself gives sectors up under 2 MB: with less than this nothing is held
    constexpr int kLongest = 30; // a view that never rests: then the game drops as always

    PS2Runtime::RecompiledFunction g_tiles = nullptr, g_sectors = nullptr;
    int g_wait = 3; // ticks: one for the picture being built, two for those on their way
    int g_age[kTileCount] = {}; // EE thread only: ticks since the tile went out of view with its models still there
    int g_left[kTileCount] = {}; // EE thread only: ticks since the sector left the view, still loaded
    bool g_said = false;

    uint32_t load32(const uint8_t *rdram, uint32_t address)
    {
        uint32_t v;
        std::memcpy(&v, rdram + (address & PS2_RAM_MASK), sizeof v);
        return v;
    }
    void store32(uint8_t *rdram, uint32_t address, uint32_t v) { std::memcpy(rdram + (address & PS2_RAM_MASK), &v, sizeof v); }

    bool inRam(uint32_t address) { return address != 0u && address < PS2_RAM_SIZE - 0x90000u; }

    // The game's free memory is at least kRoom (its free list, until that is reached).
    bool roomy(const uint8_t *rdram, uint32_t gp)
    {
        const uint32_t pools = load32(rdram, gp + static_cast<uint32_t>(kPools)), pool = load32(rdram, gp + static_cast<uint32_t>(kPool));
        if (!inRam(pools) || pool > 64u)
            return false;
        uint32_t bytes = 0u, block = load32(rdram, pools + pool * 12u + 4u);
        for (int i = 0; i < 4096 && inRam(block); ++i, block = load32(rdram, block + 4u))
            if ((bytes += load32(rdram, block + 8u)) >= kRoom)
                return true;
        return false;
    }

    void run(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, PS2Runtime::RecompiledFunction own, bool tick, bool leaving = false)
    {
        const uint32_t m = load32(rdram, kManager);
        bool hold = leaving;
        if (inRam(m))
        {
            int oldest = 0;
            for (uint32_t i = 0; i < kTileCount; ++i)
            {
                const uint8_t *tile = rdram + m + kTile + i * kTileSize;
                const bool out = tile[kMade] == 1u && (tile[kWanted] == 0u || tile[kState] == 5u);
                if (!out)
                    g_age[i] = 0;
                else if (tick)
                    ++g_age[i];
                hold = hold || (out && g_age[i] <= g_wait);
                oldest = std::max(oldest, g_age[i]);
            }
            hold = hold && oldest < kLongest && roomy(rdram, GPR_U32(ctx, 28)) && load32(rdram, m + kDropsATick) == kGameDrops;
            if (hold)
                store32(rdram, m + kDropsATick, 0u);
            if (hold && !g_said)
            {
                g_said = true;
                std::fprintf(stderr, "[wm-tiles] a ground tile out of view is dropped %d ticks later (first time)\n", g_wait);
            }
        }
        own(rdram, ctx, runtime);
        // The word is the game's own again whenever the function is not running (a saved state holds it too).
        if (inRam(m) && load32(rdram, m + kDropsATick) == 0u)
            store32(rdram, m + kDropsATick, kGameDrops);
    }
    // A tick is counted at the first one's entry, not where it goes on after a wait.
    void tiles(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) { run(rdram, ctx, runtime, g_tiles, ctx->pc == kTiles); }
    // A loaded sector no longer in view goes at once, with its first tile, when its distance is over 0: for the first ticks
    // the distance is negative. Those in view get theirs anew before that test. A state saved while the function waits
    // inside has negative ones: the next call puts them right.
    void sectors(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t m = load32(rdram, kManager);
        const bool there = inRam(m), tick = ctx->pc == kSectors;
        const auto loaded = [&](uint32_t i) { const uint8_t *t = rdram + m + kTile + i * kTileSize; return t[kActive] == 1u && t[kState] == 3u && t[kMade] == 1u; };
        const bool room = there && roomy(rdram, GPR_U32(ctx, 28));
        for (uint32_t i = 0; room && i < kTileCount; ++i)
            if (const uint32_t at = m + kTile + i * kTileSize + kFar, far_ = load32(rdram, at); loaded(i) && g_left[i] < g_wait && far_ != 0u)
                store32(rdram, at, far_ | 0x80000000u);
        // A sector that goes in this call marks its other tiles, and the same loop could drop them at once.
        bool leaving = false;
        for (uint32_t i = 0; there && i < kTileCount; ++i)
            leaving = leaving || (loaded(i) && g_left[i] >= g_wait);
        run(rdram, ctx, runtime, g_sectors, false, leaving);
        for (uint32_t i = 0; there && i < kTileCount; ++i)
        {
            if (const uint32_t at = m + kTile + i * kTileSize + kFar, far_ = load32(rdram, at); (far_ & 0x80000000u) != 0u)
                store32(rdram, at, far_ & 0x7FFFFFFFu);
            if (!loaded(i) || rdram[m + kTile + i * kTileSize + kListed] != 0u)
                g_left[i] = 0;
            else if (tick)
                ++g_left[i];
        }
    }

    // At its entry and at every pc it can be resumed at.
    bool bind(uint32_t entry, uint32_t bytes, PS2Runtime::RecompiledFunction fn, PS2Runtime::RecompiledFunction &own)
    {
        const uint32_t base = g_ps2RecompiledFunctionTableBase_field, end = std::min(entry + bytes, g_ps2RecompiledFunctionTableEnd_field);
        if (entry < base || entry >= end || !(own = g_ps2RecompiledFunctionTable_field[(entry - base) >> 2]))
            return false;
        for (uint32_t pc = entry; pc < end; pc += 4u)
            if (PS2Runtime::RecompiledFunction &slot = g_ps2RecompiledFunctionTable_field[(pc - base) >> 2]; slot == own)
                slot = fn;
        return true;
    }
}

void install(PS2Runtime &)
{
    const char *v = std::getenv("TOA_WM_TILE_DROP");
    if (v && *v)
        g_wait = std::clamp(std::atoi(v), 0, 10);
    if (g_wait == 0)
    {
        std::fprintf(stderr, "[wm-tiles] off (TOA_WM_TILE_DROP=0)\n");
        return;
    }
    if (!bind(kTiles, kTilesBytes, &tiles, g_tiles) || !bind(kSectors, kSectorsBytes, &sectors, g_sectors))
        std::fprintf(stderr, "[wm-tiles] NOT all bound: ground tiles may be dropped as on the console\n");
}
}
