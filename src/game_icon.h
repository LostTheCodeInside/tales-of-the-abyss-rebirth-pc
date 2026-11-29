#pragma once
// The window and taskbar icon while the game runs: a Mieu picture read from the player's own disc image at start. The
// picture is game art, so nothing of it is stored in the repository or in an executable: this file only knows where it
// sits (the TIM2 DB_SECRET_MYU.TM2 in TO7EV.CVM) and how to turn it into icon sizes. The executables' own icon
// (resources/toa.ico) stays until this succeeds; a disc that is missing or does not decode leaves it in place.
//
//   std::vector<toa::game_icon::Image> icons; std::string error;
//   if (toa::game_icon::load(isoPath, icons, error)) ...   // square RGBA images, kSizes pixels wide
//
// Header only, so the game and the launcher share one copy (the caller links src/fmv/disc.cpp for the CVM lookup).
#include "fmv/disc.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace toa::game_icon
{
    constexpr std::array<int, 9> kSizes = {16, 20, 24, 32, 40, 48, 64, 128, 256};

    struct Image
    {
        int size = 0;               // width = height
        std::vector<uint8_t> rgba;  // size * size * 4, straight (not premultiplied) alpha
    };

    namespace detail
    {
        constexpr const char *kArchive = "TO7EV.CVM";
        constexpr const char *kPicture = "DB_SECRET_MYU.TM2";
        constexpr uint64_t kMaxPicture = 8u << 20u; // the real file is about 1 MB
        constexpr int kMaxSide = 2048;

        struct Picture
        {
            int width = 0, height = 0;
            std::vector<uint8_t> rgba; // straight alpha, white background not yet keyed out
        };

        inline uint32_t le32(const uint8_t *p)
        {
            return uint32_t(p[0]) | uint32_t(p[1]) << 8u | uint32_t(p[2]) << 16u | uint32_t(p[3]) << 24u;
        }
        inline uint32_t le16(const uint8_t *p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8u; }

        // The first TIM2 picture: 8 or 4 bits per pixel with a palette (16 or 32 bit entries, the PS2's CSM1 order for
        // 256 colours), or 32 bit. Anything else is refused.
        inline bool decodeTim2(const std::vector<uint8_t> &d, Picture &out, std::string &error)
        {
            if (d.size() < 16u + 0x30u || std::memcmp(d.data(), "TIM2", 4u) != 0 || le16(&d[6]) < 1u)
            {
                error = "not a TIM2 picture";
                return false;
            }
            const uint8_t *h = &d[16];
            const uint32_t clutSize = le32(h + 4), imageSize = le32(h + 8);
            const uint32_t headerSize = le16(h + 12), colours = le16(h + 14);
            const int clutType = h[0x12], imageType = h[0x13];
            const int w = int(le16(h + 0x14)), ht = int(le16(h + 0x16));
            if (w < 1 || ht < 1 || w > kMaxSide || ht > kMaxSide || headerSize < 0x30u ||
                16u + uint64_t(headerSize) + imageSize + clutSize > d.size())
            {
                error = "bad TIM2 header";
                return false;
            }
            const uint8_t *img = &d[16u + headerSize];
            const uint8_t *clut = img + imageSize;
            const size_t pixels = size_t(w) * size_t(ht);
            out.width = w;
            out.height = ht;
            out.rgba.assign(pixels * 4u, 0u);
            if (imageType == 3) // 32 bit RGBA, alpha 0..128
            {
                if (imageSize < pixels * 4u)
                {
                    error = "short TIM2 image";
                    return false;
                }
                for (size_t i = 0; i < pixels; ++i)
                {
                    out.rgba[i * 4u + 0u] = img[i * 4u + 0u];
                    out.rgba[i * 4u + 1u] = img[i * 4u + 1u];
                    out.rgba[i * 4u + 2u] = img[i * 4u + 2u];
                    out.rgba[i * 4u + 3u] = uint8_t(std::min<unsigned>(255u, unsigned(img[i * 4u + 3u]) * 2u));
                }
                return true;
            }
            if (imageType != 5 && imageType != 4)
            {
                error = "unsupported TIM2 image type " + std::to_string(imageType);
                return false;
            }
            const bool wide = (clutType & 0x3f) == 3; // 32 bit palette entries
            if (colours < 1u || colours > 256u || clutSize < colours * (wide ? 4u : 2u))
            {
                error = "bad TIM2 palette";
                return false;
            }
            if (imageSize < (imageType == 5 ? pixels : pixels / 2u))
            {
                error = "short TIM2 image";
                return false;
            }
            std::array<std::array<uint8_t, 4>, 256> palette{};
            for (unsigned i = 0; i < colours; ++i)
            {
                if (wide)
                {
                    palette[i] = {clut[i * 4u], clut[i * 4u + 1u], clut[i * 4u + 2u],
                                  uint8_t(std::min<unsigned>(255u, unsigned(clut[i * 4u + 3u]) * 2u))};
                }
                else
                {
                    const uint32_t v = le16(clut + i * 2u);
                    palette[i] = {uint8_t((v & 31u) * 255u / 31u), uint8_t(((v >> 5u) & 31u) * 255u / 31u),
                                  uint8_t(((v >> 10u) & 31u) * 255u / 31u), uint8_t(v & 0x8000u ? 255u : 0u)};
                }
            }
            if (colours == 256u) // CSM1: bits 3 and 4 of the index are swapped
            {
                auto swapped = palette;
                for (unsigned i = 0; i < 256u; ++i)
                    swapped[i] = palette[(i & 0xe7u) | ((i & 8u) << 1u) | ((i & 16u) >> 1u)];
                palette = swapped;
            }
            for (size_t i = 0; i < pixels; ++i)
            {
                const unsigned index = imageType == 5 ? img[i] : ((i & 1u) ? img[i / 2u] >> 4u : img[i / 2u] & 15u);
                std::memcpy(&out.rgba[i * 4u], palette[index].data(), 4u);
            }
            return true;
        }

        // Clears the alpha of the near-white background that touches the border (flood fill), shaves one pixel off the
        // edge and softens it, so no white fringe is left around the figure.
        inline void keyBackground(Picture &p)
        {
            const int w = p.width, h = p.height;
            const size_t n = size_t(w) * size_t(h);
            auto white = [&](size_t i) { return std::min({p.rgba[i * 4u], p.rgba[i * 4u + 1u], p.rgba[i * 4u + 2u]}) >= 241u; };
            std::vector<uint8_t> seen(n, 0u);
            std::vector<uint32_t> stack;
            auto push = [&](int x, int y)
            {
                const size_t i = size_t(y) * size_t(w) + size_t(x);
                if (!seen[i] && white(i))
                {
                    seen[i] = 1u;
                    stack.push_back(uint32_t(i));
                }
            };
            for (int x = 0; x < w; ++x)
            {
                push(x, 0);
                push(x, h - 1);
            }
            for (int y = 0; y < h; ++y)
            {
                push(0, y);
                push(w - 1, y);
            }
            while (!stack.empty())
            {
                const uint32_t i = stack.back();
                stack.pop_back();
                const int x = int(i % uint32_t(w)), y = int(i / uint32_t(w));
                if (x + 1 < w) push(x + 1, y);
                if (x > 0) push(x - 1, y);
                if (y + 1 < h) push(x, y + 1);
                if (y > 0) push(x, y - 1);
            }
            std::vector<float> mask(n), tmp(n);
            for (size_t i = 0; i < n; ++i)
                mask[i] = seen[i] ? 0.0f : 255.0f;
            // 3x3 minimum, then a Gaussian of sigma 0.8 (separable, radius 2)
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x)
                {
                    float m = 255.0f;
                    for (int dy = -1; dy <= 1; ++dy)
                        for (int dx = -1; dx <= 1; ++dx)
                        {
                            const int xx = std::clamp(x + dx, 0, w - 1), yy = std::clamp(y + dy, 0, h - 1);
                            m = std::min(m, mask[size_t(yy) * size_t(w) + size_t(xx)]);
                        }
                    tmp[size_t(y) * size_t(w) + size_t(x)] = m;
                }
            float k[5], total = 0.0f;
            for (int i = -2; i <= 2; ++i)
                total += k[i + 2] = std::exp(-float(i * i) / (2.0f * 0.8f * 0.8f));
            for (float &v : k)
                v /= total;
            std::vector<float> blur(n);
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x)
                {
                    float s = 0.0f;
                    for (int i = -2; i <= 2; ++i)
                        s += k[i + 2] * tmp[size_t(y) * size_t(w) + size_t(std::clamp(x + i, 0, w - 1))];
                    blur[size_t(y) * size_t(w) + size_t(x)] = s;
                }
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x)
                {
                    float s = 0.0f;
                    for (int i = -2; i <= 2; ++i)
                        s += k[i + 2] * blur[size_t(std::clamp(y + i, 0, h - 1)) * size_t(w) + size_t(x)];
                    p.rgba[(size_t(y) * size_t(w) + size_t(x)) * 4u + 3u] = uint8_t(std::clamp(s + 0.5f, 0.0f, 255.0f));
                }
        }

        struct Box
        {
            int x0, y0, x1, y1;
        };

        inline Box pad(Box b, int amount) { return {b.x0 - amount, b.y0 - amount, b.x1 + amount, b.y1 + amount}; }

        // The square around `box` scaled to size x size: an area average over premultiplied colours (a box filter, no
        // fringe), transparent outside the picture, and for small icons a light unsharp mask.
        inline Image render(const Picture &p, Box box, int size)
        {
            const int side = std::max(box.x1 - box.x0, box.y1 - box.y0);
            const double cx = (box.x0 + box.x1) / 2.0, cy = (box.y0 + box.y1) / 2.0;
            const int sx0 = int(std::lround(cx - side / 2.0)), sy0 = int(std::lround(cy - side / 2.0));
            const double step = double(side) / double(size);
            std::vector<float> pm(size_t(size) * size_t(size) * 4u, 0.0f);
            for (int oy = 0; oy < size; ++oy)
            {
                const double ya = sy0 + oy * step, yb = ya + step;
                const int yi0 = std::max(0, int(std::floor(ya))), yi1 = std::min(p.height, int(std::ceil(yb)));
                for (int ox = 0; ox < size; ++ox)
                {
                    const double xa = sx0 + ox * step, xb = xa + step;
                    const int xi0 = std::max(0, int(std::floor(xa))), xi1 = std::min(p.width, int(std::ceil(xb)));
                    double r = 0, g = 0, b = 0, a = 0;
                    for (int y = yi0; y < yi1; ++y)
                    {
                        const double wy = std::min<double>(y + 1, yb) - std::max<double>(y, ya);
                        for (int x = xi0; x < xi1; ++x)
                        {
                            const double wgt = wy * (std::min<double>(x + 1, xb) - std::max<double>(x, xa));
                            const uint8_t *s = &p.rgba[(size_t(y) * size_t(p.width) + size_t(x)) * 4u];
                            const double al = s[3] / 255.0 * wgt;
                            r += s[0] * al;
                            g += s[1] * al;
                            b += s[2] * al;
                            a += al;
                        }
                    }
                    float *d = &pm[(size_t(oy) * size_t(size) + size_t(ox)) * 4u];
                    const double inv = 1.0 / (step * step);
                    d[0] = float(r * inv);
                    d[1] = float(g * inv);
                    d[2] = float(b * inv);
                    d[3] = float(a * inv * 255.0);
                }
            }
            if (size <= 48) // unsharp mask, radius about 0.6 px, 70 %, threshold 2 (of 255)
            {
                std::vector<float> sharp = pm;
                const float kern[3] = {0.15f, 0.70f, 0.15f};
                for (int y = 0; y < size; ++y)
                    for (int x = 0; x < size; ++x)
                        for (int c = 0; c < 3; ++c)
                        {
                            float blurred = 0.0f;
                            for (int dy = -1; dy <= 1; ++dy)
                                for (int dx = -1; dx <= 1; ++dx)
                                {
                                    const int xx = std::clamp(x + dx, 0, size - 1), yy = std::clamp(y + dy, 0, size - 1);
                                    blurred += kern[dx + 1] * kern[dy + 1] * pm[(size_t(yy) * size_t(size) + size_t(xx)) * 4u + size_t(c)];
                                }
                            float &v = sharp[(size_t(y) * size_t(size) + size_t(x)) * 4u + size_t(c)];
                            const float diff = v - blurred;
                            if (std::fabs(diff) >= 2.0f)
                                v = std::clamp(v + 0.7f * diff, 0.0f, pm[(size_t(y) * size_t(size) + size_t(x)) * 4u + 3u]);
                        }
                pm.swap(sharp);
            }
            Image out;
            out.size = size;
            out.rgba.assign(size_t(size) * size_t(size) * 4u, 0u);
            for (size_t i = 0; i < size_t(size) * size_t(size); ++i)
            {
                const float a = pm[i * 4u + 3u];
                if (a < 0.5f)
                    continue;
                for (size_t c = 0; c < 3u; ++c)
                    out.rgba[i * 4u + c] = uint8_t(std::clamp(pm[i * 4u + c] * 255.0f / a + 0.5f, 0.0f, 255.0f));
                out.rgba[i * 4u + 3u] = uint8_t(std::clamp(a + 0.5f, 0.0f, 255.0f));
            }
            return out;
        }
    } // namespace detail

    // Reads the picture out of `iso` and builds the icon sizes (largest last). false with a reason in `error` when the
    // image, the CVM or the picture is missing or does not decode; `out` is then empty.
    inline bool load(const std::filesystem::path &iso, std::vector<Image> &out, std::string &error)
    {
        out.clear();
        try
        {
            fmv::DiscFile file;
            if (!fmv::findCvmFile(iso, detail::kArchive, detail::kPicture, file, error))
                return false;
            if (file.size < 64u || file.size > detail::kMaxPicture)
            {
                error = "unexpected picture size";
                return false;
            }
            std::ifstream in(iso, std::ios::binary);
            std::vector<uint8_t> data(static_cast<size_t>(file.size));
            in.seekg(static_cast<std::streamoff>(file.offset));
            if (!in.read(reinterpret_cast<char *>(data.data()), static_cast<std::streamsize>(data.size())))
            {
                error = "cannot read the picture";
                return false;
            }
            detail::Picture picture;
            if (!detail::decodeTim2(data, picture, error))
                return false;
            detail::keyBackground(picture);
            // the figure's box: alpha above 40
            int x0 = picture.width, y0 = picture.height, x1 = 0, y1 = 0;
            for (int y = 0; y < picture.height; ++y)
                for (int x = 0; x < picture.width; ++x)
                    if (picture.rgba[(size_t(y) * size_t(picture.width) + size_t(x)) * 4u + 3u] > 40u)
                    {
                        x0 = std::min(x0, x);
                        x1 = std::max(x1, x + 1);
                        y0 = std::min(y0, y);
                        y1 = std::max(y1, y + 1);
                    }
            if (x1 - x0 < 8 || y1 - y0 < 8)
            {
                error = "the picture has no figure";
                return false;
            }
            const detail::Box figure{x0, y0, x1, y1};
            const detail::Box full = detail::pad(figure, 24);
            // up to 32 px the head alone (the ears are the silhouette), larger sizes the whole figure
            const int inset = int(std::lround((x1 - x0) * 0.09));
            const detail::Box head = detail::pad({x0 + inset, y0, x1 - inset, y0 + int(std::lround((y1 - y0) * 0.70))}, 14);
            for (int size : kSizes)
                out.push_back(detail::render(picture, size <= 32 ? head : full, size));
            return true;
        }
        catch (const std::exception &e)
        {
            out.clear();
            error = e.what();
            return false;
        }
    }
} // namespace toa::game_icon
