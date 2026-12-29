#pragma once
// A character's shadow in its own shape in place of the game's round blot. The game draws a dark square of 70 x 70 units on the ground
// (two triangles, one soft texture for everyone) right before the character. Its four corners give the ground's plane and, with the depth, the way from
// a pixel to a place on that plane; the character's own triangles, seen from the light, are drawn into a small mask (gs_shadow.hlsl), which is laid on
// the ground where the square was. Geometry only here, no renderer: the unit test includes this file alone.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iterator>

namespace toa::render::shadow
{
    // The mask atlas: 8 x 4 cells of 256 pixels, read at half that size.
    constexpr uint32_t kCell = 256u, kCols = 8u, kRows = 4u, kCells = kCols * kRows;
    constexpr double kReach = 110.0;  // units from the square's centre to a cell's edge
    constexpr double kTilt = 0.21256; // tan 12 degrees: the light stands almost overhead
    // Which way a shadow falls and how far: units to the side for each unit of height, along the square's sides. Those lie along the map's own axes (the first
    // along +z, the second along +x), so one pair serves a whole map whatever the camera does.
    struct Light
    {
        double s = 0.8 * kTilt, t = 0.6 * kTilt;
    };
    // towards the light in the map's x and z; degrees: how far it stands off the vertical.
    inline Light lightFrom(double degrees, double x, double z)
    {
        const double l = std::sqrt(x * x + z * z), k = std::tan(degrees * 3.14159265358979 / 180.0);
        return l > 0.0 ? Light{-k * z / l, -k * x / l} : Light{};
    }
    constexpr float kStrength = 1.5f; // times the blot's own darkness: a shape covers less of the ground than the round blot
    // Towards the light in the map's x and z, worked out from the brightness painted on each map's scenery; only maps where that was sure. Sorted by the map's number.
    struct MapLight
    {
        uint32_t map;
        float x, z;
    };
    constexpr double kMapDegrees = 22.0; // off the vertical: short shadows, the same everywhere
    constexpr MapLight kMapLights[] = {
        {32, 0.50f, 0.87f}, // aji_d00e
        {34, 0.46f, 0.89f}, // aji_d02
        {35, 0.46f, 0.89f}, // aji_d03
        {59, 0.57f, 0.82f}, // ani_t00e
        {60, -0.89f, 0.46f}, // ani_t01e
        {67, -0.96f, 0.29f}, // bni_t00e
        {68, 0.71f, 0.70f}, // cap_t00e
        {69, -0.42f, -0.91f}, // cap_t01
        {72, 0.92f, 0.39f}, // cap_t04
        {73, 0.98f, -0.20f}, // cap_t05
        {106, -0.37f, -0.93f}, // cas_d00e
        {135, 0.93f, 0.36f}, // chd_d18
        {139, 0.44f, -0.90f}, // chu_t01e
        {206, 0.74f, -0.67f}, // cpo_t00e
        {209, 0.60f, 0.80f}, // cok_d02e
        {219, -0.96f, -0.27f}, // dis_t07
        {254, -0.35f, 0.94f}, // exd_d02
        {255, -0.31f, 0.95f}, // exe_d00e
        {258, -0.75f, 0.66f}, // exe_d03
        {259, -0.23f, 0.97f}, // exe_d04
        {292, 0.11f, -0.99f}, // for_t00e
        {300, -0.56f, -0.83f}, // gld_d00
        {321, -0.48f, 0.88f}, // hev_d00e
        {329, 0.83f, 0.56f}, // hev_d08
        {331, -0.65f, 0.76f}, // hol_d00e
        {346, 0.60f, 0.80f}, // kin_d00e
        {347, -0.50f, 0.86f}, // kin_d01
        {348, 0.07f, 1.00f}, // kin_d02
        {363, 0.94f, -0.33f}, // las_d10
        {369, 0.39f, -0.92f}, // las_d16
        {370, -0.60f, -0.80f}, // las_d17
        {376, -0.98f, 0.21f}, // mei_t02
        {396, 0.65f, -0.76f}, // mep_t00e
        {401, 0.93f, 0.36f}, // min_t02
        {410, -0.93f, 0.37f}, // mir_d04
        {415, 0.75f, 0.66f}, // mou_d02
        {421, 0.84f, 0.55f}, // mou_d08e
        {422, 0.95f, 0.31f}, // myu_d00e
        {423, 0.50f, 0.87f}, // myu_d01
        {424, 1.00f, -0.04f}, // myu_d02
        {425, 0.82f, -0.57f}, // myu_d03
        {426, -0.91f, 0.41f}, // myu_d04
        {428, -0.09f, 1.00f}, // myu_d06
        {439, -0.97f, 0.26f}, // oas_t00e
        {443, 0.85f, 0.53f}, // org_t00e
        {444, 0.54f, 0.84f}, // org_t01
        {460, 0.53f, 0.85f}, // orp_t00e
        {463, 0.87f, 0.49f}, // riv_d01
        {464, 0.52f, 0.86f}, // riv_d02e
        {474, 0.37f, -0.93f}, // san_d00e
        {487, -0.45f, -0.89f}, // sea_d00
        {489, 0.39f, -0.92f}, // sea_d02
        {506, -0.45f, -0.89f}, // shi_d00
        {511, -0.70f, -0.71f}, // shi_d05
        {512, -0.65f, 0.76f}, // shi_d06
        {513, 0.54f, 0.84f}, // sno_t00e
        {514, 0.41f, 0.91f}, // sno_t01
        {515, 0.43f, 0.90f}, // sno_t02
        {516, 0.25f, 0.97f}, // sno_t03e
        {548, 0.95f, -0.30f}, // snp_t00e
        {557, -1.00f, 0.03f}, // sou_d06
        {561, -1.00f, -0.06f}, // sou_d10
        {562, -1.00f, 0.03f}, // sou_d11
        {563, -1.00f, 0.03f}, // sou_d12
        {564, -1.00f, -0.06f}, // sou_d13
        {571, -0.65f, 0.76f}, // spw_d00e
        {574, -0.50f, 0.86f}, // spw_d03
        {579, 0.96f, 0.29f}, // wat_t00e
        {580, 0.64f, 0.77f}, // wat_t01
        {582, 0.73f, 0.68f}, // wat_t03
        {583, 1.00f, 0.10f}, // wat_t04
        {609, -0.65f, 0.76f}, // wet_d00
        {610, -0.65f, 0.76f}, // wet_d01
        {613, -0.23f, 0.97f}, // yur_t02e
        {614, -0.23f, 0.97f}, // yur_t03
    };
    // The map's own light, or the one almost overhead (Light's default). PS2X_SHADOW_LIGHT=<degrees>,<x>,<z>: tests.
    inline Light lightOf(uint32_t map)
    {
        static const Light asked = [] {
            double v[3] = {};
            const char *e = std::getenv("PS2X_SHADOW_LIGHT");
            return e && std::sscanf(e, "%lf,%lf,%lf", &v[0], &v[1], &v[2]) == 3 && v[0] > 0.0 && v[0] < 60.0 ? lightFrom(v[0], v[1], v[2]) : Light{0.0, 0.0};
        }();
        if (asked.s != 0.0 || asked.t != 0.0)
            return asked;
        const auto at = std::lower_bound(std::begin(kMapLights), std::end(kMapLights), map, [](const MapLight &l, uint32_t m) { return l.map < m; });
        return at != std::end(kMapLights) && at->map == map ? lightFrom(kMapDegrees, at->x, at->z) : Light{};
    }
    constexpr double kAbove = 30.0, kBelow = 50.0; // the ground's height against the floor under the feet that still takes the shadow
    constexpr double kPull = 25.0;    // the game moves the square this far towards the eye so that the floor does not swallow it (measured: 25.0 on every map)
    constexpr double kFar = 7000.0;   // a square further away keeps the game's blot (a character of about 25 GS lines)
    constexpr double kFx = 820.0, kFy = 956.7; // the field's camera on 512 x 448 at 4:3; the square corrects it (wide view, story cameras)

    struct Corner
    {
        double x, y, z, q; // GS pixels in the target, GS Z, 1 / w
    };

    // Z = a * Q + b, exact but for Z's rounding; the same for a whole scene. Learned from corners far apart in depth.
    struct DepthLaw
    {
        double a = 0.0, b = 0.0;
        Corner lo{}, hi{}; // the corners it was learned from: the smallest and the largest Q
        bool known() const { return a > 0.0; }
        // Takes a square's corners in; false when they give no usable law yet (all at one depth).
        bool learn(const std::array<Corner, 4> &c) { return learnFrom(c.data(), 4); }
        // Z's rounding makes the slope uncertain by about 1.4 over the depth it was learned across, so further away a corner may miss by more.
        bool fits(const Corner &p) const
        {
            const double away = std::max({lo.z - p.z, p.z - hi.z, 0.0}), span = std::max(hi.z - lo.z, 24.0);
            return std::abs(a * p.q + b - p.z) <= 2.5 + (hi.q > 0.0 ? 2.0 * away / span : 0.0);
        }
        // A solid thing of the scene: it widens a law that a square gave and that it fits. It never starts one (another camera, a sky, a menu's 3D) nor ends one.
        void learnScene(const Corner &c)
        {
            if (known() && hi.q > 0.0 && fits(c))
                learnFrom(&c, 1);
        }
        bool learnFrom(const Corner *first, int count)
        {
            struct { const Corner *a, *b; const Corner *begin() const { return a; } const Corner *end() const { return b; } } c{first, first + count};
            for (const Corner &p : c)
                if (known() && !fits(p))
                {
                    *this = {}; // another scene
                    break;
                }
            for (const Corner &p : c)
            {
                if (lo.q == 0.0 || p.q < lo.q)
                    lo = p;
                if (p.q > hi.q)
                    hi = p;
            }
            if (!(hi.z - lo.z >= 24.0) || !(hi.q > lo.q))
                return known();
            a = (hi.z - lo.z) / (hi.q - lo.q);
            b = lo.z - a * lo.q;
            return known();
        }
        void set(double a_, double b_) // level B: the program's own numbers
        {
            a = a_;
            b = b_;
            lo = hi = {};
        }
    };

    // From a place on the screen and its Z to the shadow's cell: with d = Z - b, u = (row . (x, y, 1)) / d + row.w. u and v: -1 to 1 over the
    // cell, along the light; h: units above the square's plane.
    struct Frame
    {
        double u[4], v[4], h[4];
        double b = 0.0;
        double depth = 0.0;           // the centre's w
        int32_t box[4] = {0, 0, 0, 0}; // x0, y0, x1, y1: GS pixels the shadow can reach
    };

    inline double det3(const double m[3][3])
    {
        return m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) + m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
    }

    // c: the square's corners in strip order (0-1 and 0-2 are its sides). wide: the wide view's narrower x (1 at 4:3). cx, cy: the picture's centre in target pixels. False: no usable square.
    inline bool makeFrame(const std::array<Corner, 4> &c, const DepthLaw &law, const Light &light, double wide, double cx, double cy, int32_t width, int32_t height, Frame &f)
    {
        if (!law.known())
            return false;
        // The corners' w from the law, so that the square and the pixels agree. p = (x w, y w, w) is linear in space.
        double p[4][3];
        for (int i = 0; i < 4; ++i)
        {
            const double d = c[i].q * law.a;
            if (!(d > 1.0))
                return false;
            const double w = law.a / d;
            p[i][0] = (c[i].x - cx) * w;
            p[i][1] = (c[i].y - cy) * w;
            p[i][2] = w;
        }
        double s[3], t[3], m[3];
        for (int k = 0; k < 3; ++k)
        {
            s[k] = p[1][k] - p[0][k];
            t[k] = p[2][k] - p[0][k];
            m[k] = 0.5 * (p[1][k] + p[2][k]);
        }
        // The camera: 1 / fx^2 and 1 / fy^2 from |s| = |t| = 70 and s . t = 0, held to the usual one where the square says little (seen flat, or small).
        const double X0 = 1.0 / (kFx * kFx * wide * wide), Y0 = 1.0 / (kFy * kFy), side2 = 69.8 * 69.8;
        double X = X0, Y = Y0;
        {
            const double rows[3][3] = {{s[0] * s[0], s[1] * s[1], side2 - s[2] * s[2]}, {t[0] * t[0], t[1] * t[1], side2 - t[2] * t[2]}, {s[0] * t[0], s[1] * t[1], -s[2] * t[2]}};
            // hold: a tenth of the camera's scale is worth as much as a corner a unit off; tie: a zoom moves both by the same factor.
            const double hold = 0.0005 * side2 * side2, tie = 0.2 * side2 * side2;
            double aa = hold + tie, ab = -tie, bb = hold + tie, ra = 0.0, rb = 0.0;
            for (const auto &r : rows) // in relative numbers: X = X0 (1 + a), Y = Y0 (1 + b)
            {
                const double qa = r[0] * X0, qb = r[1] * Y0, rest = r[2] - qa - qb;
                aa += qa * qa;
                ab += qa * qb;
                bb += qb * qb;
                ra += qa * rest;
                rb += qb * rest;
            }
            const double det = aa * bb - ab * ab;
            if (det > 0.0)
            {
                X = X0 * (1.0 + std::clamp((ra * bb - rb * ab) / det, -0.6, 3.0));
                Y = Y0 * (1.0 + std::clamp((rb * aa - ra * ab) / det, -0.6, 3.0));
            }
        }
        const double kx = std::sqrt(X), ky = std::sqrt(Y);
        const double S[3] = {s[0] * kx, s[1] * ky, s[2]}, T[3] = {t[0] * kx, t[1] * ky, t[2]};
        const double ls = std::sqrt(S[0] * S[0] + S[1] * S[1] + S[2] * S[2]), lt = std::sqrt(T[0] * T[0] + T[1] * T[1] + T[2] * T[2]);
        if (!(ls > 40.0 && ls < 110.0 && lt > 40.0 && lt < 110.0))
            return false; // not a character's square
        double up[3] = {S[1] * T[2] - S[2] * T[1], S[2] * T[0] - S[0] * T[2], S[0] * T[1] - S[1] * T[0]};
        double lu = std::sqrt(up[0] * up[0] + up[1] * up[1] + up[2] * up[2]);
        if (!(lu > 0.5 * ls * lt))
            return false;
        // The ground is seen from above, so its normal comes towards the eye; seen almost along the ground, y (down the screen) says it better.
        const double toEye = -(up[0] * m[0] * kx + up[1] * m[1] * ky + up[2] * m[2]);
        const double far2 = m[0] * m[0] * X + m[1] * m[1] * Y + m[2] * m[2];
        if (toEye * toEye > 0.09 * lu * lu * far2 ? toEye < 0.0 : up[1] > 0.0)
            lu = -lu;
        // The three directions in p's space, one unit long, and the way back.
        double e[3][3];
        for (int k = 0; k < 3; ++k)
        {
            const double back = k == 0 ? 1.0 / kx : k == 1 ? 1.0 / ky : 1.0;
            e[k][0] = s[k] / ls;
            e[k][1] = t[k] / lt;
            e[k][2] = up[k] / lu * back;
        }
        const double det = det3(e);
        if (!(std::abs(det) > 1e-9))
            return false;
        double inv[3][3];
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j)
            {
                const int a0 = (j + 1) % 3, a1 = (j + 2) % 3, b0 = (i + 1) % 3, b1 = (i + 2) % 3;
                inv[i][j] = (e[a0][b0] * e[a1][b1] - e[a0][b1] * e[a1][b0]) / det;
            }
        // The floor itself: the square's centre moved back along its line from the eye. A place on that line is the same in p's space.
        const double back = 1.0 + kPull / std::sqrt(m[0] * m[0] * X + m[1] * m[1] * Y + m[2] * m[2]);
        for (double &v : m)
            v *= back;
        // Along the light: a point h above the ground falls h * tilt to the side, a fixed direction of the map (the square's sides do not turn with the character).
        const double lightS = light.s, lightT = light.t, slant = std::sqrt(lightS * lightS + lightT * lightT);
        // A long shadow does not fit round the feet: the cell moves half of it along and grows a little.
        const double along = slant > 0.3 ? 80.0 : 0.0, reach = slant > 0.3 ? 80.0 * slant + 72.0 : kReach, midS = lightS * along, midT = lightT * along;
        double r[3][3];
        for (int k = 0; k < 3; ++k)
        {
            r[0][k] = (inv[0][k] + lightS * inv[2][k]) / reach;
            r[1][k] = (inv[1][k] + lightT * inv[2][k]) / reach;
            r[2][k] = inv[2][k];
        }
        double *out[3] = {f.u, f.v, f.h};
        for (int i = 0; i < 3; ++i)
        {
            // p = a / d * (x - cx, y - cy, 1)
            out[i][0] = r[i][0] * law.a;
            out[i][1] = r[i][1] * law.a;
            out[i][2] = (r[i][2] - r[i][0] * cx - r[i][1] * cy) * law.a;
            out[i][3] = -(r[i][0] * m[0] + r[i][1] * m[1] + r[i][2] * m[2]) - (i == 0 ? midS / reach : i == 1 ? midT / reach : 0.0);
        }
        f.b = law.b;
        f.depth = m[2];
        // Where it can fall on the screen: the corners of the cell at the lowest and the highest ground.
        double x0 = 1e9, y0 = 1e9, x1 = -1e9, y1 = -1e9;
        for (int i = 0; i < 8; ++i)
        {
            const double h = i & 4 ? kAbove : -kBelow, a = (i & 1 ? reach : -reach) + midS - h * lightS, b = (i & 2 ? reach : -reach) + midT - h * lightT;
            double q[3];
            for (int k = 0; k < 3; ++k)
                q[k] = m[k] + e[k][0] * a + e[k][1] * b + e[k][2] * h;
            if (q[2] < 16.0)
            {
                x0 = y0 = 0.0;
                x1 = width;
                y1 = height;
                break;
            }
            const double x = q[0] / q[2] + cx, y = q[1] / q[2] + cy;
            x0 = std::min(x0, x);
            x1 = std::max(x1, x);
            y0 = std::min(y0, y);
            y1 = std::max(y1, y);
        }
        f.box[0] = static_cast<int32_t>(std::clamp(std::floor(x0) - 1.0, 0.0, static_cast<double>(width)));
        f.box[1] = static_cast<int32_t>(std::clamp(std::floor(y0) - 1.0, 0.0, static_cast<double>(height)));
        f.box[2] = static_cast<int32_t>(std::clamp(std::ceil(x1) + 2.0, 0.0, static_cast<double>(width)));
        f.box[3] = static_cast<int32_t>(std::clamp(std::ceil(y1) + 2.0, 0.0, static_cast<double>(height)));
        return f.box[0] < f.box[2] && f.box[1] < f.box[3];
    }

    // Is this place of the scene a part of the character that stands on the square?
    inline bool isNear(const Frame &f, double x, double y, double z)
    {
        const double d = z - f.b;
        if (!(d > 1.0))
            return false;
        const auto at = [&](const double *r) { return (r[0] * x + r[1] * y + r[2]) / d + r[3]; };
        const double u = at(f.u), v = at(f.v), h = at(f.h);
        return u > -1.2 && u < 1.2 && v > -1.2 && v < 1.2 && h > -40.0 && h < 260.0;
    }
}
