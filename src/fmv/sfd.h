#pragma once
// Demultiplexer of the Sofdec movies (.SFD): MPEG-1 program streams of 2,048-byte packs carrying the video in stream
// 0xE0, CRI ADX audio in stream 0xC0 and the Sofdec header in private stream 2 (docs/findings/010).
#include <cstddef>
#include <cstdint>
#include <vector>

namespace toa::fmv
{
    struct SfdPacket
    {
        uint8_t stream = 0; // kVideoStream, kAudioStream or kHeaderStream
        bool hasPts = false;
        uint64_t pts = 0; // 90 kHz
        const uint8_t *data = nullptr;
        size_t size = 0;
    };

    constexpr uint8_t kVideoStream = 0xE0u;
    constexpr uint8_t kAudioStream = 0xC0u;
    constexpr uint8_t kHeaderStream = 0xBFu; // private stream 2

    class SfdDemuxer
    {
    public:
        enum class Result
        {
            Packet,   // `packet` holds the next packet of one of the three streams
            NeedData, // append more of the file
            End,      // program end code
        };

        // Appends the next bytes of the file. Invalidates the data of the packets returned so far.
        void append(const uint8_t *data, size_t size);
        // The next packet of the video, audio or header stream; pack headers, the system header, padding and other
        // streams are skipped, and so are bytes between packets that do not start with a start code.
        Result next(SfdPacket &packet);
        uint64_t skippedBytes() const { return m_skipped; }

    private:
        std::vector<uint8_t> m_buffer;
        size_t m_pos = 0;
        uint64_t m_skipped = 0;
        bool m_ended = false;
    };

    // The number of video frames the Sofdec header gives (a 32-bit little-endian count at 0xAE of the private stream 2
    // payload that starts with "SofdecStream" at 0x0E; checked on AS_001, S_101 and FE_000), 0 when it has none.
    uint32_t sofdecTotalFrames(const uint8_t *payload, size_t size);
}
