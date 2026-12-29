#include "gs_hd_font.h"
#include "gs_memory.h"

#define XXH_INLINE_ALL
#define XXH_STATIC_LINKING_ONLY
#include "xxhash.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <new>

namespace toa::render
{
    namespace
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
        constexpr uint32_t kCellCount = static_cast<uint32_t>(std::size(kCells));
        constexpr uint32_t firstCell(HdFont::Sheet s) { return s == HdFont::Deco ? kDecoCells : s == HdFont::Title ? kTitleCells : s == HdFont::Panel ? kPanelCells : s == HdFont::Text ? kTextCells : s == HdFont::Box ? kLetterCells : 0u; }
        constexpr uint32_t endCell(HdFont::Sheet s) { return s == HdFont::Deco ? kCellCount : s == HdFont::Title ? kDecoCells : s == HdFont::Panel ? kTitleCells : s == HdFont::Text ? kPanelCells : s == HdFont::Box ? kTextCells : kLetterCells; }
        static_assert(kCellCount <= HdFont::kMaxCells);

        constexpr float kOutline = 1.05f, kHalo = 2.0f; // texels around a letter, around a large word's letter
        // The letters' brightness at the palette's entries 2 to 15: the outline, then steps of the letter's edge up to its inside.
        constexpr float kLevels[16] = {60.0f, 50.0f, 60.0f, 70.0f, 81.0f, 100.0f, 110.0f, 124.0f, 140.0f, 157.0f, 176.0f, 193.0f, 208.0f, 224.0f, 240.0f, 255.0f};

        // Cells that share a place (the USA and the Japanese word) have one group: the first of them. By 8x8 squares, + 1.
        struct Grid
        {
            std::array<uint8_t, (HdFont::kWidth / 8u) * (280u / 8u)> at{};
            std::array<uint8_t, HdFont::kMaxCells> group{}, next{}; // next: the next cell of the group + 1
            explicit Grid(HdFont::Sheet s)
            {
                for (uint32_t i = firstCell(s); i < endCell(s); ++i)
                {
                    const Cell &c = kCells[i];
                    group[i] = static_cast<uint8_t>(i);
                    if (c.colours.kind == Button)
                        continue; // lies over letters' places: wanted() knows it by its size
                    for (uint32_t k = firstCell(s); k < i && group[i] == i; ++k)
                        if (kCells[k].x == c.x && kCells[k].y == c.y)
                            group[i] = group[k];
                    if (group[i] != i)
                    {
                        uint32_t last = group[i];
                        while (next[last])
                            last = next[last] - 1u;
                        next[last] = static_cast<uint8_t>(i + 1u);
                    }
                    for (uint32_t y = c.y / 8u; y < (c.y + c.height + 7u) / 8u; ++y)
                        for (uint32_t x = c.x / 8u; x < std::min((c.x + c.width + 7u) / 8u, HdFont::kWidth / 8u); ++x)
                            if (uint8_t &a = at[y * (HdFont::kWidth / 8u) + x]; a == 0u)
                                a = static_cast<uint8_t>(group[i] + 1u);
                }
            }
        };
        const Grid &grid(HdFont::Sheet s)
        {
            static const Grid letters(HdFont::Letters), box(HdFont::Box), text(HdFont::Text), panel(HdFont::Panel), title(HdFont::Title), deco(HdFont::Deco);
            return s == HdFont::Deco ? deco : s == HdFont::Title ? title : s == HdFont::Panel ? panel : s == HdFont::Text ? text : s == HdFont::Box ? box : letters;
        }

        struct Point
        {
            float x, y;
        };

        // The curve through a contour's nodes as short lines: a smooth node's tangent from its neighbours, a corner's from the span alone.
        void flatten(const Range &contour, std::vector<Point> &out)
        {
            constexpr int kSteps = 8;
            const Node *n = kNodes + contour.first;
            const int count = contour.count;
            const auto at = [&](int i) { const Node &p = n[((i % count) + count) % count]; return Point{p.x / 100.0f, p.y / 100.0f}; };
            const auto length = [](Point a, Point b) { return std::max(std::hypot(b.x - a.x, b.y - a.y), 1e-6f); };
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

        // How much of each sample a cell's letters and their outline cover, `s` samples a texel.
        void cover(const Cell &cell, uint32_t s, std::vector<float> &fill, std::vector<float> &body)
        {
            const int w = static_cast<int>(cell.width * s), h = static_cast<int>(cell.height * s);
            const float out = cell.colours.kind == Word ? kHalo : kOutline, fs = static_cast<float>(s), reach = out + 1.0f / fs;
            fill.assign(static_cast<size_t>(w) * h, 0.0f);
            body.assign(static_cast<size_t>(w) * h, 0.0f);
            std::vector<float> near;
            std::vector<uint8_t> inside;
            std::vector<Point> line;
            for (uint32_t i = cell.letter; i < static_cast<uint32_t>(cell.letter + cell.letters); ++i)
            {
                const bool placed = cell.colours.kind == Name; // the title's words: letters at their places
                const uint32_t l = placed ? kPlaces[i].letter : i;
                near.assign(fill.size(), reach * reach);
                inside.assign(fill.size(), 0u);
                for (uint32_t c = kLetters[l].first; c < static_cast<uint32_t>(kLetters[l].first + kLetters[l].count); ++c)
                {
                    line.clear();
                    flatten(kContours[c], line);
                    for (Point &p : line)
                        if (placed)
                            p = {p.x * kPlaces[i].sx + kPlaces[i].x, p.y * kPlaces[i].sy + kPlaces[i].y};
                    for (size_t i = 0; i < line.size(); ++i)
                    {
                        const Point a = line[i], b = line[(i + 1) % line.size()];
                        const float dx = b.x - a.x, dy = b.y - a.y, length = dx * dx + dy * dy;
                        if (length < 1e-12f)
                            continue;
                        const int x0 = std::max(static_cast<int>(std::floor((std::min(a.x, b.x) - reach) * fs)), 0), x1 = std::min(static_cast<int>(std::ceil((std::max(a.x, b.x) + reach) * fs)), w);
                        const int y0 = std::max(static_cast<int>(std::floor((std::min(a.y, b.y) - reach) * fs)), 0), y1 = std::min(static_cast<int>(std::ceil((std::max(a.y, b.y) + reach) * fs)), h);
                        for (int y = y0; y < y1; ++y)
                        {
                            const float py = (static_cast<float>(y) + 0.5f) / fs;
                            float *row = near.data() + static_cast<size_t>(y) * w;
                            for (int x = x0; x < x1; ++x)
                            {
                                const float px = (static_cast<float>(x) + 0.5f) / fs;
                                const float t = std::clamp(((px - a.x) * dx + (py - a.y) * dy) / length, 0.0f, 1.0f);
                                const float ex = px - a.x - t * dx, ey = py - a.y - t * dy;
                                row[x] = std::min(row[x], ex * ex + ey * ey);
                            }
                            if ((a.y > py) != (b.y > py))
                            {
                                const float cross = dx * (py - a.y) / dy + a.x; // every sample left of it: in / out
                                const int end = std::clamp(static_cast<int>(std::ceil(cross * fs - 0.5f)), 0, w);
                                for (int x = 0; x < end; ++x)
                                    inside[static_cast<size_t>(y) * w + x] ^= 1u;
                            }
                        }
                    }
                }
                for (size_t i = 0; i < fill.size(); ++i)
                {
                    const float d = inside[i] ? -std::sqrt(near[i]) : std::sqrt(near[i]);
                    fill[i] = std::max(fill[i], std::clamp(0.5f - d * fs, 0.0f, 1.0f));
                    body[i] = std::max(body[i], std::clamp(0.5f - (d - out) * fs, 0.0f, 1.0f));
                }
            }
        }

        struct Colour
        {
            float c[4]; // R, G, B, the GS's alpha
        };
        // Parts of the colours, each weighted by its part and its alpha (`none`: the colour where nothing shows).
        uint32_t mix(const Colour *colours, const float *parts, int count, const Colour &none)
        {
            float sum[3] = {}, alpha = 0.0f;
            for (int i = 0; i < count; ++i)
            {
                const float a = parts[i] * colours[i].c[3];
                alpha += a;
                for (int k = 0; k < 3; ++k)
                    sum[k] += a * colours[i].c[k];
            }
            uint32_t out = static_cast<uint32_t>(std::clamp(alpha + 0.5f, 0.0f, 255.0f)) << 24u;
            for (int k = 0; k < 3; ++k)
                out |= static_cast<uint32_t>(std::clamp((alpha > 0.01f ? sum[k] / alpha : none.c[k]) + 0.5f, 0.0f, 255.0f)) << (8 * k);
            return out;
        }
    }

    namespace
    {
        // The box's shapes, in texels of their cell; `entry`: the palette entry a Frame shape takes.
        struct Shape
        {
            uint16_t x; // the cell's column in the texture
            uint8_t entry;
            uint8_t count;
            Point at[10];
        };
        constexpr Shape kShapes[] = {
            {0u, 7u, 7u, {{70.0f, 0.0f}, {72.0f, 0.0f}, {72.0f, 1.5f}, {60.4f, 63.9f}, {0.0f, 63.9f}, {0.0f, 62.0f}, {59.0f, 62.0f}}},
            {0u, 15u, 10u, {{12.0f, 0.0f}, {71.0f, 0.0f}, {59.0f, 62.2f}, {0.0f, 62.2f}, {0.0f, 60.0f}, {56.2f, 60.0f}, {67.2f, 4.0f}, {15.0f, 4.0f}, {12.0f, 19.0f}, {9.0f, 19.0f}}},
            {144u, 15u, 4u, {{9.5f, 0.0f}, {24.0f, 0.0f}, {24.0f, 46.4f}, {0.6f, 46.4f}}},
            {72u, 0u, 4u, {{13.0f, 1.0f}, {71.0f, 1.0f}, {59.4f, 62.0f}, {1.0f, 62.0f}}},
            {168u, 0u, 4u, {{8.0f, 0.0f}, {32.0f, 0.0f}, {32.0f, 40.0f}, {0.0f, 40.0f}}},
        };

        // Even noise, about -2 to 2, that comes round every 16 texels to the right: the plate's middle is one 16-texel piece in a row.
        float grain(float x, float y)
        {
            const auto at = [](uint32_t octave, uint32_t ix, uint32_t iy)
            {
                uint32_t h = (octave + 1u) * 0x9E3779B9u ^ ix * 0x85EBCA6Bu ^ iy * 0xC2B2AE35u;
                float sum = 0.0f;
                for (int i = 0; i < 4; ++i)
                {
                    h ^= h >> 15u;
                    h *= 0x2C1B3C6Du;
                    h ^= h >> 12u;
                    h *= 0x297A2D39u;
                    h ^= h >> 15u;
                    sum += static_cast<float>(h & 0xFFFFu) / 65535.0f;
                }
                return (sum - 2.0f) * 1.732f;
            };
            constexpr float kWeight[3] = {0.62f, 0.3f, 0.2f};
            float out = 0.0f;
            for (uint32_t o = 0; o < 3u; ++o)
            {
                const uint32_t perTexel2 = 2u >> o, period = o == 2u ? 8u : 16u * perTexel2; // lattice points: two a texel, one, one in two
                const float s = o == 2u ? 0.5f : static_cast<float>(perTexel2), px = x * s + 64.0f, py = y * s + 64.0f;
                const uint32_t ix = static_cast<uint32_t>(px), iy = static_cast<uint32_t>(py);
                float fx = px - static_cast<float>(ix), fy = py - static_cast<float>(iy);
                fx = fx * fx * (3.0f - 2.0f * fx);
                fy = fy * fy * (3.0f - 2.0f * fy);
                const float a = at(o, ix % period, iy), b = at(o, (ix + 1u) % period, iy), c = at(o, ix % period, iy + 1u), d = at(o, (ix + 1u) % period, iy + 1u);
                out += kWeight[o] * ((a + (b - a) * fx) * (1.0f - fy) + (c + (d - c) * fx) * fy);
            }
            return std::clamp(out, -2.0f, 2.0f);
        }

        // The banner's plate: how much of it shows at a point of its cell. It fades from its four edges inwards, faster below.
        float softPlate(float x, float y, float scale)
        {
            struct Edge
            {
                Point at, in; // a point of it, the way in
                float from, step; // the alpha on it, more per texel
            };
            constexpr Edge kEdges[4] = {
                {{20.0f, 6.0f}, {0.0f, 1.0f}, 0.0f, 0.165f},
                {{0.0f, 19.7f}, {0.53f, 0.848f}, 0.36f, 0.14f},
                {{0.0f, 20.3f}, {0.53f, -0.848f}, 0.72f, 0.1f},
                {{20.0f, 34.0f}, {0.0f, -1.0f}, 0.52f, 0.155f},
            };
            float alpha = 1.0f, in = 1.0f;
            for (const Edge &e : kEdges)
            {
                const float d = (x - e.at.x) * e.in.x + (y - e.at.y) * e.in.y;
                alpha = std::min(alpha, e.from + d * e.step);
                in = std::min(in, d * scale + 0.5f);
            }
            return std::max(alpha, 0.0f) * std::clamp(in, 0.0f, 1.0f);
        }

        // One texel of the banner's pieces; `layers`: how much each of the cell's covers.
        constexpr uint32_t kMaxLayers = 24u;
        static_assert([] { for (const Cell &c : kMenu) if (c.letters > kMaxLayers) return false; for (const Cell &c : kCells) if (c.colours.kind >= Soft && c.colours.kind != Name && c.letters > kMaxLayers) return false; return true; }());

        // The button's plate: kButton holds how light it is (palette entries, dark to light), a smooth surface over the height and over the way
        // from the middle, which is the same all along, to the left and the right end.
        uint32_t paintButton(const Colour (&pal)[16], float x, float y, float width, float height, float scale)
        {
            const float t = (y - 0.5f * height) / (0.5f * height - 1.0f), left = std::max(24.0f - x, 0.0f) / 23.0f, right = std::max(x - 32.0f, 0.0f) / 23.0f;
            float level = 0.0f, l = 1.0f, r = 1.0f;
            const float *c = kButton;
            for (uint32_t i = 0; i <= kButtonAcross; ++i, l *= left, r *= right)
                for (int side = 0; side < (i ? 2 : 1); ++side)
                {
                    float p = 1.0f, sum = 0.0f;
                    for (uint32_t j = 0; j <= kButtonDown; ++j, p *= t)
                        sum += *c++ * p;
                    level += sum * (side ? r : l);
                }
            // Entry 4 is the lower edge's own brown: not one of the fading's.
            level = std::clamp(level, 0.0f, 13.0f);
            const auto shade = [&](float at)
            {
                const uint32_t low = std::min(static_cast<uint32_t>(at), 14u), a = low == 4u ? 3u : low, b = low == 3u ? 5u : low + 1u;
                const float part = b - a == 1u ? at - static_cast<float>(a) : 0.5f * (at - static_cast<float>(a));
                const Colour two[2] = {pal[a], pal[b]};
                const float parts[2] = {1.0f - part, part};
                Colour out;
                for (int k = 0; k < 4; ++k)
                    out.c[k] = two[0].c[k] * parts[0] + two[1].c[k] * parts[1];
                return out;
            };
            Colour colour = shade(level);
            const auto over = [&](const Colour &edge, float in)
            {
                const float part = std::clamp(in * scale + 0.5f, 0.0f, 1.0f);
                for (int k = 0; k < 4; ++k)
                    colour.c[k] += (edge.c[k] - colour.c[k]) * part;
            };
            const float middle = std::abs(x - 28.0f);
            over(shade(13.0f + 2.0f * std::clamp(1.0f - middle / 16.0f, 0.0f, 1.0f)), 1.0f - y); // the light edge: above and left
            over(pal[13], 1.0f - x);
            Colour under = pal[4]; // the dark one: below and right
            const float dark = std::clamp((middle - 8.0f) / 16.0f, 0.0f, 1.0f);
            for (int k = 0; k < 4; ++k)
                under.c[k] += (pal[0].c[k] - under.c[k]) * dark;
            over(under, y - height + 1.0f);
            over(pal[0], x - width + 1.0f);
            const float all = 1.0f;
            return mix(&colour, &all, 1, colour);
        }

        uint32_t paintBanner(const Cell &cell, const Colour (&pal)[16], const std::vector<std::vector<float>> &layers, size_t at, float x, float y, float scale)
        {
            const uint8_t entries[3] = {cell.colours.dark, cell.colours.white, cell.colours.clear};
            if (cell.colours.kind == Soft)
            {
                const float part = softPlate(x, y, scale);
                return mix(&pal[entries[0]], &part, 1, pal[entries[0]]);
            }
            float parts[kMaxLayers] = {};
            Colour colours[kMaxLayers] = {};
            for (uint32_t i = 0; i < cell.letters; ++i)
            {
                for (uint32_t n = 0; n < i; ++n)
                    parts[n] *= 1.0f - layers[i][at];
                parts[i] = layers[i][at];
                colours[i] = pal[cell.colours.kind == Whole ? kMenuPaints[cell.letter - kMenuLetters + i] : cell.colours.kind == Status || cell.colours.kind == Layers ? kPaints[cell.colours.dark + i] & 15u : entries[i]];
                if (cell.colours.kind == Gold && i == 2u) // the frame's dark inside has the grain of the box's plate
                {
                    const float g = grain(x, y);
                    for (int n = 0; n < 3; ++n)
                        colours[i].c[n] = std::clamp(colours[i].c[n] + g * 0.2f * (pal[8].c[n] - pal[4].c[n]), 0.0f, 255.0f);
                }
            }
            return mix(colours, parts, static_cast<int>(cell.letters), colours[0]);
        }

        // The mean over sub x sub samples a texel.
        std::vector<float> shrink(const std::vector<float> &in, uint32_t w, uint32_t h, uint32_t sub)
        {
            std::vector<float> out(static_cast<size_t>(w) * h);
            for (uint32_t y = 0; y < h * sub; ++y)
                for (uint32_t x = 0; x < w * sub; ++x)
                    out[static_cast<size_t>(y / sub) * w + x / sub] += in[static_cast<size_t>(y) * w * sub + x];
            for (float &v : out)
                v /= static_cast<float>(sub * sub);
            return out;
        }

        void paintBox(HdFont::Sheet sheet, uint32_t across, const HdFont::Cells &have, const Colour (&pal)[16], uint32_t scale, uint32_t sub, std::vector<uint32_t> &out)
        {
            const uint32_t width = across * scale;
            const float fs = static_cast<float>(scale * sub);
            for (uint32_t i = firstCell(sheet); i < endCell(sheet); ++i)
            {
                if (!have[i])
                    continue;
                const Cell &cell = kCells[i];
                const bool banner = cell.colours.kind >= Soft;
                std::vector<std::vector<float>> layers(banner ? cell.letters : 0u);
                std::vector<float> body;
                for (uint32_t l = 0; banner && l < cell.letters; ++l)
                {
                    Cell one = cell;
                    one.letter = static_cast<uint16_t>(cell.letter + l);
                    one.letters = 1u;
                    cover(one, scale * sub, layers[l], body);
                    if ((cell.colours.kind == Status || cell.colours.kind == Layers) && kPaints[cell.colours.dark + l] & 0x80u)
                        layers[l].swap(body); // with an outline's width round it
                    layers[l] = shrink(layers[l], cell.width * scale, cell.height * scale, sub);
                }
                const int w = static_cast<int>(cell.width * scale), h = static_cast<int>(cell.height * scale), k = static_cast<int>(scale);
                const auto texel = [&](int x, int y) -> uint32_t & { return out[(static_cast<size_t>(cell.y) * scale + static_cast<size_t>(y)) * width + static_cast<size_t>(cell.x) * scale + static_cast<size_t>(x)]; };
                for (int y = 0; y < h; ++y)
                    for (int x = 0; x < w; ++x)
                    {
                        if (banner)
                        {
                            texel(x, y) = paintBanner(cell, pal, layers, static_cast<size_t>(y) * w + x, (static_cast<float>(x) + 0.5f) / static_cast<float>(scale), (static_cast<float>(y) + 0.5f) / static_cast<float>(scale), static_cast<float>(scale));
                            continue;
                        }
                        float parts[2] = {};
                        Colour colours[2] = {};
                        int count = 0;
                        for (const Shape &s : kShapes)
                        {
                            if (s.x != cell.x)
                                continue;
                            uint32_t in = 0;
                            for (uint32_t j = 0; j < sub * sub; ++j)
                            {
                                const float px = (static_cast<float>(static_cast<uint32_t>(x) * sub + j % sub) + 0.5f) / fs, py = (static_cast<float>(static_cast<uint32_t>(y) * sub + j / sub) + 0.5f) / fs;
                                bool inside = false;
                                for (uint32_t n = 0; n < s.count; ++n)
                                {
                                    const Point a = s.at[n], b = s.at[(n + 1u) % s.count];
                                    if ((a.y > py) != (b.y > py) && px < (b.x - a.x) * (py - a.y) / (b.y - a.y) + a.x)
                                        inside = !inside;
                                }
                                in += inside;
                            }
                            const float part = static_cast<float>(in) / static_cast<float>(sub * sub);
                            for (int n = 0; n < count; ++n)
                                parts[n] *= 1.0f - part; // the later shape lies over the earlier one
                            parts[count] = part;
                            colours[count] = pal[s.entry];
                            if (cell.colours.kind == Plate)
                            {
                                const float g = grain((static_cast<float>(x) + 0.5f) / static_cast<float>(scale), (static_cast<float>(y) + 0.5f) / static_cast<float>(scale));
                                for (int n = 0; n < 3; ++n)
                                    colours[count].c[n] = std::clamp(pal[9].c[n] + g * 0.5f * (pal[13].c[n] - pal[6].c[n]), 0.0f, 255.0f);
                                colours[count].c[3] = pal[9].c[3];
                            }
                            ++count;
                        }
                        texel(x, y) = mix(colours, parts, count, count ? colours[count - 1] : Colour{});
                    }
                // Its edge goes on for a texel, over what is not ours, so that a filtered edge reads no neighbour.
                const auto free = [&](int x, int y)
                {
                    const int tx = static_cast<int>(cell.x) + (x < 0 ? -1 : x / k), ty = static_cast<int>(cell.y) + (y < 0 ? -1 : y / k);
                    if (tx < 0 || ty < 0 || tx >= static_cast<int>(across) || ty >= static_cast<int>(HdFont::rows(sheet)))
                        return false;
                    for (uint32_t o = firstCell(sheet); o < endCell(sheet); ++o)
                        if (const Cell &c = kCells[o]; have[o] && tx >= c.x && tx < c.x + c.width && ty >= c.y && ty < c.y + c.height)
                            return false;
                    return true;
                };
                for (int y = -k; y < h + k; ++y)
                    for (int x = -k; x < w + k; ++x)
                        if ((x < 0 || y < 0 || x >= w || y >= h) && free(x, y))
                            texel(x, y) = texel(std::clamp(x, 0, w - 1), std::clamp(y, 0, h - 1));
            }
        }
    }

    struct HdFont::Face
    {
        enum State : uint8_t
        {
            None,
            Making,
            Uploading,
            Ready,
            Failed,
        };
        Sheet sheet = Letters;
        uint32_t width = kWidth;
        Cells have, shows; // shows: `have` and the smaller cells at the same places
        uint32_t palette[16] = {};
        uint8_t edges = 0; // Menu: kClampU, kClampV where its opposite edges differ
        uint8_t menu = 0;  // Menu: the number of its picture + 1
        uint32_t rows = 0; // of the texture, in its pictures: down to its last cell
        uint64_t used = 0;
        bool paint = false, kept = false; // kept: keep()
        struct Picture
        {
            State state = None;
            std::unique_ptr<Texture> texture;
            uint32_t row = 0;
        };
        std::array<Picture, kScales.size()> pictures;
    };

    uint32_t HdFont::cellCount() { return kLetterCells; }

    std::vector<uint32_t> HdFont::paint(Sheet sheet, const Cells &have, const uint32_t (&palette)[16], uint32_t scale, uint32_t across)
    {
        const uint32_t sub = scale <= 2u ? 4u : scale == 3u ? 3u : 2u, s = scale * sub, width = across * scale;
        std::vector<uint32_t> out(static_cast<size_t>(width) * rows(sheet) * scale, 0u);
        Colour pal[16];
        for (int i = 0; i < 16; ++i)
            for (int k = 0; k < 4; ++k)
                pal[i].c[k] = static_cast<float>((palette[i] >> (8 * k)) & 0xFFu);
        if (sheet == Box || sheet == Panel || sheet == Deco)
        {
            paintBox(sheet, across, have, pal, scale, sub, out);
            return out;
        }
        std::vector<float> fill, body;
        for (uint32_t i = firstCell(sheet); i < endCell(sheet); ++i)
        {
            if (!have[i])
                continue;
            const Cell &cell = kCells[i];
            const Colours &how = cell.colours;
            if (how.kind == Button)
            {
                for (uint32_t y = 0; y < cell.height * scale; ++y)
                    for (uint32_t x = 0; x < cell.width * scale; ++x)
                        out[(static_cast<size_t>(cell.y) * scale + y) * width + static_cast<size_t>(cell.x) * scale + x] =
                            paintButton(pal, (static_cast<float>(x) + 0.5f) / static_cast<float>(scale), (static_cast<float>(y) + 0.5f) / static_cast<float>(scale), cell.width, cell.height, static_cast<float>(scale));
                continue;
            }
            cover(cell, s, fill, body);
            const uint32_t w = cell.width * scale, h = cell.height * scale;
            for (uint32_t y = 0; y < h; ++y)
                for (uint32_t x = 0; x < w; ++x)
                {
                    float c = 0.0f, b = 0.0f;
                    for (uint32_t j = 0; j < sub; ++j)
                        for (uint32_t k = 0; k < sub; ++k)
                        {
                            const size_t at = (static_cast<size_t>(y) * sub + j) * (static_cast<size_t>(w) * sub) + static_cast<size_t>(x) * sub + k;
                            c += fill[at];
                            b += body[at];
                        }
                    c /= static_cast<float>(sub * sub);
                    b = std::max(b / static_cast<float>(sub * sub), c);
                    uint32_t texel;
                    if (how.kind == Word)
                    {
                        const Colour colours[3] = {pal[how.dark], pal[how.white], pal[how.clear]};
                        const float parts[3] = {c, b - c, 1.0f - b};
                        texel = mix(colours, parts, 3, pal[how.white]);
                    }
                    else if (how.kind == Name)
                    {
                        Colour colours[2] = {pal[how.white], pal[how.dark]};
                        const float down = how.clear ? std::clamp(((static_cast<float>(y) + 0.5f) / static_cast<float>(scale) - 4.0f) / 15.5f, 0.0f, 1.0f) : 0.0f;
                        for (int k = 0; k < 3; ++k)
                        {
                            colours[0].c[k] += down * (pal[7].c[k] - pal[15].c[k]);
                            colours[1].c[k] += down * (pal[1].c[k] - pal[3].c[k]);
                        }
                        const float parts[2] = {c, b - c};
                        texel = mix(colours, parts, 2, colours[1]);
                    }
                    else if (how.kind == Font)
                        texel = mix(&pal[how.white], &c, 1, pal[how.white]);
                    else
                    {
                        const float level = kLevels[2] + (kLevels[how.white] - kLevels[2]) * (b > 0.0f ? c / b : 0.0f);
                        uint32_t e = 2u;
                        while (e + 1u < how.white && kLevels[e + 1u] < level)
                            ++e;
                        const float t = std::clamp((level - kLevels[e]) / (kLevels[e + 1u] - kLevels[e]), 0.0f, 1.0f);
                        Colour colours[2] = {{}, pal[0]};
                        for (int k = 0; k < 4; ++k)
                            colours[0].c[k] = pal[e].c[k] + (pal[e + 1u].c[k] - pal[e].c[k]) * t;
                        const float parts[2] = {b, 1.0f - b};
                        texel = mix(colours, parts, 2, pal[2]);
                    }
                    out[(static_cast<size_t>(cell.y) * scale + y) * width + static_cast<size_t>(cell.x) * scale + x] = texel;
                }
        }
        return out;
    }

    uint32_t HdFont::wanted(Sheet sheet, const float (&x)[3], const float (&y)[3], const float (&u)[3], const float (&v)[3], uint32_t count, uint32_t targetScale, uint32_t width)
    {
        float u0 = u[0], u1 = u[0], v0 = v[0], v1 = v[0];
        for (uint32_t i = 1; i < count; ++i)
            u0 = std::min(u0, u[i]), u1 = std::max(u1, u[i]), v0 = std::min(v0, v[i]), v1 = std::max(v1, v[i]);
        const float cu = 0.5f * (u0 + u1), cv = 0.5f * (v0 + v1);
        if (!(cu >= 0.0f && cu < static_cast<float>(width) && cv >= 0.0f && cv < static_cast<float>(rows(sheet))))
            return 0u;
        const Grid &g = grid(sheet);
        // All of it inside one cell (the smallest at that place): what the draw reads past it is not known, and would be missing. The filter's
        // half texel at the edges is not counted: the game's own letters fill their cells, and it reads the neighbour there.
        constexpr float kSlack = 0.1f;
        uint32_t cell = 0u;
        const bool button = sheet == Text && std::abs(u1 - u0 - 23.0f) > 0.5f; // not a letter: they all are drawn 23 texels wide
        if (button)
        {
            const Cell &c = kCells[kButtonCell];
            if (u0 >= c.x - kSlack && v0 >= c.y - kSlack && u1 <= c.x + c.width + kSlack && v1 <= c.y + c.height + kSlack)
                cell = kButtonCell + 1u;
        }
        for (uint32_t i = button ? 0u : g.at[(static_cast<uint32_t>(cv) / 8u) * (kWidth / 8u) + static_cast<uint32_t>(cu) / 8u]; i; i = g.next[i - 1u])
        {
            const Cell &c = kCells[i - 1u];
            if (u0 >= c.x - kSlack && v0 >= c.y - kSlack && u1 <= c.x + c.width + kSlack && v1 <= c.y + c.height + kSlack &&
                (cell == 0u || c.width * c.height < kCells[cell - 1u].width * kCells[cell - 1u].height))
                cell = i;
        }
        if (cell == 0u)
            return 0u;
        // Target pixels a texel: a letter's largest side, so a number flattened in one direction keeps the other's detail; the box's smallest,
        // since a narrow piece of its border is drawn long.
        const bool drawnOver = sheet == Box || sheet == Panel || sheet == Deco;
        float most = drawnOver || button ? 1.0e6f : 0.0f;
        for (uint32_t i = 0; i < count; ++i)
            for (uint32_t k = i + 1u; k < count; ++k)
            {
                const float t = std::hypot(u[i] - u[k], v[i] - v[k]);
                if (t > 0.5f)
                {
                    const float side = std::hypot(x[i] - x[k], y[i] - y[k]) / t;
                    most = drawnOver || button ? std::min(most, side) : std::max(most, side);
                }
            }
        most *= static_cast<float>(targetScale);
        if (!(most > 1.0f && most < 1.0e5f))
            return 0u; // no larger than the game's own texels
        uint32_t scale = kScales.back();
        for (size_t i = kScales.size(); i-- > 0u;)
            if (static_cast<float>(kScales[i]) >= most * 0.95f)
                scale = kScales[i];
        return cell << 16u | scale;
    }

    uint32_t HdFont::whole(const float (&x)[3], const float (&y)[3], const float (&u)[3], const float (&v)[3], uint32_t count, uint32_t targetScale, uint32_t width, uint32_t height)
    {
        // The smallest texture (a bar's outline) is lines: squeezed along them in a short bar, they are as thick as in a long one.
        const bool lines = width == 8u && height == 8u;
        float least = lines ? 0.0f : 1.0e6f;
        for (uint32_t i = 0; i < count; ++i)
            for (uint32_t k = i + 1u; k < count; ++k)
                if (const float t = std::hypot(u[i] - u[k], v[i] - v[k]); t > 0.5f)
                {
                    const float side = std::hypot(x[i] - x[k], y[i] - y[k]) / t;
                    least = lines ? std::max(least, side) : std::min(least, side);
                }
        least *= static_cast<float>(targetScale);
        if (!(least > 1.0f && least < 1.0e5f))
            return 0u;
        uint32_t scale = kScales.back();
        for (size_t i = kScales.size(); i-- > 0u;)
            if (static_cast<float>(kScales[i]) >= least * 0.95f)
                scale = kScales[i];
        const auto inside = [&](const float (&t)[3], uint32_t size) { return std::all_of(t, t + count, [&](float c) { return c > -0.05f && c < static_cast<float>(size) + 0.05f; }); };
        return 0xFF0000u | scale | (inside(u, width) ? kClampU : 0u) | (inside(v, height) ? kClampV : 0u);
    }

    bool HdFont::menu(const Face &face) { return face.menu != 0u; }

    HdFont::Bar HdFont::bar(const Face &face)
    {
        const uint64_t hash = face.menu ? kMenu[face.menu - 1u].hash : 0u;
        return hash == 0x5720e474f2df5fd3ull ? BarStrokes : hash == 0xabeebf6d763f65f5ull ? BarEnd : hash == 0x22e013f1af5e31b5ull ? BarLines : NoBar;
    }

    uint64_t HdFont::piece(const float (&u)[3], const float (&v)[3], uint32_t count, uint32_t width, uint32_t height)
    {
        const auto range = [&](const float (&t)[3], uint32_t size) -> uint32_t {
            const auto [least, most] = std::minmax_element(t, t + count);
            const float a = std::round(*least), b = std::round(*most);
            if (std::fabs(*least - a) > 0.05f || std::fabs(*most - b) > 0.05f || a < 0.0f || b > static_cast<float>(size) || b - a < 1.0f || b - a >= static_cast<float>(size))
                return 0u;
            return (static_cast<uint32_t>(a) + 1u) | static_cast<uint32_t>(b) << 16u; // the last texel is b - 1
        };
        return range(u, width) | static_cast<uint64_t>(range(v, height)) << 32u;
    }

    uint32_t HdFont::kind(const Face &face, uint32_t want)
    {
        return face.sheet == Box && part(want) == StatusIcon ? 8u : face.sheet == Deco && face.width == 64u ? 7u : static_cast<uint32_t>(face.sheet);
    }

    bool HdFont::dialogue(const Face &face) { return face.sheet == Text && !face.have[kButtonCell]; } // the plate of a button is no letter

    uint32_t HdFont::has(const Face &face, uint32_t want)
    {
        const uint32_t box = (want >> 16u) & 0xFFu, font = want >> 24u;
        if (face.menu)
            return font == 0xFFu ? (want >> 8u) & (kScaleBits | face.edges) : 0u;
        return box && face.shows[box - 1u] ? want & 0xFFu : font && font != 0xFFu && face.shows[font - 1u] ? (want >> 8u) & 0xFFu : 0u;
    }

    HdFont::Part HdFont::part(uint32_t want)
    {
        const uint32_t cell = (want >> 16u) & 0xFFu;
        const Kind kind = cell ? kCells[cell - 1u].colours.kind : Ramp;
        return kind == Frame || kind == Plate ? BattleBox : kind == Status ? StatusIcon : Other;
    }

    HdFont::HdFont(Device &device, bool wait) : m_device(device), m_wait(wait)
    {
        grid(Letters);
        m_looks.reserve(32);
        m_thread = std::thread([this] { work(); });
    }

    HdFont::~HdFont()
    {
        {
            const std::lock_guard lock(m_mutex);
            m_stop = true;
        }
        m_wake.notify_all();
        m_thread.join();
    }

    void HdFont::work()
    {
        std::unique_lock lock(m_mutex);
        for (;;)
        {
            m_busy = false;
            m_idle.notify_all();
            m_wake.wait(lock, [this] { return m_stop || !m_jobs.empty() || !m_ahead.empty(); });
            if (m_stop)
                return;
            if (m_jobs.empty()) // nothing waits: one of the menus' shapes
            {
                const uint16_t key = m_ahead.back();
                m_ahead.pop_back();
                lock.unlock();
                try
                {
                    if (!m_shapes.count(key))
                        m_shapes.emplace(key, shapeMenu(static_cast<uint8_t>(key & 0xFFu), kScales[key >> 8u]));
                }
                catch (const std::bad_alloc &)
                {
                }
                lock.lock();
                continue;
            }
            Job job = std::move(m_jobs.front());
            m_jobs.erase(m_jobs.begin());
            m_busy = true;
            lock.unlock();
            const auto from = std::chrono::steady_clock::now();
            try
            {
                const auto ready = m_shapes.find(static_cast<uint16_t>(job.size << 8u | job.face->menu));
                job.texels = job.face->menu ? paintMenu(job.face->menu, ready != m_shapes.end() ? ready->second : shapeMenu(job.face->menu, kScales[job.size]), job.face->palette)
                                            : paint(job.face->sheet, job.face->have, job.face->palette, kScales[job.size], job.face->width); // both are set before the job is
                job.texels.resize(static_cast<size_t>(job.face->width) * job.face->rows * kScales[job.size] * kScales[job.size]);
            }
            catch (const std::bad_alloc &)
            {
                job.texels.clear(); // the game's own letters stay
            }
            const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - from).count();
            lock.lock();
            m_workUs += static_cast<uint64_t>(us);
            m_done.push_back(std::move(job));
        }
    }

    std::bitset<512> HdFont::pages(const GSTex0Reg &tex0)
    {
        std::bitset<512> out;
        const size_t base = static_cast<size_t>(tex0.tbp0) * 256u, end = base + readBytes(tex0);
        for (size_t page = base / 8192u; page * 8192u < end && page < out.size(); ++page)
            out.set(page);
        return out;
    }

    // The texture is one cell. Textures of this size are many: two texels are read first.
    HdFont::Cells HdFont::panel(const GSMemory &memory, const GSTex0Reg &tex0)
    {
        Cells out;
        const auto at = [&](uint32_t x, uint32_t y) { return memory.read(GS_PSM_T4, tex0.tbp0, tex0.tbw, x, y) & 0xFu; };
        if (static_cast<size_t>(tex0.tbp0) * 256u + readBytes(tex0) > GSMemory::kSize || at(1u, 28u) != 1u || at(1u, 0u) != 12u)
            return out;
        for (uint32_t i = firstCell(Panel); i < endCell(Panel); ++i)
        {
            const Cell &c = kCells[i];
            if (c.width != width(tex0))
                continue;
            uint64_t h = 0xcbf29ce484222325ull;
            for (uint32_t y = 0; y < c.height; ++y)
                for (uint32_t x = 0; x < c.width; ++x)
                    h = (h ^ at(x, y)) * 0x100000001b3ull;
            out[i] = h == c.hash;
        }
        return out;
    }

    const HdFont::Cells &HdFont::look(const GSMemory &memory, const GSTex0Reg &tex0)
    {
        static const Cells none;
        const Sheet s = sheet(tex0);
        const size_t kBytes = readBytes(tex0);
        const size_t base = static_cast<size_t>(tex0.tbp0) * 256u;
        if (base + kBytes > GSMemory::kSize)
            return none;
        const auto from = std::chrono::steady_clock::now();
        ++m_stats.looked;
        const uint64_t hash = XXH3_64bits(memory.data() + base, kBytes) ^ (tex0.tbp0 & 31u) ^ (s == Box ? 32u : s == Title ? 64u : 0u); // inside a page the blocks go round differently
        for (const Look &l : m_looks)
            if (l.hash == hash)
                return l.have;
        ++m_stats.looks;
        Look l;
        l.hash = hash;
        if (s == Title) // the texture is one cell
        {
            uint64_t h = 0xcbf29ce484222325ull;
            for (uint32_t y = 0; y < rows(s); ++y)
                for (uint32_t x = 0; x < width(tex0); ++x)
                    h = (h ^ (memory.read(GS_PSM_T4, tex0.tbp0, tex0.tbw, x, y) & 0xFu)) * 0x100000001b3ull;
            for (uint32_t i = firstCell(s); i < endCell(s); ++i)
                l.have[i] = h == kCells[i].hash;
        }
        // The smallest piece of the box first: no box without it. Without it this may be one of the font's two pages.
        for (uint32_t i = firstCell(s); s != Title && i < (s == Box ? kPanelCells : endCell(s)); ++i)
        {
            const Cell &c = kCells[i];
            uint64_t h = 0xcbf29ce484222325ull;
            for (uint32_t y = 0; y < c.height; ++y)
                for (uint32_t x = 0; x < c.width; ++x)
                    h = (h ^ (memory.read(GS_PSM_T4, tex0.tbp0, tex0.tbw, c.x + x, c.y + y) & 0xFu)) * 0x100000001b3ull;
            l.have[i] = h == c.hash;
            if (s == Box && i == kLetterCells && !l.have[i])
                i = kTextCells - 1u;
            else if (s == Box && i + 1u == kTextCells && l.have[kLetterCells])
                break; // the box's texture
        }
        m_stats.lookUs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - from).count());
        if (m_looks.size() < 32u)
            return m_looks.emplace_back(l).have;
        m_lookNext = (m_lookNext + 1u) % m_looks.size();
        return (m_looks[m_lookNext] = l).have;
    }

    // One cell a texture. Textures of these sizes are many: two texels of each cell are read first.
    HdFont::Cells HdFont::deco(const GSMemory &memory, const GSTex0Reg &tex0)
    {
        Cells out;
        if (static_cast<size_t>(tex0.tbp0) * 256u + readBytes(tex0) > GSMemory::kSize)
            return out;
        const auto at = [&](uint32_t x, uint32_t y) { return memory.read(GS_PSM_T4, tex0.tbp0, tex0.tbw, x, y) & 0xFu; };
        for (uint32_t i = firstCell(Deco); i < endCell(Deco); ++i)
        {
            const Cell &c = kCells[i];
            const bool label = c.y != 0u; // "New"
            if (label != ((tex0.th & 15u) == 7u) || (!label && c.width != std::min(width(tex0), 88u)) || (label ? at(3u, 88u) != 4u || at(1u, 88u) != 12u : at(5u, 35u) != 15u || at(5u, 2u) != 12u))
                continue;
            uint64_t h = 0xcbf29ce484222325ull;
            for (uint32_t y = 0; y < c.height; ++y)
                for (uint32_t x = 0; x < c.width; ++x)
                    h = (h ^ at(c.x + x, c.y + y)) * 0x100000001b3ull;
            out[i] = h == c.hash;
        }
        return out;
    }

    // The texture is one picture. Textures of these sizes are many: a few texels are read first (kMenuTexels: x, y, index).
    uint8_t HdFont::menu(const GSMemory &memory, const GSTex0Reg &tex0, const uint32_t (&palette)[16])
    {
        if (static_cast<size_t>(tex0.tbp0) * 256u + menuBytes(tex0) > GSMemory::kSize)
            return 0u;
        const auto at = [&](uint32_t x, uint32_t y) { return memory.read(GS_PSM_T4, tex0.tbp0, tex0.tbw, x, y) & 0xFu; };
        uint64_t hash = 0;
        for (uint32_t i = 0; i < std::size(kMenu); ++i)
        {
            const Cell &c = kMenu[i];
            if (c.width != width(tex0) || c.height != height(tex0) ||
                !std::all_of(std::begin(kMenuTexels[i]), std::end(kMenuTexels[i]), [&](const auto &t) { return at(t[0], t[1]) == t[2]; }))
                continue;
            if (!hash)
            {
                hash = 0xcbf29ce484222325ull;
                for (uint32_t y = 0; y < c.height; ++y)
                    for (uint32_t x = 0; x < c.width; ++x)
                        hash = (hash ^ at(x, y)) * 0x100000001b3ull;
            }
            if (hash != c.hash)
                continue;
            // Another palette can bring out another picture in the same texels (the icons' three are told apart by their layers' entries).
            for (uint32_t k = 0; k < 16u; ++k)
                if ((kMenuClear[i] >> k & 1u) && palette[k] >> 24u)
                    return 0u;
            return static_cast<uint8_t>(i + 1u);
        }
        return 0u;
    }

    HdFont::Shapes HdFont::shapeMenu(uint8_t number, uint32_t scale)
    {
        const Cell &cell = kMenu[number - 1u];
        const uint32_t sub = scale <= 2u ? 4u : scale == 3u ? 3u : 2u, w = cell.width * scale, h = cell.height * scale;
        std::vector<std::vector<float>> layers(cell.letters);
        std::vector<float> body;
        for (uint32_t l = 0; l < cell.letters; ++l)
        {
            Cell one = cell;
            one.letter = static_cast<uint16_t>(cell.letter + l);
            one.letters = 1u;
            cover(one, scale * sub, layers[l], body);
            layers[l] = shrink(layers[l], w, h, sub);
        }
        Shapes out;
        out.count.resize(static_cast<size_t>(w) * h);
        for (size_t at = 0; at < out.count.size(); ++at)
        {
            float parts[kMaxLayers] = {};
            for (uint32_t i = 0; i < cell.letters; ++i)
                if (const float over = layers[i][at]; over > 0.0f)
                {
                    for (uint32_t n = 0; n < i; ++n)
                        parts[n] *= 1.0f - over;
                    parts[i] = over;
                }
            for (uint32_t i = 0; i < cell.letters; ++i)
                if (parts[i] > 0.0f)
                {
                    ++out.count[at];
                    out.layer.push_back(static_cast<uint8_t>(i));
                    out.part.push_back(parts[i]);
                }
        }
        out.layer.shrink_to_fit();
        out.part.shrink_to_fit();
        return out;
    }

    std::vector<uint32_t> HdFont::paintMenu(uint8_t number, const Shapes &shapes, const uint32_t (&palette)[16])
    {
        const Cell &cell = kMenu[number - 1u];
        Colour of[kMaxLayers] = {}; // a layer's
        for (uint32_t i = 0; i < cell.letters; ++i)
            for (int k = 0; k < 4; ++k)
                of[i].c[k] = static_cast<float>((palette[kMenuPaints[cell.letter - kMenuLetters + i] & 15u] >> (8 * k)) & 0xFFu);
        std::vector<uint32_t> out(shapes.count.size());
        size_t next = 0;
        for (size_t at = 0; at < out.size(); ++at)
        {
            Colour colours[kMaxLayers];
            const uint32_t count = shapes.count[at];
            for (uint32_t i = 0; i < count; ++i)
                colours[i] = of[shapes.layer[next + i]];
            out[at] = mix(colours, shapes.part.data() + next, static_cast<int>(count), of[0]);
            next += count;
        }
        return out;
    }

    std::shared_ptr<HdFont::Face> HdFont::face(Sheet s, const Cells &have, const uint32_t (&palette)[16], uint32_t width)
    {
        auto f = std::make_shared<Face>();
        f->sheet = s;
        f->width = width;
        f->have = have;
        for (uint32_t i = 0; i < kCellCount; ++i)
            if (have[i])
                f->rows = std::max(f->rows, std::min(kCells[i].y + kCells[i].height + 1u, rows(s)));
        for (uint32_t i = 0; i < kCellCount; ++i)
            if (have[i])
                for (uint32_t k = grid(s).group[i] + 1u; k; k = grid(s).next[k - 1u]) // a smaller one at its place lies in it
                    if (kCells[k - 1u].width <= kCells[i].width && kCells[k - 1u].height <= kCells[i].height)
                        f->shows.set(k - 1u);
        std::copy(std::begin(palette), std::end(palette), std::begin(f->palette));
        return f;
    }

    // The dialogue font's two pages in the one palette the game has for them (white, denser from entry to entry; the text's colour is its
    // draws'), at the size its letters are read at: made now and never dropped, so no text is drawn with the game's letters first.
    void HdFont::keep(uint32_t targetScale)
    {
        if (targetScale < 2u)
            return;
        m_kept = 0u;
        while (m_kept + 1u < kScales.size() && kScales[m_kept] < targetScale)
            ++m_kept;
        uint32_t palette[16] = {0x00FFFFFFu, 0x1DFFFFFFu, 0x40FFFFFFu, 0x78FFFFFFu};
        std::fill(std::begin(palette) + 4, std::end(palette), 0x80000000u);
        // Its cells in the list: the letters' page, then the page of the marks, top to bottom.
        uint32_t marks = kButtonCell - 1u;
        while (kCells[marks].y * kWidth + kCells[marks].x > kCells[marks - 1u].y * kWidth + kCells[marks - 1u].x)
            --marks;
        for (uint32_t page = 0; page < 2u; ++page)
        {
            Cells have;
            for (uint32_t i = page ? marks : kTextCells; i < (page ? static_cast<uint32_t>(kButtonCell) : marks); ++i)
                have.set(i);
            const auto f = face(Text, have, palette, kWidth);
            f->kept = f->paint = true;
            m_faces.push_back(f);
            ++m_stats.faces;
            f->pictures[m_kept].state = Face::Making;
            const std::lock_guard lock(m_mutex);
            m_jobs.push_back({f, static_cast<uint32_t>(m_kept), {}});
        }
        if (!m_wait)
        {
            // At this size, and at the next smaller one: 16:9 draws them narrower. The largest pictures (icons, stamps) first: they take the longest.
            std::vector<uint16_t> ahead;
            for (size_t i = 0; i < std::size(kMenu); ++i)
                for (size_t size = m_kept; size + 2u > m_kept && size < kScales.size(); --size)
                    ahead.push_back(static_cast<uint16_t>(size << 8u | (i + 1u)));
            const auto cost = [](uint16_t key) { const Cell &c = kMenu[(key & 0xFFu) - 1u]; return static_cast<uint32_t>(c.width) * c.height * c.letters; };
            std::stable_sort(ahead.begin(), ahead.end(), [&](uint16_t a, uint16_t b) { return cost(a) < cost(b); });
            const std::lock_guard lock(m_mutex);
            m_ahead = std::move(ahead);
        }
        m_wake.notify_one();
    }

    std::shared_ptr<HdFont::Face> HdFont::find(const GSMemory &memory, const GSTex0Reg &tex0, const uint32_t (&palette)[16], uint64_t field)
    {
        Sheet s = sheet(tex0);
        Cells have = s == Menu ? Cells{} : s == Panel ? panel(memory, tex0) : s == Deco ? deco(memory, tex0) : look(memory, tex0);
        const auto whole = [&]() -> std::shared_ptr<Face> {
            const uint8_t number = menu(memory, tex0, palette);
            if (!number)
                return nullptr;
            for (const auto &f : m_faces)
                if (f->menu == number && std::equal(std::begin(palette), std::end(palette), std::begin(f->palette)))
                {
                    f->used = field;
                    return f;
                }
            auto f = std::make_shared<Face>();
            f->sheet = Menu;
            f->menu = number;
            f->width = width(tex0);
            f->rows = height(tex0); // all of it: it may repeat
            const auto differ = [&](uint32_t length, bool columns) {
                uint32_t n = 0;
                for (uint32_t i = 0; i < length; ++i)
                {
                    const auto full = [&](uint32_t x, uint32_t y) { return palette[memory.read(GS_PSM_T4, tex0.tbp0, tex0.tbw, x, y) & 0xFu] >> 24u >= 64u; };
                    n += columns ? full(0u, i) != full(f->width - 1u, i) : full(i, 0u) != full(i, f->rows - 1u);
                }
                return n * 8u > length;
            };
            f->edges = static_cast<uint8_t>((differ(f->rows, true) ? kClampU : 0u) | (differ(f->width, false) ? kClampV : 0u));
            std::copy(std::begin(palette), std::end(palette), std::begin(f->palette));
            f->used = field;
            m_faces.push_back(f);
            ++m_stats.faces;
            f->paint = admit(field);
            return f;
        };
        if (have.none() && menuSize(tex0))
            return whole();
        if (s == Box && have.any() && !have[kLetterCells])
            s = Text;
        if (s == Box)
        {
            // The texture is drawn with one palette for the border and one for the inside (and others for its icons): known by what they leave clear.
            const auto alpha = [&](uint32_t i) { return palette[i] >> 24u; };
            const bool frame = alpha(7) == 128u && alpha(10) == 0u && alpha(12) == 0u && alpha(15) == 128u, plate = alpha(1) == 0u && alpha(6) == 128u && alpha(9) == 128u && alpha(13) == 128u;
            // The banner's: the plate's is one colour, denser from entry to entry; the frame's and the icons' have clear and half clear ones.
            bool soft = alpha(0) == 0u;
            for (uint32_t i = 1; i < 16u; ++i)
                soft = soft && alpha(i) > alpha(i - 1u) && (palette[i] & 0xFFFFFFu) == (palette[0] & 0xFFFFFFu);
            const bool gold = alpha(0) == 0u && alpha(2) == 0u && alpha(6) == 128u && alpha(13) > 100u && alpha(14) > 0u && alpha(14) < 100u && alpha(15) > 100u;
            const bool icon = alpha(0) == 0u && alpha(7) == 0u && alpha(5) == 128u && alpha(9) == 128u && alpha(10) > 0u && alpha(10) < 100u && alpha(15) == 128u;
            const bool is[] = {false, false, frame && !plate, plate && !frame, soft, gold, icon && !gold}; // by Kind
            const auto tile = [&](uint32_t i) { return palette[kCells[i].colours.white] & 0xFFFFFFu; }; // the sword has no tile's colour: its edge's
            for (uint32_t i = kLetterCells; i < kTextCells; ++i)
                have[i] = have[i] && (kCells[i].colours.kind == Status ? (tile(i) == kStatusTile || tile(i) == kStatusEdge) && alpha(0) == 0u : is[kCells[i].colours.kind]);
        }
        else if (s == Panel)
        {
            if (palette[12] >> 24u != 0u || palette[1] >> 24u < 100u || palette[4] >> 24u != 128u || palette[15] >> 24u != 128u)
                have.reset(); // not the plates' own colours
        }
        else if (s == Title)
        {
            if (palette[0] >> 24u != 0u || palette[1] >> 24u != 128u || palette[15] >> 24u != 128u)
                have.reset();
        }
        else if (s == Deco)
        {
            const auto alpha = [&](uint32_t i) { return palette[i] >> 24u; };
            const bool label = alpha(0) == 0u && alpha(3) > 100u && alpha(4) == 128u && alpha(12) == 128u, line = alpha(12) == 0u && alpha(3) == 128u && alpha(6) == 128u && alpha(15) == 128u;
            for (uint32_t i = kDecoCells; i < kCellCount; ++i)
                have[i] = have[i] && (kCells[i].y ? label : line);
        }
        else if (s == Text)
        {
            const bool letters = palette[0] >> 24u == 0u && palette[3] >> 24u > palette[1] >> 24u;
            const bool button = std::all_of(std::begin(palette), std::end(palette), [](uint32_t c) { return c >> 24u == 128u; });
            for (uint32_t i = kTextCells; i < kPanelCells; ++i)
                have[i] = have[i] && (i == kButtonCell ? button : letters);
        }
        if (have.none())
            return s == Deco && menuSize(tex0) ? whole() : nullptr; // "New" shares its texture with the stamps, which have other palettes
        for (const auto &f : m_faces)
            if (f->sheet == s && f->have == have && std::equal(std::begin(palette), std::end(palette), std::begin(f->palette)))
            {
                f->used = field;
                return f;
            }
        auto f = face(s, have, palette, s >= Panel ? width(tex0) : kWidth);
        f->used = field;
        m_faces.push_back(f);
        ++m_stats.faces;
        f->paint = s != Text && admit(field); // the font: when the banner first draws with it
        return f;
    }

    // A palette that is another one every few fields (a colour cycle) gets no pictures: at most kNewFaces in two seconds.
    bool HdFont::admit(uint64_t field)
    {
        if (field - m_newSince >= 120u)
            m_newSince = field, m_newFaces = 0u;
        return m_newFaces < kNewFaces && ++m_newFaces != 0u;
    }

    const Texture *HdFont::picture(const std::shared_ptr<Face> &face, uint32_t &scale, uint64_t field)
    {
        face->used = field;
        if (!face->paint)
            face->paint = admit(field); // one too many when it came, and still drawn
        size_t want = 0;
        while (want + 1u < kScales.size() && kScales[want] < scale)
            ++want;
        if (face->paint && face->pictures[want].state == Face::None)
        {
            face->pictures[want].state = Face::Making;
            {
                const std::lock_guard lock(m_mutex);
                m_jobs.push_back({face, static_cast<uint32_t>(want), {}});
            }
            m_wake.notify_one();
        }
        // keep()'s are there long before the first text, which may want another size; one that comes sooner waits for them (once).
        const Face::State state = face->pictures[m_wait ? want : m_kept].state;
        if ((m_wait || face->kept) && (state == Face::Making || state == Face::Uploading))
        {
            {
                std::unique_lock lock(m_mutex);
                m_idle.wait(lock, [this] { return m_jobs.empty() && !m_busy; });
            }
            std::vector<std::unique_ptr<Texture>> none;
            upload(none, SIZE_MAX);
        }
        // Larger ones first, then smaller ones: until the wanted one is there.
        for (size_t i = want; i < kScales.size(); ++i)
            if (face->pictures[i].state == Face::Ready)
            {
                scale = kScales[i];
                return face->pictures[i].texture.get();
            }
        for (size_t i = want; i-- > 0u;)
            if (face->pictures[i].state == Face::Ready)
            {
                scale = kScales[i];
                return face->pictures[i].texture.get();
            }
        return nullptr;
    }

    void HdFont::upload(std::vector<std::unique_ptr<Texture>> &retired, size_t budget)
    {
        {
            const std::lock_guard lock(m_mutex);
            for (Job &j : m_done)
                m_uploads.push_back(std::move(j));
            m_done.clear();
            m_stats.workUs = m_workUs;
        }
        while (!m_uploads.empty() && budget)
        {
            Job &j = m_uploads.front();
            Face::Picture &p = j.face->pictures[j.size];
            const uint32_t w = j.face->width * kScales[j.size], h = j.face->rows * kScales[j.size];
            const size_t rowBytes = static_cast<size_t>(w) * 4u;
            bool ok = !j.texels.empty();
            if (ok && p.state == Face::Making)
            {
                p.texture = m_device.beginTextureLevels(w, h, 1u);
                p.state = Face::Uploading;
                if (!p.texture) // a device without it
                {
                    p.texture = m_device.createTexture(w, h, j.texels.data());
                    p.row = h;
                    ok = p.texture != nullptr;
                }
                if (ok)
                {
                    m_stats.bytes += rowBytes * h;
                    m_stats.peak = std::max(m_stats.peak, m_stats.bytes);
                }
            }
            if (ok && p.row < h)
            {
                const uint32_t rows = std::min(h - p.row, static_cast<uint32_t>(std::min<size_t>(std::max<size_t>(budget / rowBytes, 1u), h)));
                ok = m_device.uploadRows(*p.texture, 0u, p.row, rows, j.texels.data() + static_cast<size_t>(p.row) * w);
                if (!ok)
                    m_stats.bytes -= rowBytes * h;
                p.row += rows;
                budget -= std::min(budget, rows * rowBytes);
            }
            if (!ok)
            {
                if (p.texture)
                    retired.push_back(std::move(p.texture)); // rows of it may be on their way
                p.state = Face::Failed;
                ++m_stats.failed;
            }
            else if (p.row >= h)
            {
                p.state = Face::Ready;
                ++m_stats.made;
            }
            else
                break; // the budget is used
            m_uploads.erase(m_uploads.begin());
        }
    }

    void HdFont::endField(uint64_t field, std::vector<std::unique_ptr<Texture>> &retired)
    {
        if (field == m_field)
            return;
        m_field = field;
        upload(retired, 3u << 20u);
        if (field % 60u)
            return;
        // A palette not drawn for ten seconds, and the longest unused ones over the budget. A texture slot may still hold the face: it is
        // looked up again by its pictures' absence (picture() makes them anew).
        std::sort(m_faces.begin(), m_faces.end(), [](const auto &a, const auto &b) { return a->used < b->used; });
        for (auto it = m_faces.begin(); it != m_faces.end();)
        {
            Face &f = **it;
            const bool going = std::any_of(f.pictures.begin(), f.pictures.end(), [](const Face::Picture &p) { return p.state == Face::Making || p.state == Face::Uploading; });
            if (going || field - f.used < 60u || (field - f.used < 600u && f.paint && m_stats.bytes <= kBudget))
            {
                ++it;
                continue;
            }
            for (size_t i = 0; i < kScales.size(); ++i)
            {
                if (f.kept && i == m_kept)
                    continue; // keep()
                Face::Picture &p = f.pictures[i];
                if (p.texture)
                {
                    m_stats.bytes -= static_cast<size_t>(f.width) * f.rows * kScales[i] * kScales[i] * 4u;
                    ++m_stats.dropped;
                    retired.push_back(std::move(p.texture));
                }
                p = {};
            }
            // Kept while a slot has it (picture() may be asked for again), so that its memory is counted here.
            it = it->use_count() == 1 && !f.kept ? m_faces.erase(it) : it + 1;
        }
    }

    HdFont::Stats HdFont::stats()
    {
        const std::lock_guard lock(m_mutex);
        m_stats.workUs = m_workUs;
        return m_stats;
    }
}
