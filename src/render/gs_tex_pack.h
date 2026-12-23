#pragma once
// texpack-native-1208 S3-S5: PCSX2-format replacement packs on the native renderer.
//   Index:  the pack's file names (PCSX2's ParseReplacementName forms) -> path; a pre-filter on (bits, region) so most
//           textures are never hashed.
//   Loader: DDS as PCSX2's loader takes it (BC1 / BC2 / BC3 / BC7 by FourCC or DX10, A8R8G8B8, X8R8G8B8, A8B8G8R8,
//           X8B8G8R8, R8G8B8; level 0 only), decoded to RGBA8 here (own BCn decoders from the format spec); PNG through
//           gs_tex_png.h. Alpha as stored (0x80 = opaque in GS terms), no-alpha formats as PCSX2 fills them;
//           a file whose alpha is made for 0..255 is scaled to the GS's range (stretchedAlpha).
//   Worker: one low-priority thread loads, decodes and resamples to an integer multiple k of the texture's size (the
//           renderer's scaled sampler takes integer scales); bounded queue, decoded images kept in a RAM-capped LRU.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cinttypes>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <list>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#if defined(__linux__)
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#elif defined(_WIN32)
extern "C"
{
    __declspec(dllimport) void *__stdcall GetCurrentThread(void);
    __declspec(dllimport) int __stdcall SetThreadPriority(void *hThread, int nPriority);
}
#elif defined(__APPLE__)
#include <pthread/qos.h>
#endif

#include "gs_tex_png.h"

namespace toa::render::texpack
{
    struct NameKey
    {
        uint64_t tex = 0, clut = 0;
        uint32_t rw = 0, rh = 0, bits = 0;
        bool operator==(const NameKey &o) const { return tex == o.tex && clut == o.clut && rw == o.rw && rh == o.rh && bits == o.bits; }
    };
    struct NameKeyHash
    {
        size_t operator()(const NameKey &k) const
        {
            uint64_t h = k.tex * 0x9E3779B97F4A7C15ull ^ k.clut;
            h ^= (static_cast<uint64_t>(k.bits) << 32 | k.rw << 16 | k.rh) * 0xC2B2AE3D27D4EB4Full;
            return static_cast<size_t>(h ^ (h >> 29));
        }
    };

    // PCSX2's ParseReplacementName, in its order. The unused TCC bit (bit 14) is cleared as RemoveUnusedBits does.
    inline std::optional<NameKey> parseName(const char *f)
    {
        NameKey k;
        unsigned long long tex = 0, clut = 0, region = 0;
        unsigned rw = 0, rh = 0, bits = 0;
        char dot = 0;
        const auto done = [&](bool hasClut, bool hasRegion) {
            k.tex = tex, k.clut = hasClut ? clut : 0u, k.bits = bits & ~(1u << 14);
            k.rw = hasRegion ? rw : 0u, k.rh = hasRegion ? rh : 0u;
            return k;
        };
        const auto oldRegion = [&](unsigned long long r) {
            rw = static_cast<uint32_t>(static_cast<int16_t>((r >> 16) & 0xFFFFu) - static_cast<int16_t>(r & 0xFFFFu));
            rh = static_cast<uint32_t>(static_cast<int16_t>(r >> 48) - static_cast<int16_t>((r >> 32) & 0xFFFFu));
        };
        if (std::sscanf(f, "%llx-%llx-r%ux%u-%08x%c", &tex, &clut, &rw, &rh, &bits, &dot) == 6 && dot == '.')
            return done(true, true);
        if (std::sscanf(f, "%llx-r%ux%u-%08x%c", &tex, &rw, &rh, &bits, &dot) == 5 && dot == '.')
            return done(false, true);
        if (std::sscanf(f, "%llx-%llx-r%llx-%08x%c", &tex, &clut, &region, &bits, &dot) == 5 && dot == '.')
        {
            oldRegion(region);
            return done(true, true);
        }
        if (std::sscanf(f, "%llx-r%llx-%08x%c", &tex, &region, &bits, &dot) == 4 && dot == '.')
        {
            oldRegion(region);
            return done(false, true);
        }
        if (std::sscanf(f, "%llx-%llx-%08x%c", &tex, &clut, &bits, &dot) == 4 && dot == '.')
            return done(true, false);
        if (std::sscanf(f, "%llx-%08x%c", &tex, &bits, &dot) == 3 && dot == '.')
            return done(false, false);
        return std::nullopt;
    }

    struct Image
    {
        uint32_t w = 0, h = 0;
        std::vector<uint8_t> rgba; // w * h * 4, RGBA8
        bool alpha = true;         // the file has alpha of its own (else opaque as PCSX2 fills it, mostly 0xFF; only counted)
        std::string error;
    };

    // ---- BCn decoders (4x4 blocks into out[16 * 4], RGBA8) ----
    namespace bcn
    {
        inline void rgb565(uint16_t c, uint8_t *o)
        {
            const uint32_t r = (c >> 11) & 31u, g = (c >> 5) & 63u, b = c & 31u;
            o[0] = static_cast<uint8_t>((r << 3) | (r >> 2)), o[1] = static_cast<uint8_t>((g << 2) | (g >> 4)), o[2] = static_cast<uint8_t>((b << 3) | (b >> 2));
        }
        // BC1 colour part. alpha1: BC1 (c0 <= c1 gives 3 colours + transparent black); BC2 / BC3 always 4 colours.
        inline void colour(const uint8_t *b, uint8_t *out, bool bc1)
        {
            const uint16_t c0 = static_cast<uint16_t>(b[0] | b[1] << 8), c1 = static_cast<uint16_t>(b[2] | b[3] << 8);
            uint8_t p[4][4];
            rgb565(c0, p[0]), rgb565(c1, p[1]);
            p[0][3] = p[1][3] = 255;
            if (!bc1 || c0 > c1)
            {
                for (int i = 0; i < 3; ++i)
                {
                    p[2][i] = static_cast<uint8_t>((2 * p[0][i] + p[1][i]) / 3);
                    p[3][i] = static_cast<uint8_t>((p[0][i] + 2 * p[1][i]) / 3);
                }
                p[2][3] = p[3][3] = 255;
            }
            else
            {
                for (int i = 0; i < 3; ++i)
                    p[2][i] = static_cast<uint8_t>((p[0][i] + p[1][i]) / 2), p[3][i] = 0;
                p[2][3] = 255, p[3][3] = 0;
            }
            const uint32_t idx = static_cast<uint32_t>(b[4] | b[5] << 8 | b[6] << 16) | static_cast<uint32_t>(b[7]) << 24;
            for (int t = 0; t < 16; ++t)
                std::memcpy(out + t * 4, p[(idx >> (2 * t)) & 3u], 4);
        }
        inline void bc1(const uint8_t *b, uint8_t *out) { colour(b, out, true); }
        inline void bc2(const uint8_t *b, uint8_t *out)
        {
            colour(b + 8, out, false);
            for (int t = 0; t < 16; ++t)
            {
                const uint32_t a = (b[t / 2] >> ((t & 1) * 4)) & 15u;
                out[t * 4 + 3] = static_cast<uint8_t>(a * 17u);
            }
        }
        inline void alpha3(const uint8_t *b, uint8_t *out, int stride)
        {
            const uint32_t a0 = b[0], a1 = b[1];
            uint32_t a[8] = {a0, a1};
            if (a0 > a1)
                for (uint32_t i = 1; i < 7; ++i)
                    a[i + 1] = ((7 - i) * a0 + i * a1) / 7;
            else
            {
                for (uint32_t i = 1; i < 5; ++i)
                    a[i + 1] = ((5 - i) * a0 + i * a1) / 5;
                a[6] = 0, a[7] = 255;
            }
            uint64_t idx = 0;
            for (int i = 0; i < 6; ++i)
                idx |= static_cast<uint64_t>(b[2 + i]) << (8 * i);
            for (int t = 0; t < 16; ++t)
                out[t * stride] = static_cast<uint8_t>(a[(idx >> (3 * t)) & 7u]);
        }
        inline void bc3(const uint8_t *b, uint8_t *out)
        {
            colour(b + 8, out, false);
            alpha3(b, out + 3, 4);
        }

        // BC7 (spec: modes 0-7, partitions, anchors, P-bits, rotation, index selection).
        constexpr uint16_t kP2[64] = {
            0xCCCC, 0x8888, 0xEEEE, 0xECC8, 0xC880, 0xFEEC, 0xFEC8, 0xEC80, 0xC800, 0xFFEC, 0xFE80, 0xE800, 0xFFE8, 0xFF00, 0xFFF0, 0xF000,
            0xF710, 0x008E, 0x7100, 0x08CE, 0x008C, 0x7310, 0x3100, 0x8CCE, 0x088C, 0x3110, 0x6666, 0x366C, 0x17E8, 0x0FF0, 0x718E, 0x399C,
            0xAAAA, 0xF0F0, 0x5A5A, 0x33CC, 0x3C3C, 0x55AA, 0x9696, 0xA55A, 0x73CE, 0x13C8, 0x324C, 0x3BDC, 0x6996, 0xC33C, 0x9966, 0x0660,
            0x0272, 0x04E4, 0x4E40, 0x2720, 0xC936, 0x936C, 0x39C6, 0x639C, 0x9336, 0x9CC6, 0x817E, 0xE718, 0xCCF0, 0x0FCC, 0x7744, 0xEE22};
        // 3 subsets: 2 bits per texel (texel i at bits 2i).
        constexpr uint32_t kP3[64] = {
#include "gs_tex_pack_p3.inc"
        };
        constexpr uint8_t kA2[64] = {15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 2,  8,  2,  2,  8,
                                     8,  15, 2,  8,  2,  2,  8,  8,  2,  2,  15, 15, 6,  8,  2,  8,  15, 15, 2,  8,  2,  2,
                                     2,  15, 15, 6,  6,  2,  6,  8,  15, 15, 2,  2,  15, 15, 15, 15, 15, 2,  2,  15};
        constexpr uint8_t kA3a[64] = {3, 3,  15, 15, 8, 3,  15, 15, 8,  8,  6,  6,  6,  5, 3, 3,  3, 3,  8, 15, 3, 3,
                                      6, 10, 5,  8,  8, 6,  8,  5,  15, 15, 8,  15, 3,  5, 6, 10, 8, 15, 15, 3, 15, 5,
                                      15, 15, 15, 15, 3, 15, 5,  5,  5,  8,  5,  10, 5, 10, 8, 13, 15, 12, 3, 3};
        constexpr uint8_t kA3b[64] = {15, 8,  8,  3,  15, 15, 3,  8,  15, 15, 15, 15, 15, 15, 15, 8,  15, 8,  15, 3,  15, 8,
                                      15, 8,  3,  15, 6,  10, 15, 15, 10, 8,  15, 3,  15, 10, 10, 8,  9,  10, 6,  15, 8,  15,
                                      3,  6,  6,  8,  15, 3,  15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 3,  15, 15, 8};
        constexpr uint8_t kW2[4] = {0, 21, 43, 64};
        constexpr uint8_t kW3[8] = {0, 9, 18, 27, 37, 46, 55, 64};
        constexpr uint8_t kW4[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};
        struct Mode
        {
            uint8_t ns, pb, rb, isb, cb, ab, epb, spb, ib, ib2;
        };
        constexpr Mode kModes[8] = {{3, 4, 0, 0, 4, 0, 1, 0, 3, 0}, {2, 6, 0, 0, 6, 0, 0, 1, 3, 0}, {3, 6, 0, 0, 5, 0, 0, 0, 2, 0},
                                    {2, 6, 0, 0, 7, 0, 1, 0, 2, 0}, {1, 0, 2, 1, 5, 6, 0, 0, 2, 3}, {1, 0, 2, 0, 7, 8, 0, 0, 2, 2},
                                    {1, 0, 0, 0, 7, 7, 1, 0, 4, 0}, {2, 6, 0, 0, 5, 5, 1, 0, 2, 0}};
        struct BitReader
        {
            const uint8_t *b;
            uint32_t pos = 0;
            uint32_t get(uint32_t n)
            {
                uint32_t v = 0;
                for (uint32_t i = 0; i < n; ++i, ++pos)
                    v |= static_cast<uint32_t>((b[pos >> 3] >> (pos & 7u)) & 1u) << i;
                return v;
            }
        };
        inline uint8_t interp(uint32_t e0, uint32_t e1, uint32_t w) { return static_cast<uint8_t>(((64u - w) * e0 + w * e1 + 32u) >> 6); }
        inline const uint8_t *weights(uint32_t bits) { return bits == 2 ? kW2 : bits == 3 ? kW3 : kW4; }
        inline void bc7(const uint8_t *b, uint8_t *out)
        {
            uint32_t mode = 0;
            while (mode < 8 && !((b[0] >> mode) & 1u))
                ++mode;
            if (mode >= 8)
            {
                std::memset(out, 0, 64); // reserved: transparent black
                return;
            }
            const Mode &m = kModes[mode];
            BitReader r{b, mode + 1};
            const uint32_t part = r.get(m.pb), rot = r.get(m.rb), isb = r.get(m.isb);
            const uint32_t ne = m.ns * 2u;
            uint32_t e[6][4] = {};
            for (uint32_t ch = 0; ch < 3; ++ch)
                for (uint32_t i = 0; i < ne; ++i)
                    e[i][ch] = r.get(m.cb);
            for (uint32_t i = 0; i < ne; ++i)
                e[i][3] = m.ab ? r.get(m.ab) : 255u;
            uint32_t cbits = m.cb, abits = m.ab;
            if (m.epb || m.spb)
            {
                uint32_t pbit[6];
                if (m.epb)
                    for (uint32_t i = 0; i < ne; ++i)
                        pbit[i] = r.get(1);
                else
                    for (uint32_t s = 0; s < m.ns; ++s)
                        pbit[2 * s] = pbit[2 * s + 1] = r.get(1);
                for (uint32_t i = 0; i < ne; ++i)
                {
                    for (uint32_t ch = 0; ch < 3; ++ch)
                        e[i][ch] = (e[i][ch] << 1) | pbit[i];
                    if (m.ab)
                        e[i][3] = (e[i][3] << 1) | pbit[i];
                }
                ++cbits;
                if (m.ab)
                    ++abits;
            }
            for (uint32_t i = 0; i < ne; ++i)
            {
                for (uint32_t ch = 0; ch < 3; ++ch)
                    e[i][ch] = (e[i][ch] << (8 - cbits)) | (e[i][ch] >> (2 * cbits - 8));
                if (m.ab)
                    e[i][3] = (e[i][3] << (8 - abits)) | (e[i][3] >> (2 * abits - 8));
            }
            uint32_t subset[16];
            for (uint32_t t = 0; t < 16; ++t)
                subset[t] = m.ns == 1 ? 0u : m.ns == 2 ? ((kP2[part] >> t) & 1u) : ((kP3[part] >> (2 * t)) & 3u);
            const auto anchor = [&](uint32_t t) {
                if (t == 0)
                    return true;
                if (m.ns == 2)
                    return t == kA2[part];
                if (m.ns == 3)
                    return t == kA3a[part] || t == kA3b[part];
                return false;
            };
            uint32_t i1[16], i2[16];
            for (uint32_t t = 0; t < 16; ++t)
                i1[t] = r.get(anchor(t) ? m.ib - 1u : m.ib);
            if (m.ib2)
                for (uint32_t t = 0; t < 16; ++t)
                    i2[t] = r.get(t == 0 ? m.ib2 - 1u : m.ib2);
            for (uint32_t t = 0; t < 16; ++t)
            {
                const uint32_t s = subset[t];
                const uint32_t *e0 = e[2 * s], *e1 = e[2 * s + 1];
                uint8_t *o = out + t * 4;
                uint32_t ci = i1[t], cb = m.ib, ai = i1[t], ab = m.ib;
                if (m.ib2)
                {
                    if (isb)
                        ci = i2[t], cb = m.ib2, ai = i1[t], ab = m.ib;
                    else
                        ci = i1[t], cb = m.ib, ai = i2[t], ab = m.ib2;
                }
                const uint8_t *cw = weights(cb), *aw = weights(ab);
                for (uint32_t ch = 0; ch < 3; ++ch)
                    o[ch] = interp(e0[ch], e1[ch], cw[ci]);
                o[3] = m.ab ? interp(e0[3], e1[3], aw[ai]) : 255u;
                if (rot)
                    std::swap(o[3], o[rot - 1]);
            }
        }
    }

    // DDS as PCSX2's loader (thirdparty/pcsx2-gs/compat/GSTextureReplacementLoaders.cpp) accepts it; level 0.
    inline bool loadDds(const std::string &path, Image &img)
    {
        std::FILE *f = std::fopen(path.c_str(), "rb");
        if (!f)
            return img.error = "cannot open", false;
        std::vector<uint8_t> d;
        uint8_t buf[65536];
        for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;)
            d.insert(d.end(), buf, buf + n);
        std::fclose(f);
        const auto u32 = [&](size_t o) { uint32_t v; std::memcpy(&v, d.data() + o, 4); return v; };
        if (d.size() < 128 || std::memcmp(d.data(), "DDS ", 4) != 0 || u32(4) < 124u)
            return img.error = "not a DDS file", false;
        const uint32_t flags = u32(8), h = u32(12), w = u32(16);
        if (w == 0u || h == 0u || w >= 32768u || h >= 32768u || (flags & 0x800000u)) // DDSD_DEPTH: volume
            return img.error = "size or volume", false;
        const uint32_t pfFlags = u32(80), fourcc = u32(84), bitCount = u32(88), rm = u32(92), gm = u32(96), bm = u32(100), am = u32(104);
        size_t off = 128;
        int fmt = 0; // 1 BC1, 2 BC2, 3 BC3, 7 BC7, 10 A8R8G8B8, 11 X8R8G8B8, 12 A8B8G8R8, 13 X8B8G8R8, 14 R8G8B8
        const auto cc = [](const char *s) { return static_cast<uint32_t>(s[0]) | static_cast<uint32_t>(s[1]) << 8 | static_cast<uint32_t>(s[2]) << 16 | static_cast<uint32_t>(s[3]) << 24; };
        if (pfFlags & 0x4u)
        {
            uint32_t dx10 = 0;
            if (fourcc == cc("DX10"))
            {
                if (d.size() < 148)
                    return img.error = "short DX10 header", false;
                if (u32(132) != 3u || u32(140) != 1u) // TEXTURE2D, array size 1
                    return img.error = "not a 2D texture", false;
                dx10 = u32(128);
                off = 148;
            }
            if (fourcc == cc("DXT1") || dx10 == 71u)
                fmt = 1;
            else if (fourcc == cc("DXT2") || fourcc == cc("DXT3") || dx10 == 74u)
                fmt = 2;
            else if (fourcc == cc("DXT4") || fourcc == cc("DXT5") || dx10 == 77u)
                fmt = 3;
            else if (dx10 == 98u)
                fmt = 7;
            else
                return img.error = "compressed format not supported (BC1 / BC2 / BC3 / BC7 are)", false;
        }
        else
        {
            const auto is = [&](uint32_t pf, uint32_t bits, uint32_t r, uint32_t g, uint32_t b, uint32_t a) {
                return pfFlags == pf && fourcc == 0u && bitCount == bits && rm == r && gm == g && bm == b && am == a;
            };
            if (is(0x41u, 32, 0x00FF0000u, 0x0000FF00u, 0x000000FFu, 0xFF000000u))
                fmt = 10;
            else if (is(0x40u, 32, 0x00FF0000u, 0x0000FF00u, 0x000000FFu, 0u))
                fmt = 11;
            else if (is(0x41u, 32, 0x000000FFu, 0x0000FF00u, 0x00FF0000u, 0xFF000000u))
                fmt = 12;
            else if (is(0x40u, 32, 0x000000FFu, 0x0000FF00u, 0x00FF0000u, 0u))
                fmt = 13;
            else if (is(0x40u, 24, 0x00FF0000u, 0x0000FF00u, 0x000000FFu, 0u))
                fmt = 14;
            else
                return img.error = "uncompressed layout not supported", false;
        }
        img.w = w, img.h = h;
        img.alpha = fmt != 1 && fmt != 11 && fmt != 13 && fmt != 14; // BC1: opaque or nothing
        img.rgba.assign(static_cast<size_t>(w) * h * 4u, 0u);
        if (fmt <= 7)
        {
            const uint32_t bw = (w + 3u) / 4u, bh = (h + 3u) / 4u, bytes = fmt == 1 ? 8u : 16u;
            if (d.size() < off + static_cast<size_t>(bw) * bh * bytes)
                return img.error = "short data", false;
            uint8_t px[64];
            for (uint32_t by = 0; by < bh; ++by)
                for (uint32_t bx = 0; bx < bw; ++bx)
                {
                    const uint8_t *blk = d.data() + off + (static_cast<size_t>(by) * bw + bx) * bytes;
                    fmt == 1 ? bcn::bc1(blk, px) : fmt == 2 ? bcn::bc2(blk, px) : fmt == 3 ? bcn::bc3(blk, px) : bcn::bc7(blk, px);
                    for (uint32_t y = 0; y < 4; ++y)
                        for (uint32_t x = 0; x < 4; ++x)
                            if (bx * 4 + x < w && by * 4 + y < h)
                                std::memcpy(&img.rgba[((static_cast<size_t>(by) * 4 + y) * w + bx * 4 + x) * 4], px + (y * 4 + x) * 4, 4);
                }
            for (size_t i = 3; i < img.rgba.size() && !img.alpha; i += 4)
                img.alpha = img.rgba[i] == 0u; // BC1 with holes: transparency of its own
            return true;
        }
        const uint32_t bpp = fmt == 14 ? 3u : 4u;
        if (d.size() < off + static_cast<size_t>(w) * h * bpp)
            return img.error = "short data", false;
        for (size_t i = 0, n = static_cast<size_t>(w) * h; i < n; ++i)
        {
            const uint8_t *s = d.data() + off + i * bpp;
            uint8_t *o = &img.rgba[i * 4];
            switch (fmt)
            {
            case 10: o[0] = s[2], o[1] = s[1], o[2] = s[0], o[3] = s[3]; break;    // BGRA in memory
            case 11: o[0] = s[2], o[1] = s[1], o[2] = s[0], o[3] = 0xFF; break;    // PCSX2 fills 0xFF here
            case 12: std::memcpy(o, s, 4); break;
            case 13: o[0] = s[0], o[1] = s[1], o[2] = s[2], o[3] = 0x80; break;    // and 0x80 here
            default: o[0] = s[2], o[1] = s[1], o[2] = s[0], o[3] = 0xFF; break;    // R8G8B8: BGR in memory
            }
        }
        return true;
    }

    inline bool loadImage(const std::string &path, Image &img)
    {
        std::string ext = std::filesystem::path(path).extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (ext == ".dds")
            return loadDds(path, img);
        if (ext == ".png")
        {
            PngImage png;
            if (!loadPng(path, png))
                return img.error = png.error, false;
            img.w = png.w, img.h = png.h, img.rgba = std::move(png.rgba);
            return true;
        }
        return img.error = "unknown format", false;
    }

    // Resample to W x H: a separable triangle filter whose width follows the scale (box-like when shrinking, bilinear
    // when growing); edge texels clamp. Colour alpha-weighted (premultiplied through both passes, divided at the end: a
    // transparent texel's colour does not darken an edge), alpha filtered as is. Weights per axis are made once; both passes
    // walk memory in order (the column pass adds whole source rows into an output row).
    inline void resample(const Image &src, uint32_t W, uint32_t H, std::vector<uint8_t> &out)
    {
        if (src.w == W && src.h == H)
        {
            out = src.rgba;
            return;
        }
        struct Tap
        {
            uint32_t at;
            float w;
        };
        // taps[first[j] .. first[j + 1]): the source indices and normalised weights of output j.
        const auto weights = [](uint32_t n, uint32_t m, std::vector<uint32_t> &first, std::vector<Tap> &taps) {
            const float scale = static_cast<float>(n) / static_cast<float>(m), support = std::max(1.0f, scale);
            first.assign(1, 0u);
            taps.clear();
            for (uint32_t j = 0; j < m; ++j)
            {
                const float c = (static_cast<float>(j) + 0.5f) * scale - 0.5f;
                const int lo = static_cast<int>(std::floor(c - support)), hi = static_cast<int>(std::ceil(c + support));
                const size_t from = taps.size();
                float wsum = 0.0f;
                for (int i = lo; i <= hi; ++i)
                {
                    const float wgt = std::max(0.0f, 1.0f - std::fabs((static_cast<float>(i) - c) / support));
                    if (wgt <= 0.0f)
                        continue;
                    taps.push_back({static_cast<uint32_t>(std::clamp(i, 0, static_cast<int>(n) - 1)), wgt});
                    wsum += wgt;
                }
                if (wsum > 0.0f)
                    for (size_t t = from; t < taps.size(); ++t)
                        taps[t].w /= wsum;
                first.push_back(static_cast<uint32_t>(taps.size()));
            }
        };
        std::vector<uint32_t> fx, fy;
        std::vector<Tap> tx, ty;
        weights(src.w, W, fx, tx);
        weights(src.h, H, fy, ty);
        // Source rows filtered across (W texels, 7 sums each: premultiplied colour, alpha, plain colour, the last taken where
        // alpha is all 0: a texture whose alpha is not coverage, drawn without it, keeps its colour there), made on demand into
        // a ring that holds one output row's footprint: each source row is filtered once, and the memory is a few rows, not
        // W x src.h (an 8192-high source would take hundreds of MB besides the cache).
        constexpr size_t kC = 7u;
        uint32_t span = 1u, hiRun = 0u;
        for (uint32_t j = 0; j < H; ++j)
        {
            if (fy[j + 1] == fy[j])
                continue;
            uint32_t lo = ty[fy[j]].at;
            for (uint32_t t = fy[j]; t < fy[j + 1]; ++t)
                lo = std::min(lo, ty[t].at), hiRun = std::max(hiRun, ty[t].at);
            span = std::max(span, hiRun - lo + 1u); // rows [lo, hiRun] must all be in the ring for output j
        }
        std::vector<float> ring(static_cast<size_t>(W) * span * kC);
        uint32_t made = 0u; // source rows [0, made) filtered so far
        const auto across = [&](uint32_t y) {
            const uint8_t *in = src.rgba.data() + static_cast<size_t>(y) * src.w * 4u;
            float *o = ring.data() + static_cast<size_t>(y % span) * W * kC;
            for (uint32_t j = 0; j < W; ++j)
            {
                float acc[kC] = {};
                for (uint32_t t = fx[j]; t < fx[j + 1]; ++t)
                {
                    const uint8_t *px = in + static_cast<size_t>(tx[t].at) * 4u;
                    const float w = tx[t].w, a = w * static_cast<float>(px[3]);
                    for (int ch = 0; ch < 3; ++ch)
                    {
                        acc[ch] += a * static_cast<float>(px[ch]);
                        acc[4 + ch] += w * static_cast<float>(px[ch]);
                    }
                    acc[3] += a;
                }
                std::copy(acc, acc + kC, o + static_cast<size_t>(j) * kC);
            }
        };
        // Columns: each output row is a weighted sum of whole filtered rows.
        out.resize(static_cast<size_t>(W) * H * 4u);
        std::vector<float> acc(static_cast<size_t>(W) * kC);
        for (uint32_t j = 0; j < H; ++j)
        {
            for (uint32_t t = fy[j]; t < fy[j + 1]; ++t)
                while (made <= ty[t].at)
                    across(made++);
            std::fill(acc.begin(), acc.end(), 0.0f);
            for (uint32_t t = fy[j]; t < fy[j + 1]; ++t)
            {
                const float wgt = ty[t].w;
                const float *in = ring.data() + static_cast<size_t>(ty[t].at % span) * W * kC;
                for (size_t k = 0; k < acc.size(); ++k)
                    acc[k] += wgt * in[k];
            }
            uint8_t *o = out.data() + static_cast<size_t>(j) * W * 4u;
            for (uint32_t x = 0; x < W; ++x)
            {
                const float *a = acc.data() + static_cast<size_t>(x) * kC;
                const bool covered = a[3] >= 0.5f; // some alpha under the footprint
                for (size_t ch = 0; ch < 3u; ++ch)
                    o[x * 4u + ch] = static_cast<uint8_t>(std::clamp((covered ? a[ch] / a[3] : a[4 + ch]) + 0.5f, 0.0f, 255.0f));
                o[x * 4u + 3u] = static_cast<uint8_t>(std::clamp(a[3] + 0.5f, 0.0f, 255.0f));
            }
        }
    }

    // Mip levels 1.. appended to `rgba` (level 0, w x h RGBA8): a 2x2 box from the level above, alpha-weighted (the colour of
    // a transparent texel does not darken an edge; alpha itself is the plain rounded mean), down to 1 x 1 or 8 levels in all. Returns the level count. The renderer's anisotropic copy path reads them (a far replacement is not read
    // texel by texel at level 0).
    inline uint32_t appendLevels(std::vector<uint8_t> &rgba, uint32_t w, uint32_t h)
    {
        uint32_t count = 1u;
        size_t from = 0;
        uint32_t fw = w, fh = h;
        while (count < 8u && (fw > 1u || fh > 1u))
        {
            const uint32_t lw = std::max(fw >> 1, 1u), lh = std::max(fh >> 1, 1u);
            const size_t to = rgba.size();
            rgba.resize(to + static_cast<size_t>(lw) * lh * 4u);
            // Each output texel averages its 2 x 2 block; on an odd side the last one also takes the leftover row / column
            // (3 x 3 at most), so no source texel is skipped.
            for (uint32_t y = 0; y < lh; ++y)
            {
                const uint32_t y0 = std::min(2u * y, fh - 1u), y1 = y + 1u == lh ? fh - 1u : std::min(2u * y + 1u, fh - 1u);
                for (uint32_t x = 0; x < lw; ++x)
                {
                    const uint32_t x0 = std::min(2u * x, fw - 1u), x1 = x + 1u == lw ? fw - 1u : std::min(2u * x + 1u, fw - 1u);
                    uint32_t n = 0u, asum = 0u, csum[3] = {}, wsum[3] = {};
                    for (uint32_t sy = y0; sy <= y1; ++sy)
                        for (uint32_t sx = x0; sx <= x1; ++sx)
                        {
                            const uint8_t *q = &rgba[from + (static_cast<size_t>(sy) * fw + sx) * 4u];
                            ++n;
                            asum += q[3];
                            for (uint32_t ch = 0; ch < 3u; ++ch)
                                csum[ch] += q[ch], wsum[ch] += uint32_t{q[ch]} * q[3];
                        }
                    uint8_t *o = &rgba[to + (static_cast<size_t>(y) * lw + x) * 4u];
                    for (uint32_t ch = 0; ch < 3u; ++ch)
                        o[ch] = static_cast<uint8_t>(asum == 0u ? (csum[ch] + n / 2u) / n : (wsum[ch] + asum / 2u) / asum);
                    o[3] = static_cast<uint8_t>((asum + n / 2u) / n);
                }
            }
            from = to;
            fw = lw;
            fh = lh;
            ++count;
        }
        return count;
    }

    // The replacement's scale for a w0 x h0 texture: the nearest integer ratio, 1..15, the result at most maxSide per side.
    // maxScale: the renderer's scale (a larger replacement is minified without mips: memory and bandwidth for nothing).
    inline uint32_t chooseScale(uint32_t rw, uint32_t rh, uint32_t w0, uint32_t h0, uint32_t maxSide, uint32_t maxScale = 15u)
    {
        const double ratio = std::max(static_cast<double>(rw) / w0, static_cast<double>(rh) / h0);
        uint32_t k = static_cast<uint32_t>(std::clamp(std::lround(ratio), 1l, static_cast<long>(std::clamp(maxScale, 1u, 15u))));
        while (k > 1u && (w0 * k > maxSide || h0 * k > maxSide))
            --k;
        return k;
    }

    class Index
    {
    public:
        // dir: a folder holding replacements/ (PCSX2_TEXTURE_DIR's form), <dir>/SLUS-21386/replacements, or the files themselves.
        void scan(const std::string &dir)
        {
            namespace fs = std::filesystem;
            std::error_code ec;
            fs::path root = dir;
            if (fs::is_directory(root / "replacements", ec))
                root /= "replacements";
            else if (fs::is_directory(root / TOA_S("SLUS-21386") / "replacements", ec))
                root = root / TOA_S("SLUS-21386") / "replacements";
            try
            {
                m_root = root.string();
            }
            catch (const std::exception &)
            {
                m_root = dir;
            }
            for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec))
            {
                // A name the narrow (Windows code page) form cannot hold throws from string(): that entry is left out
                // (counted as a bad name), the scan goes on.
                try
                {
                    if (!it->is_regular_file(ec))
                        continue;
                    std::string ext = it->path().extension().string();
                    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                    if (ext != ".dds" && ext != ".png")
                    {
                        ext == ".zip" ? ++m_zips : ++m_other;
                        continue;
                    }
                    const std::string name = it->path().filename().string();
                    const std::optional<NameKey> k = parseName(name.c_str());
                    if (!k)
                    {
                        ++m_badNames;
                        continue;
                    }
                    if (m_files.emplace(*k, it->path().string()).second) // the first one found wins (as PCSX2's emplace)
                    {
                        m_filter.insert(filterKey(k->bits, k->rw, k->rh));
                        ++(ext == ".dds" ? m_dds : m_png);
                    }
                }
                catch (const std::exception &)
                {
                    ++m_badNames;
                }
            }
        }
        static uint64_t filterKey(uint32_t bits, uint32_t rw, uint32_t rh) { return static_cast<uint64_t>(bits) << 32 | (rw & 0xFFFFu) << 16 | (rh & 0xFFFFu); }
        bool mayHave(uint32_t bits, uint32_t rw, uint32_t rh) const { return m_filter.count(filterKey(bits, rw, rh)) != 0; }
        const std::string *find(const NameKey &k) const
        {
            const auto it = m_files.find(k);
            return it == m_files.end() ? nullptr : &it->second;
        }
        size_t size() const { return m_files.size(); }
        const std::string &root() const { return m_root; }
        uint32_t dds() const { return m_dds; }
        uint32_t png() const { return m_png; }
        uint32_t badNames() const { return m_badNames; }
        uint32_t zips() const { return m_zips; }
        uint32_t other() const { return m_other; }

    private:
        std::unordered_map<NameKey, std::string, NameKeyHash> m_files;
        std::unordered_set<uint64_t> m_filter;
        std::string m_root;
        uint32_t m_dds = 0, m_png = 0, m_badNames = 0, m_zips = 0, m_other = 0;
    };

    // Packs made for PCSX2 store alpha as the GS has it (0x80 = opaque); some store 0..255, and every blend then counts twice (washed out). Told from
    // the texture the file replaces: it never goes above 0x80, and the file's largest and mean alpha are both about twice its own (a PCSX2 pack: about
    // the same, also with bolder letters or a few values above 0x80 from its compression). own: max 0 or mean 0 = not known, as stored.
    // A file without alpha that is filled with 0xFF is the same case (opaque there counts twice in a blend), also over a texture with holes: the file has
    // none of them either way, but its solid part must not be see-through (Baticul's cable car: 98 % solid, one cut-out in a corner).
    inline bool stretchedAlpha(const Image &img, uint32_t ownMax, float ownMean)
    {
        if (ownMax == 0u || ownMax > 0x80u || !(ownMean > 0.0f) || img.rgba.empty())
            return false;
        uint64_t sum = 0;
        uint32_t most = 0;
        for (size_t i = 3; i < img.rgba.size(); i += 4)
        {
            sum += img.rgba[i];
            most = std::max<uint32_t>(most, img.rgba[i]);
        }
        return most > 0x80u && most * 2u >= ownMax * 3u && static_cast<float>(sum) / static_cast<float>(img.rgba.size() / 4u) >= 1.5f * ownMean;
    }

    struct Job
    {
        uint64_t tag = 0;
        std::string path;
        uint32_t w0 = 0, h0 = 0; // the texture's size at 1x
        uint32_t alphaMax = 0;   // its own alpha (alphaRange), 0: not known
        float alphaMean = 0.0f;
    };
    struct Result
    {
        uint64_t tag = 0;
        bool ok = false;
        uint32_t scale = 1, w = 0, h = 0; // w = w0 * scale
        uint32_t levels = 1;              // mip levels in rgba, one after another (level i: max(1, w >> i) x max(1, h >> i))
        std::shared_ptr<const std::vector<uint8_t>> rgba;
        std::string error, path;
    };

    // One worker thread, below normal priority (it must not take a core from the game's threads): load + decode and
    // resample to w0 * k. The finished replacements are cached by (path, size), RAM-capped LRU: a replacement asked again
    // (new texels, a slot made again) is never decoded or resampled twice.
    class Worker
    {
    public:
        explicit Worker(size_t ramCap, uint32_t maxSide, uint32_t maxScale = 15u, bool levels = false)
            : m_ramCap(ramCap), m_maxSide(maxSide), m_maxScale(maxScale), m_levels(levels), m_thread([this] { run(); }) {}
        ~Worker()
        {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_stop = true;
            }
            m_cv.notify_all();
            m_thread.join();
        }
        bool submit(Job job) // false: the queue is full (asked again at a later hit)
        {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_jobs.size() >= kMaxJobs)
                    return false;
                m_jobs.push_back(std::move(job));
            }
            m_cv.notify_one();
            return true;
        }
        void cancel(uint64_t tag)
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_jobs.erase(std::remove_if(m_jobs.begin(), m_jobs.end(), [&](const Job &j) { return j.tag == tag; }), m_jobs.end());
            if (m_running == tag)
                m_cancelled.insert(tag); // its result is dropped when it comes
        }
        bool ready() const { return m_ready.load(std::memory_order_acquire) != 0; }
        std::vector<Result> take()
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            std::vector<Result> r;
            r.swap(m_results);
            m_ready.store(0, std::memory_order_release);
            return r;
        }
        uint64_t decodes() const { return m_decodes.load(); }
        uint64_t cacheHits() const { return m_cacheHits.load(); }
        uint64_t alphaScaled() const { return m_alphaScaled.load(); } // files scaled from 0..255
        uint64_t noAlpha() const { return m_noAlpha.load(); }         // files without an alpha channel (a fill of 0xFF is scaled like any other)
        uint64_t workMicros() const { return m_workMicros.load(); }

    private:
        static constexpr size_t kMaxJobs = 256;
        struct Cached
        {
            std::string key; // path, then the game texture's size
            std::shared_ptr<const std::vector<uint8_t>> rgba;
            uint32_t w, h, scale, levels;
            size_t bytes;
        };
        void run()
        {
#if defined(__linux__)
            if (std::FILE *f = std::fopen("/proc/thread-self/comm", "w"))
            {
                std::fputs("texpack", f);
                std::fclose(f);
            }
            setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), 10);
#elif defined(_WIN32)
            SetThreadPriority(GetCurrentThread(), -1); // THREAD_PRIORITY_BELOW_NORMAL
#elif defined(__APPLE__)
            pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#endif
            for (;;)
            {
                Job job;
                {
                    std::unique_lock<std::mutex> lock(m_mutex);
                    m_cv.wait(lock, [&] { return m_stop || !m_jobs.empty(); });
                    if (m_stop)
                        return;
                    job = std::move(m_jobs.front());
                    m_jobs.pop_front();
                    m_running = job.tag;
                }
                const auto t0 = std::chrono::steady_clock::now();
                Result res;
                res.tag = job.tag;
                res.path = job.path;
                try // out of memory or any other failure: this replacement fails, the game goes on
                {
                    const std::string key = job.path + '\n' + std::to_string(job.w0) + 'x' + std::to_string(job.h0);
                    if (const Cached *hit = cached(key))
                    {
                        res.scale = hit->scale, res.w = hit->w, res.h = hit->h, res.levels = hit->levels;
                        res.rgba = hit->rgba;
                        res.ok = true;
                    }
                    else
                    {
                        Image img;
                        loadImage(job.path, img);
                        ++m_decodes;
                        if (!img.error.empty())
                            res.error = img.error;
                        else
                        {
                            m_noAlpha += img.alpha ? 0u : 1u;
                            if (stretchedAlpha(img, job.alphaMax, job.alphaMean))
                            {
                                for (size_t i = 3; i < img.rgba.size(); i += 4)
                                    img.rgba[i] = static_cast<uint8_t>((img.rgba[i] * 128u + 127u) / 255u);
                                ++m_alphaScaled;
                            }
                            res.scale = chooseScale(img.w, img.h, job.w0, job.h0, m_maxSide, m_maxScale);
                            res.w = job.w0 * res.scale, res.h = job.h0 * res.scale;
                            auto px = std::make_shared<std::vector<uint8_t>>();
                            resample(img, res.w, res.h, *px);
                            if (m_levels)
                                res.levels = appendLevels(*px, res.w, res.h);
                            res.rgba = px;
                            res.ok = true;
                            remember(Cached{key, px, res.w, res.h, res.scale, res.levels, px->size()});
                        }
                    }
                }
                catch (const std::exception &e)
                {
                    res.ok = false;
                    res.rgba.reset();
                    res.levels = 1u;
                    // Short fixed texts (in the string's own buffer: no allocation here, after an out-of-memory).
                    res.error = dynamic_cast<const std::bad_alloc *>(&e) ? "out of memory" : "load failed";
                }
                m_workMicros += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
                std::lock_guard<std::mutex> lock(m_mutex);
                m_running = 0;
                if (m_cancelled.erase(job.tag))
                    continue;
                m_results.push_back(std::move(res));
                m_ready.store(1, std::memory_order_release);
            }
        }
        const Cached *cached(const std::string &key)
        {
            const auto at = m_lruIndex.find(key);
            if (at == m_lruIndex.end())
                return nullptr;
            m_lru.splice(m_lru.begin(), m_lru, at->second);
            ++m_cacheHits;
            return &m_lru.front();
        }
        void remember(Cached c)
        {
            const size_t bytes = c.bytes;
            if (bytes > m_ramCap || m_lruIndex.count(c.key))
                return;
            m_lru.push_front(std::move(c));
            m_lruIndex.emplace(m_lru.front().key, m_lru.begin());
            m_lruBytes += bytes;
            while (m_lruBytes > m_ramCap && !m_lru.empty())
            {
                m_lruBytes -= m_lru.back().bytes;
                m_lruIndex.erase(m_lru.back().key);
                m_lru.pop_back();
            }
        }
        size_t m_ramCap;
        uint32_t m_maxSide, m_maxScale;
        bool m_levels; // make mip levels (the device has them)
        std::mutex m_mutex;
        std::condition_variable m_cv;
        std::deque<Job> m_jobs;
        std::vector<Result> m_results;
        std::unordered_set<uint64_t> m_cancelled; // at most the running job's tag
        uint64_t m_running = 0;
        std::list<Cached> m_lru; // worker thread only
        std::unordered_map<std::string, std::list<Cached>::iterator> m_lruIndex;
        size_t m_lruBytes = 0;
        std::atomic<int> m_ready{0};
        std::atomic<uint64_t> m_decodes{0}, m_cacheHits{0}, m_workMicros{0}, m_alphaScaled{0}, m_noAlpha{0};
        bool m_stop = false;
        std::thread m_thread; // last: starts after the members above
    };
}
