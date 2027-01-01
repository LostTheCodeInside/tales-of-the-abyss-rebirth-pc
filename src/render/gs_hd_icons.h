#pragma once
// HD button icons (PS2X_NATIVE_HD_ICONS): the port's own high-resolution art for the game's button icon textures, drawn at
// a scale above 1 in place of the 1x texture. Each icon is a PSMT4 texture of two cells (up, pressed): 64x32 (two 32x32
// cells side by side) or 64x64 (two 64x32 cells stacked). The art keeps the 1x texture's cell layout, so the game's
// texture coordinates map 1:1, and uses the same CLUT entries: every colour comes from the texture's own palette.
// Everything is drawn from vector shapes (discs, rounded rectangles, polygons, strokes) and a monoline stroke font made
// for the port, with analytic anti-aliasing; nothing is read from the game or from any other art.
#include <cstdint>
#include <string_view>
#include <vector>

namespace toa::render
{
    enum class HdIconSet : uint8_t
    {
        PlayStation,
        Xbox,
        Keyboard,
    };

    // button: Cross, Circle, Square, Triangle, L1, R1, L2, R2, L3, R3, Select, Start (0..11, the runtime's order).
    // width x height: the 1x texture (64x32, or 64x64 for Select and Start). scale: texels per 1x texel (1..8).
    // palette: the texture's 16 CLUT entries (R in the low byte, the GS's alpha in the high one). label: the key cap's
    // label (Keyboard; up to 3 characters, 1-4 = arrows up, right, down, left).
    // out: (width * scale) x (height * scale) texels in the palette's format, rows top down. False: not an icon size.
    bool paintHdIcon(uint32_t button, HdIconSet set, std::string_view label, uint32_t width, uint32_t height, uint32_t scale,
                     const uint32_t (&palette)[16], std::vector<uint32_t> &out);

    // The menu's direction pad: PSMT4 128x64, six pictures in cells of 32x32 (none lit, left + right, up, left / down, right), known by its indices (one byte a texel, hashed as
    // the button swap hashes). The same on both discs and with every button set. The same picture in clean shapes; out as above.
    inline constexpr uint64_t kDpadHash = 0x6ef0299fd5c16f05ull;
    // The marks of the Library's World Map page: PSMT4 128x64 (dot, flag, the party's ways to travel), known the same way, the same on both discs. Its own shapes smoothed, 4 texels per
    // 1x texel, in the draw's palette. Drawn where the game has them: moved to whole GS pixels a dot of two or three lost a side.
    inline constexpr uint64_t kMapMarksHash = 0xf811171eca1387adull;
    void paintMapMarks(const uint8_t *map, const uint32_t (&palette)[16], std::vector<uint32_t> &out);
    void paintHdDpad(uint32_t scale, const uint32_t (&palette)[16], std::vector<uint32_t> &out);
}
