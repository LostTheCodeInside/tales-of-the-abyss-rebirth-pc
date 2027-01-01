// The game's LZSS: packed files on the disc (.SLZ and others) and the copies of them the game keeps in memory. Header only.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace toa::lzss
{
    inline constexpr uint32_t kMaxUnpacked = 96u << 20; // the largest size a header may give

    inline uint32_t le32(const uint8_t *p)
    {
        return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
               (static_cast<uint32_t>(p[3]) << 24);
    }

    // The 4 KB window both decoders start from: 256 runs of (i, 0) x 4, then 256 runs of i, 255, i, 255, i, 255, i,
    // the rest zero.
    inline const std::array<uint8_t, 4096> &window()
    {
        static const std::array<uint8_t, 4096> bytes = []
        {
            std::array<uint8_t, 4096> w{};
            size_t p = 0;
            for (uint32_t i = 0; i < 256u; ++i, p += 8)
                for (uint32_t k = 0; k < 8u; ++k)
                    w[p + k] = (k & 1u) ? 0u : static_cast<uint8_t>(i);
            for (uint32_t i = 0; i < 256u; ++i, p += 7)
                for (uint32_t k = 0; k < 7u; ++k)
                    w[p + k] = (k & 1u) ? 0xFFu : static_cast<uint8_t>(i);
            return w;
        }();
        return bytes;
    }

    // sub_00335560 (type 1, window position 0xFEE) / sub_003351E0 (type 3, 0xFEF, plus runs): a flag byte, LSB first
    // (1 = literal); a pair b0 b1 copies (b1 & 15) + 3 bytes of the window from b0 | (b1 & 0xF0) << 4. Type 3 with
    // b1 & 15 = 15 is a run: v = b0 | (b1 & 0xF0) << 4; v < 0x100: v + 19 times the next byte, else (v >> 8) + 3
    // times v & 0xFF. The 8 items of a flag byte are decoded whole (the output may run past `size`): true when it
    // ends at exactly `size` bytes.
    inline bool decode(const uint8_t *src, size_t n, size_t start, size_t end, uint32_t size, uint8_t kind, std::vector<uint8_t> &out)
    {
        std::array<uint8_t, 4096> win = window();
        uint32_t wp = kind == 1u ? 4078u : 4079u;
        out.clear();
        out.reserve(size);
        const auto put = [&](uint8_t c)
        {
            out.push_back(c);
            win[wp] = c;
            wp = (wp + 1u) & 4095u;
        };
        size_t i = start;
        while (i < end && out.size() < size)
        {
            if (i >= n) // the header's length reaches past the data
                return false;
            uint32_t flags = src[i++];
            for (int item = 0; item < 8; ++item, flags >>= 1)
            {
                if (i >= end)
                    break;
                if (flags & 1u)
                {
                    if (i >= n)
                        return false;
                    put(src[i++]);
                    continue;
                }
                if (i + 1u >= end)
                {
                    i = end;
                    break;
                }
                if (i + 1u >= n)
                    return false;
                const uint32_t b0 = src[i], b1 = src[i + 1u];
                i += 2;
                const uint32_t off = b0 | ((b1 & 0xF0u) << 4);
                if (kind == 3u && (b1 & 15u) == 15u)
                {
                    uint8_t c = 0;
                    uint32_t run;
                    if (off < 0x100u)
                    {
                        if (i < end)
                        {
                            if (i >= n)
                                return false;
                            c = src[i];
                        }
                        run = off + 19u;
                        ++i;
                    }
                    else
                    {
                        c = static_cast<uint8_t>(off & 0xFFu);
                        run = (off >> 8) + 3u;
                    }
                    for (uint32_t k = 0; k < run; ++k)
                        put(c);
                    continue;
                }
                for (uint32_t k = 0; k < (b1 & 15u) + 3u; ++k)
                    put(win[(off + k) & 4095u]);
            }
        }
        return out.size() == size;
    }

    // A packed blob's header at `at`: u8 type (1 or 3), u32 packed size, u32 unpacked size, with the sizes in the
    // ranges the game's files use.
    inline bool header(const uint8_t *p, size_t n, size_t at, uint32_t &comp, uint32_t &size)
    {
        if (n < 9u || at > n - 9u)
            return false;
        const uint8_t kind = p[at];
        if (kind != 1u && kind != 3u)
            return false;
        comp = le32(p + at + 1);
        size = le32(p + at + 5);
        return comp >= 16u && comp <= n - at && size >= comp / 2u && static_cast<uint64_t>(size) <= 64ull * comp &&
               size <= kMaxUnpacked;
    }

    inline bool unpack(const uint8_t *p, size_t n, size_t at, std::vector<uint8_t> &out)
    {
        uint32_t comp = 0, size = 0;
        if (!header(p, n, at, comp, size))
            return false;
        return decode(p, n, at + 9u, at + 9u + comp, size, p[at], out);
    }
}
