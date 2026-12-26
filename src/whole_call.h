#pragma once
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_save_state.h"

#include <cstdint>

// A game function may stop half way, when an event is due or its time slice is over: it returns with the pc where it goes
// on, and the rest runs later through that entry. What a hook does after the function has to wait for the real end: the pc
// is the caller's and the stack is back. Done at the first return it met a half made result, and the rest of that tick
// went by without it (on the world map at 60 one step or turn in some twenty was twice as long). A hook that uses this is
// bound at every entry of its function (bindEntries). EE thread only. A change of what goes in, with nothing put back, needs none of it.
namespace toa
{
    template <typename Keep>
    struct Whole
    {
        Keep keep{};
        uint32_t ra = 0u, sp = 0u, loads = 0u;
        bool open = false;
        void begin(R5900Context *ctx, const Keep &k) { keep = k, ra = GPR_U32(ctx, 31), sp = GPR_U32(ctx, 29), loads = ps2x::savestate::loadCount(), open = true; }
        bool live() // false: not begun, or another game was loaded meanwhile
        {
            open = open && loads == ps2x::savestate::loadCount();
            return open;
        }
        bool ended(R5900Context *ctx) // true once, at the end of the call that began
        {
            if (!live() || ctx->pc != ra || GPR_U32(ctx, 29) != sp)
                return false;
            open = false;
            return true;
        }
        // For a value the function shall see only while it runs: lend() before every part of the call, back() after it, so
        // that nothing else, a saved state either, meets the lent one.
        template <typename Lend, typename Back>
        void run(PS2Runtime::RecompiledFunction own, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, Lend lend, Back back)
        {
            const bool part = live();
            if (part)
                lend(keep);
            own(rdram, ctx, runtime);
            if (part && live())
                back(keep);
            (void)ended(ctx);
        }
    };

    constexpr uint32_t kEntrySpan = 0x8000u; // no hooked function is longer
    // fn at every entry of a function of the main program; false: there is none
    inline bool bindEntries(PS2Runtime &runtime, uint32_t address, PS2Runtime::RecompiledFunction fn)
    {
        const PS2Runtime::RecompiledFunction own = runtime.hasFunction(address) ? runtime.lookupFunction(address) : nullptr;
        bool bound = own != nullptr;
        for (uint32_t pc = address; bound && pc < address + kEntrySpan; pc += 4u)
            if (runtime.hasFunction(pc) && runtime.lookupFunction(pc) == own)
                bound = runtime.replaceFunction(pc, fn);
        return bound;
    }
}
