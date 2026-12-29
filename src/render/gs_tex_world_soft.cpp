#include "gs_tex_world_soft.h"

#include "gs_tex_esrgan.h"
#include "gs_tex_upscale.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iterator>

namespace toa::render
{
    bool worldSoftOn()
    {
        static const bool on = [] {
            const char *v = std::getenv("PS2X_NATIVE_WORLD_SOFT");
            return !v || *v != '0';
        }();
        return on;
    }

    bool worldSoftTexture(uint64_t contentHash, uint32_t width, uint32_t height)
    {
        return worldSoftOn() && std::any_of(std::begin(kWorldSoftTextures), std::end(kWorldSoftTextures), [&](const WorldSoftTexture &t) {
                   return t.hash == contentHash && t.width == width && t.height == height;
               });
    }

    bool worldSoftFill(const uint32_t *texels, uint32_t width, uint32_t height, std::vector<uint32_t> &filled)
    {
        if (!worldSoftOn() || std::none_of(std::begin(kWorldSoftTextures), std::end(kWorldSoftTextures), [&](const WorldSoftTexture &t) { return t.width == width && t.height == height; }))
            return false;
        const size_t n = static_cast<size_t>(width) * height;
        filled.assign(texels, texels + n);
        if (!worldSoftTexture(texContentHash(filled), width, height))
            return false;
        std::vector<float> rgb; // planar, 0..1: four texels past the edge, more than anything visible reads
        esrganFill(texels, width, height, rgb);
        for (size_t i = 0; i < n; ++i)
        {
            uint32_t c = 0x80000000u;
            for (uint32_t k = 0; k < 3u; ++k)
                c |= static_cast<uint32_t>(std::clamp(rgb[k * n + i], 0.0f, 1.0f) * 255.0f + 0.5f) << (8u * k);
            filled[i] = c;
        }
        return true;
    }

    void worldSoftAlpha(const uint32_t *texels, uint32_t width, uint32_t height, uint32_t scale, std::vector<uint32_t> &copy)
    {
        // Catmull-Rom, never past the 4 x 4 texels it reads.
        std::vector<float> weight(4u * scale);
        std::vector<int> first(scale);
        for (uint32_t s = 0; s < scale; ++s)
        {
            const float at = (static_cast<float>(s) + 0.5f) / static_cast<float>(scale) - 0.5f, low = std::floor(at), t = at - low;
            first[s] = static_cast<int>(low) - 1;
            weight[4u * s] = ((-0.5f * t + 1.0f) * t - 0.5f) * t;
            weight[4u * s + 1u] = (1.5f * t - 2.5f) * t * t + 1.0f;
            weight[4u * s + 2u] = ((-1.5f * t + 2.0f) * t + 0.5f) * t;
            weight[4u * s + 3u] = (0.5f * t - 0.5f) * t * t;
        }
        const auto clampTo = [](int v, uint32_t size) { return static_cast<uint32_t>(std::clamp(v, 0, static_cast<int>(size) - 1)); };
        for (uint32_t y = 0; y < height * scale; ++y)
            for (uint32_t x = 0; x < width * scale; ++x)
            {
                const uint32_t sx = x % scale, sy = y % scale;
                const int x0 = static_cast<int>(x / scale) + first[sx], y0 = static_cast<int>(y / scale) + first[sy];
                float sum = 0.0f, lo = 255.0f, hi = 0.0f;
                for (int j = 0; j < 4; ++j)
                    for (int i = 0; i < 4; ++i)
                    {
                        const float a = static_cast<float>(texels[static_cast<size_t>(clampTo(y0 + j, height)) * width + clampTo(x0 + i, width)] >> 24);
                        sum += a * weight[4u * sx + static_cast<uint32_t>(i)] * weight[4u * sy + static_cast<uint32_t>(j)];
                        lo = std::min(lo, a), hi = std::max(hi, a);
                    }
                uint32_t &c = copy[static_cast<size_t>(y) * width * scale + x];
                c = (c << 8 >> 8) | static_cast<uint32_t>(std::clamp(sum, lo, hi) + 0.5f) << 24;
            }
    }
}
