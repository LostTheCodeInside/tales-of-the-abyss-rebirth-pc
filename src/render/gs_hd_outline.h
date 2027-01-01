#pragma once

// CPU-only curves shared by the HD renderer and the boot notice.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string_view>
#include <vector>

namespace toa::render::hd_outline
{
    struct Node
    {
        int16_t x, y;
        uint8_t corner;
    };
    struct Range
    {
        uint16_t first, count;
    };
    struct Place // a letter in a word of the title
    {
        float sx, sy, x, y;
        uint16_t letter;
    };
    // How a cell takes its colours from the palette. Ramp (the letters): 2 is the dark outline, the letter goes on from there up to
    // `white`, 0 is outside. Word (the large words): `dark` letters in a halo of `white`, outside `clear`.
    enum Kind : uint8_t
    {
        Ramp,
        Word,
        Frame, // the box's border, opaque: its light and dark brown
        Plate, // the box's inside: an even fine grain round the palette's middle brown
        Soft,  // the banner's plate: one colour, its edges fading as the game's do
        Gold,  // the banner's frame and an arte's icon: its letters are layers, each over the one before, in the palette entries
        Icon,  // dark, white, clear
        Status, // a status icon: its layers' entries from kPaints[dark] on, `white` is its tile's
        Font,   // the dialogue font: `white`, 0 is outside
        Panel,  // the plates behind the results' numbers: as Icon, from textures of their own
        Name,   // a word of the title: `dark` round it, `white` in it, `clear` 1: both run from the top (3, 15) to the bottom (1, 7)
        Layers, // as Status, but not an icon: also a layer of the menu's "New" and of the ornament round a place's name
        Whole,  // a small texture of the menus: as Status, its layers' entries from kMenuPaints on
        Button, // the plate of a button on the results screen: an even fading inside a light and a dark edge (kButton)
    };
    struct Colours
    {
        Kind kind;
        uint8_t dark, white, clear;
    };
    struct Cell
    {
        uint64_t hash;
        uint16_t x, y, width, height;
        Colours colours;
        uint16_t letter, letters;
    };
#include "gs_hd_font_data.inc"

    struct Point
    {
        float x, y;
    };

    // The curve through a contour's nodes as short lines: a smooth node's tangent from its neighbours, a corner's from the span alone.
    inline void flatten(const Range &contour, std::vector<Point> &out)
    {
        constexpr int kSteps = 8;
        const Node *n = kNodes + contour.first;
        const int count = contour.count;
        const auto at = [&](int i) { const Node &p = n[((i % count) + count) % count]; return Point{p.x / 100.0f, p.y / 100.0f}; };
        const auto length = [](Point a, Point b) { return (std::max)(std::hypot(b.x - a.x, b.y - a.y), 1e-6f); };
        for (int i = 0; i < count; ++i)
        {
            const Point a = at(i), b = at(i + 1);
            const bool smoothA = !n[i].corner, smoothB = !n[(i + 1) % count].corner;
            if (!smoothA && !smoothB)
            {
                out.push_back(a);
                continue;
            }
            const float l = length(a, b);
            const auto tangent = [&](Point p, Point q, Point r)
            {
                const float d1 = length(p, q), d2 = length(q, r), w1 = d2 / (d1 * (d1 + d2)) * l, w2 = d1 / (d2 * (d1 + d2)) * l;
                return Point{(q.x - p.x) * w1 + (r.x - q.x) * w2, (q.y - p.y) * w1 + (r.y - q.y) * w2};
            };
            Point ma{}, mb{};
            if (smoothA)
                ma = tangent(at(i - 1), a, b);
            if (smoothB)
                mb = tangent(a, b, at(i + 2));
            if (!smoothA)
                ma = {1.5f * (b.x - a.x) - 0.5f * mb.x, 1.5f * (b.y - a.y) - 0.5f * mb.y};
            if (!smoothB)
                mb = {1.5f * (b.x - a.x) - 0.5f * ma.x, 1.5f * (b.y - a.y) - 0.5f * ma.y};
            for (int k = 0; k < kSteps; ++k)
            {
                const float t = static_cast<float>(k) / kSteps, t2 = t * t, t3 = t2 * t;
                const float ha = 2.0f * t3 - 3.0f * t2 + 1.0f, ta = t3 - 2.0f * t2 + t, hb = 3.0f * t2 - 2.0f * t3, tb = t3 - t2;
                out.push_back({ha * a.x + ta * ma.x + hb * b.x + tb * mb.x, ha * a.y + ta * ma.y + hb * b.y + tb * mb.y});
            }
        }
    }

    // Order of the 24 x 24 dialogue cells. The first cell is the lowercase e.
    inline const Range *letter(uint32_t cp)
    {
        using namespace std::literals;
        constexpr std::string_view order = "e0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdfghijklmnopqrstuvwxyz,.:?!-/\"()+\0'%&"sv;
        static_assert(order.size() + kTextCells + 1 == kPanelCells);
        const auto i = cp && cp < 128 ? order.find(char(cp)) : order.npos;
        return i == order.npos ? nullptr : &kLetters[kCells[kTextCells + i].letter];
    }
}
