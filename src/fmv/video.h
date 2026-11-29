#pragma once
// The movies' MPEG-1 and MPEG-2 video through libmpeg2 0.5.1, and the colour conversion into the frame layout the
// game uploads (docs/findings/010).
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

struct mpeg2dec_s;

namespace toa::fmv
{
    // A decoded picture in display order: Y'CbCr 4:2:0 planes owned by the decoder, valid during the callback.
    struct VideoPicture
    {
        const uint8_t *y = nullptr;
        const uint8_t *cb = nullptr;
        const uint8_t *cr = nullptr;
        uint32_t yStride = 0;
        uint32_t chromaStride = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t fields = 2; // how long it is shown, in fields (3 with repeat_first_field)
        char type = '?';     // I, P, B or D
    };

    class VideoDecoder
    {
    public:
        // Called for each picture; returning false stops the decoding (feed and finish then return false).
        using PictureSink = std::function<bool(const VideoPicture &)>;

        VideoDecoder();
        ~VideoDecoder();
        VideoDecoder(const VideoDecoder &) = delete;
        VideoDecoder &operator=(const VideoDecoder &) = delete;

        // Decodes the next bytes of the elementary stream (any split). False after an error the movie cannot recover
        // from (error() says which) or when the sink stopped.
        bool feed(const uint8_t *data, size_t size, const PictureSink &sink);
        // The end of the stream: outputs the last picture.
        bool finish(const PictureSink &sink);

        double framePeriod() const { return m_framePeriod; } // seconds per frame, 0 before the sequence header
        uint32_t width() const { return m_width; }
        uint32_t height() const { return m_height; }
        bool mpeg2() const { return m_mpeg2; }
        uint32_t invalidPictures() const { return m_invalid; }
        const std::string &error() const { return m_error; }

    private:
        bool parse(const PictureSink &sink);

        mpeg2dec_s *m_decoder = nullptr;
        double m_framePeriod = 0.0;
        uint32_t m_width = 0;
        uint32_t m_height = 0;
        bool m_mpeg2 = false;
        uint32_t m_invalid = 0;
        std::string m_error;
    };

    // The IPU's colour space conversion with TH0 = TH1 = 0, as the movies set it (runtime/ps2xRuntime/src/lib/ipu
    // ps2_ipu.c, csc_pixel: nearest chroma, alpha 0x80), into the game's frame layout: R, G, B, 0x80 bytes per pixel,
    // in strips of 16 pixels by `height` rows stored one after the other, the order of the 32 GIF image transfers of
    // 0x002ADBC0. `out` holds width * height * 4 bytes; the width is a multiple of 16.
    void convertPicture(const VideoPicture &picture, uint8_t *out);
}
