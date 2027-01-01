// hdzoom-0101: the Zoom view of the Library's World Map page in the wide view. Its map fills the whole picture, its names
// and marks did not: the game gives a name only to a place near its 4:3 picture, and our rule for 2D outside the 4:3
// picture (widescreen.h, labels parked off the screen) left every letter and mark beyond its edge undrawn.
// Here: a name for every place as far out as the wide picture goes, and the page's own letters and marks are squeezed like
// the rest wherever they are. Only while the page shows its Zoom view; nothing of this is bound at 4:3.
#pragma once

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

void sub_0039CEB0_0x39ceb0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // moves the page's map: all pieces to their places
void sub_0033D4B0_0x33d4b0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // takes a text off the screen
void sub_0033D550_0x33d550(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // puts it on the screen

namespace toa::wide_map_page
{
constexpr uint32_t kPlace = TOA_A(0x39CEB0u), kPlaceEnd = TOA_A(0x39DDF0u), kHide = TOA_A(0x33D4B0u), kShow = TOA_A(0x33D550u);
constexpr uint32_t kTable = TOA_A(0x5D4060u); // the page's class table
// The page: +0 its table, +8 its sprites (0x190 each; the map itself at +0x81B0), +0x10 its names (0x70 each: 19 towns, 22 dungeons),
// +0x10C 1 = Zoom, +0x110 the tab (1 towns, 2 dungeons). A name: +4 its first letter, +0x68 / +0x6C its place from the middle
// of the map. A letter: +0x184 the next one, +0x1A4 its shadow's first. Letters and sprites have their vertices at +0x40.
constexpr uint32_t kSprite = 0x190u, kSprites = 0x81B0u, kName = 0x70u, kTowns = 19u, kNames = 41u, kVertices = 0x40u;
inline uint32_t g_page = 0u;

inline uint32_t word(const uint8_t *r, uint32_t a)
{
    a &= 0x1FFFFFFFu;
    uint32_t v = 0u;
    if (!(a & 3u) && a <= PS2_RAM_SIZE - 4u)
        std::memcpy(&v, r + a, 4u);
    return v;
}
inline float real(const uint8_t *r, uint32_t a)
{
    const uint32_t v = word(r, a);
    float f;
    std::memcpy(&f, &v, 4u);
    return f;
}
inline bool zoomed(const uint8_t *r) { return g_page && word(r, g_page) == kTable && word(r, g_page + 0x10Cu) == 1u; }

inline void place(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    if (ctx->pc == kPlace)
        g_page = GPR_U32(ctx, 4) & 0x1FFFFFFFu;
    sub_0039CEB0_0x39ceb0(rdram, ctx, runtime);
}

// The Zoom view shows the map at 2.5 times its size: 320 pixels to a side are 128 of the map's. The game's limit for a name
// is 160 to a side and 120 up and down: 32 more than can be seen, for a name that begins outside.
inline bool nameInView(const uint8_t *r, uint32_t name, float k)
{
    const uint32_t names = word(r, g_page + 0x10u) & 0x1FFFFFFFu, tab = word(r, g_page + 0x110u);
    if (!names || name < names || (name - names) % kName || (name - names) / kName >= kNames)
        return false;
    if (tab != ((name - names) / kName < kTowns ? 1u : 2u))
        return false;
    return std::fabs(real(r, name + 0x68u)) <= std::min(128.0f * k + 32.0f, 256.0f) && std::fabs(real(r, name + 0x6Cu)) <= 120.0f;
}

template <const float &kWide>
inline void hide(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t ra = GPR_U32(ctx, 31);
    if (ctx->pc == kHide && kWide > 1.0f && ra > kPlace && ra < kPlaceEnd && zoomed(rdram) && nameInView(rdram, GPR_U32(ctx, 4) & 0x1FFFFFFFu, kWide))
    {
        ctx->pc = kShow;
        return sub_0033D550_0x33d550(rdram, ctx, runtime);
    }
    sub_0033D4B0_0x33d4b0(rdram, ctx, runtime);
}

// Are these the vertices of a mark or of a letter of a name on that view's map?
inline bool owns(const uint8_t *r, uint32_t vertices)
{
    if (!zoomed(r))
        return false;
    const uint32_t piece = (vertices & 0x1FFFFFFFu) - kVertices, sprites = word(r, g_page + 8u) & 0x1FFFFFFFu, names = word(r, g_page + 0x10u);
    if (sprites && piece >= sprites && piece - sprites < kSprites && (piece - sprites) % kSprite == 0u)
        return true;
    for (uint32_t i = 0; names && i < kNames; ++i)
    {
        uint32_t letter = word(r, names + i * kName + 4u) & 0x1FFFFFFFu;
        for (uint32_t n = 0; letter && n < 64u; ++n, letter = word(r, letter + 0x184u) & 0x1FFFFFFFu)
        {
            if (letter == piece)
                return true;
            uint32_t part = word(r, letter + 0x1A4u) & 0x1FFFFFFFu;
            for (uint32_t m = 0; part && m < 16u; ++m, part = word(r, part + 0x184u) & 0x1FFFFFFFu)
                if (part == piece)
                    return true;
        }
    }
    return false;
}

inline bool install(PS2Runtime &runtime, PS2Runtime::RecompiledFunction hideHook)
{
    return runtime.replaceFunction(kPlace, &place) && runtime.replaceFunction(kHide, hideHook);
}
}
