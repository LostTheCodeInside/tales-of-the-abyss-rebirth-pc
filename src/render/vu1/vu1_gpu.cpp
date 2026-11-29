// The CPU side of the VU1 compute shader (docs/findings/016-vu1-gpu.md): the image decoder, which takes everything
// timing-related from the runtime's own decoder, and the shader's code compiled for the CPU.
#include "vu1_gpu.h"

#include "ps2_vu1_impl.inl"

#include "vu1_run.h"

#include "vu1_layout.hlsli"
#include "vu1_softfloat.hlsli"
#include "vu1_fmac.hlsli" // free functions: the core and the kernels share them

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <memory>

#include "vu1_compute.h"

static_assert(vu1gpu::kDecodedPairWords == kPairWords && vu1gpu::kRunRecordWords == kRunWords &&
              vu1gpu::kParamKernels == PARAM_KERNELS);

namespace
{
    thread_local vu1gpu::PairProfile *t_profile = nullptr;

    inline void profilePair(uint32_t pc, uint32_t cycles)
    {
        if (vu1gpu::PairProfile *profile = t_profile)
        {
            const uint32_t pair = (pc >> 3) & (vu1gpu::kImagePairs - 1u);
            profile->cycles[pair] += cycles;
            ++profile->count[pair];
        }
    }

    // The shader's core inside a struct: its state is the struct's members, its I/O the buffers of one dispatch.
    struct CpuCore
    {
        const uint32_t *prog = nullptr;
        uint32_t *runs = nullptr;
        uint32_t *mem = nullptr;
        uint32_t *out = nullptr;

        uint vu_io_prog_ld(uint address) const
        {
            return prog[address >> 2];
        }
        uint vu_io_run_ld(uint address) const
        {
            return runs[address >> 2];
        }
        void vu_io_run_st(uint address, uint value)
        {
            runs[address >> 2] = value;
        }
        uint vu_io_mem_ld(uint address) const
        {
            return mem[address >> 2];
        }
        void vu_io_mem_st(uint address, uint value)
        {
            mem[address >> 2] = value;
        }
        void vu_io_out_st(uint address, uint value)
        {
            out[address >> 2] = value;
        }

#define VU1_STATE
#undef VU1_PROFILE_PAIR
#define VU1_PROFILE_PAIR(pc, cycles) profilePair(pc, cycles)
#include "vu1_core.hlsli"
#undef VU1_PROFILE_PAIR
#undef VU1_STATE
    };

    // vu1_skin.hlsl's code compiled for the CPU: a workgroup's threads one phase at a time, its shared memory members.
    struct CpuSkin
    {
        const uint32_t *prog = nullptr;
        uint32_t *runs = nullptr;
        uint32_t *mem = nullptr;

        uint vu_io_prog_ld(uint address) const
        {
            return prog[address >> 2];
        }
        uint vu_io_run_ld(uint address) const
        {
            return runs[address >> 2];
        }
        void vu_io_run_st(uint address, uint value)
        {
            runs[address >> 2] = value;
        }
        uint vu_io_mem_ld(uint address) const
        {
            return mem[address >> 2];
        }
        void vu_io_mem_st(uint address, uint value)
        {
            mem[address >> 2] = value;
        }

#include "vu1_skin.hlsli"

        void group(uint run)
        {
            for (uint t = 0; t < SK_THREADS; ++t)
                sk_phase_init(run, t, true);
            for (uint t = 0; t < SK_THREADS; ++t)
                sk_phase_read(run, t);
            for (uint t = 0; t < SK_THREADS; ++t)
                sk_phase_vertices(run, t);
            for (uint t = 0; t < SK_THREADS; ++t)
                sk_phase_finish(run, t);
        }
    };

    struct UpperClass
    {
        uint32_t kind = UK_RESERVED;
        uint32_t src = 0u;
        uint32_t dst = UD_FD;
        uint32_t shift = 0u;
        bool productSum = false;
    };

    // execUpper's decoding.
    UpperClass classifyUpper(uint32_t upper)
    {
        UpperClass c;
        const uint32_t op = upper & 0x3Fu;
        const auto set = [&c](uint32_t kind, uint32_t src, uint32_t dst, bool productSum = false)
        {
            c.kind = kind;
            c.src = src;
            c.dst = dst;
            c.productSum = productSum;
        };
        if (op < 0x3Cu)
        {
            if (op <= 0x1Bu)
            {
                static constexpr uint32_t kKinds[7] = {UK_ADD, UK_SUB, UK_MADD, UK_MSUB, UK_MAX, UK_MIN, UK_MUL};
                const uint32_t group = op >> 2;
                set(kKinds[group], op & 3u, UD_FD, group == 2u || group == 3u);
                return c;
            }
            switch (op)
            {
            case 0x1C: set(UK_MUL, US_Q, UD_FD); break;
            case 0x1D: set(UK_MAX, US_I, UD_FD); break;
            case 0x1E: set(UK_MUL, US_I, UD_FD); break;
            case 0x1F: set(UK_MIN, US_I, UD_FD); break;
            case 0x20: set(UK_ADD, US_Q, UD_FD); break;
            case 0x21: set(UK_MADD, US_Q, UD_FD, true); break;
            case 0x22: set(UK_ADD, US_I, UD_FD); break;
            case 0x23: set(UK_MADD, US_I, UD_FD, true); break;
            case 0x24: set(UK_SUB, US_Q, UD_FD); break;
            case 0x25: set(UK_MSUB, US_Q, UD_FD, true); break;
            case 0x26: set(UK_SUB, US_I, UD_FD); break;
            case 0x27: set(UK_MSUB, US_I, UD_FD, true); break;
            case 0x28: set(UK_ADD, US_VT, UD_FD); break;
            case 0x29: set(UK_MADD, US_VT, UD_FD, true); break;
            case 0x2A: set(UK_MUL, US_VT, UD_FD); break;
            case 0x2B: set(UK_MAX, US_VT, UD_FD); break;
            case 0x2C: set(UK_SUB, US_VT, UD_FD); break;
            case 0x2D: set(UK_MSUB, US_VT, UD_FD, true); break;
            case 0x2E: set(UK_OPMSUB, US_VT, UD_FD, true); break;
            case 0x2F: set(UK_MIN, US_VT, UD_FD); break;
            default: break; // reserved
            }
            return c;
        }
        const uint32_t special = (upper & 3u) | ((upper >> 4) & 0x7Cu);
        if (special <= 0x0Fu || (special >= 0x18u && special <= 0x1Bu))
        {
            static constexpr uint32_t kKinds[7] = {UK_ADD, UK_SUB, UK_MADD, UK_MSUB, UK_RESERVED, UK_RESERVED, UK_MUL};
            const uint32_t group = special >> 2;
            set(kKinds[group], special & 3u, UD_ACC, group == 2u || group == 3u);
            return c;
        }
        static constexpr uint32_t kShift[4] = {0u, 4u, 12u, 15u};
        switch (special)
        {
        case 0x10: case 0x11: case 0x12: case 0x13:
            set(UK_ITOF, 0u, UD_FT);
            c.shift = kShift[special & 3u];
            break;
        case 0x14: case 0x15: case 0x16: case 0x17:
            set(UK_FTOI, 0u, UD_FT);
            c.shift = kShift[special & 3u];
            break;
        case 0x1C: set(UK_MUL, US_Q, UD_ACC); break;
        case 0x1D: set(UK_ABS, 0u, UD_FT); break;
        case 0x1E: set(UK_MUL, US_I, UD_ACC); break;
        case 0x1F: set(UK_CLIP, 0u, UD_FD); break;
        case 0x20: set(UK_ADD, US_Q, UD_ACC); break;
        case 0x21: set(UK_MADD, US_Q, UD_ACC, true); break;
        case 0x22: set(UK_ADD, US_I, UD_ACC); break;
        case 0x23: set(UK_MADD, US_I, UD_ACC, true); break;
        case 0x24: set(UK_SUB, US_Q, UD_ACC); break;
        case 0x25: set(UK_MSUB, US_Q, UD_ACC, true); break;
        case 0x26: set(UK_SUB, US_I, UD_ACC); break;
        case 0x27: set(UK_MSUB, US_I, UD_ACC, true); break;
        case 0x28: set(UK_ADD, US_VT, UD_ACC); break;
        case 0x29: set(UK_MADD, US_VT, UD_ACC, true); break;
        case 0x2A: set(UK_MUL, US_VT, UD_ACC); break;
        case 0x2C: set(UK_SUB, US_VT, UD_ACC); break;
        case 0x2D: set(UK_MSUB, US_VT, UD_ACC, true); break;
        case 0x2E: set(UK_OPMULA, US_VT, UD_ACC); break;
        case 0x2F:
        case 0x30: set(UK_NOP, 0u, UD_FD); break;
        default: break; // reserved
        }
        return c;
    }

    // execLower's decoding.
    uint32_t classifyLower(uint32_t lower)
    {
        if (lower == 0u || lower == 0x8000033Cu)
            return LK_NOP;
        switch ((lower >> 25) & 0x7Fu)
        {
        case 0x00: return LK_LQ;
        case 0x01: return LK_SQ;
        case 0x04: return LK_ILW;
        case 0x05: return LK_ISW;
        case 0x08: return LK_IADDIU;
        case 0x09: return LK_ISUBIU;
        case 0x10: return LK_FCEQ;
        case 0x11: return LK_FCSET;
        case 0x12: return LK_FCAND;
        case 0x13: return LK_FCOR;
        case 0x14: return LK_FSEQ;
        case 0x15: return LK_FSSET;
        case 0x16: return LK_FSAND;
        case 0x17: return LK_FSOR;
        case 0x18: return LK_FMEQ;
        case 0x1A: return LK_FMAND;
        case 0x1B: return LK_FMOR;
        case 0x1C: return LK_FCGET;
        case 0x20: return LK_B;
        case 0x21: return LK_BAL;
        case 0x24: return LK_JR;
        case 0x25: return LK_JALR;
        case 0x28: return LK_IBEQ;
        case 0x29: return LK_IBNE;
        case 0x2C: return LK_IBLTZ;
        case 0x2D: return LK_IBGTZ;
        case 0x2E: return LK_IBLEZ;
        case 0x2F: return LK_IBGEZ;
        case 0x40: break;
        default: return LK_RESERVED;
        }
        switch (lower & 0x3Fu)
        {
        case 0x30: return LK_IADD;
        case 0x31: return LK_ISUB;
        case 0x32: return LK_IADDI;
        case 0x34: return LK_IAND;
        case 0x35: return LK_IOR;
        case 0x3C: case 0x3D: case 0x3E: case 0x3F: break;
        default: return LK_RESERVED;
        }
        switch ((lower & 3u) | ((lower >> 4) & 0x7Cu))
        {
        case 0x30: return LK_MOVE;
        case 0x31: return LK_MR32;
        case 0x34: return LK_LQI;
        case 0x35: return LK_SQI;
        case 0x36: return LK_LQD;
        case 0x37: return LK_SQD;
        case 0x38: return LK_DIV;
        case 0x39: return LK_SQRT;
        case 0x3A: return LK_RSQRT;
        case 0x3B: return LK_WAITQ;
        case 0x3C: return LK_MTIR;
        case 0x3D: return LK_MFIR;
        case 0x3E: return LK_ILWR;
        case 0x3F: return LK_ISWR;
        case 0x40: return LK_RNEXT;
        case 0x41: return LK_RGET;
        case 0x42: return LK_RINIT;
        case 0x43: return LK_RXOR;
        case 0x64: return LK_MFP;
        case 0x68: return LK_XTOP;
        case 0x69: return LK_XITOP;
        case 0x6C: return LK_XGKICK;
        case 0x70: return LK_ESADD;
        case 0x71: return LK_ERSADD;
        case 0x72: return LK_ELENG;
        case 0x73: return LK_ERLENG;
        case 0x74: return LK_EATANXY;
        case 0x75: return LK_EATANXZ;
        case 0x76: return LK_ESUM;
        case 0x77: return LK_ERSQRT;
        case 0x78: return LK_ESQRT;
        case 0x79: return LK_ESIN;
        case 0x7A: return LK_ERCPR;
        case 0x7B: return LK_WAITP;
        case 0x7C: return LK_EATAN;
        case 0x7D: return LK_EEXP;
        default: return LK_RESERVED;
        }
    }

    bool writesVf(uint32_t kind)
    {
        switch (kind)
        {
        case LK_LQ: case LK_MOVE: case LK_MR32: case LK_LQI: case LK_LQD: case LK_MFIR: case LK_RNEXT: case LK_RGET:
        case LK_MFP:
            return true;
        default:
            return false;
        }
    }
}

namespace vu1gpu
{
    bool decodeImage(const uint8_t *code, uint32_t *table, std::string *why)
    {
        static thread_local std::unique_ptr<VU1Interpreter> decoder;
        if (!decoder)
            decoder = std::make_unique<VU1Interpreter>(VU1Interpreter::Unit::VU1);
        bool ok = true;
        const auto problem = [&](uint32_t pc, const char *what)
        {
            ok = false;
            if (why && why->size() < 2000u)
            {
                char text[96];
                std::snprintf(text, sizeof(text), "pc %04x: %s; ", pc, what);
                *why += text;
            }
        };
        const auto access = [](uint32_t reg, uint32_t lanes) { return (reg & 31u) | ((lanes & 15u) << 5); };
        for (uint32_t index = 0; index < kImagePairs; ++index)
        {
            const uint32_t pc = index * 8u;
            const VU1InterpreterAccess::Decoded d = VU1InterpreterAccess::decodePair(*decoder, code, pc);
            const auto &up = d.upperUsage;
            const auto &lo = d.lowerUsage;
            uint32_t *w = table + index * kDecodedPairWords;
            w[0] = d.lower;
            w[1] = d.upper;
            const uint32_t u0 = up.vfReadCount > 0u ? access(up.vfRead[0].reg, up.vfRead[0].lanes) : 0u;
            const uint32_t u1 = up.vfReadCount > 1u ? access(up.vfRead[1].reg, up.vfRead[1].lanes) : 0u;
            const uint32_t l0 = lo.vfReadCount > 0u ? access(lo.vfRead[0].reg, lo.vfRead[0].lanes) : 0u;
            const uint32_t l1 = lo.vfReadCount > 1u ? access(lo.vfRead[1].reg, lo.vfRead[1].lanes) : 0u;
            const bool suppressed = d.suppressedLowerVf != 0u && d.suppressedLowerVf == lo.vfWrite.reg;
            w[2] = u0 | (u1 << 9) | (l0 << 18);
            w[3] = l1 | (access(up.vfWrite.reg, up.vfWrite.lanes) << 9) | (access(lo.vfWrite.reg, lo.vfWrite.lanes) << 18) |
                   (suppressed ? 1u << 27 : 0u) | (d.iBit ? 1u << 28 : 0u) | (d.eBit ? 1u << 29 : 0u) |
                   (d.dBit ? 1u << 30 : 0u) | (d.tBit ? 1u << 31 : 0u);
            w[4] = static_cast<uint32_t>(up.viRead | lo.viRead) | (static_cast<uint32_t>(lo.viWrite) << 16);
            const uint32_t upperLatency = up.vfLatency != 0u ? up.vfLatency : up.latency;
            const uint32_t lowerLatency = lo.vfLatency != 0u ? lo.vfLatency : lo.latency;
            const uint32_t viLatency = lo.viLatency != 0u ? lo.viLatency : lo.latency;
            if (upperLatency > 63u || lowerLatency > 63u || viLatency > 63u)
                problem(pc, "latency above 63");
            w[5] = static_cast<uint32_t>(up.accRead | lo.accRead) | (static_cast<uint32_t>(up.accWrite) << 4) |
                   ((upperLatency & 63u) << 8) | ((lowerLatency & 63u) << 14) | ((viLatency & 63u) << 20) |
                   ((VU1InterpreterAccess::pipeline(lo) & 7u) << 26) | (lo.waitQ ? 1u << 29 : 0u) |
                   (lo.waitP ? 1u << 30 : 0u) | (lo.delaysNextBranchRead ? 1u << 31 : 0u);

            const UpperClass uc = classifyUpper(d.upper);
            const uint32_t lowerKind = d.iBit ? LK_NOP : classifyLower(d.lower);
            const bool reserved = up.reserved || lo.reserved;
            w[6] = (lowerKind & 0xFFu) | ((uc.kind & 0xFu) << 8) | ((uc.src & 7u) << 12) | ((uc.dst & 3u) << 15) |
                   ((uc.shift & 0xFu) << 17) | (uc.productSum ? 1u << 21 : 0u) | (reserved ? 1u << 22 : 0u);
            w[7] = 0u;

            // The shader writes by the decoder's register and lanes; check that they are what its instruction kinds
            // compute (the runtime's exec functions and its decoder agree).
            if (reserved != (uc.kind == UK_RESERVED || lowerKind == LK_RESERVED))
                problem(pc, "reserved instruction not where the decoder says");
            if (reserved)
                continue;
            const uint32_t dest = (d.upper >> 21) & 0xFu;
            const uint32_t ft = (d.upper >> 16) & 31u;
            const uint32_t fd = (d.upper >> 6) & 31u;
            const bool upperWrites = uc.kind != UK_NOP && uc.kind != UK_CLIP && dest != 0u;
            if (uc.dst == UD_ACC)
            {
                if (up.vfWrite.reg != 0u || up.accWrite != (upperWrites ? dest : 0u))
                    problem(pc, "upper ACC write differs");
            }
            else
            {
                const uint32_t reg = uc.dst == UD_FT ? ft : fd;
                const uint32_t want = upperWrites && reg != 0u ? reg : 0u;
                if (up.vfWrite.reg != want || (want != 0u && up.vfWrite.lanes != dest) || up.accWrite != 0u)
                    problem(pc, "upper VF write differs");
            }
            if (!d.iBit)
            {
                const uint32_t ldest = (d.lower >> 21) & 0xFu;
                const uint32_t lft = (d.lower >> 16) & 31u;
                const bool lw = writesVf(lowerKind) && ldest != 0u && lft != 0u;
                if (lo.vfWrite.reg != (lw ? lft : 0u) || (lw && lo.vfWrite.lanes != ldest))
                    problem(pc, "lower VF write differs");
                if (std::popcount(static_cast<uint32_t>(lo.viWrite & 0xFFFEu)) > 1)
                    problem(pc, "two VI writes");
            }
        }
        return ok;
    }

    void setProfile(PairProfile *profile)
    {
        t_profile = profile;
    }

    bool imageHlsl(const uint8_t *code, uint64_t hash, std::string &text, std::string *why)
    {
        std::vector<uint32_t> table(kImagePairs * kDecodedPairWords);
        if (!decodeImage(code, table.data(), why))
            return false;
        uint32_t extent = 0;
        for (uint32_t pair = 0; pair < kImagePairs; ++pair)
        {
            uint32_t words[2];
            std::memcpy(words, code + pair * 8u, 8u);
            if (words[0] != 0u || words[1] != 0u)
                extent = pair + 1u;
        }
        char line[256];
        std::snprintf(line, sizeof(line),
                      "// VU1 image %016llx compiled ahead for the GPU (docs/findings/016-vu1-gpu.md, approach B), generated by\n"
                      "// vu1_gpu_check --emit-hlsl from the game's code: like generated/, never publish it.\n\n",
                      static_cast<unsigned long long>(hash));
        text = line;
        text += "#include \"vu1_exec_io.hlsli\"\n\n#define VU1_STATE static\n#define VU1_STEP vu_step_image\nuint vu_step_image();\n"
                "#include \"vu1_core.hlsli\"\n\nuint vu_step_image()\n{\n    switch (m_pc)\n    {\n";
        for (uint32_t pair = 0; pair < extent; ++pair)
        {
            const uint32_t *w = table.data() + pair * kDecodedPairWords;
            std::snprintf(line, sizeof(line),
                          "    case 0x%04Xu: return vu_step_pair(0x%04Xu, 0x%08Xu, 0x%08Xu, 0x%08Xu, 0x%08Xu, 0x%08Xu, 0x%08Xu, 0x%08Xu);\n",
                          pair * 8u, pair * 8u, w[0], w[1], w[2], w[3], w[4], w[5], w[6]);
            text += line;
        }
        text += "    default:\n        vu_fail(ERR_OUTSIDE_IMAGE);\n        return STEP_STOP;\n    }\n}\n\n#include \"vu1_exec_main.hlsli\"\n";
        return true;
    }

    uint32_t kernelPcFor(const uint8_t *code)
    {
        // The skinning loop and its set-up's last pairs (0x0238-0x0368) of images 7c830d1530c39ac7 and 8d50140db708f8af.
        uint64_t hash = 1469598103934665603ull;
        for (uint32_t at = 0x0238u; at < 0x0370u; ++at)
            hash = (hash ^ code[at]) * 1099511628211ull;
        return hash == 0x495A58BE5488E6AFull ? SK_LOOP_PC : 0u;
    }

    void runCpuSkin(const Buffers &buffers, uint32_t run)
    {
        static thread_local std::unique_ptr<CpuSkin> skin;
        if (!skin)
            skin = std::make_unique<CpuSkin>();
        skin->prog = buffers.prog;
        skin->runs = buffers.runs;
        skin->mem = buffers.mem;
        skin->group(run);
    }

    void runCpu(const Buffers &buffers, uint32_t run, bool kernels)
    {
        static thread_local std::unique_ptr<CpuCore> core;
        if (!core)
            core = std::make_unique<CpuCore>();
        core->prog = buffers.prog;
        core->runs = buffers.runs;
        core->mem = buffers.mem;
        core->out = buffers.out;
        core->vu_run(run, kernels);
    }

    // ---- Runs: records, outcomes, comparison (vu1_run.h) ------------------------------------------------------------

    static uint32_t bitsOf(float value)
    {
        uint32_t bits;
        std::memcpy(&bits, &value, 4);
        return bits;
    }

    // Sign-magnitude to a monotonic integer.
    uint64_t ulps(uint32_t a, uint32_t b)
    {
        const auto key = [](uint32_t x) -> int64_t
        { return (x & 0x80000000u) ? -static_cast<int64_t>(x & 0x7FFFFFFFu) : static_cast<int64_t>(x); };
        const int64_t d = key(a) - key(b);
        return static_cast<uint64_t>(d < 0 ? -d : d);
    }

    static uint32_t relCycle(uint64_t absolute, uint64_t start)
    {
        if (absolute >= start)
        {
            const uint64_t ahead = absolute - start;
            return ahead > 0x7FFFFFFFull ? 0x7FFFFFFFu : kCycleBase + static_cast<uint32_t>(ahead);
        }
        const uint64_t back = start - absolute;
        return back >= kCycleBase ? 0u : kCycleBase - static_cast<uint32_t>(back);
    }

    void packRun(uint32_t *rec, const Job &job, uint32_t progWord, uint32_t memByte, uint32_t outByte, uint32_t outCap,
                 uint32_t endMode)
    {
        std::memset(rec, 0, vu1gpu::kRunRecordWords * 4u);
        const auto &ts = job.state;
        const VU1State &s = ts.state;
        const uint64_t start = ts.cycle;
        std::memcpy(rec + RS_VF, s.vf, 128 * 4);
        for (int reg = 0; reg < 32; ++reg)
            for (int c = 0; c < 4; ++c)
                rec[RS_VF_READY + reg * 4 + c] = relCycle(ts.vfReady[reg][c], start);
        for (int k = 0; k < 16; ++k)
        {
            rec[RS_VI + k] = static_cast<uint32_t>(s.vi[k]);
            rec[RS_VI_READY + k] = relCycle(ts.viReady[k], start);
        }
        for (int c = 0; c < 4; ++c)
        {
            rec[RS_ACC + c] = bitsOf(s.acc[c]);
            rec[RS_ACC_READY + c] = relCycle(ts.accReady[c], start);
        }
        rec[RS_Q] = bitsOf(s.q);
        rec[RS_P] = bitsOf(s.p);
        rec[RS_I] = bitsOf(s.i);
        rec[RS_R] = s.r;
        rec[RS_PC] = s.pc;
        rec[RS_MAC] = s.mac;
        rec[RS_CLIP] = s.clip;
        rec[RS_STATUS] = s.status;
        rec[RS_TOP] = s.top;
        rec[RS_ITOP] = s.itop;
        rec[RS_BRANCH_PENDING] = s.branchPending ? 1u : 0u;
        rec[RS_BRANCH_TARGET] = s.branchTarget;
        rec[RS_BRANCH_DELAY] = s.branchDelay;
        rec[RS_EBIT] = s.ebit ? 1u : 0u;
        rec[RS_HALT_AFTER_DS] = s.haltAfterDelaySlot ? 1u : 0u;
        rec[RS_DBIT_ENABLED] = s.dBitEnabled ? 1u : 0u;
        rec[RS_TBIT_ENABLED] = s.tBitEnabled ? 1u : 0u;
        rec[RS_STOPPED_D] = s.stoppedByD ? 1u : 0u;
        rec[RS_STOPPED_T] = s.stoppedByT ? 1u : 0u;
        rec[RS_FDIV_VALID] = ts.fdiv.valid ? 1u : 0u;
        rec[RS_FDIV_READY] = relCycle(ts.fdiv.readyCycle, start);
        rec[RS_FDIV_VALUE] = bitsOf(ts.fdiv.value);
        rec[RS_FDIV_DI] = ts.fdiv.statusDi;
        for (int e = 0; e < 2; ++e)
        {
            rec[RS_EFU_VALID + e] = ts.efu[e].valid ? 1u : 0u;
            rec[RS_EFU_READY + e] = relCycle(ts.efu[e].readyCycle, start);
            rec[RS_EFU_VALUE + e] = bitsOf(ts.efu[e].value);
        }
        rec[RS_EFU_RES_READY] = relCycle(ts.efuResourceReady, start);
        rec[RS_WORKING_CLIP] = ts.workingClip;
        rec[RS_VIB_VALID] = ts.viBranchBackupValid ? 1u : 0u;
        rec[RS_VIB_REG] = ts.viBranchBackupReg;
        rec[RS_VIB_VALUE] = static_cast<uint32_t>(ts.viBranchBackupValue);
        // The flag writes in flight, in the order the runtime commits them (ready cycle, then slot).
        std::vector<int> slots;
        for (int slot = 0; slot < 8; ++slot)
            if (ts.flagValid & (1u << slot))
                slots.push_back(slot);
        std::stable_sort(slots.begin(), slots.end(), [&](int a, int b)
                         { return ts.flagPipeline[a].readyCycle < ts.flagPipeline[b].readyCycle; });
        rec[RS_FLAG_COUNT] = static_cast<uint32_t>(slots.size());
        for (size_t k = 0; k < slots.size(); ++k)
        {
            const auto &f = ts.flagPipeline[slots[k]];
            uint32_t *w = rec + RS_FLAGS + k * kFlagWords;
            w[0] = relCycle(f.readyCycle, start);
            w[1] = relCycle(f.issueCycle, start);
            w[2] = f.mac;
            w[3] = f.status;
            w[4] = f.extraSticky;
            w[5] = f.clip;
            w[6] = (f.writesMac ? FW_MAC : 0u) | (f.writesStatus ? FW_STATUS : 0u) | (f.writesSticky ? FW_STICKY : 0u) |
                   (f.writesClip ? FW_CLIP : 0u);
        }
        rec[RS_CYCLE] = kCycleBase;
        rec[RS_BUDGET] = kCycleBase + std::min<uint32_t>(job.maxCycles, 0x7FFFFF00u);
        rec[RS_PROG] = progWord;
        rec[RS_MEM] = memByte;
        rec[RS_OUT] = outByte;
        rec[RS_OUT_CAP] = outCap;
        rec[RS_END_MODE] = endMode;
    }

    Outcome unpackRun(const uint32_t *rec, const uint32_t *mem, const uint32_t *out)
    {
        Outcome o;
        o.how = rec[RS_RESULT];
        o.error = rec[RS_ERROR];
        o.cycles = rec[RS_CYCLE] - kCycleBase;
        o.pc = rec[RS_PC];
        std::memcpy(o.vf, rec + RS_VF, sizeof(o.vf));
        std::memcpy(o.vi, rec + RS_VI, sizeof(o.vi));
        std::memcpy(o.acc, rec + RS_ACC, sizeof(o.acc));
        o.q = rec[RS_Q];
        o.p = rec[RS_P];
        o.i = rec[RS_I];
        o.r = rec[RS_R];
        o.mac = rec[RS_MAC];
        o.status = rec[RS_STATUS];
        o.clip = rec[RS_CLIP];
        o.mem.assign(reinterpret_cast<const uint8_t *>(mem), reinterpret_cast<const uint8_t *>(mem) + vu1gpu::kDataBytes);
        const uint32_t packets = std::min<uint32_t>(rec[RS_PACKETS], kMaxPackets);
        const uint8_t *bytes = reinterpret_cast<const uint8_t *>(out);
        for (uint32_t k = 0; k < packets; ++k)
        {
            const uint32_t offset = rec[RS_PACKET_TABLE + k * 2u];
            const uint32_t size = rec[RS_PACKET_TABLE + k * 2u + 1u];
            o.packets.emplace_back(bytes + offset, bytes + offset + size);
        }
        return o;
    }

    void outcomeOf(Outcome &out, const VU1Interpreter &vu, const Job &job, bool ended)
    {
        const VU1State state = VU1InterpreterAccess::effectiveState(vu);
        out.how = ended ? RESULT_ENDED : RESULT_BUDGET;
        out.cycles = state.cycles - job.state.cycle;
        out.pc = state.pc;
        std::memcpy(out.vf, state.vf, sizeof(out.vf));
        for (int k = 0; k < 16; ++k)
            out.vi[k] = static_cast<uint32_t>(state.vi[k]);
        std::memcpy(out.acc, state.acc, sizeof(out.acc));
        out.q = bitsOf(state.q);
        out.p = bitsOf(state.p);
        out.i = bitsOf(state.i);
        out.r = state.r;
        out.mac = state.mac;
        out.status = state.status;
        out.clip = state.clip;
    }

    Diff compare(const Outcome &a, const Outcome &b)
    {
        Diff d;
        uint32_t notes = 0;
        uint32_t flagNotes = 0;
        const auto note = [&d, &notes](const std::string &what)
        {
            d.same = false;
            ++notes;
            if (d.text.size() < 600u)
                d.text += what + "; ";
        };
        char buf[160];
        if (a.how != b.how)
        {
            std::snprintf(buf, sizeof(buf), "ended %u/%u (error %08x)", a.how, b.how, a.error | b.error);
            note(buf);
        }
        if (a.cycles != b.cycles)
        {
            std::snprintf(buf, sizeof(buf), "cycles %" PRIu64 "/%" PRIu64, a.cycles, b.cycles);
            note(buf);
        }
        if (a.pc != b.pc)
        {
            std::snprintf(buf, sizeof(buf), "pc %04x/%04x", a.pc, b.pc);
            note(buf);
        }
        for (int k = 4; k < 128; ++k) // vf0 is constant
            if (a.vf[k] != b.vf[k])
            {
                d.maxUlp = std::max(d.maxUlp, ulps(a.vf[k], b.vf[k]));
                std::snprintf(buf, sizeof(buf), "vf%02d.%c %08x/%08x", k / 4, "xyzw"[k % 4], a.vf[k], b.vf[k]);
                note(buf);
            }
        for (int k = 1; k < 16; ++k)
            if (a.vi[k] != b.vi[k])
            {
                std::snprintf(buf, sizeof(buf), "vi%02d %04x/%04x", k, a.vi[k] & 0xFFFFu, b.vi[k] & 0xFFFFu);
                note(buf);
            }
        for (int c = 0; c < 4; ++c)
            if (a.acc[c] != b.acc[c])
            {
                d.maxUlp = std::max(d.maxUlp, ulps(a.acc[c], b.acc[c]));
                std::snprintf(buf, sizeof(buf), "acc.%c %08x/%08x", "xyzw"[c], a.acc[c], b.acc[c]);
                note(buf);
            }
        const struct
        {
            const char *name;
            uint32_t x, y;
            bool isFloat;
        } scalars[] = {{"q", a.q, b.q, true},        {"p", a.p, b.p, true},     {"i", a.i, b.i, true},
                       {"r", a.r, b.r, false},       {"mac", a.mac, b.mac, false}, {"status", a.status, b.status, false},
                       {"clip", a.clip, b.clip, false}};
        for (const auto &s : scalars)
            if (s.x != s.y)
            {
                if (s.isFloat)
                    d.maxUlp = std::max(d.maxUlp, ulps(s.x, s.y));
                else if (s.name[0] == 'm' || s.name[0] == 's' || s.name[0] == 'c')
                    ++flagNotes;
                std::snprintf(buf, sizeof(buf), "%s %08x/%08x", s.name, s.x, s.y);
                note(buf);
            }
        uint32_t memWords = 0;
        uint32_t firstWord = 0;
        for (uint32_t k = 0; k < vu1gpu::kDataBytes; k += 4)
        {
            uint32_t x, y;
            std::memcpy(&x, a.mem.data() + k, 4);
            std::memcpy(&y, b.mem.data() + k, 4);
            if (x != y)
            {
                if (memWords++ == 0)
                    firstWord = k;
                d.maxUlp = std::max(d.maxUlp, ulps(x, y));
            }
        }
        if (memWords)
        {
            uint32_t x, y;
            std::memcpy(&x, a.mem.data() + firstWord, 4);
            std::memcpy(&y, b.mem.data() + firstWord, 4);
            std::snprintf(buf, sizeof(buf), "memory: %u words, first at %04x (%08x/%08x)", memWords, firstWord, x, y);
            note(buf);
        }
        if (a.packets.size() != b.packets.size())
        {
            d.packetsSame = false;
            std::snprintf(buf, sizeof(buf), "packets %zu/%zu", a.packets.size(), b.packets.size());
            note(buf);
        }
        for (size_t k = 0; k < std::min(a.packets.size(), b.packets.size()); ++k)
            if (a.packets[k] != b.packets[k])
            {
                d.packetsSame = false;
                size_t at = 0;
                while (at < a.packets[k].size() && at < b.packets[k].size() && a.packets[k][at] == b.packets[k][at])
                    ++at;
                uint32_t x = 0, y = 0;
                const size_t word = at & ~size_t{3};
                if (word + 4 <= a.packets[k].size() && word + 4 <= b.packets[k].size())
                {
                    std::memcpy(&x, a.packets[k].data() + word, 4);
                    std::memcpy(&y, b.packets[k].data() + word, 4);
                }
                std::snprintf(buf, sizeof(buf), "packet %zu: %zu/%zu bytes, first difference at byte %zu (%08x/%08x)", k,
                              a.packets[k].size(), b.packets[k].size(), at, x, y);
                note(buf);
            }
        d.flagsOnly = !d.same && notes == flagNotes;
        return d;
    }
}
