#include "bars.h"

#include "sfd.h"
#include "video.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <fstream>
#include <vector>

namespace toa::fmv
{
    namespace
    {
        // Measured over every picture of the 18 movies with bars on the USA and Japanese discs: the bars reach luma 39 and
        // a chroma distance of 31 (both next to the picture), the picture's own first and last row 45 to 168.
        constexpr int kBlackLuma = 48;
        constexpr int kBlackChroma = 48;
        constexpr uint32_t kLitPixels = 4u;   // that many brighter pixels in one row are something
        constexpr uint32_t kGrowRows = 8u;    // a picture up to this many rows taller than the disc's: cut there instead
        constexpr uint32_t kMaxKeyGap = 30u;  // pictures (1 s) between key pictures (the discs' files: 14); more: a short line of text could be missed
        constexpr size_t kReadChunk = 1u << 20;

        bool lit(const VideoPicture &p, uint32_t row)
        {
            const uint8_t *y = p.y + size_t(row) * p.yStride;
            uint32_t bright = 0;
            for (uint32_t x = 0; x < p.width; ++x)
                bright += y[x] > kBlackLuma;
            const uint8_t *cb = p.cb + size_t(row / 2u) * p.chromaStride, *cr = p.cr + size_t(row / 2u) * p.chromaStride;
            uint32_t coloured = 0;
            for (uint32_t x = 0; x < p.width / 2u; ++x)
                coloured += (std::abs(cb[x] - 128) > kBlackChroma) | (std::abs(cr[x] - 128) > kBlackChroma);
            return bright >= kLitPixels || coloured * 2u >= kLitPixels;
        }

        // The key pictures of an MPEG video stream: its headers and I pictures, whole units between start codes.
        class KeyPictures
        {
        public:
            uint32_t longestGap = 0; // pictures in a row that are not key pictures

            void append(const uint8_t *data, size_t size) { m_buffer.insert(m_buffer.end(), data, data + size); }

            // Hands every complete unit that is kept to `sink(data, size)`; false when the sink stopped.
            template <typename Sink>
            bool take(bool end, const Sink &sink)
            {
                size_t used = 0, start = find(0);
                if (start == kNone)
                    used = m_buffer.size() - std::min<size_t>(m_buffer.size(), 3u); // a start code may be split at the end
                while (start != kNone)
                {
                    size_t next = find(std::max(start + 4u, m_scanned));
                    if (next == kNone && !end)
                    {
                        used = start;
                        m_scanned = std::max(start + 4u, m_buffer.size() - 3u);
                        break;
                    }
                    if (next == kNone)
                        next = m_buffer.size();
                    if (!unit(&m_buffer[start], next - start, sink))
                        return false;
                    m_scanned = 0;
                    used = next;
                    start = next < m_buffer.size() ? next : kNone;
                }
                m_buffer.erase(m_buffer.begin(), m_buffer.begin() + static_cast<std::ptrdiff_t>(used));
                m_scanned -= std::min(m_scanned, used);
                return true;
            }

        private:
            static constexpr size_t kNone = ~size_t(0);

            size_t find(size_t from) const // 00 00 01 xx
            {
                const uint8_t *const base = m_buffer.data();
                const size_t size = m_buffer.size();
                for (size_t i = from + 2u; i + 1u < size;)
                {
                    const void *one = std::memchr(base + i, 1, size - 1u - i);
                    if (!one)
                        break;
                    i = static_cast<size_t>(static_cast<const uint8_t *>(one) - base);
                    if (base[i - 1u] == 0u && base[i - 2u] == 0u)
                        return i - 2u;
                    ++i;
                }
                return kNone;
            }

            template <typename Sink>
            bool unit(const uint8_t *data, size_t size, const Sink &sink)
            {
                const uint8_t code = data[3];
                if (code == 0x00u) // picture: 10 bits of temporal reference, 3 of type
                {
                    m_key = size > 5u && ((data[5] >> 3u) & 7u) == 1u;
                    m_gap = m_key ? 0u : m_gap + 1u;
                    longestGap = std::max(longestGap, m_gap);
                }
                else if (code >= 0xB3u && code != 0xB5u) // sequence, group, end
                {
                    m_key = true;
                }
                return !m_key || sink(data, size);
            }

            std::vector<uint8_t> m_buffer;
            size_t m_scanned = 0; // the first unit has no end before this byte
            uint32_t m_gap = 0;
            bool m_key = false;
        };
    }

    BarScan::BarScan(std::filesystem::path image, const DiscFile &file, uint32_t width, uint32_t height, uint32_t first, uint32_t last)
    {
        m_result.first = first;
        m_result.last = last;
        m_thread = std::thread([this, image = std::move(image), file, width, height]
                               {
                                   const auto started = std::chrono::steady_clock::now();
                                   try
                                   {
                                       run(image, file, width, height);
                                   }
                                   catch (const std::exception &e)
                                   {
                                       m_result.why = std::string("not looked through: ") + e.what(); // never empty
                                   }
                                   m_result.black = m_result.why.empty();
                                   m_result.ms = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                                           std::chrono::steady_clock::now() - started)
                                                                           .count());
                                   m_done.store(true, std::memory_order_release); });
    }

    BarScan::~BarScan()
    {
        m_stop = true;
        if (m_thread.joinable())
            m_thread.join();
    }

    void BarScan::run(const std::filesystem::path &image, const DiscFile &file, uint32_t width, uint32_t height)
    {
        const uint32_t tableFirst = m_result.first, tableLast = m_result.last;
        std::ifstream in(image, std::ios::binary);
        in.seekg(static_cast<std::streamoff>(file.offset));
        SfdDemuxer demux;
        KeyPictures keys;
        VideoDecoder decoder;
        std::string &why = m_result.why;
        bool sameSize = true;
        uint32_t foreign = height; // a row in the bars that is not black
        // Runs inside libmpeg2's parse loop (C code): nothing may throw out of it.
        const VideoDecoder::PictureSink look = [&](const VideoPicture &p) noexcept -> bool
        {
            sameSize = p.width == width && p.height == height;
            if (!sameSize)
                return false;
            ++m_result.pictures;
            for (uint32_t row = 0; row < height; ++row)
            {
                if (row == m_result.first) // the picture itself is not looked at
                    row = m_result.last + 1u;
                if (row >= height)
                    break;
                if (!lit(p, row))
                    continue;
                if (row + kGrowRows < tableFirst || row > tableLast + kGrowRows)
                {
                    foreign = row;
                    return false;
                }
                if (row < m_result.first)
                    m_result.first = row;
                else
                    m_result.last = row;
                row = m_result.last; // on with the rows below the picture
            }
            return !m_stop;
        };
        const auto decode = [&](const uint8_t *data, size_t size) { return decoder.feed(data, size, look); };
        std::vector<uint8_t> chunk(kReadChunk);
        bool more = true;
        for (uint64_t left = file.size; more && left != 0u && !m_stop;)
        {
            const size_t size = static_cast<size_t>(std::min<uint64_t>(kReadChunk, left));
            if (!in.read(reinterpret_cast<char *>(chunk.data()), static_cast<std::streamsize>(size)))
            {
                why = "the file cannot be read";
                return;
            }
            left -= size;
            demux.append(chunk.data(), size);
            SfdPacket packet;
            for (;;)
            {
                const SfdDemuxer::Result result = demux.next(packet);
                if (result == SfdDemuxer::Result::End)
                    more = false;
                if (result != SfdDemuxer::Result::Packet)
                    break;
                if (packet.stream == kVideoStream)
                    keys.append(packet.data, packet.size);
            }
            if (!keys.take(false, decode))
                break;
        }
        if (sameSize && foreign == height && !m_stop && keys.take(true, decode))
            decoder.finish(look);
        if (m_stop)
            why = "stopped";
        else if (!sameSize)
            why = "another picture size";
        else if (foreign != height)
            why = "row " + std::to_string(foreign) + " is not black in key picture " + std::to_string(m_result.pictures);
        else if (!decoder.error().empty())
            why = decoder.error();
        else if (m_result.pictures == 0u)
            why = "no key pictures";
        else if (keys.longestGap > kMaxKeyGap)
            why = "too few key pictures";
        else if (decoder.invalidPictures() != 0u)
            why = "damaged pictures";
    }
}
