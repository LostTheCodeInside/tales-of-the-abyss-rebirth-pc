#pragma once
// The windowed-sinc kernel of the lowlat read (ps2_audio_queue.h) and of the sink's resampler (ps2_audio_sink_impl.h):
// 16 taps, a Kaiser window (beta 8), 256 phases, each normalised to unity DC. The output point sits between tap 7 and tap 8
// (taps cover -7..+8 frames around the read frame). cutoff is in cycles per source sample (0.5 = the source's Nyquist):
// 0.5 at ratio 1 (flat to ~18 kHz at 48 kHz: 0.13 dB, -1.2 dB at 20 kHz, the same at every phase), lower when the card's
// rate is lower than the source's (the cutoff follows the card's Nyquist, with a margin).
#include <cmath>
#include <cstddef>
#include <vector>

namespace ps2_audio
{
    constexpr size_t kSincTaps = 16u;
    constexpr size_t kSincPhases = 256u;
    constexpr size_t kSincBefore = kSincTaps / 2u - 1u; // taps ahead of the read frame: kSincTaps / 2, behind: this

    inline double sincBesselI0(double x)
    {
        double sum = 1.0, term = 1.0;
        for (int k = 1; k < 40; ++k)
        {
            term *= (x / (2.0 * k)) * (x / (2.0 * k));
            sum += term;
        }
        return sum;
    }

    inline std::vector<float> buildSincTable(double cutoff, double beta = 8.0)
    {
        std::vector<float> table(kSincPhases * kSincTaps);
        const double pi = 3.14159265358979323846;
        const double i0Beta = sincBesselI0(beta);
        for (size_t phase = 0u; phase < kSincPhases; ++phase)
        {
            const double frac = static_cast<double>(phase) / static_cast<double>(kSincPhases);
            double sum = 0.0;
            double w[kSincTaps];
            for (size_t tap = 0u; tap < kSincTaps; ++tap)
            {
                const double x = static_cast<double>(tap) - static_cast<double>(kSincBefore) - frac; // from the output point
                const double t = x / (static_cast<double>(kSincTaps) / 2.0);
                const double window = std::abs(t) >= 1.0 ? 0.0 : sincBesselI0(beta * std::sqrt(1.0 - t * t)) / i0Beta;
                const double arg = 2.0 * pi * cutoff * x;
                w[tap] = (std::abs(arg) < 1e-9 ? 1.0 : std::sin(arg) / arg) * window;
                sum += w[tap];
            }
            for (size_t tap = 0u; tap < kSincTaps; ++tap)
                table[phase * kSincTaps + tap] = static_cast<float>(w[tap] / sum);
        }
        return table;
    }

    // The cutoff for reading `step` source frames per output frame (48000 / the card's rate).
    inline double sincCutoffFor(double step) { return step > 1.0001 ? 0.5 * 0.94 / step : 0.5; }
}
