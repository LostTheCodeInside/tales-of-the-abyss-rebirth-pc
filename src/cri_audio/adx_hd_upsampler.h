// HD audio, PS2X_ADX_RESAMPLE (toa.ini [Audio] AdxResample; the default since B3.3.8 is sinc): a CRI voice below the output rate (24 kHz battle voices, 22.05 kHz event
// voices) is taken to 48 kHz by a 32-tap Kaiser-windowed sinc instead of CRI_ADX_Driver's midpoint (Double) or linear
// step (Linear). It takes the same inputs and gives the same number of outputs on every call as cri::RateConverter
// for that rate, so the mirror, the ring and the passes keep the driver's timing; the stream comes kTaps / 2 - 1
// input samples later. Its outputs are not saturated to 16 bits (sinc rings past a full-scale source): the mixer
// saturates them where it saturates every sum, after the slot's scale (mixWide). "off" (or "linear"): not used, and
// rna_native.cpp runs the driver's converter and mixer unchanged (the output before B3.3.8, bit for bit).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <numbers>
#include <vector>

namespace toa::cri_audio
{
    inline bool adxHdFromEnv()
    {
        // Unset, empty or "sinc": on; "off" or "linear": the driver's converter. Anything else: on, named once.
        static const bool on = []
        {
            const char *v = std::getenv("PS2X_ADX_RESAMPLE");
            if (!v || !*v || std::strcmp(v, "sinc") == 0)
                return true;
            if (std::strcmp(v, "off") == 0 || std::strcmp(v, "linear") == 0)
                return false;
            std::fprintf(stderr, "[cri-audio] unknown PS2X_ADX_RESAMPLE=%s: sinc (the default; off turns it off)\n", v);
            return true;
        }();
        return on;
    }

    class AdxHdUpsampler
    {
    public:
        static constexpr uint32_t kTaps = 32u;
        // A bound past any sum of 32 int16 inputs with these weights, so the mixer's 32-bit products cannot overflow.
        static constexpr int32_t kBound = 0xFFFF;

        // True when it takes the voice: input below output (the driver's Double and Linear kinds); then the window
        // starts empty (silence), as the driver's converter starts at 0.
        bool configure(uint32_t inputRate, uint32_t outputRate = 48000u)
        {
            m_rate = inputRate;
            m_active = inputRate != 0u && inputRate < outputRate;
            m_double = outputRate == 2u * inputRate;
            m_holding = m_double;
            m_held = m_phase = 0;
            m_pos = 0u;
            std::fill(std::begin(m_ring), std::end(m_ring), int16_t{0});
            // The driver's Q15 step (0x5a8a8): halve both until neither is above 0x8000.
            uint32_t in = inputRate, out = outputRate;
            while (in > 0x8000u || out > 0x8000u)
            {
                in >>= 1u;
                out >>= 1u;
            }
            m_step = out != 0u ? static_cast<int32_t>((in << 15u) / out) : 0;
            return m_active;
        }

        bool active() const { return m_active; }
        uint32_t inputRate() const { return m_rate; }

        // Up to <room> outputs from <input> (count samples); <consumed>: the inputs taken, as RateConverter::run.
        size_t run(const int16_t *input, size_t count, int32_t *out, size_t room, size_t &consumed)
        {
            size_t made = 0u, used = 0u;
            if (m_double)
            {
                // 0x5b3bc's order: the held output first, then per input the midpoint (phase 1/2) and the sample
                // itself (phase 1) of the same window, the second held for the next output.
                while (made < room)
                {
                    if (m_holding)
                    {
                        out[made++] = m_held;
                        m_holding = false;
                        continue;
                    }
                    if (used == count)
                        break;
                    const int16_t x = input[used++];
                    out[made++] = sinc(x, 0x4000);
                    m_held = sinc(x, 0x8000);
                    take(x);
                    m_holding = true;
                }
            }
            else
            {
                // 0x5bca8's stepping: an output per call at the phase, the input taken once the phase wraps.
                while (made < room && used < count)
                {
                    const int16_t x = input[used];
                    out[made++] = sinc(x, m_phase);
                    m_phase += m_step;
                    if (m_phase > 0x7FFF)
                    {
                        m_phase -= 0x8000;
                        take(x);
                        ++used;
                    }
                }
            }
            consumed = used;
            return made;
        }

    private:
        static constexpr uint32_t kPhases = 256u;
        static constexpr uint32_t kRows = kPhases + 2u; // row 256 = phase 1, plus a copy for the blend

        static double besselI0(double x)
        {
            double sum = 1.0, term = 1.0;
            for (int k = 1; k < 64; ++k)
            {
                term *= (x / (2.0 * k)) * (x / (2.0 * k));
                sum += term;
                if (term < sum * 1e-17)
                    break;
            }
            return sum;
        }

        // Cutoff 0.47 of the input rate, Kaiser beta 9; row p: phase p/256 between window[15] and window[16], each
        // row summing to 1 (a constant passes unchanged).
        static const std::vector<float> &table()
        {
            static const std::vector<float> t = []
            {
                constexpr double cutoff = 0.47, beta = 9.0, half = kTaps / 2.0;
                std::vector<float> rows(size_t{kRows} * kTaps);
                const double norm = besselI0(beta);
                for (uint32_t row = 0u; row < kRows; ++row)
                {
                    const double phase = std::min(row, kPhases) / static_cast<double>(kPhases);
                    double raw[kTaps], sum = 0.0;
                    for (uint32_t k = 0u; k < kTaps; ++k)
                    {
                        const double d = (half - 1.0 + phase) - k, x = d / half;
                        double value = 0.0;
                        if (std::abs(x) < 1.0)
                        {
                            const double arg = 2.0 * cutoff * d;
                            const double s = std::abs(arg) < 1e-12 ? 1.0 : std::sin(std::numbers::pi * arg) / (std::numbers::pi * arg);
                            value = s * besselI0(beta * std::sqrt(1.0 - x * x)) / norm;
                        }
                        raw[k] = value;
                        sum += value;
                    }
                    for (uint32_t k = 0u; k < kTaps; ++k)
                        rows[size_t{row} * kTaps + k] = static_cast<float>(raw[k] / sum);
                }
                return rows;
            }();
            return t;
        }

        void take(int16_t sample)
        {
            m_ring[m_pos] = sample;
            m_ring[m_pos + kTaps] = sample;
            m_pos = (m_pos + 1u) % kTaps;
        }

        // The window: the last kTaps - 1 inputs taken, then `next`; phase 0..0x8000 (Q15).
        int32_t sinc(int16_t next, int32_t phase) const
        {
            const int16_t *x = m_ring + m_pos + 1u;
            const uint32_t p = static_cast<uint32_t>(std::clamp(phase, 0, 0x8000));
            const float *w0 = table().data() + size_t{p >> 7u} * kTaps;
            const float *w1 = w0 + kTaps;
            float a0 = 0.0f, a1 = 0.0f;
            for (uint32_t k = 0u; k + 1u < kTaps; ++k)
            {
                a0 += w0[k] * x[k];
                a1 += w1[k] * x[k];
            }
            a0 += w0[kTaps - 1u] * static_cast<float>(next);
            a1 += w1[kTaps - 1u] * static_cast<float>(next);
            const float blend = static_cast<float>(p & 127u) * (1.0f / 128.0f);
            return static_cast<int32_t>(std::clamp<long>(std::lround(a0 + blend * (a1 - a0)), -kBound, kBound));
        }

        bool m_active = false, m_double = false, m_holding = false;
        int32_t m_held = 0, m_phase = 0, m_step = 0;
        uint32_t m_rate = 0u, m_pos = 0u;
        int16_t m_ring[kTaps * 2u] = {};
    };

    // cri::mixChannel's arithmetic (0x540a4) on wide inputs: per input sample * scale >> 8 (255: as it is, 0: none),
    // summed in 32 bits, the sum saturated to -0x7fff..0x7fff. Equal to cri::mixChannel on 16-bit inputs.
    inline void mixWide(const int32_t *const *inputs, const int *scales, size_t count, size_t samples, int16_t *out)
    {
        for (size_t k = 0u; k < samples; ++k)
        {
            int32_t sum = 0;
            for (size_t i = 0u; i < count; ++i)
                if (scales[i] != 0)
                    sum += scales[i] == 255 ? inputs[i][k] : (inputs[i][k] * scales[i]) >> 8;
            out[k] = static_cast<int16_t>(std::clamp(sum, -0x7FFF, 0x7FFF));
        }
    }
}
