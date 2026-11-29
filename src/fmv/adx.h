#pragma once
// CRI ADX decoder (the movies' audio stream, and Task 2's ADX streaming): encoding type 3, 4 bits, 18-byte frames of
// 32 samples per channel, the channels' frames interleaved. By default it gives the samples CRI's own decoder leaves
// in its EE rings; Formula::Ffmpeg gives FFmpeg's adpcm_adx instead, for comparisons with FFmpeg (docs/findings/010).
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace toa::fmv
{
    class AdxDecoder
    {
    public:
        enum class State
        {
            Header, // waiting for the rest of the header
            Data,
            End,   // end mark or the header's sample count reached
            Error, // not an ADX stream this decoder handles (error() says why)
        };

        // How a sample is computed: s0 = clamp(d * scale' + ((c1 * s1 + c2 * s2) >> 12)), d the 4-bit nibble.
        // Cri: scale' = the frame's scale + 1, the coefficients in single precision and truncated, as CRI's EE decoder
        // (its PCM rings bit for bit); Ffmpeg: scale' = the scale and the coefficients rounded, as FFmpeg's adpcm_adx.
        enum class Formula
        {
            Cri,
            Ffmpeg,
        };

        AdxDecoder() = default;
        explicit AdxDecoder(Formula formula) : m_formula(formula) {}

        // The prediction coefficients (1/4096) for a high-pass cut-off in Hz at a sample rate.
        static void coefficients(uint32_t cutoff, uint32_t rate, Formula formula, int &c1, int &c2);

        // Decodes what `data` completes and appends the samples as interleaved stereo (a mono stream is duplicated).
        State feed(const uint8_t *data, size_t size, std::vector<int16_t> &pcm);

        State state() const { return m_state; }
        uint32_t rate() const { return m_rate; }
        uint32_t channels() const { return m_channels; }
        uint64_t totalSamples() const { return m_totalSamples; } // per channel, from the header
        uint64_t decodedSamples() const { return m_decodedSamples; }
        int coefficient1() const { return m_c1; }
        int coefficient2() const { return m_c2; }
        Formula formula() const { return m_formula; }
        const std::string &error() const { return m_error; }

    private:
        bool parseHeader();
        void decodeFrames(const uint8_t *data, size_t frames, std::vector<int16_t> &pcm);

        Formula m_formula = Formula::Cri;
        State m_state = State::Header;
        std::vector<uint8_t> m_pending; // the header, or the bytes of an incomplete frame group
        size_t m_dataOffset = 0;        // where the frames start, from the start of the stream
        uint32_t m_rate = 0;
        uint32_t m_channels = 0;
        uint64_t m_totalSamples = 0;
        uint64_t m_decodedSamples = 0;
        int m_c1 = 0;
        int m_c2 = 0;
        int m_history[2][2] = {};
        std::string m_error;
    };
}
