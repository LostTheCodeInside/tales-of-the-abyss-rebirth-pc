#include "gs_map_corner.h"

#include <algorithm>
#include <cmath>
#include <iterator>

namespace toa::render
{
    namespace
    {
        struct Known
        {
            uint64_t hash;
            uint16_t width, height;
            MapCorner what;
        };
        constexpr Known kKnown[] = {
#include "gs_map_corner_list.inc"
        };

        struct Point
        {
            float x, y;
        };
        struct Colour
        {
            float r, g, b, a = 1.0f;
        };

        // Distances in texels, negative inside.
        float circle(Point p, float x, float y, float r) { return std::hypot(p.x - x, p.y - y) - r; }
        float box(Point p, float x0, float y0, float x1, float y1)
        {
            const float dx = std::max(x0 - p.x, p.x - x1), dy = std::max(y0 - p.y, p.y - y1);
            return std::hypot(std::max(dx, 0.0f), std::max(dy, 0.0f)) + std::min(std::max(dx, dy), 0.0f);
        }
        float segment(Point p, Point a, Point b)
        {
            const float dx = b.x - a.x, dy = b.y - a.y, l = dx * dx + dy * dy;
            const float t = l > 0.0f ? std::clamp(((p.x - a.x) * dx + (p.y - a.y) * dy) / l, 0.0f, 1.0f) : 0.0f;
            return std::hypot(p.x - a.x - t * dx, p.y - a.y - t * dy);
        }
        template <size_t N>
        float polygon(Point p, const Point (&v)[N])
        {
            float d = 1e9f;
            bool inside = false;
            for (size_t i = 0, j = N - 1u; i < N; j = i++)
            {
                d = std::min(d, segment(p, v[j], v[i]));
                if ((v[i].y > p.y) != (v[j].y > p.y) && p.x < (v[j].x - v[i].x) * (p.y - v[i].y) / (v[j].y - v[i].y) + v[i].x)
                    inside = !inside;
            }
            return inside ? -d : d;
        }
        float ellipse(Point p, float x, float y, float rx, float ry) // near enough at these sizes
        {
            const float k = std::hypot((p.x - x) / rx, (p.y - y) / ry);
            return (k - 1.0f) * std::min(rx, ry);
        }

        // One sample: shapes laid over each other, their edges one sample wide.
        struct Ink
        {
            Colour c;
            float step;          // the size of one, in texels
            const Colour *bands; // the arrow's
            float fill(float d) const { return std::clamp(0.5f - d / step, 0.0f, 1.0f); }
            // The colour under a see-through edge is the first shape's, so an outline has no rim of another colour.
            void lay(float cover, const Colour &k)
            {
                const float a = cover * k.a;
                if (a <= 0.0f)
                    return;
                const float out = a + c.a * (1.0f - a), t = out > 0.0f ? a / out : 0.0f;
                c.r += (k.r - c.r) * t, c.g += (k.g - c.g) * t, c.b += (k.b - c.b) * t, c.a = out;
            }
            void shape(float d, const Colour &k) { lay(fill(d), k); }
            void ring(float r, float r0, float r1, const Colour &k) { lay(std::min(fill(r0 - r), fill(r - r1)), k); }
        };
        float ramp(float v, float a, float b) { return std::clamp((v - a) / (b - a), 0.0f, 1.0f); }
        Colour mix(const Colour &a, const Colour &b, float t) { return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t}; }

        // The quarter a point is in, turned to the top one: the discs have the same knob on four sides.
        Point toTop(Point p, float c, int &side)
        {
            const float x = p.x - c, y = p.y - c;
            if (std::fabs(x) <= std::fabs(y))
            {
                side = y < 0.0f ? 0 : 2;
                return y < 0.0f ? p : Point{c - x, c - y};
            }
            side = x > 0.0f ? 1 : 3;
            return x > 0.0f ? Point{c + y, c - x} : Point{c - y, c + x};
        }

        constexpr Colour kLetterDark{78, 69, 65}, kLetter{255, 255, 222}, kLetterRed{206, 87, 87};

        void plate(Ink &k, Point p)
        {
            int side;
            const Point q = toTop(p, 44.0f, side);
            const float r = std::hypot(p.x - 44.0f, p.y - 44.0f);
            constexpr Colour cream{255, 254, 231}, brown{137, 111, 99}, dark{64, 43, 35};
            k.lay(ramp(-r, -40.6f, -39.1f), {78, 69, 65});
            k.shape(circle(q, 44.0f, 7.4f, 6.4f), {127, 101, 89});
            k.shape(circle(q, 44.0f, 7.4f, 5.4f), cream);
            k.shape(r - 38.4f, cream);
            k.shape(ellipse(q, 44.0f, 5.5f, 1.9f, 0.85f), {102, 70, 54});
            k.shape(r - 36.6f, mix({176, 158, 142}, brown, ramp(-r, -36.6f, -35.8f)));
            k.shape(r - 35.0f, mix(brown, {122, 95, 84}, ramp(-r, -34.0f, -32.2f)));
            // the inner ring: gold outside, cream, a dark line that fades into the plate
            const float lobe = circle(q, 44.0f, 14.8f, 0.0f);
            k.shape(r - 31.9f, {166, 140, 98});
            k.shape(r - 30.9f, {253, 250, 224});
            const Colour field = mix({130, 103, 91}, {117, 90, 78}, ramp(r, 12.0f, 26.0f));
            const float in = std::max(r - 29.6f, 4.3f - lobe); // of the field's edge
            if (in < 0.5f)
                k.shape(in, mix(dark, field, std::sqrt(ramp(-in, 0.7f, 3.6f))));
            k.lay(std::min(k.fill(lobe - 4.3f), k.fill(r - 30.9f)), {253, 250, 224});
            k.shape(lobe - 2.6f, {150, 125, 108});
            k.shape(lobe - 2.2f, {97, 66, 52});
            k.shape(lobe - 0.9f, {126, 98, 86});
        }

        void hub(Ink &k, Point p, float x, float y, bool cross, bool mark = false) // the round piece of the needle and of the gauge; `cross`: lines to the sides as well, `mark`: none at the top
        {
            const float r = std::hypot(p.x - x, p.y - y), ax = std::fabs(p.x - x), ay = std::fabs(p.y - y);
            constexpr Colour cream{255, 252, 224}, tan{181, 164, 143};
            k.shape(r - 14.9f, {234, 224, 198});
            k.shape(r - 14.3f, mix({238, 226, 198}, {255, 254, 246}, ramp(r, 11.3f, 12.4f)));
            const float diagonal = std::fabs(ax - ay) * 0.7071f, line = cross ? std::min({diagonal, mark && p.y < y ? diagonal : ax, ay}) : diagonal;
            k.lay(std::min(k.fill(line - 0.65f), k.fill(r - 14.6f)), {158, 140, 124});
            k.shape(r - 11.2f, tan);
            k.shape(r - 10.3f, cream);
            k.shape(r - 7.7f, mix({232, 216, 183}, {251, 240, 207}, ramp(r, 6.8f, 7.7f)));
            k.shape(r - 6.8f, {196, 178, 150});
            k.shape(r - 5.7f, {226, 208, 172});
            k.shape(r - 4.0f, mix({197, 179, 152}, {217, 198, 162}, ramp(r, 1.8f, 3.4f)));
            k.shape(r - 1.6f, {100, 80, 66});
        }

        void needle(Ink &k, Point p)
        {
            int side;
            const Point q = toTop(p, 40.0f, side);
            const bool north = side == 0;
            constexpr Colour dark{88, 61, 47}, cream{255, 252, 224}, red{248, 5, 11}, tan{181, 164, 143};
            const float y = north ? 11.0f : 12.0f, big = north ? 6.0f : 5.1f;
            const float arm = std::fabs(q.x - 40.0f), along = std::max(y - q.y, q.y - 40.0f), knob = circle(q, 40.0f, y, 0.0f);
            const float r = std::hypot(p.x - 40.0f, p.y - 40.0f);
            k.shape(std::min({r - 15.9f, std::max(arm - 3.0f, along), knob - big}), dark);
            k.shape(std::max(arm - 2.0f, along), cream);
            hub(k, p, 40.0f, 40.0f, false);
            k.shape(knob - (big - 1.0f), {240, 228, 200});
            k.shape(knob - (big - 1.4f), cream);
            const float inner = std::max({arm - 1.0f, y - q.y, q.y - (north ? 28.0f : 30.0f)});
            k.lay(std::min(k.fill(std::max({arm - 2.0f, y - q.y, q.y - 29.0f})), k.fill(9.9f - r)), cream);
            k.shape(inner, north ? red : tan);
            if (north)
                k.shape(knob - 2.9f, red);
            else
                k.shape(knob - 2.2f, dark);
        }

        void letter(Ink &k, Point p, float d, const Colour &c)
        {
            k.shape(d - 2.15f, kLetterDark);
            k.shape(d, c);
        }
        void north(Ink &k, Point p)
        {
            static constexpr Point v[] = {{11, 10}, {14.3f, 10}, {19.4f, 18.7f}, {19.4f, 10}, {22, 10}, {22, 22}, {18.7f, 22}, {13.6f, 13.3f}, {13.6f, 22}, {11, 22}};
            letter(k, p, polygon(p, v), kLetterRed);
        }
        void east(Ink &k, Point p)
        {
            static constexpr Point v[] = {{12, 9.7f}, {19.7f, 9.7f}, {19.7f, 12}, {14.6f, 12}, {14.6f, 14.6f}, {18.6f, 14.6f}, {18.6f, 16.8f}, {14.6f, 16.8f}, {14.6f, 19.5f}, {20, 19.5f}, {20, 21.8f}, {12, 21.8f}};
            letter(k, p, polygon(p, v), kLetter);
        }
        void west(Ink &k, Point p)
        {
            static constexpr Point v[] = {{8, 9.7f}, {10.7f, 9.7f}, {12.35f, 17.6f}, {13.9f, 9.7f}, {16.7f, 9.7f}, {18.3f, 17.6f}, {20.0f, 9.7f}, {22.7f, 9.7f}, {19.7f, 21.8f}, {16.8f, 21.8f}, {15.25f, 14.0f}, {13.6f, 21.8f}, {10.7f, 21.8f}};
            letter(k, p, polygon(p, v), kLetter);
        }
        void south(Ink &k, Point p)
        {
            static constexpr Point v[][4] = {
                {{17.9f, 13.5f}, {17.5f, 12.4f}, {16.8f, 11.9f}, {15.4f, 11.9f}}, {{15.4f, 11.9f}, {13.8f, 11.9f}, {12.8f, 12.7f}, {12.8f, 13.9f}},
                {{12.8f, 13.9f}, {12.8f, 15.4f}, {14.3f, 15.8f}, {15.8f, 16.4f}}, {{15.8f, 16.4f}, {17.4f, 17.0f}, {18.9f, 17.3f}, {18.9f, 18.9f}},
                {{18.9f, 18.9f}, {18.9f, 20.5f}, {17.6f, 21.4f}, {15.8f, 21.4f}}, {{15.8f, 21.4f}, {13.9f, 21.4f}, {12.8f, 20.8f}, {12.5f, 19.6f}}};
            float d = 1e9f;
            for (const auto &c : v)
            {
                Point last = c[0];
                for (int i = 1; i <= 8; ++i)
                {
                    const float t = static_cast<float>(i) / 8.0f, u = 1.0f - t, a = u * u * u, b = 3.0f * u * u * t, e = 3.0f * u * t * t, f = t * t * t;
                    const Point n{a * c[0].x + b * c[1].x + e * c[2].x + f * c[3].x, a * c[0].y + b * c[1].y + e * c[2].y + f * c[3].y};
                    d = std::min(d, segment(p, last, n));
                    last = n;
                }
            }
            letter(k, p, d - 1.25f, kLetter);
        }

        void frame(Ink &k, Point p)
        {
            int side;
            const Point q = toTop(p, 76.0f, side);
            const float r = std::hypot(p.x - 76.0f, p.y - 76.0f);
            constexpr Colour dark{58, 40, 35}, cream{215, 212, 189}, band{120, 98, 86};
            const float outer = circle(q, 76.0f, 6.2f, 0.0f), inner = circle(q, 76.0f, 15.8f, 0.0f);
            k.lay(std::min(ramp(-r, -72.4f, -70.8f), ramp(r, 59.7f, 61.2f)), {62, 43, 38});
            k.shape(std::max(outer - 6.7f, -(r - 66.0f)), dark);
            k.shape(std::max(inner - 7.9f, r - 66.0f), dark);
            // the two light rings with the dark band between them
            k.ring(r, 68.0f, 70.4f, cream);
            k.shape(std::max(outer - 5.5f, 67.6f - r), cream);
            k.ring(r, 66.9f, 67.9f, dark);
            k.ring(r, 64.2f, 66.9f, band);
            k.ring(r, 61.8f, 63.6f, cream);
            k.ring(r, 63.6f, 64.2f, dark);
            // a dark dash on the band at every 1/32 of the circle
            const float turn = std::atan2(p.y - 76.0f, p.x - 76.0f) / (3.14159265f / 16.0f), off = std::fabs(turn - std::round(turn)) * (3.14159265f / 16.0f) * 65.5f;
            k.lay(std::min({k.fill(off - 0.95f), k.fill(64.7f - r), k.fill(r - 66.4f)}), {76, 57, 49});
            k.lay(std::min(k.fill(inner - 6.7f), k.fill(r - 63.6f)), cream);
            k.shape(ellipse(q, 76.0f, 5.2f, 2.1f, 1.2f), {107, 85, 75});
            const float hole = circle(q, 76.0f, 17.0f, 0.0f);
            k.shape(hole - 3.1f, dark);
            k.shape(hole - 2.1f, side == 0 ? Colour{214, 22, 31} : Colour{107, 85, 75});
        }

        void cone(Ink &k, Point p)
        {
            const float x = std::fabs(p.x - 232.0f), y = 31.6f - p.y, side = (y - x) * 0.7071f, arc = 28.6f - std::hypot(x, y); // how far inside each edge
            const float a = std::min({1.0f, 0.44f + 0.21f * side, 0.17f + 0.19f * arc});
            k.lay(std::min(k.fill(-side), k.fill(-arc)), {200, 52, 20, std::max(a, 0.0f)});
        }

        void arrow(Ink &k, Point p)
        {
            static constexpr Point v[] = {{248, 71.0f}, {254, 83.4f}, {254, 96}, {251.6f, 96}, {248, 92.4f}, {244.4f, 96}, {242, 96}, {242, 83.4f}};
            const float d = polygon(p, v);
            k.shape(d, {59, 39, 34});
            k.shape(d + 1.05f, {215, 215, 187});
            const float in = d + 2.1f;
            k.shape(in, k.bands[p.y < 82.0f ? 0 : p.y < 85.0f ? 1 : p.y < 88.0f ? 2 : 3]);
        }

        void dot(Ink &k, Point p)
        {
            const float r = std::hypot(p.x - 4.0f, p.y - 4.0f);
            k.shape(r - 3.9f, {101, 101, 101});
            k.shape(r - 3.3f, {135, 135, 135});
            k.shape(r - 2.7f, mix({222, 222, 222}, {200, 200, 200}, ramp(r, 1.4f, 2.6f)));
            k.shape(std::hypot(p.x - 3.4f, p.y - 3.4f) - 0.7f, {255, 255, 255});
        }

        void dial(Ink &k, Point p, float y, bool mark)
        {
            // The gauge's own one lies under the turning one, about two texels lower: a little smaller, so that its cut upper half does not stick out at the sides.
            k.shape(circle(p, 16.0f, y, mark ? 15.95f : 15.0f), {88, 61, 47});
            hub(k, p, 16.0f, y, true, mark);
            if (mark)
                k.shape(box(p, 15.0f, y - 14.4f, 17.0f, y - 12.0f), {220, 55, 16});
        }

        void gauge(Ink &k, Point p)
        {
            constexpr Colour dark{80, 77, 72}, cream{255, 251, 221};
            if (p.y >= 285.0f || std::hypot(p.x - 16.0f, p.y - 286.0f) < 16.4f)
                return dial(k, p, 286.0f, false);
            k.shape(box(p, 7.0f, 15.0f, 25.0f, 290.0f), dark);
            k.shape(box(p, 8.0f, 15.0f, 24.0f, 290.0f), cream);
            k.shape(box(p, 11.0f, 15.0f, 21.0f, 290.0f), {62, 42, 31});
            k.shape(box(p, 12.0f, 15.0f, 20.0f, 290.0f), {122, 95, 83});
            // the cap: a red jewel under an arch, on a bar with two dots
            const float head = std::min(circle(p, 16.0f, 8.0f, 5.1f), box(p, 10.9f, 8.0f, 21.1f, 12.0f)), bar = box(p, 5.4f, 10.6f, 26.6f, 14.4f) - 0.5f;
            k.shape(std::min(head, bar) - 0.9f, dark);
            k.shape(std::min(head, bar), cream);
            const auto arch = [&](float w) { return std::min(circle(p, 16.0f, 8.0f, w), box(p, 16.0f - w, 8.0f, 16.0f + w, 9.3f)); };
            k.shape(arch(3.0f), dark);
            k.shape(arch(2.0f), {220, 55, 16});
            for (const float x : {7.5f, 24.5f})
                k.shape(circle(p, x, 12.5f, 1.5f), {170, 151, 130}), k.shape(circle(p, x, 12.5f, 0.8f), {95, 80, 66});
        }

        struct Work
        {
            MapCorner what;
            void (*draw)(Ink &, Point);
            uint16_t x0, y0, x1, y1; // the texels it covers
            Colour edge;             // under its see-through edge
        };
        constexpr Work kWork[] = {
            {MapCorner::Plate, plate, 0, 0, 88, 88, {78, 69, 65, 0}},
            {MapCorner::Needle, needle, 0, 0, 80, 80, {88, 61, 47, 0}},
            {MapCorner::North, north, 0, 0, 32, 32, {78, 69, 65, 0}},
            {MapCorner::East, east, 0, 0, 32, 32, {78, 69, 65, 0}},
            {MapCorner::South, south, 0, 0, 32, 32, {78, 69, 65, 0}},
            {MapCorner::West, west, 0, 0, 32, 32, {78, 69, 65, 0}},
            {MapCorner::Ring, frame, 0, 0, 152, 152, {59, 39, 34, 0}},
            {MapCorner::Cone, cone, 208, 0, 256, 32, {200, 52, 20, 0}},
            {MapCorner::Arrow, arrow, 240, 70, 256, 97, {59, 39, 34, 0}},
            {MapCorner::Dot, dot, 0, 0, 8, 8, {101, 101, 101, 0}},
            {MapCorner::Gauge, gauge, 0, 0, 32, 304, {80, 77, 72, 0}},
            {MapCorner::Dial, [](Ink &k, Point p) { dial(k, p, 16.0f, true); }, 0, 0, 32, 32, {88, 61, 47, 0}},
        };
    }

    MapCorner mapCorner(uint64_t contentHash, uint32_t width, uint32_t height)
    {
        const auto it = std::find_if(std::begin(kKnown), std::end(kKnown), [&](const Known &k) { return k.hash == contentHash && k.width == width && k.height == height; });
        return it != std::end(kKnown) ? it->what : MapCorner::None;
    }

    void mapCornerPaint(MapCorner what, const uint32_t *texels, uint32_t width, uint32_t height, uint32_t s, std::vector<uint32_t> &out)
    {
        out.resize(static_cast<size_t>(width) * s * height * s);
        for (uint32_t y = 0; y < height * s; ++y)
            for (uint32_t x = 0; x < width * s; ++x)
                out[static_cast<size_t>(y) * width * s + x] = texels[static_cast<size_t>(y / s) * width + x / s];
        const auto work = std::find_if(std::begin(kWork), std::end(kWork), [&](const Work &w) { return w.what == what; });
        if (work == std::end(kWork) || work->x1 > width || work->y1 > height)
            return;
        const float step = 1.0f / static_cast<float>(s);
        Colour bands[4]{};
        if (what == MapCorner::Arrow) // they change places from picture to picture: read where each one is
            for (uint32_t i = 0; i < 4u; ++i)
            {
                constexpr uint32_t kRow[] = {80u, 83u, 86u, 89u};
                const uint32_t c = texels[static_cast<size_t>(kRow[i]) * width + 245u];
                bands[i] = {static_cast<float>(c & 0xffu), static_cast<float>(c >> 8u & 0xffu), static_cast<float>(c >> 16u & 0xffu)};
            }
        for (uint32_t y = work->y0 * s; y < work->y1 * s; ++y)
            for (uint32_t x = work->x0 * s; x < work->x1 * s; ++x)
            {
                Ink ink{work->edge, step, bands};
                work->draw(ink, {(static_cast<float>(x) + 0.5f) * step, (static_cast<float>(y) + 0.5f) * step});
                const auto byte = [](float v) { return static_cast<uint32_t>(std::clamp(v + 0.5f, 0.0f, 255.0f)); };
                // 128 is the game's full alpha.
                out[static_cast<size_t>(y) * width * s + x] = byte(ink.c.r) | byte(ink.c.g) << 8u | byte(ink.c.b) << 16u | byte(ink.c.a * 128.0f) << 24u;
            }
    }
}
