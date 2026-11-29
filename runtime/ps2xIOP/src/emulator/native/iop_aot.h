#pragma once
// IOP modules compiled ahead of time (docs/findings/014-sound-sdm-spu2.md, "IOP AOT"): tools/iop_recomp.py translates
// an IRX's code into C++ with IopCpuCore::executeInstruction's semantics, instruction for instruction (registers read
// before a pending load commits, an instruction's own write wins over it, a load becomes pending for the next one;
// branch delay slots; overflow and address-error exceptions; the module's relocations applied to the base it is
// loaded at). The generated code lives in the game's build (generated/iop) and registers its modules here; the
// emulator binds a module wherever its image is loaded and enters the code at any instruction with no branch or
// load pending. Control goes back to the emulator's step() at every call, return, register jump, import stub, code
// that is not generated, and when the instruction budget ends, so the emulator's threads, imports and interrupts work
// as they do with the interpreter: no guest frame is ever left on the host stack. The generated code only does what
// touches the CPU and RAM: before an instruction that would access hardware (anything outside RAM), write COP0, run
// rfe, syscall, break or a reserved instruction, or raise an exception, it stops in the interpreter's state and the
// interpreter runs that instruction. So every run is RAM and registers only, and the verify mode can repeat any run.
#include "emulator/core/iop_cpu.h"
#include "emulator/core/iop_memory.h"

// The interface the generated code is written for: tools/iop_recomp.py emits a static_assert on it, so stale code in
// generated/iop fails to compile with a message instead of a wrong call. Raise it with the generator's ABI.
#define PS2X_IOP_AOT_ABI 3

#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <vector>

namespace ps2x::iop::detail::aot
{
    struct Ctx
    {
        IopCpuState &cpu;
        IopMemory &mem;
        uint32_t base = 0u;        // module base (physical)
        uint32_t pcBase = 0u;      // the segment bits of the pc the code runs at | base
        const uint8_t *ram = nullptr;
        uint64_t now = 0u; // instructions so far, one a cycle as the interpreter counts (a generated function keeps it
                           // in a local and stores it back when it returns)
        uint64_t end = 0u; // the run stops when the clock reaches this (checked outside delay slots)
    };

    struct Function
    {
        uint32_t lo, hi; // module-relative [lo, hi)
        void (*fn)(Ctx &c);
    };

    struct Relocation
    {
        uint32_t offset; // in the text
        uint8_t type;    // 2 R_MIPS_32, 4 R_MIPS_26, 5 R_MIPS_HI16, 6 R_MIPS_LO16
        uint32_t addend; // the value before relocation (AHL for HI16/LO16, the target for R_MIPS_26)
    };

    struct Module
    {
        const char *name;  // the IRX's IOPMOD name
        uint32_t textSize; // bytes of code the generated functions cover
        const Function *functions;
        size_t functionCount;
        const Relocation *relocations;
        size_t relocationCount;
        uint64_t imageHash; // FNV-1a of the text with every relocated field cleared (imageHash())
    };

    // The generated modules register themselves at start-up (generated/iop/iop_modules.cpp).
    void registerModule(const Module &module);
    [[nodiscard]] std::span<const Module *const> modules();

    // FNV-1a of `text` (little-endian words) with the relocated fields cleared: the same for any load base.
    [[nodiscard]] uint64_t imageHash(std::span<const uint8_t> text, std::span<const Relocation> relocations);
    // Whether the code at `base` in RAM is this module's text relocated to `base`: the image hash and every relocated
    // field as the loader would have written it.
    [[nodiscard]] bool matches(const Module &module, std::span<const uint8_t> ram, uint32_t base);

    class Runner
    {
    public:
        void clear() { m_bound.clear(); }
        void bind(const Module &module, uint32_t base);
        [[nodiscard]] bool any() const noexcept { return !m_bound.empty(); }
        [[nodiscard]] bool owns(uint32_t pc) const noexcept;
        // Runs generated code from cpu.pc (which owns() and no branch or load pending) for at most `budget`
        // instructions; returns how many ran (`clock` moved by as many). Since ABI 3 a run never touches hardware:
        // `hardware` is always false and `afterHardware` is not called (kept for the emulator's call).
        uint64_t run(IopCpuState &cpu, IopMemory &memory, uint64_t &clock, uint64_t budget, bool &hardware,
                     void (*afterHardware)(void *), void *context);
        [[nodiscard]] std::vector<std::pair<const Module *, uint32_t>> bound() const;

    private:
        struct Bound
        {
            const Module *module;
            uint32_t base;
            std::vector<int32_t> index; // instruction -> function, -1: not generated
        };
        const Bound *find(uint32_t phys) const noexcept
        {
            for (const Bound &bound : m_bound)
                if (phys - bound.base < bound.module->textSize)
                    return &bound;
            return nullptr;
        }
        std::vector<Bound> m_bound;
    };

    // ---- helpers of the generated code ----
    inline uint32_t u32(int32_t v) { return static_cast<uint32_t>(v); }
    inline int32_t s32(uint32_t v) { return static_cast<int32_t>(v); }
    inline int8_t s8(uint8_t v) { return static_cast<int8_t>(v); }
    inline int16_t s16v(uint16_t v) { return static_cast<int16_t>(v); }
    inline uint8_t u8(uint32_t v) { return static_cast<uint8_t>(v); }
    inline uint16_t u16(uint32_t v) { return static_cast<uint16_t>(v); }
    // HI16/LO16 halves of a relocated address: (hi16 << 16) + sx16(lo16) == value.
    inline uint32_t hi16(uint32_t value) { return ((value + 0x8000u) >> 16) & 0xFFFFu; }
    inline uint32_t lo16(uint32_t value) { return value & 0xFFFFu; }
    inline uint32_t sx16(uint32_t value) { return static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(value))); }

    void raiseException(IopCpuState &cpu, uint32_t code, uint32_t faultPc, bool delaySlot, bool hasBad, uint32_t bad);

    // RAM reads of the generated code (the address is checked with AOT_RAM first; 16- and 32-bit ones aligned).
    inline uint32_t ld32(const Ctx &c, uint32_t a)
    {
        uint32_t v;
        std::memcpy(&v, c.ram + IopMemory::physicalAddress(a), 4u);
        return v;
    }
    inline uint16_t ld16(const Ctx &c, uint32_t a)
    {
        uint16_t v;
        std::memcpy(&v, c.ram + IopMemory::physicalAddress(a), 2u);
        return v;
    }
    inline uint8_t ld8(const Ctx &c, uint32_t a) { return c.ram[IopMemory::physicalAddress(a)]; }
    inline void mult(IopCpuState &cpu, uint32_t a, uint32_t b)
    {
        const int64_t result = static_cast<int64_t>(static_cast<int32_t>(a)) * static_cast<int64_t>(static_cast<int32_t>(b));
        cpu.lo = static_cast<uint32_t>(result);
        cpu.hi = static_cast<uint32_t>(static_cast<uint64_t>(result) >> 32u);
    }
    inline void multu(IopCpuState &cpu, uint32_t a, uint32_t b)
    {
        const uint64_t result = static_cast<uint64_t>(a) * b;
        cpu.lo = static_cast<uint32_t>(result);
        cpu.hi = static_cast<uint32_t>(result >> 32u);
    }
    inline void div(IopCpuState &cpu, uint32_t a, uint32_t b)
    {
        const int32_t lhs = static_cast<int32_t>(a), rhs = static_cast<int32_t>(b);
        if (rhs == 0)
        {
            cpu.lo = lhs >= 0 ? 0xFFFFFFFFu : 1u;
            cpu.hi = static_cast<uint32_t>(lhs);
        }
        else if (lhs == INT32_MIN && rhs == -1)
        {
            cpu.lo = static_cast<uint32_t>(lhs);
            cpu.hi = 0u;
        }
        else
        {
            cpu.lo = static_cast<uint32_t>(lhs / rhs);
            cpu.hi = static_cast<uint32_t>(lhs % rhs);
        }
    }
    inline void divu(IopCpuState &cpu, uint32_t a, uint32_t b)
    {
        if (b == 0u)
        {
            cpu.lo = 0xFFFFFFFFu;
            cpu.hi = a;
        }
        else
        {
            cpu.lo = a / b;
            cpu.hi = a % b;
        }
    }
    // lwl/lwr/swl/swr on the aligned word, which the generated code checked is in RAM.
    inline uint32_t lwl(const Ctx &c, uint32_t address, uint32_t old)
    {
        static constexpr uint32_t masks[4] = {0x00FFFFFFu, 0x0000FFFFu, 0x000000FFu, 0x00000000u};
        static constexpr uint32_t shifts[4] = {24u, 16u, 8u, 0u};
        return (old & masks[address & 3u]) | (ld32(c, address & ~3u) << shifts[address & 3u]);
    }
    inline uint32_t lwr(const Ctx &c, uint32_t address, uint32_t old)
    {
        static constexpr uint32_t masks[4] = {0x00000000u, 0xFF000000u, 0xFFFF0000u, 0xFFFFFF00u};
        static constexpr uint32_t shifts[4] = {0u, 8u, 16u, 24u};
        return (old & masks[address & 3u]) | (ld32(c, address & ~3u) >> shifts[address & 3u]);
    }
    inline void swl(Ctx &c, uint32_t address, uint32_t value)
    {
        const uint32_t aligned = address & ~3u;
        const uint32_t old = ld32(c, aligned);
        uint32_t result = value;
        switch (address & 3u)
        {
        case 0u: result = (old & 0xFFFFFF00u) | (value >> 24u); break;
        case 1u: result = (old & 0xFFFF0000u) | (value >> 16u); break;
        case 2u: result = (old & 0xFF000000u) | (value >> 8u); break;
        default: break;
        }
        c.mem.write32(aligned, result);
    }
    inline void swr(Ctx &c, uint32_t address, uint32_t value)
    {
        const uint32_t aligned = address & ~3u;
        const uint32_t old = ld32(c, aligned);
        uint32_t result = value;
        switch (address & 3u)
        {
        case 1u: result = (old & 0x000000FFu) | (value << 8u); break;
        case 2u: result = (old & 0x0000FFFFu) | (value << 16u); break;
        case 3u: result = (old & 0x00FFFFFFu) | (value << 24u); break;
        default: break;
        }
        c.mem.write32(aligned, result);
    }
}

// Instruction macros of the generated code (locals: c, r, plr, plv; labels: out, out_exc).
#define AOT_PC(off) (c.pcBase + (off))
#define AOT_COMMIT(w)                                         \
    do                                                        \
    {                                                         \
        if (plr != 0u && plr != static_cast<uint32_t>(w))     \
            r[plr] = plv;                                     \
        plr = 0u;                                             \
    } while (0)
#define AOT_WRITE(rd, v)         \
    do                           \
    {                            \
        const uint32_t w_ = (v); \
        if ((rd) != 0)           \
            r[rd] = w_;          \
        AOT_COMMIT(rd);          \
    } while (0)
#define AOT_LOAD(rt, v)      \
    do                       \
    {                        \
        if ((rt) != 0)       \
        {                    \
            plr = (rt);      \
            plv = (v);       \
        }                    \
    } while (0)
// Locals of a generated function: clk (the clock) and end (where the run stops), stored back to c at out and out_exc.
#define AOT_STEP(off)                 \
    do                                \
    {                                 \
        if (clk >= end)               \
        {                             \
            c.cpu.pc = AOT_PC(off);   \
            goto out;                 \
        }                             \
        ++clk;                        \
    } while (0)
#define AOT_DELAY() ++clk
// Stops before the instruction at `off` (whose AOT_STEP counted it) for the interpreter to run it; the run ends there
// (end = clk), or the dispatcher would enter the same instruction again.
#define AOT_BAIL(off)               \
    do                              \
    {                               \
        --clk;                      \
        end = clk;                  \
        c.cpu.pc = AOT_PC(off);     \
        goto out;                   \
    } while (0)
#define AOT_RAM(a, n) (::ps2x::iop::detail::IopMemory::physicalAddress(a) + ((n)-1u) < ::ps2x::iop::detail::IopMemory::RamSize)
#define AOT_LD32(a) ::ps2x::iop::detail::aot::ld32(c, (a))
#define AOT_LD16(a) ::ps2x::iop::detail::aot::ld16(c, (a))
#define AOT_LD8(a) ::ps2x::iop::detail::aot::ld8(c, (a))
#define AOT_LWL(a, old) ::ps2x::iop::detail::aot::lwl(c, (a), (old))
#define AOT_LWR(a, old) ::ps2x::iop::detail::aot::lwr(c, (a), (old))
#define AOT_SWL(a, v) ::ps2x::iop::detail::aot::swl(c, (a), (v))
#define AOT_SWR(a, v) ::ps2x::iop::detail::aot::swr(c, (a), (v))
