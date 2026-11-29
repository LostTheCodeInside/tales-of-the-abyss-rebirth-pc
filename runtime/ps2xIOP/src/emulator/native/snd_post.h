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

    private:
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
