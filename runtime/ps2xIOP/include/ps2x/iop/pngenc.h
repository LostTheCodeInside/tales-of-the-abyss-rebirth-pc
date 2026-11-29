#pragma once
// A small PNG encoder for the picture of a save (sf-thumb): 8-bit RGB in, a PNG with no text chunks out (no time, no
// software name, nothing but IHDR, IDAT, IEND). Rows use the Sub filter; the data is deflated with LZ77 (32 KB window, hash
// chains) and the fixed Huffman code, so a flat-shaded game frame of 320x224 comes out at a fraction of its 215 KB. No
// dependency; tested against PIL/zlib in toasave (toasave_test png).
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace ps2x::pngenc
{
    namespace detail
    {
        inline uint32_t crc32(const uint8_t *data, size_t size, uint32_t crc = 0u)
        {
            static const std::array<uint32_t, 256> table = []
            {
                std::array<uint32_t, 256> t{};
                for (uint32_t i = 0; i < 256u; ++i)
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

        inline uint32_t adler32(const uint8_t *data, size_t size)
        {
            uint32_t a = 1u, b = 0u;
            while (size > 0u)
            {
                const size_t n = std::min<size_t>(size, 5552u);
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

        class BitWriter
        {
        public:
            explicit BitWriter(std::vector<uint8_t> &out) : m_out(out) {}
            void bits(uint32_t value, int count) // LSB first
            {
                m_acc |= static_cast<uint64_t>(value) << m_n;
                m_n += count;
                while (m_n >= 8)
                {
                    m_out.push_back(static_cast<uint8_t>(m_acc & 0xFFu));
                    m_acc >>= 8;
                    m_n -= 8;
                }
            }
            void huffman(uint32_t code, int count) // a Huffman code: most significant bit first
            {
                uint32_t reversed = 0u;
                for (int i = 0; i < count; ++i)
                    reversed |= ((code >> i) & 1u) << (count - 1 - i);
                bits(reversed, count);
            }
            void flush()
            {
                if (m_n > 0)
                    m_out.push_back(static_cast<uint8_t>(m_acc & 0xFFu));
                m_acc = 0u;
                m_n = 0;
            }

        private:
            std::vector<uint8_t> &m_out;
            uint64_t m_acc = 0u;
            int m_n = 0;
        };

        inline void literal(BitWriter &w, uint32_t symbol) // the fixed literal/length code
        {
            if (symbol < 144u)
                w.huffman(0x30u + symbol, 8);
            else if (symbol < 256u)
                w.huffman(0x190u + (symbol - 144u), 9);
            else if (symbol < 280u)
                w.huffman(symbol - 256u, 7);
            else
                w.huffman(0xC0u + (symbol - 280u), 8);
        }

        inline void match(BitWriter &w, uint32_t length, uint32_t distance)
        {
            static const uint16_t lengthBase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
            static const uint8_t lengthExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
            static const uint16_t distBase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
            static const uint8_t distExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
            int l = 28;
            while (lengthBase[l] > length)
                --l;
            literal(w, 257u + static_cast<uint32_t>(l));
            if (lengthExtra[l])
                w.bits(length - lengthBase[l], lengthExtra[l]);
            int d = 29;
            while (distBase[d] > distance)
                --d;
            w.huffman(static_cast<uint32_t>(d), 5);
            if (distExtra[d])
                w.bits(distance - distBase[d], distExtra[d]);
        }

        // zlib stream: header, one fixed-Huffman deflate block with LZ77, Adler-32.
        inline std::vector<uint8_t> zlibFixed(const std::vector<uint8_t> &in)
        {
            std::vector<uint8_t> out;
            out.reserve(in.size() / 2u + 64u);
            out.push_back(0x78u);
            out.push_back(0x9Cu);
            BitWriter w(out);
            w.bits(1u, 1); // final block
            w.bits(1u, 2); // fixed Huffman
            constexpr int kHashBits = 15;
            constexpr uint32_t kWindow = 32768u;
            constexpr int kChain = 24;
            std::vector<int32_t> head(size_t{1} << kHashBits, -1);
            std::vector<int32_t> prev(in.size(), -1);
            const auto hash = [&](size_t i)
            {
                return ((uint32_t{in[i]} << 10) ^ (uint32_t{in[i + 1]} << 5) ^ uint32_t{in[i + 2]}) & ((1u << kHashBits) - 1u);
            };
            size_t i = 0;
            while (i < in.size())
            {
                uint32_t bestLen = 0u, bestDist = 0u;
                if (i + 3u <= in.size())
                {
                    const uint32_t h = hash(i);
                    int32_t at = head[h];
                    const uint32_t maxLen = static_cast<uint32_t>(std::min<size_t>(258u, in.size() - i));
                    for (int chain = 0; at >= 0 && chain < kChain; ++chain, at = prev[static_cast<size_t>(at)])
                    {
                        const uint32_t dist = static_cast<uint32_t>(i - static_cast<size_t>(at));
                        if (dist > kWindow)
                            break;
                        uint32_t len = 0u;
                        while (len < maxLen && in[static_cast<size_t>(at) + len] == in[i + len])
                            ++len;
                        if (len > bestLen)
                        {
                            bestLen = len;
                            bestDist = dist;
                            if (len == maxLen)
                                break;
                        }
                    }
                }
                const size_t step = bestLen >= 3u ? bestLen : 1u;
                if (bestLen >= 3u)
                    match(w, bestLen, bestDist);
                else
                    literal(w, in[i]);
                for (size_t k = 0; k < step; ++k, ++i)
                    if (i + 3u <= in.size())
                    {
                        const uint32_t h = hash(i);
                        prev[i] = head[h];
                        head[h] = static_cast<int32_t>(i);
                    }
            }
            literal(w, 256u); // end of block
            w.flush();
            const uint32_t adler = adler32(in.data(), in.size());
            for (int shift = 24; shift >= 0; shift -= 8)
                out.push_back(static_cast<uint8_t>(adler >> shift));
            return out;
        }

        inline void chunk(std::vector<uint8_t> &out, const char *type, const std::vector<uint8_t> &data)
        {
            const auto be32 = [&](uint32_t v)
            {
                for (int shift = 24; shift >= 0; shift -= 8)
                    out.push_back(static_cast<uint8_t>(v >> shift));
            };
            be32(static_cast<uint32_t>(data.size()));
            const size_t start = out.size();
            out.insert(out.end(), type, type + 4);
            out.insert(out.end(), data.begin(), data.end());
            be32(crc32(out.data() + start, out.size() - start));
        }
    } // namespace detail

    // rgb: width * height * 3 bytes. Returns the PNG file, or an empty vector for a bad size.
    inline std::vector<uint8_t> encodeRgb(const uint8_t *rgb, uint32_t width, uint32_t height)
    {
        if (!rgb || width == 0u || height == 0u || width > 4096u || height > 4096u)
            return {};
        const size_t stride = size_t{width} * 3u;
        std::vector<uint8_t> raw;
        raw.reserve((stride + 1u) * height);
        for (uint32_t y = 0; y < height; ++y)
        {
            raw.push_back(1u); // Sub
            const uint8_t *row = rgb + stride * y;
            for (size_t x = 0; x < stride; ++x)
                raw.push_back(static_cast<uint8_t>(row[x] - (x >= 3u ? row[x - 3u] : 0u)));
        }
        std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
        std::vector<uint8_t> ihdr;
        for (const uint32_t v : {width, height})
            for (int shift = 24; shift >= 0; shift -= 8)
                ihdr.push_back(static_cast<uint8_t>(v >> shift));
        ihdr.insert(ihdr.end(), {8u, 2u, 0u, 0u, 0u}); // 8 bit, RGB, deflate, no filter method change, no interlace
        detail::chunk(png, "IHDR", ihdr);
        detail::chunk(png, "IDAT", detail::zlibFixed(raw));
        detail::chunk(png, "IEND", {});
        return png;
    }
} // namespace ps2x::pngenc
