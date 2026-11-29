#include "adx.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <numbers>

namespace toa::fmv
{
    namespace
    {
        constexpr size_t kFrameBytes = 18u;
        constexpr uint32_t kFrameSamples = 32u;

        uint32_t be16(const uint8_t *p) { return uint32_t(p[0]) << 8u | p[1]; }
        uint32_t be32(const uint8_t *p) { return be16(p) << 16u | be16(p + 2); }
    }

    void AdxDecoder::coefficients(uint32_t cutoff, uint32_t rate, Formula formula, int &c1, int &c2)
    {
        // The second-order prediction filter from the high-pass cut-off (500 Hz at 48 kHz: 7400.34 and -3342.59).
        if (formula == Formula::Ffmpeg)
        {
            // In double, rounded: lrintf in FFmpeg; nearbyint rounds half to even the same way (7400, -3343).
            const double a = std::numbers::sqrt2 - std::cos(2.0 * std::numbers::pi * cutoff / rate);
            const double b = std::numbers::sqrt2 - 1.0;
            const double c = (a - std::sqrt((a + b) * (a - b))) / b;
            c1 = static_cast<int>(std::nearbyint(c * 2.0 * 4096.0));
            c2 = static_cast<int>(std::nearbyint(-(c * c) * 4096.0));
            return;
        }
        // CRI's (ADXF/PS2EE 7.30, SLUS 0x1DA118): single precision in this order, 2 pi as 0x40C90FDA, truncated toward
        // zero by cvt.w.s (7400, -3342). The disc's streams (500 Hz at 22,050, 24,000 and 48,000 Hz) give the same
        // values in double and with the EE's rounding toward zero; other inputs can differ in the last unit.
        constexpr float kTwoPi = 6.283185f;
        static_assert(std::bit_cast<uint32_t>(kTwoPi) == 0x40C90FDAu);
        const float s2 = std::sqrt(2.0f);
        const float a = s2 - std::cos(static_cast<float>(cutoff) * kTwoPi / static_cast<float>(rate));
        const float b = s2 - 1.0f;
        const float c = (a - std::sqrt((a + b) * (a - b))) / b;
        c1 = static_cast<int>((c + c) * 4096.0f);
        c2 = static_cast<int>(-c * c * 4096.0f);
    }

    bool AdxDecoder::parseHeader()
    {
        const uint8_t *h = m_pending.data();
        if (m_pending.size() < 4u)
            return false;
        if (h[0] != 0x80u || h[1] != 0x00u)
        {
            m_state = State::Error;
            m_error = "no ADX header";
            return false;
        }
        m_dataOffset = be16(h + 2) + 4u;
        if (m_dataOffset < 24u)
        {
            m_state = State::Error;
            m_error = "ADX header too short";
            return false;
        }
        if (m_pending.size() < m_dataOffset)
            return false;
        const uint32_t encoding = h[4], frameBytes = h[5], bits = h[6], channels = h[7], flags = h[19];
        m_rate = be32(h + 8);
        m_totalSamples = be32(h + 12);
        const uint32_t cutoff = be16(h + 16);
        if (encoding != 3u || frameBytes != kFrameBytes || bits != 4u || channels < 1u || channels > 2u ||
            m_rate < 8000u || m_rate > 96000u || flags != 0u)
        {
            m_state = State::Error;
            m_error = "unsupported ADX stream (type " + std::to_string(encoding) + ", " + std::to_string(channels) +
                      " channels, " + std::to_string(m_rate) + " Hz, flags " + std::to_string(flags) + ")";
            return false;
        }
        m_channels = channels;
        coefficients(cutoff, m_rate, m_formula, m_c1, m_c2);
        m_pending.erase(m_pending.begin(), m_pending.begin() + static_cast<std::ptrdiff_t>(m_dataOffset));
        m_state = State::Data;
        return true;
    }

    void AdxDecoder::decodeFrames(const uint8_t *data, size_t groups, std::vector<int16_t> &pcm)
    {
        int16_t samples[2][kFrameSamples];
        for (size_t g = 0; g < groups && m_state == State::Data; ++g)
        {
            for (uint32_t ch = 0; ch < m_channels; ++ch)
            {
                const uint8_t *frame = data + (g * m_channels + ch) * kFrameBytes;
                const int raw = static_cast<int>(be16(frame));
                if ((raw & 0x8000) != 0) // end mark
                {
                    m_state = State::End;
                    return;
                }
                const int scale = m_formula == Formula::Cri ? raw + 1 : raw;
                int s1 = m_history[ch][0], s2 = m_history[ch][1];
                for (uint32_t i = 0; i < kFrameSamples; ++i)
                {
                    const uint8_t byte = frame[2u + i / 2u];
                    int d = (i & 1u) == 0u ? byte >> 4u : byte & 15u;
                    if ((d & 8) != 0)
                        d -= 16;
                    const int s0 = std::clamp(d * scale + ((m_c1 * s1 + m_c2 * s2) >> 12), -32768, 32767);
                    s2 = s1;
                    s1 = s0;
                    samples[ch][i] = static_cast<int16_t>(s0);
                }
                m_history[ch][0] = s1;
                m_history[ch][1] = s2;
            }
            // A header without a sample count leaves the end to the end mark.
            const uint64_t left = m_totalSamples != 0u ? m_totalSamples - m_decodedSamples : kFrameSamples;
            const uint32_t count = static_cast<uint32_t>(std::min<uint64_t>(kFrameSamples, left));
            for (uint32_t i = 0; i < count; ++i)
            {
                pcm.push_back(samples[0][i]);
                pcm.push_back(samples[m_channels - 1u][i]);
            }
            m_decodedSamples += count;
            if (m_totalSamples != 0u && m_decodedSamples >= m_totalSamples)
                m_state = State::End;
        }
    }

    AdxDecoder::State AdxDecoder::feed(const uint8_t *data, size_t size, std::vector<int16_t> &pcm)
    {
        if (m_state == State::End || m_state == State::Error)
            return m_state;
        m_pending.insert(m_pending.end(), data, data + size);
        if (m_state == State::Header && !parseHeader())
            return m_state;
        const size_t groupBytes = kFrameBytes * m_channels;
        const size_t groups = m_pending.size() / groupBytes;
        decodeFrames(m_pending.data(), groups, pcm);
        m_pending.erase(m_pending.begin(), m_pending.begin() + static_cast<std::ptrdiff_t>(groups * groupBytes));
        return m_state;
    }
}
