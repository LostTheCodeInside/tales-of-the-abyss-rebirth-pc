// PS2X_NATIVE_TEX_UPSCALE (gs_tex_upscale.h): the worker, the content cache and the 2x scalers.

#include "gs_tex_upscale.h"
#include "gs_tex_cache.h"
#include "gs_tex_disc.h"
#include "gs_tex_prebake.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <stdexcept>
#include <unordered_set>

#ifdef TOA_HAVE_XBRZ
#include "xbrz.h"
#endif

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <pthread.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace toa::render
{
    namespace
    {
        // The worker runs below the game's threads (EE, VU, GS): a late upscale only shows the 1x texture longer.
        void lowerThisThread()
        {
#ifdef _WIN32
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#elif defined(__linux__)
            pthread_setname_np(pthread_self(), "TexUpscale");
            setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), 10); // a Linux thread has its own nice value
#elif defined(__APPLE__)
            pthread_setname_np("TexUpscale");
            pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0); // below the game's threads (default QoS)
#endif
        }

        inline uint32_t channel(uint32_t c, uint32_t i) { return (c >> (8u * i)) & 0xFFu; }

        // The texture with kTexUpscalePad texels more on each side: wrapped on a repeating axis, else its edge texel.
        void pad(const uint32_t *texels, uint32_t w, uint32_t h, uint8_t wrap, std::vector<uint32_t> &out)
        {
            const uint32_t P = kTexUpscalePad, pw = w + 2u * P, ph = h + 2u * P;
            out.resize(static_cast<size_t>(pw) * ph);
            const auto axis = [](int64_t c, uint32_t n, bool repeat) -> uint32_t {
                if (repeat)
                    return static_cast<uint32_t>(((c % n) + n) % n);
                return static_cast<uint32_t>(std::clamp<int64_t>(c, 0, static_cast<int64_t>(n) - 1));
            };
            for (uint32_t y = 0; y < ph; ++y)
            {
                const uint32_t sy = axis(static_cast<int64_t>(y) - P, h, (wrap & kTexUpscaleWrapV) != 0u);
                for (uint32_t x = 0; x < pw; ++x)
                    out[static_cast<size_t>(y) * pw + x] = texels[static_cast<size_t>(sy) * w + axis(static_cast<int64_t>(x) - P, w, (wrap & kTexUpscaleWrapU) != 0u)];
            }
        }

        // Texel-centre bilinear 2x, as a GPU samples (output texel centres at (o + 0.5) / 2 - 0.5), clamped at the edges.
        void bilinear2x(const uint32_t *src, uint32_t w, uint32_t h, std::vector<uint32_t> &out)
        {
            const uint32_t ow = 2u * w, oh = 2u * h;
            out.resize(static_cast<size_t>(ow) * oh);
            for (uint32_t oy = 0; oy < oh; ++oy)
            {
                const float sy = (static_cast<float>(oy) + 0.5f) * 0.5f - 0.5f;
                const float fy0 = std::floor(sy), fy = sy - fy0;
                const uint32_t y0 = static_cast<uint32_t>(std::clamp<int64_t>(static_cast<int64_t>(fy0), 0, h - 1));
                const uint32_t y1 = static_cast<uint32_t>(std::clamp<int64_t>(static_cast<int64_t>(fy0) + 1, 0, h - 1));
                for (uint32_t ox = 0; ox < ow; ++ox)
                {
                    const float sx = (static_cast<float>(ox) + 0.5f) * 0.5f - 0.5f;
                    const float fx0 = std::floor(sx), fx = sx - fx0;
                    const uint32_t x0 = static_cast<uint32_t>(std::clamp<int64_t>(static_cast<int64_t>(fx0), 0, w - 1));
                    const uint32_t x1 = static_cast<uint32_t>(std::clamp<int64_t>(static_cast<int64_t>(fx0) + 1, 0, w - 1));
                    const uint32_t c00 = src[static_cast<size_t>(y0) * w + x0], c10 = src[static_cast<size_t>(y0) * w + x1];
                    const uint32_t c01 = src[static_cast<size_t>(y1) * w + x0], c11 = src[static_cast<size_t>(y1) * w + x1];
                    uint32_t c = 0;
                    for (uint32_t i = 0; i < 4u; ++i)
                    {
                        const float top = channel(c00, i) + (static_cast<float>(channel(c10, i)) - channel(c00, i)) * fx;
                        const float bottom = channel(c01, i) + (static_cast<float>(channel(c11, i)) - channel(c01, i)) * fx;
                        const float v = std::clamp(top + (bottom - top) * fy + 0.5f, 0.0f, 255.0f);
                        c |= static_cast<uint32_t>(v) << (8u * i);
                    }
                    out[static_cast<size_t>(oy) * ow + ox] = c;
                }
            }
        }

        // xBRZ 2x on RGBA8 (R low). Without the xBRZ source built in: each texel repeated (the start line says so).
        void xbrz2x(const uint32_t *src, uint32_t w, uint32_t h, std::vector<uint32_t> &out)
        {
            const uint32_t ow = 2u * w, oh = 2u * h;
            out.resize(static_cast<size_t>(ow) * oh);
#ifdef TOA_HAVE_XBRZ
            // xBRZ takes ARGB (A high, B low). The unbuffered colour distance: the buffered one keeps a 64 MB table for good.
            std::vector<uint32_t> argb(static_cast<size_t>(w) * h);
            for (size_t i = 0; i < argb.size(); ++i)
            {
                const uint32_t c = src[i];
                argb[i] = (c & 0xFF00FF00u) | ((c & 0xFFu) << 16u) | ((c >> 16u) & 0xFFu);
            }
            xbrz::scale(2, argb.data(), out.data(), static_cast<int>(w), static_cast<int>(h), xbrz::ColorFormat::argbUnbuffered);
            for (uint32_t &c : out)
                c = (c & 0xFF00FF00u) | ((c & 0xFFu) << 16u) | ((c >> 16u) & 0xFFu);
#else
            for (uint32_t oy = 0; oy < oh; ++oy)
                for (uint32_t ox = 0; ox < ow; ++ox)
                    out[static_cast<size_t>(oy) * ow + ox] = src[static_cast<size_t>(oy / 2u) * w + ox / 2u];
#endif
        }

        // 1 where the texel is fine noise (most of its 8 neighbours differ clearly in colour), 0 where it is flat or on one
        // edge (about 3 of 8 differ); spread by a 3x3 maximum so a noisy patch's border is taken whole.
        void noiseMask(const uint32_t *src, uint32_t w, uint32_t h, std::vector<float> &mask)
        {
            std::vector<float> m(static_cast<size_t>(w) * h);
            const auto at = [&](int64_t x, int64_t y) {
                return src[static_cast<size_t>(std::clamp<int64_t>(y, 0, h - 1)) * w + static_cast<size_t>(std::clamp<int64_t>(x, 0, w - 1))];
            };
            for (uint32_t y = 0; y < h; ++y)
                for (uint32_t x = 0; x < w; ++x)
                {
                    const uint32_t c = src[static_cast<size_t>(y) * w + x];
                    int count = 0;
                    for (int dy = -1; dy <= 1; ++dy)
                        for (int dx = -1; dx <= 1; ++dx)
                        {
                            if (!dx && !dy)
                                continue;
                            const uint32_t n = at(static_cast<int64_t>(x) + dx, static_cast<int64_t>(y) + dy);
                            int d = 0;
                            for (uint32_t i = 0; i < 3u; ++i)
                                d = std::max(d, std::abs(static_cast<int>(channel(n, i)) - static_cast<int>(channel(c, i))));
                            count += d > 12 ? 1 : 0;
                        }
                    m[static_cast<size_t>(y) * w + x] = std::clamp((static_cast<float>(count) - 4.5f) / 2.0f, 0.0f, 1.0f);
                }
            mask.resize(m.size());
            for (uint32_t y = 0; y < h; ++y)
                for (uint32_t x = 0; x < w; ++x)
                {
                    float v = 0.0f;
                    for (int dy = -1; dy <= 1; ++dy)
                        for (int dx = -1; dx <= 1; ++dx)
                        {
                            const size_t yy = static_cast<size_t>(std::clamp<int64_t>(static_cast<int64_t>(y) + dy, 0, h - 1));
                            const size_t xx = static_cast<size_t>(std::clamp<int64_t>(static_cast<int64_t>(x) + dx, 0, w - 1));
                            v = std::max(v, m[yy * w + xx]);
                        }
                    mask[static_cast<size_t>(y) * w + x] = v;
                }
        }

        // The mask at 2x, bilinear as bilinear2x.
        float maskAt(const std::vector<float> &mask, uint32_t w, uint32_t h, uint32_t ox, uint32_t oy)
        {
            const float sx = (static_cast<float>(ox) + 0.5f) * 0.5f - 0.5f, sy = (static_cast<float>(oy) + 0.5f) * 0.5f - 0.5f;
            const float fx0 = std::floor(sx), fy0 = std::floor(sy), fx = sx - fx0, fy = sy - fy0;
            const auto m = [&](int64_t x, int64_t y) {
                return mask[static_cast<size_t>(std::clamp<int64_t>(y, 0, h - 1)) * w + static_cast<size_t>(std::clamp<int64_t>(x, 0, w - 1))];
            };
            const int64_t x0 = static_cast<int64_t>(fx0), y0 = static_cast<int64_t>(fy0);
            const float top = m(x0, y0) + (m(x0 + 1, y0) - m(x0, y0)) * fx;
            const float bottom = m(x0, y0 + 1) + (m(x0 + 1, y0 + 1) - m(x0, y0 + 1)) * fx;
            return top + (bottom - top) * fy;
        }

        uint64_t contentHash(const std::vector<uint32_t> &texels)
        {
            uint64_t h = 0x9E3779B97F4A7C15ull ^ (static_cast<uint64_t>(texels.size()) * 0xC2B2AE3D27D4EB4Full);
            for (uint32_t c : texels)
            {
                h = (h ^ c) * 0xFF51AFD7ED558CCDull;
                h ^= h >> 31u;
            }
            return h;
        }
    }

    TexUpscaleMode parseTexUpscaleMode(const char *value, bool &known)
    {
        known = true;
        if (!value || !*value || std::strcmp(value, "off") == 0 || std::strcmp(value, "0") == 0)
            return TexUpscaleMode::Off;
        if (std::strcmp(value, "xbrz2") == 0)
            return TexUpscaleMode::Xbrz2;
        if (std::strcmp(value, "hybrid2") == 0)
            return TexUpscaleMode::Hybrid2;
        if (std::strcmp(value, "esrgan") == 0)
            return TexUpscaleMode::Esrgan;
        known = false;
        return TexUpscaleMode::Off;
    }

    const char *texUpscaleModeName(TexUpscaleMode mode)
    {
        switch (mode)
        {
        case TexUpscaleMode::Xbrz2:
            return "xbrz2";
        case TexUpscaleMode::Hybrid2:
            return "hybrid2";
        case TexUpscaleMode::Esrgan:
            return "esrgan";
        default:
            return "off";
        }
    }

    bool texUpscaleHasXbrz()
    {
#ifdef TOA_HAVE_XBRZ
        return true;
#else
        return false;
#endif
    }

    void texUpscale2x(TexUpscaleMode mode, const uint32_t *texels, uint32_t width, uint32_t height, uint8_t wrap, std::vector<uint32_t> &out)
    {
        const uint32_t P = kTexUpscalePad, pw = width + 2u * P, ph = height + 2u * P;
        std::vector<uint32_t> padded, scaled;
        pad(texels, width, height, wrap, padded);
        xbrz2x(padded.data(), pw, ph, scaled);
        if (mode == TexUpscaleMode::Hybrid2)
        {
            std::vector<uint32_t> smooth;
            std::vector<float> mask;
            bilinear2x(padded.data(), pw, ph, smooth);
            noiseMask(padded.data(), pw, ph, mask);
            for (uint32_t oy = 0; oy < 2u * ph; ++oy)
                for (uint32_t ox = 0; ox < 2u * pw; ++ox)
                {
                    const size_t i = static_cast<size_t>(oy) * 2u * pw + ox;
                    const float t = maskAt(mask, pw, ph, ox, oy);
                    uint32_t c = 0;
                    for (uint32_t k = 0; k < 4u; ++k)
                    {
                        const float v = channel(smooth[i], k) * t + channel(scaled[i], k) * (1.0f - t) + 0.5f;
                        c |= static_cast<uint32_t>(std::clamp(v, 0.0f, 255.0f)) << (8u * k);
                    }
                    scaled[i] = c;
                }
        }
        // Cropped back to the texture's own texels.
        const uint32_t ow = 2u * width, oh = 2u * height, sw = 2u * pw;
        out.resize(static_cast<size_t>(ow) * oh);
        for (uint32_t y = 0; y < oh; ++y)
            std::memcpy(out.data() + static_cast<size_t>(y) * ow, scaled.data() + static_cast<size_t>(y + 2u * P) * sw + 2u * P, ow * sizeof(uint32_t));
    }

    uint64_t texContentHash(const std::vector<uint32_t> &texels) { return contentHash(texels); }

    const char *esrganRule(const uint32_t *t, uint32_t w, uint32_t h, bool palette8)
    {
        if (w < 8u || h < 8u || w > 512u || h > 512u)
            return "size";
        const size_t n = static_cast<size_t>(w) * h;
        if (!palette8)
        {
            uint32_t seen[16];
            uint32_t count = 0;
            for (size_t i = 0; i < n && count <= 16u; ++i)
            {
                bool known = false;
                for (uint32_t k = 0; k < count && !known; ++k)
                    known = seen[k] == t[i];
                if (!known)
                {
                    if (count == 16u)
                        ++count; // a 17th colour
                    else
                        seen[count++] = t[i];
                }
            }
            if (count <= 16u)
                return "colours";
        }
        std::array<uint8_t, 256> level{};
        uint32_t amax = 0, alev = 0;
        size_t zero = 0;
        bool grey = true;
        for (size_t i = 0; i < n; ++i)
        {
            const uint32_t a = t[i] >> 24, r = t[i] & 0xffu, g = (t[i] >> 8) & 0xffu, b = (t[i] >> 16) & 0xffu;
            alev += level[a] ? 0u : 1u;
            level[a] = 1u;
            amax = std::max(amax, a);
            zero += a == 0u ? 1u : 0u;
            grey = grey && r == g && g == b;
        }
        const auto alphaAt = [&](int64_t x, int64_t y) -> int64_t {
            return x < 0 || y < 0 || x >= static_cast<int64_t>(w) || y >= static_cast<int64_t>(h) ? -1 : static_cast<int64_t>(t[static_cast<size_t>(y) * w + static_cast<size_t>(x)] >> 24);
        };
        if (alev > 2u) // partial alpha away from the alpha-0 rim (outside the texture counts as alpha 0)
        {
            size_t vis = 0, part = 0, rim = 0;
            for (uint32_t y = 0; y < h; ++y)
                for (uint32_t x = 0; x < w; ++x)
                {
                    const uint32_t a = t[static_cast<size_t>(y) * w + x] >> 24;
                    vis += a > 0u ? 1u : 0u;
                    if (a == 0u || a >= amax)
                        continue;
                    ++part;
                    bool nearZero = false;
                    for (int dy = -1; dy <= 1 && !nearZero; ++dy)
                        for (int dx = -1; dx <= 1 && !nearZero; ++dx)
                            nearZero = (dx || dy) && alphaAt(static_cast<int64_t>(x) + dx, static_cast<int64_t>(y) + dy) <= 0;
                    rim += nearZero ? 1u : 0u;
                }
            if (vis && static_cast<double>(part - rim) > 0.25 * static_cast<double>(vis))
                return "alpha";
        }
        uint32_t islands = 0;
        if (zero > 0u && zero < n) // islands of alpha > 0 (4-connected), each at least 0.5 % of the area
        {
            const size_t minSize = std::max<size_t>(4u, static_cast<size_t>(std::ceil(0.005 * static_cast<double>(n))));
            std::vector<uint8_t> done(n);
            std::vector<uint32_t> stack;
            for (size_t i = 0; i < n; ++i)
            {
                if (done[i] || (t[i] >> 24) == 0u)
                    continue;
                size_t size = 0;
                done[i] = 1u;
                stack.assign(1u, static_cast<uint32_t>(i));
                while (!stack.empty())
                {
                    const uint32_t j = stack.back();
                    stack.pop_back();
                    ++size;
                    const uint32_t x = j % w, y = j / w;
                    const auto push = [&](uint32_t k) {
                        if (!done[k] && (t[k] >> 24) != 0u)
                        {
                            done[k] = 1u;
                            stack.push_back(k);
                        }
                    };
                    if (x > 0u) push(j - 1u);
                    if (x + 1u < w) push(j + 1u);
                    if (y > 0u) push(j - w);
                    if (y + 1u < h) push(j + w);
                }
                islands += size >= minSize ? 1u : 0u;
            }
        }
        if (grey && alev == 2u && islands > 4u)
            return "font";
        if (islands > 4u)
            return "atlas";
        // Wrap seams: on each axis the step from the last line to the first is no larger than 1.5 interior steps, the edge
        // lines are not flat (their spread at least 0.3 of the texture's) and the texture is not flat (steps of 0.5 luma).
        std::vector<double> L(n);
        double mean = 0;
        for (size_t i = 0; i < n; ++i)
        {
            L[i] = 0.299 * (t[i] & 0xffu) + 0.587 * ((t[i] >> 8) & 0xffu) + 0.114 * ((t[i] >> 16) & 0xffu);
            mean += L[i];
        }
        mean /= static_cast<double>(n);
        double var = 0;
        for (double v : L)
            var += (v - mean) * (v - mean);
        const double sd = std::sqrt(var / static_cast<double>(n));
        const auto spread = [](const std::vector<double> &v) {
            double m = 0, q = 0;
            for (double x : v)
                m += x;
            m /= static_cast<double>(v.size());
            for (double x : v)
                q += (x - m) * (x - m);
            return std::sqrt(q / static_cast<double>(v.size()));
        };
        const auto axisTiles = [&](bool u) {
            const uint32_t lines = u ? w : h, along = u ? h : w; // u: columns (x), v: rows (y)
            const auto at = [&](uint32_t line, uint32_t k) { return u ? L[static_cast<size_t>(k) * w + line] : L[static_cast<size_t>(line) * w + k]; };
            double adj = 0, d = 0;
            for (uint32_t line = 0; line + 1u < lines; ++line)
                for (uint32_t k = 0; k < along; ++k)
                    adj += std::fabs(at(line + 1u, k) - at(line, k));
            adj /= static_cast<double>(lines - 1u) * along;
            std::vector<double> first(along), last(along);
            for (uint32_t k = 0; k < along; ++k)
            {
                first[k] = at(0u, k);
                last[k] = at(lines - 1u, k);
                d += std::fabs(first[k] - last[k]);
            }
            d /= along;
            const double e = sd > 0 ? (spread(first) + spread(last)) / 2.0 / sd : 0.0;
            return adj >= 0.5 && e >= 0.3 && d <= 1.5 * adj;
        };
        if (axisTiles(true) && axisTiles(false))
            return "tiles";
        return nullptr;
    }

    void texDownscaleArea(const uint32_t *x4, uint32_t w, uint32_t h, uint32_t scale, std::vector<uint32_t> &out)
    {
        const uint32_t ow = w * scale, oh = h * scale, iw = 4u * w;
        out.resize(static_cast<size_t>(ow) * oh);
        if (scale == 4u)
        {
            std::memcpy(out.data(), x4, out.size() * sizeof(uint32_t));
            return;
        }
        // In units of 1 / (4 scale) of a 1x texel a 4x texel spans `scale` units, an output texel 4: per axis each output
        // texel takes the 4x texels it overlaps, weighted by the overlap (the weights add up to 4).
        struct Tap
        {
            uint32_t at, weight;
        };
        const auto taps = [&](uint32_t o, std::array<Tap, 3> &list) {
            uint32_t count = 0;
            const uint32_t lo = 4u * o, hi = lo + 4u;
            for (uint32_t i = lo / scale; i * scale < hi; ++i)
            {
                const uint32_t a = std::max(lo, i * scale), b = std::min(hi, (i + 1u) * scale);
                if (b > a)
                    list[count++] = {i, b - a};
            }
            return count;
        };
        std::array<Tap, 3> tx{}, ty{};
        for (uint32_t oy = 0; oy < oh; ++oy)
        {
            const uint32_t ny = taps(oy, ty);
            for (uint32_t ox = 0; ox < ow; ++ox)
            {
                const uint32_t nx = taps(ox, tx);
                uint32_t sum[4] = {8u, 8u, 8u, 8u}; // rounding of the /16
                for (uint32_t j = 0; j < ny; ++j)
                    for (uint32_t i = 0; i < nx; ++i)
                    {
                        const uint32_t c = x4[static_cast<size_t>(ty[j].at) * iw + tx[i].at], wgt = ty[j].weight * tx[i].weight;
                        for (uint32_t k = 0; k < 4u; ++k)
                            sum[k] += ((c >> (8u * k)) & 0xffu) * wgt;
                    }
                out[static_cast<size_t>(oy) * ow + ox] = (sum[0] >> 4) | (sum[1] >> 4) << 8u | (sum[2] >> 4) << 16u | (sum[3] >> 4) << 24u;
            }
        }
    }

    TexUpscaler::TexUpscaler(TexUpscaleMode mode, size_t hostBudget, uint32_t aiScale)
        : m_mode(mode), m_hostBudget(hostBudget), m_aiScale(std::clamp(aiScale, 2u, 4u))
    {
        // PS2X_NATIVE_ESRGAN_STANDIN=1 (tests on a software device, where the network takes minutes a texture): xbrz2 twice
        // in the network's place; everything around it (queue, store, scale, hand-over) is the same.
        const char *standIn = std::getenv("PS2X_NATIVE_ESRGAN_STANDIN");
        m_standIn = mode == TexUpscaleMode::Esrgan && standIn && *standIn == '1';
        m_ms.reserve(kMsKept);
        m_thread = std::thread([this] { run(); });
        // The in-game bake: the network thread from the start (it makes the network once), the feeder beside it.
        const char *bake = std::getenv("PS2X_NATIVE_TEX_BAKE");
        if (mode == TexUpscaleMode::Esrgan && bake && *bake && std::string(bake) != "0" && disk())
        {
            m_bakeSource = bake;
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_aiStarted)
            {
                m_aiStarted = true;
                m_aiThread = std::thread([this] { runAi(); });
            }
            m_bakeThread = std::thread([this] { runBake(); });
            std::fprintf(stderr, "[tex-upscale] esrgan in-game bake: on (PS2X_NATIVE_TEX_BAKE), the disc's textures not on disk while playing, "
                                 "runtime textures first, paced\n");
        }
    }

    namespace
    {
        void texPaceReport(); // the paced runner's line (below)
        void itemAskNote(float ms, bool ok); // an item picture: ask -> network copy (below)
        void itemAskReport();
    }

    TexUpscaler::~TexUpscaler()
    {
        m_stopping = true;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_stop = true;
        }
        m_wake.notify_all();
        m_aiWake.notify_all();
        m_urgentDone.notify_all();
        m_bakeRoom.notify_all();
        if (m_thread.joinable())
            m_thread.join();
        if (m_bakeThread.joinable())
            m_bakeThread.join();
        if (m_aiThread.joinable())
            m_aiThread.join();
        if (!m_bakeSource.empty())
            std::fprintf(stderr, "[tex-upscale] esrgan in-game bake: %llu stored, %llu failed, %llu on disk already, %llu waits for the "
                                 "writer lock%s, %s\n",
                         static_cast<unsigned long long>(m_bakeStored), static_cast<unsigned long long>(m_bakeFailed),
                         static_cast<unsigned long long>(m_bakeSkipped.load()), static_cast<unsigned long long>(m_bakeWriterWaits),
                         m_bakeWaitWriter ? " (still waiting)" : "",
                         m_bakeOff ? "stopped (the network failed)" : m_bakeEnd == 1 ? "the scope is on disk" : m_bakeEnd == 2 ? "the cache's share is full" : "not finished");
        if (m_mode == TexUpscaleMode::Esrgan)
            std::fprintf(stderr, "[tex-upscale] esrgan class: %llu jobs, %llu kept on xbrz2 by a texel rule, network copies %llu from memory, "
                                 "%llu from disk, %llu from the network (late), %llu failed, %llu cut by the game's end, %llu dropped (queue full, most waiting %zu), "
                                 "scale %u\n",
                         static_cast<unsigned long long>(m_esrJobs), static_cast<unsigned long long>(m_esrRuled),
                         static_cast<unsigned long long>(m_esrMemory), static_cast<unsigned long long>(m_esrDisk),
                         static_cast<unsigned long long>(m_esrNet), static_cast<unsigned long long>(m_esrFailed), static_cast<unsigned long long>(m_esrCut),
                         static_cast<unsigned long long>(m_esrDropped), m_esrQueueMax, m_aiScale);
        std::fprintf(stderr, "[tex-upscale] worker copy times: %llu disk reads %.1f ms (max %.2f), %llu AF level sets %.1f ms (max %.2f)\n",
                     static_cast<unsigned long long>(m_diskN), m_diskUs / 1000.0, m_diskMaxUs / 1000.0,
                     static_cast<unsigned long long>(m_levelsN.load()), m_levelsUs.load() / 1000.0, m_levelsMaxUs.load() / 1000.0);
        if (!m_netMs.empty() && (m_net || m_standIn)) // both threads are joined: m_netMs is ours now
        {
            std::vector<float> ms = m_netMs;
            std::sort(ms.begin(), ms.end());
            const auto at = [&](double q) { return ms[std::min(ms.size() - 1, static_cast<size_t>(q * static_cast<double>(ms.size())))]; };
            std::fprintf(stderr, "[tex-upscale] esrgan: %u pictures through the network on %s, ms p50 %.1f p99 %.1f max %.1f\n",
                         m_netScaled, m_net ? m_net->device().c_str() : "the stand-in", at(0.5), at(0.99), ms.back());
            texPaceReport();
        }
        itemAskReport();
        if (m_disk)
        {
            const TexDiskCacheStats d = m_disk->stats();
            std::fprintf(stderr, "[tex-upscale] esrgan disk cache: %llu read (%llu pinned), %llu written, %llu rejected, %llu removed past the cap, "
                                 "%llu not written (another process writes), %.1f MB (%.1f MB pinned) in %s\n",
                         static_cast<unsigned long long>(d.read), static_cast<unsigned long long>(d.readBaked), static_cast<unsigned long long>(d.written),
                         static_cast<unsigned long long>(d.rejected), static_cast<unsigned long long>(d.evicted),
                         static_cast<unsigned long long>(d.notWriter), static_cast<double>(d.bytes) / 1048576.0,
                         static_cast<double>(d.pinnedBytes) / 1048576.0, m_disk->folder().string().c_str());
        }
    }

    bool TexUpscaler::submit(TexUpscaleJob &&job)
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_stop || m_jobs.size() >= kMaxJobs || m_jobBytes + job.bytes.size() > kMaxJobBytes)
            {
                ++m_full;
                return false;
            }
            m_jobBytes += job.bytes.size();
            m_jobs.push_back(std::move(job));
            ++m_queued;
            m_queueMax = std::max(m_queueMax, m_jobs.size());
            m_queueBytesMax = std::max(m_queueBytesMax, m_jobBytes);
        }
        m_wake.notify_one();
        return true;
    }

    void TexUpscaler::cancel(uint64_t tag)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto it = m_jobs.begin(); it != m_jobs.end(); ++it)
            if (it->tag == tag)
            {
                m_jobBytes -= it->bytes.size();
                m_jobs.erase(it);
                ++m_cancelled;
                break;
            }
        for (auto it = m_aiJobs.begin(); it != m_aiJobs.end(); ++it)
            if (it->tag == tag)
            {
                m_aiBytes -= it->texels.size() * sizeof(uint32_t);
                m_aiJobs.erase(it);
                break;
            }
    }

    void TexUpscaler::cancelAll()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_cancelled += m_jobs.size();
        m_jobs.clear();
        m_jobBytes = 0;
        m_aiJobs.clear();
        m_aiBytes = 0;
    }

    uint32_t texCopyLevels(const uint32_t *texels, uint32_t width, uint32_t height, uint32_t scale, std::vector<uint32_t> &out)
    {
        out.clear();
        uint32_t count = 1u;
        while ((scale >> count) != 0u && (std::max(width, height) >> count) != 0u)
            ++count;
        if (count < 2u)
            return 1u;
        size_t total = 0;
        for (uint32_t i = 1; i < count; ++i)
            total += static_cast<size_t>(std::max(width >> i, 1u)) * std::max(height >> i, 1u);
        out.resize(total);
        const uint32_t *from = texels;
        uint32_t fw = width, fh = height;
        size_t at = 0;
        for (uint32_t i = 1; i < count; ++i)
        {
            const uint32_t w = std::max(width >> i, 1u), h = std::max(height >> i, 1u);
            uint32_t *to = out.data() + at;
            for (uint32_t y = 0; y < h; ++y)
            {
                const uint32_t y0 = std::min(2u * y, fh - 1u), y1 = std::min(2u * y + 1u, fh - 1u);
                for (uint32_t x = 0; x < w; ++x)
                {
                    const uint32_t x0 = std::min(2u * x, fw - 1u), x1 = std::min(2u * x + 1u, fw - 1u);
                    const uint32_t a = from[static_cast<size_t>(y0) * fw + x0], b = from[static_cast<size_t>(y0) * fw + x1];
                    const uint32_t c = from[static_cast<size_t>(y1) * fw + x0], d = from[static_cast<size_t>(y1) * fw + x1];
                    uint32_t px = 0;
                    for (uint32_t sh = 0; sh < 32u; sh += 8u)
                    {
                        const uint32_t sum = ((a >> sh) & 0xFFu) + ((b >> sh) & 0xFFu) + ((c >> sh) & 0xFFu) + ((d >> sh) & 0xFFu);
                        px |= ((sum + 2u) >> 2u) << sh;
                    }
                    to[static_cast<size_t>(y) * w + x] = px;
                }
            }
            from = to;
            fw = w;
            fh = h;
            at += static_cast<size_t>(w) * h;
        }
        return count;
    }

    void TexUpscaler::addLevels(TexUpscaleResult &r) const
    {
        if (!r.texels || !m_levels.load(std::memory_order_relaxed))
            return;
        const uint32_t w = r.width * r.scale, h = r.height * r.scale;
        if (r.texels->size() != static_cast<size_t>(w) * h)
            return;
        try
        {
            const auto l0 = std::chrono::steady_clock::now();
            auto mips = std::make_shared<std::vector<uint32_t>>();
            const uint32_t count = texCopyLevels(r.texels->data(), w, h, r.scale, *mips);
            const uint64_t us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - l0).count());
            m_levelsUs += us; ++m_levelsN;
            for (uint64_t m = m_levelsMaxUs.load(); us > m && !m_levelsMaxUs.compare_exchange_weak(m, us);) {}
            if (count > 1u)
            {
                r.mips = std::move(mips);
                r.levels = static_cast<uint8_t>(count);
            }
        }
        catch (const std::exception &)
        {
            // no memory for the levels: the copy goes without them (its draws keep the 1x texture under AF)
        }
    }

    void TexUpscaler::take(std::vector<TexUpscaleResult> &out)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (TexUpscaleResult &r : m_results)
            out.push_back(std::move(r));
        m_results.clear();
        m_ready.store(0u, std::memory_order_release);
    }

    void TexUpscaler::waitIdle()
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_idle.wait(lock, [this] { return m_stop || (m_jobs.empty() && !m_busy && m_aiJobs.empty() && !m_aiBusy); });
    }

    TexUpscaleStats TexUpscaler::stats()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        TexUpscaleStats s;
        s.queued = m_queued;
        s.full = m_full;
        s.cancelled = m_cancelled;
        s.queueMax = m_queueMax;
        s.queueBytesMax = m_queueBytesMax;
        s.done = m_done;
        s.failed = m_failed;
        s.cacheHits = m_cacheHits;
        s.texelsIn = m_texelsIn;
        s.hostBytes = m_hostBytes;
        s.hostPeak = m_hostPeak;
        s.msMax = m_msMax;
        s.esrJobs = m_esrJobs;
        s.esrRuled = m_esrRuled;
        s.esrMemory = m_esrMemory;
        s.esrDisk = m_esrDisk;
        s.esrNet = m_esrNet;
        s.esrFailed = m_esrFailed;
        s.esrDropped = m_esrDropped;
        s.esrQueueMax = m_esrQueueMax;
        if (!m_ms.empty())
        {
            std::vector<float> v = m_ms;
            const auto at = [&](double q) {
                const size_t i = std::min(v.size() - 1u, static_cast<size_t>(q * static_cast<double>(v.size() - 1u) + 0.5));
                std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(i), v.end());
                return static_cast<double>(v[i]);
            };
            s.msP50 = at(0.5);
            s.msP99 = at(0.99);
        }
        return s;
    }

    std::shared_ptr<const std::vector<uint32_t>> TexUpscaler::cached(const CacheKey &key)
    {
        std::lock_guard<std::mutex> cacheLock(m_cacheMutex);
        const auto it = m_cache.find(key);
        if (it == m_cache.end())
            return nullptr;
        m_lru.splice(m_lru.begin(), m_lru, it->second);
        return it->second->texels;
    }

    void TexUpscaler::keep(const CacheKey &key, const std::shared_ptr<const std::vector<uint32_t>> &texels)
    {
        const size_t bytes = texels->size() * sizeof(uint32_t);
        std::lock_guard<std::mutex> cacheLock(m_cacheMutex);
        if (bytes > m_hostBudget / 4u || m_cache.count(key))
            return;
        m_lru.push_front(CacheEntry{key, texels, bytes});
        m_cache[key] = m_lru.begin();
        size_t held = m_hostBytes + bytes;
        while (held > m_hostBudget && !m_lru.empty())
        {
            held -= m_lru.back().bytes;
            m_cache.erase(m_lru.back().key);
            m_lru.pop_back();
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        m_hostBytes = held;
        m_hostPeak = std::max(m_hostPeak, held);
    }

    EsrganNet *TexUpscaler::net()
    {
        if (!m_netTried)
        {
            m_netTried = true;
            const char *env = std::getenv("PS2X_NATIVE_ESRGAN_WEIGHTS");
            const std::string path = env && *env ? env : "models/realesr-animevideov3.toaesr";
            std::string why;
            try
            {
                m_net = EsrganNet::create(path, why);
            }
            catch (const std::exception &e)
            {
                why = e.what();
            }
            if (m_net)
                std::fprintf(stderr, "[tex-upscale] esrgan: network on %s\n", m_net->device().c_str());
            else
                std::fprintf(stderr, "[tex-upscale] esrgan: %s; item pictures scale as xbrz2\n", why.c_str());
        }
        return m_net.get();
    }

    TexDiskCache *TexUpscaler::disk()
    {
        std::call_once(m_diskOnce, [this] {
            // PS2X_NATIVE_TEX_CACHE: the folder (main.cpp sets <data folder>/texcache for esrgan unless toa.ini says
            // NativeTexCache=0); unset, empty or "0": off. PS2X_NATIVE_TEX_CACHE_MB: the size cap (default 2048: the
            // pre-baked textures, pinned, and what the game fills in, least recently used first).
            const char *dir = std::getenv("PS2X_NATIVE_TEX_CACHE");
            if (dir && *dir && std::string(dir) != "0")
            {
                uint64_t mb = 2048u;
                if (const char *cap = std::getenv("PS2X_NATIVE_TEX_CACHE_MB"); cap && *cap)
                {
                    char *end = nullptr;
                    const unsigned long long v = std::strtoull(cap, &end, 10);
                    if (end && *end == '\0' && v >= 1u && v <= 65536u)
                        mb = v;
                }
                m_disk = std::make_unique<TexDiskCache>(dir, texDiskCacheVersion(), mb << 20u);
                std::fprintf(stderr, "[tex-upscale] esrgan disk cache: %s (cap %llu MB, scale %u)\n", dir, static_cast<unsigned long long>(mb), m_aiScale);
            }
        });
        return m_disk.get();
    }

    std::string texDiskCacheVersion()
    {
        // What made the pictures: the network's weights, its code (tiles keep one run's result), the area filter to the
        // scale. Any change makes the old files misses.
        // The stand-in's files (PS2X_NATIVE_ESRGAN_STANDIN=1, tests on machines without a fast GPU) are another version:
        // never read as the network's.
        const char *standIn = std::getenv("PS2X_NATIVE_ESRGAN_STANDIN");
        const bool test = standIn && std::string(standIn) == "1";
        return std::string(test ? "esrgan-2 area standin " : "esrgan-2 area ") + kEsrganWeightsSha256;
    }

    namespace
    {
        class TexPace
        {
        public:
            static TexPace &get()
            {
                static TexPace p;
                return p;
            }
            double cap() const { return m_cap; }
            void presented(double interval)
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_last = std::chrono::steady_clock::now();
                if (!(interval > 0.0) || !std::isfinite(interval))
                    return;
                bool late = false;
                if (m_count >= 8u)
                {
                    std::array<double, 32> v{};
                    const size_t n = std::min<size_t>(m_count, v.size());
                    std::copy(m_recent.begin(), m_recent.begin() + static_cast<std::ptrdiff_t>(n), v.begin());
                    std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(n / 2u), v.begin() + static_cast<std::ptrdiff_t>(n));
                    late = interval > 1.5 * v[n / 2u] + 1.0;
                }
                m_recent[m_at] = interval;
                m_at = (m_at + 1u) % m_recent.size();
                m_count = std::min<size_t>(m_count + 1u, m_recent.size());
                ++m_presents;
                // Every late present holds (main's rule); the ones with no slice of ours since the previous present or the
                // one before are counted for the report.
                if (late && !(m_sliceAt && m_presents - m_sliceAt <= 1u))
                    ++m_lateNotOurs;
                if (late || m_hold)
                    ++m_heldPresents;
                if (late)
                {
                    m_credit = std::min(m_credit, 0.0);
                    m_hold = 8u;
                    ++m_lateHolds;
                }
                else if (m_hold)
                    --m_hold;
                else
                    m_credit = std::min(m_credit + m_cap, 2.0 * m_cap);
                m_wake.notify_all();
            }
            // An item picture waits for the network thread (true) or was taken / given up (false): a paced run waiting in
            // acquire() gives way at once (its caller serves the picture, then runs its texture again).
            void urgent(bool on)
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_urgentAsk.store(on, std::memory_order_relaxed);
                m_wake.notify_all();
            }
            bool urgentWaits() const { return m_urgentAsk.load(std::memory_order_relaxed); }
            // Network thread: 1 once a slice of `est` ms may run; 0 when `stop` was set; -1 when an item picture waits.
            int acquire(double est, const std::atomic<bool> &stop)
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                for (;;)
                {
                    if (stop.load(std::memory_order_relaxed))
                        return 0;
                    if (m_urgentAsk.load(std::memory_order_relaxed))
                    {
                        ++m_yields;
                        return -1;
                    }
                    const auto now = std::chrono::steady_clock::now();
                    if (m_last.time_since_epoch().count() == 0 || now - m_last > std::chrono::milliseconds(500))
                    {
                        m_est = 0.0; // no game frames: free
                        return 1;
                    }
                    if (m_hold == 0u && m_credit >= std::min(est, m_cap))
                    {
                        m_credit -= est;
                        m_est = est;
                        ++m_slices;
                        m_sliceAt = m_presents + 1u; // the next present is the first after this slice
                        return 1;
                    }
                    m_wake.wait_for(lock, std::chrono::milliseconds(50));
                }
            }
            void spent(double ms)
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_est > 0.0)
                    m_credit -= ms - m_est; // the estimate's error, paid or given back
                m_spentMs += ms;
                m_est = 0.0;
            }
            void report()
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_slices)
                    std::fprintf(stderr, "[tex-upscale] esrgan paced runner: %.2f ms a frame, %llu paced slices, %.0f ms spent, %llu late-present holds (%llu late presents without a slice of ours), %llu gave way to an item picture, %llu of %llu presents held (last interval p50 %.1f ms)\n",
                                 m_cap, static_cast<unsigned long long>(m_slices), m_spentMs, static_cast<unsigned long long>(m_lateHolds),
                                 static_cast<unsigned long long>(m_lateNotOurs), static_cast<unsigned long long>(m_yields), static_cast<unsigned long long>(m_heldPresents),
                                 static_cast<unsigned long long>(m_presents), medianLocked());
            }

        private:
            double medianLocked() const
            {
                std::array<double, 32> v{};
                const size_t n = std::min<size_t>(m_count, v.size());
                if (!n)
                    return 0.0;
                std::copy(m_recent.begin(), m_recent.begin() + static_cast<std::ptrdiff_t>(n), v.begin());
                std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(n / 2u), v.begin() + static_cast<std::ptrdiff_t>(n));
                return v[n / 2u];
            }
            TexPace()
            {
                const char *v = std::getenv("PS2X_NATIVE_TEX_PACE_MS");
                const double ms = v && *v ? std::strtod(v, nullptr) : 1.0;
                m_cap = std::isfinite(ms) ? std::clamp(ms, 0.0, 50.0) : 1.0;
            }
            std::mutex m_mutex;
            std::condition_variable m_wake;
            double m_cap = 1.0, m_credit = 0.0, m_est = 0.0, m_spentMs = 0.0;
            uint32_t m_hold = 0;
            uint64_t m_slices = 0, m_lateHolds = 0, m_yields = 0, m_presents = 0, m_heldPresents = 0, m_lateNotOurs = 0, m_sliceAt = 0;
            std::atomic<bool> m_urgentAsk{false};
            std::chrono::steady_clock::time_point m_last{};
            std::array<double, 32> m_recent{};
            size_t m_at = 0, m_count = 0;
        };

        void texPaceReport() { TexPace::get().report(); }

        // Network thread: inside the item picture's own run (serveUrgent), which is never paced.
        thread_local bool tUrgentRun = false;

        // Item pictures (netScale): ask -> network copy in ms, kept apart from the class (no header change).
        struct ItemAsk
        {
            std::mutex mutex;
            std::vector<float> ms;
            uint64_t asked = 0, without = 0;
        };
        ItemAsk &itemAsk()
        {
            static ItemAsk a;
            return a;
        }
        void itemAskNote(float ms, bool ok)
        {
            ItemAsk &a = itemAsk();
            std::lock_guard<std::mutex> lock(a.mutex); // a leaf lock: nothing is taken under it
            ++a.asked;
            if (!ok)
                ++a.without;
            else if (a.ms.size() < 4096u)
                a.ms.push_back(ms);
        }
        void itemAskReport()
        {
            ItemAsk &a = itemAsk();
            std::lock_guard<std::mutex> lock(a.mutex);
            if (!a.asked)
                return;
            std::vector<float> v = a.ms;
            std::sort(v.begin(), v.end());
            const auto at = [&](double q) { return v.empty() ? 0.f : v[std::min(v.size() - 1, static_cast<size_t>(q * static_cast<double>(v.size())))]; };
            std::fprintf(stderr, "[tex-upscale] esrgan item pictures: %llu asked, ask -> network copy ms p50 %.1f p99 %.1f max %.1f, %llu without a copy\n",
                         static_cast<unsigned long long>(a.asked), at(0.5), at(0.99), v.empty() ? 0.f : v.back(),
                         static_cast<unsigned long long>(a.without));
        }
    }

    void texUpscalePresented(double intervalMs)
    {
        if (TexPace::get().cap() > 0.0)
            TexPace::get().presented(intervalMs);
    }

    double texUpscalePaceMs() { return TexPace::get().cap(); }

    bool TexUpscaler::aiScaled(const uint32_t *texels, uint32_t width, uint32_t height, std::vector<uint32_t> &out, float &ms)
    {
        // Network thread: the 4x picture (the network, or the stand-in), then the store's scale.
        const auto t0 = std::chrono::steady_clock::now();
        std::vector<uint32_t> x4;
        bool ok = false;
        float readyMs = 0.0f; // net(): the network's creation on the first call
        const char *how = "stand-in";
        if (m_standIn)
        {
            std::vector<uint32_t> x2;
            texUpscale2x(TexUpscaleMode::Xbrz2, texels, width, height, 0u, x2);
            texUpscale2x(TexUpscaleMode::Xbrz2, x2.data(), 2u * width, 2u * height, 0u, x4);
            ok = true;
        }
        else if (EsrganNet *ai = net())
        {
            readyMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
            std::unique_lock<std::mutex> lock(m_mutex, std::defer_lock);
            // The item picture's own run is never paced. Any other run is, with a cap: while it waits for its slice an
            // item picture's ask makes it give way; the picture is served and the texture runs again from its start.
            const bool paced = TexPace::get().cap() > 0.0 && !tUrgentRun;
            how = tUrgentRun ? "item picture, unpaced" : paced ? "paced" : "unpaced";
            bool yielded = false;
            EsrganPace pace;
            if (paced)
            {
                pace.slice = [this, &yielded](double est) {
                    const int r = TexPace::get().acquire(est, m_stopping);
                    yielded = r < 0;
                    return r > 0;
                };
                pace.spent = [](double spentMs) { TexPace::get().spent(spentMs); };
            }
            const auto between = [&] {
                lock.lock();
                const bool bake = m_inBake; // runtime jobs go first: served between a bake job's tiles (not nested deeper)
                m_inBake = false;
                serveUrgent(lock);
                while (bake && !m_aiJobs.empty() && !m_stop)
                    serveAiJob(lock);
                m_inBake = bake;
                lock.unlock();
            };
            for (;;)
            {
                yielded = false;
                ok = ai->scale4x(texels, width, height, x4, between, paced ? &pace : nullptr);
                if (ok || !yielded || m_stopping.load(std::memory_order_relaxed))
                    break;
                between(); // the item picture, then this texture again
                lock.lock();
                if (!m_urgent)
                    TexPace::get().urgent(false); // nothing waits (any more): never give way to nothing
                lock.unlock();
            }
        }
        if (!ok)
            return false;
        texDownscaleArea(x4.data(), width, height, m_aiScale, out);
        ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (m_netMs.size() < 65536u)
            m_netMs.push_back(ms);
        if (m_netScaled++ == 0u) // one line: the network works in this run; a cold start shows in "network ready"
            std::fprintf(stderr, "[tex-upscale] esrgan: first texture scaled %ux (%ux%u, %.1f ms: network ready in %.1f ms, run %.1f ms, %s)\n", m_aiScale,
                         width, height, ms, readyMs, ms - readyMs, how);
        return true;
    }

    void TexUpscaler::serveUrgent(std::unique_lock<std::mutex> &lock)
    {
        // Network thread, m_mutex held: the item picture waiting in netScale().
        while (m_urgent)
        {
            Urgent *u = m_urgent;
            m_urgent = nullptr; // taken: a tile boundary inside its own run does not serve it again
            TexPace::get().urgent(false);
            lock.unlock();
            float ms = 0;
            bool ok = false;
            struct UrgentRun
            {
                bool was = tUrgentRun;
                UrgentRun() { tUrgentRun = true; }
                ~UrgentRun() { tUrgentRun = was; }
            } urgentRun;
            try
            {
                ok = aiScaled(u->texels, u->width, u->height, *u->out, ms);
            }
            catch (const std::exception &)
            {
            }
            lock.lock();
            u->ok = ok;
            u->done = true;
            m_urgentDone.notify_all();
        }
    }

    bool TexUpscaler::netScale(const uint32_t *texels, uint32_t width, uint32_t height, std::vector<uint32_t> &out, bool urgent)
    {
        // Worker thread: the item picture through the network thread, waited for (it goes before every queued texture).
        (void)urgent;
        Urgent u;
        u.texels = texels;
        u.width = width;
        u.height = height;
        u.out = &out;
        const auto asked = std::chrono::steady_clock::now();
        std::unique_lock<std::mutex> lock(m_mutex);
        if (!m_aiStarted)
        {
            m_aiStarted = true;
            m_aiThread = std::thread([this] { runAi(); });
        }
        if (m_stop)
            return false;
        m_urgent = &u; // this thread is the only asker: one picture at a time
        TexPace::get().urgent(true); // a paced run waiting for its slice gives way (m_mutex, then the pacer's: one order)
        m_aiWake.notify_all();
        m_urgentDone.wait(lock, [&] { return u.done || m_stop; });
        if (!u.done)
        {
            if (m_urgent == &u)
            {
                m_urgent = nullptr;
                TexPace::get().urgent(false);
            }
            else // taken: wait until its run ends (it writes into `out`)
                m_urgentDone.wait(lock, [&] { return u.done; });
            const bool ok = u.done && u.ok;
            lock.unlock();
            itemAskNote(std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - asked).count(), ok);
            return ok;
        }
        const bool ok = u.ok;
        lock.unlock();
        itemAskNote(std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - asked).count(), ok);
        return ok;
    }

    void TexUpscaler::runAi()
    {
        lowerThisThread();
        std::unique_lock<std::mutex> lock(m_mutex);
        const auto bakeReady = [this] { return !m_bakeJobs.empty() && !m_bakeOff && !m_bakeWaitWriter; };
        for (;;)
        {
            if (m_bakeWaitWriter)
            {
                // A reader of the cache folder: runtime jobs are served as usual; the writer lock is tried every
                // kBakeWriterRetryMs (non-blocking), and the bake goes on once this process has it.
                const bool woke = m_aiWake.wait_for(lock, std::chrono::milliseconds(kBakeWriterRetryMs), [this] { return m_stop || m_urgent || !m_aiJobs.empty(); });
                if (!woke && !m_stop)
                {
                    lock.unlock();
                    TexDiskCache *d = disk();
                    const bool w = d && d->writer();
                    lock.lock();
                    if (w)
                        m_bakeWaitWriter = false;
                }
            }
            else
                m_aiWake.wait(lock, [&] { return m_stop || m_urgent || !m_aiJobs.empty() || bakeReady(); });
            if (m_stop)
                break;
            serveUrgent(lock);
            if (!m_aiJobs.empty())
                serveAiJob(lock);
            else if (bakeReady())
            {
                BakeJob job = std::move(m_bakeJobs.front());
                m_bakeJobs.pop_front();
                m_bakeRoom.notify_all();
                lock.unlock();
                bakeOne(job);
                lock.lock();
            }
        }
        m_idle.notify_all();
        m_urgentDone.notify_all();
    }

    void TexUpscaler::serveAiJob(std::unique_lock<std::mutex> &lock)
    {
        // Network thread, m_mutex held (also on return): the oldest runtime job.
        {
            AiJob job = std::move(m_aiJobs.front());
            m_aiJobs.pop_front();
            m_aiBytes -= job.texels.size() * sizeof(uint32_t);
            m_aiBusy = true;
            lock.unlock();
            TexUpscaleResult result;
            const CacheKey aiKey{job.hash, job.width, job.height, static_cast<uint8_t>(0x10u | (m_aiScale << 5u))};
            result.texels = cached(aiKey); // another job of the same texels was first
            bool fresh = false;
            if (!result.texels)
            {
                auto scaled = std::make_shared<std::vector<uint32_t>>();
                float ms = 0;
                try
                {
                    fresh = aiScaled(job.texels.data(), job.width, job.height, *scaled, ms);
                }
                catch (const std::exception &)
                {
                    fresh = false;
                }
                if (fresh)
                {
                    result.texels = scaled;
                    keep(aiKey, result.texels);
                }
            }
            if (result.texels)
            {
                result.width = job.width;
                result.height = job.height;
                result.scale = static_cast<uint8_t>(m_aiScale);
                addLevels(result);
            }
            lock.lock();
            m_aiBusy = false;
            if (result.texels)
            {
                ++m_esrNet;
                result.key = std::move(job.key);
                result.tag = job.tag;
                result.version = job.version;
                result.width = job.width;
                result.height = job.height;
                result.wrap = job.wrap;
                result.scale = static_cast<uint8_t>(m_aiScale);
                result.ai = true;
                result.upgrade = true;
                const std::shared_ptr<const std::vector<uint32_t>> stored = fresh ? result.texels : nullptr;
                m_results.push_back(std::move(result));
                m_ready.store(static_cast<uint32_t>(m_results.size()), std::memory_order_release);
                if (stored)
                {
                    lock.unlock();
                    if (TexDiskCache *d = disk()) // after the hand-over; a failure only counts
                    {
                        try
                        {
                            d->store(job.hash, job.width, job.height, m_aiScale, job.texels.data(), *stored);
                        }
                        catch (const std::exception &)
                        {
                        }
                    }
                    lock.lock();
                }
            }
            else if (m_stopping)
                ++m_esrCut; // the game ends: the job's paced slices stop (not a network failure)
            else
            {
                ++m_esrFailed;
                if (!m_netFailed)
                {
                    m_netFailed = true; // the network ended for this run (device lost, timeout): one line
                    std::fprintf(stderr, "[tex-upscale] esrgan: the network failed; textures stay xbrz2\n");
                }
            }
            m_idle.notify_all();
        }
    }

    void TexUpscaler::bakeOne(BakeJob &job)
    {
        // Network thread, m_mutex not held: one texture of the in-game bake, stored only.
        std::vector<uint32_t> out;
        float ms = 0;
        bool ok = false, stored = false;
        if (TexDiskCache *d = disk(); d && !d->writer())
        {
            // Another process writes in this folder (a background bake, another game): no network work for nothing. The
            // job waits at the queue's front; runAi tries the lock again every kBakeWriterRetryMs and goes on once it has it.
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_bakeWriterWaits++ == 0u)
                std::fprintf(stderr, "[tex-upscale] esrgan in-game bake: another process writes in the cache folder; waiting (the lock is "
                                     "tried every %u s)\n", kBakeWriterRetryMs / 1000u);
            m_bakeJobs.push_front(std::move(job));
            m_bakeWaitWriter = true;
            return;
        }
        m_inBake = true;
        try
        {
            ok = aiScaled(job.texels.data(), job.width, job.height, out, ms);
        }
        catch (const std::exception &)
        {
            ok = false;
        }
        m_inBake = false;
        if (ok)
            if (TexDiskCache *d = disk())
            {
                try
                {
                    stored = d->store(job.hash, job.width, job.height, m_aiScale, job.texels.data(), out, job.tier == 1, job.tag.c_str());
                }
                catch (const std::exception &)
                {
                }
            }
        std::lock_guard<std::mutex> lock(m_mutex);
        if (stored)
            ++m_bakeStored;
        else if (ok || !m_stopping)
        {
            ++m_bakeFailed;
            if (!ok) // the network failed (not the game's end): no more bake jobs
            {
                m_bakeOff = true;
                m_bakeJobs.clear();
                m_bakeRoom.notify_all();
            }
        }
    }

    void TexUpscaler::runBake()
    {
        // Feeder thread: the bake's scope, tier 1 then 2, the textures not on disk into m_bakeJobs (two at most).
        lowerThisThread();
        TexDiskCache *d = disk();
        if (!d)
            return;
        const uint64_t cap = d->cap(), tier2Cap = cap / 100u * kPrebakeTier2Percent;
        std::unordered_set<uint64_t> seen;
        std::string error;
        for (int tier = 1; tier <= 2; ++tier)
        {
            bool stop = false, full = false;
            const bool walked = forEachDiscTexture(m_bakeSource, prebakeTierCvms(tier), [&](DiscTexture &&t) {
                if (m_stopping)
                {
                    stop = true;
                    return false;
                }
                const uint32_t w = 1u << t.tw, h = 1u << t.th;
                if (!prebakeInScope(t, w, h))
                    return true;
                const uint64_t hash = texContentHash(t.texels);
                if (!seen.insert(hash ^ (static_cast<uint64_t>(w) << 40u) ^ (static_cast<uint64_t>(h) << 20u)).second)
                    return true;
                if (tier == 1 ? d->pinned(hash, w, h, m_aiScale) : d->has(hash, w, h, m_aiScale))
                {
                    ++m_bakeSkipped;
                    return true;
                }
                const uint64_t bytes = static_cast<uint64_t>(w) * h * (m_aiScale * m_aiScale + 1u) * 4u + 64u;
                const TexDiskCacheStats st = d->stats();
                if (tier == 1 ? st.pinnedBytes + bytes > cap : st.bytes + bytes > tier2Cap)
                {
                    full = true;
                    return false;
                }
                BakeJob job;
                job.hash = hash;
                job.width = w;
                job.height = h;
                job.tier = tier;
                job.tag = prebakeTag(t.cvm);
                job.texels = std::move(t.texels);
                std::unique_lock<std::mutex> lock(m_mutex);
                m_bakeRoom.wait(lock, [this] { return m_stop || m_bakeOff || m_bakeJobs.size() < 2u; });
                if (m_stop || m_bakeOff)
                {
                    stop = true;
                    return false;
                }
                m_bakeJobs.push_back(std::move(job));
                m_aiWake.notify_all();
                return true;
            }, error);
            if (!walked)
            {
                std::fprintf(stderr, "[tex-upscale] esrgan in-game bake: %s: %s\n", m_bakeSource.c_str(), error.c_str());
                return;
            }
            if (stop)
                return;
            if (full)
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_bakeEnd = 2;
                return; // tier 1 full: no room for tier 2 either; tier 2 full: done
            }
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        m_bakeEnd = 1;
    }

    void TexUpscaler::work(TexUpscaleJob &job, GSMemory &memory, std::vector<uint32_t> &decoded)
    {
        TexUpscaleResult result;
        result.tag = job.tag;
        result.version = job.version;
        result.width = job.width;
        result.height = job.height;
        result.wrap = job.wrap;
        bool hit = false;
        float ms = 0.0f;
        bool storeAfter = false; // a new network picture: kept on disk once the result is handed over
        bool queueAi = false;    // esrgan's class, a miss: xbrz2 now, the network copy later
        uint64_t hash = 0;
        try
        {
            size_t at = 0;
            for (size_t page = 0; page < job.pages.size(); ++page)
                if (job.pages[page])
                {
                    if (at + kGsPageBytes > job.bytes.size())
                        throw std::runtime_error("job pages short");
                    std::memcpy(memory.data() + page * kGsPageBytes, job.bytes.data() + at, kGsPageBytes);
                    at += kGsPageBytes;
                }
            memory.setClut(job.clut, job.clutCbp);
            if (memory.decodeTexture(job.tex0, job.texa, job.width, job.height, decoded))
            {
                const bool esrgan = m_mode == TexUpscaleMode::Esrgan;
                const bool wantAi = job.ai && esrgan && job.width <= kEsrganMaxSide && job.height <= kEsrganMaxSide;
                bool wantClass = false;
                if (job.esr && esrgan && !wantAi)
                {
                    const bool palette8 = job.tex0.psm == GS_PSM_T8 || job.tex0.psm == GS_PSM_T8H;
                    wantClass = esrganRule(decoded.data(), job.width, job.height, palette8) == nullptr;
                    std::lock_guard<std::mutex> lock(m_mutex);
                    ++m_esrJobs;
                    m_esrRuled += wantClass ? 0u : 1u;
                }
                hash = contentHash(decoded);
                const CacheKey aiKey{hash, job.width, job.height, static_cast<uint8_t>(0x10u | (m_aiScale << 5u))};
                if (wantAi || wantClass) // a texture the network made before: memory, then the disk cache, before the network is asked
                {
                    result.texels = cached(aiKey);
                    bool fromDisk = false;
                    if (!result.texels)
                        if (TexDiskCache *d = disk())
                        {
                            auto read = std::make_shared<std::vector<uint32_t>>();
                            const auto l0 = std::chrono::steady_clock::now();
                            const bool loaded = d->load(hash, job.width, job.height, m_aiScale, decoded.data(), *read);
                            {
                                const uint64_t us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - l0).count());
                                std::lock_guard<std::mutex> lock(m_mutex);
                                m_diskUs += us; m_diskMaxUs = std::max(m_diskMaxUs, us); ++m_diskN;
                            }
                            if (loaded &&
                                read->size() == static_cast<size_t>(job.width) * job.height * m_aiScale * m_aiScale)
                            {
                                result.texels = read;
                                keep(aiKey, result.texels);
                                fromDisk = true;
                            }
                        }
                    if (result.texels)
                    {
                        hit = true;
                        result.scale = static_cast<uint8_t>(m_aiScale);
                        result.ai = true;
                        if (wantClass)
                        {
                            std::lock_guard<std::mutex> lock(m_mutex);
                            ++(fromDisk ? m_esrDisk : m_esrMemory);
                        }
                    }
                    else if (wantClass)
                        queueAi = true;
                }
                CacheKey key{hash, job.width, job.height, job.wrap};
                if (!hit && wantAi)
                {
                    const auto t0 = std::chrono::steady_clock::now();
                    auto scaled = std::make_shared<std::vector<uint32_t>>();
                    if (netScale(decoded.data(), job.width, job.height, *scaled, true))
                    {
                        result.scale = static_cast<uint8_t>(m_aiScale);
                        result.ai = true;
                        ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
                        storeAfter = true;
                        result.texels = scaled;
                        keep(aiKey, result.texels);
                    }
                    // else no network result (it is off from here on): xbrz2 below, cached as such
                }
                if (!result.texels)
                {
                    result.texels = cached(key);
                    hit = result.texels != nullptr;
                    if (!hit)
                    {
                        const auto t0 = std::chrono::steady_clock::now();
                        auto scaled = std::make_shared<std::vector<uint32_t>>();
                        texUpscale2x(m_mode, decoded.data(), job.width, job.height, job.wrap, *scaled);
                        ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
                        result.texels = scaled;
                        keep(key, result.texels);
                    }
                }
            }
        }
        catch (const std::exception &)
        {
            result.texels = nullptr; // not scaled: the renderer keeps the 1x texture
            queueAi = false;
        }
        std::vector<uint64_t> jobKey = queueAi ? job.key : std::vector<uint64_t>{};
        result.key = std::move(job.key);
        addLevels(result);
        const std::shared_ptr<const std::vector<uint32_t>> stored = storeAfter ? result.texels : nullptr;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!result.texels)
                ++m_failed;
            else if (hit)
                ++m_cacheHits;
            else
            {
                ++m_done;
                m_texelsIn += static_cast<uint64_t>(job.width) * job.height;
                if (m_ms.size() < kMsKept)
                    m_ms.push_back(ms);
                else
                    m_ms[m_msNext] = ms;
                m_msNext = (m_msNext + 1u) % kMsKept;
                m_msMax = std::max(m_msMax, ms);
            }
            m_results.push_back(std::move(result));
            m_ready.store(static_cast<uint32_t>(m_results.size()), std::memory_order_release);
            if (queueAi)
            {
                const size_t bytes = decoded.size() * sizeof(uint32_t);
                if (m_aiJobs.size() >= kMaxAiJobs || m_aiBytes + bytes > kMaxAiBytes)
                    ++m_esrDropped;
                else
                {
                    AiJob ai;
                    ai.key = std::move(jobKey);
                    ai.tag = job.tag;
                    ai.version = job.version;
                    ai.hash = hash;
                    ai.width = job.width;
                    ai.height = job.height;
                    ai.wrap = job.wrap;
                    ai.texels = decoded;
                    m_aiJobs.push_back(std::move(ai));
                    m_aiBytes += bytes;
                    m_esrQueueMax = std::max(m_esrQueueMax, m_aiJobs.size());
                    if (!m_aiStarted)
                    {
                        m_aiStarted = true;
                        m_aiThread = std::thread([this] { runAi(); });
                    }
                    m_aiWake.notify_all();
                }
            }
        }
        // The disk write after the hand-over: the renderer has the picture already; a failure here only counts.
        if (stored)
            if (TexDiskCache *d = disk())
            {
                try
                {
                    d->store(hash, job.width, job.height, m_aiScale, decoded.data(), *stored);
                }
                catch (const std::exception &)
                {
                }
            }
    }

    void TexUpscaler::run()
    {
        lowerThisThread();
        std::unique_ptr<GSMemory> memory;
        try
        {
            memory = std::make_unique<GSMemory>();
        }
        catch (const std::exception &)
        {
            memory.reset(); // every job fails below: the 1x textures stay
        }
        std::vector<uint32_t> decoded;
        for (;;)
        {
            TexUpscaleJob job;
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                m_wake.wait(lock, [this] { return m_stop || !m_jobs.empty(); });
                if (m_stop)
                    break;
                job = std::move(m_jobs.front());
                m_jobs.pop_front();
                m_jobBytes -= job.bytes.size();
                m_busy = true;
            }
            try
            {
                if (memory)
                    work(job, *memory, decoded);
            }
            catch (...)
            {
                // Out of memory while handing the result over: this one is lost (its texture stays 1x).
            }
            if (!memory)
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                ++m_failed;
            }
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_busy = false;
            }
            m_idle.notify_all();
        }
        m_idle.notify_all();
    }
}
