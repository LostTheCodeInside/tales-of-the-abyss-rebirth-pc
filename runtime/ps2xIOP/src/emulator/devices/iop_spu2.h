#pragma once
#include <cstdlib>

#include <array>
#include "ps2x/state_io.h"
#include <cstdint>
#include <functional>
#include <memory>
#include "../native/snd_engine.h"
#include <span>
#include <vector>

namespace ps2x::iop::detail
{
    class SndEngine;

    class IopSpu2
    {
    public:
        static constexpr uint32_t kBase = 0x1F900000u;
        static constexpr uint32_t kEnd = 0x1F900800u;
        static constexpr uint32_t kRamHalfwords = 0x100000u;
        static constexpr uint64_t kCyclesPerSample = 768u;
        static constexpr uint32_t kCores = 2u;
        static constexpr uint32_t kVoices = 24u;

        IopSpu2();
        ~IopSpu2();

        void reset();

        // Native sound engine (finding 014, native/snd_engine.h). Off: this class mixes (the reference). Native: the
        // engine holds the state and renders, this class passes registers and DMA through. Verify: both run, every
        // output sample, register read and (once a second) the whole state compared; this class's output is kept.
        // The constructor picks Native unless PS2X_SND_NATIVE=0 (Off) or PS2X_SND_NATIVE_VERIFY=1 (Verify).
        enum class EngineMode : uint8_t
        {
            Off,
            Native,
            Verify
        };
        void setEngineMode(EngineMode mode);
        [[nodiscard]] EngineMode engineMode() const noexcept { return m_engineMode; }
        // Verify mode: output frames, register reads and state checks that differed so far.
        [[nodiscard]] uint64_t verifyMismatches() const noexcept
        {
            return m_verify.badFrames + m_verify.badReads + m_verify.badStates;
        }

        [[nodiscard]] static bool owns(uint32_t physicalAddress) noexcept
        {
            return physicalAddress >= kBase && physicalAddress < kEnd;
        }

        [[nodiscard]] uint16_t read16(uint32_t physicalAddress, uint64_t cycle);
        void write16(uint32_t physicalAddress, uint16_t value, uint64_t cycle);

        [[nodiscard]] bool autoDma(uint32_t core) const noexcept;
        void dmaStarted(uint32_t core) noexcept;
        // AutoDMA (ADMA): `source` (IOP RAM) holds blocks of 256 left + 256 right samples (0x400 bytes) that the core
        // plays as its sound data input at 48 kHz. The data is read lazily as it is mixed, like the hardware FIFO.
        void admaStart(uint32_t core, const uint8_t *source, size_t bytes, uint64_t cycle);
        void dmaWrite(uint32_t core, const uint8_t *source, size_t bytes, uint64_t cycle);
        // Host PCM in place of a core's ADMA input (SndPcmSource, native/snd_engine.h: 48 kHz stereo s16 pulled a block
        // at a time as the core mixes; BVOL, MMIX and reverb apply as to ADMA). An empty function goes back to ADMA.
        // Works in every engine mode; not part of a save state.
        void setInputSource(uint32_t core, SndPcmSource source);
        void dmaRead(uint32_t core, uint8_t *destination, size_t bytes, uint64_t cycle);

        void advanceTo(uint64_t cycle);
        // PS2X_SPU2_LAZY (default on, =0 off; iop-join-1212 c1, native engine only): the batch end's advance. The SPU2 time
        // and the ADMA / host-input side (input pulls, ADMA reads of IOP RAM) move now, exactly as in advanceTo; the
        // voices and the mix wait until the IOP touches the SPU2 (every register, DMA and ADMA path calls advanceTo
        // first), a state is saved or loaded, or the host output chunk is full (the chunk goes out at the same point).
        void advanceLazy(uint64_t cycle);

        // Every register write, in order, while a log is set (tests, the sound-native test tool, shadow checks).
        struct RegisterWrite
        {
            uint64_t cycle;
            uint16_t offset;
            uint16_t value;
        };
        void setWriteLog(std::vector<RegisterWrite> *log) noexcept { m_writeLog = log; }
        void setAudioSink(std::function<void(std::span<const int16_t>)> sink) { m_audioSink = std::move(sink); }
        void flushAudio();

        // For tests: what the voices and the reverb change is mixed up to cycle() first.
        [[nodiscard]] uint32_t nextAddress(uint32_t core, uint32_t voice);
        [[nodiscard]] uint32_t loopAddress(uint32_t core, uint32_t voice);
        [[nodiscard]] int32_t envelope(uint32_t core, uint32_t voice);
        [[nodiscard]] uint32_t endFlags(uint32_t core);
        [[nodiscard]] uint32_t transferAddress(uint32_t core) const noexcept;
        [[nodiscard]] std::span<const uint16_t> ram();
        [[nodiscard]] uint64_t cycle() const noexcept { return m_cycle; } // the IOP cycle rendered up to

        template <typename Ar>
        void serialize(Ar &ar)
        {
            renderLazy(); // PS2X_SPU2_LAZY: the frames taken ahead are mixed first (save and load alike)
            // A save state holds this class's fields in every mode, so it loads in any mode.
            if constexpr (!Ar::kLoading)
                engineStateOut();
            serializeFields(ar);
            if constexpr (Ar::kLoading)
            {
                // The sinc modes' wider history is not saved: seed it from the 4-sample history.
                for (uint32_t core = 0u; core < kCores; ++core)
                    for (uint32_t voice = 0u; voice < kVoices; ++voice)
                        m_wide[core][voice].seed(m_interpolation[core][voice]);
                engineStateIn(false);
                reportSystemBank();
                shadowsResync();
            }
        }

    private:
        template <typename Ar>
        void serializeFields(Ar &ar)
        {
            ps2x::state::fields(ar, m_regs, m_ram, m_voices, m_endx, m_transferAddress, m_cycle);
            constexpr uint32_t tag = ps2x::state::fourcc("SPCM");
            if constexpr (Ar::kLoading)
            {
                for (auto &core : m_decoders)
                    core.fill(Decoder{});
                m_interpolation = {};
                m_audioFrames = 0u;
                if (!ar.nextSectionIs(tag))
                    return;
            }
            ar.section(tag);
            ps2x::state::fields(ar, m_decoders);
            constexpr uint32_t interpolationTag = ps2x::state::fourcc("SINT");
            if constexpr (Ar::kLoading)
            {
                for (uint32_t core = 0u; core < kCores; ++core)
                    for (uint32_t voice = 0u; voice < kVoices; ++voice)
                    {
                        m_interpolation[core][voice].fill(m_decoders[core][voice].previous);
                        m_interpolation[core][voice][3] = m_decoders[core][voice].current;
                    }
                if (!ar.nextSectionIs(interpolationTag))
                    return;
            }
            ar.section(interpolationTag);
            ps2x::state::fields(ar, m_interpolation);
        }

        uint16_t readOwn(uint32_t offset);
        void writeOwn(uint32_t offset, uint16_t value, uint64_t cycle);
        void renderNative(uint64_t samples, bool quiet);
        void advance(uint64_t cycle, bool lazy);
        void renderLazy();
        bool lazyActive() const noexcept;
        static bool lazyFromEnv()
        {
            static const bool on = [] { const char *v = std::getenv("PS2X_SPU2_LAZY"); return !v || *v != '0'; }();
            return on;
        }
        uint64_t m_lazyPending = 0u; // frames whose ADMA / input side was taken, not yet mixed
        void engineStateOut();
        void reportSystemBank() const; // after a state load: one log line when SYS.SE2's BD is not what the disc has (finding 014)
        void engineStateIn(bool transient);
        void verifyBatch(uint64_t samples);
        void verifyMismatch(const char *what, uint32_t detail, int32_t expected, int32_t actual);
        [[nodiscard]] bool verifyState(bool report);

        struct Voice
        {
            uint32_t startA = 0u;
            uint32_t loopStartA = 0u;
            uint32_t nextA = 0u;
            uint32_t sampleIndex = 28u;
            int32_t counter = 0;
            uint8_t loopFlags = 0u;
            bool manualLoop = false;
            int32_t envelope = 0;
            uint8_t phase = 0u;
        };

        struct Decoder
        {
            std::array<int16_t, 28> pcm{};
            int32_t history1 = 0;
            int32_t history2 = 0;
            int32_t previous = 0;
            int32_t current = 0;
        };

        [[nodiscard]] uint16_t &reg(uint32_t offset) noexcept { return m_regs[(offset & 0x7FEu) >> 1u]; }
        [[nodiscard]] uint16_t reg(uint32_t offset) const noexcept { return m_regs[(offset & 0x7FEu) >> 1u]; }

        void keyOn(uint32_t core, uint32_t voice);
        void keyOff(uint32_t core, uint32_t voice);
        int32_t runVoice(uint32_t core, uint32_t voice);
        void stepAddress(uint32_t core, uint32_t voice);
        void stepEnvelope(Voice &voice, uint16_t adsr1, uint16_t adsr2);
        void decodeBlock(uint32_t core, uint32_t voice, uint32_t address);
        std::array<int32_t, 2> mixCore(uint32_t core, const std::array<int32_t, 2> &external);
        std::array<int32_t, 2> reverbFrame(uint32_t core, const std::array<int32_t, 2> &wet);
        std::array<int32_t, 2> admaSample(uint32_t core);

        struct Adma
        {
            const uint8_t *source = nullptr;
            size_t bytes = 0u;
            size_t position = 0u;
            uint32_t index = 256u;
            std::array<int16_t, 256> left{};
            std::array<int16_t, 256> right{};
        };
        std::array<Adma, kCores> m_adma{};

        // Reverb unit state per core (iop_spu2.cpp, reverbFrame): 48 kHz wet input and zero-stuffed 24 kHz output
        // histories for the 39-tap resampling filter, the work-area position and a frame counter.
        struct Reverb
        {
            std::array<std::array<int16_t, 64>, 2> in{};
            std::array<std::array<int16_t, 64>, 2> out{};
            uint32_t current = 0u;
            uint64_t frame = 0u;
        };
        std::array<Reverb, kCores> m_reverb{};

        std::array<uint16_t, 0x400> m_regs{};
        std::vector<uint16_t> m_ram;
        std::array<std::array<Voice, kVoices>, kCores> m_voices{};
        std::array<uint32_t, kCores> m_endx{};
        std::array<uint32_t, kCores> m_transferAddress{};
        uint64_t m_cycle = 0u;
        std::array<std::array<Decoder, kVoices>, kCores> m_decoders{};
        std::array<std::array<std::array<int16_t, 4>, kVoices>, kCores> m_interpolation{};
        std::array<std::array<SndWideHistory, kVoices>, kCores> m_wide{}; // not saved (seeded on load)
        SndInterp m_interp = sndInterpFromEnv();                           // PS2X_SPU2_INTERP
        std::array<int16_t, 1024> m_audioBuffer{};
        size_t m_audioFrames = 0u;
        // PS2X_SPU2_HEADROOM (snd_post.h) of IopSpu2's own mix, default on.
        SpuLimiter m_limiter;
        bool m_headroom = spuHeadroom();
        // Frames after which the output buffer goes to the sink: 512 with PS2X_AUDIO_LOWLAT=0, else (the default) 128 (PS2X_AUDIO_FLUSH_FRAMES,
        // 32..512): a sound waits for its chunk to fill, 10.7 ms at 512 and 2.7 ms at 128. The samples are the same.
        static size_t flushFramesFromEnv()
        {
            static const size_t frames = []() -> size_t
            {
                const char *low = std::getenv("PS2X_AUDIO_LOWLAT");
                if (low && *low == '0') // LowLat is on by default: only an explicit 0 keeps 512
                    return 512u;
                const char *value = std::getenv("PS2X_AUDIO_FLUSH_FRAMES");
                const long n = value && *value ? std::strtol(value, nullptr, 10) : 128;
                return static_cast<size_t>(n < 32 ? 32 : n > 512 ? 512 : n);
            }();
            return frames;
        }
        size_t m_flushFrames = flushFramesFromEnv();
        std::function<void(std::span<const int16_t>)> m_audioSink;

        std::vector<RegisterWrite> *m_writeLog = nullptr;
        EngineMode m_engineMode = EngineMode::Off;
        std::unique_ptr<SndEngine> m_engine;
        // HD audio, PS2X_SPU2_SHADOW=<mode>[,<mode>...] with PS2X_SPU2_SHADOW_DUMP=<prefix> (native mode only):
        // a copy of the engine per interpolation mode gets every write, DMA and input frame the engine gets and
        // writes its output to <prefix>.<mode>.raw (44 zero bytes, then s16le stereo, frame for frame with
        // PS2X_AUDIO_DUMP), so one game run gives the same scene in every mode. Copied again after a state load.
        struct ShadowSet;
        std::unique_ptr<ShadowSet> m_shadows;
        void shadowsResync();
        void shadowsWire(uint32_t core);
        template <typename F>
        void shadowsDo(F &&f);
        struct VerifyStats
        {
            uint64_t frames = 0u;
            uint64_t badFrames = 0u;
            uint64_t reads = 0u;
            uint64_t badReads = 0u;
            uint64_t stateChecks = 0u;
            uint64_t badStates = 0u;
            uint64_t resyncs = 0u;
            uint64_t sinceState = 0u;
            uint64_t sinceReport = 0u;
            uint32_t logged = 0u;
        } m_verify;
        void wireInput(uint32_t core);
        std::array<SndPcmSource, kCores> m_inputSource{};
        std::array<SndPcmInput, kCores> m_input{};
        std::array<std::vector<int16_t>, kCores> m_inputTap{};
        std::array<size_t, kCores> m_inputTapRead{};
        std::array<std::vector<size_t>, kCores> m_inputTapSizes{};
        std::array<size_t, kCores> m_inputTapPull{};
        std::vector<int16_t> m_verifyReference;
        std::vector<int16_t> m_verifyEngine;
    };
}
