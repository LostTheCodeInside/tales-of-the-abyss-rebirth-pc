#include "iop_spu2.h"
#include "ps2x/iop/se_diag.h"
#include "../core/iop_cpu.h"
#include "../native/snd_engine.h"

#include <cstring>
#include <cstdlib>
#include <cstdio>
#include <string>

#include <algorithm>
#include <cmath>
#include <numbers>

namespace ps2x::iop::detail
{
    extern const IopCpuState *g_iopLogCpu; // iop_emulator.cpp (diagnostics only)

    namespace
    {
        constexpr uint32_t kCoreStride = 0x400u;
        constexpr uint32_t kSharedBase = 0x760u;
        constexpr uint32_t kVoiceParamsEnd = 0x180u;
        constexpr uint32_t kVoiceAddressBase = 0x1C0u;
        constexpr uint32_t kVoiceAddressStride = 0xCu;
        constexpr uint32_t kVoiceAddressEnd = kVoiceAddressBase + IopSpu2::kVoices * kVoiceAddressStride;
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

        constexpr uint32_t kParamPitch = 2u;
        constexpr uint32_t kParamAdsr1 = 3u;
        constexpr uint32_t kParamAdsr2 = 4u;
        constexpr uint32_t kParamEnvelope = 5u;

        constexpr uint32_t kAddressMask = 0xFFFFFu;
        constexpr uint8_t kLoopEnd = 0x1u;
        constexpr uint8_t kLoopRepeat = 0x2u;
        constexpr uint8_t kLoopStart = 0x4u;
        constexpr uint32_t kSamplesPerBlock = 28u;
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

        // PS2X_AUDIO_OFF=1: skip all SPU2 mixing (performance test; the game runs silent).
        bool audioDisabled()
        {
            static const bool disabled = [] { const char *v = std::getenv("PS2X_AUDIO_OFF"); return v && *v && *v != '0'; }();
            return disabled;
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
    }

    struct IopSpu2::ShadowSet
    {
        struct Shadow
        {
            SndInterp mode = SndInterp::Gauss;
            SndEngine engine;
            std::FILE *file = nullptr;
            std::array<int16_t, 1024> buffer{};
            std::array<size_t, 2> read{};
            std::array<size_t, 2> pull{};
            ~Shadow()
            {
                if (file)
                    std::fclose(file);
            }
        };
        std::vector<std::unique_ptr<Shadow>> list;
        std::array<std::vector<int16_t>, 2> tap;   // every frame the engine pulled from a core's input this block
        std::array<std::vector<size_t>, 2> sizes; // ... and each pull's size

        SndPcmSource replay(Shadow *shadow, uint32_t core)
        {
            return [this, shadow, core](int16_t *frames, size_t count) -> size_t
            {
                std::vector<size_t> &pulls = sizes[core];
                size_t &pull = shadow->pull[core];
                if (pull >= pulls.size())
                    return 0u;
                const size_t got = std::min(pulls[pull++], count);
                size_t &read = shadow->read[core];
                std::copy(tap[core].begin() + static_cast<std::ptrdiff_t>(read),
                          tap[core].begin() + static_cast<std::ptrdiff_t>(read + got * 2u), frames);
                read += got * 2u;
                return got;
            };
        }

        // After every shadow rendered the block the engine rendered: each replayed every pull.
        void trim()
        {
            for (uint32_t core = 0u; core < 2u; ++core)
            {
                bool all = true;
                for (const auto &shadow : list)
                    all = all && shadow->pull[core] == sizes[core].size();
                if (!all && sizes[core].size() < 65536u)
                    continue;
                if (!all)
                    std::fprintf(stderr, "[spu2-shadow] core %u: input replay out of step, dropped\n", core);
                tap[core].clear();
                sizes[core].clear();
                for (auto &shadow : list)
                    shadow->read[core] = shadow->pull[core] = 0u;
            }
        }
    };

    template <typename F>
    void IopSpu2::shadowsDo(F &&f)
    {
        if (m_shadows && m_engineMode == EngineMode::Native)
            for (auto &shadow : m_shadows->list)
                f(shadow->engine);
    }

    // The engine copied into every shadow (its own mode, the sinc history seeded from the 4-sample one), each shadow's
    // input replaying the engine's pulls from where the engine's input stands.
    void IopSpu2::shadowsResync()
    {
        if (!m_shadows || m_engineMode != EngineMode::Native || !m_engine)
            return;
        for (auto &shadow : m_shadows->list)
        {
            const SndInterp mode = shadow->mode;
            shadow->engine = *m_engine;
            SndEngine &e = shadow->engine;
            e.interp = mode;
            for (uint32_t core = 0u; core < kCores; ++core)
            {
                for (uint32_t voice = 0u; voice < kVoices; ++voice)
                    e.wide[core][voice].seed(e.interpolation[core][voice]);
                // PS2X_ADMA_COPY=all: the stream reads the engine's own copy; point it at the shadow's.
                const std::vector<uint8_t> &from = m_engine->admaCopy[core];
                if (e.adma[core].source && !from.empty() && e.adma[core].source >= from.data() &&
                    e.adma[core].source < from.data() + from.size())
                    e.adma[core].source = e.admaCopy[core].data() + (e.adma[core].source - from.data());
                e.input[core].tap = nullptr;
                e.input[core].tapSizes = nullptr;
                e.input[core].source = m_engine->input[core].source ? m_shadows->replay(shadow.get(), core) : SndPcmSource{};
            }
            shadow->read = {};
            shadow->pull = {};
        }
        for (uint32_t core = 0u; core < kCores; ++core)
        {
            m_shadows->tap[core].clear();
            m_shadows->sizes[core].clear();
            m_engine->input[core].tap = m_engine->input[core].source ? &m_shadows->tap[core] : nullptr;
            m_engine->input[core].tapSizes = m_engine->input[core].source ? &m_shadows->sizes[core] : nullptr;
        }
    }

    // A core's input source changed (native mode): the engine's input was reset, so are the shadows'.
    void IopSpu2::shadowsWire(uint32_t core)
    {
        if (!m_shadows || m_engineMode != EngineMode::Native || !m_engine)
            return;
        const bool source = static_cast<bool>(m_engine->input[core].source);
        m_shadows->tap[core].clear();
        m_shadows->sizes[core].clear();
        for (auto &shadow : m_shadows->list)
        {
            shadow->engine.setInputSource(core, source ? m_shadows->replay(shadow.get(), core) : SndPcmSource{});
            shadow->read[core] = shadow->pull[core] = 0u;
        }
        m_engine->input[core].tap = source ? &m_shadows->tap[core] : nullptr;
        m_engine->input[core].tapSizes = source ? &m_shadows->sizes[core] : nullptr;
    }

    IopSpu2::IopSpu2()
        : m_ram(kRamHalfwords)
    {
        reset();
        // The native engine renders by default (finding 014: bit-exact, regression set 12 of 12, 4-7% less IOP host
        // time); PS2X_SND_NATIVE=0 goes back to this class's own mixer, PS2X_SND_NATIVE_VERIFY=1 runs both.
        const char *verify = std::getenv("PS2X_SND_NATIVE_VERIFY");
        const char *native = std::getenv("PS2X_SND_NATIVE");
        if (verify && *verify && *verify != '0')
            setEngineMode(EngineMode::Verify);
        else if (!(native && *native == '0'))
            setEngineMode(EngineMode::Native);
        const char *shadows = std::getenv("PS2X_SPU2_SHADOW");
        const char *prefix = std::getenv("PS2X_SPU2_SHADOW_DUMP");
        if (m_engineMode == EngineMode::Native && shadows && *shadows && prefix && *prefix)
        {
            m_shadows = std::make_unique<ShadowSet>();
            std::string list = shadows;
            for (size_t start = 0u; start <= list.size();)
            {
                const size_t end = std::min(list.find(',', start), list.size());
                const std::string name = list.substr(start, end - start);
                start = end + 1u;
                SndInterp mode;
                if (name == "gauss")
                    mode = SndInterp::Gauss;
                else if (name == "hermite")
                    mode = SndInterp::Hermite;
                else if (name == "sinc8")
                    mode = SndInterp::Sinc8;
                else if (name == "sinc16" || name == "sinc")
                    mode = SndInterp::Sinc16;
                else
                    continue;
                auto shadow = std::make_unique<ShadowSet::Shadow>();
                shadow->mode = mode;
                const std::string path = std::string(prefix) + "." + sndInterpName(mode) + ".raw";
                shadow->file = std::fopen(path.c_str(), "wb");
                if (!shadow->file)
                {
                    std::fprintf(stderr, "[spu2-shadow] cannot write %s\n", path.c_str());
                    continue;
                }
                const uint8_t header[44] = {};
                std::fwrite(header, 1u, sizeof(header), shadow->file);
                std::fprintf(stderr, "[spu2-shadow] %s -> %s\n", sndInterpName(mode), path.c_str());
                m_shadows->list.push_back(std::move(shadow));
            }
            shadowsResync();
        }
    }

    IopSpu2::~IopSpu2() = default;

    namespace
    {
        uint32_t g_statKeyOn = 0u;
        uint32_t g_statAdma = 0u;
        uint32_t g_statNonZero = 0u;
        uint32_t g_statVoiceNonZero = 0u;
        uint32_t g_statReverbNonZero = 0u;

        // When an ADMA block's data is read from IOP RAM (docs/PROGRESS.md §94). The sound driver (the CRI library)
        // refills the buffer right behind the hardware, so the moment matters: the SPU2 has a two-half input buffer and
        // the DMA moves each block in when the previous one starts playing, one block (256 samples) ahead.
        // PS2X_ADMA_COPY: ahead (default, as the hardware), all (the whole transfer when it starts: the second block came
        // two blocks early), 0 (when it starts playing: one block late). Read early or late, the decoder's write and
        // the read could fall into a phase where the right half of each block mixed old and new samples (a hiss on the
        // right channel), or the right channel came from another moment (FMV speech heard on the right, then left).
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

        struct StagedAdmaBlock
        {
            const uint8_t *source = nullptr;
            size_t position = 0u;
            bool valid = false;
            std::array<uint8_t, 0x400> data{};
        };
        std::array<StagedAdmaBlock, 2> g_stagedAdma;

        void stageAdmaBlock(uint32_t core, const uint8_t *source, size_t position)
        {
            StagedAdmaBlock &staged = g_stagedAdma[core & 1u];
            std::memcpy(staged.data.data(), source + position, staged.data.size());
            staged.source = source;
            staged.position = position;
            staged.valid = true;
        }

        const uint8_t *stagedAdmaBlock(uint32_t core, const uint8_t *source, size_t position)
        {
            StagedAdmaBlock &staged = g_stagedAdma[core & 1u];
            if (!staged.valid || staged.source != source || staged.position != position)
                return nullptr;
            staged.valid = false;
            return staged.data.data();
        }
    }

    void IopSpu2::reset()
    {
        m_lazyPending = 0u; // the engine's frames taken ahead go with its reset below
        m_regs.fill(0u);
        std::fill(m_ram.begin(), m_ram.end(), uint16_t{0});
        for (auto &core : m_voices)
            core.fill(Voice{});
        m_endx.fill(0u);
        m_transferAddress.fill(0u);
        m_adma = {};
        m_cycle = 0u;
        for (auto &core : m_decoders)
            core.fill(Decoder{});
        m_interpolation = {};
        m_wide = {};
        m_audioFrames = 0u;
        if (m_engine)
        {
            m_engine->reset();
            engineStateIn(true);
            shadowsResync();
        }
    }

    uint16_t IopSpu2::read16(uint32_t physicalAddress, uint64_t cycle)
    {
        const uint32_t offset = (physicalAddress - kBase) & 0x7FEu;
        if (lazyActive() && m_engine->fastMix)
        {
            // spumix-1225: the sound driver reads one voice's envelope after the other, a frame or so apart. What the
            // register will hold once the frames taken ahead are mixed is worked out alone; they stay one block.
            advance(cycle, true);
            uint16_t value = 0u;
            if (m_lazyPending == 0u)
                return m_engine->read(offset);
            const bool quiet = SndEngine::quietMix();
            if ((m_engine->toldFrames == 0u || m_engine->toldQuiet == quiet) &&
                m_engine->readAhead(offset, static_cast<size_t>(m_lazyPending), value))
            {
                m_engine->publishGain();
                m_engine->toldFrames = m_lazyPending;
                m_engine->toldQuiet = quiet;
                return value;
            }
        }
        advanceTo(cycle);
        if (m_engineMode == EngineMode::Native)
            return m_engine->read(offset);
        const uint16_t value = readOwn(offset);
        if (m_engineMode == EngineMode::Verify)
        {
            ++m_verify.reads;
            const uint16_t native = m_engine->read(offset);
            if (native != value)
            {
                ++m_verify.badReads;
                verifyMismatch("register read", offset, value, native);
                engineStateIn(true);
            }
        }
        return value;
    }

    uint16_t IopSpu2::readOwn(uint32_t offset)
    {
        if (offset >= kSharedBase)
            return reg(offset);
        const uint32_t core = offset / kCoreStride;
        const uint32_t local = offset % kCoreStride;
        if (local < kVoiceParamsEnd)
        {
            const uint32_t voice = local >> 4u;
            if (((local & 0xFu) >> 1u) == kParamEnvelope && voice < kVoices)
                return static_cast<uint16_t>(std::max(m_voices[core][voice].envelope, 0) >> 16);
            return reg(offset);
        }
        if (local >= kVoiceAddressBase && local < kVoiceAddressEnd)
        {
            const Voice &voice = m_voices[core][(local - kVoiceAddressBase) / kVoiceAddressStride];
            switch (((local - kVoiceAddressBase) % kVoiceAddressStride) >> 1u)
            {
            case 0:
                return static_cast<uint16_t>(voice.startA >> 16);
            case 1:
                return static_cast<uint16_t>(voice.startA);
            case 2:
                return static_cast<uint16_t>(voice.loopStartA >> 16);
            case 3:
                return static_cast<uint16_t>(voice.loopStartA);
            case 4:
                return static_cast<uint16_t>(voice.nextA >> 16);
            default:
                return static_cast<uint16_t>(voice.nextA);
            }
        }
        switch (local)
        {
        case kTransferAddressHigh:
            return static_cast<uint16_t>(m_transferAddress[core] >> 16);
        case kTransferAddressLow:
            return static_cast<uint16_t>(m_transferAddress[core]);
        case kEndFlags0:
            return static_cast<uint16_t>(m_endx[core]);
        case kEndFlags1:
            return static_cast<uint16_t>(m_endx[core] >> 16);
        default:
            return reg(offset);
        }
    }

    void IopSpu2::write16(uint32_t physicalAddress, uint16_t value, uint64_t cycle)
    {
        advanceTo(cycle);
        const uint32_t offset = (physicalAddress - kBase) & 0x7FEu;
        if (m_writeLog)
            m_writeLog->push_back({cycle, static_cast<uint16_t>(offset), value});
        if (m_engineMode == EngineMode::Native)
        {
            m_engine->write(offset, value);
            shadowsDo([&](SndEngine &e) { e.write(offset, value); });
            return;
        }
        writeOwn(offset, value, cycle);
        if (m_engineMode == EngineMode::Verify)
            m_engine->write(offset, value);
    }

    void IopSpu2::writeOwn(uint32_t offset, uint16_t value, uint64_t cycle)
    {
        static uint32_t admasLogLeft = [] { const char *v = std::getenv("PS2X_SPU2_DMA_LOG"); return v ? static_cast<uint32_t>(std::strtoul(v, nullptr, 10)) : 0u; }();
        if (admasLogLeft != 0u && (offset == kAutoDma || offset == kCoreStride + kAutoDma) && reg(offset) != value)
        {
            --admasLogLeft;
            std::fprintf(stderr, "[spu2-dma] core %u ADMAS %04x -> %04x cycle %llu iop pc=%06x ra=%06x\n", offset >= kCoreStride ? 1u : 0u,
                         reg(offset), value, static_cast<unsigned long long>(cycle), g_iopLogCpu ? g_iopLogCpu->pc : 0u,
                         g_iopLogCpu ? g_iopLogCpu->gpr[31] : 0u);
        }
        reg(offset) = value;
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
                m_voices[core][voice].envelope = static_cast<int32_t>((static_cast<uint32_t>(value) << 16) | value) & 0x7FFFFFFF;
            return;
        }
        if (local >= kVoiceAddressBase && local < kVoiceAddressEnd)
        {
            Voice &voice = m_voices[core][(local - kVoiceAddressBase) / kVoiceAddressStride];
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
            m_transferAddress[core] = ((static_cast<uint32_t>(value) & 0xFu) << 16) | (m_transferAddress[core] & 0xFFFFu);
            break;
        case kTransferAddressLow:
            m_transferAddress[core] = (m_transferAddress[core] & 0xF0000u) | value;
            break;
        case kTransferData:
            m_ram[m_transferAddress[core]] = value;
            m_transferAddress[core] = (m_transferAddress[core] + 1u) & kAddressMask;
            break;
        case kEndFlags0:
            m_endx[core] &= 0xFF0000u;
            break;
        case kEndFlags1:
            m_endx[core] &= 0xFFFFu;
            break;
        default:
            break;
        }
    }

    bool IopSpu2::autoDma(uint32_t core) const noexcept
    {
        if (m_engineMode == EngineMode::Native)
            return m_engine->autoDma(core);
        return (reg(core * kCoreStride + kAutoDma) & (core + 1u)) != 0u;
    }

    void IopSpu2::dmaStarted(uint32_t core) noexcept
    {
        if (m_engine)
            m_engine->dmaStarted(core);
        shadowsDo([&](SndEngine &e) { e.dmaStarted(core); });
        if (m_engineMode != EngineMode::Native)
            reg(core * kCoreStride + kStatus) |= kStatusDmaReady;
    }

    void IopSpu2::admaStart(uint32_t core, const uint8_t *source, size_t bytes, uint64_t cycle)
    {
        advanceTo(cycle);
        if (m_engine)
            m_engine->admaStart(core, source, bytes);
        shadowsDo([&](SndEngine &e) { e.admaStart(core, source, bytes); });
        if (m_engineMode == EngineMode::Native)
            return;
        Adma &adma = m_adma[core & 1u];
        ++g_statAdma;
        static uint32_t logLeft = []
        {
            const char *value = std::getenv("PS2X_SPU2_LOG");
            return value ? static_cast<uint32_t>(std::strtoul(value, nullptr, 10)) : 0u;
        }();
        if (logLeft != 0u)
        {
            --logLeft;
            std::fprintf(stderr, "[spu2] ADMA core %u start %zu bytes (left in previous: %zu) cycle %llu\n", core & 1u, bytes,
                         adma.bytes > adma.position ? adma.bytes - adma.position : 0u, static_cast<unsigned long long>(cycle));
        }
        adma.source = source;
        adma.bytes = bytes & ~static_cast<size_t>(0x3FFu);
        adma.position = 0u;
        const AdmaRead mode = admaReadMode();
        if (mode == AdmaRead::All && source && adma.bytes != 0u)
        {
            static std::array<std::vector<uint8_t>, kCores> copies;
            std::vector<uint8_t> &buffer = copies[core & 1u];
            buffer.assign(source, source + adma.bytes);
            adma.source = buffer.data();
        }
        else if (mode == AdmaRead::Ahead && source && adma.bytes != 0u)
        {
            stageAdmaBlock(core & 1u, source, 0u); // the SPU2 has a free half: the first block moves now
        }
        // Keep playing the current block; the new transfer continues where it ends (no gap at buffer swaps).
    }

    std::array<int32_t, 2> IopSpu2::admaSample(uint32_t core)
    {
        if (m_input[core].source)
            return m_input[core].next();
        Adma &adma = m_adma[core];
        if (adma.index >= 256u)
        {
            if (!adma.source || adma.position + 0x400u > adma.bytes)
            {
                // The next block is late (in the FMVs, by about one sample every 5120: the CRI feed and this clock
                // drift apart slightly). A zero here was a click in the middle of the sound (-2208, 0, -2255); the
                // hardware keeps playing what is in its buffer, so hold the last sample of the previous block instead
                // (docs/PROGRESS.md §92). PS2X_ADMA_HOLD=0 goes back to silence.
                static const bool hold = [] { const char *v = std::getenv("PS2X_ADMA_HOLD"); return !(v && *v == '0'); }();
                if (hold && adma.source)
                    return {adma.left[255], adma.right[255]};
                return {0, 0};
            }
            const uint8_t *block = adma.source + adma.position;
            if (const uint8_t *staged = stagedAdmaBlock(core, adma.source, adma.position))
                block = staged;
            std::memcpy(adma.left.data(), block, 0x200u);
            std::memcpy(adma.right.data(), block + 0x200u, 0x200u);
            // PS2X_ADMA_DUMP=<file>: every ADMA block as it is played, s16le stereo per core (core in the low bit of
            // a 4-byte header per block: 'A', core, 0, 0, then 256 left/right sample pairs).
            static std::FILE *admaDump = []() -> std::FILE *
            {
                const char *path = std::getenv("PS2X_ADMA_DUMP");
                return path && *path ? std::fopen(path, "wb") : nullptr;
            }();
            if (admaDump)
            {
                const uint8_t header[4] = {'A', static_cast<uint8_t>(core), 0u, 0u};
                std::fwrite(header, 1u, sizeof(header), admaDump);
                for (uint32_t i = 0; i < 256u; ++i)
                {
                    const int16_t pair[2] = {adma.left[i], adma.right[i]};
                    std::fwrite(pair, sizeof(int16_t), 2u, admaDump);
                }
            }
            adma.position += 0x400u;
            adma.index = 0u;
            // This block starts playing and frees the other half of the SPU2's ADMA buffer: the hardware DMA moves the
            // next block of the transfer into it now, one block (256 samples) ahead of playing it.
            if (admaReadMode() == AdmaRead::Ahead && adma.position + 0x400u <= adma.bytes)
                stageAdmaBlock(core, adma.source, adma.position);
        }
        const uint32_t i = adma.index++;
        return {adma.left[i], adma.right[i]};
    }

    void IopSpu2::dmaWrite(uint32_t core, const uint8_t *source, size_t bytes, uint64_t cycle)
    {
        // PS2X_SPU2_XFER_LOG=1: one line per DMA into SPU2 RAM (halfword addresses, the IOP code that started it, the
        // first 8 bytes), to catch a transfer that overwrites a resident sound bank (finding 014, "Resident bank").
        static const bool xferLog = [] { const char *v = std::getenv("PS2X_SPU2_XFER_LOG"); return v && *v == '1'; }();
        if (xferLog && bytes != 0u)
        {
            const uint32_t start = m_engineMode == EngineMode::Native && m_engine ? m_engine->transferAddress[core & 1u]
                                                                                  : m_transferAddress[core & 1u];
            uint8_t head[8] = {};
            std::memcpy(head, source, std::min<size_t>(bytes, sizeof(head)));
            std::fprintf(stderr, "[spu2-xfer] core %u %05x-%05x %zu bytes cycle %llu iop pc=%06x ra=%06x data %02x%02x%02x%02x%02x%02x%02x%02x\n",
                         core, start, static_cast<uint32_t>((start + bytes / 2u - 1u) & kAddressMask), bytes,
                         static_cast<unsigned long long>(cycle), g_iopLogCpu ? g_iopLogCpu->pc : 0u,
                         g_iopLogCpu ? g_iopLogCpu->gpr[31] : 0u, head[0], head[1], head[2], head[3], head[4], head[5],
                         head[6], head[7]);
        }
        if (bytes != 0u)
            diag::noteXfer(core, m_engineMode == EngineMode::Native && m_engine ? m_engine->transferAddress[core & 1u] : m_transferAddress[core & 1u],
                           static_cast<uint32_t>(bytes), g_iopLogCpu ? g_iopLogCpu->pc : 0u, g_iopLogCpu ? g_iopLogCpu->gpr[31] : 0u);
        advanceTo(cycle);
        if (m_engine)
            m_engine->dmaWrite(core, source, bytes);
        shadowsDo([&](SndEngine &e) { e.dmaWrite(core, source, bytes); });
        if (m_engineMode == EngineMode::Native)
            return;
        uint32_t address = m_transferAddress[core];
        for (size_t i = 0; i + 2u <= bytes; i += 2u)
        {
            m_ram[address] = static_cast<uint16_t>(source[i] | (source[i + 1u] << 8));
            address = (address + 1u) & kAddressMask;
        }
        m_transferAddress[core] = address;
    }

    void IopSpu2::setInputSource(uint32_t core, SndPcmSource source)
    {
        m_inputSource[core & 1u] = std::move(source);
        wireInput(core & 1u);
    }

    // Puts a core's host source where the mode needs it: this class pulls in off and verify mode (in verify the engine
    // replays what it pulled, frame for frame), the engine pulls in native mode.
    void IopSpu2::wireInput(uint32_t core)
    {
        m_input[core] = {};
        m_inputTap[core].clear();
        m_inputTapRead[core] = 0u;
        m_inputTapSizes[core].clear();
        m_inputTapPull[core] = 0u;
        const SndPcmSource &source = m_inputSource[core];
        if (m_engineMode == EngineMode::Native)
        {
            m_engine->setInputSource(core, source);
            shadowsWire(core);
            return;
        }
        m_input[core].source = source;
        if (m_engineMode != EngineMode::Verify)
            return;
        if (!source)
        {
            m_engine->setInputSource(core, {});
            return;
        }
        m_input[core].tap = &m_inputTap[core];
        m_input[core].tapSizes = &m_inputTapSizes[core];
        m_engine->setInputSource(core, [this, core](int16_t *frames, size_t count) -> size_t
        {
            // The engine pulls at the same samples as this class did: give it the same pull, size included.
            std::vector<size_t> &sizes = m_inputTapSizes[core];
            size_t &pull = m_inputTapPull[core];
            if (pull >= sizes.size())
                return 0u;
            const size_t got = std::min(sizes[pull++], count);
            std::vector<int16_t> &tap = m_inputTap[core];
            size_t &read = m_inputTapRead[core];
            std::copy(tap.begin() + static_cast<std::ptrdiff_t>(read),
                      tap.begin() + static_cast<std::ptrdiff_t>(read + got * 2u), frames);
            read += got * 2u;
            if (pull == sizes.size())
            {
                tap.clear();
                sizes.clear();
                read = 0u;
                pull = 0u;
            }
            return got;
        });
    }

    void IopSpu2::dmaRead(uint32_t core, uint8_t *destination, size_t bytes, uint64_t cycle)
    {
        advanceTo(cycle);
        if (m_engineMode == EngineMode::Native)
        {
            m_engine->dmaRead(core, destination, bytes);
            if (m_shadows)
            {
                std::vector<uint8_t> scratch(bytes);
                shadowsDo([&](SndEngine &e) { e.dmaRead(core, scratch.data(), bytes); });
            }
            return;
        }
        if (m_engineMode == EngineMode::Verify)
        {
            std::vector<uint8_t> native(bytes);
            m_engine->dmaRead(core, native.data(), bytes);
            const uint32_t start = m_transferAddress[core];
            for (size_t i = 0; i + 2u <= bytes; i += 2u)
            {
                const uint16_t expected = m_ram[(start + i / 2u) & kAddressMask];
                const uint16_t actual = static_cast<uint16_t>(native[i] | (native[i + 1u] << 8));
                if (expected != actual)
                {
                    verifyMismatch("DMA read", static_cast<uint32_t>((start + i / 2u) & kAddressMask), expected, actual);
                    break;
                }
            }
        }
        uint32_t address = m_transferAddress[core];
        for (size_t i = 0; i + 2u <= bytes; i += 2u)
        {
            destination[i] = static_cast<uint8_t>(m_ram[address]);
            destination[i + 1u] = static_cast<uint8_t>(m_ram[address] >> 8);
            address = (address + 1u) & kAddressMask;
        }
        m_transferAddress[core] = address;
    }

    void IopSpu2::advanceTo(uint64_t cycle)
    {
        advance(cycle, false);
    }

    void IopSpu2::advanceLazy(uint64_t cycle)
    {
        advance(cycle, true);
    }

    bool IopSpu2::lazyActive() const noexcept
    {
        return lazyFromEnv() && m_engineMode == EngineMode::Native && m_engine && !m_shadows && !audioDisabled();
    }

    void IopSpu2::renderLazy()
    {
        if (m_lazyPending == 0u)
            return;
        uint64_t pending = m_lazyPending;
        const uint64_t told = m_engine->toldFrames;
        m_lazyPending = 0u;
        m_engine->toldFrames = 0u;
        const bool quiet = SndEngine::quietMix();
        if (told != 0u && m_engine->toldQuiet != quiet)
        {
            renderNative(told, m_engine->toldQuiet);
            pending -= told;
        }
        if (pending != 0u)
            renderNative(pending, quiet);
    }

    void IopSpu2::advance(uint64_t cycle, bool lazy)
    {
        if (cycle <= m_cycle)
        {
            if (!lazy)
                renderLazy(); // the IOP looks at the SPU2: what was taken ahead is mixed first
            return;
        }
        const uint64_t samples = (cycle - m_cycle) / kCyclesPerSample;
        if (samples == 0u)
        {
            if (!lazy)
                renderLazy();
            return;
        }
        m_cycle += samples * kCyclesPerSample;
        if (m_engineMode == EngineMode::Native)
        {
            if (lazyActive())
            {
                static bool said = false;
                if (!said)
                {
                    said = true;
                    std::fprintf(stderr, "[spu2] lazy voice render on (PS2X_SPU2_LAZY=0 turns it off): ADMA / input taken at every batch end, the "
                                         "voices mixed when the IOP touches the SPU2 or the output chunk is full\n");
                    std::fprintf(stderr, "[spu2] block-wise mix %s\n", m_engine->fastMix ? "on (PS2X_SPU2_FASTMIX=0 turns it off)" : "off (PS2X_SPU2_FASTMIX=0)");
                }
                m_engine->setAdmaAhead(true);
                m_engine->takeAdmaAhead(static_cast<size_t>(samples));
                m_lazyPending += samples;
                if (!lazy || m_audioFrames + m_lazyPending >= m_flushFrames)
                    renderLazy();
                return;
            }
            renderLazy();
            renderNative(samples, SndEngine::quietMix());
            return;
        }
        if (audioDisabled())
        {
            // No mixing: only drain the ADMA stream at the real rate so the sound driver keeps refilling it.
            for (uint64_t sample = 0; sample < samples; ++sample)
            {
                admaSample(0u);
                admaSample(1u);
            }
            if (m_engineMode == EngineMode::Verify)
                m_engine->skip(samples);
            return;
        }
        const bool verify = m_engineMode == EngineMode::Verify;
        if (verify)
            m_verifyReference.clear();
        static const bool statusLog = [] { const char *v = std::getenv("PS2X_SPU2_LOG"); return v && *v && *v != '0'; }();
        for (uint64_t sample = 0; sample < samples; ++sample)
        {
            // Every 5 s of SPU2 time (a plain sample counter: the old test on m_cycle, already advanced past the whole
            // batch, could skip a window and fold two into the next, showing ADMA at twice its real rate).
            static uint32_t logSamples = 0u;
            if (statusLog && ++logSamples >= 48000u * 5u && (logSamples = 0u, true))
            {
                for (uint32_t core = 0u; core < kCores; ++core)
                {
                    const uint32_t base = core * kCoreStride;
                    const uint32_t shared = kSharedBase + core * 0x28u;
                    std::fprintf(stderr, "[spu2] core%u MMIX=%04x ATTR=%04x MVOL=%04x/%04x AVOL=%04x/%04x BVOL=%04x/%04x ADMA=%u\n",
                                 core, reg(base + 0x198u), reg(base + 0x19Au), reg(shared), reg(shared + 2u), reg(shared + 8u),
                                 reg(shared + 10u), reg(shared + 12u), reg(shared + 14u), autoDma(core) ? 1u : 0u);
                }
                const size_t ramNonZero =
                    static_cast<size_t>(std::count_if(m_ram.begin(), m_ram.end(), [](uint16_t v) { return v != 0u; }));
                std::fprintf(stderr, "[spu2] last 5 s: keyon=%u adma=%u voiceSamples!=0: %u output!=0: %u reverb!=0: %u | SPU2 RAM non-zero halfwords: %zu\n",
                             g_statKeyOn, g_statAdma, g_statVoiceNonZero, g_statNonZero, g_statReverbNonZero, ramNonZero);
                g_statKeyOn = g_statAdma = g_statNonZero = g_statVoiceNonZero = g_statReverbNonZero = 0u;
            }
            const auto core0 = mixCore(0u, {});
            const auto output = mixCore(1u, core0);
            if (output[0] != 0 || output[1] != 0)
                ++g_statNonZero;
            std::array<int16_t, 2> pcm{static_cast<int16_t>(output[0]), static_cast<int16_t>(output[1])};
            if (m_headroom)
                pcm = m_limiter.process(output[0], output[1]);
            m_audioBuffer[m_audioFrames * 2u] = pcm[0];
            m_audioBuffer[m_audioFrames * 2u + 1u] = pcm[1];
            if (verify)
            {
                m_verifyReference.push_back(pcm[0]);
                m_verifyReference.push_back(pcm[1]);
            }
            if (++m_audioFrames == m_flushFrames)
                flushAudio();
        }
        if (verify)
            verifyBatch(samples);
    }

    void IopSpu2::flushAudio()
    {
        // PS2X_AUDIO_DUMP=<file>: s16le stereo 48 kHz of everything the SPU2 outputs (offline analysis), after 44 zero
        // bytes where a WAV header would be (the readers skip them). The only writer of this file: the host's audio
        // backend no longer writes the same stream into it (two writers at offsets 44 bytes apart garbled it);
        // PS2X_AUDIO_DUMP_OUT records what the sound card got.
        static std::FILE *dump = []() -> std::FILE *
        {
            const char *path = std::getenv("PS2X_AUDIO_DUMP");
            std::FILE *file = path && *path ? std::fopen(path, "wb") : nullptr;
            if (file)
            {
                const uint8_t header[44] = {};
                std::fwrite(header, 1u, sizeof(header), file);
            }
            return file;
        }();
        if (m_shadows && m_audioFrames != 0u)
            for (auto &shadow : m_shadows->list)
            {
                std::fwrite(shadow->buffer.data(), sizeof(int16_t), m_audioFrames * 2u, shadow->file);
                std::fflush(shadow->file);
            }
        if (dump && m_audioFrames != 0u)
        {
            std::fwrite(m_audioBuffer.data(), sizeof(int16_t), m_audioFrames * 2u, dump);
            std::fflush(dump);
        }
        if (m_audioFrames != 0u && m_audioSink)
            m_audioSink(std::span<const int16_t>(m_audioBuffer.data(), m_audioFrames * 2u));
        m_audioFrames = 0u;
    }

    std::array<int32_t, 2> IopSpu2::mixCore(uint32_t core, const std::array<int32_t, 2> &external)
    {
        const uint32_t base = core * kCoreStride;
        const uint32_t leftMask = reg(base + 0x188u) | (static_cast<uint32_t>(reg(base + 0x18Au)) << 16u);
        const uint32_t leftWetMask = reg(base + 0x18Cu) | (static_cast<uint32_t>(reg(base + 0x18Eu)) << 16u);
        const uint32_t rightMask = reg(base + 0x190u) | (static_cast<uint32_t>(reg(base + 0x192u)) << 16u);
        const uint32_t rightWetMask = reg(base + 0x194u) | (static_cast<uint32_t>(reg(base + 0x196u)) << 16u);
        std::array<int32_t, 2> output{};
        std::array<int32_t, 2> voiceWet{};
        for (uint32_t index = 0u; index < kVoices; ++index)
        {
            const int32_t sample = runVoice(core, index);
            if (sample == 0)
                continue;
            ++g_statVoiceNonZero;
            const uint32_t params = base + index * 0x10u;
            const int32_t left = scale(sample, volume(reg(params)));
            const int32_t right = scale(sample, volume(reg(params + 2u)));
            if (leftMask & (1u << index))
                output[0] += left;
            if (rightMask & (1u << index))
                output[1] += right;
            if (leftWetMask & (1u << index))
                voiceWet[0] += left;
            if (rightWetMask & (1u << index))
                voiceWet[1] += right;
        }
        const uint16_t mixer = reg(base + 0x198u);
        const uint32_t shared = kSharedBase + core * 0x28u;
        // MMIX (PCSX2 REG_S_MMIX, psx-spx): 0x800/0x400 voice dry L/R, 0x200/0x100 voice wet, 0x80/0x40 sound data
        // input (ADMA) dry, 0x20/0x10 its wet, 0x08/0x04 external input dry (core 1: the output of core 0), 0x02/0x01
        // its wet. AVOL scales the external input, BVOL the ADMA input, EVOL the reverb output.
        const std::array<int32_t, 2> input = admaSample(core);
        std::array<int32_t, 2> dry{};
        std::array<int32_t, 2> wet{};
        for (uint32_t channel = 0u; channel < 2u; ++channel)
        {
            const int32_t adma = scale(input[channel], static_cast<int16_t>(reg(shared + 0x0Cu + channel * 2u)));
            const int32_t ext = scale(external[channel], static_cast<int16_t>(reg(shared + 8u + channel * 2u)));
            if (mixer & (0x800u >> channel))
                dry[channel] += m_headroom ? output[channel] : saturate(output[channel]);
            if (mixer & (0x80u >> channel))
                dry[channel] += adma;
            if (mixer & (0x08u >> channel))
                dry[channel] += ext;
            if (mixer & (0x200u >> channel))
                wet[channel] += saturate(voiceWet[channel]);
            if (mixer & (0x20u >> channel))
                wet[channel] += adma;
            if (mixer & (0x02u >> channel))
                wet[channel] += ext;
            wet[channel] = saturate(wet[channel]);
        }
        static const bool reverbEnabled = [] { const char *v = std::getenv("PS2X_SPU2_REVERB"); return !v || *v != '0'; }();
        const std::array<int32_t, 2> reverb = reverbEnabled ? reverbFrame(core, wet) : std::array<int32_t, 2>{};
        if (reverb[0] != 0 || reverb[1] != 0)
            ++g_statReverbNonZero;
        for (uint32_t channel = 0u; channel < 2u; ++channel)
        {
            const int32_t mixed = (m_headroom ? dry[channel] : saturate(dry[channel])) +
                                  scale(reverb[channel], static_cast<int16_t>(reg(shared + 4u + channel * 2u)));
            const int32_t master = volume(reg(shared + channel * 2u));
            output[channel] = scale(m_headroom ? mixed : saturate(mixed), master);
            if (!(reg(base + 0x19Au) & 0x4000u))
                output[channel] = 0;
        }
        return output;
    }

    // Reverb unit, following psx-spx "SPU Reverb Formula" / "Reverb Buffer Resampling" (the MIT-licensed
    // reimplementation in nathanialf/ico-pc port/audio/spu2.c served as the reference): the wet input is decimated to
    // 24 kHz with a 39-tap half-band FIR, every second frame one reverb step runs over the work area [ESA, EEA] in SPU2
    // RAM (same/different side reflections, four combs, two all-pass filters) and the output is interpolated back to
    // 48 kHz with the same filter. ATTR bit 7 enables the work-area writes. PS2X_SPU2_REVERB=0 disables it.
    std::array<int32_t, 2> IopSpu2::reverbFrame(uint32_t core, const std::array<int32_t, 2> &wet)
    {
        static constexpr std::array<int16_t, 39> kFir = {
            -1, 0, 2, 0, -10, 0, 35, 0, -103, 0, 266, 0, -616, 0, 1332, 0, -2960, 0, 10246, 16384,
            10246, 0, -2960, 0, 1332, 0, -616, 0, 266, 0, -103, 0, 35, 0, -10, 0, 2, 0, -1,
        };
        constexpr uint32_t kHistMask = 63u;
        Reverb &rv = m_reverb[core];
        const uint32_t pos = static_cast<uint32_t>(rv.frame++ & kHistMask);
        rv.in[0][pos] = static_cast<int16_t>(wet[0]);
        rv.in[1][pos] = static_cast<int16_t>(wet[1]);

        // Half-band filter: only the even taps and the centre are non-zero, and it is symmetric.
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
            // Even frame: the zero-stuffed output only meets the centre tap: (0x4000 * x) >> 14 = x.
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
            // Address registers (halfword units) of the 0x2E4 block, in order: APF1 size, APF2 size, SAME L/R dst,
            // COMB1 L/R, COMB2 L/R, SAME L/R src, DIFF L/R dst, COMB3 L/R, COMB4 L/R, DIFF L/R src, APF1 L/R dst,
            // APF2 L/R dst.
            auto areg = [&](uint32_t index) -> int64_t { return static_cast<int64_t>(pair(0x2E4u + 4u * index)); };
            auto addr = [&](int64_t offset) -> uint32_t
            {
                int64_t a = (static_cast<int64_t>(rel) + offset) % static_cast<int64_t>(size);
                if (a < 0)
                    a += size;
                return (esa + static_cast<uint32_t>(a)) & kAddressMask;
            };
            auto rd = [&](int64_t offset) -> int32_t { return static_cast<int16_t>(m_ram[addr(offset)]); };
            auto wr = [&](int64_t offset, int32_t value) { m_ram[addr(offset)] = static_cast<uint16_t>(saturate(value)); };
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
                    const int64_t diffDst = areg(10u + ch), diffSrc = areg(ch ? 16u : 17u); // sources are crossed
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

    void IopSpu2::keyOn(uint32_t core, uint32_t index)
    {
        ++g_statKeyOn;
        Voice &voice = m_voices[core][index];
        if (voice.startA & 7u)
            voice.startA = ((voice.startA + 8u) & ~7u) & kAddressMask;
        voice.nextA = voice.startA;
        voice.sampleIndex = kSamplesPerBlock;
        voice.counter = 0;
        voice.loopFlags = 0u;
        voice.manualLoop = false;
        voice.envelope = 0;
        voice.phase = kPhaseAttack;
        m_decoders[core][index] = {};
        m_interpolation[core][index] = {};
        m_wide[core][index] = {};
        m_endx[core] &= ~(1u << index);
        if (audioDisabled())
        {
            // Voices are not run: report them finished right away so the driver frees them.
            voice.phase = kPhaseOff;
            m_endx[core] |= 1u << index;
        }
    }

    void IopSpu2::keyOff(uint32_t core, uint32_t index)
    {
        Voice &voice = m_voices[core][index];
        if (voice.phase != kPhaseOff)
            voice.phase = kPhaseRelease;
    }

    int32_t IopSpu2::runVoice(uint32_t core, uint32_t index)
    {
        Voice &voice = m_voices[core][index];
        const uint32_t params = core * kCoreStride + index * 0x10u;
        const int32_t pitch = std::min<int32_t>(reg(params + kParamPitch * 2u), kMaxPitch);
        if (voice.phase == kPhaseOff && pitch == 0)
            return 0;
        const uint16_t adsr1 = reg(params + kParamAdsr1 * 2u);
        const uint16_t adsr2 = reg(params + kParamAdsr2 * 2u);
        if (voice.phase != kPhaseOff)
            stepEnvelope(voice, adsr1, adsr2);
        voice.counter += pitch;
        while (voice.counter > 0)
        {
            stepAddress(core, index);
            voice.counter -= kPitchStep;
        }
        if (voice.phase == kPhaseOff || voice.envelope == 0)
            return 0;
        const int32_t fraction = voice.counter + kPitchStep;
        if (m_interp != SndInterp::Gauss)
            return scale(std::clamp(sndInterpolate(m_interp, m_interpolation[core][index], m_wide[core][index], fraction, pitch),
                                    -kSndHdVoiceBound, kSndHdVoiceBound),
                         voice.envelope >> 16);
        const auto &weights = interpolationWeights()[std::min(fraction >> 4, 255)];
        const auto &history = m_interpolation[core][index];
        int32_t pcm = 0;
        for (size_t tap = 0u; tap < history.size(); ++tap)
            pcm += scale(history[tap], weights[tap]);
        return scale(saturate(pcm), voice.envelope >> 16);
    }

    void IopSpu2::decodeBlock(uint32_t core, uint32_t index, uint32_t address)
    {
        Decoder &decoder = m_decoders[core][index];
        constexpr std::array<int32_t, 5> first{0, 60, 115, 98, 122};
        constexpr std::array<int32_t, 5> second{0, 0, -52, -55, -60};
        const uint16_t header = m_ram[address];
        const uint32_t predictor = (header >> 4u) & 0xFu;
        const int32_t c1 = predictor < first.size() ? first[predictor] : 0;
        const int32_t c2 = predictor < second.size() ? second[predictor] : 0;
        const uint32_t shift = header & 0xFu;
        for (uint32_t sample = 0u; sample < kSamplesPerBlock; ++sample)
        {
            const uint16_t packed = m_ram[(address + 1u + sample / 4u) & kAddressMask];
            const int32_t nibble = (packed >> ((sample % 4u) * 4u)) & 0xFu;
            const int32_t signedNibble = nibble >= 8 ? nibble - 16 : nibble;
            const int32_t raw = (signedNibble * 4096) >> shift;
            const int32_t filtered = raw + ((decoder.history1 * c1 + decoder.history2 * c2 + 32) >> 6);
            const int32_t decoded = saturate(filtered);
            decoder.pcm[sample] = static_cast<int16_t>(decoded);
            decoder.history2 = decoder.history1;
            decoder.history1 = decoded;
        }
    }

    void IopSpu2::stepAddress(uint32_t core, uint32_t index)
    {
        Voice &voice = m_voices[core][index];
        if (voice.sampleIndex >= kSamplesPerBlock)
        {
            const uint32_t block = voice.nextA & ~7u & kAddressMask;
            if (voice.phase != kPhaseOff)
                decodeBlock(core, index, block);
            voice.loopFlags = static_cast<uint8_t>(m_ram[block] >> 8);
            if ((voice.loopFlags & kLoopStart) && !voice.manualLoop)
                voice.loopStartA = block;
            voice.sampleIndex = 0u;
            voice.nextA = (block + 1u) & kAddressMask;
        }
        if (voice.phase != kPhaseOff)
        {
            Decoder &decoder = m_decoders[core][index];
            decoder.previous = decoder.current;
            decoder.current = decoder.pcm[voice.sampleIndex];
            auto &history = m_interpolation[core][index];
            history[0] = history[1];
            history[1] = history[2];
            history[2] = history[3];
            history[3] = static_cast<int16_t>(decoder.current);
            if (m_interp >= SndInterp::Sinc8)
                m_wide[core][index].push(static_cast<int16_t>(decoder.current));
        }
        ++voice.sampleIndex;
        if ((voice.sampleIndex & 3u) != 0u)
            return;
        voice.nextA = (voice.nextA + 1u) & kAddressMask;
        if ((voice.nextA & 7u) != 0u)
            return;
        if (voice.loopFlags & kLoopEnd)
        {
            m_endx[core] |= 1u << index;
            voice.nextA = voice.loopStartA;
            if (!(voice.loopFlags & kLoopRepeat))
            {
                voice.envelope = 0;
                voice.phase = kPhaseOff;
            }
        }
    }

    void IopSpu2::stepEnvelope(Voice &voice, uint16_t adsr1, uint16_t adsr2)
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

    uint32_t IopSpu2::nextAddress(uint32_t core, uint32_t voice)
    {
        renderLazy();
        return m_engineMode == EngineMode::Native ? m_engine->voices[core][voice].nextA : m_voices[core][voice].nextA;
    }

    uint32_t IopSpu2::loopAddress(uint32_t core, uint32_t voice)
    {
        renderLazy();
        return m_engineMode == EngineMode::Native ? m_engine->voices[core][voice].loopStartA : m_voices[core][voice].loopStartA;
    }

    int32_t IopSpu2::envelope(uint32_t core, uint32_t voice)
    {
        renderLazy();
        return m_engineMode == EngineMode::Native ? m_engine->voices[core][voice].envelope : m_voices[core][voice].envelope;
    }

    uint32_t IopSpu2::endFlags(uint32_t core)
    {
        renderLazy();
        return m_engineMode == EngineMode::Native ? m_engine->endx[core] : m_endx[core];
    }

    uint32_t IopSpu2::transferAddress(uint32_t core) const noexcept
    {
        return m_engineMode == EngineMode::Native ? m_engine->transferAddress[core] : m_transferAddress[core];
    }

    std::span<const uint16_t> IopSpu2::ram()
    {
        renderLazy();
        return m_engineMode == EngineMode::Native ? std::span<const uint16_t>(m_engine->ram) : std::span<const uint16_t>(m_ram);
    }

    namespace
    {
        template <typename To, typename From>
        void copyVoice(To &to, const From &from)
        {
            to.startA = from.startA;
            to.loopStartA = from.loopStartA;
            to.nextA = from.nextA;
            to.sampleIndex = from.sampleIndex;
            to.counter = from.counter;
            to.loopFlags = from.loopFlags;
            to.manualLoop = from.manualLoop;
            to.envelope = from.envelope;
            to.phase = from.phase;
        }

        template <typename To, typename From>
        void copyDecoder(To &to, const From &from)
        {
            to.pcm = from.pcm;
            to.history1 = from.history1;
            to.history2 = from.history2;
            to.previous = from.previous;
            to.current = from.current;
        }

        template <typename A, typename B>
        bool sameVoice(const A &a, const B &b)
        {
            return a.startA == b.startA && a.loopStartA == b.loopStartA && a.nextA == b.nextA &&
                   a.sampleIndex == b.sampleIndex && a.counter == b.counter && a.loopFlags == b.loopFlags &&
                   a.manualLoop == b.manualLoop && a.envelope == b.envelope && a.phase == b.phase;
        }

        template <typename A, typename B>
        bool sameDecoder(const A &a, const B &b)
        {
            return a.pcm == b.pcm && a.history1 == b.history1 && a.history2 == b.history2 && a.previous == b.previous &&
                   a.current == b.current;
        }

        uint64_t verifyReportFrames()
        {
            return 48000u * 20u;
        }
    }

    void IopSpu2::setEngineMode(EngineMode mode)
    {
        if (mode == m_engineMode)
            return;
        if (m_engineMode == EngineMode::Native)
            engineStateOut();
        m_engineMode = mode;
        if (mode != EngineMode::Native)
            m_shadows.reset(); // the HD audio shadows follow the native engine only
        if (mode == EngineMode::Off)
        {
            m_engine.reset();
            for (uint32_t core = 0u; core < kCores; ++core)
                wireInput(core);
            return;
        }
        if (!m_engine)
            m_engine = std::make_unique<SndEngine>();
        engineStateIn(true);
        for (uint32_t core = 0u; core < kCores; ++core)
            wireInput(core);
        m_verify = {};
        std::fprintf(stderr, "[snd-native] %s (finding 014)\n",
                     mode == EngineMode::Native ? "native engine renders the SPU2" : "verify: native engine against IopSpu2");
    }

    // Finding 014: the states of the 2026-11-06 session hold TO7FIELD.CVM data over the resident system bank SYS.SE2's BD
    // (SPU2 RAM bytes 0x1bbb40-0x1cffff; identical in every clean state), so the menu sounds play garbage that can loop
    // (the "titttt" of fight-728). Read only: one log line after a state load, no change to the state or the sound.
    void IopSpu2::reportSystemBank() const
    {
        constexpr size_t kFirst = 0x1bbb40u / 2u;
        constexpr size_t kEnd = 0x1d0000u / 2u;
        constexpr uint64_t kCleanHash = 0xe1e2b0fc592ffc7full; // FNV-1a 64 of the range in a clean state
        if (m_ram.size() < kEnd)
            return;
        uint64_t hash = 1469598103934665603ull;
        bool empty = true;
        for (size_t i = kFirst; i < kEnd; ++i)
        {
            const uint16_t word = m_ram[i];
            empty = empty && word == 0u;
            hash = (hash ^ (word & 0xFFu)) * 1099511628211ull;
            hash = (hash ^ (word >> 8u)) * 1099511628211ull;
        }
        if (hash == kCleanHash)
            return;
        std::fprintf(stderr, "[spu2] state load: SPU2 RAM 0x1bbb40-0x1cffff (the system sound bank SYS.SE2's samples) %s (hash %016llx, clean %016llx)%s\n",
                     empty ? "is empty (the bank was not loaded yet when the state was saved?)" : "differs from the disc's bank",
                     static_cast<unsigned long long>(hash), static_cast<unsigned long long>(kCleanHash),
                     empty ? "" : ": menu sounds from this state may play garbage (a state of the 2026-11-06 session, finding 014; use a repaired copy)");
    }

    // The engine's state into this class's fields (before a save, or when leaving native mode).
    void IopSpu2::engineStateOut()
    {
        if (m_engineMode != EngineMode::Native || !m_engine)
            return;
        m_regs = m_engine->regs;
        std::copy(m_engine->ram.begin(), m_engine->ram.end(), m_ram.begin());
        for (uint32_t core = 0u; core < kCores; ++core)
            for (uint32_t voice = 0u; voice < kVoices; ++voice)
            {
                copyVoice(m_voices[core][voice], m_engine->voices[core][voice]);
                copyDecoder(m_decoders[core][voice], m_engine->decoders[core][voice]);
            }
        m_endx = m_engine->endx;
        m_transferAddress = m_engine->transferAddress;
        m_interpolation = m_engine->interpolation;
        m_wide = m_engine->wide;
    }

    // This class's fields into the engine (after a state load, entering a mode, a verify resync). `transient` also
    // copies what a save state leaves out (ADMA stream, reverb histories), so both continue from the same point.
    void IopSpu2::engineStateIn(bool transient)
    {
        if (!m_engine)
            return;
        SndEngine &e = *m_engine;
        e.regs = m_regs;
        e.gainStale = true;
        std::copy(m_ram.begin(), m_ram.end(), e.ram.begin());
        for (uint32_t core = 0u; core < kCores; ++core)
            for (uint32_t voice = 0u; voice < kVoices; ++voice)
            {
                copyVoice(e.voices[core][voice], m_voices[core][voice]);
                copyDecoder(e.decoders[core][voice], m_decoders[core][voice]);
            }
        e.endx = m_endx;
        e.transferAddress = m_transferAddress;
        e.interpolation = m_interpolation;
        e.wide = m_wide;
        if (!transient)
            return;
        for (uint32_t core = 0u; core < kCores; ++core)
        {
            e.adma[core].source = m_adma[core].source;
            e.adma[core].bytes = m_adma[core].bytes;
            e.adma[core].position = m_adma[core].position;
            e.adma[core].index = m_adma[core].index;
            e.adma[core].left = m_adma[core].left;
            e.adma[core].right = m_adma[core].right;
            e.staged[core].source = g_stagedAdma[core].source;
            e.staged[core].position = g_stagedAdma[core].position;
            e.staged[core].valid = g_stagedAdma[core].valid;
            e.staged[core].data = g_stagedAdma[core].data;
            e.reverb[core].in = m_reverb[core].in;
            e.reverb[core].out = m_reverb[core].out;
            e.reverb[core].current = m_reverb[core].current;
            e.reverb[core].frame = m_reverb[core].frame;
            if (m_engineMode == EngineMode::Verify && m_input[core].source)
            {
                SndPcmInput &in = e.input[core];
                in.block = m_input[core].block;
                in.count = m_input[core].count;
                in.index = m_input[core].index;
                in.last = m_input[core].last;
                m_inputTap[core].clear();
                m_inputTapRead[core] = 0u;
                m_inputTapSizes[core].clear();
                m_inputTapPull[core] = 0u;
            }
        }
    }

    void IopSpu2::renderNative(uint64_t samples, bool quiet)
    {
        if (audioDisabled())
        {
            m_engine->skip(samples);
            shadowsDo([&](SndEngine &e) { e.skip(samples); });
            return;
        }
        const size_t capacity = m_flushFrames;
        while (samples != 0u)
        {
            const size_t frames = static_cast<size_t>(std::min<uint64_t>(samples, capacity - m_audioFrames));
            m_engine->render(m_audioBuffer.data() + m_audioFrames * 2u, frames, quiet);
            if (m_shadows)
            {
                for (auto &shadow : m_shadows->list)
                    shadow->engine.render(shadow->buffer.data() + m_audioFrames * 2u, frames);
                m_shadows->trim();
            }
            m_audioFrames += frames;
            samples -= frames;
            if (m_audioFrames == capacity)
                flushAudio();
        }
    }

    void IopSpu2::verifyMismatch(const char *what, uint32_t detail, int32_t expected, int32_t actual)
    {
        if (m_verify.logged >= 20u)
            return;
        ++m_verify.logged;
        std::fprintf(stderr, "[snd-native] verify mismatch: %s 0x%x: IopSpu2 %d, engine %d (cycle %llu)\n", what, detail,
                     expected, actual, static_cast<unsigned long long>(m_cycle));
    }

    // The whole state compared (once a second of SPU2 time, and after an output mismatch to say where).
    bool IopSpu2::verifyState(bool report)
    {
        const SndEngine &e = *m_engine;
        auto bad = [&](const char *what, uint32_t detail, int32_t expected, int32_t actual)
        {
            if (report)
                verifyMismatch(what, detail, expected, actual);
            return false;
        };
        for (uint32_t i = 0u; i < m_regs.size(); ++i)
            if (m_regs[i] != e.regs[i])
                return bad("register", i * 2u, m_regs[i], e.regs[i]);
        for (uint32_t core = 0u; core < kCores; ++core)
        {
            for (uint32_t voice = 0u; voice < kVoices; ++voice)
            {
                const Voice &a = m_voices[core][voice];
                const SndEngine::Voice &b = e.voices[core][voice];
                if (!sameVoice(a, b))
                {
                    if (report && m_verify.logged < 20u)
                        std::fprintf(stderr, "[snd-native]   core %u voice %u: IopSpu2 nax %05x env %08x phase %u idx %u cnt %d, "
                                             "engine nax %05x env %08x phase %u idx %u cnt %d\n",
                                     core, voice, a.nextA, a.envelope, a.phase, a.sampleIndex, a.counter, b.nextA, b.envelope,
                                     b.phase, b.sampleIndex, b.counter);
                    return bad("voice state", core * 32u + voice, a.envelope, b.envelope);
                }
                if (!sameDecoder(m_decoders[core][voice], e.decoders[core][voice]) ||
                    m_interpolation[core][voice] != e.interpolation[core][voice])
                    return bad("voice decoder", core * 32u + voice, m_decoders[core][voice].current,
                               e.decoders[core][voice].current);
            }
            if (m_endx[core] != e.endx[core])
                return bad("ENDX", core, static_cast<int32_t>(m_endx[core]), static_cast<int32_t>(e.endx[core]));
            if (m_transferAddress[core] != e.transferAddress[core])
                return bad("TSA", core, static_cast<int32_t>(m_transferAddress[core]),
                           static_cast<int32_t>(e.transferAddress[core]));
        }
        if (std::memcmp(m_ram.data(), e.ram.data(), m_ram.size() * sizeof(uint16_t)) != 0)
        {
            for (uint32_t i = 0u; i < m_ram.size(); ++i)
                if (m_ram[i] != e.ram[i])
                    return bad("SPU2 RAM", i, m_ram[i], e.ram[i]);
        }
        return true;
    }

    // One advanceTo's worth of samples: the engine renders the same frames, compared with what this class mixed.
    void IopSpu2::verifyBatch(uint64_t samples)
    {
        m_verifyEngine.resize(static_cast<size_t>(samples) * 2u);
        for (uint64_t done = 0u; done < samples;)
        {
            const size_t frames = static_cast<size_t>(std::min<uint64_t>(samples - done, SndEngine::kMaxFrames));
            m_engine->render(m_verifyEngine.data() + done * 2u, frames);
            done += frames;
        }
        m_verify.frames += samples;
        bool good = true;
        for (size_t i = 0u; i < m_verifyEngine.size(); ++i)
        {
            if (m_verifyEngine[i] != m_verifyReference[i])
            {
                ++m_verify.badFrames;
                verifyMismatch(i & 1u ? "output right, frame" : "output left, frame", static_cast<uint32_t>(i / 2u),
                               m_verifyReference[i], m_verifyEngine[i]);
                good = false;
                break;
            }
        }
        m_verify.sinceState += samples;
        if (!good || m_verify.sinceState >= 48000u)
        {
            m_verify.sinceState = 0u;
            ++m_verify.stateChecks;
            if (!verifyState(true))
            {
                ++m_verify.badStates;
                good = false;
            }
        }
        if (!good)
        {
            ++m_verify.resyncs;
            engineStateIn(true);
        }
        m_verify.sinceReport += samples;
        if (m_verify.sinceReport >= verifyReportFrames())
        {
            m_verify.sinceReport = 0u;
            std::fprintf(stderr, "[snd-native] verify: %llu frames, %llu differ; %llu reads, %llu differ; %llu state checks, "
                                 "%llu differ; %llu resyncs\n",
                         static_cast<unsigned long long>(m_verify.frames), static_cast<unsigned long long>(m_verify.badFrames),
                         static_cast<unsigned long long>(m_verify.reads), static_cast<unsigned long long>(m_verify.badReads),
                         static_cast<unsigned long long>(m_verify.stateChecks),
                         static_cast<unsigned long long>(m_verify.badStates),
                         static_cast<unsigned long long>(m_verify.resyncs));
        }
    }
}
