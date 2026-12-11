#ifndef PS2_RAMFAST_SHADOW_H
#define PS2_RAMFAST_SHADOW_H

// ramfast-1210 stage 1 (compile define PS2X_RAMFAST_SHADOW): counters behind RAMFAST_READn / RAMFAST_WRITEn
// (ps2_runtime_macros.h). Each access is counted per static class (the recompiler's ram_fast = "shadow": 1 SP, 2 GP,
// 3 FN, 4 BLK, 5 OTHER, 0 unknown), its special-address check is evaluated once more, and a special hit is recorded
// per (guest pc, class). The access itself then runs today's checked READn / WRITEn, so results do not change.
// Env: PS2X_RAMFAST_SHADOW_ABORT=1 aborts on a special hit of any class (or =sp,gp,... only those classes, any case);
// PS2X_RAMFAST_SHADOW_EVERY=<fields> (default 600, 0 = only at exit) is the report period. The report is one
// "[ramfast] ..." line on stderr (cumulative since start).

#include <atomic>
#include <cstdint>

#include "runtime/ps2_address.h"

namespace ps2x::ramfast
{
    constexpr unsigned kClasses = 6;   // [0] unknown, [1..5] SP GP FN BLK OTHER
    constexpr unsigned kSizeSlots = 4; // misaligned by size 2 / 4 / 8 / 16

    // One block per host thread that runs recompiled code: a single writer (its thread) with relaxed load + store, so
    // a count costs no locked instruction; the report sums all blocks with relaxed loads.
    struct alignas(64) Counters // own cache lines: no false sharing between thread blocks
    {
        std::atomic<uint64_t> access[kClasses];
        std::atomic<uint64_t> special[kClasses];
        std::atomic<uint64_t> misaligned[kClasses][kSizeSlots];
    };

    // The calling thread's block (nullptr until its first access).
    inline thread_local Counters *t_counters = nullptr;

    Counters *registerThread() noexcept;                                            // out of line, once per thread
    void specialHit(uint32_t addr, uint32_t size, unsigned cls, uint32_t pc) noexcept; // out of line, rare
    void onVblank() noexcept;                                                       // EE thread, every field
    void report(const char *why) noexcept;

    static inline void bump(std::atomic<uint64_t> &counter) noexcept
    {
        counter.store(counter.load(std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
    }
}

// <size> 1, 2, 4, 8 or 16 bytes; <addr> the address as the guest computed it (before READ128/WRITE128's & ~0xF).
static PS2_FORCEINLINE void ps2xRamfastNote(uint32_t addr, uint32_t size, unsigned cls, uint32_t pc) noexcept
{
    using namespace ps2x::ramfast;
    Counters *c = t_counters;
    if (!c) [[unlikely]]
        c = registerThread();
    const unsigned k = cls < kClasses ? cls : 0u;
    bump(c->access[k]);
    if ((addr & (size - 1u)) != 0u) [[unlikely]]
        bump(c->misaligned[k][size == 2u ? 0 : size == 4u ? 1 : size == 8u ? 2 : 3]);
    // What PS2Runtime::isSpecialAddress (= Ps2IsSpecialAddress) answers for the address the checked macro tests.
    const uint32_t checked = size == 16u ? (addr & ~0xFu) : addr;
    if (Ps2IsSpecialAddress(checked)) [[unlikely]]
        specialHit(checked, size, k, pc);
}

// The RAMFAST_* form: count, then hand the address to today's READn / WRITEn unchanged.
static PS2_FORCEINLINE uint32_t ps2xRamfastPass(uint32_t addr, uint32_t size, unsigned cls, uint32_t pc) noexcept
{
    ps2xRamfastNote(addr, size, cls, pc);
    return addr;
}

#endif // PS2_RAMFAST_SHADOW_H
