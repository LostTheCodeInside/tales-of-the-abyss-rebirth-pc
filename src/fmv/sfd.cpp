#include "sfd.h"

#include <cstring>

namespace toa::fmv
{
    namespace
    {
        uint64_t timestamp(const uint8_t *p)
        {
            return (uint64_t(p[0] >> 1u & 7u) << 30u) | (uint64_t(p[1]) << 22u) | (uint64_t(p[2] >> 1u) << 15u) |
                   (uint64_t(p[3]) << 7u) | uint64_t(p[4] >> 1u);
        }

        // The PES header of an audio or video packet (MPEG-2 style, or MPEG-1 with stuffing, STD buffer size and
        // time stamps); false when it does not fit the packet.
        bool parsePesHeader(const uint8_t *body, size_t length, SfdPacket &packet)
        {
            size_t i = 0;
            if (length >= 3u && body[0] >> 6u == 2u)
            {
                const size_t headerLength = body[2];
                if (3u + headerLength > length)
                    return false;
                if ((body[1] & 0x80u) != 0u && headerLength >= 5u)
                {
                    packet.hasPts = true;
                    packet.pts = timestamp(body + 3);
                }
                i = 3u + headerLength;
            }
            else
            {
                while (i < length && i < 16u && body[i] == 0xFFu)
                    ++i;
                if (i < length && body[i] >> 6u == 1u)
                    i += 2u;
                if (i < length && (body[i] >> 4u == 2u || body[i] >> 4u == 3u))
                {
                    const size_t stamps = body[i] >> 4u == 2u ? 5u : 10u;
                    if (i + stamps > length)
                        return false;
                    packet.hasPts = true;
                    packet.pts = timestamp(body + i);
                    i += stamps;
                }
                else if (i < length && body[i] == 0x0Fu)
                {
                    ++i;
                }
                if (i > length)
                    return false;
            }
            packet.data = body + i;
            packet.size = length - i;
            return true;
        }
    }

    void SfdDemuxer::append(const uint8_t *data, size_t size)
    {
        if (m_pos > 0u)
        {
            m_buffer.erase(m_buffer.begin(), m_buffer.begin() + static_cast<std::ptrdiff_t>(m_pos));
            m_pos = 0u;
        }
        m_buffer.insert(m_buffer.end(), data, data + size);
    }

    SfdDemuxer::Result SfdDemuxer::next(SfdPacket &packet)
    {
        for (;;)
        {
            if (m_ended)
                return Result::End;
            const size_t available = m_buffer.size() - m_pos;
            const uint8_t *p = m_buffer.data() + m_pos;
            if (available < 4u)
                return Result::NeedData;
            if (p[0] != 0u || p[1] != 0u || p[2] != 1u)
            {
                // Resynchronise on the next start code; keep two bytes that could begin one.
                size_t i = 1u;
                while (i + 2u < available && !(p[i] == 0u && p[i + 1u] == 0u && p[i + 2u] == 1u))
                    ++i;
                m_pos += i;
                m_skipped += i;
                if (i + 2u >= available)
                    return Result::NeedData;
                continue;
            }
            const uint8_t stream = p[3];
            if (stream == 0xBAu) // pack header: MPEG-1 (12 bytes) or MPEG-2 (14 bytes and stuffing)
            {
                if (available < 14u)
                    return Result::NeedData;
                size_t length = 0u;
                if (p[4] >> 4u == 2u)
                    length = 12u;
                else if (p[4] >> 6u == 1u)
                    length = 14u + (p[13] & 7u);
                else
                    length = 4u; // not a pack header after all: resynchronise behind the start code
                if (available < length)
                    return Result::NeedData;
                m_pos += length;
                continue;
            }
            if (stream == 0xB9u)
            {
                m_pos += 4u;
                m_ended = true;
                return Result::End;
            }
            if (stream < 0xBBu) // not a packet start code at this level
            {
                m_pos += 4u;
                m_skipped += 4u;
                continue;
            }
            if (available < 6u)
                return Result::NeedData;
            const size_t length = size_t(p[4]) << 8u | p[5];
            if (available < 6u + length)
                return Result::NeedData;
            m_pos += 6u + length;
            if (stream != kVideoStream && stream != kAudioStream && stream != kHeaderStream)
                continue; // system header, padding, other streams
            packet = SfdPacket{};
            packet.stream = stream;
            if (stream == kHeaderStream)
            {
                packet.data = p + 6;
                packet.size = length;
                return Result::Packet;
            }
            if (parsePesHeader(p + 6, length, packet))
                return Result::Packet;
            m_skipped += 6u + length;
        }
    }

    uint32_t sofdecTotalFrames(const uint8_t *payload, size_t size)
    {
        if (size < 0xB2u || std::memcmp(payload + 0x0E, "SofdecStream", 12u) != 0)
            return 0u;
        const uint8_t *p = payload + 0xAE;
        return uint32_t(p[0]) | uint32_t(p[1]) << 8u | uint32_t(p[2]) << 16u | uint32_t(p[3]) << 24u;
    }
}
