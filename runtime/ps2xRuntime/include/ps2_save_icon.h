#pragma once
// The save icon: while a state file is written (ps2x::savestate::saveIconVisible), a small fonstone turning in the
// window's bottom-right corner, a white line running round it. One layout for every renderer (native, PCSX2 GS,
// built-in): layout() turns the window size and the time into filled rectangles, each with its colour and opacity (the
// edges and the shadow are smooth in the opacities); the renderers only fill rectangles. Header only, no dependencies
// (the PCSX2 GS library includes it too). The boot notice draws the same stone() on its card (src/overlay/panel_raster.cpp).

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <vector>

namespace ps2_save_icon
{
    // The icon's size by the smaller window side: the circle of its line is 52 px at 1080.
    inline constexpr double kSize = 59.6 / 1080.0;

    // The fonstone, centred on the pixel corner cx / cy, size pixels across (the outer edge of its line: 0.872 of that). A
    // six-sided crystal turning about its upright axis (6 s a turn), its flat faces slowly brightening; a white line
    // with a round end and a fading tail runs round it (1.5 s a turn); a soft shadow under both. emit(x0, y0, x1, y1,
    // rgb, alpha 0..1): the rectangles never overlap.
    template <typename Emit>
    void stone(int cx, int cy, float size, double seconds, Emit &&emit)
    {
        constexpr float kPi = 3.14159265f;
        size = std::min(size, 384.0f);
        const float u = size / 100.0f;
        const int shift = size >= 220.0f ? 2 : size >= 110.0f ? 1 : 0, coarse = 1 << shift; // the soft shadow is made smaller (half at 4K)
        const int sub = coarse > 1 ? 2 : 4;                             // sample rows per pixel row (exact along the row)
        const int half = (static_cast<int>(0.53f * size) / coarse + 2) * coarse, side = 2 * half; // the shadow's reach
        const float turn = static_cast<float>(seconds / 6.0 - std::floor(seconds / 6.0)); // 0..1 in 6 s
        // Planes side x side: red, green, blue (times the coverage), coverage; cells x cells: the shadow and its work planes.
        const size_t plane = static_cast<size_t>(side) * side;
        static thread_local std::vector<float> store;
        const int cells = side >> shift;
        const size_t cellPlane = static_cast<size_t>(cells) * cells;
        store.assign(plane * 4u + cellPlane * 3u, 0.0f);
        float *const red = store.data(), *const green = red + plane, *const blue = green + plane;
        float *const cover = blue + plane, *const thin = cover + plane, *const shade = thin + cellPlane, *const work = shade + cellPlane;

        // The crystal: per sample row the visible faces' spans between their edges.
        struct Face
        {
            float x0, x1;       // edges at full width, from the axis
            float rgb[3][3];    // upper, middle, lower part
        } faces[4];
        int count = 0;
        const float glow = 0.16f * (0.5f - 0.5f * std::cos(6.0f * kPi * turn));
        const auto tone = [](float v, float *rgb)
        {
            constexpr float kDark[3] = {0, 106, 100}, kLit[3] = {112, 200, 192}, kCentre[3] = {206, 246, 240};
            const float k = std::clamp(v < 0.5f ? v * 2.0f : v * 2.0f - 1.0f, 0.0f, 1.0f);
            for (int c = 0; c < 3; ++c)
                rgb[c] = v < 0.5f ? kDark[c] + (kLit[c] - kDark[c]) * k : kLit[c] + (kCentre[c] - kLit[c]) * k;
        };
        for (int k = 0; k < 6 && count < 4; ++k)
        {
            const float a = 2.0f * kPi * turn + static_cast<float>(k) * kPi / 3.0f, mid = a + kPi / 6.0f;
            if (std::cos(mid) <= 0.0f)
                continue;
            Face &f = faces[count++];
            f.x0 = 19.0f * u * std::sin(a);
            f.x1 = 19.0f * u * std::sin(a + kPi / 3.0f);
            const float light = 0.5f + 0.5f * std::cos(mid + 0.7f); // from the upper left
            tone(light * 0.85f + 0.22f + glow, f.rgb[0]);
            tone(light * 0.95f + glow, f.rgb[1]);
            tone(light * 0.75f - 0.12f + glow, f.rgb[2]);
        }
        const float tall = 36.0f * u, tip = 18.0f * u; // half the height, the height of a pointed end
        for (int row = 0; row < side * sub; ++row)
        {
            const float y = (static_cast<float>(row) + 0.5f) / sub - static_cast<float>(half);
            const float left = tall - std::fabs(y);
            if (left <= 0.0f)
                continue;
            const float wide = std::min(1.0f, left / tip);
            const int part = left >= tip ? 1 : y < 0.0f ? 0 : 2;
            const size_t line = static_cast<size_t>(row / sub) * side;
            for (int i = 0; i < count; ++i)
            {
                const float x0 = static_cast<float>(half) + faces[i].x0 * wide, x1 = static_cast<float>(half) + faces[i].x1 * wide;
                const float *rgb = faces[i].rgb[part];
                for (int x = static_cast<int>(x0); static_cast<float>(x) < x1; ++x)
                {
                    const float c = (std::min(x1, static_cast<float>(x + 1)) - std::max(x0, static_cast<float>(x))) / sub;
                    if (c <= 0.0f)
                        continue;
                    red[line + x] += rgb[0] * c;
                    green[line + x] += rgb[1] * c;
                    blue[line + x] += rgb[2] * c;
                    cover[line + x] += c;
                }
            }
        }

        // The line: 150 degrees behind its head, opacity (part of the way to the head) ^ 1.6.
        const float r = 42.0f * u, hw = std::max(1.6f * u, 0.5f), span = 150.0f / 180.0f * kPi;
        const float head = 2.0f * kPi * (4.0f * turn - std::floor(4.0f * turn)); // clockwise from the top
        const float hx = r * std::sin(head), hy = -r * std::cos(head);
        const float outer = r + hw + 0.5f, inner = std::max(0.0f, r - hw - 0.5f);
        for (int py = 0; py < side; ++py)
        {
            const float y = static_cast<float>(py - half) + 0.5f;
            for (int px = 0; px < side; ++px)
            {
                const float x = static_cast<float>(px - half) + 0.5f, far2 = x * x + y * y;
                if (far2 <= inner * inner || far2 >= outer * outer)
                    continue;
                const float off = std::sqrt(far2) - r;
                float edge = hw + 0.5f - std::fabs(off);
                if (edge <= 0.0f)
                    continue;
                float behind = head - std::atan2(x, -y); // radians behind the head, the round end before it
                behind -= 2.0f * kPi * std::floor(behind / (2.0f * kPi));
                const float round = std::sqrt(std::max(0.0f, hw * hw - off * off)) / r;
                float k = 1.0f;
                if (behind > span)
                {
                    edge = std::min(edge, hw + 0.5f - std::hypot(x - hx, y - hy)); // the round end
                    if (edge <= 0.0f)
                        continue;
                }
                else
                    k = std::min(1.0f, (span - behind + round) / span);
                const float a = std::min(edge, 1.0f) * std::pow(k, 1.6f);
                const size_t at = static_cast<size_t>(py) * side + px;
                const float add = a * (1.0f - cover[at]);
                red[at] += 255.0f * add;
                green[at] += 255.0f * add;
                blue[at] += 255.0f * add;
                cover[at] += add;
            }
        }

        // The shadow: both blurred, 0.6 as strong, a little lower.
        for (int y = 0; y < side; ++y)
            for (int x = 0; x < side; ++x)
                thin[static_cast<size_t>(y >> shift) * cells + (x >> shift)] += cover[static_cast<size_t>(y) * side + x];
        const float sigma = std::max(2.2f * u / coarse, 0.4f), low = 1.4f * u / coarse;
        const int taps = static_cast<int>(std::ceil(3.0f * sigma + low));
        for (int pass = 0; pass < 2; ++pass) // along the rows, then down the columns
        {
            const float down = pass ? low : 0.0f, strength = pass ? 0.6f : 1.0f / static_cast<float>(coarse * coarse);
            const auto bell = [&](int t) { return std::exp(-0.5f * (t - down) * (t - down) / (sigma * sigma)); };
            float sum = 0.0f;
            for (int t = -taps; t <= taps; ++t)
                sum += bell(t);
            const float *const from = pass ? work : thin;
            float *const to = pass ? shade : work;
            for (int t = -taps; t <= taps; ++t)
            {
                const float w = bell(t) / sum * strength;
                const int first = std::max(0, -t), last = cells - std::max(0, t);
                for (int y = pass ? first : 0; y < (pass ? last : cells); ++y)
                {
                    const float *in = from + static_cast<size_t>(y) * cells;
                    float *out = to + static_cast<ptrdiff_t>(pass ? y + t : y) * cells + (pass ? 0 : t);
                    for (int x = pass ? 0 : first; x < (pass ? cells : last); ++x)
                        out[x] += w * in[x];
                }
            }
        }

        // One rectangle per run of equal pixels; the shadow alone in steps of 1/64.
        for (int y = 0; y < side; ++y)
        {
            const size_t line = static_cast<size_t>(y) * side;
            const float *const shadeLine = shade + static_cast<size_t>(y >> shift) * cells;
            uint32_t run = 0;
            int start = 0;
            for (int x = 0; x <= side; ++x)
            {
                uint32_t pixel = 0; // alpha, red, green, blue
                if (x < side)
                {
                    const float c = std::min(cover[line + x], 1.0f), under = shadeLine[x >> shift];
                    if (c < 0.004f)
                        pixel = static_cast<uint32_t>(under * 64.0f + 0.5f) * 255u / 64u << 24u;
                    else
                    {
                        const float a = c + under * (1.0f - c), scale = 1.0f / a;
                        const auto byte = [&](float v) { return static_cast<uint32_t>(std::min(v * scale, 255.0f) + 0.5f); };
                        pixel = (static_cast<uint32_t>(a * 255.0f + 0.5f) << 24u) | (byte(red[line + x]) << 16u) |
                                (byte(green[line + x]) << 8u) | byte(blue[line + x]);
                    }
                }
                if (pixel == run && x < side)
                    continue;
                if (run >> 24u)
                    emit(cx - half + start, cy - half + y, cx - half + x, cy - half + y + 1, run & 0xFFFFFFu,
                         static_cast<float>(run >> 24u) / 255.0f);
                run = pixel;
                start = x;
            }
        }
    }

    // A box in the bottom-right corner the icon keeps clear of (the cutscene skip plate), in window pixels; right = 0:
    // none. While the icon's place overlaps it, the icon sits just above it instead, right edges aligned.
    struct Clear
    {
        int top = 0, right = 0;
    };

    // The save icon in the window's bottom-right corner. seconds: any clock in seconds.
    template <typename Emit>
    void layout(int width, int height, double seconds, Emit &&emit, Clear clear = {})
    {
        if (width < 64 || height < 64)
            return;
        const int unit = height < width ? height : width;
        const double radius = std::round(unit * 0.022);                 // the place: 73 px from both edges at 1080
        const float size = static_cast<float>(unit * kSize); // the line's circle: 52 px at 1080
        const int margin = static_cast<int>(std::lround(unit * 0.045)); // clear of the edge and of TV overscan
        double cx = width - margin - radius, cy = height - margin - radius;
        if (clear.right > 0 && clear.right <= width && clear.top > 0 && clear.top < height)
        {
            const double reach = std::ceil(size * 0.48); // centre to the outer edge, shadow included
            const double gap = std::round(height * (12.0 / 1080.0));
            if (cy + reach > clear.top && cx - reach < clear.right && clear.top - gap - 2 * reach >= 0)
            {
                cx = clear.right - reach;
                cy = clear.top - gap - reach;
            }
        }
        stone(static_cast<int>(cx), static_cast<int>(cy), size, seconds, emit);
    }

    // The native renderer's box to keep clear of (the overlay writes it, the present reads it; same process): top,
    // right, and the area they belong to, 16 bits each; 0 = none. A box of another area size is ignored.
    inline std::atomic<uint64_t> g_nativeClear{0};
    inline void setNativeClear(uint32_t top, uint32_t right, uint32_t areaWidth, uint32_t areaHeight)
    {
        const bool ok = right && top && areaWidth <= 0xFFFFu && areaHeight <= 0xFFFFu && top <= 0xFFFFu && right <= 0xFFFFu;
        g_nativeClear.store(ok ? (uint64_t(top) << 48u) | (uint64_t(right) << 32u) | (uint64_t(areaWidth) << 16u) | areaHeight : 0u,
                            std::memory_order_relaxed);
    }
    inline Clear nativeClear(uint32_t areaWidth, uint32_t areaHeight)
    {
        const uint64_t v = g_nativeClear.load(std::memory_order_relaxed);
        if (!v || ((v >> 16u) & 0xFFFFu) != areaWidth || (v & 0xFFFFu) != areaHeight)
            return {};
        return {static_cast<int>(v >> 48u), static_cast<int>((v >> 32u) & 0xFFFFu)};
    }
}
