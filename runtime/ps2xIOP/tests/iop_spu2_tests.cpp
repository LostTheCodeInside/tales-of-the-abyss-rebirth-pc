#include "emulator/core/iop_memory.h"
#include "emulator/devices/iop_spu2.h"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <random>
#include <string>
#include <string_view>
#include <vector>

namespace
{
    using namespace ps2x::iop::detail;

    int g_failures = 0;
    // Every test runs in each mode of IopSpu2: its own mixer, the native engine (finding 014), and verify (both).
    IopSpu2::EngineMode g_mode = IopSpu2::EngineMode::Off;
    const char *g_modeName = "off";

    void expect(bool condition, std::string_view what)
    {
        if (!condition)
        {
            ++g_failures;
            std::cerr << "FAILED [" << g_modeName << "]: " << what << "\n";
        }
    }

    constexpr uint32_t kSpu = 0x1F900000u;
    constexpr uint32_t kBlockHalfwords = 8u;

    struct Rig
    {
        IopMemory memory;
        IopSpu2 spu2;
        uint64_t clock = 0u;

        Rig()
        {
            spu2.setEngineMode(g_mode);
            memory.attachSpu2(&spu2, &clock);
        }

        ~Rig()
        {
            expect(spu2.verifyMismatches() == 0u, "verify mode finds no difference between IopSpu2 and the engine");
        }

        void write(uint32_t offset, uint16_t value) { memory.write16(kSpu + offset, value); }
        uint16_t read(uint32_t offset) { return memory.read16(kSpu + offset); }
        void samples(uint64_t count) { clock += count * IopSpu2::kCyclesPerSample; }

        void uploadBlocks(uint32_t address, const uint8_t *flags, uint32_t blocks)
        {
            write(0x1A8, static_cast<uint16_t>(address >> 16));
            write(0x1AA, static_cast<uint16_t>(address));
            for (uint32_t block = 0; block < blocks; ++block)
                for (uint32_t half = 0; half < kBlockHalfwords; ++half)
                    write(0x1AC, half == 0u ? static_cast<uint16_t>(flags[block] << 8) : uint16_t{0x1111});
        }

        void setupVoice(uint32_t voice, uint32_t start, uint16_t pitch)
        {
            write(voice * 0x10u + 4u, pitch);
            write(voice * 0x10u + 6u, 0x000Fu);
            write(voice * 0x10u + 8u, 0x0000u);
            write(0x1C0u + voice * 0xCu, static_cast<uint16_t>(start >> 16));
            write(0x1C2u + voice * 0xCu, static_cast<uint16_t>(start));
        }

        uint32_t nax(uint32_t voice)
        {
            return (static_cast<uint32_t>(read(0x1C8u + voice * 0xCu)) << 16) | read(0x1CAu + voice * 0xCu);
        }
    };

    void testStreamLoop()
    {
        Rig rig;
        const uint8_t flags[4] = {0x4, 0x0, 0x0, 0x3};
        rig.uploadBlocks(0x5000u, flags, 4u);
        expect(rig.spu2.ram()[0x5000u] == 0x0400u, "PIO writes the block header into SPU2 RAM");
        expect(rig.spu2.ram()[0x5001u] == 0x1111u, "PIO advances the transfer address");
        rig.setupVoice(3u, 0x5000u, 0x1000u);
        rig.write(0x1A0, 1u << 3);
        expect(rig.nax(3u) == 0x5000u, "key on points NAX at the start address");
        rig.samples(29u);
        expect(rig.nax(3u) >= 0x5008u && rig.nax(3u) < 0x5010u, "NAX is in the second block after 29 samples at pitch 0x1000");
        expect((rig.read(0x340) & (1u << 3)) == 0u, "no ENDX before the loop end");
        rig.samples(28u * 3u);
        expect((rig.read(0x340) & (1u << 3)) != 0u, "ENDX set at the loop-end block");
        expect(rig.nax(3u) >= 0x5000u && rig.nax(3u) < 0x5008u, "loop repeat jumps back to the loop-start block");
        expect(rig.spu2.loopAddress(0u, 3u) == 0x5000u, "loop-start flag sets LSAX");
        expect(rig.read(3u * 0x10u + 0xAu) != 0u, "envelope still up while looping");
        rig.write(0x340, 0xFFFFu);
        expect((rig.read(0x340) & (1u << 3)) == 0u, "writing ENDX clears it");
    }

    void testEndWithoutRepeatStopsEnvelope()
    {
        Rig rig;
        const uint8_t flags[2] = {0x4, 0x1};
        rig.uploadBlocks(0x6000u, flags, 2u);
        rig.setupVoice(0u, 0x6000u, 0x1000u);
        rig.write(0x1A0, 1u);
        rig.samples(10u);
        expect(rig.read(0xAu) != 0u, "attack raises ENVX");
        rig.samples(28u * 2u);
        expect(rig.read(0xAu) == 0u, "loop end without repeat silences the voice");
        expect((rig.read(0x340) & 1u) != 0u, "ENDX set for the stopped voice");
    }

    void testHalfPitch()
    {
        Rig rig;
        const uint8_t flags[4] = {0x4, 0x0, 0x0, 0x3};
        rig.uploadBlocks(0x7000u, flags, 4u);
        rig.setupVoice(20u, 0x7000u, 0x0800u);
        rig.write(0x1A2, 1u << 4);
        rig.samples(54u);
        expect(rig.nax(20u) >= 0x7000u && rig.nax(20u) < 0x7008u, "half pitch consumes half as many samples");
        rig.samples(6u);
        expect(rig.nax(20u) >= 0x7008u && rig.nax(20u) < 0x7010u, "half pitch reaches the second block after 60 samples");
    }

    void testCore1AndKeyOnIsolation()
    {
        Rig rig;
        const uint8_t flags[2] = {0x4, 0x3};
        rig.uploadBlocks(0x8000u, flags, 2u);
        rig.setupVoice(1u, 0x8000u, 0x1000u);
        rig.setupVoice(17u, 0x8000u, 0x1000u);
        rig.write(0x1A0, 1u << 1);
        expect(rig.spu2.envelope(0u, 17u) == 0 && rig.nax(17u) == 0u, "a 16-bit KON0 write does not key on KON1 voices");
        rig.write(0x400u + 0x1C0u, 0u);
        rig.write(0x400u + 0x1C2u, 0x8000u);
        rig.write(0x400u + 4u, 0x1000u);
        rig.write(0x400u + 6u, 0x000Fu);
        rig.write(0x400u + 0x1A0u, 1u);
        rig.samples(40u);
        rig.spu2.advanceTo(rig.clock);
        expect(rig.spu2.nextAddress(1u, 0u) >= 0x8008u, "core 1 voices play");
        expect(rig.spu2.nextAddress(0u, 1u) >= 0x8008u, "core 0 voice keeps playing");
    }

    void testDmaCopiesIntoSpuRam()
    {
        Rig rig;
        for (uint32_t i = 0; i < 64u; ++i)
            rig.memory.write8(0x10000u + i, static_cast<uint8_t>(i));
        rig.write(0x1A8, 0u);
        rig.write(0x1AA, 0x2400u);
        rig.memory.write32(0x1F8010C0u, 0x10000u);
        rig.memory.write32(0x1F8010C4u, (1u << 16) | 16u);
        rig.memory.write32(0x1F8010C8u, 0x01000201u);
        expect(rig.spu2.ram()[0x2400u] == 0x0100u && rig.spu2.ram()[0x241Fu] == 0x3F3Eu, "DMA channel 4 writes IOP RAM into SPU2 RAM at TSA");
        expect(rig.spu2.transferAddress(0u) == 0x2420u, "DMA advances TSA");
        expect((rig.read(0x344) & 0x80u) != 0u, "DMA start sets the STATX ready bit");
        const auto dma = rig.memory.takeDmaStart();
        expect(dma.has_value() && dma->irq == 0x24, "DMA completion interrupt is scheduled");
    }

    void testStereoPcmAndState()
    {
        Rig rig;
        std::vector<int16_t> output;
        rig.spu2.setAudioSink([&](std::span<const int16_t> samples) { output.insert(output.end(), samples.begin(), samples.end()); });
        const uint8_t flags[2] = {0x4, 0x3};
        rig.uploadBlocks(0x5000u, flags, 2u);
        rig.setupVoice(0u, 0x5000u, 0x1000u);
        rig.write(0u, 0x3FFFu);
        rig.write(2u, 0x2000u);
        rig.write(0x188u, 1u);
        rig.write(0x190u, 1u);
        rig.write(0x198u, 0xC00u);
        rig.write(0x19Au, 0x4000u);
        rig.write(0x760u, 0x3FFFu);
        rig.write(0x762u, 0x3FFFu);
        rig.write(0x598u, 0x0Cu); // core 1 MMIX: external input (core 0) dry L/R
        rig.write(0x59Au, 0x4000u);
        rig.write(0x788u, 0x3FFFu);
        rig.write(0x78Au, 0x3FFFu);
        rig.write(0x790u, 0x7FFFu);
        rig.write(0x792u, 0x7FFFu);
        rig.write(0x1A0u, 1u);
        rig.write(0xAu, 0x7FFFu);
        rig.samples(8u);
        rig.spu2.advanceTo(rig.clock);
        rig.spu2.flushAudio();
        expect(output.size() == 16u && output[14] >= 4000 && output[14] < 4096 && output[15] >= 2000 && output[15] < 2048,
               "Gaussian interpolation preserves steady ADPCM levels and stereo balance through both cores");
        rig.write(4u, 0x1234u);
        rig.samples(17u);
        rig.spu2.advanceTo(rig.clock);
        rig.spu2.flushAudio();
        ps2x::state::Writer saved;
        rig.spu2.serialize(saved);
        output.clear();
        rig.samples(87u);
        rig.spu2.advanceTo(rig.clock);
        rig.spu2.flushAudio();
        const auto expected = output;
        output.clear();
        ps2x::state::Reader reader(saved.data().data(), saved.data().size());
        rig.spu2.serialize(reader);
        rig.spu2.advanceTo(rig.clock);
        rig.spu2.flushAudio();
        expect(output == expected && reader.remaining() == 0u, "save state restores decoder history and fractional pitch exactly");
        output.clear();
        rig.write(0x190u, 0u);
        rig.samples(4u);
        rig.spu2.advanceTo(rig.clock);
        rig.spu2.flushAudio();
        expect(output.size() == 8u && output[0] > 0 && output[1] == 0, "voice mixer masks silence one stereo channel");
        output.clear();
        rig.write(0x1A4u, 1u);
        rig.samples(200u);
        rig.spu2.advanceTo(rig.clock);
        rig.spu2.flushAudio();
        expect(output.size() == 400u && output[398] == 0 && output[399] == 0, "key off releases audible PCM to silence");
    }
    // A deterministic host source: a sawtooth per channel, now and then fewer frames than asked (an underrun).
    struct TestSource
    {
        uint32_t phase = 0u;
        uint32_t calls = 0u;
        size_t operator()(int16_t *frames, size_t count)
        {
            ++calls;
            const size_t n = calls % 7u == 0u ? count / 3u : (calls % 11u == 0u ? 0u : count);
            for (size_t i = 0u; i < n; ++i, ++phase)
            {
                frames[i * 2u] = static_cast<int16_t>((phase * 97u) & 0x7FFFu) - 0x4000;
                frames[i * 2u + 1u] = static_cast<int16_t>((phase * 61u) & 0x7FFFu) - 0x4000;
            }
            return n;
        }
    };

    // The host input source plays where ADMA does: BVOL and MMIX's ADMA dry bits apply, the same in every mode.
    void testInputSource()
    {
        Rig rig;
        std::vector<int16_t> output;
        rig.spu2.setAudioSink([&](std::span<const int16_t> samples) { output.insert(output.end(), samples.begin(), samples.end()); });
        rig.write(0x598u, 0x00CCu); // core 1 MMIX: external input (core 0) and ADMA input dry
        rig.write(0x198u, 0x0000u);
        rig.write(0x19Au, 0x4000u);
        rig.write(0x59Au, 0x4000u);
        rig.write(0x760u, 0x3FFFu);
        rig.write(0x762u, 0x3FFFu);
        rig.write(0x788u, 0x3FFFu); // core 1 MVOL
        rig.write(0x78Au, 0x3FFFu);
        rig.write(0x794u, 0x7FFFu); // core 1 BVOL (ADMA input volume)
        rig.write(0x796u, 0x7FFFu);
        TestSource reference;
        rig.spu2.setInputSource(1u, TestSource{});
        rig.samples(3000u);
        rig.spu2.advanceTo(rig.clock);
        rig.spu2.flushAudio();
        std::vector<int16_t> expected(6000u);
        size_t filled = 0u, last = 0u;
        int16_t lastL = 0, lastR = 0;
        std::array<int16_t, 512> block{};
        size_t count = 0u, index = 0u;
        for (size_t f = 0u; f < 3000u; ++f)
        {
            if (index >= count)
            {
                count = reference(block.data(), 256u);
                index = 0u;
            }
            if (count != 0u && index < count)
            {
                lastL = block[index * 2u];
                lastR = block[index * 2u + 1u];
                ++index;
            }
            // BVOL 0x7FFF, MVOL 0x3FFF<<1 = 0x7FFE: two scalings by (x * v) >> 15
            expected[f * 2u] = static_cast<int16_t>((((lastL * 0x7FFF) >> 15) * 0x7FFE) >> 15);
            expected[f * 2u + 1u] = static_cast<int16_t>((((lastR * 0x7FFF) >> 15) * 0x7FFE) >> 15);
            ++filled;
        }
        (void)last;
        expect(output == expected, "the host source plays as the core's ADMA input, underruns hold the last frame");
        rig.spu2.setInputSource(1u, {});
        output.clear();
        rig.samples(10u);
        rig.spu2.advanceTo(rig.clock);
        rig.spu2.flushAudio();
        expect(output.size() == 20u && output[18] == 0 && output[19] == 0, "an empty source goes back to the (idle) ADMA input");
    }

    // Random register traffic into two IopSpu2s, one mixing itself and one through the native engine: every output
    // sample, every register read and the final state must be equal (finding 014, bit-exact engine).
    struct FuzzPair
    {
        IopSpu2 reference;
        IopSpu2 native;
        std::vector<int16_t> referenceOut;
        std::vector<int16_t> nativeOut;
        uint64_t cycle = 0u;
        uint64_t badReads = 0u;

        FuzzPair()
        {
            reference.setEngineMode(IopSpu2::EngineMode::Off);
            native.setEngineMode(IopSpu2::EngineMode::Native);
            reference.setAudioSink([&](std::span<const int16_t> s) { referenceOut.insert(referenceOut.end(), s.begin(), s.end()); });
            native.setAudioSink([&](std::span<const int16_t> s) { nativeOut.insert(nativeOut.end(), s.begin(), s.end()); });
        }

        void write(uint32_t offset, uint16_t value)
        {
            reference.write16(kSpu + offset, value, cycle);
            native.write16(kSpu + offset, value, cycle);
        }

        void read(uint32_t offset)
        {
            if (reference.read16(kSpu + offset, cycle) != native.read16(kSpu + offset, cycle))
                ++badReads;
        }

        void advance(uint64_t samples)
        {
            cycle += samples * IopSpu2::kCyclesPerSample;
            reference.advanceTo(cycle);
            native.advanceTo(cycle);
        }
    };

    std::vector<uint8_t> randomAdpcm(std::mt19937 &rng, size_t blocks)
    {
        static constexpr uint8_t kFlags[] = {0x0, 0x0, 0x0, 0x0, 0x4, 0x2, 0x6, 0x3, 0x1, 0x7};
        std::vector<uint8_t> data(blocks * 16u);
        for (size_t block = 0u; block < blocks; ++block)
        {
            data[block * 16u] = static_cast<uint8_t>((rng() % 5u) << 4u | (rng() % 13u));
            data[block * 16u + 1u] = kFlags[rng() % sizeof(kFlags)];
            for (size_t i = 2u; i < 16u; ++i)
                data[block * 16u + i] = static_cast<uint8_t>(rng());
        }
        return data;
    }

    void testFuzzNativeEngine(uint32_t seed, uint32_t steps)
    {
        std::mt19937 rng(seed);
        FuzzPair pair;
        auto pick = [&](uint32_t n) { return static_cast<uint32_t>(rng() % n); };
        // Sample data in the first 512 KB of SPU2 RAM, through the DMA path of both.
        const std::vector<uint8_t> adpcm = randomAdpcm(rng, 0x8000u);
        for (uint32_t core = 0u; core < 2u; ++core)
        {
            pair.write(core * 0x400u + 0x1A8u, 0u);
            pair.write(core * 0x400u + 0x1AAu, static_cast<uint16_t>(core * 0x8000u));
            pair.reference.dmaWrite(core, adpcm.data() + core * 0x10000u, 0x10000u, pair.cycle);
            pair.native.dmaWrite(core, adpcm.data() + core * 0x10000u, 0x10000u, pair.cycle);
        }
        std::vector<std::vector<uint8_t>> admaBuffers;
        for (uint32_t step = 0u; step < steps; ++step)
        {
            const uint32_t core = pick(2u);
            const uint32_t base = core * 0x400u;
            const uint32_t voice = pick(24u);
            switch (pick(16u))
            {
            case 0:
            case 1:
            {
                static constexpr uint32_t kParams[] = {0u, 2u, 4u, 6u, 8u, 4u, 6u, 8u, 0xAu};
                const uint32_t param = kParams[pick(9u)];
                uint16_t value = static_cast<uint16_t>(rng());
                if (param <= 2u && pick(4u) != 0u)
                    value &= 0x7FFFu;
                if (param == 4u)
                    value = static_cast<uint16_t>(pick(8u) == 0u ? 0u : rng() % 0x4400u);
                pair.write(base + voice * 0x10u + param, value);
                break;
            }
            case 2:
            {
                const uint32_t reg = pick(6u);
                const uint32_t address = pick(0x40000u) * (pick(4u) == 0u ? 1u : 8u);
                pair.write(base + 0x1C0u + voice * 0xCu + reg * 2u,
                           static_cast<uint16_t>(reg % 2u == 0u ? address >> 16 : address));
                break;
            }
            case 3:
            case 4:
                pair.write(base + 0x1A0u + pick(2u) * 2u, static_cast<uint16_t>(rng() & rng()));
                break;
            case 5:
                pair.write(base + 0x1A4u + pick(2u) * 2u, static_cast<uint16_t>(rng() & rng() & rng()));
                break;
            case 6:
                pair.write(base + 0x188u + pick(8u) * 2u, static_cast<uint16_t>(rng()));
                break;
            case 7:
                pair.write(base + 0x198u, static_cast<uint16_t>(rng() & 0xFFFu));
                pair.write(base + 0x19Au, static_cast<uint16_t>((pick(8u) != 0u ? 0x4000u : 0u) | (pick(2u) ? 0x80u : 0u)));
                break;
            case 8:
            {
                // Reverb: work area at the top of RAM (ESA, EEA) and its 22 address registers inside it.
                const uint32_t esa = 0x80000u + pick(0x40u) * 0x1000u;
                pair.write(base + 0x2E0u, static_cast<uint16_t>(esa >> 16));
                pair.write(base + 0x2E2u, static_cast<uint16_t>(esa));
                pair.write(base + 0x33Cu, static_cast<uint16_t>(0x8u + pick(8u)));
                for (uint32_t r = 0u; r < 22u; ++r)
                {
                    const uint32_t offset = pick(0x2000u);
                    pair.write(base + 0x2E4u + r * 4u, static_cast<uint16_t>(offset >> 16));
                    pair.write(base + 0x2E6u + r * 4u, static_cast<uint16_t>(offset));
                }
                break;
            }
            case 9:
            {
                const uint32_t shared = 0x760u + core * 0x28u;
                pair.write(shared + pick(20u) * 2u, static_cast<uint16_t>(pick(3u) == 0u ? rng() : rng() & 0x7FFFu));
                break;
            }
            case 10:
            {
                admaBuffers.emplace_back(0x400u * (1u + pick(8u)));
                for (auto &b : admaBuffers.back())
                    b = static_cast<uint8_t>(rng());
                pair.reference.admaStart(core, admaBuffers.back().data(), admaBuffers.back().size(), pair.cycle);
                pair.native.admaStart(core, admaBuffers.back().data(), admaBuffers.back().size(), pair.cycle);
                break;
            }
            case 11:
            {
                static constexpr uint32_t kReads[] = {0xAu, 0x1C8u, 0x1CAu, 0x340u, 0x342u, 0x1A8u, 0x1AAu, 0x1C4u, 0x1C6u, 0x344u};
                const uint32_t r = kReads[pick(10u)];
                pair.read(base + (r == 0xAu ? voice * 0x10u + r : (r >= 0x1C4u && r <= 0x1CAu ? voice * 0xCu + r : r)));
                break;
            }
            case 12:
                pair.write(base + 0x340u + pick(2u) * 2u, 0xFFFFu);
                break;
            case 13:
                if (pick(3u) == 0u)
                {
                    pair.reference.setInputSource(core, {});
                    pair.native.setInputSource(core, {});
                }
                else
                {
                    const TestSource source{pick(1000u), pick(5u)};
                    pair.reference.setInputSource(core, source);
                    pair.native.setInputSource(core, source);
                }
                break;
            default:
                pair.advance(1u + pick(pick(4u) == 0u ? 3000u : 200u));
                break;
            }
        }
        pair.advance(48000u);
        pair.reference.flushAudio();
        pair.native.flushAudio();
        size_t firstBad = pair.referenceOut.size();
        for (size_t i = 0u; i < std::min(pair.referenceOut.size(), pair.nativeOut.size()); ++i)
            if (pair.referenceOut[i] != pair.nativeOut[i])
            {
                firstBad = i;
                break;
            }
        size_t nonZero = 0u;
        for (const int16_t v : pair.referenceOut)
            nonZero += v != 0;
        const std::string tag = "seed " + std::to_string(seed) + ": ";
        expect(pair.referenceOut.size() == pair.nativeOut.size(), tag + "the engine renders as many frames");
        expect(firstBad == pair.referenceOut.size(),
               tag + "every output sample equal (first difference at sample " + std::to_string(firstBad) + " of " +
                   std::to_string(pair.referenceOut.size()) + ")");
        expect(pair.badReads == 0u, tag + "every register read equal");
        expect(nonZero > pair.referenceOut.size() / 10u, tag + "the fuzz makes sound (" + std::to_string(nonZero) + " non-zero)");
        bool sameRam = true;
        for (size_t i = 0u; i < pair.reference.ram().size(); ++i)
            sameRam = sameRam && pair.reference.ram()[i] == pair.native.ram()[i];
        expect(sameRam, tag + "SPU2 RAM equal (reverb writes)");
        for (uint32_t core = 0u; core < 2u; ++core)
        {
            expect(pair.reference.endFlags(core) == pair.native.endFlags(core), tag + "ENDX equal");
            for (uint32_t voice = 0u; voice < 24u; ++voice)
                expect(pair.reference.nextAddress(core, voice) == pair.native.nextAddress(core, voice) &&
                           pair.reference.envelope(core, voice) == pair.native.envelope(core, voice),
                       tag + "voice address and envelope equal");
        }
        // A save state made in native mode carries over to the reference and back.
        ps2x::state::Writer saved;
        pair.native.serialize(saved);
        IopSpu2 restored;
        restored.setEngineMode(IopSpu2::EngineMode::Off);
        ps2x::state::Reader reader(saved.data().data(), saved.data().size());
        restored.serialize(reader);
        bool sameState = reader.remaining() == 0u;
        for (size_t i = 0u; i < restored.ram().size(); ++i)
            sameState = sameState && restored.ram()[i] == pair.native.ram()[i];
        for (uint32_t core = 0u; core < 2u; ++core)
            for (uint32_t voice = 0u; voice < 24u; ++voice)
                sameState = sameState && restored.nextAddress(core, voice) == pair.native.nextAddress(core, voice) &&
                            restored.envelope(core, voice) == pair.native.envelope(core, voice);
        expect(sameState, tag + "a native-mode save state loads into the reference");
    }
    // SND_BENCH=1: host time per output frame of IopSpu2 and of the engine on a game-like load (both cores' 48 voices
    // looping, reverb on, a register write every 200 frames as at the CSL tick of 240 Hz).
    void benchmark()
    {
        for (const auto mode : {IopSpu2::EngineMode::Off, IopSpu2::EngineMode::Native})
        {
            std::mt19937 rng(7u);
            IopSpu2 spu2;
            spu2.setEngineMode(mode);
            size_t sink = 0u;
            spu2.setAudioSink([&](std::span<const int16_t> s) { sink += s.size(); });
            const std::vector<uint8_t> adpcm = randomAdpcm(rng, 0x4000u);
            uint64_t cycle = 0u;
            auto w = [&](uint32_t offset, uint16_t value) { spu2.write16(kSpu + offset, value, cycle); };
            w(0x1A8u, 0u);
            w(0x1AAu, 0u);
            spu2.dmaWrite(0u, adpcm.data(), adpcm.size(), cycle);
            for (uint32_t core = 0u; core < 2u; ++core)
            {
                const uint32_t base = core * 0x400u;
                for (uint32_t v = 0u; v < 24u; ++v)
                {
                    w(base + v * 0x10u + 0u, 0x2000u);
                    w(base + v * 0x10u + 2u, 0x2000u);
                    w(base + v * 0x10u + 4u, static_cast<uint16_t>(0x800u + rng() % 0x1800u));
                    w(base + v * 0x10u + 6u, 0x00FFu);
                    w(base + v * 0x10u + 8u, 0x1FC0u);
                    w(base + 0x1C0u + v * 0xCu, 0u);
                    w(base + 0x1C2u + v * 0xCu, static_cast<uint16_t>((rng() % 0x1000u) * 8u));
                }
                w(base + 0x188u, 0xFFFFu); w(base + 0x18Au, 0xFFu); w(base + 0x190u, 0xFFFFu); w(base + 0x192u, 0xFFu);
                w(base + 0x18Cu, 0xFFFFu); w(base + 0x18Eu, 0xFFu); w(base + 0x194u, 0xFFFFu); w(base + 0x196u, 0xFFu);
                w(base + 0x198u, core ? 0xF0Cu : 0xF00u);
                w(base + 0x19Au, 0x4080u);
                w(base + 0x2E0u, 0x8u); w(base + 0x2E2u, 0u); w(base + 0x33Cu, 0xFu);
                for (uint32_t r = 0u; r < 22u; ++r)
                    w(base + 0x2E6u + r * 4u, static_cast<uint16_t>(rng() % 0x8000u));
                const uint32_t shared = 0x760u + core * 0x28u;
                for (uint32_t r = 0u; r < 20u; ++r)
                    w(shared + r * 2u, static_cast<uint16_t>(rng() % 0x6000u));
                w(base + 0x1A0u, 0xFFFFu);
                w(base + 0x1A2u, 0xFFu);
            }
            const auto start = std::chrono::steady_clock::now();
            const uint64_t frames = 48000u * 20u;
            for (uint64_t done = 0u; done < frames; done += 200u)
            {
                cycle += 200u * IopSpu2::kCyclesPerSample;
                w(static_cast<uint32_t>(rng() % 24u) * 0x10u + 4u, static_cast<uint16_t>(0x800u + rng() % 0x1800u));
            }
            spu2.advanceTo(cycle);
            const double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count();
            std::cout << (mode == IopSpu2::EngineMode::Off ? "IopSpu2" : "engine ") << ": " << ns / frames
                      << " ns per frame (" << sink / 2u << " frames out)\n";
        }
    }
}

// PS2X_SPU2_HEADROOM's limiter (snd_post.h): a quiet signal comes out unchanged kLook - 1 frames later, a loud one
// never above the ceiling, and the gain recovers once it is quiet again.
static void testSpuLimiter()
{
    constexpr size_t kDelay = SpuLimiter::kLook - 1u;
    std::mt19937 rng(7u);
    std::vector<int32_t> in;
    for (size_t i = 0u; i < 96000u; ++i)
    {
        const bool loud = i >= 24000u && i < 48000u;
        in.push_back(static_cast<int32_t>(rng() % (loud ? 196608u : 60000u)) - (loud ? 98304 : 30000));
    }
    SpuLimiter limiter;
    bool quiet = true, ceiling = true, recovered = true;
    for (size_t i = 0u; i < in.size(); ++i)
    {
        const std::array<int16_t, 2> out = limiter.process(in[i], -in[i]);
        const int32_t was = i >= kDelay ? in[i - kDelay] : 0;
        if (i < 24000u && out[0] != was) // the attack starts when the loud part enters the look-ahead
            quiet = false;
        if (std::abs(out[0]) > 31650 || std::abs(out[1]) > 31650)
            ceiling = false;
        if (i >= 90000u && std::abs(out[0] - was) > 1)
            recovered = false;
    }
    expect(quiet, "headroom limiter passes a quiet signal unchanged, kLook - 1 frames late");
    expect(ceiling, "headroom limiter keeps a 3x full scale signal under -0.3 dBFS");
    expect(recovered, "headroom limiter gain recovers after the loud part");
}

int main()
{
    // The tests below check the PS2's own mix (16-bit clamps, no limiter delay): PS2X_SPU2_HEADROOM off unless set.
#ifdef _WIN32
    if (!std::getenv("PS2X_SPU2_HEADROOM"))
        _putenv_s("PS2X_SPU2_HEADROOM", "0");
#else
    setenv("PS2X_SPU2_HEADROOM", "0", 0);
#endif
    testSpuLimiter();
    if (const char *b = std::getenv("SND_BENCH"); b && *b == '1')
    {
        benchmark();
        return 0;
    }
    const std::pair<IopSpu2::EngineMode, const char *> modes[] = {
        {IopSpu2::EngineMode::Off, "off"}, {IopSpu2::EngineMode::Native, "native"}, {IopSpu2::EngineMode::Verify, "verify"}};
    for (const auto &[mode, name] : modes)
    {
        g_mode = mode;
        g_modeName = name;
        testStreamLoop();
        testEndWithoutRepeatStopsEnvelope();
        testHalfPitch();
        testCore1AndKeyOnIsolation();
        testDmaCopiesIntoSpuRam();
        testStereoPcmAndState();
        testInputSource();
    }
    g_mode = IopSpu2::EngineMode::Off;
    g_modeName = "fuzz";
    for (uint32_t seed = 1u; seed <= 24u; ++seed)
        testFuzzNativeEngine(seed, 4000u);
    if (g_failures == 0)
        std::cout << "iop_spu2_tests: all passed\n";
    return g_failures == 0 ? 0 : 1;
}
