#include "video.h"

#include <algorithm>
#include <array>
#include <inttypes.h>

extern "C"
{
#include "mpeg2.h"
}

namespace toa::fmv
{
    namespace
    {
        // csc_pixel's products of one component each, so a pixel costs table reads, adds and clamps.
        struct CscTables
        {
            std::array<int16_t, 256> y{};  // (0x095 * (Y - 16)) >> 6
            std::array<int16_t, 256> rCr{}; // (0x0CC * (Cr - 128)) >> 6
            std::array<int16_t, 256> gCr{}; // (0x068 * (Cr - 128)) >> 6
            std::array<int16_t, 256> gCb{}; // (0x032 * (Cb - 128)) >> 6
            std::array<int16_t, 256> bCb{}; // (0x102 * (Cb - 128)) >> 6

            CscTables()
            {
                for (int v = 0; v < 256; ++v)
                {
                    y[v] = static_cast<int16_t>((0x095 * (v - 16)) >> 6);
                    rCr[v] = static_cast<int16_t>((0x0CC * (v - 128)) >> 6);
                    gCr[v] = static_cast<int16_t>((0x068 * (v - 128)) >> 6);
                    gCb[v] = static_cast<int16_t>((0x032 * (v - 128)) >> 6);
                    bCb[v] = static_cast<int16_t>((0x102 * (v - 128)) >> 6);
                }
            }
        };

        const CscTables &cscTables()
        {
            static const CscTables tables;
            return tables;
        }

        uint8_t clampByte(int v) { return static_cast<uint8_t>(std::clamp(v, 0, 255)); }

        char pictureType(uint32_t flags)
        {
            switch (flags & PIC_MASK_CODING_TYPE)
            {
            case PIC_FLAG_CODING_TYPE_I:
                return 'I';
            case PIC_FLAG_CODING_TYPE_P:
                return 'P';
            case PIC_FLAG_CODING_TYPE_B:
                return 'B';
            case PIC_FLAG_CODING_TYPE_D:
                return 'D';
            default:
                return '?';
            }
        }
    }

    VideoDecoder::VideoDecoder() : m_decoder(mpeg2_init())
    {
        if (!m_decoder)
            m_error = "libmpeg2 could not be initialised";
    }

    VideoDecoder::~VideoDecoder()
    {
        if (m_decoder)
            mpeg2_close(m_decoder);
    }

    bool VideoDecoder::parse(const PictureSink &sink)
    {
        const mpeg2_info_t *info = mpeg2_info(m_decoder);
        for (;;)
        {
            switch (mpeg2_parse(m_decoder))
            {
            case STATE_BUFFER:
                return true;
            case STATE_SEQUENCE:
            case STATE_SEQUENCE_MODIFIED:
            {
                const mpeg2_sequence_t *sequence = info->sequence;
                const uint32_t width = sequence->picture_width;
                const uint32_t height = sequence->picture_height;
                if (sequence->chroma_width * 2u != sequence->width || sequence->chroma_height * 2u != sequence->height)
                {
                    m_error = "not 4:2:0";
                    return false;
                }
                if (width == 0u || height == 0u || width % 16u != 0u || width > 1024u || height > 1024u)
                {
                    m_error = "unsupported picture size " + std::to_string(width) + "x" + std::to_string(height);
                    return false;
                }
                if (m_width != 0u && (width != m_width || height != m_height))
                {
                    m_error = "the picture size changes";
                    return false;
                }
                m_width = width;
                m_height = height;
                m_mpeg2 = (sequence->flags & SEQ_FLAG_MPEG2) != 0u;
                m_framePeriod = sequence->frame_period / 27000000.0; // 27 MHz units
                break;
            }
            case STATE_SLICE:
            case STATE_END:
            case STATE_INVALID_END:
                if (info->display_fbuf && info->display_picture && m_width != 0u)
                {
                    VideoPicture picture;
                    picture.y = info->display_fbuf->buf[0];
                    picture.cb = info->display_fbuf->buf[1];
                    picture.cr = info->display_fbuf->buf[2];
                    picture.yStride = info->sequence->width; // libmpeg2's own frame buffers: the coded width
                    picture.chromaStride = info->sequence->chroma_width;
                    picture.width = m_width;
                    picture.height = m_height;
                    picture.fields = info->display_picture->nb_fields;
                    if (info->display_picture_2nd) // field pictures: the second field's share
                        picture.fields += info->display_picture_2nd->nb_fields;
                    picture.type = pictureType(info->display_picture->flags);
                    if (!sink(picture))
                        return false;
                }
                break;
            case STATE_INVALID:
                ++m_invalid; // libmpeg2 skips to the next picture
                break;
            default:
                break;
            }
        }
    }

    bool VideoDecoder::feed(const uint8_t *data, size_t size, const PictureSink &sink)
    {
        if (!m_decoder || !m_error.empty())
            return false;
        // libmpeg2 reads the buffer until it asks for the next one (STATE_BUFFER) and never writes it.
        uint8_t *start = const_cast<uint8_t *>(data);
        mpeg2_buffer(m_decoder, start, start + size);
        return parse(sink);
    }

    bool VideoDecoder::finish(const PictureSink &sink)
    {
        static const uint8_t kSequenceEnd[4] = {0x00u, 0x00u, 0x01u, 0xB7u};
        return feed(kSequenceEnd, sizeof(kSequenceEnd), sink);
    }

    void convertPicture(const VideoPicture &picture, uint8_t *out)
    {
        const CscTables &t = cscTables();
        const uint32_t strips = picture.width / 16u;
        for (uint32_t row = 0; row < picture.height; ++row)
        {
            const uint8_t *y = picture.y + size_t(row) * picture.yStride;
            const uint8_t *cb = picture.cb + size_t(row / 2u) * picture.chromaStride;
            const uint8_t *cr = picture.cr + size_t(row / 2u) * picture.chromaStride;
            for (uint32_t strip = 0; strip < strips; ++strip)
            {
                uint8_t *o = out + (size_t(strip) * picture.height + row) * 64u;
                const uint32_t x0 = strip * 16u;
                for (uint32_t i = 0; i < 16u; ++i)
                {
                    const int y3 = t.y[y[x0 + i]];
                    const uint32_t c = (x0 + i) / 2u;
                    o[i * 4u + 0u] = clampByte((y3 + t.rCr[cr[c]] + 1) >> 1);
                    o[i * 4u + 1u] = clampByte((y3 - t.gCb[cb[c]] - t.gCr[cr[c]] + 1) >> 1);
                    o[i * 4u + 2u] = clampByte((y3 + t.bCb[cb[c]] + 1) >> 1);
                    o[i * 4u + 3u] = 0x80u;
                }
            }
        }
    }
}
