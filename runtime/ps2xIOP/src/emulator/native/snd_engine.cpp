#include "snd_engine.h"

#include "ps2x/iop/audio_volume.h"
#include "ps2x/iop/cri_mixer.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <numbers>
#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#define SND_FAST_SSE2 1
#endif

// The arithmetic follows IopSpu2 (devices/iop_spu2.cpp) step for step: the verify mode compares the two sample for
// sample, so any change here must be made there too (or the verify mode will say where they part).
namespace ps2x::iop::detail
{
    // audio-a-1210 (PS2X_CRI_REALTIME): the ADMA gain chain and the ADMA transfer counts, read by src/cri_audio.
    namespace
    {
        std::array<std::atomic<float>, 2> g_admaGain{1.0f, 1.0f};
        std::atomic<bool> g_admaGainKnown{false}; // set by the first render (a gain may be negative: an inverted phase)
        std::atomic<bool> g_admaReverb{false};
        std::atomic<bool> g_quietMix{false}; // cri::setQuietMix: a cutscene skip runs, its sound is muted
        std::array<std::atomic<uint64_t>, 2> g_admaStarts{}, g_admaNonZero{};
        // core 0's non-zero ADMA transfers: distinct contents (FNV-1a of the bytes), up to 4096 kept (IOP thread only)
        std::vector<uint64_t> g_admaDistinct;
        std::atomic<uint64_t> g_admaDistinctCount{0u};
    }

    namespace
    {
        constexpr uint32_t kCoreStride = 0x400u;
        constexpr uint32_t kSharedBase = 0x760u;
        constexpr uint32_t kVoiceParamsEnd = 0x180u;
        constexpr uint32_t kVoiceAddressBase = 0x1C0u;
        constexpr uint32_t kVoiceAddressStride = 0xCu;
        constexpr uint32_t kVoiceAddressEnd = kVoiceAddressBase + SndEngine::kVoices * kVoiceAddressStride;
        constexpr uint32_t kKeyOn0 = 0x1A0u;
        constexpr uint32_t kKeyOn1 = 0x1A2u;
        constexpr uint32_t kKeyOff0 = 0x1A4u;
        constexpr uint32_t kKeyOff1 = 0x1A6u;
        constexpr uint32_t kTransferAddressHigh = 0x1A8u;
        constexpr uint32_t kTransferAddressLow = 0x1AAu;
        constexpr uint32_t kTransferData = 0x1ACu;
        constexpr uint32_t kAutoDma = 0x1B0u;
        constexpr uint32_t kEndFlags0 = 0x340u;
        constexpr uint32_t kEndFlags1 = 0x342u;
        constexpr uint32_t kStatus = 0x344u;
        constexpr uint32_t kParamEnvelope = 5u;
        constexpr uint32_t kAddressMask = 0xFFFFFu;
        constexpr uint8_t kLoopEnd = 0x1u;
        constexpr uint8_t kLoopRepeat = 0x2u;
        constexpr uint8_t kLoopStart = 0x4u;
        constexpr int32_t kPitchStep = 4096;
        constexpr int32_t kMaxPitch = 0x3FFF;
        constexpr int64_t kEnvelopeMax = 0x7FFFFFFF;
        constexpr uint16_t kStatusDmaReady = 0x80u;
        constexpr uint8_t kPhaseOff = 0u;
        constexpr uint8_t kPhaseAttack = 1u;
        constexpr uint8_t kPhaseDecay = 2u;
        constexpr uint8_t kPhaseSustain = 3u;
        constexpr uint8_t kPhaseSustainEnd = 4u;
        constexpr uint8_t kPhaseRelease = 5u;
        constexpr std::array<int32_t, 8> kInverseExpOffsets{0, 4, 6, 8, 9, 10, 11, 12};

        bool envFlag(const char *name, bool fallback)
        {
            const char *v = std::getenv(name);
            return v && *v ? *v != '0' : fallback;
        }

        // The same switches IopSpu2 reads.
        bool audioDisabled()
        {
            static const bool disabled = envFlag("PS2X_AUDIO_OFF", false);
            return disabled;
        }

        bool reverbEnabled()
        {
            static const bool enabled = [] { const char *v = std::getenv("PS2X_SPU2_REVERB"); return !v || *v != '0'; }();
            return enabled;
        }

        bool admaHold()
        {
            static const bool hold = [] { const char *v = std::getenv("PS2X_ADMA_HOLD"); return !(v && *v == '0'); }();
            return hold;
        }

        enum class AdmaRead
        {
            Late,
            All,
            Ahead
        };

        AdmaRead admaReadMode()
        {
            static const AdmaRead mode = []
            {
                const char *v = std::getenv("PS2X_ADMA_COPY");
                if (v && *v == '0')
                    return AdmaRead::Late;
                if (v && (std::strcmp(v, "all") == 0 || std::strcmp(v, "1") == 0))
                    return AdmaRead::All;
                return AdmaRead::Ahead;
            }();
            return mode;
        }

        int64_t envelopeRate(int32_t index)
        {
            const int32_t shift = index >> 2;
            int64_t rate = (index & 3) + 4;
            if (shift < 0)
                rate >>= std::min(-shift, 62);
            else
                rate <<= std::min(shift, 40);
            return std::min<int64_t>(rate, 0x3FFFFFFF);
        }

        int32_t volume(uint16_t value)
        {
            if (value & 0x8000u)
                return 0;
            return static_cast<int16_t>(value << 1u);
        }

        int32_t scale(int32_t sample, int32_t gain)
        {
            return static_cast<int32_t>((static_cast<int64_t>(sample) * gain) >> 15);
        }

        int32_t saturate(int32_t sample)
        {
            return std::clamp(sample, -32768, 32767);
        }

        // scale() for operands that fit 16 bits (and 32768): the product fits 32 bits, so the result is the same.
        int32_t scale16(int32_t sample, int32_t gain)
        {
            return (sample * gain) >> 15;
        }

        const std::array<std::array<int16_t, 4>, 256> &interpolationWeights()
        {
            static const auto weights = []
            {
                std::array<double, 512> kernel{};
                double total = 0.0;
                for (size_t index = 0u; index < kernel.size(); ++index)
                {
                    const double position = static_cast<double>(index) + 0.5;
                    const double window = 1.0 + (std::cos(std::numbers::pi * position / 511.5) - 1.0) * 0.5
                                              + (std::cos(std::numbers::pi * position / 255.75) - 1.0) * 0.08;
                    const double value = std::sin(std::numbers::pi * position / 500.0) * window / position;
                    kernel[511u - index] = value;
                    total += value;
                }
                const double normalization = 32640.0 * 128.0 / total;
                std::array<std::array<int16_t, 4>, 256> result{};
                for (size_t phase = 0u; phase < result.size(); ++phase)
                {
                    const std::array<size_t, 4> indices{255u - phase, 511u - phase, phase + 256u, phase};
                    double sum = 0.0;
                    for (const size_t index : indices)
                        sum += kernel[index] * normalization;
                    const double correction = (sum - 32640.0) / 4.0;
                    for (size_t tap = 0u; tap < indices.size(); ++tap)
                        result[phase][tap] = static_cast<int16_t>(std::lround(kernel[indices[tap]] * normalization - correction));
                }
                return result;
            }();
            return weights;
        }

        void stepEnvelope(SndEngine::Voice &voice, uint16_t adsr1, uint16_t adsr2)
        {
            const bool attackExp = (adsr1 & 0x8000u) != 0u;
            const int32_t attackRate = (adsr1 >> 8) & 0x7F;
            const int32_t decayRate = (adsr1 >> 4) & 0xF;
            const int32_t sustainLevel = adsr1 & 0xF;
            const bool sustainExp = (adsr2 & 0x8000u) != 0u;
            const bool sustainDown = (adsr2 & 0x4000u) != 0u;
            const int32_t sustainRate = (adsr2 >> 6) & 0x7F;
            const bool releaseExp = (adsr2 & 0x20u) != 0u;
            const int32_t releaseRate = adsr2 & 0x1F;
            int64_t value = voice.envelope;
            const int32_t expOffset = kInverseExpOffsets[(value >> 28) & 7];

            switch (voice.phase)
            {
            case kPhaseAttack:
                if (value >= kEnvelopeMax)
                {
                    voice.phase = kPhaseDecay;
                    break;
                }
                value += envelopeRate((attackRate ^ 0x7F) - ((attackExp && value >= 0x60000000) ? 0x18 : 0x10));
                if (value >= kEnvelopeMax)
                {
                    value = kEnvelopeMax;
                    voice.phase = kPhaseDecay;
                }
                break;
            case kPhaseDecay:
            {
                value -= envelopeRate(((decayRate ^ 0x1F) * 4) - 0x18 + expOffset);
                const int64_t level = sustainLevel == 0xF ? kEnvelopeMax : (static_cast<int64_t>(sustainLevel) + 1) << 27;
                if (value <= level)
                {
                    value = std::max<int64_t>(value, 0);
                    voice.phase = kPhaseSustain;
                }
                break;
            }
            case kPhaseSustain:
                if (sustainDown)
                {
                    value -= sustainExp ? envelopeRate((sustainRate ^ 0x7F) - 0x1B + expOffset)
                                        : envelopeRate((sustainRate ^ 0x7F) - 0xF);
                    if (value <= 0)
                    {
                        value = 0;
                        voice.phase = kPhaseSustainEnd;
                    }
                }
                else
                {
                    value += envelopeRate((sustainRate ^ 0x7F) - ((sustainExp && value >= 0x60000000) ? 0x18 : 0x10));
                    if (value >= kEnvelopeMax)
                    {
                        value = kEnvelopeMax;
                        voice.phase = kPhaseSustainEnd;
                    }
                }
                break;
            case kPhaseSustainEnd:
                value = sustainDown ? 0 : kEnvelopeMax;
                break;
            case kPhaseRelease:
                value -= releaseExp ? envelopeRate(((releaseRate ^ 0x1F) * 4) - 0x18 + expOffset)
                                    : envelopeRate(((releaseRate ^ 0x1F) * 4) - 0xC);
                if (value <= 0)
                {
                    value = 0;
                    voice.phase = kPhaseOff;
                }
                break;
            default:
                value = 0;
                break;
            }
            voice.envelope = static_cast<int32_t>(value);
        }
    }

    // HD audio (PS2X_SPU2_INTERP): the interpolation modes other than the SPU2's Gauss table.
    namespace
    {
        // Kaiser-windowed sinc banks: per pitch bucket, kSincRows phase rows (phase p/256 of a source sample, row 256
        // = phase 1, plus a copy for the linear blend at the end) of `taps` weights, each row summing to 1.
        constexpr uint32_t kSincPhases = 256u;
        constexpr uint32_t kSincRows = kSincPhases + 2u;
        // Bucket 0: pitch up to 0x1000 (the voice plays at or below the output rate); buckets 1..12: pitch up to
        // 0x1000 + bucket * 0x400 (the cutoff scaled by the bucket's top ratio, so nothing above the output's Nyquist
        // frequency folds back).
        constexpr uint32_t kSincBuckets = 13u;

        // Integer weights (Q`shift`, each row summing to exactly 1 << shift), so the dot product is exact, the same on
        // every compiler and vectorises; shift is 15 unless a row pair's worst case could overflow int32.
        struct SincBank
        {
            uint32_t taps = 0u;
            uint32_t shift = 15u;
            std::vector<int32_t> weights; // [bucket][row][tap]
        };

        double besselI0(double x)
        {
            double sum = 1.0;
            double term = 1.0;
            for (int k = 1; k < 64; ++k)
            {
                term *= (x / (2.0 * k)) * (x / (2.0 * k));
                sum += term;
                if (term < sum * 1e-17)
                    break;
            }
            return sum;
        }

        SincBank makeSincBank(uint32_t taps, double cutoff, double beta)
        {
            SincBank bank;
            bank.taps = taps;
            std::vector<double> real(size_t{kSincBuckets} * kSincRows * taps);
            const double half = taps / 2.0;
            const double norm = besselI0(beta);
            for (uint32_t bucket = 0u; bucket < kSincBuckets; ++bucket)
            {
                const double ratio = 1.0 + bucket * 0.25;
                const double fc = cutoff / ratio; // cycles per source sample
                for (uint32_t row = 0u; row < kSincRows; ++row)
                {
                    const double t = std::min(row, kSincPhases) / static_cast<double>(kSincPhases);
                    double *w = real.data() + (size_t{bucket} * kSincRows + row) * taps;
                    double sum = 0.0;
                    std::vector<double> raw(taps);
                    for (uint32_t k = 0u; k < taps; ++k)
                    {
                        // Distance from the output position (between window[taps/2 - 1] and window[taps/2]) to tap k.
                        const double d = (half - 1.0 + t) - k;
                        const double x = d / half;
                        double value = 0.0;
                        if (std::abs(x) < 1.0)
                        {
                            const double arg = 2.0 * fc * d;
                            const double sinc = std::abs(arg) < 1e-12 ? 1.0 : std::sin(std::numbers::pi * arg) / (std::numbers::pi * arg);
                            value = 2.0 * fc * sinc * besselI0(beta * std::sqrt(1.0 - x * x)) / norm;
                        }
                        raw[k] = value;
                        sum += value;
                    }
                    for (uint32_t k = 0u; k < taps; ++k)
                        w[k] = raw[k] / sum;
                }
            }
            // |sum w*x| <= 32768 * sum_k max(|w0[k]|, |w1[k]|) for a blend of rows w0, w1: below 2^31.
            double bound = 0.0;
            for (size_t r = 0u; r + 1u < size_t{kSincBuckets} * kSincRows; ++r)
            {
                double s = 0.0;
                for (uint32_t k = 0u; k < taps; ++k)
                    s += std::max(std::abs(real[r * taps + k]), std::abs(real[(r + 1u) * taps + k]));
                bound = std::max(bound, s);
            }
            while (bank.shift > 8u && bound * 32768.0 * static_cast<double>(1u << bank.shift) >= 2147483647.0 * 0.98)
                --bank.shift;
            const double one = static_cast<double>(1u << bank.shift);
            bank.weights.resize(real.size());
            for (size_t r = 0u; r < size_t{kSincBuckets} * kSincRows; ++r)
            {
                int32_t sum = 0;
                uint32_t peak = 0u;
                for (uint32_t k = 0u; k < taps; ++k)
                {
                    bank.weights[r * taps + k] = static_cast<int32_t>(std::lround(real[r * taps + k] * one));
                    sum += bank.weights[r * taps + k];
                    if (std::abs(real[r * taps + k]) > std::abs(real[r * taps + peak]))
                        peak = k;
                }
                bank.weights[r * taps + peak] += static_cast<int32_t>(one) - sum; // DC gain exactly 1
            }
            return bank;
        }

        // Rows w0 and w0 + taps blended by blend/16, times the window; rounded to the nearest integer.
        template <uint32_t Taps>
        int32_t sincDot(const int32_t *w0, const int16_t *x, int32_t blend, uint32_t shift)
        {
            const int32_t *w1 = w0 + Taps;
            int32_t acc = 0;
            for (uint32_t k = 0u; k < Taps; ++k)
                acc += (w0[k] + (((w1[k] - w0[k]) * blend) >> 4)) * x[k];
            return (acc + (1 << (shift - 1u))) >> shift;
        }

        const SincBank &sincBank(SndInterp mode)
        {
            static const SincBank sinc8 = makeSincBank(8u, 0.45, 5.0);
            static const SincBank sinc16 = makeSincBank(16u, 0.46, 6.5);
            return mode == SndInterp::Sinc8 ? sinc8 : sinc16;
        }
    }

    SndInterp sndInterpFromEnv()
    {
        static const SndInterp mode = []
        {
            // Unset or empty: sinc16, the default since B3.3.8; "gauss" is the SPU2's table (the output before it).
            const char *v = std::getenv("PS2X_SPU2_INTERP");
            if (!v || !*v)
                return SndInterp::Sinc16;
            SndInterp m = SndInterp::Sinc16;
            bool known = false;
            if (std::strcmp(v, "gauss") == 0)
                m = SndInterp::Gauss, known = true;
            else if (std::strcmp(v, "hermite") == 0)
                m = SndInterp::Hermite, known = true;
            else if (std::strcmp(v, "sinc8") == 0)
                m = SndInterp::Sinc8, known = true;
            else if (std::strcmp(v, "sinc") == 0 || std::strcmp(v, "sinc16") == 0)
                m = SndInterp::Sinc16, known = true;
            // Once per process, only when the knob is set: a run can show which mode it played (an unknown
            // value plays the default).
            std::fprintf(stderr, "[spu2] interp %s%s%s\n", sndInterpName(m), known ? "" : ": unknown PS2X_SPU2_INTERP=",
                         known ? "" : v);
            return m;
        }();
        return mode;
    }

    const char *sndInterpName(SndInterp mode)
    {
        switch (mode)
        {
        case SndInterp::Hermite:
            return "hermite";
        case SndInterp::Sinc8:
            return "sinc8";
        case SndInterp::Sinc16:
            return "sinc16";
        default:
            return "gauss";
        }
    }

    int32_t sndInterpolate(SndInterp mode, const std::array<int16_t, 4> &history, const SndWideHistory &wide,
                           int32_t fraction, int32_t pitch)
    {
        if (mode == SndInterp::Hermite)
        {
            // Catmull-Rom between history[1] (t = 0) and history[2] (t = 1).
            const double t = fraction / 4096.0;
            const double p0 = history[0], p1 = history[1], p2 = history[2], p3 = history[3];
            const double y = p1 + 0.5 * t * (p2 - p0 + t * (2.0 * p0 - 5.0 * p1 + 4.0 * p2 - p3 + t * (3.0 * (p1 - p2) + p3 - p0)));
            return static_cast<int32_t>(std::lround(y));
        }
        const SincBank &bank = sincBank(mode);
        const uint32_t bucket = pitch <= 0x1000 ? 0u : std::min<uint32_t>((static_cast<uint32_t>(pitch) - 0x1000u + 0x3FFu) >> 10u, kSincBuckets - 1u);
        const uint32_t position = static_cast<uint32_t>(std::clamp(fraction, 0, 4096));
        const int32_t blend = static_cast<int32_t>(position & 15u);
        const int32_t *w0 = bank.weights.data() + (size_t{bucket} * kSincRows + (position >> 4u)) * bank.taps;
        const int16_t *x = wide.window();
        return mode == SndInterp::Sinc8 ? sincDot<8u>(w0, x + (SndWideHistory::kTaps - 8u), blend, bank.shift)
                                        : sincDot<16u>(w0, x, blend, bank.shift);
    }

    SndEngine::SndEngine()
        : ram(kRamHalfwords), interp(sndInterpFromEnv())
    {
        reset();
    }

    void SndEngine::reset()
    {
        regs.fill(0u);
        gainStale = true;
        std::fill(ram.begin(), ram.end(), uint16_t{0});
        for (auto &core : voices)
            core.fill(Voice{});
        endx.fill(0u);
        transferAddress.fill(0u);
        for (auto &core : decoders)
            core.fill(Decoder{});
        interpolation = {};
        wide = {};
        adma = {};
        staged = {};
        reverb = {};
        for (auto &core : m_admaAhead)
            core.clear();
        m_admaAheadRead = 0u;
        toldFrames = 0u;
    }

    void SndEngine::setAdmaAhead(bool on) noexcept
    {
        m_admaAheadOn = on;
    }

    void SndEngine::takeAdmaAhead(size_t frames)
    {
        if (m_admaAheadRead != 0u && m_admaAheadRead == m_admaAhead[0].size())
        {
            for (auto &core : m_admaAhead)
                core.clear();
            m_admaAheadRead = 0u;
        }
        // Frame by frame, core 0 then core 1, as mixCore / skip take them (the cores' streams are independent anyway).
        for (size_t frame = 0u; frame < frames; ++frame)
            for (uint32_t core = 0u; core < kCores; ++core)
                m_admaAhead[core].push_back(admaSampleNow(core));
    }

    void SndEngine::skip(size_t frames)
    {
        for (size_t frame = 0u; frame < frames; ++frame)
        {
            admaSample(0u);
            admaSample(1u);
        }
    }

    namespace
    {
        // A voice's address registers: start, loop start and next address, high and low half each.
        uint16_t voiceAddress(const SndEngine::Voice &voice, uint32_t offset)
        {
            const uint32_t address = offset < 4u ? voice.startA : offset < 8u ? voice.loopStartA : voice.nextA;
            return static_cast<uint16_t>((offset & 2u) != 0u ? address : address >> 16);
        }
    }

    uint16_t SndEngine::read(uint32_t offset) const
    {
        offset &= 0x7FEu;
        if (offset >= kSharedBase)
            return reg(offset);
        const uint32_t core = offset / kCoreStride;
        const uint32_t local = offset % kCoreStride;
        if (local < kVoiceParamsEnd)
        {
            const uint32_t voice = local >> 4u;
            if (((local & 0xFu) >> 1u) == kParamEnvelope && voice < kVoices)
                return static_cast<uint16_t>(std::max(voices[core][voice].envelope, 0) >> 16);
            return reg(offset);
        }
        if (local >= kVoiceAddressBase && local < kVoiceAddressEnd)
        {
            return voiceAddress(voices[core][(local - kVoiceAddressBase) / kVoiceAddressStride], (local - kVoiceAddressBase) % kVoiceAddressStride);
        }
        switch (local)
        {
        case kTransferAddressHigh:
            return static_cast<uint16_t>(transferAddress[core] >> 16);
        case kTransferAddressLow:
            return static_cast<uint16_t>(transferAddress[core]);
        case kEndFlags0:
            return static_cast<uint16_t>(endx[core]);
        case kEndFlags1:
            return static_cast<uint16_t>(endx[core] >> 16);
        default:
            return reg(offset);
        }
    }

    void SndEngine::write(uint32_t offset, uint16_t value)
    {
        offset &= 0x7FEu;
        reg(offset) = value;
        gainStale = true;
        if (offset >= kSharedBase)
        {
            for (uint32_t sharedCore = 0u; sharedCore < kCores; ++sharedCore)
            {
                const uint32_t shared = kSharedBase + sharedCore * 0x28u;
                if (offset == shared || offset == shared + 2u)
                    reg(offset + 0x10u) = static_cast<uint16_t>(volume(value));
            }
            return;
        }
        const uint32_t core = offset / kCoreStride;
        const uint32_t local = offset % kCoreStride;
        if (local < kVoiceParamsEnd)
        {
            const uint32_t voice = local >> 4u;
            if ((local & 0xFu) <= 2u && voice < kVoices)
                reg(offset + 0xCu) = static_cast<uint16_t>(volume(value));
            if (((local & 0xFu) >> 1u) == kParamEnvelope && voice < kVoices)
                voices[core][voice].envelope = static_cast<int32_t>((static_cast<uint32_t>(value) << 16) | value) & 0x7FFFFFFF;
            return;
        }
        if (local >= kVoiceAddressBase && local < kVoiceAddressEnd)
        {
            Voice &voice = voices[core][(local - kVoiceAddressBase) / kVoiceAddressStride];
            const uint32_t high = (static_cast<uint32_t>(value) & 0xFu) << 16;
            switch (((local - kVoiceAddressBase) % kVoiceAddressStride) >> 1u)
            {
            case 0:
                voice.startA = high | (voice.startA & 0xFFF8u);
                break;
            case 1:
                voice.startA = (voice.startA & 0xF0000u) | (value & 0xFFF8u);
                break;
            case 2:
                voice.loopStartA = high | (voice.loopStartA & 0xFFF8u);
                voice.manualLoop = true;
                break;
            case 3:
                voice.loopStartA = (voice.loopStartA & 0xF0000u) | (value & 0xFFF8u);
                voice.manualLoop = true;
                break;
            case 4:
                voice.nextA = high | (voice.nextA & 0xFFFFu);
                voice.sampleIndex = kSamplesPerBlock;
                break;
            default:
                voice.nextA = (voice.nextA & 0xF0000u) | value;
                voice.sampleIndex = kSamplesPerBlock;
                break;
            }
            return;
        }
        switch (local)
        {
        case kKeyOn0:
        case kKeyOn1:
        {
            const uint32_t first = local == kKeyOn0 ? 0u : 16u;
            for (uint32_t bit = 0; bit < 16u && first + bit < kVoices; ++bit)
                if ((value >> bit) & 1u)
                    keyOn(core, first + bit);
            break;
        }
        case kKeyOff0:
        case kKeyOff1:
        {
            const uint32_t first = local == kKeyOff0 ? 0u : 16u;
            for (uint32_t bit = 0; bit < 16u && first + bit < kVoices; ++bit)
                if ((value >> bit) & 1u)
                    keyOff(core, first + bit);
            break;
        }
        case kTransferAddressHigh:
            transferAddress[core] = ((static_cast<uint32_t>(value) & 0xFu) << 16) | (transferAddress[core] & 0xFFFFu);
            break;
        case kTransferAddressLow:
            transferAddress[core] = (transferAddress[core] & 0xF0000u) | value;
            break;
        case kTransferData:
            ram[transferAddress[core]] = value;
            transferAddress[core] = (transferAddress[core] + 1u) & kAddressMask;
            break;
        case kEndFlags0:
            endx[core] &= 0xFF0000u;
            break;
        case kEndFlags1:
            endx[core] &= 0xFFFFu;
            break;
        default:
            break;
        }
    }

    bool SndEngine::autoDma(uint32_t core) const noexcept
    {
        return (reg(core * kCoreStride + kAutoDma) & (core + 1u)) != 0u;
    }

    void SndEngine::dmaStarted(uint32_t core) noexcept
    {
        reg(core * kCoreStride + kStatus) |= kStatusDmaReady;
    }

    void SndEngine::stageAdmaBlock(uint32_t core, const uint8_t *source, size_t position)
    {
        StagedAdmaBlock &block = staged[core & 1u];
        std::memcpy(block.data.data(), source + position, block.data.size());
        block.source = source;
        block.position = position;
        block.valid = true;
    }

    const uint8_t *SndEngine::stagedAdmaBlock(uint32_t core, const uint8_t *source, size_t position)
    {
        StagedAdmaBlock &block = staged[core & 1u];
        if (!block.valid || block.source != source || block.position != position)
            return nullptr;
        block.valid = false;
        return block.data.data();
    }

    void SndEngine::admaStart(uint32_t core, const uint8_t *source, size_t bytes)
    {
        // audio-a counters: only with PS2X_AUDIO_STATS (they read every transfer's bytes; the [cri-rt] stats line prints them)
        static const bool kAdmaCount = []
        {
            const char *stats = std::getenv("PS2X_AUDIO_STATS");
            return stats && *stats && *stats != '0';
        }();
        if (kAdmaCount && bytes != 0u)
        {
            g_admaStarts[core & 1u].fetch_add(1u, std::memory_order_relaxed);
            if (source && std::any_of(source, source + bytes, [](uint8_t b) { return b != 0u; }))
            {
                g_admaNonZero[core & 1u].fetch_add(1u, std::memory_order_relaxed);
                if ((core & 1u) == 0u && g_admaDistinct.size() < 4096u)
                {
                    uint64_t h = 1469598103934665603ull;
                    for (size_t i = 0u; i < bytes; ++i)
                        h = (h ^ source[i]) * 1099511628211ull;
                    if (std::find(g_admaDistinct.begin(), g_admaDistinct.end(), h) == g_admaDistinct.end())
                    {
                        g_admaDistinct.push_back(h);
                        g_admaDistinctCount.store(g_admaDistinct.size(), std::memory_order_relaxed);
                    }
                }
            }
        }
        Adma &stream = adma[core & 1u];
        stream.source = source;
        stream.bytes = bytes & ~static_cast<size_t>(0x3FFu);
        stream.position = 0u;
        const AdmaRead mode = admaReadMode();
        if (mode == AdmaRead::All && source && stream.bytes != 0u)
        {
            std::vector<uint8_t> &buffer = admaCopy[core & 1u];
            buffer.assign(source, source + stream.bytes);
            stream.source = buffer.data();
        }
        else if (mode == AdmaRead::Ahead && source && stream.bytes != 0u)
        {
            stageAdmaBlock(core & 1u, source, 0u);
        }
    }

    void SndEngine::setInputSource(uint32_t core, SndPcmSource source)
    {
        input[core & 1u] = {};
        input[core & 1u].source = std::move(source);
    }

    std::array<int32_t, 2> SndEngine::admaSample(uint32_t core)
    {
        if (m_admaAheadOn && m_admaAheadRead < m_admaAhead[core].size())
        {
            const std::array<int32_t, 2> v = m_admaAhead[core][m_admaAheadRead];
            if (core == kCores - 1u)
                ++m_admaAheadRead; // a frame is done once the last core took it
            return v;
        }
        return admaSampleNow(core);
    }

    std::array<int32_t, 2> SndEngine::admaSampleNow(uint32_t core)
    {
        if (input[core].source)
            return input[core].next();
        Adma &stream = adma[core];
        if (stream.index >= 256u)
        {
            if (!stream.source || stream.position + 0x400u > stream.bytes)
            {
                if (admaHold() && stream.source)
                    return {stream.left[255], stream.right[255]};
                return {0, 0};
            }
            const uint8_t *block = stream.source + stream.position;
            if (const uint8_t *held = stagedAdmaBlock(core, stream.source, stream.position))
                block = held;
            std::memcpy(stream.left.data(), block, 0x200u);
            std::memcpy(stream.right.data(), block + 0x200u, 0x200u);
            stream.position += 0x400u;
            stream.index = 0u;
            if (admaReadMode() == AdmaRead::Ahead && stream.position + 0x400u <= stream.bytes)
                stageAdmaBlock(core, stream.source, stream.position);
        }
        const uint32_t i = stream.index++;
        return {stream.left[i], stream.right[i]};
    }

    void SndEngine::dmaWrite(uint32_t core, const uint8_t *source, size_t bytes)
    {
        uint32_t address = transferAddress[core];
        for (size_t i = 0; i + 2u <= bytes; i += 2u)
        {
            ram[address] = static_cast<uint16_t>(source[i] | (source[i + 1u] << 8));
            address = (address + 1u) & kAddressMask;
        }
        transferAddress[core] = address;
    }

    void SndEngine::dmaRead(uint32_t core, uint8_t *destination, size_t bytes)
    {
        uint32_t address = transferAddress[core];
        for (size_t i = 0; i + 2u <= bytes; i += 2u)
        {
            destination[i] = static_cast<uint8_t>(ram[address]);
            destination[i + 1u] = static_cast<uint8_t>(ram[address] >> 8);
            address = (address + 1u) & kAddressMask;
        }
        transferAddress[core] = address;
    }

    void SndEngine::keyOn(uint32_t core, uint32_t index)
    {
        Voice &voice = voices[core][index];
        if (voice.startA & 7u)
            voice.startA = ((voice.startA + 8u) & ~7u) & kAddressMask;
        voice.nextA = voice.startA;
        voice.sampleIndex = kSamplesPerBlock;
        voice.counter = 0;
        voice.loopFlags = 0u;
        voice.manualLoop = false;
        voice.envelope = 0;
        voice.phase = kPhaseAttack;
        decoders[core][index] = {};
        interpolation[core][index] = {};
        wide[core][index] = {};
        endx[core] &= ~(1u << index);
        if (audioDisabled())
        {
            voice.phase = kPhaseOff;
            endx[core] |= 1u << index;
        }
    }

    void SndEngine::keyOff(uint32_t core, uint32_t index)
    {
        Voice &voice = voices[core][index];
        if (voice.phase != kPhaseOff)
            voice.phase = kPhaseRelease;
    }

    void SndEngine::decodeBlock(uint32_t core, uint32_t index, uint32_t address)
    {
        Decoder &decoder = decoders[core][index];
        constexpr std::array<int32_t, 5> first{0, 60, 115, 98, 122};
        constexpr std::array<int32_t, 5> second{0, 0, -52, -55, -60};
        const uint16_t header = ram[address];
        const uint32_t predictor = (header >> 4u) & 0xFu;
        const int32_t c1 = predictor < first.size() ? first[predictor] : 0;
        const int32_t c2 = predictor < second.size() ? second[predictor] : 0;
        const uint32_t shift = header & 0xFu;
        int32_t h1 = decoder.history1;
        int32_t h2 = decoder.history2;
        for (uint32_t word = 0u; word < kSamplesPerBlock / 4u; ++word)
        {
            const uint16_t packed = ram[(address + 1u + word) & kAddressMask];
            for (uint32_t nib = 0u; nib < 4u; ++nib)
            {
                const int32_t nibble = (packed >> (nib * 4u)) & 0xFu;
                const int32_t signedNibble = nibble >= 8 ? nibble - 16 : nibble;
                const int32_t raw = (signedNibble * 4096) >> shift;
                const int32_t decoded = saturate(raw + ((h1 * c1 + h2 * c2 + 32) >> 6));
                decoder.pcm[word * 4u + nib] = static_cast<int16_t>(decoded);
                h2 = h1;
                h1 = decoded;
            }
        }
        decoder.history1 = h1;
        decoder.history2 = h2;
    }

    void SndEngine::stepAddress(uint32_t core, uint32_t index)
    {
        Voice &voice = voices[core][index];
        if (voice.sampleIndex >= kSamplesPerBlock)
        {
            const uint32_t block = voice.nextA & ~7u & kAddressMask;
            if (voice.phase != kPhaseOff)
                decodeBlock(core, index, block);
            voice.loopFlags = static_cast<uint8_t>(ram[block] >> 8);
            if ((voice.loopFlags & kLoopStart) && !voice.manualLoop)
                voice.loopStartA = block;
            voice.sampleIndex = 0u;
            voice.nextA = (block + 1u) & kAddressMask;
        }
        if (voice.phase != kPhaseOff)
        {
            Decoder &decoder = decoders[core][index];
            decoder.previous = decoder.current;
            decoder.current = decoder.pcm[voice.sampleIndex];
            auto &history = interpolation[core][index];
            history[0] = history[1];
            history[1] = history[2];
            history[2] = history[3];
            history[3] = static_cast<int16_t>(decoder.current);
            if (interp >= SndInterp::Sinc8)
                wide[core][index].push(static_cast<int16_t>(decoder.current));
        }
        ++voice.sampleIndex;
        if ((voice.sampleIndex & 3u) != 0u)
            return;
        voice.nextA = (voice.nextA + 1u) & kAddressMask;
        if ((voice.nextA & 7u) != 0u)
            return;
        if (voice.loopFlags & kLoopEnd)
        {
            endx[core] |= 1u << index;
            voice.nextA = voice.loopStartA;
            if (!(voice.loopFlags & kLoopRepeat))
            {
                voice.envelope = 0;
                voice.phase = kPhaseOff;
            }
        }
    }

    void SndEngine::renderVoice(uint32_t core, uint32_t index, int32_t *out, size_t frames, bool audible)
    {
        Voice &voice = voices[core][index];
        const uint32_t params = core * kCoreStride + index * 0x10u;
        const int32_t pitch = std::min<int32_t>(reg(params + 4u), kMaxPitch);
        if (voice.phase == kPhaseOff && pitch == 0)
        {
            // Nothing changes until a register write ends the block.
            m_voiceActive[core][index] = false;
            return;
        }
        // A voice no mixer path takes (zero volume or masked out on both sides) still runs, without its samples.
        m_voiceActive[core][index] = audible;
        const uint16_t adsr1 = reg(params + 6u);
        const uint16_t adsr2 = reg(params + 8u);
        const auto &table = interpolationWeights();
        const auto &history = interpolation[core][index];
        for (size_t i = 0u; i < frames; ++i)
        {
            if (voice.phase != kPhaseOff)
                stepEnvelope(voice, adsr1, adsr2);
            voice.counter += pitch;
            while (voice.counter > 0)
            {
                stepAddress(core, index);
                voice.counter -= kPitchStep;
            }
            if (!audible)
                continue;
            if (voice.phase == kPhaseOff || voice.envelope == 0)
            {
                out[i] = 0;
                continue;
            }
            if (interp != SndInterp::Gauss)
            {
                const int32_t pcm = sndInterpolate(interp, history, wide[core][index], voice.counter + kPitchStep, pitch);
                out[i] = scale16(std::clamp(pcm, -kSndHdVoiceBound, kSndHdVoiceBound), voice.envelope >> 16);
                continue;
            }
            const auto &weights = table[std::min((voice.counter + kPitchStep) >> 4, 255)];
            const int32_t pcm = scale16(history[0], weights[0]) + scale16(history[1], weights[1]) +
                                scale16(history[2], weights[2]) + scale16(history[3], weights[3]);
            out[i] = scale16(saturate(pcm), voice.envelope >> 16);
        }
    }

    std::array<int32_t, 2> SndEngine::reverbFrame(uint32_t core, const std::array<int32_t, 2> &wet)
    {
        static constexpr std::array<int16_t, 39> kFir = {
            -1, 0, 2, 0, -10, 0, 35, 0, -103, 0, 266, 0, -616, 0, 1332, 0, -2960, 0, 10246, 16384,
            10246, 0, -2960, 0, 1332, 0, -616, 0, 266, 0, -103, 0, 35, 0, -10, 0, 2, 0, -1,
        };
        constexpr uint32_t kHistMask = 63u;
        Reverb &rv = reverb[core];
        const uint32_t pos = static_cast<uint32_t>(rv.frame++ & kHistMask);
        rv.in[0][pos] = static_cast<int16_t>(wet[0]);
        rv.in[1][pos] = static_cast<int16_t>(wet[1]);

        auto firEven = [&](const std::array<int16_t, 64> &h) -> int32_t
        {
            int32_t acc = 0;
            for (uint32_t k = 0u; k < 19u; k += 2u)
                acc += kFir[k] * (static_cast<int32_t>(h[(pos - k) & kHistMask]) + h[(pos - 38u + k) & kHistMask]);
            return acc;
        };

        std::array<int32_t, 2> out{};
        if ((pos & 1u) == 0u)
        {
            rv.out[0][pos] = 0;
            rv.out[1][pos] = 0;
            out[0] = rv.out[0][(pos - 19u) & kHistMask];
            out[1] = rv.out[1][(pos - 19u) & kHistMask];
            return out;
        }

        std::array<int32_t, 2> in{};
        for (uint32_t ch = 0u; ch < 2u; ++ch)
            in[ch] = saturate((firEven(rv.in[ch]) + 0x4000 * rv.in[ch][(pos - 19u) & kHistMask]) >> 15);

        const uint32_t base = core * kCoreStride;
        auto pair = [&](uint32_t offset) -> uint32_t
        { return ((static_cast<uint32_t>(reg(base + offset)) & 0xFu) << 16u) | reg(base + offset + 2u); };
        const uint32_t esa = pair(0x2E0u);
        const uint32_t end = ((static_cast<uint32_t>(reg(base + 0x33Cu)) & 0xFu) << 16u) | 0xFFFFu;
        std::array<int32_t, 2> step{};
        if (esa <= end)
        {
            const uint32_t size = end - esa + 1u;
            if (rv.current < esa || rv.current > end)
                rv.current = esa;
            const uint32_t rel = rv.current - esa;
            const bool write = (reg(base + 0x19Au) & 0x80u) != 0u;
            const uint32_t shared = kSharedBase + core * 0x28u;
            auto vol = [&](uint32_t offset) -> int32_t { return static_cast<int16_t>(reg(shared + offset)); };
            const int32_t vIIR = vol(0x14u), vC1 = vol(0x16u), vC2 = vol(0x18u), vC3 = vol(0x1Au), vC4 = vol(0x1Cu);
            const int32_t vWALL = vol(0x1Eu), vAPF1 = vol(0x20u), vAPF2 = vol(0x22u);
            const std::array<int32_t, 2> vIN = {vol(0x24u), vol(0x26u)};
            auto areg = [&](uint32_t index) -> int64_t { return static_cast<int64_t>(pair(0x2E4u + 4u * index)); };
            auto addr = [&](int64_t offset) -> uint32_t
            {
                int64_t a = (static_cast<int64_t>(rel) + offset) % static_cast<int64_t>(size);
                if (a < 0)
                    a += size;
                return (esa + static_cast<uint32_t>(a)) & kAddressMask;
            };
            auto rd = [&](int64_t offset) -> int32_t { return static_cast<int16_t>(ram[addr(offset)]); };
            auto wr = [&](int64_t offset, int32_t value) { ram[addr(offset)] = static_cast<uint16_t>(saturate(value)); };
            const int64_t apf1Size = areg(0), apf2Size = areg(1);
            if (write)
            {
                for (uint32_t ch = 0u; ch < 2u; ++ch)
                {
                    const int32_t input = scale(vIN[ch], in[ch]);
                    const int64_t sameDst = areg(2u + ch), sameSrc = areg(8u + ch);
                    int32_t prev = rd(sameDst - 1);
                    int32_t t = saturate(input + scale(rd(sameSrc), vWALL) - prev);
                    wr(sameDst, scale(t, vIIR) + prev);
                    const int64_t diffDst = areg(10u + ch), diffSrc = areg(ch ? 16u : 17u);
                    prev = rd(diffDst - 1);
                    t = saturate(input + scale(rd(diffSrc), vWALL) - prev);
                    wr(diffDst, scale(t, vIIR) + prev);
                }
            }
            for (uint32_t ch = 0u; ch < 2u; ++ch)
            {
                int32_t o = scale(vC1, rd(areg(4u + ch))) + scale(vC2, rd(areg(6u + ch))) + scale(vC3, rd(areg(12u + ch))) +
                            scale(vC4, rd(areg(14u + ch)));
                o = saturate(o);
                const int64_t apf1Dst = areg(18u + ch);
                int32_t a = rd(apf1Dst - apf1Size);
                o = saturate(o - scale(vAPF1, a));
                if (write)
                    wr(apf1Dst, o);
                o = saturate(scale(o, vAPF1) + a);
                const int64_t apf2Dst = areg(20u + ch);
                a = rd(apf2Dst - apf2Size);
                o = saturate(o - scale(vAPF2, a));
                if (write)
                    wr(apf2Dst, o);
                o = saturate(scale(o, vAPF2) + a);
                step[ch] = o;
            }
            rv.current = rv.current + 1u > end ? esa : rv.current + 1u;
        }
        rv.out[0][pos] = static_cast<int16_t>(step[0]);
        rv.out[1][pos] = static_cast<int16_t>(step[1]);
        for (uint32_t ch = 0u; ch < 2u; ++ch)
            out[ch] = saturate(firEven(rv.out[ch]) >> 14);
        return out;
    }

    // Voices read SPU2 RAM and the reverb unit writes its work area there. A block renders each voice ahead of the mix,
    // so a voice reading the work area while the reverb writes it would see other data than IopSpu2's sample-by-sample
    // order gives it: such a block (rare, never seen in the game) is rendered in that order instead.
    bool SndEngine::voicesReadReverbArea(size_t frames) const
    {
        if (!reverbEnabled())
            return false;
        std::array<std::array<uint32_t, 2>, kCores> areas{};
        uint32_t count = 0u;
        for (uint32_t core = 0u; core < kCores; ++core)
        {
            const uint32_t base = core * kCoreStride;
            if (!(reg(base + 0x19Au) & 0x80u))
                continue;
            const uint32_t esa = ((static_cast<uint32_t>(reg(base + 0x2E0u)) & 0xFu) << 16u) | reg(base + 0x2E2u);
            const uint32_t end = ((static_cast<uint32_t>(reg(base + 0x33Cu)) & 0xFu) << 16u) | 0xFFFFu;
            if (esa <= end)
                areas[count++] = {esa, end};
        }
        if (count == 0u)
            return false;
        auto hits = [&](uint32_t start, uint32_t span)
        {
            for (uint32_t i = 0u; i < count; ++i)
            {
                const uint32_t last = start + span - 1u;
                if (last <= kAddressMask)
                {
                    if (start <= areas[i][1] && last >= areas[i][0])
                        return true;
                }
                else if (start <= areas[i][1] || (last & kAddressMask) >= areas[i][0])
                    return true;
            }
            return false;
        };
        for (uint32_t core = 0u; core < kCores; ++core)
            for (uint32_t index = 0u; index < kVoices; ++index)
            {
                const Voice &voice = voices[core][index];
                const uint32_t pitch = std::min<uint32_t>(reg(core * kCoreStride + index * 0x10u + 4u), kMaxPitch);
                if (voice.phase == kPhaseOff && pitch == 0u)
                    continue;
                const uint32_t span = static_cast<uint32_t>((pitch * frames) / (kPitchStep * kSamplesPerBlock) + 2u) * 8u;
                if (hits(voice.nextA & ~7u & kAddressMask, span) || hits(voice.loopStartA & kAddressMask, span))
                    return true;
            }
        return false;
    }

    void SndEngine::prepareLevels(std::array<CoreMix, kCores> &mix) const
    {
        for (uint32_t core = 0u; core < kCores; ++core)
        {
            CoreMix &m = mix[core];
            const uint32_t base = core * kCoreStride;
            m.mixer = reg(base + 0x198u);
            const uint32_t shared = kSharedBase + core * 0x28u;
            for (uint32_t ch = 0u; ch < 2u; ++ch)
            {
                m.admaVol[ch] = static_cast<int16_t>(reg(shared + 0x0Cu + ch * 2u));
                m.extVol[ch] = static_cast<int16_t>(reg(shared + 8u + ch * 2u));
                m.reverbVol[ch] = static_cast<int16_t>(reg(shared + 4u + ch * 2u));
                m.master[ch] = volume(reg(shared + ch * 2u));
            }
            m.enabled = (reg(base + 0x19Au) & 0x4000u) != 0u;
        }
    }

    void SndEngine::prepareMix(std::array<CoreMix, kCores> &mix) const
    {
        prepareLevels(mix);
        for (uint32_t core = 0u; core < kCores; ++core)
        {
            CoreMix &m = mix[core];
            const uint32_t base = core * kCoreStride;
            m.leftMask = reg(base + 0x188u) | (static_cast<uint32_t>(reg(base + 0x18Au)) << 16u);
            m.leftWetMask = reg(base + 0x18Cu) | (static_cast<uint32_t>(reg(base + 0x18Eu)) << 16u);
            m.rightMask = reg(base + 0x190u) | (static_cast<uint32_t>(reg(base + 0x192u)) << 16u);
            m.rightWetMask = reg(base + 0x194u) | (static_cast<uint32_t>(reg(base + 0x196u)) << 16u);
            for (uint32_t voice = 0u; voice < kVoices; ++voice)
            {
                const uint32_t params = base + voice * 0x10u;
                m.volLeft[voice] = volume(reg(params));
                m.volRight[voice] = volume(reg(params + 2u));
            }
            // MMIX: voice dry (0x800/0x400) and wet (0x200/0x100) per side.
            const bool leftPath = (m.mixer & 0xA00u) != 0u;
            const bool rightPath = (m.mixer & 0x500u) != 0u;
            for (uint32_t voice = 0u; voice < kVoices; ++voice)
            {
                const uint32_t bit = 1u << voice;
                const bool left = leftPath && m.volLeft[voice] != 0 && ((m.leftMask | m.leftWetMask) & bit) != 0u;
                const bool right = rightPath && m.volRight[voice] != 0 && ((m.rightMask | m.rightWetMask) & bit) != 0u;
                m.audible[voice] = left || right;
            }
        }
    }

    // One output frame of a core (IopSpu2::mixCore): its voices' samples of `frame`, the ADMA input, the external input
    // (core 1: core 0's output), the reverb unit and the master volume.
    std::array<int32_t, 2> SndEngine::mixCore(uint32_t core, const CoreMix &m, size_t frame,
                                              const std::array<int32_t, 2> &external)
    {
        std::array<int32_t, 2> out{};
        std::array<int32_t, 2> voiceWet{};
        // audio-vol-1214: Music / Effects volume per voice (by its start address), before the dry and wet sums so
        // the reverb send follows; skipped while both are at unity (the default output stays the same).
        namespace vol = ps2x::audio_volume;
        const int32_t musicGain = vol::gain(vol::Music), effectsGain = vol::gain(vol::Effects);
        const bool voiceGain = musicGain != vol::kUnity || effectsGain != vol::kUnity;
        for (uint32_t index = 0u; index < kVoices; ++index)
        {
            if (!m_voiceActive[core][index])
                continue;
            int32_t sample = m_voiceOut[core][index][frame];
            if (sample == 0)
                continue;
            if (voiceGain)
            {
                const uint32_t start = voices[core][index].startA;
                const int32_t g = (start >= vol::kMusicBankStart && start < vol::kMusicBankEnd) ? musicGain : effectsGain;
                if (g != vol::kUnity)
                {
                    sample = vol::scale(sample, g);
                    if (sample == 0)
                        continue;
                }
            }
            const int32_t left = scale16(sample, m.volLeft[index]);
            const int32_t right = scale16(sample, m.volRight[index]);
            const uint32_t bit = 1u << index;
            if (m.leftMask & bit)
                out[0] += left;
            if (m.rightMask & bit)
                out[1] += right;
            if (m.leftWetMask & bit)
                voiceWet[0] += left;
            if (m.rightWetMask & bit)
                voiceWet[1] += right;
        }
        std::array<int32_t, 2> input = admaSample(core);
        if (core == 0u && vol::g_criDriver.load(std::memory_order_relaxed) && musicGain != vol::kUnity)
            for (int32_t &x : input)
                x = vol::scale(x, musicGain); // TOA_CRI_AUDIO=cri: CRI's whole mix (music + voices) follows Music
        std::array<int32_t, 2> dry{};
        std::array<int32_t, 2> wet{};
        for (uint32_t ch = 0u; ch < 2u; ++ch)
        {
            const int32_t adma = scale(input[ch], m.admaVol[ch]);
            const int32_t ext = scale(external[ch], m.extVol[ch]);
            if (m.mixer & (0x800u >> ch))
                dry[ch] += m_headroom ? out[ch] : saturate(out[ch]);
            if (m.mixer & (0x80u >> ch))
                dry[ch] += adma;
            if (m.mixer & (0x08u >> ch))
                dry[ch] += ext;
            if (m.mixer & (0x200u >> ch))
                wet[ch] += saturate(voiceWet[ch]);
            if (m.mixer & (0x20u >> ch))
                wet[ch] += adma;
            if (m.mixer & (0x02u >> ch))
                wet[ch] += ext;
            wet[ch] = saturate(wet[ch]);
        }
        const std::array<int32_t, 2> echo = reverbEnabled() ? reverbFrame(core, wet) : std::array<int32_t, 2>{};
        for (uint32_t ch = 0u; ch < 2u; ++ch)
        {
            const int32_t mixed = (m_headroom ? dry[ch] : saturate(dry[ch])) + scale(echo[ch], m.reverbVol[ch]);
            out[ch] = m.enabled ? scale(m_headroom ? mixed : saturate(mixed), m.master[ch]) : 0;
        }
        return out;
    }

    // PS2X_CRI_REALTIME: core 0 ADMA in -> core 0 dry -> core 0 master -> core 1 external in -> core 1 dry -> core 1
    // master (mixCore's chain), per side, as a factor; the reverb routes of that input only flagged.
    template <typename Mix>
    void publishAdmaGain(const Mix &mix)
    {
        bool reverb = false;
        for (uint32_t ch = 0u; ch < 2u; ++ch)
        {
            const auto &c0 = mix[0];
            const auto &c1 = mix[1];
            double g = 1.0;
            g *= (c0.mixer & (0x80u >> ch)) ? static_cast<double>(c0.admaVol[ch]) / 32768.0 : 0.0;
            g *= c0.enabled ? static_cast<double>(c0.master[ch]) / 32768.0 : 0.0;
            g *= (c1.mixer & (0x08u >> ch)) ? static_cast<double>(c1.extVol[ch]) / 32768.0 : 0.0;
            g *= c1.enabled ? static_cast<double>(c1.master[ch]) / 32768.0 : 0.0;
            g_admaGain[ch].store(static_cast<float>(g), std::memory_order_relaxed);
            reverb = reverb || (c0.mixer & (0x20u >> ch)) || (c1.mixer & (0x02u >> ch));
        }
        g_admaReverb.store(reverb, std::memory_order_relaxed);
        g_admaGainKnown.store(true, std::memory_order_release);
    }

    void SndEngine::publishGain()
    {
        if (!gainStale)
            return;
        std::array<CoreMix, kCores> mix{};
        prepareLevels(mix);
        publishAdmaGain(mix);
        gainStale = false;
    }

    bool SndEngine::quietMix() noexcept { return g_quietMix.load(std::memory_order_relaxed); }

    // ---- The block-wise mix (PS2X_SPU2_FASTMIX, spumix-1225) ----
    // The same arithmetic as renderVoice / mixCore / reverbFrame / SpuLimiter::process, ordered so that what cannot change
    // inside a block is worked out once: a voice that is off only follows its block headers, an envelope runs in segments of
    // one rate, the interpolation reads its 16 samples from one plain array, the reverb's addresses are wrapped by a
    // subtraction. render() falls back to the plain loops wherever that order could be seen (see renderFast).
    namespace
    {
        // The sinc16 bank in 16 bits. Usable only if every weight, and every step between two rows times the blend, fits.
        struct SincBank16
        {
            bool usable = false;
            uint32_t shift = 15u;
            std::vector<int16_t> weights;
        };

        const SincBank16 &sincBank16()
        {
            static const SincBank16 narrow = []
            {
                const SincBank &bank = sincBank(SndInterp::Sinc16);
                SincBank16 out;
                out.shift = bank.shift;
                out.usable = bank.taps == 16u;
                out.weights.resize(bank.weights.size());
                for (size_t i = 0u; i < bank.weights.size(); ++i)
                {
                    const int32_t w = bank.weights[i];
                    out.usable = out.usable && w > -32768 && w < 32768;
                    if ((i / bank.taps) % kSincRows + 1u < kSincRows)
                        out.usable = out.usable && std::abs(bank.weights[i + bank.taps] - w) * 15 < 32768;
                    out.weights[i] = static_cast<int16_t>(w);
                }
                return out;
            }();
            return narrow;
        }

        // sincDot<16>: rows w and w + 16 blended by blend / 16, times x.
        inline int32_t sincDot16(const int16_t *w, const int16_t *x, int32_t blend)
        {
#ifdef SND_FAST_SSE2
            const __m128i b = _mm_set1_epi16(static_cast<int16_t>(blend));
            const auto half = [&](size_t at)
            {
                const __m128i w0 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(w + at));
                const __m128i w1 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(w + 16 + at));
                const __m128i step = _mm_srai_epi16(_mm_mullo_epi16(_mm_sub_epi16(w1, w0), b), 4);
                return _mm_madd_epi16(_mm_add_epi16(w0, step), _mm_loadu_si128(reinterpret_cast<const __m128i *>(x + at)));
            };
            __m128i sum = _mm_add_epi32(half(0u), half(8u));
            sum = _mm_add_epi32(sum, _mm_shuffle_epi32(sum, 0x4E));
            sum = _mm_add_epi32(sum, _mm_shuffle_epi32(sum, 0xB1));
            return _mm_cvtsi128_si32(sum);
#else
            int32_t acc = 0;
            for (uint32_t k = 0u; k < 16u; ++k)
                acc += (w[k] + (((w[k + 16u] - w[k]) * blend) >> 4)) * x[k];
            return acc;
#endif
        }

        // The even taps of the reverb's half-band filter over 20 samples two frames apart (it is symmetric).
        inline int32_t halfBand(const int16_t *x)
        {
            alignas(16) static constexpr int16_t kTaps[20] = {-1, 2, -10, 35, -103, 266, -616, 1332, -2960, 10246,
                                                              10246, -2960, 1332, -616, 266, -103, 35, -10, 2, -1};
#ifdef SND_FAST_SSE2
            const auto part = [&](size_t at)
            { return _mm_madd_epi16(_mm_load_si128(reinterpret_cast<const __m128i *>(kTaps + at)), _mm_loadu_si128(reinterpret_cast<const __m128i *>(x + at))); };
            __m128i sum = _mm_add_epi32(part(0u), part(8u));
            sum = _mm_add_epi32(sum, _mm_madd_epi16(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(kTaps + 16)),
                                                    _mm_loadl_epi64(reinterpret_cast<const __m128i *>(x + 16))));
            sum = _mm_add_epi32(sum, _mm_shuffle_epi32(sum, 0x4E));
            sum = _mm_add_epi32(sum, _mm_shuffle_epi32(sum, 0xB1));
            return _mm_cvtsi128_si32(sum);
#else
            int32_t acc = 0;
            for (uint32_t k = 0u; k < 20u; ++k)
                acc += kTaps[k] * x[k];
            return acc;
#endif
        }

        // scale() in 32-bit steps, for |sample| < 2^30 and a 16-bit gain: (h * 2^15 + l) * g >> 15 = h * g + (l * g >> 15).
        inline int32_t scaleWide(int32_t sample, int32_t gain)
        {
            return (sample >> 15) * gain + (((sample & 0x7FFF) * gain) >> 15);
        }

        // stepEnvelope for `frames` frames: the envelope after each frame into `env`. Returns the frames before the one in
        // which the voice went off (all of them if it did not). Only for a voice that is on, with an envelope >= 0.
        size_t runEnvelope(SndEngine::Voice &voice, uint16_t adsr1, uint16_t adsr2, int32_t *env, size_t frames)
        {
            const bool attackExp = (adsr1 & 0x8000u) != 0u;
            const int32_t attackRate = ((adsr1 >> 8) & 0x7F) ^ 0x7F;
            const int32_t decayRate = (((adsr1 >> 4) & 0xF) ^ 0x1F) * 4;
            const int32_t sustainLevel = adsr1 & 0xF;
            const bool sustainExp = (adsr2 & 0x8000u) != 0u;
            const bool sustainDown = (adsr2 & 0x4000u) != 0u;
            const int32_t sustainRate = ((adsr2 >> 6) & 0x7F) ^ 0x7F;
            const bool releaseExp = (adsr2 & 0x20u) != 0u;
            const int32_t releaseRate = ((adsr2 & 0x1F) ^ 0x1F) * 4;
            constexpr int64_t kKnee = 0x60000000;
            size_t i = 0u;
            int64_t value = voice.envelope;
            // `rate` per frame until the value has reached `stop` (at least one frame); the frames done.
            const auto up = [&](int64_t rate, int64_t stop)
            {
                const size_t rest = frames - i;
                const size_t n = value >= stop ? 1u : rate == 0 ? rest : static_cast<size_t>(std::min<int64_t>((stop - value + rate - 1) / rate, static_cast<int64_t>(rest)));
                const uint32_t v = static_cast<uint32_t>(value), r = static_cast<uint32_t>(rate);
                for (size_t k = 0u; k < n; ++k)
                    env[i + k] = static_cast<int32_t>(v + r * static_cast<uint32_t>(k + 1u));
                value += rate * static_cast<int64_t>(n);
                i += n;
            };
            const auto down = [&](int64_t rate, int64_t stop)
            {
                const size_t rest = frames - i;
                const size_t n = value <= stop ? 1u : rate == 0 ? rest : static_cast<size_t>(std::min<int64_t>((value - stop + rate - 1) / rate, static_cast<int64_t>(rest)));
                const uint32_t v = static_cast<uint32_t>(value), r = static_cast<uint32_t>(rate);
                for (size_t k = 0u; k < n; ++k)
                    env[i + k] = static_cast<int32_t>(v - r * static_cast<uint32_t>(k + 1u));
                value -= rate * static_cast<int64_t>(n);
                i += n;
            };
            while (i < frames)
            {
                const int32_t expOffset = kInverseExpOffsets[(value >> 28) & 7];
                const int64_t segment = (value >> 28 << 28) - 1; // below it the exponential offset is another one
                switch (voice.phase)
                {
                case kPhaseAttack:
                    if (value >= kEnvelopeMax)
                    {
                        voice.phase = kPhaseDecay;
                        env[i++] = static_cast<int32_t>(value);
                        break;
                    }
                    up(envelopeRate(attackRate - ((attackExp && value >= kKnee) ? 0x18 : 0x10)), attackExp && value < kKnee ? kKnee : kEnvelopeMax);
                    if (value >= kEnvelopeMax)
                    {
                        value = kEnvelopeMax;
                        env[i - 1u] = static_cast<int32_t>(value);
                        voice.phase = kPhaseDecay;
                    }
                    break;
                case kPhaseDecay:
                {
                    const int64_t level = sustainLevel == 0xF ? kEnvelopeMax : (static_cast<int64_t>(sustainLevel) + 1) << 27;
                    down(envelopeRate(decayRate - 0x18 + expOffset), std::max(level, segment));
                    if (value <= level)
                    {
                        value = std::max<int64_t>(value, 0);
                        env[i - 1u] = static_cast<int32_t>(value);
                        voice.phase = kPhaseSustain;
                    }
                    break;
                }
                case kPhaseSustain:
                    if (sustainDown)
                    {
                        down(sustainExp ? envelopeRate(sustainRate - 0x1B + expOffset) : envelopeRate(sustainRate - 0xF),
                             sustainExp ? std::max<int64_t>(segment, 0) : 0);
                        if (value <= 0)
                        {
                            value = 0;
                            env[i - 1u] = 0;
                            voice.phase = kPhaseSustainEnd;
                        }
                    }
                    else
                    {
                        up(envelopeRate(sustainRate - ((sustainExp && value >= kKnee) ? 0x18 : 0x10)), sustainExp && value < kKnee ? kKnee : kEnvelopeMax);
                        if (value >= kEnvelopeMax)
                        {
                            value = kEnvelopeMax;
                            env[i - 1u] = static_cast<int32_t>(value);
                            voice.phase = kPhaseSustainEnd;
                        }
                    }
                    break;
                case kPhaseSustainEnd:
                    value = sustainDown ? 0 : kEnvelopeMax;
                    std::fill(env + i, env + frames, static_cast<int32_t>(value));
                    i = frames;
                    break;
                default: // release
                    down(releaseExp ? envelopeRate(releaseRate - 0x18 + expOffset) : envelopeRate(releaseRate - 0xC),
                         releaseExp ? std::max<int64_t>(segment, 0) : 0);
                    if (value <= 0)
                    {
                        voice.envelope = 0;
                        voice.phase = kPhaseOff;
                        return i - 1u;
                    }
                    break;
                }
            }
            voice.envelope = static_cast<int32_t>(value);
            return frames;
        }
    }

    namespace
    {
        constexpr uint32_t kSamplesPerBlock = SndEngine::kSamplesPerBlock;

        // `steps` source samples of a voice (stepAddress as often), block by block, its end flag into `ended`. `enter`
        // is called with every block the voice enters, `take` with every run of samples (their number, the first one's
        // index in the block). With `on` it returns early if the voice ends there (the steps done).
        template <typename Enter, typename Take>
        uint32_t walkBlocks(const uint16_t *ram, SndEngine::Voice &voice, bool &ended, uint32_t steps, bool on, Enter enter, Take take)
        {
            uint32_t done = 0u;
            while (done < steps)
            {
                if (voice.sampleIndex >= kSamplesPerBlock)
                {
                    const uint32_t block = voice.nextA & ~7u & kAddressMask;
                    enter(block);
                    voice.loopFlags = static_cast<uint8_t>(ram[block] >> 8);
                    if ((voice.loopFlags & kLoopStart) && !voice.manualLoop)
                        voice.loopStartA = block;
                    voice.sampleIndex = 0u;
                    voice.nextA = (block + 1u) & kAddressMask;
                }
                const uint32_t n = std::min(kSamplesPerBlock - voice.sampleIndex, steps - done);
                take(done, voice.sampleIndex, n);
                const uint32_t next = voice.sampleIndex + n;
                voice.nextA = (voice.nextA + (next >> 2u) - (voice.sampleIndex >> 2u)) & kAddressMask;
                voice.sampleIndex = next;
                done += n;
                if (next != kSamplesPerBlock || !(voice.loopFlags & kLoopEnd))
                    continue;
                ended = true;
                voice.nextA = voice.loopStartA;
                if (!(voice.loopFlags & kLoopRepeat))
                {
                    voice.envelope = 0;
                    voice.phase = kPhaseOff;
                    if (on)
                        return done;
                }
            }
            return done;
        }

        // What walkBlocks and runEnvelope take. Only a state from outside is anything else: the plain loop takes that.
        bool regularVoice(const SndEngine::Voice &voice)
        {
            return voice.counter > -kPitchStep && voice.counter <= 0 && voice.envelope >= 0 && voice.phase <= kPhaseRelease &&
                   (voice.sampleIndex == kSamplesPerBlock ||
                    (voice.sampleIndex < kSamplesPerBlock && (voice.nextA & 7u) == 1u + (voice.sampleIndex >> 2u)));
        }

        // Source samples stepped after `frames` frames from `counter` on.
        uint32_t stepsAfter(int32_t counter, int32_t pitch, size_t frames)
        {
            return static_cast<uint32_t>((counter + pitch * static_cast<int32_t>(frames) + kPitchStep - 1) >> 12);
        }
    }

    // With `samples` the voice is on: its blocks are decoded, their samples stored there.
    uint32_t SndEngine::stepBlocks(uint32_t core, uint32_t index, uint32_t steps, int16_t *samples)
    {
        Voice &voice = voices[core][index];
        bool ended = false;
        const uint32_t done = samples
                                  ? walkBlocks(ram.data(), voice, ended, steps, true, [&](uint32_t block) { decodeBlock(core, index, block); },
                                               [&](uint32_t at, uint32_t first, uint32_t n)
                                               { std::memcpy(samples + at, decoders[core][index].pcm.data() + first, n * sizeof(int16_t)); })
                                  : walkBlocks(ram.data(), voice, ended, steps, false, [](uint32_t) {}, [](uint32_t, uint32_t, uint32_t) {});
        if (ended)
            endx[core] |= 1u << index;
        return done;
    }

    // The voice as it will be after `frames` more frames, on a copy. False: only rendering can tell (a block the voice
    // enters lies where a reverb writes, or the state is not a regular one).
    bool SndEngine::runAhead(uint32_t core, uint32_t index, size_t frames, Voice &voice, bool &ended) const
    {
        voice = voices[core][index];
        const uint32_t params = core * kCoreStride + index * 0x10u;
        const int32_t pitch = std::min<int32_t>(reg(params + 4u), kMaxPitch);
        if (voice.phase == kPhaseOff && pitch == 0)
            return true;
        if (!regularVoice(voice))
            return false;
        if (voice.phase != kPhaseOff)
        {
            std::array<int32_t, kMaxFrames> envelope;
            (void)runEnvelope(voice, reg(params + 6u), reg(params + 8u), envelope.data(), frames);
        }
        bool written = false;
        walkBlocks(ram.data(), voice, ended, stepsAfter(voice.counter, pitch, frames), false, [&](uint32_t block) { written = written || reverbWrites(block); },
                   [](uint32_t, uint32_t, uint32_t) {});
        return !written;
    }

    // Whether a core's reverb may write the flags of the block at `block` (its first word, all that runAhead reads of it).
    bool SndEngine::reverbWrites(uint32_t block) const
    {
        for (uint32_t core = 0u; core < kCores; ++core)
        {
            const uint32_t base = core * kCoreStride;
            const uint32_t esa = ((static_cast<uint32_t>(reg(base + 0x2E0u)) & 0xFu) << 16u) | reg(base + 0x2E2u);
            const uint32_t end = ((static_cast<uint32_t>(reg(base + 0x33Cu)) & 0xFu) << 16u) | 0xFFFFu;
            if ((reg(base + 0x19Au) & 0x80u) != 0u && block >= esa && block <= end)
                return true;
        }
        return false;
    }

    // Rendering changes four kinds of registers: a voice's envelope, its loop start and next address, a core's end flags.
    bool SndEngine::readAhead(uint32_t offset, size_t frames, uint16_t &value) const
    {
        offset &= 0x7FEu;
        const uint32_t core = offset / kCoreStride;
        const uint32_t local = offset % kCoreStride;
        const bool ofCore = offset < kSharedBase;
        const bool envelope = ofCore && local < kVoiceParamsEnd && ((local & 0xFu) >> 1u) == kParamEnvelope && (local >> 4u) < kVoices;
        const bool address = ofCore && local >= kVoiceAddressBase && local < kVoiceAddressEnd;
        const bool ends = ofCore && (local == kEndFlags0 || local == kEndFlags1);
        if (!envelope && !address && !ends)
        {
            value = read(offset);
            return true;
        }
        if (frames > kMaxFrames)
            return false;
        Voice voice;
        if (ends)
        {
            uint32_t flags = endx[core];
            for (uint32_t index = 0u; index < kVoices; ++index)
            {
                bool ended = false;
                if (!runAhead(core, index, frames, voice, ended))
                    return false;
                flags |= (ended ? 1u : 0u) << index;
            }
            value = static_cast<uint16_t>(local == kEndFlags0 ? flags : flags >> 16);
            return true;
        }
        bool ended = false;
        if (!runAhead(core, envelope ? local >> 4u : (local - kVoiceAddressBase) / kVoiceAddressStride, frames, voice, ended))
            return false;
        value = envelope ? static_cast<uint16_t>(std::max(voice.envelope, 0) >> 16) : voiceAddress(voice, (local - kVoiceAddressBase) % kVoiceAddressStride);
        return true;
    }

    // renderVoice and the voice's part of mixCore: its samples into the core's dry and wet sums.
    void SndEngine::mixVoiceFast(uint32_t core, uint32_t index, const CoreMix &m, size_t frames)
    {
        Voice &voice = voices[core][index];
        const uint32_t params = core * kCoreStride + index * 0x10u;
        const int32_t pitch = std::min<int32_t>(reg(params + 4u), kMaxPitch);
        if (voice.phase == kPhaseOff && pitch == 0)
            return;
        const bool audible = m.audible[index];
        FastBuffers &f = m_fast;
        int32_t *const out = f.sample.data();
        size_t sounding = 0u; // the frames before the voice went off
        if (!regularVoice(voice))
        {
            renderVoice(core, index, out, frames, audible);
            sounding = frames;
        }
        else
        {
            const int32_t start = voice.counter;
            const uint32_t steps = stepsAfter(start, pitch, frames);
            voice.counter = start + pitch * static_cast<int32_t>(frames) - static_cast<int32_t>(steps) * kPitchStep;
            uint32_t done = 0u;
            if (voice.phase != kPhaseOff)
            {
                sounding = runEnvelope(voice, reg(params + 6u), reg(params + 8u), f.envelope.data(), frames);
                SndWideHistory &window = wide[core][index];
                int16_t *const source = f.source.data();
                std::memcpy(source, window.window(), 16u * sizeof(int16_t));
                const uint32_t wanted = stepsAfter(start, pitch, sounding);
                const uint8_t phase = voice.phase; // stepBlocks turns the voice off where its sample ends
                voice.phase = kPhaseAttack;
                done = stepBlocks(core, index, wanted, source + 16u);
                if (voice.phase == kPhaseOff) // in the frame of the last step
                    while (sounding != 0u && stepsAfter(start, pitch, sounding) >= done)
                        --sounding;
                else
                    voice.phase = phase;
                if (done != 0u)
                {
                    Decoder &decoder = decoders[core][index];
                    auto &history = interpolation[core][index];
                    const int16_t *const last = source + 16u + done - 1u;
                    decoder.previous = done > 1u ? last[-1] : decoder.current;
                    decoder.current = last[0];
                    const uint32_t kept = done < 4u ? 4u - done : 0u;
                    for (uint32_t k = 0u; k < kept; ++k)
                        history[k] = history[k + done];
                    for (uint32_t k = kept; k < 4u; ++k)
                        history[k] = last[static_cast<ptrdiff_t>(k) - 3];
                    window.pos = (window.pos + done) % SndWideHistory::kTaps;
                    for (uint32_t k = 0u; k < SndWideHistory::kTaps; ++k)
                    {
                        const uint32_t at = (window.pos + k) % SndWideHistory::kTaps;
                        window.ring[at] = window.ring[at + SndWideHistory::kTaps] = source[done + k];
                    }
                }
                if (audible)
                {
                    const SincBank16 &bank = sincBank16();
                    const uint32_t bucket = pitch <= 0x1000 ? 0u : std::min<uint32_t>((static_cast<uint32_t>(pitch) - 0x1000u + 0x3FFu) >> 10u, kSincBuckets - 1u);
                    const int16_t *const rows = bank.weights.data() + size_t{bucket} * kSincRows * 16u;
                    const uint32_t shift = bank.shift;
                    const int32_t half = 1 << (shift - 1u);
                    int32_t at = start + kPitchStep - 1;
                    for (size_t i = 0u; i < sounding; ++i)
                    {
                        at += pitch;
                        const int32_t position = (at & (kPitchStep - 1)) + 1; // counter + one step, 1..4096
                        const int32_t pcm = (sincDot16(rows + static_cast<size_t>(position >> 4) * 16u, source + (at >> 12), position & 15) + half) >> shift;
                        out[i] = scale16(std::clamp(pcm, -kSndHdVoiceBound, kSndHdVoiceBound), f.envelope[i] >> 16);
                    }
                }
            }
            if (done < steps)
                stepBlocks(core, index, steps - done, nullptr);
        }
        if (!audible || sounding == 0u)
            return;
        // audio-vol-1214, as in mixCore.
        namespace vol = ps2x::audio_volume;
        const int32_t g = voice.startA >= vol::kMusicBankStart && voice.startA < vol::kMusicBankEnd ? vol::gain(vol::Music) : vol::gain(vol::Effects);
        if (g != vol::kUnity)
            for (size_t i = 0u; i < sounding; ++i)
                out[i] = vol::scale(out[i], g);
        const uint32_t bit = 1u << index;
        const auto add = [&](std::array<int32_t, kMaxFrames> &sum, int32_t gain)
        {
            for (size_t i = 0u; i < sounding; ++i)
                sum[i] += scale16(out[i], gain);
        };
        if ((m.leftMask & bit) && m.volLeft[index] != 0)
            add(f.dry[0], m.volLeft[index]);
        if ((m.rightMask & bit) && m.volRight[index] != 0)
            add(f.dry[1], m.volRight[index]);
        if ((m.leftWetMask & bit) && m.volLeft[index] != 0)
            add(f.wet[0], m.volLeft[index]);
        if ((m.rightWetMask & bit) && m.volRight[index] != 0)
            add(f.wet[1], m.volRight[index]);
    }

    // reverbFrame for a block: m_fast.wet (saturated) in, m_fast.echo out.
    void SndEngine::reverbBlock(uint32_t core, size_t frames)
    {
        constexpr uint32_t kHistMask = 63u;
        constexpr uint32_t kBefore = 32u; // samples kept of either parity
        Reverb &rv = reverb[core];
        FastBuffers &f = m_fast;
        const uint64_t first = rv.frame;
        const uint32_t parity = static_cast<uint32_t>(first & 1u);
        // Frame first - 64 + 2k (+ 1 for the other parity) of the histories, oldest first.
        for (uint32_t ch = 0u; ch < 2u; ++ch)
            for (uint32_t k = 0u; k < kBefore; ++k)
            {
                const uint32_t at = static_cast<uint32_t>(first) - 64u + 2u * k;
                f.odd[ch][k] = rv.in[ch][(at + (parity ^ 1u)) & kHistMask];
                f.even[ch][k] = rv.in[ch][(at + parity) & kHistMask];
                f.step[ch][k] = rv.out[ch][(at + (parity ^ 1u)) & kHistMask];
            }
        const uint32_t base = core * kCoreStride;
        auto pair = [&](uint32_t offset) -> uint32_t
        { return ((static_cast<uint32_t>(reg(base + offset)) & 0xFu) << 16u) | reg(base + offset + 2u); };
        const uint32_t esa = pair(0x2E0u);
        const uint32_t end = ((static_cast<uint32_t>(reg(base + 0x33Cu)) & 0xFu) << 16u) | 0xFFFFu;
        const bool area = esa <= end;
        const uint32_t size = area ? end - esa + 1u : 1u;
        const bool write = (reg(base + 0x19Au) & 0x80u) != 0u;
        const uint32_t shared = kSharedBase + core * 0x28u;
        auto vol = [&](uint32_t offset) -> int32_t { return static_cast<int16_t>(reg(shared + offset)); };
        const int32_t vIIR = vol(0x14u), vC1 = vol(0x16u), vC2 = vol(0x18u), vC3 = vol(0x1Au), vC4 = vol(0x1Cu);
        const int32_t vWALL = vol(0x1Eu), vAPF1 = vol(0x20u), vAPF2 = vol(0x22u);
        const std::array<int32_t, 2> vIN = {vol(0x24u), vol(0x26u)};
        // Each address as its distance from the work position, 0..size - 1.
        auto wrap = [&](int64_t offset) -> uint32_t
        {
            const int64_t a = offset % static_cast<int64_t>(size);
            return static_cast<uint32_t>(a < 0 ? a + size : a);
        };
        auto areg = [&](uint32_t index) -> int64_t { return static_cast<int64_t>(pair(0x2E4u + 4u * index)); };
        struct Taps
        {
            uint32_t same, sameBefore, sameSource, diff, diffBefore, diffSource, comb1, comb2, comb3, comb4, apf1, apf1Back, apf2, apf2Back;
        };
        std::array<Taps, 2> taps{};
        for (uint32_t ch = 0u; ch < 2u; ++ch)
            taps[ch] = {wrap(areg(2u + ch)), wrap(areg(2u + ch) - 1), wrap(areg(8u + ch)), wrap(areg(10u + ch)), wrap(areg(10u + ch) - 1),
                        wrap(areg(ch ? 16u : 17u)), wrap(areg(4u + ch)), wrap(areg(6u + ch)), wrap(areg(12u + ch)), wrap(areg(14u + ch)),
                        wrap(areg(18u + ch)), wrap(areg(18u + ch) - areg(0u)), wrap(areg(20u + ch)), wrap(areg(20u + ch) - areg(1u))};
        uint16_t *const memory = ram.data();
        uint32_t rel = 0u;
        auto cell = [&](uint32_t offset) -> uint16_t &
        {
            const uint32_t a = rel + offset;
            return memory[esa + (a >= size ? a - size : a)];
        };
        auto rd = [&](uint32_t offset) -> int32_t { return static_cast<int16_t>(cell(offset)); };
        auto wr = [&](uint32_t offset, int32_t value) { cell(offset) = static_cast<uint16_t>(saturate(value)); };
        // A step is an odd frame. One pass each for the way in, the steps and the way out: a filter that read its 20
        // samples right behind the write of the last one would wait for that write every time.
        const size_t oddAt = parity != 0u ? 0u : 1u, evenAt = 1u - oddAt;
        const size_t steps = (frames + 1u - oddAt) / 2u;
        std::array<std::array<int32_t, kMaxFrames / 2u + 1u>, 2> &in = f.reverbIn;
        for (uint32_t ch = 0u; ch < 2u; ++ch)
        {
            const int32_t *const wet = f.wet[ch].data();
            int16_t *const odd = f.odd[ch].data() + kBefore;
            int16_t *const even = f.even[ch].data() + kBefore;
            for (size_t i = 0u; i < frames; ++i)
                rv.in[ch][(first + i) & kHistMask] = static_cast<int16_t>(wet[i]);
            for (size_t k = 0u; oddAt + 2u * k < frames; ++k)
                odd[k] = static_cast<int16_t>(wet[oddAt + 2u * k]);
            for (size_t k = 0u; evenAt + 2u * k < frames; ++k)
                even[k] = static_cast<int16_t>(wet[evenAt + 2u * k]);
            const int16_t *const centre = even + oddAt - 10; // 19 frames before the step
            for (size_t k = 0u; k < steps; ++k)
                in[ch][k] = saturate((halfBand(odd + k - 19) + 0x4000 * centre[k]) >> 15);
        }
        for (size_t k = 0u; k < steps; ++k)
        {
            std::array<int32_t, 2> step{};
            if (area)
            {
                if (rv.current < esa || rv.current > end)
                    rv.current = esa;
                rel = rv.current - esa;
                if (write)
                    for (uint32_t ch = 0u; ch < 2u; ++ch)
                    {
                        const Taps &t = taps[ch];
                        const int32_t input = scale16(vIN[ch], in[ch][k]);
                        int32_t before = rd(t.sameBefore);
                        int32_t v = saturate(input + scale16(rd(t.sameSource), vWALL) - before);
                        wr(t.same, scale16(v, vIIR) + before);
                        before = rd(t.diffBefore);
                        v = saturate(input + scale16(rd(t.diffSource), vWALL) - before);
                        wr(t.diff, scale16(v, vIIR) + before);
                    }
                for (uint32_t ch = 0u; ch < 2u; ++ch)
                {
                    const Taps &t = taps[ch];
                    int32_t o = saturate(scale16(vC1, rd(t.comb1)) + scale16(vC2, rd(t.comb2)) + scale16(vC3, rd(t.comb3)) + scale16(vC4, rd(t.comb4)));
                    int32_t a = rd(t.apf1Back);
                    o = saturate(o - scale16(vAPF1, a));
                    if (write)
                        wr(t.apf1, o);
                    o = saturate(scale16(o, vAPF1) + a);
                    a = rd(t.apf2Back);
                    o = saturate(o - scale16(vAPF2, a));
                    if (write)
                        wr(t.apf2, o);
                    step[ch] = saturate(scale16(o, vAPF2) + a);
                }
                rv.current = rv.current + 1u > end ? esa : rv.current + 1u;
            }
            f.step[0][kBefore + k] = static_cast<int16_t>(step[0]);
            f.step[1][kBefore + k] = static_cast<int16_t>(step[1]);
        }
        for (uint32_t ch = 0u; ch < 2u; ++ch)
        {
            const int16_t *const step = f.step[ch].data() + kBefore;
            int32_t *const echo = f.echo[ch].data();
            for (size_t k = 0u; k < steps; ++k)
            {
                rv.out[ch][(first + oddAt + 2u * k) & kHistMask] = step[k];
                echo[oddAt + 2u * k] = saturate(halfBand(step + k - 19) >> 14);
            }
            for (size_t k = 0u; evenAt + 2u * k < frames; ++k)
            {
                rv.out[ch][(first + evenAt + 2u * k) & kHistMask] = 0;
                echo[evenAt + 2u * k] = step[static_cast<ptrdiff_t>(k + evenAt) - 10]; // 19 frames ago
            }
        }
        rv.frame = first + frames;
    }

    // Whether a core's reverb writes where the other core's reverb works: then the two must take turns frame by frame.
    bool SndEngine::reverbAreasMeet() const
    {
        std::array<uint32_t, kCores> esa{}, end{};
        bool writes = false;
        for (uint32_t core = 0u; core < kCores; ++core)
        {
            const uint32_t base = core * kCoreStride;
            esa[core] = ((static_cast<uint32_t>(reg(base + 0x2E0u)) & 0xFu) << 16u) | reg(base + 0x2E2u);
            end[core] = ((static_cast<uint32_t>(reg(base + 0x33Cu)) & 0xFu) << 16u) | 0xFFFFu;
            if (esa[core] > end[core])
                return false; // no work area
            writes = writes || (reg(base + 0x19Au) & 0x80u) != 0u;
        }
        return writes && esa[0] <= end[1] && esa[1] <= end[0];
    }

    // One block. False (nothing done) where the plain loops are needed: another interpolation, no headroom, or reverb work
    // areas that meet (a voice reading one is ruled out by the caller).
    bool SndEngine::renderFast(int16_t *output, size_t frames, const std::array<CoreMix, kCores> &mix, bool quiet)
    {
        if (interp != SndInterp::Sinc16 || !m_headroom || !reverbEnabled() || !sincBank16().usable || reverbAreasMeet())
            return false;
        FastBuffers &f = m_fast;
        namespace vol = ps2x::audio_volume;
        // The sound data input of both cores first: nothing in the mix can change it.
        std::array<std::array<std::array<int32_t, kMaxFrames>, 2>, kCores> &input = m_fastInput;
        for (size_t i = 0u; i < frames; ++i)
            for (uint32_t core = 0u; core < kCores; ++core)
            {
                const std::array<int32_t, 2> v = admaSample(core);
                input[core][0][i] = v[0];
                input[core][1][i] = v[1];
            }
        const int32_t musicGain = vol::gain(vol::Music);
        if (vol::g_criDriver.load(std::memory_order_relaxed) && musicGain != vol::kUnity)
            for (auto &side : input[0])
                for (size_t i = 0u; i < frames; ++i)
                    side[i] = vol::scale(side[i], musicGain);
        for (uint32_t core = 0u; core < kCores; ++core)
        {
            const CoreMix &m = mix[core];
            for (uint32_t ch = 0u; ch < 2u; ++ch)
            {
                std::fill_n(f.dry[ch].data(), frames, 0);
                std::fill_n(f.wet[ch].data(), frames, 0);
            }
            for (uint32_t voice = 0u; voice < kVoices; ++voice)
                mixVoiceFast(core, voice, m, frames);
            for (uint32_t ch = 0u; ch < 2u; ++ch)
            {
                int32_t *const dry = f.dry[ch].data();
                int32_t *const wet = f.wet[ch].data();
                const int32_t *const data = input[core][ch].data();
                const int32_t *const other = f.out[ch].data(); // core 0's output
                const int32_t voiceDry = (m.mixer & (0x800u >> ch)) ? -1 : 0, voiceWet = (m.mixer & (0x200u >> ch)) ? -1 : 0;
                const int32_t dataDry = (m.mixer & (0x80u >> ch)) ? -1 : 0, dataWet = (m.mixer & (0x20u >> ch)) ? -1 : 0;
                const int32_t otherDry = core != 0u && (m.mixer & (0x08u >> ch)) ? -1 : 0, otherWet = core != 0u && (m.mixer & (0x02u >> ch)) ? -1 : 0;
                const int32_t dataVol = m.admaVol[ch], otherVol = m.extVol[ch];
                for (size_t i = 0u; i < frames; ++i)
                {
                    const int32_t d = scale16(data[i], dataVol);
                    const int32_t o = scaleWide(other[i], otherVol);
                    dry[i] = (dry[i] & voiceDry) + (d & dataDry) + (o & otherDry);
                    wet[i] = saturate((saturate(wet[i]) & voiceWet) + (d & dataWet) + (o & otherWet));
                }
            }
            reverbBlock(core, frames);
            for (uint32_t ch = 0u; ch < 2u; ++ch)
            {
                const int32_t *const dry = f.dry[ch].data();
                const int32_t *const echo = f.echo[ch].data();
                int32_t *const out = f.out[ch].data();
                const int32_t echoVol = m.reverbVol[ch], master = m.enabled ? m.master[ch] : 0;
                for (size_t i = 0u; i < frames; ++i)
                    out[i] = scaleWide(dry[i] + scale16(echo[i], echoVol), master);
            }
        }
        if (quiet)
            std::fill_n(output, frames * 2u, int16_t{0});
        else
            m_limiter.processBlock(f.out[0].data(), f.out[1].data(), output, frames);
        return true;
    }

    void SndEngine::render(int16_t *output, size_t frames, bool quiet)
    {
        frames = std::min(frames, kMaxFrames);
        if (frames == 0u)
            return;
        std::array<CoreMix, kCores> mix{};
        prepareMix(mix);
        publishAdmaGain(mix);
        gainStale = false;
        if (quiet) // the voices still step (what the sound driver reads), without their samples
            for (auto &m : mix)
                m.audible.fill(false);
        const bool readsReverb = voicesReadReverbArea(frames);
        if (fastMix && !readsReverb && renderFast(output, frames, mix, quiet))
            return;
        auto put = [this, quiet](int16_t *dst, const std::array<int32_t, 2> &v)
        {
            if (quiet)
            {
                dst[0] = dst[1] = 0;
                return;
            }
            if (m_headroom)
            {
                const std::array<int16_t, 2> o = m_limiter.process(v[0], v[1]);
                dst[0] = o[0];
                dst[1] = o[1];
                return;
            }
            dst[0] = static_cast<int16_t>(v[0]);
            dst[1] = static_cast<int16_t>(v[1]);
        };
        if (readsReverb)
        {
            for (size_t frame = 0u; frame < frames; ++frame)
            {
                std::array<int32_t, 2> external{};
                for (uint32_t core = 0u; core < kCores; ++core)
                {
                    for (uint32_t voice = 0u; voice < kVoices; ++voice)
                        renderVoice(core, voice, m_voiceOut[core][voice].data() + frame, 1u, mix[core].audible[voice]);
                    external = mixCore(core, mix[core], frame, external);
                }
                put(output + frame * 2u, external);
            }
            return;
        }
        for (uint32_t core = 0u; core < kCores; ++core)
            for (uint32_t voice = 0u; voice < kVoices; ++voice)
                renderVoice(core, voice, m_voiceOut[core][voice].data(), frames, mix[core].audible[voice]);
        for (size_t frame = 0u; frame < frames; ++frame)
        {
            const std::array<int32_t, 2> core0 = mixCore(0u, mix[0], frame, {});
            const std::array<int32_t, 2> core1 = mixCore(1u, mix[1], frame, core0);
            put(output + frame * 2u, core1);
        }
    }
}

namespace ps2x::iop::cri
{
    float admaOutputGain(uint32_t side) noexcept { return ps2x::iop::detail::g_admaGain[side & 1u].load(std::memory_order_relaxed); }
    bool admaReverbRouted() noexcept { return ps2x::iop::detail::g_admaReverb.load(std::memory_order_relaxed); }
    void setQuietMix(bool on) noexcept { ps2x::iop::detail::g_quietMix.store(on, std::memory_order_relaxed); }
    bool admaGainKnown() noexcept { return ps2x::iop::detail::g_admaGainKnown.load(std::memory_order_acquire); }
    uint64_t admaDistinctCore0() noexcept { return ps2x::iop::detail::g_admaDistinctCount.load(std::memory_order_relaxed); }
    uint64_t admaTransfers(uint32_t core, bool nonZero) noexcept
    {
        return (nonZero ? ps2x::iop::detail::g_admaNonZero : ps2x::iop::detail::g_admaStarts)[core & 1u].load(std::memory_order_relaxed);
    }
}
