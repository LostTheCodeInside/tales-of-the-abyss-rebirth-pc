#pragma once
// A PNG writer with no compressor (stored deflate blocks), for the native renderer's screenshots (n3 S5a,
// PS2X_SCREENSHOT_DIR). RGBA8 bytes in, an 8-bit RGB PNG out (the alpha byte is the GS's, not a coverage value). The
// file is written next to its name and renamed onto it, so a reader never sees half a picture.

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

namespace toa::render::png
{
    inline uint32_t crc32(const uint8_t *data, size_t size, uint32_t crc = 0)
    {
        static const auto table = []
        {
            std::vector<uint32_t> t(256);
            for (uint32_t i = 0; i < 256; ++i)
            {
                uint32_t c = i;
                for (int k = 0; k < 8; ++k)
                    c = (c & 1u) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
                t[i] = c;
            }
            return t;
        }();
        crc = ~crc;
        for (size_t i = 0; i < size; ++i)
            crc = table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
        return ~crc;
    }

    // Adler-32 with the modulo once per 5552 bytes (the most that cannot overflow 32 bits).
    inline uint32_t adler32(const uint8_t *data, size_t size)
    {
        uint32_t a = 1, b = 0;
        while (size > 0)
        {
            const size_t n = size < 5552 ? size : 5552;
            for (size_t i = 0; i < n; ++i)
            {
                a += data[i];
                b += a;
            }
            a %= 65521u;
            b %= 65521u;
            data += n;
            size -= n;
        }
        return (b << 16) | a;
    }

    // `rgba`: width * height * 4 bytes, rows top first. False when the size is wrong or the file cannot be written;
    // `error` then says why.
    inline bool writeRgba(const std::string &path, const uint8_t *rgba, size_t bytes, uint32_t width, uint32_t height,
                          std::string &error)
    {
        if (width == 0u || height == 0u || width > 16384u || height > 16384u ||
            bytes != static_cast<size_t>(width) * height * 4u)
        {
            error = "bad picture size";
            return false;
        }
        const size_t rowBytes = static_cast<size_t>(width) * 3u + 1u;
        std::vector<uint8_t> raw(rowBytes * height);
        for (uint32_t y = 0; y < height; ++y)
        {
            uint8_t *out = &raw[rowBytes * y];
            const uint8_t *in = rgba + static_cast<size_t>(y) * width * 4u;
            *out++ = 0; // filter: none
            for (uint32_t x = 0; x < width; ++x, in += 4)
            {
                *out++ = in[0];
                *out++ = in[1];
                *out++ = in[2];
            }
        }
        // IDAT: zlib header, stored blocks of at most 65535 bytes, Adler-32. "IDAT" leads so its CRC covers the type.
        std::vector<uint8_t> idat = {'I', 'D', 'A', 'T', 0x78, 0x01};
        idat.reserve(idat.size() + raw.size() + (raw.size() / 65535u + 1u) * 5u + 4u);
        for (size_t off = 0;;)
        {
            const size_t n = raw.size() - off < 65535u ? raw.size() - off : 65535u;
            const bool last = off + n >= raw.size();
            idat.push_back(last ? 1u : 0u);
            idat.push_back(static_cast<uint8_t>(n & 0xFFu));
            idat.push_back(static_cast<uint8_t>((n >> 8) & 0xFFu));
            idat.push_back(static_cast<uint8_t>(~n & 0xFFu));
            idat.push_back(static_cast<uint8_t>((~n >> 8) & 0xFFu));
            idat.insert(idat.end(), raw.begin() + static_cast<std::ptrdiff_t>(off),
                        raw.begin() + static_cast<std::ptrdiff_t>(off + n));
            off += n;
            if (last)
                break;
        }
        const uint32_t adler = adler32(raw.data(), raw.size());
        for (int s = 24; s >= 0; s -= 8)
            idat.push_back(static_cast<uint8_t>(adler >> s));

        const std::string temp = path + ".tmp";
        std::FILE *f = std::fopen(temp.c_str(), "wb");
        if (!f)
        {
            error = "cannot write " + temp;
            return false;
        }
        bool ok = true;
        const auto put = [&](const void *data, size_t size)
        { ok = ok && std::fwrite(data, 1, size, f) == size; };
        const auto be = [&](uint32_t v)
        {
            const uint8_t b[4] = {static_cast<uint8_t>(v >> 24), static_cast<uint8_t>(v >> 16),
                                  static_cast<uint8_t>(v >> 8), static_cast<uint8_t>(v)};
            put(b, 4);
        };
        // `typed`: the chunk type followed by its data.
        const auto chunk = [&](const uint8_t *typed, size_t size)
        {
            be(static_cast<uint32_t>(size - 4u));
            put(typed, size);
            be(crc32(typed, size));
        };
        static const uint8_t signature[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
        put(signature, 8);
        const uint8_t ihdr[17] = {'I', 'H', 'D', 'R',
                                  static_cast<uint8_t>(width >> 24), static_cast<uint8_t>(width >> 16),
                                  static_cast<uint8_t>(width >> 8), static_cast<uint8_t>(width),
                                  static_cast<uint8_t>(height >> 24), static_cast<uint8_t>(height >> 16),
                                  static_cast<uint8_t>(height >> 8), static_cast<uint8_t>(height),
                                  8, 2, 0, 0, 0}; // 8 bits, RGB, deflate, no filter set, no interlace
        chunk(ihdr, sizeof(ihdr));
        chunk(idat.data(), idat.size());
        static const uint8_t iend[4] = {'I', 'E', 'N', 'D'};
        chunk(iend, sizeof(iend));
        ok = (std::fclose(f) == 0) && ok;
        std::error_code ec;
        if (ok)
            std::filesystem::rename(temp, path, ec);
        if (!ok || ec)
        {
            error = !ok ? "write failed: " + temp : "cannot rename onto " + path + " (" + ec.message() + ")";
            std::filesystem::remove(temp, ec);
            return false;
        }
        return true;
    }
} // namespace toa::render::png
