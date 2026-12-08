#pragma once
// texpack-native-1208: PNG reader for replacement packs (own code; inflate from the vendored zlib 1.3.1, Z_PREFIX).
// Output as PCSX2's PNG loaders give it: RGBA8 rows, RGBA as stored, images without alpha get A = 0x80 (opaque in GS terms),
// no premultiply. Colour types 0 / 2 / 3 / 4 / 6, bit depths 1 / 2 / 4 / 8 / 16 (16: the high byte); palette alpha from
// tRNS. Interlaced (Adam7) images are refused with an error. Chunk CRCs checked; sizes bounded.

#ifndef Z_PREFIX
#define Z_PREFIX
#endif
#ifndef NO_GZIP
#define NO_GZIP
#endif
#include "zlib.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace toa::render::texpack
{
    struct PngImage
    {
        uint32_t w = 0, h = 0;
        std::vector<uint8_t> rgba;
        std::string error;
    };

    inline bool decodePng(const uint8_t *data, size_t size, PngImage &img, uint32_t maxSide = 16384u)
    {
        static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
        const auto fail = [&](const char *why) { img.error = why; img.rgba.clear(); img.w = img.h = 0; return false; };
        if (size < 8 || std::memcmp(data, sig, 8) != 0)
            return fail("not a PNG file");
        const auto be32 = [](const uint8_t *p) { return static_cast<uint32_t>(p[0]) << 24 | static_cast<uint32_t>(p[1]) << 16 | static_cast<uint32_t>(p[2]) << 8 | p[3]; };
        uint32_t w = 0, h = 0, depth = 0, type = 0;
        bool haveHeader = false, end = false;
        uint8_t palette[256][4];
        uint32_t paletteSize = 0;
        uint16_t trnsGrey = 0, trnsRgb[3] = {0, 0, 0};
        bool trnsKey = false;
        std::vector<uint8_t> idat;
        size_t pos = 8;
        while (pos + 12 <= size && !end)
        {
            const uint32_t len = be32(data + pos);
            if (len > 0x7FFFFFFFu || pos + 12 + static_cast<size_t>(len) > size)
                return fail("truncated chunk");
            const uint8_t *tag = data + pos + 4, *body = data + pos + 8;
            const uint32_t crc = be32(body + len);
            if (static_cast<uint32_t>(crc32(crc32(0L, Z_NULL, 0), tag, len + 4u)) != crc)
                return fail("chunk CRC mismatch");
            if (!std::memcmp(tag, "IHDR", 4))
            {
                if (len != 13 || haveHeader)
                    return fail("bad IHDR");
                w = be32(body), h = be32(body + 4), depth = body[8], type = body[9];
                if (body[10] != 0 || body[11] != 0)
                    return fail("unknown compression or filter method");
                if (body[12] != 0)
                    return fail("interlaced PNG not supported");
                if (w == 0 || h == 0 || w > maxSide || h > maxSide)
                    return fail("size out of range");
                const bool ok = (type == 0 && (depth == 1 || depth == 2 || depth == 4 || depth == 8 || depth == 16)) ||
                                (type == 3 && (depth == 1 || depth == 2 || depth == 4 || depth == 8)) ||
                                ((type == 2 || type == 4 || type == 6) && (depth == 8 || depth == 16));
                if (!ok)
                    return fail("colour type / bit depth not valid");
                haveHeader = true;
            }
            else if (!std::memcmp(tag, "PLTE", 4))
            {
                if (len % 3 || len / 3 > 256 || len == 0)
                    return fail("bad PLTE");
                paletteSize = len / 3;
                for (uint32_t i = 0; i < paletteSize; ++i)
                    palette[i][0] = body[i * 3], palette[i][1] = body[i * 3 + 1], palette[i][2] = body[i * 3 + 2], palette[i][3] = 0x80;
            }
            else if (!std::memcmp(tag, "tRNS", 4))
            {
                if (type == 3)
                {
                    if (len > paletteSize)
                        return fail("bad tRNS");
                    for (uint32_t i = 0; i < len; ++i)
                        palette[i][3] = body[i];
                }
                else if (type == 0 && len == 2)
                    trnsKey = true, trnsGrey = static_cast<uint16_t>(body[0] << 8 | body[1]);
                else if (type == 2 && len == 6)
                {
                    trnsKey = true;
                    for (int i = 0; i < 3; ++i)
                        trnsRgb[i] = static_cast<uint16_t>(body[2 * i] << 8 | body[2 * i + 1]);
                }
            }
            else if (!std::memcmp(tag, "IDAT", 4))
            {
                if (!haveHeader)
                    return fail("IDAT before IHDR");
                if (idat.size() + len > (static_cast<size_t>(512) << 20u))
                    return fail("too much image data");
                idat.insert(idat.end(), body, body + len);
            }
            else if (!std::memcmp(tag, "IEND", 4))
                end = true;
            else if (!(tag[0] & 0x20))
                return fail("unknown critical chunk");
            pos += 12 + static_cast<size_t>(len);
        }
        if (!haveHeader || idat.empty())
            return fail("no image data");
        if (type == 3 && paletteSize == 0)
            return fail("palette image without PLTE");
        const uint32_t channels = type == 0 ? 1u : type == 2 ? 3u : type == 3 ? 1u : type == 4 ? 2u : 4u;
        const uint64_t bitsPerPixel = static_cast<uint64_t>(channels) * depth;
        const uint64_t rowBytes = (bitsPerPixel * w + 7u) / 8u;
        const uint64_t raw = (rowBytes + 1u) * h;
        if (raw > (static_cast<uint64_t>(1) << 31))
            return fail("image too large");
        std::vector<uint8_t> buf(static_cast<size_t>(raw));
        z_stream zs{};
        if (inflateInit(&zs) != Z_OK)
            return fail("inflateInit failed");
        zs.next_in = idat.data();
        zs.avail_in = static_cast<uInt>(idat.size());
        zs.next_out = buf.data();
        zs.avail_out = static_cast<uInt>(buf.size());
        const int zr = inflate(&zs, Z_FINISH);
        const uLong produced = zs.total_out;
        inflateEnd(&zs);
        if (zr != Z_STREAM_END || produced != raw)
            return fail("image data does not inflate to the image size");
        // Unfilter in place.
        const uint32_t bpp = static_cast<uint32_t>((bitsPerPixel + 7u) / 8u); // bytes per complete pixel (>= 1)
        const size_t rb = static_cast<size_t>(rowBytes);
        for (uint32_t y = 0; y < h; ++y)
        {
            uint8_t *row = buf.data() + static_cast<size_t>(y) * (rb + 1u);
            const uint8_t filter = row[0];
            uint8_t *cur = row + 1;
            const uint8_t *prev = y ? buf.data() + static_cast<size_t>(y - 1u) * (rb + 1u) + 1 : nullptr;
            switch (filter)
            {
            case 0:
                break;
            case 1:
                for (size_t i = bpp; i < rb; ++i)
                    cur[i] = static_cast<uint8_t>(cur[i] + cur[i - bpp]);
                break;
            case 2:
                if (prev)
                    for (size_t i = 0; i < rb; ++i)
                        cur[i] = static_cast<uint8_t>(cur[i] + prev[i]);
                break;
            case 3:
                for (size_t i = 0; i < rb; ++i)
                {
                    const uint32_t left = i >= bpp ? cur[i - bpp] : 0u, up = prev ? prev[i] : 0u;
                    cur[i] = static_cast<uint8_t>(cur[i] + ((left + up) >> 1));
                }
                break;
            case 4:
                for (size_t i = 0; i < rb; ++i)
                {
                    const int a = i >= bpp ? cur[i - bpp] : 0, b = prev ? prev[i] : 0, c = (prev && i >= bpp) ? prev[i - bpp] : 0;
                    const int p = a + b - c, pa = p > a ? p - a : a - p, pb = p > b ? p - b : b - p, pc = p > c ? p - c : c - p;
                    cur[i] = static_cast<uint8_t>(cur[i] + ((pa <= pb && pa <= pc) ? a : pb <= pc ? b : c));
                }
                break;
            default:
                return fail("unknown row filter");
            }
        }
        img.w = w, img.h = h;
        img.rgba.assign(static_cast<size_t>(w) * h * 4u, 0u);
        for (uint32_t y = 0; y < h; ++y)
        {
            const uint8_t *s = buf.data() + static_cast<size_t>(y) * (rb + 1u) + 1;
            uint8_t *o = img.rgba.data() + static_cast<size_t>(y) * w * 4u;
            for (uint32_t x = 0; x < w; ++x, o += 4)
            {
                const auto sample = [&](uint32_t c) -> uint32_t { // channel c of pixel x, full depth
                    if (depth == 16)
                        return static_cast<uint32_t>(s[(static_cast<size_t>(x) * channels + c) * 2] << 8 | s[(static_cast<size_t>(x) * channels + c) * 2 + 1]);
                    if (depth == 8)
                        return s[static_cast<size_t>(x) * channels + c];
                    const size_t bit = static_cast<size_t>(x) * depth; // channels == 1 below 8 bits
                    return (s[bit >> 3] >> (8u - depth - (bit & 7u))) & ((1u << depth) - 1u);
                };
                const auto to8 = [&](uint32_t v) -> uint8_t {
                    if (depth == 16)
                        return static_cast<uint8_t>(v >> 8);
                    if (depth == 8)
                        return static_cast<uint8_t>(v);
                    return static_cast<uint8_t>(v * 255u / ((1u << depth) - 1u)); // grey 1 / 2 / 4 bits scaled
                };
                switch (type)
                {
                case 0:
                {
                    const uint32_t g = sample(0);
                    o[0] = o[1] = o[2] = to8(g);
                    o[3] = trnsKey && g == trnsGrey ? 0u : 0x80u;
                    break;
                }
                case 2:
                {
                    const uint32_t r = sample(0), g = sample(1), b = sample(2);
                    o[0] = to8(r), o[1] = to8(g), o[2] = to8(b);
                    o[3] = trnsKey && r == trnsRgb[0] && g == trnsRgb[1] && b == trnsRgb[2] ? 0u : 0x80u;
                    break;
                }
                case 3:
                {
                    const uint32_t i = sample(0);
                    if (i >= paletteSize)
                        return fail("palette index out of range");
                    std::memcpy(o, palette[i], 4);
                    break;
                }
                case 4:
                    o[0] = o[1] = o[2] = to8(sample(0));
                    o[3] = to8(sample(1));
                    break;
                default:
                    o[0] = to8(sample(0)), o[1] = to8(sample(1)), o[2] = to8(sample(2)), o[3] = to8(sample(3));
                    break;
                }
            }
        }
        return true;
    }

    inline bool loadPng(const std::string &path, PngImage &img)
    {
        std::FILE *f = std::fopen(path.c_str(), "rb");
        if (!f)
            return img.error = "cannot open", false;
        std::vector<uint8_t> d;
        uint8_t chunk[65536];
        for (size_t n; (n = std::fread(chunk, 1, sizeof chunk, f)) > 0;)
        {
            if (d.size() + n > (static_cast<size_t>(1) << 30))
            {
                std::fclose(f);
                return img.error = "file too large", false;
            }
            d.insert(d.end(), chunk, chunk + n);
        }
        std::fclose(f);
        return decodePng(d.data(), d.size(), img);
    }
}
