#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

#include "snd_post.h"

namespace ps2x::iop::detail
{
    // A core's sound data input from the host (finding 014): 48 kHz stereo s16 PCM pulled a block at a time, played
    // where the core's ADMA stream would be (BVOL, MMIX dry and wet, reverb apply as to ADMA) and in its place while
    // set. The source fills up to `frames` interleaved left/right frames and returns how many it filled; when it has
    // none the input holds its last frame (as an ADMA underrun does, PS2X_ADMA_HOLD). Called on the thread that runs
    // the IOP, as the SPU2 mixes (IOP time, not host time).
    using SndPcmSource = std::function<size_t(int16_t *frames, size_t count)>;

    struct SndPcmInput
    {
        static constexpr size_t kBlock = 256u;
        SndPcmSource source;
        std::array<int16_t, kBlock * 2u> block{};
        size_t count = 0u;
        size_t index = 0u;
        std::array<int16_t, 2> last{};
        std::vector<int16_t> *tap = nullptr;    // verify mode: every frame pulled is appended here
        std::vector<size_t> *tapSizes = nullptr; // ... and the size of each pull (an underrun pulls 0)

        std::array<int32_t, 2> next()
        {
            if (index >= count)
            {
                const size_t got = std::min(source(block.data(), kBlock), kBlock);
                if (tap)
                {
                    tap->insert(tap->end(), block.data(), block.data() + got * 2u);
                    tapSizes->push_back(got);
                }
                count = got;
                index = 0u;
                if (got == 0u)
                    return {last[0], last[1]};
            }
            last = {block[index * 2u], block[index * 2u + 1u]};
            ++index;
            return {last[0], last[1]};
        }
    };

    // Voice interpolation (HD audio, PS2X_SPU2_INTERP): Gauss is the SPU2's 4-tap table (bit-exact
    // with the hardware model); Hermite is a 4-point Catmull-Rom spline on the same history; Sinc8 and Sinc16 are
    // Kaiser-windowed sinc kernels of 8 and 16 taps over a wider history (SndWideHistory), with the cutoff lowered for
    // pitches above 0x1000 (anti-aliasing when a voice reads its samples faster than the output rate).
    enum class SndInterp : uint8_t
    {
        Gauss,
        Hermite,
        Sinc8,
        Sinc16,
    };
    // PS2X_SPU2_INTERP=gauss|hermite|sinc|sinc8|sinc16 (sinc = sinc16); unset, empty or unknown: sinc16 (the default
    // since B3.3.8; gauss = the output before it). Read once.
    [[nodiscard]] SndInterp sndInterpFromEnv();
    [[nodiscard]] const char *sndInterpName(SndInterp mode);

    // The last kTaps decoded samples of a voice, for the sinc modes (oldest first in window(), newest last). A ring
    // with every sample written twice, so the window is always contiguous. Not in a save state: a state load seeds
    // it from the 4-sample interpolation history.
    struct SndWideHistory
    {
        static constexpr uint32_t kTaps = 16u;
        std::array<int16_t, kTaps * 2u> ring{};
        uint32_t pos = 0u;

        void push(int16_t sample) noexcept
        {
            ring[pos] = sample;
            ring[pos + kTaps] = sample;
            pos = (pos + 1u) % kTaps;
        }
        [[nodiscard]] const int16_t *window() const noexcept { return ring.data() + pos; }
        void seed(const std::array<int16_t, 4> &history) noexcept
        {
            ring.fill(0);
            pos = 0u;
            for (const int16_t sample : history)
                push(sample);
        }
    };

    // The HD modes ring past the source's range (up to about +4 dB on the game's samples), where Gauss never goes. Their
    // voice sample is not saturated to 16 bits but kept to +-0xFFFF (so the 32-bit products with the envelope and the
    // voice volume cannot overflow) and saturated where every voice sum is: the core's voice dry/wet mix.
    inline constexpr int32_t kSndHdVoiceBound = 0xFFFF;

    // One voice sample before saturation and envelope, for every mode but Gauss: `fraction` is the voice counter plus
    // one pitch step (1..0x1000, the position between history[1] and history[2]), `pitch` the voice's pitch register.
    [[nodiscard]] int32_t sndInterpolate(SndInterp mode, const std::array<int16_t, 4> &history,
                                         const SndWideHistory &wide, int32_t fraction, int32_t pitch);

    // Native sound engine, stage 1 of finding 014: the SPU2's two cores (24 voices each: PS-ADPCM decode, ADSR
    // envelope, pitch with 4-tap interpolation), the core mixer with its sound data input (ADMA) and the reverb unit,
    // rendered a block at a time (each voice for the whole block, then the mix sample by sample) instead of a sample
    // at a time. Register-compatible with IopSpu2 (same offsets, same side effects and read-back) and bit-exact with
    // it: IopSpu2 drives it under PS2X_SND_NATIVE=1 and compares every output sample under PS2X_SND_NATIVE_VERIFY.
    // The voice and decoder state have IopSpu2's fields, so a save state carries over between the two.
    class SndEngine
    {
    public:
        static constexpr uint32_t kCores = 2u;
        static constexpr uint32_t kVoices = 24u;
        static constexpr uint32_t kRamHalfwords = 0x100000u;
        static constexpr uint32_t kSamplesPerBlock = 28u;
        static constexpr size_t kMaxFrames = 1024u;

        struct Voice
        {
            uint32_t startA = 0u;
            uint32_t loopStartA = 0u;
            uint32_t nextA = 0u;
            uint32_t sampleIndex = kSamplesPerBlock;
            int32_t counter = 0;
            uint8_t loopFlags = 0u;
            bool manualLoop = false;
            int32_t envelope = 0;
            uint8_t phase = 0u;
        };

        struct Decoder
        {
            std::array<int16_t, kSamplesPerBlock> pcm{};
            int32_t history1 = 0;
            int32_t history2 = 0;
            int32_t previous = 0;
            int32_t current = 0;
        };

        SndEngine();

        void reset();

        // SPU2 register offsets (physical address - 0x1F900000).
        [[nodiscard]] uint16_t read(uint32_t offset) const;
        // read() as it will be after `frames` more frames, without rendering them (nothing changes). False: render first.
        [[nodiscard]] bool readAhead(uint32_t offset, size_t frames, uint16_t &value) const;
        void write(uint32_t offset, uint16_t value);

        [[nodiscard]] bool autoDma(uint32_t core) const noexcept;
        void dmaStarted(uint32_t core) noexcept;
        void admaStart(uint32_t core, const uint8_t *source, size_t bytes);
        void setInputSource(uint32_t core, SndPcmSource source);
        void dmaWrite(uint32_t core, const uint8_t *source, size_t bytes);
        void dmaRead(uint32_t core, uint8_t *destination, size_t bytes);

        // `frames` stereo output frames (left, right interleaved), at most kMaxFrames per call.
        void render(int16_t *output, size_t frames) { render(output, frames, quietMix()); }
        // `quiet`: the frames of a cutscene skip (cri::setQuietMix), without the voices' samples.
        void render(int16_t *output, size_t frames, bool quiet);
        [[nodiscard]] static bool quietMix() noexcept;
        // The music gain cri::admaOutputGain hands to the host's audio device, from the registers as they are now. Every
        // render publishes it; a read answered by readAhead does it here instead, so a fade steps at the same moment.
        void publishGain();

        // State, for save states and the verify mode.
        std::array<uint16_t, 0x400> regs{};
        std::vector<uint16_t> ram;
        std::array<std::array<Voice, kVoices>, kCores> voices{};
        std::array<uint32_t, kCores> endx{};
        std::array<uint32_t, kCores> transferAddress{};
        std::array<std::array<Decoder, kVoices>, kCores> decoders{};
        std::array<std::array<std::array<int16_t, 4>, kVoices>, kCores> interpolation{};
        // Not in a save state: the sinc modes' wider history (seeded from `interpolation` on a state load).
        std::array<std::array<SndWideHistory, kVoices>, kCores> wide{};
        // PS2X_SPU2_INTERP, read when the engine is made; reset() keeps it.
        SndInterp interp = SndInterp::Gauss;

        // Not in a save state (as in IopSpu2): the ADMA stream and the reverb unit's histories.
        struct Adma
        {
            const uint8_t *source = nullptr;
            size_t bytes = 0u;
            size_t position = 0u;
            uint32_t index = 256u;
            std::array<int16_t, 256> left{};
            std::array<int16_t, 256> right{};
        };
        struct StagedAdmaBlock
        {
            const uint8_t *source = nullptr;
            size_t position = 0u;
            bool valid = false;
            std::array<uint8_t, 0x400> data{};
        };
        struct Reverb
        {
            std::array<std::array<int16_t, 64>, 2> in{};
            std::array<std::array<int16_t, 64>, 2> out{};
            uint32_t current = 0u;
            uint64_t frame = 0u;
        };

        std::array<Adma, kCores> adma{};
        std::array<StagedAdmaBlock, kCores> staged{};
        std::array<std::vector<uint8_t>, kCores> admaCopy{};
        std::array<Reverb, kCores> reverb{};
        std::array<SndPcmInput, kCores> input{};

        // PS2X_AUDIO_OFF: no mixing, only the ADMA stream is drained at the real rate.
        void skip(size_t frames);
        // PS2X_SPU2_LAZY (iop-join-1212 c1, default on): the ADMA / host-input side of `frames` output frames taken now (the input
        // source's pulls and the ADMA block reads of IOP RAM happen at this point, as an immediate render would do them);
        // the voices and the mix run later from what was taken, in a render or skip of the same frames.
        void takeAdmaAhead(size_t frames);
        void setAdmaAhead(bool on) noexcept;
        [[nodiscard]] size_t admaAheadFrames() const noexcept { return m_admaAhead[0].size() - m_admaAheadRead; }

        // PS2X_SPU2_FASTMIX (spumix-1225, default on, =0 off): render() works through each voice, the reverb and the limiter
        // a block at a time. Output, registers, SPU2 RAM and every history end up bit for bit as with the plain loops.
        bool fastMix = spuFastMix();
        bool gainStale = true; // a register was written since the music gain was last published
        // How many of the frames taken ahead were waiting at the last register read that readAhead answered, and whether a
        // cutscene skip had the mix quiet then: IopSpu2 mixes them that way even if the skip starts or ends before the rest.
        uint64_t toldFrames = 0u;
        bool toldQuiet = false;

    private:
        [[nodiscard]] uint16_t &reg(uint32_t offset) noexcept { return regs[(offset & 0x7FEu) >> 1u]; }
        [[nodiscard]] uint16_t reg(uint32_t offset) const noexcept { return regs[(offset & 0x7FEu) >> 1u]; }

        void keyOn(uint32_t core, uint32_t voice);
        void keyOff(uint32_t core, uint32_t voice);
        void renderVoice(uint32_t core, uint32_t voice, int32_t *out, size_t frames, bool audible);
        void stepAddress(uint32_t core, uint32_t voice);
        void decodeBlock(uint32_t core, uint32_t voice, uint32_t address);
        // Per-block constants of a core's mix (registers only change between blocks).
        struct CoreMix
        {
            uint32_t leftMask = 0u;
            uint32_t leftWetMask = 0u;
            uint32_t rightMask = 0u;
            uint32_t rightWetMask = 0u;
            std::array<int32_t, kVoices> volLeft{};
            std::array<int32_t, kVoices> volRight{};
            uint16_t mixer = 0u;
            int16_t admaVol[2] = {};
            int16_t extVol[2] = {};
            int16_t reverbVol[2] = {};
            int32_t master[2] = {};
            bool enabled = false;
            std::array<bool, kVoices> audible{};
        };
        [[nodiscard]] bool voicesReadReverbArea(size_t frames) const;
        void prepareMix(std::array<CoreMix, kCores> &mix) const;
        void prepareLevels(std::array<CoreMix, kCores> &mix) const; // its part without the voices
        std::array<int32_t, 2> mixCore(uint32_t core, const CoreMix &m, size_t frame, const std::array<int32_t, 2> &external);
        std::array<int32_t, 2> admaSample(uint32_t core);    // the next ADMA / input frame (taken ahead or now)
        std::array<int32_t, 2> admaSampleNow(uint32_t core); // reads the stream / pulls the input
        bool m_admaAheadOn = false;
        std::array<std::vector<std::array<int32_t, 2>>, 2> m_admaAhead{}; // per core, frames taken ahead in order
        size_t m_admaAheadRead = 0u;                                       // both cores advance together
        std::array<int32_t, 2> reverbFrame(uint32_t core, const std::array<int32_t, 2> &wet);
        // The block-wise mix (fastMix), in its own section of snd_engine.cpp.
        struct FastBuffers
        {
            std::array<std::array<int32_t, kMaxFrames>, 2> dry{}, wet{}, in{}, echo{}, out{};
            std::array<int32_t, kMaxFrames> envelope{}, sample{};
            std::array<int16_t, 16u + kMaxFrames * 4u + 16u> source{}; // the 16 samples before the block, then the block's
            std::array<std::array<int16_t, 32u + kMaxFrames / 2u + 2u>, 2> odd{}, even{}, step{};
            std::array<std::array<int32_t, kMaxFrames / 2u + 1u>, 2> reverbIn{};
        };
        [[nodiscard]] bool reverbAreasMeet() const;
        [[nodiscard]] bool renderFast(int16_t *output, size_t frames, const std::array<CoreMix, kCores> &mix, bool quiet);
        void mixVoiceFast(uint32_t core, uint32_t voice, const CoreMix &m, size_t frames);
        uint32_t stepBlocks(uint32_t core, uint32_t voice, uint32_t steps, int16_t *samples);
        void reverbBlock(uint32_t core, size_t frames);
        [[nodiscard]] bool runAhead(uint32_t core, uint32_t voice, size_t frames, Voice &out, bool &ended) const;
        [[nodiscard]] bool reverbWrites(uint32_t block) const;
        FastBuffers m_fast;
        std::array<std::array<std::array<int32_t, kMaxFrames>, 2>, kCores> m_fastInput{};
        void stageAdmaBlock(uint32_t core, const uint8_t *source, size_t position);
        const uint8_t *stagedAdmaBlock(uint32_t core, const uint8_t *source, size_t position);

        // Per-voice output of the block being rendered (0 for a silent sample, as IopSpu2::runVoice).
        std::array<std::array<std::array<int32_t, kMaxFrames>, kVoices>, kCores> m_voiceOut{};
        std::array<std::array<bool, kVoices>, kCores> m_voiceActive{};
        // PS2X_SPU2_HEADROOM (snd_post.h), default on.
        SpuLimiter m_limiter;
        bool m_headroom = spuHeadroom();
    };
}
