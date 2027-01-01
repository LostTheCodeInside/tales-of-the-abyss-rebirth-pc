#include "gs_hd_icons.h"

#include "gs_tex_upscale.h"

#include <algorithm>
#include <cmath>

namespace toa::render
{
    namespace
    {
        [[maybe_unused]] constexpr uint32_t kCross = 0, kCircle = 1, kSquare = 2, kTriangle = 3, kL1 = 4, kR1 = 5, kL2 = 6, kR2 = 7,
                                            kL3 = 8, kR3 = 9, kSelect = 10, kStart = 11;

        struct Vec
        {
            float x, y;
        };

        struct Seg
        {
            Vec a, b;
        };

        // The stroke font: centre lines in a 4 x 6 box (y down); strokes split by '|', points by ' ' (x,y). Codes 1-4 are
        // the arrows up, right, down, left. Unknown characters are drawn as '-'.
        struct Glyph
        {
            char ch;
            const char *strokes;
        };
        constexpr Glyph kGlyphs[] = {
            {'A', "0,6 2,0 4,6|0.67,4 3.33,4"},
            {'B', "0,3 3,3 4,4 4,5 3,6 0,6 0,0 2.6,0 3.6,1 3.6,2 2.6,3"},
            {'C', "4,1 3,0 1,0 0,1 0,5 1,6 3,6 4,5"},
            {'D', "0,0 0,6 2.5,6 4,4.5 4,1.5 2.5,0 0,0"},
            {'E', "4,0 0,0 0,6 4,6|0,3 3,3"},
            {'F', "4,0 0,0 0,6|0,3 3,3"},
            {'G', "4,1 3,0 1,0 0,1 0,5 1,6 3,6 4,5 4,3 2,3"},
            {'H', "0,0 0,6|4,0 4,6|0,3 4,3"},
            {'I', "1,0 3,0|2,0 2,6|1,6 3,6"},
            {'J', "1.5,0 4,0|3,0 3,5 2,6 1,6 0,5"},
            {'K', "0,0 0,6|4,0 0,4|1.5,2.5 4,6"},
            {'L', "0,0 0,6 4,6"},
            {'M', "0,6 0,0 2,3.5 4,0 4,6"},
            {'N', "0,6 0,0 4,6 4,0"},
            {'O', "1,0 3,0 4,1 4,5 3,6 1,6 0,5 0,1 1,0"},
            {'P', "0,6 0,0 3,0 4,1 4,2 3,3 0,3"},
            {'Q', "1,0 3,0 4,1 4,5 3,6 1,6 0,5 0,1 1,0|2.5,4.5 4,6"},
            {'R', "0,6 0,0 3,0 4,1 4,2 3,3 0,3|2,3 4,6"},
            {'S', "4,1 3,0 1,0 0,1 0,2 1,3 3,3 4,4 4,5 3,6 1,6 0,5"},
            {'T', "0,0 4,0|2,0 2,6"},
            {'U', "0,0 0,5 1,6 3,6 4,5 4,0"},
            {'V', "0,0 2,6 4,0"},
            {'W', "0,0 1,6 2,2.5 3,6 4,0"},
            {'X', "0,0 4,6|4,0 0,6"},
            {'Y', "0,0 2,3 4,0|2,3 2,6"},
            {'Z', "0,0 4,0 0,6 4,6"},
            {'0', "1,0 3,0 4,1 4,5 3,6 1,6 0,5 0,1 1,0|3,1.5 1,4.5"},
            {'1', "0.8,1.2 2,0 2,6|0.8,6 3.2,6"},
            {'2', "0,1 1,0 3,0 4,1 4,2 0,6 4,6"},
            {'3', "0,0 4,0 2,2.5 3,2.5 4,3.5 4,5 3,6 1,6 0,5"},
            {'4', "3,6 3,0 0,4 4,4"},
            {'5', "4,0 0,0 0,2.5 3,2.5 4,3.5 4,5 3,6 0,6"},
            {'6', "3.5,0 1,0 0,1 0,5 1,6 3,6 4,5 4,4 3,3 0,3"},
            {'7', "0,0 4,0 1.5,6"},
            {'8', "1,3 0,2 0,1 1,0 3,0 4,1 4,2 3,3 1,3 0,4 0,5 1,6 3,6 4,5 4,4 3,3"},
            {'9', "0.5,6 3,6 4,5 4,1 3,0 1,0 0,1 0,2 1,3 4,3"},
            {'\x01', "2,6 2,0|0,2 2,0 4,2"},
            {'\x02', "0,3 4,3|2,1 4,3 2,5"},
            {'\x03', "2,0 2,6|0,4 2,6 4,4"},
            {'\x04', "4,3 0,3|2,1 0,3 2,5"},
            {',', "2.2,4.9 2.2,5.6 1.4,6.6"},
            {'-', "0.5,3 3.5,3"},
            {'.', "2,5.7 2,5.7"},
            {'/', "4,0 0,6"},
            {';', "2.2,1.8 2.2,1.8|2.2,4.9 2.2,5.6 1.4,6.6"},
            {'=', "0.5,2 3.5,2|0.5,4 3.5,4"},
            {'[', "3,0 1,0 1,6 3,6"},
            {']', "1,0 3,0 3,6 1,6"},
            {'\\', "0,0 4,6"},
            {'\'', "2,0 2,2"},
            {'`', "1.3,0 2.7,1.5"},
        };

        const char *glyphStrokes(char ch)
        {
            const char up = ch >= 'a' && ch <= 'z' ? static_cast<char>(ch - 'a' + 'A') : ch;
            for (const Glyph &g : kGlyphs)
                if (g.ch == up)
                    return g.strokes;
            return nullptr;
        }

        // A decimal number of the glyph table (no locale).
        float number(const char *&s)
        {
            float v = 0.0f;
            while (*s >= '0' && *s <= '9')
                v = v * 10.0f + static_cast<float>(*s++ - '0');
            if (*s == '.')
            {
                ++s;
                float place = 0.1f;
                while (*s >= '0' && *s <= '9')
                {
                    v += place * static_cast<float>(*s++ - '0');
                    place *= 0.1f;
                }
            }
            return v;
        }

        struct Strokes
        {
            std::vector<Seg> segs;
            float x0 = 1.0e9f, y0 = 1.0e9f, x1 = -1.0e9f, y1 = -1.0e9f;
        };

        // A line of text centred on (cx, cy): k = texels per font unit, hw = half the stroke width, gap between the ink of
        // two characters (texels).
        Strokes textStrokes(std::string_view s, float cx, float cy, float k, float hw, float gap)
        {
            Strokes out;
            const size_t n = s.size();
            if (n == 0u)
                return out;
            const float advance = 4.0f * k + 2.0f * hw + gap;
            const float width = static_cast<float>(n) * (4.0f * k + 2.0f * hw) + static_cast<float>(n - 1u) * gap;
            const float left = cx - width * 0.5f + hw, top = cy - 3.0f * k;
            for (size_t i = 0; i < n; ++i)
            {
                const char *g = glyphStrokes(s[i]);
                if (!g)
                    g = glyphStrokes('-');
                const float ox = left + static_cast<float>(i) * advance;
                std::vector<Vec> line; // one stroke, in font units
                const auto add = [&](Vec from, Vec to) {
                    const Vec f{ox + from.x * k, top + from.y * k}, t{ox + to.x * k, top + to.y * k};
                    out.segs.push_back({f, t});
                    out.x0 = std::min(out.x0, std::min(f.x, t.x));
                    out.y0 = std::min(out.y0, std::min(f.y, t.y));
                    out.x1 = std::max(out.x1, std::max(f.x, t.x));
                    out.y1 = std::max(out.y1, std::max(f.y, t.y));
                };
                const auto stroke = [&] {
                    if (line.size() == 1u)
                        add(line[0], line[0]); // alone: a dot
                    for (size_t j = 1; j < line.size(); ++j)
                    {
                        const Vec u = line[j - 1u], v = line[j];
                        const float dx = std::fabs(v.x - u.x), dy = std::fabs(v.y - u.y);
                        const bool before = j > 1u, after = j + 1u < line.size();
                        // A cut corner between two straight sides is drawn round. Sides: along x (1), along y (2), neither (0).
                        const auto side = [](Vec e, Vec f) { return e.y == f.y ? 1 : e.x == f.x ? 2 : 0; };
                        int in = before ? side(line[j - 2u], u) : 0, next = after ? side(v, line[j + 1u]) : 0;
                        if (dx <= 1.01f && !before)
                            in = next ? 3 - next : 0;
                        if (dx <= 1.01f && !after)
                            next = in ? 3 - in : 0;
                        if (std::fabs(dx - dy) > 0.01f || dx == 0.0f || dx > 1.51f || in == 0 || next == 0 || in == next)
                        {
                            add(u, v);
                            continue;
                        }
                        const Vec corner = in == 1 ? Vec{v.x, u.y} : Vec{u.x, v.y}, o{u.x + v.x - corner.x, u.y + v.y - corner.y};
                        Vec from = u;
                        for (int q = 1; q <= 4; ++q)
                        {
                            const float turn = 0.39269908f * static_cast<float>(q), c = std::cos(turn), z = std::sin(turn);
                            const Vec to = q == 4 ? v : Vec{o.x + (u.x - o.x) * c + (v.x - o.x) * z, o.y + (u.y - o.y) * c + (v.y - o.y) * z};
                            add(from, to);
                            from = to;
                        }
                    }
                    line.clear();
                };
                while (*g)
                {
                    if (*g == '|')
                        stroke();
                    if (*g == '|' || *g == ' ')
                    {
                        ++g;
                        continue;
                    }
                    const float x = number(g);
                    if (*g == ',')
                        ++g;
                    line.push_back({x, number(g)});
                }
                stroke();
            }
            return out;
        }

        float segDist(Vec p, Vec a, Vec b)
        {
            const float ex = b.x - a.x, ey = b.y - a.y, wx = p.x - a.x, wy = p.y - a.y;
            const float ee = ex * ex + ey * ey;
            const float t = ee > 0.0f ? std::clamp((wx * ex + wy * ey) / ee, 0.0f, 1.0f) : 0.0f;
            const float dx = wx - ex * t, dy = wy - ey * t;
            return std::sqrt(dx * dx + dy * dy);
        }

        // Signed distance to a rounded box [x0, x1] x [y0, y1] with corner radius r (negative inside).
        float boxDist(Vec p, float x0, float y0, float x1, float y1, float r)
        {
            const float hx = (x1 - x0) * 0.5f, hy = (y1 - y0) * 0.5f;
            r = std::min(r, std::min(hx, hy));
            const float qx = std::fabs(p.x - (x0 + hx)) - (hx - r), qy = std::fabs(p.y - (y0 + hy)) - (hy - r);
            const float ax = std::max(qx, 0.0f), ay = std::max(qy, 0.0f);
            return std::sqrt(ax * ax + ay * ay) + std::min(std::max(qx, qy), 0.0f) - r;
        }

        // Signed distance to a polygon (negative inside).
        float polyDist(Vec p, const Vec *v, int n)
        {
            float d = (p.x - v[0].x) * (p.x - v[0].x) + (p.y - v[0].y) * (p.y - v[0].y);
            float sign = 1.0f;
            for (int i = 0, j = n - 1; i < n; j = i, ++i)
            {
                const float ex = v[j].x - v[i].x, ey = v[j].y - v[i].y, wx = p.x - v[i].x, wy = p.y - v[i].y;
                const float t = std::clamp((wx * ex + wy * ey) / (ex * ex + ey * ey), 0.0f, 1.0f);
                const float bx = wx - ex * t, by = wy - ey * t;
                d = std::min(d, bx * bx + by * by);
                const bool c1 = p.y >= v[i].y, c2 = p.y < v[j].y, c3 = ex * wy > ey * wx;
                if ((c1 && c2 && c3) || (!c1 && !c2 && !c3))
                    sign = -sign;
            }
            return sign * std::sqrt(d);
        }

        // The texture at `scale` texels per 1x texel, straight RGBA in the palette's format. Painting entry i where a shape
        // covers a texel by c (its area share, from the signed distance) moves the texel's colour c of the way to entry i:
        // the mix the GS's own bilinear filter makes of two neighbouring texels.
        class Canvas
        {
        public:
            Canvas(uint32_t width, uint32_t height, uint32_t scale, const uint32_t (&palette)[16])
                : m_w(width * scale), m_h(height * scale), m_s(static_cast<float>(scale)), m_palette(palette),
                  m_px(static_cast<size_t>(m_w) * m_h * 4u)
            {
                for (size_t i = 0; i < static_cast<size_t>(m_w) * m_h; ++i)
                    for (uint32_t c = 0; c < 4u; ++c)
                        m_px[i * 4u + c] = channel(0u, c);
            }

            // The cell drawn next: its rectangle in the texture (1x texels); shapes use coordinates inside it and are cut to it.
            void cell(float x0, float y0, float x1, float y1)
            {
                m_cx0 = x0;
                m_cy0 = y0;
                m_cx1 = x1;
                m_cy1 = y1;
            }

            // Shapes drawn next are scaled by k about (zx, zy) (1x texels inside the cell); k 1 draws them as given.
            void zoom(float zx, float zy, float k)
            {
                m_zx = zx;
                m_zy = zy;
                m_k = k;
            }

            template <class F>
            void fill(uint32_t index, float bx0, float by0, float bx1, float by1, F &&dist)
            {
                bx0 = m_zx + (bx0 - m_zx) * m_k;
                by0 = m_zy + (by0 - m_zy) * m_k;
                bx1 = m_zx + (bx1 - m_zx) * m_k;
                by1 = m_zy + (by1 - m_zy) * m_k;
                const float margin = 1.0f / m_s;
                const float x0 = std::max(bx0 - margin + m_cx0, m_cx0), y0 = std::max(by0 - margin + m_cy0, m_cy0);
                const float x1 = std::min(bx1 + margin + m_cx0, m_cx1), y1 = std::min(by1 + margin + m_cy0, m_cy1);
                const int ix0 = std::max(0, static_cast<int>(std::floor(x0 * m_s))), iy0 = std::max(0, static_cast<int>(std::floor(y0 * m_s)));
                const int ix1 = std::min(static_cast<int>(m_w), static_cast<int>(std::ceil(x1 * m_s)));
                const int iy1 = std::min(static_cast<int>(m_h), static_cast<int>(std::ceil(y1 * m_s)));
                float colour[4];
                for (uint32_t c = 0; c < 4u; ++c)
                    colour[c] = channel(index, c);
                for (int iy = iy0; iy < iy1; ++iy)
                    for (int ix = ix0; ix < ix1; ++ix)
                    {
                        const Vec p{((static_cast<float>(ix) + 0.5f) / m_s - m_cx0 - m_zx) / m_k + m_zx,
                                    ((static_cast<float>(iy) + 0.5f) / m_s - m_cy0 - m_zy) / m_k + m_zy};
                        const float cover = std::clamp(0.5f - dist(p) * m_k * m_s, 0.0f, 1.0f);
                        if (cover <= 0.0f)
                            continue;
                        float *q = &m_px[(static_cast<size_t>(iy) * m_w + static_cast<size_t>(ix)) * 4u];
                        for (uint32_t c = 0; c < 4u; ++c)
                            q[c] += (colour[c] - q[c]) * cover;
                    }
            }

            void circle(uint32_t index, float cx, float cy, float r)
            {
                fill(index, cx - r, cy - r, cx + r, cy + r, [=](Vec p) { return std::sqrt((p.x - cx) * (p.x - cx) + (p.y - cy) * (p.y - cy)) - r; });
            }

            void box(uint32_t index, float x0, float y0, float x1, float y1, float r)
            {
                fill(index, x0, y0, x1, y1, [=](Vec p) { return boxDist(p, x0, y0, x1, y1, r); });
            }

            // A rounded box with a `rim` outline one texel wide and a `face` inside.
            void rimBox(uint32_t rim, uint32_t face, float x0, float y0, float x1, float y1, float r)
            {
                box(rim, x0, y0, x1, y1, r);
                fill(face, x0, y0, x1, y1, [=](Vec p) { return boxDist(p, x0, y0, x1, y1, r) + 1.0f; });
            }

            void text(uint32_t index, const Strokes &t, float hw, float dx = 0.0f, float dy = 0.0f)
            {
                if (t.segs.empty())
                    return;
                fill(index, t.x0 - hw + dx, t.y0 - hw + dy, t.x1 + hw + dx, t.y1 + hw + dy, [&](Vec p) {
                    p.x -= dx;
                    p.y -= dy;
                    float d = 1.0e9f;
                    for (const Seg &s : t.segs)
                        d = std::min(d, segDist(p, s.a, s.b));
                    return d - hw;
                });
            }

            void take(std::vector<uint32_t> &out) const
            {
                out.resize(static_cast<size_t>(m_w) * m_h);
                for (size_t i = 0; i < out.size(); ++i)
                {
                    uint32_t v = 0;
                    for (uint32_t c = 0; c < 4u; ++c)
                        v |= static_cast<uint32_t>(std::lround(std::clamp(m_px[i * 4u + c], 0.0f, 255.0f))) << (8u * c);
                    out[i] = v;
                }
            }

        private:
            float channel(uint32_t index, uint32_t c) const { return static_cast<float>((m_palette[index & 15u] >> (8u * c)) & 0xFFu); }

            uint32_t m_w, m_h;
            float m_s;
            const uint32_t (&m_palette)[16];
            std::vector<float> m_px;
            float m_cx0 = 0.0f, m_cy0 = 0.0f, m_cx1 = 0.0f, m_cy1 = 0.0f;
            float m_zx = 0.0f, m_zy = 0.0f, m_k = 1.0f;
        };

        // CLUT entries (the face buttons' CLUT; the other icons' grey one uses the same places):
        // 0 transparent, 1 dark 25 %, 2 dark, 3 outline, 4 face, 5 teal, 6 brick, 7 mid, 8 blue, 9 red, 10 mauve,
        // 11 green, 12 light, 13 light violet, 14 lighter, 15 pink (the yellow of Y in the Xbox set).

        // The round buttons are drawn at kDiscFit of the sizes below, about the disc's centre (x 10): the soft edge (radius
        // 10.8) then ends at 9.72 and its anti-aliased half texel (at Scale 2 and up) inside x 0..20, the box the 1x glyph
        // fills. Drawn at full size it ran past the cell's left edge (x 0) and was cut flat there, and reached a texel past
        // the 1x glyph on the right and at the top.
        constexpr float kDiscFit = 0.9f;

        // Draws the rest of a round button's art scaled by kDiscFit about (10, cy), until it goes out of scope.
        class DiscFit
        {
        public:
            DiscFit(Canvas &c, float cy) : m_c(c) { m_c.zoom(10.0f, cy, kDiscFit); }
            ~DiscFit() { m_c.zoom(0.0f, 0.0f, 1.0f); }
            DiscFit(const DiscFit &) = delete;
            DiscFit &operator=(const DiscFit &) = delete;

        private:
            Canvas &m_c;
        };

        // A round button seen from the front: soft dark edge, outline, face (the 1x art's disc of radius 9.6 at x 10).
        void faceDisc(Canvas &c, float cy, uint32_t face)
        {
            c.circle(1u, 10.0f, cy, 10.8f);
            c.circle(2u, 10.0f, cy, 10.3f);
            c.circle(3u, 10.0f, cy, 9.6f);
            c.circle(face, 10.0f, cy, 8.6f);
        }

        // A two-tone stroke: `edge` wide, `core` along its middle.
        template <class F>
        void twoTone(Canvas &c, uint32_t edge, uint32_t core, float cx, float cy, float extent, F &&centreDist)
        {
            c.fill(edge, cx - extent, cy - extent, cx + extent, cy + extent, [&](Vec p) { return centreDist(p) - 1.35f; });
            c.fill(core, cx - extent, cy - extent, cx + extent, cy + extent, [&](Vec p) { return centreDist(p) - 0.5f; });
        }

        void playStation(Canvas &c, uint32_t button, bool pressed)
        {
            const float dy = pressed ? 2.0f : 0.0f;
            if (button <= kTriangle)
            {
                const float cx = 10.0f, cy = 11.0f + dy;
                const DiscFit fit(c, cy);
                faceDisc(c, cy, 4u);
                if (button == kCross)
                {
                    const float a = 3.9f;
                    twoTone(c, 8u, 13u, cx, cy, 6.0f, [=](Vec p) {
                        return std::min(segDist(p, {cx - a, cy - a}, {cx + a, cy + a}), segDist(p, {cx + a, cy - a}, {cx - a, cy + a}));
                    });
                }
                else if (button == kCircle)
                    twoTone(c, 6u, 9u, cx, cy, 6.0f, [=](Vec p) { return std::fabs(std::sqrt((p.x - cx) * (p.x - cx) + (p.y - cy) * (p.y - cy)) - 4.3f); });
                else if (button == kSquare)
                    twoTone(c, 10u, 15u, cx, cy, 6.0f, [=](Vec p) { return std::fabs(boxDist(p, cx - 3.9f, cy - 3.9f, cx + 3.9f, cy + 3.9f, 0.6f)); });
                else
                {
                    const Vec tri[3] = {{cx, cy - 5.0f}, {cx + 4.6f, cy + 3.0f}, {cx - 4.6f, cy + 3.0f}};
                    twoTone(c, 5u, 11u, cx, cy, 7.0f, [&](Vec p) { return std::fabs(polyDist(p, tri, 3)); });
                }
                return;
            }
            if (button <= kR2)
            {
                static constexpr const char *kNames[] = {"L1", "R1", "L2", "R2"};
                const float top = pressed ? 5.0f : 3.0f;
                c.rimBox(3u, 8u, 0.0f, top, 20.0f, 19.0f, 3.0f); // the lower band shows in 8
                c.box(7u, 1.0f, top + 1.0f, 19.0f, 14.2f, 2.2f);
                const Strokes t = textStrokes(kNames[button - kL1], 10.0f, 9.8f, 0.95f, 0.75f, 1.0f);
                c.text(5u, t, 0.85f, 0.6f, 0.7f);
                c.text(15u, t, 0.75f);
                return;
            }
            if (button <= kR3)
            {
                // a stick: the cap's ring, its dome (darker while pressed), the name on a plate in front
                const DiscFit fit(c, 11.0f);
                faceDisc(c, 11.0f, 8u);
                c.circle(3u, 10.0f, 10.0f, 6.4f);
                c.circle(pressed ? 7u : 9u, 10.0f, pressed ? 10.6f : 10.0f, 5.4f);
                c.rimBox(3u, 14u, 7.5f, 12.5f, 20.0f, 23.0f, 1.6f);
                c.text(3u, textStrokes(button == kL3 ? "L3" : "R3", 13.75f, 17.75f, 0.75f, 0.6f, 0.8f), 0.6f);
                return;
            }
            // Select / Start: a flat oval key over its name
            c.rimBox(3u, 8u, 15.0f, 1.0f + dy, 33.0f, 12.0f + dy, 3.2f);
            c.box(5u, 16.0f, 8.0f + dy, 32.0f, 11.0f + dy, 1.6f);
            const Strokes t = textStrokes(button == kSelect ? "SELECT" : "START", 20.0f, 19.0f, 0.9f, 0.6f, 0.8f);
            c.text(3u, t, 1.5f);
            c.text(15u, t, 0.6f);
        }

        void xbox(Canvas &c, uint32_t button, bool pressed)
        {
            const float dy = pressed ? 2.0f : 0.0f;
            if (button <= kTriangle)
            {
                static constexpr char kLetters[] = {'A', 'B', 'X', 'Y'};
                static constexpr uint32_t kInks[] = {11u, 9u, 13u, 15u};
                const DiscFit fit(c, 11.0f + dy);
                faceDisc(c, 11.0f + dy, pressed ? 3u : 4u);
                const char letter[1] = {kLetters[button]};
                const Strokes t = textStrokes(std::string_view(letter, 1), 10.0f, 11.3f + dy, 1.0f, 0.95f, 0.0f);
                c.text(2u, t, 0.95f, 0.0f, 0.8f);
                c.text(kInks[button], t, 0.95f);
                return;
            }
            if (button <= kR2)
            {
                static constexpr const char *kNames[] = {"LB", "RB", "LT", "RT"};
                const bool trigger = button == kL2 || button == kR2;
                const float top = trigger ? 3.0f : 5.0f;
                c.rimBox(3u, pressed ? 3u : 7u, 0.0f, top + dy, 20.0f, 19.0f + dy, trigger ? 5.0f : 3.0f);
                const Strokes t = textStrokes(kNames[button - kL1], 10.0f, (trigger ? 10.5f : 11.5f) + dy, 0.95f, 0.6f, 1.0f);
                c.text(2u, t, 1.5f);
                c.text(14u, t, 0.6f);
                return;
            }
            if (button <= kR3)
            {
                const DiscFit fit(c, 11.0f + dy);
                faceDisc(c, 11.0f + dy, pressed ? 3u : 4u);
                c.circle(1u, 10.0f, 11.0f + dy, 7.4f);
                c.circle(2u, 10.0f, 11.0f + dy, 6.9f);
                c.circle(3u, 10.0f, 11.0f + dy, 6.2f);
                c.circle(7u, 10.0f, 11.0f + dy, 5.2f);
                const Strokes t = textStrokes(button == kL3 ? "LS" : "RS", 10.0f, 11.5f + dy, 0.75f, 0.55f, 0.8f);
                c.text(2u, t, 1.35f);
                c.text(14u, t, 0.55f);
                return;
            }
            // View (two windows) / Menu (three bars) on a flat key, the word under it
            c.rimBox(3u, pressed ? 3u : 7u, 15.0f, 1.0f + dy, 33.0f, 14.0f + dy, 4.0f);
            if (button == kSelect)
            {
                c.rimBox(2u, 0u, 17.0f, 2.0f + dy, 27.0f, 10.0f + dy, 1.0f);
                c.rimBox(2u, 14u, 21.0f, 5.0f + dy, 31.0f, 13.0f + dy, 1.0f);
            }
            else
                for (int k = 0; k < 3; ++k)
                    c.rimBox(2u, 14u, 17.0f, 3.0f + dy + 4.0f * static_cast<float>(k), 31.0f, 6.0f + dy + 4.0f * static_cast<float>(k), 1.0f);
            const Strokes t = textStrokes(button == kSelect ? "VIEW" : "MENU", 24.0f, 19.5f, 0.9f, 0.6f, 0.9f);
            c.text(3u, t, 1.5f);
            c.text(15u, t, 0.6f);
        }

        // A key cap (light top, darker side), the key's label on its top.
        void keyboard(Canvas &c, bool wide, bool pressed, std::string_view label)
        {
            float cx, cy, boxW;
            if (!wide)
            {
                if (pressed)
                {
                    c.rimBox(3u, 7u, 0.0f, 4.0f, 20.0f, 24.0f, 3.0f);
                    c.rimBox(3u, 12u, 0.0f, 3.0f, 20.0f, 22.0f, 3.0f);
                }
                else
                {
                    c.rimBox(3u, 7u, 0.0f, 2.0f, 20.0f, 24.0f, 3.0f);
                    c.rimBox(3u, 12u, 0.0f, 1.0f, 20.0f, 20.0f, 3.0f);
                    c.text(14u, Strokes{{{{3.5f, 2.5f}, {16.5f, 2.5f}}}, 3.5f, 2.5f, 16.5f, 2.5f}, 0.5f);
                }
                cx = 10.0f;
                cy = pressed ? 12.5f : 10.5f;
                boxW = 18.0f;
            }
            else
            {
                if (pressed)
                {
                    c.rimBox(3u, 7u, 6.0f, 5.0f, 42.0f, 25.0f, 4.0f);
                    c.rimBox(3u, 12u, 6.0f, 4.0f, 42.0f, 23.0f, 4.0f);
                }
                else
                {
                    c.rimBox(3u, 7u, 6.0f, 3.0f, 42.0f, 25.0f, 4.0f);
                    c.rimBox(3u, 12u, 6.0f, 2.0f, 42.0f, 21.0f, 4.0f);
                    c.text(14u, Strokes{{{{10.5f, 3.5f}, {37.5f, 3.5f}}}, 10.5f, 3.5f, 37.5f, 3.5f}, 0.5f);
                }
                cx = 24.0f;
                cy = pressed ? 13.5f : 11.5f;
                boxW = 34.0f;
            }
            const size_t n = std::min<size_t>(label.size(), 3u);
            if (n == 0u)
                return;
            const float hw = 0.6f, gap = 0.8f;
            const float fit = (boxW - 1.5f - static_cast<float>(n - 1u) * gap - static_cast<float>(n) * 2.0f * hw) / (4.0f * static_cast<float>(n));
            const float k = std::min(n == 1u ? 1.15f : 1.0f, fit);
            c.text(2u, textStrokes(label.substr(0, n), cx, cy, k, hw, gap), hw);
        }
    }

    bool paintHdIcon(uint32_t button, HdIconSet set, std::string_view label, uint32_t width, uint32_t height, uint32_t scale,
                     const uint32_t (&palette)[16], std::vector<uint32_t> &out)
    {
        const bool wide = height == 64u;
        if (width != 64u || (height != 32u && !wide) || scale < 1u || scale > 8u || button > kStart || wide != (button >= kSelect))
            return false;
        Canvas c(width, height, scale, palette);
        for (uint32_t state = 0; state < 2u; ++state)
        {
            const bool pressed = state == 1u;
            if (wide)
                c.cell(0.0f, 32.0f * static_cast<float>(state), 64.0f, 32.0f * static_cast<float>(state + 1u));
            else
                c.cell(32.0f * static_cast<float>(state), 0.0f, 32.0f * static_cast<float>(state + 1u), 32.0f);
            if (set == HdIconSet::PlayStation)
                playStation(c, button, pressed);
            else if (set == HdIconSet::Xbox)
                xbox(c, button, pressed);
            else
                keyboard(c, wide, pressed, label);
        }
        c.take(out);
        return true;
    }

    void paintMapMarks(const uint8_t *map, const uint32_t (&palette)[16], std::vector<uint32_t> &out)
    {
        std::vector<uint32_t> texels(128u * 64u), twice;
        for (size_t i = 0; i < texels.size(); ++i)
            texels[i] = palette[map[i] & 15u];
        texUpscale2x(TexUpscaleMode::Xbrz2, texels.data(), 128u, 64u, 0u, twice);
        texUpscale2x(TexUpscaleMode::Xbrz2, twice.data(), 256u, 128u, 0u, out);
        // The dot, 6 x 6 texels at the sheet's corner: a disc with its rim, in the same entries (3 the rim, 2 a shade at its inside, 1 the middle).
        for (uint32_t y = 0; y < 28u; ++y)
            for (uint32_t x = 0; x < 28u; ++x)
            {
                constexpr uint32_t kSub = 4u;
                float sum[4] = {}, inside = 0.0f;
                for (uint32_t i = 0; i < kSub * kSub; ++i)
                {
                    const float dx = (static_cast<float>(x) + (static_cast<float>(i % kSub) + 0.5f) / kSub) / 4.0f - 3.0f, dy = (static_cast<float>(y) + (static_cast<float>(i / kSub) + 0.5f) / kSub) / 4.0f - 3.0f;
                    const float r = std::sqrt(dx * dx + dy * dy);
                    inside += r < 3.05f ? 1.0f : 0.0f;
                    const uint32_t c = palette[r < 1.95f ? 1u : r < 2.2f ? 2u : 3u];
                    for (uint32_t k = 0; k < 4u; ++k)
                        sum[k] += static_cast<float>((c >> (8u * k)) & 0xFFu);
                }
                uint32_t texel = 0;
                for (uint32_t k = 0; k < 4u; ++k)
                    texel |= static_cast<uint32_t>(sum[k] / (kSub * kSub) * (k == 3u ? inside / (kSub * kSub) : 1.0f) + 0.5f) << (8u * k);
                out[static_cast<size_t>(y) * 512u + x] = texel;
            }
    }

    void paintHdDpad(uint32_t scale, const uint32_t (&palette)[16], std::vector<uint32_t> &out)
    {
        // Entries of its CLUT: 3 outline, 7 face, 12 light edge, 8 shade, 15 a lit arm. Four arms (up, left, right, down), each to a point near the middle, a gap between them.
        static constexpr Vec kArm[4][5] = {{{6.0f, 0.0f}, {15.0f, 0.0f}, {15.0f, 7.2f}, {10.5f, 11.7f}, {6.0f, 7.2f}},
                                           {{0.0f, 7.0f}, {5.2f, 7.0f}, {10.2f, 12.0f}, {5.2f, 17.0f}, {0.0f, 17.0f}},
                                           {{21.0f, 7.0f}, {15.8f, 7.0f}, {10.8f, 12.0f}, {15.8f, 17.0f}, {21.0f, 17.0f}},
                                           {{6.0f, 24.0f}, {15.0f, 24.0f}, {15.0f, 16.8f}, {10.5f, 12.3f}, {6.0f, 16.8f}}};
        // The light along an arm's edge, inside its outline: two lines each.
        static constexpr Seg kLight[4][2] = {{{{7.5f, 2.0f}, {7.5f, 6.4f}}, {{7.5f, 6.4f}, {9.0f, 7.9f}}},
                                             {{{1.5f, 9.0f}, {1.5f, 14.5f}}, {{1.5f, 14.5f}, {5.0f, 14.5f}}},
                                             {{{19.5f, 9.0f}, {19.5f, 14.5f}}, {{19.5f, 14.5f}, {16.0f, 14.5f}}},
                                             {{{7.5f, 17.6f}, {7.5f, 21.5f}}, {{7.5f, 21.5f}, {13.2f, 21.5f}}}};
        static constexpr uint32_t kUp = 1u, kLeft = 2u, kRight = 4u, kDown = 8u;
        static constexpr uint32_t kLit[6] = {0u, kLeft | kRight, kUp, kLeft, kDown, kRight};
        Canvas c(128u, 64u, scale, palette);
        for (uint32_t k = 0; k < 6u; ++k)
        {
            const float x = 32.0f * static_cast<float>(k & 3u), y = 32.0f * static_cast<float>(k >> 2u);
            c.cell(x, y, x + 32.0f, y + 32.0f);
            for (uint32_t a = 0; a < 4u; ++a)
            {
                const Vec *v = kArm[a];
                const bool lit = (kLit[k] >> a & 1u) != 0u;
                constexpr float kRound = 1.4f; // the corners
                float mx = 0.0f, my = 0.0f;
                for (int i = 0; i < 5; ++i)
                {
                    mx += v[i].x / 5.0f;
                    my += v[i].y / 5.0f;
                }
                // Rounded: the arm cut by a distance, and a disc over what is left.
                // Its corners once for both ins: worked out for every point they were most of the pad's time (18 ms at 3x), on the GS thread.
                Vec corners[2][5];
                for (int in = 0; in < 2; ++in)
                {
                    Vec *q = corners[in];
                    float half[5][3]; // each side's line, moved in by `in` + the round
                    for (int i = 0; i < 5; ++i)
                    {
                        const Vec &f = v[i], &g = v[(i + 1) % 5];
                        float nx = g.y - f.y, ny = f.x - g.x;
                        const float l = std::sqrt(nx * nx + ny * ny), d = (mx - f.x) * nx + (my - f.y) * ny;
                        nx /= d > 0.0f ? l : -l; // to the inside
                        ny /= d > 0.0f ? l : -l;
                        half[i][0] = nx;
                        half[i][1] = ny;
                        half[i][2] = nx * f.x + ny * f.y + static_cast<float>(in) + kRound;
                    }
                    for (int i = 0; i < 5; ++i)
                    {
                        const float *e = half[i], *f = half[(i + 1) % 5], det = e[0] * f[1] - e[1] * f[0];
                        q[i] = {(e[2] * f[1] - e[1] * f[2]) / det, (e[0] * f[2] - e[2] * f[0]) / det};
                    }
                }
                float x0 = 21.0f, y0 = 24.0f, x1 = 0.0f, y1 = 0.0f; // nothing of it lies further out than a texel
                for (const Vec &e : kArm[a])
                {
                    x0 = std::min(x0, std::max(e.x - 1.0f, 0.0f));
                    y0 = std::min(y0, std::max(e.y - 1.0f, 0.0f));
                    x1 = std::max(x1, std::min(e.x + 1.0f, 21.0f));
                    y1 = std::max(y1, std::min(e.y + 1.0f, 24.0f));
                }
                const auto arm = [&](Vec p, int in) { return polyDist(p, corners[in], 5) - kRound; };
                c.fill(3u, x0, y0, x1, y1, [&](Vec p) { return arm(p, 0); });
                // the outline is a texel wide, two along the bottom
                const auto face = [&](Vec p) { return std::max(arm(p, 1), a ? arm({p.x, p.y + 1.0f}, 1) : -1.0e9f); };
                if (lit)
                {
                    c.fill(8u, x0, y0, x1, y1, face);
                    c.fill(15u, x0, y0, x1, y1, [&](Vec p) { return std::max(face(p), arm({p.x, p.y + (a ? 1.6f : 0.6f)}, 1)); });
                    continue;
                }
                c.fill(7u, x0, y0, x1, y1, face);
                c.fill(12u, x0, y0, x1, y1, [&](Vec p) {
                    return std::max(face(p), std::min(segDist(p, kLight[a][0].a, kLight[a][0].b), segDist(p, kLight[a][1].a, kLight[a][1].b)) - 0.45f);
                });
            }
        }
        c.take(out);
    }
}
