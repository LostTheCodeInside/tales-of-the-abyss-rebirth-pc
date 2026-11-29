// CRI_ADX_Driver 0x092c (cri_adxi, base 0x51000 in Tales of the Abyss): the three inner loops of the mixer pass
// 0x540a4, which runs every 256 output samples (187 times a second) on IOP thread 46. In a battle or on a field map
// with ADX music they are 31% of all IOP instructions (docs/findings/009-iop-native.md). Each routine is a block
// (IopNativeRoutine::exitOffset): it runs the loop from its head to its exit exactly as the interpreter would, the
// same loads and stores in the same order (the buffers may overlap), the same final registers and hi/lo, and the
// interpreter's instruction count. Entered at the head with any remaining count, so a call that declines, or an
// earlier pass that ran in the interpreter, comes back to the routine at the next back edge.
#include "cri_adx_mixer.h"

#include "ps2x/iop/cri_mixer.h"

#include "../core/iop_cpu.h"
#include "../core/iop_memory.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace ps2x::iop::detail
{
    namespace
    {
        enum : uint32_t
        {
            V0 = 2,
            V1 = 3,
            A0 = 4,
            A1 = 5,
            A2 = 6,
            A3 = 7,
            T0 = 8,
            T1 = 9,
            T4 = 12,
            S0 = 16,
            S1 = 17,
        };

        constexpr uint32_t kMaxIterations = 1024u; // the mixer runs 8 or 16; a larger count is not this caller

        // Whether the loop's accesses through one base register are all plain, aligned RAM: from base + lo to
        // base + hi + size, the base moving by stride for each of count iterations. The interpreter raises an address
        // error for a misaligned access and goes to hardware outside RAM; the routine declines then. The offsets of
        // every access are multiples of the access size, so the base's alignment is enough.
        bool ramRun(uint32_t base, int32_t lo, int32_t hi, uint32_t size, uint32_t stride, uint32_t count)
        {
            if ((base & (size - 1u)) != 0u)
                return false;
            const int64_t physical = static_cast<int64_t>(IopMemory::physicalAddress(base));
            const int64_t first = physical + lo;
            const int64_t end = physical + hi + static_cast<int64_t>(stride) * (count - 1u) + size;
            return first >= 0 && end <= static_cast<int64_t>(IopMemory::RamSize);
        }

        uint32_t physical(uint32_t address)
        {
            return IopMemory::physicalAddress(address);
        }

        int32_t loadHalf(const uint8_t *ram, uint32_t address)
        {
            int16_t value = 0;
            std::memcpy(&value, ram + physical(address), sizeof(value));
            return value;
        }

        uint32_t loadWord(const uint8_t *ram, uint32_t address)
        {
            uint32_t value = 0u;
            std::memcpy(&value, ram + physical(address), sizeof(value));
            return value;
        }

        void storeHalf(uint8_t *ram, uint32_t address, uint32_t value)
        {
            const uint16_t half = static_cast<uint16_t>(value);
            std::memcpy(ram + physical(address), &half, sizeof(half));
        }

        void storeWord(uint8_t *ram, uint32_t address, uint32_t value)
        {
            std::memcpy(ram + physical(address), &value, sizeof(value));
        }

        // mult rs, rt: the signed 64-bit product into hi/lo (the interpreter's result is final at once).
        void multiply(uint32_t lhs, uint32_t rhs, uint32_t &hi, uint32_t &lo)
        {
            const int64_t product = static_cast<int64_t>(static_cast<int32_t>(lhs)) * static_cast<int64_t>(static_cast<int32_t>(rhs));
            lo = static_cast<uint32_t>(product);
            hi = static_cast<uint32_t>(static_cast<uint64_t>(product) >> 32u);
        }
    }

    // 0x549e0-0x54cf4, exit 0x54cf8: the first input of a channel, scaled by its volume, sets the 32-bit mix buffer.
    // Per iteration 32 samples: lh v0 (a2, then a0-60 .. a0); mult v0, a1; mflo t4; sra v0, t4, 8; sw v0 (a3, then
    // v1-120 .. v1). Then a2 += 0x40, a0 += 0x40, a3 += 0x80, v1 += 0x80, t0 -= 1 (198 instructions).
    // 0x55ddc MixerExec(mixer object): with TOA_CRI_AUDIO=native the SPU2 plays the host's mix of CRI's voices and the
    // driver gets no data, so its passes only skip empty slots (half of the IOP's instructions in a battle). While
    // cri::driverIdle(), the call returns as it does for an inactive mixer object (16 instructions); otherwise the
    // interpreter runs it. Not the guest's result: verify mode turns it off at the first compared call.
    bool criAdxMixerExecIdle(IopNativeCall &call)
    {
        if (!ps2x::iop::cri::driverIdle())
            return false;
        call.cpu.pc = call.cpu.gpr[31];
        call.instructions = 16u;
        return true;
    }

    bool criAdxMixScaleSet(IopNativeCall &call)
    {
        IopCpuState &cpu = call.cpu;
        auto &r = cpu.gpr;
        const uint32_t count = r[T0];
        if (count == 0u || count > kMaxIterations || !ramRun(r[A2], 0, 0, 2u, 0x40u, count) ||
            !ramRun(r[A0], -60, 0, 2u, 0x40u, count) || !ramRun(r[A3], 0, 0, 4u, 0x80u, count) ||
            !ramRun(r[V1], -120, 0, 4u, 0x80u, count))
            return false;
        uint8_t *ram = call.memory.mutableRam().data();
        const uint32_t volume = r[A1];
        uint32_t a2 = r[A2], a0 = r[A0], a3 = r[A3], v1 = r[V1];
        uint32_t v0 = r[V0], t4 = r[T4], hi = cpu.hi, lo = cpu.lo;
        for (uint32_t i = 0u; i < count; ++i)
        {
            for (uint32_t k = 0u; k < 32u; ++k)
            {
                const uint32_t source = k == 0u ? a2 : a0 - 62u + 2u * k;
                const uint32_t target = k == 0u ? a3 : v1 - 124u + 4u * k;
                multiply(static_cast<uint32_t>(loadHalf(ram, source)), volume, hi, lo);
                t4 = lo;
                v0 = static_cast<uint32_t>(static_cast<int32_t>(t4) >> 8);
                storeWord(ram, target, v0);
            }
            call.memory.markWritten(a3, 4u);
            call.memory.markWritten(v1 - 120u, 124u);
            a2 += 0x40u;
            a0 += 0x40u;
            a3 += 0x80u;
            v1 += 0x80u;
        }
        r[A2] = a2;
        r[A0] = a0;
        r[A3] = a3;
        r[V1] = v1;
        r[V0] = v0;
        r[T4] = t4;
        r[T0] = 0u;
        cpu.hi = hi;
        cpu.lo = lo;
        cpu.pc += kCriAdxMixScaleSetExit - kCriAdxMixScaleSetEntry; // the entry's segment (kseg0/kseg1 alias) kept
        call.instructions = 198ull * count;
        return true;
    }

    // 0x555f8-0x55a0c, exit 0x55a10: every further input, scaled by its volume, is added into the mix buffer. Per
    // iteration 32 samples: lh v0 (t0, then a2-60 .. a2); mult v0, a1; lw v1 (a3, then a0-120 .. a0); mflo t4;
    // sra v0, t4, 8; addu v1, v1, v0; sw v1 (same word). Then t0 += 0x40, a2 += 0x40, a3 += 0x80, a0 += 0x80,
    // t1 -= 1 (262 instructions).
    bool criAdxMixScaleAdd(IopNativeCall &call)
    {
        IopCpuState &cpu = call.cpu;
        auto &r = cpu.gpr;
        const uint32_t count = r[T1];
        if (count == 0u || count > kMaxIterations || !ramRun(r[T0], 0, 0, 2u, 0x40u, count) ||
            !ramRun(r[A2], -60, 0, 2u, 0x40u, count) || !ramRun(r[A3], 0, 0, 4u, 0x80u, count) ||
            !ramRun(r[A0], -120, 0, 4u, 0x80u, count))
            return false;
        uint8_t *ram = call.memory.mutableRam().data();
        const uint32_t volume = r[A1];
        uint32_t t0 = r[T0], a2 = r[A2], a3 = r[A3], a0 = r[A0];
        uint32_t v0 = r[V0], v1 = r[V1], t4 = r[T4], hi = cpu.hi, lo = cpu.lo;
        for (uint32_t i = 0u; i < count; ++i)
        {
            for (uint32_t k = 0u; k < 32u; ++k)
            {
                const uint32_t source = k == 0u ? t0 : a2 - 62u + 2u * k;
                const uint32_t target = k == 0u ? a3 : a0 - 124u + 4u * k;
                multiply(static_cast<uint32_t>(loadHalf(ram, source)), volume, hi, lo);
                v1 = loadWord(ram, target);
                t4 = lo;
                v0 = static_cast<uint32_t>(static_cast<int32_t>(t4) >> 8);
                v1 += v0;
                storeWord(ram, target, v1);
            }
            call.memory.markWritten(a3, 4u);
            call.memory.markWritten(a0 - 120u, 124u);
            t0 += 0x40u;
            a2 += 0x40u;
            a3 += 0x80u;
            a0 += 0x80u;
        }
        r[T0] = t0;
        r[A2] = a2;
        r[A3] = a3;
        r[A0] = a0;
        r[V0] = v0;
        r[V1] = v1;
        r[T4] = t4;
        r[T1] = 0u;
        cpu.hi = hi;
        cpu.lo = lo;
        cpu.pc += kCriAdxMixScaleAddExit - kCriAdxMixScaleAddEntry; // the entry's segment (kseg0/kseg1 alias) kept
        call.instructions = 262ull * count;
        return true;
    }

    // 0x55a5c-0x55d30, exit 0x55d34: the mix buffer's 32-bit sums, saturated to 16 bits, go to the output chunk.
    // Per iteration 16 samples in pairs: lw v1 (t0, then a2-52, a2-44 .. a2-4) and lw a1 (a2-56, a2-48 .. a2);
    // each is stored with sh to a3, then a0-28 .. a0, as s0 if s0 < x (5 instructions), as s1 if x < -0x7fff (7),
    // else as x (6); v0 keeps x < -0x7fff. Then a2 += 0x40, t0 += 0x40, a0 += 0x20, a3 += 0x20, t1 -= 1 (6).
    // PS2X_IOP_CRI_DUMP=<file>: every full output channel the saturate loop makes (its 256 sums saturated as the
    // loop does), the channels of a pass paired as raw 48 kHz stereo s16, the driver's mix as the SPU2's ADMA input
    // gets it; for comparing CRI's own path with TOA_CRI_AUDIO=native's mix (docs/findings/013-sound-adx.md).
    static void dumpPass(const uint8_t *ram, uint32_t sums, int32_t high, int32_t low)
    {
        static FILE *file = []() -> FILE *
        {
            const char *path = std::getenv("PS2X_IOP_CRI_DUMP");
            return path && *path ? std::fopen(path, "wb") : nullptr;
        }();
        static int16_t left[256];
        static bool haveLeft = false;
        if (!file || IopMemory::physicalAddress(sums) + 0x400u > IopMemory::RamSize)
            return;
        int16_t channel[256];
        for (uint32_t k = 0; k < 256u; ++k)
        {
            int32_t x;
            std::memcpy(&x, ram + IopMemory::physicalAddress(sums) + 4u * k, 4u);
            channel[k] = static_cast<int16_t>(high < x ? high : (x < -0x7FFF ? low : x));
        }
        if (!haveLeft)
        {
            std::copy(channel, channel + 256, left);
            haveLeft = true;
            return;
        }
        int16_t frames[512];
        for (uint32_t k = 0; k < 256u; ++k)
        {
            frames[2u * k] = left[k];
            frames[2u * k + 1u] = channel[k];
        }
        std::fwrite(frames, sizeof frames, 1u, file);
        std::fflush(file);
        haveLeft = false;
    }

    bool criAdxMixClamp(IopNativeCall &call)
    {
        IopCpuState &cpu = call.cpu;
        auto &r = cpu.gpr;
        const uint32_t count = r[T1];
        if (count == 0u || count > kMaxIterations || !ramRun(r[T0], 0, 0, 4u, 0x40u, count) ||
            !ramRun(r[A2], -56, 0, 4u, 0x40u, count) || !ramRun(r[A3], 0, 0, 2u, 0x20u, count) ||
            !ramRun(r[A0], -28, 0, 2u, 0x20u, count))
            return false;
        uint8_t *ram = call.memory.mutableRam().data();
        if (count == 16u)
            dumpPass(ram, r[T0], static_cast<int32_t>(r[S0]), static_cast<int32_t>(r[S1]));
        const int32_t high = static_cast<int32_t>(r[S0]);
        const uint32_t highValue = r[S0], lowValue = r[S1];
        uint32_t t0 = r[T0], a2 = r[A2], a3 = r[A3], a0 = r[A0];
        uint32_t v0 = r[V0], v1 = r[V1], a1 = r[A1];
        uint64_t instructions = 0u;
        auto clamp = [&](uint32_t value, uint32_t target)
        {
            const int32_t x = static_cast<int32_t>(value);
            if (high < x)
            {
                storeHalf(ram, target, highValue);
                instructions += 5u;
            }
            else if (x < -0x7FFF)
            {
                storeHalf(ram, target, lowValue);
                instructions += 7u;
            }
            else
            {
                storeHalf(ram, target, value);
                instructions += 6u;
            }
            v0 = x < -0x7FFF ? 1u : 0u;
        };
        for (uint32_t i = 0u; i < count; ++i)
        {
            for (uint32_t p = 0u; p < 8u; ++p)
            {
                v1 = loadWord(ram, p == 0u ? t0 : a2 - 60u + 8u * p);
                a1 = loadWord(ram, a2 - 56u + 8u * p);
                clamp(v1, p == 0u ? a3 : a0 - 30u + 4u * p);
                clamp(a1, a0 - 28u + 4u * p);
            }
            instructions += 16u + 6u;
            call.memory.markWritten(a3, 2u);
            call.memory.markWritten(a0 - 28u, 30u);
            a2 += 0x40u;
            t0 += 0x40u;
            a0 += 0x20u;
            a3 += 0x20u;
        }
        r[T0] = t0;
        r[A2] = a2;
        r[A3] = a3;
        r[A0] = a0;
        r[V0] = v0;
        r[V1] = v1;
        r[A1] = a1;
        r[T1] = 0u;
        cpu.pc += kCriAdxMixClampExit - kCriAdxMixClampEntry; // the entry's segment (kseg0/kseg1 alias) kept
        call.instructions = instructions;
        return true;
    }
}
