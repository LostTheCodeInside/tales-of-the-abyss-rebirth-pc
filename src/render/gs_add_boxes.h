#pragma once

#include "render_device.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

// addbox-1225 (PS2X_NATIVE_ADD_BOX, on by default; 0 = as before): the haze of the world map is some 300 large turned quads of one picture whose rim is too
// dark to change a pixel. gs_draw.hlsl's tooWeak ends those pixels, but each of them still costs the card its test. Here the CPU finds, for each large
// triangle, the screen box round the part of the picture that can add something with its colour, and the triangle is drawn with that box as its scissor:
// the same triangle, so every pixel that is left gets exactly the values it had. A pixel outside the box adds nothing:
// - AddTable holds for each cell the largest colour x alpha within 2 texels of it, over the picture's edges too: more than any filter reads of a picture drawn
//   larger than itself (the test on `step`, as tooWeak has it);
// - the box holds the convex hull of all cells that reach the limit, one GS pixel and more to spare on each side, which is far above the card's rounding;
// - only triangles of one colour and one Q, within one repeat of the picture, are looked at. Everything else is drawn as before.
namespace toa::render
{
    // What Texture::bounds holds, for the CPU; it lives and dies with that texture.
    struct AddTable
    {
        static constexpr uint32_t kLimit = 1u << 21; // gs_draw.hlsl's tooWeak: colour x alpha x cell below this adds nothing
        uint32_t cellsX = 0, cellsY = 0, shiftX = 0, shiftY = 0; // cells of 1 << shift texels
        std::vector<uint32_t> cells;

        using Hull = std::vector<std::array<float, 2>>; // in texels; empty: nothing reaches the limit
        // The hull of the cells that can add something with a vertex colour x alpha of `weight` (rounded up to 5 bits: few hulls for a fading picture).
        const Hull &hull(uint32_t weight)
        {
            uint32_t drop = 0;
            while ((weight >> drop) > 31u)
                ++drop;
            weight = ((weight + (1u << drop) - 1u) >> drop) << drop;
            for (const Entry &e : m_hulls)
                if (e.weight == weight)
                    return e.hull;
            if (m_hulls.size() >= 128u)
                m_hulls.clear();
            m_hulls.push_back({weight, make(weight)});
            ++made;
            return m_hulls.back().hull;
        }
        uint64_t made = 0;

    private:
        struct Entry
        {
            uint32_t weight;
            Hull hull;
        };
        std::vector<Entry> m_hulls;

        Hull make(uint32_t weight) const
        {
            Hull points; // by row, left and right end of its live cells: enough for the hull
            for (uint32_t y = 0; y < cellsY; ++y)
            {
                uint32_t first = cellsX, last = 0;
                for (uint32_t x = 0; x < cellsX; ++x)
                    if (static_cast<uint64_t>(weight) * cells[static_cast<size_t>(y) * cellsX + x] >= kLimit)
                    {
                        first = std::min(first, x);
                        last = x;
                    }
                if (first == cellsX)
                    continue;
                for (uint32_t x : {first << shiftX, (last + 1u) << shiftX})
                    for (uint32_t row : {y << shiftY, (y + 1u) << shiftY})
                        points.push_back({static_cast<float>(x), static_cast<float>(row)});
            }
            if (points.empty())
                return points;
            std::sort(points.begin(), points.end());
            points.erase(std::unique(points.begin(), points.end()), points.end());
            Hull out(points.size() * 2u);
            size_t n = 0;
            const auto turn = [&](const std::array<float, 2> &p)
            { return (out[n - 1][0] - out[n - 2][0]) * (p[1] - out[n - 2][1]) - (out[n - 1][1] - out[n - 2][1]) * (p[0] - out[n - 2][0]); };
            for (const auto &p : points)
            {
                while (n >= 2 && turn(p) <= 0.0f)
                    --n;
                out[n++] = p;
            }
            const size_t lower = n + 1;
            for (size_t i = points.size() - 1; i-- > 0;)
            {
                while (n >= lower && turn(points[i]) <= 0.0f)
                    --n;
                out[n++] = points[i];
            }
            out.resize(n - 1);
            return out;
        }
    };

    // A large triangle of one colour and one Q, taken while its vertices are built (they may lie in memory that must not be read).
    struct AddTriangle
    {
        size_t first;            // its first vertex in the draw
        float x[3], y[3];        // GS pixels in the target
        float s[3], t[3];        // S / Q, T / Q: 1 is the picture's width, height
        uint32_t weight;         // largest colour x alpha, rounded up
        int32_t pixels;          // GS pixels of its rectangle inside the scissor
    };

    constexpr int32_t kAddBoxSaves = 2048; // GS pixels a box has to save: about 2 us on a GTX 1650 at Scale 3, a draw costs less

    // The box of what the triangle can add, in target pixels, inside `scissor` (empty: x1 <= x0). false: not known, draw it whole.
    inline bool addBox(AddTable &table, const AddTriangle &v, uint32_t width, uint32_t height, uint32_t scale, const Rect &scissor, Rect &box)
    {
        const double W = width, H = height, S = scale;
        double s[3], t[3];
        for (int i = 0; i < 3; ++i)
        {
            s[i] = v.s[i] * W;
            t[i] = v.t[i] * H;
            if (!(s[i] >= -0.01 && s[i] <= W + 0.01 && t[i] >= -0.01 && t[i] <= H + 0.01)) // false for NaN
                return false;
        }
        const double s1 = s[1] - s[0], s2 = s[2] - s[0], t1 = t[1] - t[0], t2 = t[2] - t[0], x1 = double(v.x[1]) - v.x[0], x2 = double(v.x[2]) - v.x[0], y1 = double(v.y[1]) - v.y[0], y2 = double(v.y[2]) - v.y[0];
        const double det = s1 * t2 - s2 * t1, area = x1 * y2 - x2 * y1;
        if (!(std::fabs(det) > 1e-3 && std::fabs(area) > 1e-3))
            return false;
        // Texels a target pixel: the table holds what a filter reads up to 0.75 (tooWeak).
        const double step = 0.74 * S * std::fabs(area);
        if (!(std::fabs(s1 * y2 - s2 * y1) + std::fabs(s2 * x1 - s1 * x2) <= step && std::fabs(t1 * y2 - t2 * y1) + std::fabs(t2 * x1 - t1 * x2) <= step))
            return false;
        box = {0, 0, 0, 0};
        const AddTable::Hull &hull = table.hull(v.weight);
        if (hull.empty())
            return true;
        const double xs = (x1 * t2 - x2 * t1) / det, xt = (x2 * s1 - x1 * s2) / det, ys = (y1 * t2 - y2 * t1) / det, yt = (y2 * s1 - y1 * s2) / det;
        double lo[2] = {1e30, 1e30}, hi[2] = {-1e30, -1e30};
        for (const std::array<float, 2> &p : hull)
        {
            const double ds = p[0] - s[0], dt = p[1] - t[0], x = v.x[0] + ds * xs + dt * xt, y = v.y[0] + ds * ys + dt * yt;
            lo[0] = std::min(lo[0], x);
            hi[0] = std::max(hi[0], x);
            lo[1] = std::min(lo[1], y);
            hi[1] = std::max(hi[1], y);
        }
        // GS pixel n is target pixels n S to n S + S - 1; one GS pixel to spare on each side.
        const auto at = [&](double e, int32_t a, int32_t b) { return static_cast<int32_t>(std::clamp(e, double(a), double(b))); };
        box = {at(std::floor((lo[0] - 1.0) * S), scissor.x0, scissor.x1), at(std::floor((lo[1] - 1.0) * S), scissor.y0, scissor.y1),
               at(std::ceil((hi[0] + 2.0) * S), scissor.x0, scissor.x1), at(std::ceil((hi[1] + 2.0) * S), scissor.y0, scissor.y1)};
        if (box.x1 <= box.x0 || box.y1 <= box.y0)
            box = {0, 0, 0, 0};
        return true;
    }

    // The draw's vertices in pieces, in order, each with its scissor.
    struct AddRuns
    {
        std::vector<DrawBox> runs;
        uint64_t saved = 0; // GS pixels (of the triangles' rectangles) no longer drawn

        void add(uint32_t first, uint32_t count, const Rect &box, bool whole)
        {
            if (!count)
                return;
            if (!runs.empty() && m_whole == whole)
            {
                // The second half of a quad has the same box but for the rounding.
                DrawBox &l = runs.back();
                const auto alike = [](int32_t a, int32_t b) { return a - b <= 2 && b - a <= 2; };
                if (l.first + l.count == first && alike(l.scissor.x0, box.x0) && alike(l.scissor.y0, box.y0) && alike(l.scissor.x1, box.x1) && alike(l.scissor.y1, box.y1))
                {
                    l.count += count;
                    l.scissor = {std::min(l.scissor.x0, box.x0), std::min(l.scissor.y0, box.y0), std::max(l.scissor.x1, box.x1), std::max(l.scissor.y1, box.y1)};
                    return;
                }
            }
            m_whole = whole;
            runs.push_back({first, count, box});
        }

        // false: nothing gained, draw it as one.
        bool make(AddTable &table, const std::vector<AddTriangle> &triangles, uint32_t vertices, uint32_t width, uint32_t height, uint32_t scale, const Rect &scissor)
        {
            runs.clear();
            saved = 0;
            uint32_t done = 0;
            for (const AddTriangle &v : triangles)
            {
                Rect box;
                if (v.first + 3u > vertices || !addBox(table, v, width, height, scale, scissor, box))
                    continue;
                const int64_t left = int64_t(box.x1 - box.x0) * (box.y1 - box.y0) / (int64_t(scale) * scale);
                if (v.pixels - left < kAddBoxSaves)
                    continue;
                add(done, static_cast<uint32_t>(v.first) - done, scissor, true);
                done = static_cast<uint32_t>(v.first) + 3u;
                saved += static_cast<uint64_t>(v.pixels - left);
                if (left > 0 || box.x1 > box.x0) // nothing it could add: left out
                    add(static_cast<uint32_t>(v.first), 3u, box, false);
            }
            if (!done)
                return false;
            add(done, vertices - done, scissor, true);
            if (runs.empty())
                runs.push_back({0u, 3u, {0, 0, 0, 0}});
            return true;
        }

    private:
        bool m_whole = false;
    };
}
