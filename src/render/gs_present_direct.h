#pragma once
// engeve-save-1222 (PS2X_NATIVE_MERGE_DIRECT): the display merge (gs_present.hlsl) works out each circuit's frame buffer place with whole-number divisions for every output pixel. In the
// normal case that place is the output pixel plus a constant: found here once a picture by the shader's own formulas over all columns and rows, so the direct shader gives the same
// picture bit for bit. Anything else (magnification that does not match the output's step, a wrap at 2048) keeps the general shader.
#include <cstdint>

namespace toa::render
{
    struct DirectCircuit
    {
        int32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0; // the output pixels it covers (x1, y1 past the end; empty: covers none)
        int32_t dx = 0, dy = 0;                 // source pixel = output pixel + (dx, dy)
    };

    // One axis: `cells` output cells of `scale` pixels; the display from `from` with `step` units a cell; the circuit at `at`, `length` units, divisor `div`, frame offset `offset`,
    // `row` target pixels added (the frame buffer's first row).
    inline bool directAxis(uint32_t cells, uint32_t scale, int32_t from, int32_t step, int32_t at, int32_t length, int32_t div, uint32_t offset, int32_t row, int32_t &first, int32_t &end,
                           int32_t &shift)
    {
        first = end = shift = 0;
        if (div <= 0)
            return false;
        bool any = false;
        int32_t last = 0, by = 0;
        for (uint32_t i = 0; i < cells; ++i)
        {
            const int32_t r = from + static_cast<int32_t>(i) * step + step / 2;
            if (r < at || r >= at + length)
                continue;
            const int32_t place = static_cast<int32_t>((static_cast<uint32_t>((r - at) / div) + offset) & 0x7FFu), d = place - static_cast<int32_t>(i);
            if (any && (d != by || static_cast<int32_t>(i) != last + 1))
                return false;
            if (!any)
                first = static_cast<int32_t>(i);
            any = true;
            by = d;
            last = static_cast<int32_t>(i);
        }
        const int32_t s = static_cast<int32_t>(scale);
        end = any ? (last + 1) * s : 0;
        first = any ? first * s : 0;
        shift = by * s + row;
        return true;
    }

    // rect: DX, DY, DW, DH; div: MAGH | MAGV << 16, DBX | DBY << 16, first row in the target, mode; origin: x0, y0, hstep, vstep (MergeConstants). width, height: output pixels.
    inline bool directCircuit(const int32_t rect[4], const uint32_t div[4], const int32_t origin[4], uint32_t width, uint32_t height, uint32_t scale, DirectCircuit &out)
    {
        out = {};
        if ((div[3] & 1u) == 0u)
            return true; // off: covers nothing
        const uint32_t cw = (width + scale - 1u) / scale, ch = (height + scale - 1u) / scale;
        return directAxis(cw, scale, origin[0], origin[2], rect[0], rect[2], static_cast<int32_t>(div[0] & 0xFFFFu), div[1] & 0xFFFFu, 0, out.x0, out.x1, out.dx) &&
               directAxis(ch, scale, origin[1], origin[3], rect[1], rect[3], static_cast<int32_t>(div[0] >> 16), div[1] >> 16, static_cast<int32_t>(div[2]), out.y0, out.y1, out.dy);
    }
}
