#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace ps2x::iop::detail
{
    // a-sword (11-16): SPU2 output headroom, on by default (PS2X_SPU2_HEADROOM=0/off = the PS2's mix, bit for bit): the dry sums
    // of the core mix (voices, mixed, core output) are no longer clamped to 16 bits; a stereo-linked look-ahead peak
    // limiter at the SPU2 output (1 ms look-ahead, ceiling -0.3 dBFS, 60 ms release) brings the sum back under full
    // scale, so a loud transient (battle sword hits) keeps its shape instead of a flat top. The reverb input stays
    // clamped (its buffer is 16-bit SPU2 RAM). IopSpu2 (PS2X_SND_NATIVE=0) and SndEngine use it at the same points, so
    // both mixes stay equal with the knob on. No makeup gain: the limited mix is within 0.3 dB of the clamped one.
    inline constexpr bool kSpuHeadroomDefault = true; // the default when PS2X_SPU2_HEADROOM is unset (user 11-16: ON)

    // spumix-1225: PS2X_SPU2_FASTMIX=0 mixes with the loops as they were (SndEngine::render); the output is the same either way.
    inline bool spuFastMix()
    {
        static const bool on = []
        {
            const char *v = std::getenv("PS2X_SPU2_FASTMIX");
            return !v || *v != '0';
        }();
        return on;
    }

    inline bool spuHeadroom()
    {
        static const bool on = []
        {
            const char *v = std::getenv("PS2X_SPU2_HEADROOM");
            if (!v || !*v)
                return kSpuHeadroomDefault;
            return std::strcmp(v, "0") != 0 && std::strcmp(v, "off") != 0;
        }();
        return on;
    }

    // Per frame the gain that keeps the louder channel at the ceiling, its minimum over the last kLook frames, a
    // kLook-frame moving average of that minimum (the attack: it reaches the needed gain exactly when the peak leaves
    // the delay line) and a one-pole release; the signal is delayed by kLook - 1 frames, so the output never exceeds
    // the ceiling.
    class SpuLimiter
    {
    public:
        static constexpr size_t kLook = 48u; // 1 ms at 48 kHz

        std::array<int16_t, 2> process(int32_t left, int32_t right)
        {
            const double l = left;
            const double r = right;
            const double peak = std::max(std::fabs(l), std::fabs(r));
            m_need[m_pos] = peak > kCeiling ? kCeiling / peak : 1.0;
            double hold = 1.0;
            for (double v : m_need)
                hold = std::min(hold, v);
            m_hold[m_pos] = hold;
            double sum = 0.0;
            for (double v : m_hold)
                sum += v;
            const double target = sum / static_cast<double>(kLook);
            m_gain = target < m_gain ? target : m_gain + (target - m_gain) * kRelease;
            m_delay[m_pos] = {l, r};
            m_pos = (m_pos + 1u) % kLook;
            const std::array<double, 2> &d = m_delay[m_pos]; // the frame kLook - 1 frames ago
            auto out = [&](double v) { return static_cast<int16_t>(std::clamp<long>(std::lround(v * m_gain), -32768L, 32767L)); };
            return {out(d[0]), out(d[1])};
        }

        // spumix-1225: process() for `frames` frames, the same output and state bit for bit. The minimum and the average
        // of the look-ahead window are only worked out while the window holds a frame over the ceiling (else both are
        // exactly 1), and the rounding (half away from zero, as std::lround) is done in place.
        void processBlock(const int32_t *left, const int32_t *right, int16_t *out, size_t frames)
        {
            const auto loud = [](const std::array<double, kLook> &a) { return static_cast<size_t>(std::count_if(a.begin(), a.end(), [](double v) { return v < 1.0; })); };
            size_t loudNeed = loud(m_need);
            size_t loudHold = loud(m_hold);
            size_t pos = m_pos;
            double gain = m_gain;
            const auto round = [](double v)
            {
                const int32_t whole = static_cast<int32_t>(v);
                const double rest = v - whole; // exact
                const int32_t r = whole + (rest >= 0.5 ? 1 : 0) - (rest <= -0.5 ? 1 : 0);
                return static_cast<int16_t>(std::clamp(r, -32768, 32767));
            };
            for (size_t i = 0u; i < frames; ++i)
            {
                const int32_t peak = std::max(std::abs(left[i]), std::abs(right[i]));
                const double need = peak > static_cast<int32_t>(kCeiling) ? kCeiling / peak : 1.0;
                loudNeed = loudNeed + (need < 1.0 ? 1u : 0u) - (m_need[pos] < 1.0 ? 1u : 0u);
                m_need[pos] = need;
                const double hold = loudNeed != 0u ? lowest(m_need) : 1.0;
                loudHold = loudHold + (hold < 1.0 ? 1u : 0u) - (m_hold[pos] < 1.0 ? 1u : 0u);
                m_hold[pos] = hold;
                double target = 1.0;
                if (loudHold != 0u)
                {
                    double sum = 0.0;
                    for (double v : m_hold)
                        sum += v; // in this order: the rounding is part of the output
                    target = sum / static_cast<double>(kLook);
                }
                gain = target < gain ? target : gain + (target - gain) * kRelease;
                m_delay[pos] = {static_cast<double>(left[i]), static_cast<double>(right[i])};
                pos = pos + 1u == kLook ? 0u : pos + 1u;
                const std::array<double, 2> &d = m_delay[pos];
                out[i * 2u] = round(d[0] * gain);
                out[i * 2u + 1u] = round(d[1] * gain);
            }
            m_pos = pos;
            m_gain = gain;
        }

    private:
        static double lowest(const std::array<double, kLook> &a)
        {
            std::array<double, 8> m{1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0};
            for (size_t i = 0u; i < kLook; i += 8u)
                for (size_t k = 0u; k < 8u; ++k)
                    m[k] = a[i + k] < m[k] ? a[i + k] : m[k];
            return *std::min_element(m.begin(), m.end());
        }

        static constexpr double kCeiling = 31650.0; // -0.3 dBFS
        static constexpr double kRelease = 1.0 / 2880.0; // ~60 ms time constant at 48 kHz (1 - exp(-1/2880) ~ 1/2880)
        std::array<double, kLook> m_need = filled(1.0);
        std::array<double, kLook> m_hold = filled(1.0);
        std::array<std::array<double, 2>, kLook> m_delay{};
        size_t m_pos = 0u;
        double m_gain = 1.0;

        static constexpr std::array<double, kLook> filled(double v)
        {
            std::array<double, kLook> a{};
            for (double &x : a)
                x = v;
            return a;
        }
    };
}
