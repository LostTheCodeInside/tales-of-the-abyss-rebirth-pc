#include "extra_artes.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_save_state.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>

extern const uint32_t g_ps2RecompiledFunctionTableBase_btl;
extern const uint32_t g_ps2RecompiledFunctionTableEnd_btl;
extern PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable_btl[];

// GitHub issue 12 (extra-artes-1214, user GO 12-14, option A). The PS2 "extra artes" code cheat (SLUS-21386) gives
// every character a second set of 4 arte slots and 4 shortcuts: L3 in the arte menu flips the menu between the two
// pages, and in battle the arte buttons and shortcuts use the second set while L1 is held. Its data lives in the
// character record (g_Game + 0x690 + (n - 1) * 0x350, sub_00231520), in bytes the game leaves unused:
//   vanilla slots     +0x0A0..+0x0A7 (u16 arte per direction)    second page  +0x278..+0x27F
//   vanilla shortcuts +0x0FC..+0x10B ((u16 char, u16 arte) x 4)  second page  +0x280..+0x28F
// so saves are shared with PS2 players of the cheat. The cheat patches game code to read those fields at an offset;
// this file does not copy or change game code: it wraps the 8 functions the cheat patches and, while the second set
// is wanted, swaps the record's two areas around the original call (the function reads and writes "its" fields,
// which then hold the second set), then swaps back. Wrapped (all reached through the function tables):
//   menu (page flag set)  0x35E770 slot display   0x35E5A0 slot bind (calls 0x35E770: one swap for both)
//                         0x36DA80 shortcut list  0x36D9A0 shortcut get  0x28B570 shortcut set
//   menu tick             0x342F70 pad test, only for the arte menu's call at 0x35C7F0 (return 0x35C7F8, a1 = 0x80):
//                         first L3 (0x200) as the cheat does: flip the page, redraw (0x35E770), sfx 6 (0x3A3F20),
//                         selected-arte text (0x361010)
//   battle (L1 held)      BTL 0x665810 arte for the pressed direction / shortcut, BTL 0x6656B0 shortcut cast
// A wrapped function can be cut off mid-body at a scheduler checkpoint (dispatchGuestBranch returns false or throws a
// transfer) and resumed later from the dispatcher through the slot of its resume address, without this wrapper. The
// swap therefore stays in place until the call really returns: when the wrapper's scope ends with pc != the caller's
// return address, a one-shot trap goes on the function-table slot of that return address and undoes the swap there.
// Battle reads L1 as the cheat does: held word +0x38 for the slots, +0x3C for the shortcuts.
// The page flag is host state like the cheat's (not saved; starts on page 1 at boot). L1 does nothing else in a
// running fight: the game reads it for the party's strategy set only while the battle menu is open (BTL 0x64D740 ->
// 0x67C4D0), where no arte is cast. That stays as it is.
void ps2xFunctionTableChanged() noexcept; // ps2_runtime.cpp: a slot of the function table was written here

namespace toa::extra_artes
{
namespace
{
    constexpr uint32_t kGamePtr = TOA_A(0x5D7808u);     // g_Game
    constexpr uint32_t kRecBase = 0x690u, kRecSize = 0x350u, kRecMax = 16u;
    constexpr uint32_t kSlots = 0xA0u, kSlots2 = 0x278u, kSlotsLen = 8u;
    constexpr uint32_t kCuts = 0xFCu, kCuts2 = 0x280u, kCutsLen = 16u;
    constexpr uint32_t kPadPtr = TOA_A(0x5D8078u);      // pad table: entry per controller, 0x7C bytes; held word at +0x38
    constexpr uint32_t kPadStride = 0x7Cu, kPadHeld = 0x38u, kPadHeldCut = 0x3Cu; // the cheat's words
    constexpr uint32_t kBtnL1 = 0x4u, kBtnL3 = 0x200u;
    constexpr uint32_t kActorCtl = 0x249u, kActorRec = 0x28u;

    constexpr uint32_t kSlotShow = TOA_A(0x35E770u), kSlotBind = TOA_A(0x35E5A0u);
    constexpr uint32_t kCutShow = TOA_A(0x36DA80u), kCutGet = TOA_A(0x36D9A0u), kCutSet = TOA_A(0x28B570u);
    constexpr uint32_t kPadTest = TOA_A(0x342F70u), kPadTestReturn = TOA_A(0x35C7F8u), kPadTestMask = 0x80u;
    constexpr uint32_t kCutSetMenuReturn = TOA_A(0x36DA4Cu); // 0x28B570's return address in the shortcut menu (0x36DA00)
    constexpr uint32_t kArteList = 0xA8u, kArteLearned = 0xACu; // record: pointer to {count, arte ids}, learned bits
    constexpr uint32_t kSfx = TOA_A(0x3A3F20u), kInfo = TOA_A(0x361010u);
    constexpr uint32_t kBtlArte = TOA_A(0x665810u), kBtlCut = TOA_A(0x6656B0u);

    enum Fn { SlotShow, SlotBind, CutShow, CutGet, CutSet, PadTest, BtlArte, BtlCut, FnCount };
    PS2Runtime::RecompiledFunction g_orig[FnCount] = {};
    PS2Runtime::RecompiledFunction g_sfx = nullptr, g_info = nullptr;

    std::atomic<bool> g_page2{false};   // arte menu shows / edits the second page
    uint32_t g_swapped = 0u;            // record whose areas are swapped now (EE thread only); 0 = none
    std::atomic<uint32_t> g_flips{0}, g_battleSwaps{0};
    uint32_t g_noTrapLogged = 0u;
    uint32_t g_trapHits = 0u;

    bool inRam(uint32_t address, uint32_t size) { return address < PS2_RAM_SIZE && size <= PS2_RAM_SIZE - address; }

    uint32_t load32(const uint8_t *rdram, uint32_t address)
    {
        uint32_t v = 0u;
        if (inRam(address, 4u))
            std::memcpy(&v, rdram + address, 4u);
        return v;
    }

    // character record n (1-based) as sub_00231520 computes it; 0 when it is not a plausible record
    uint32_t record(const uint8_t *rdram, uint32_t n)
    {
        const uint32_t game = load32(rdram, kGamePtr) & 0x1FFFFFFFu;
        if (game == 0u || n == 0u || n > kRecMax)
            return 0u;
        const uint32_t rec = game + kRecBase + (n - 1u) * kRecSize;
        return inRam(rec, kRecSize) ? rec : 0u;
    }

    bool valid(uint32_t rec) { return rec != 0u && (rec & 1u) == 0u && inRam(rec, kRecSize); }

    void swapBytes(uint8_t *rdram, uint32_t a, uint32_t b, uint32_t len)
    {
        uint8_t t[16];
        std::memcpy(t, rdram + a, len);
        std::memmove(rdram + a, rdram + b, len);
        std::memcpy(rdram + b, t, len);
    }

    void swapAreas(uint8_t *rdram, uint32_t rec, bool slots, bool cuts)
    {
        if (slots)
            swapBytes(rdram, rec + kSlots, rec + kSlots2, kSlotsLen);
        if (cuts)
            swapBytes(rdram, rec + kCuts, rec + kCuts2, kCutsLen);
    }

    uint32_t load16(const uint8_t *rdram, uint32_t address)
    {
        uint16_t v = 0u;
        std::memcpy(&v, rdram + address, 2u);
        return v;
    }

    // The game's test (0x28A270): the arte is in the character's list and its learned bit is set. True when the list
    // cannot be read, so nothing is dropped then.
    bool learned(const uint8_t *rdram, uint32_t rec, uint32_t arte)
    {
        const uint32_t list = load32(rdram, rec + kArteList) & 0x1FFFFFFFu;
        const uint32_t count = list != 0u ? load32(rdram, list) : 0u;
        if (count == 0u || count > 64u || !inRam(list, 4u + count * 4u))
            return true;
        for (uint32_t i = 0u; i < count; ++i)
            if (load32(rdram, list + 4u + i * 4u) == arte)
                return (load32(rdram, rec + kArteLearned) >> (i & 31u) & 1u) != 0u;
        return false;
    }

    // When a character forgets an arte the game clears it from the vanilla slots and shortcuts (0x28A2F0), but it does
    // not know the second page. So before the second page is used, artes that are no longer learned are cleared there.
    void dropForgotten(uint8_t *rdram, uint32_t rec, bool slots, bool cuts)
    {
        for (uint32_t i = 0u; slots && i < 4u; ++i)
        {
            const uint32_t at = rec + kSlots2 + i * 2u, arte = load16(rdram, at);
            if (arte != 0u && !learned(rdram, rec, arte))
                std::memset(rdram + at, 0, 2u);
        }
        for (uint32_t i = 0u; cuts && i < 4u; ++i)
        {
            const uint32_t at = rec + kCuts2 + i * 4u, arte = load16(rdram, at + 2u);
            const uint32_t owner = record(rdram, load16(rdram, at));
            if (arte != 0u && (owner == 0u || !learned(rdram, owner, arte)))
                std::memset(rdram + at, 0, 4u);
        }
    }

    PS2Runtime::RecompiledFunction *mainSlot(uint32_t address);
    PS2Runtime::RecompiledFunction *btlSlot(uint32_t address);

    // One-shot trap on the function-table slot of a return address (EE thread only): an interrupted call returns
    // there through the dispatcher; the trap undoes the swap (and, for the page flip, clears v0) and restores the slot.
    struct Trap
    {
        PS2Runtime::RecompiledFunction *slot = nullptr;
        PS2Runtime::RecompiledFunction orig = nullptr;
        uint32_t ra = 0u, sp = 0u, rec = 0u;
        bool slots = false, cuts = false, zeroV0 = false;
        uint32_t loads = 0u; // state loads when armed
    };
    Trap g_trap;

    void disarm()
    {
        if (g_trap.slot)
        {
            *g_trap.slot = g_trap.orig;
            ps2xFunctionTableChanged();
        }
        g_trap = Trap{};
    }

    void dropStaleTrap();

    void trapHit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const PS2Runtime::RecompiledFunction orig = g_trap.orig;
        if (ps2x::savestate::loadCount() != g_trap.loads)
            dropStaleTrap(); // the loaded game may return here too, but its record is not swapped
        else if (ctx->pc == g_trap.ra && GPR_U32(ctx, 29) == g_trap.sp)
        {
            if (g_trap.rec != 0u)
            {
                swapAreas(rdram, g_trap.rec, g_trap.slots, g_trap.cuts);
                if (g_swapped == g_trap.rec)
                    g_swapped = 0u;
            }
            if (g_trap.zeroV0)
                SET_GPR_U64(ctx, 2, 0u);
            disarm();
            if (const uint32_t n = ++g_trapHits; (n & (n - 1u)) == 0u) // 1, 2, 4, 8, ...
                std::fprintf(stderr, "[extra-artes] interrupted call finished through its return trap (%u)\n", n);
        }
        orig(rdram, ctx, runtime);
    }

    // false: no trap possible (no slot, or one is armed for another return): the caller undoes the swap at once
    bool arm(uint8_t *rdram, uint32_t ra, uint32_t sp, uint32_t rec, bool slots, bool cuts, bool zeroV0)
    {
        (void)rdram;
        if (g_trap.slot && (g_trap.ra != ra || g_trap.sp != sp))
            return false;
        if (!g_trap.slot)
        {
            PS2Runtime::RecompiledFunction *slot = mainSlot(ra);
            if (!slot)
                slot = btlSlot(ra);
            if (!slot || !*slot || *slot == &trapHit)
                return false;
            g_trap.slot = slot, g_trap.orig = *slot, g_trap.ra = ra, g_trap.sp = sp;
            g_trap.loads = ps2x::savestate::loadCount();
            *slot = &trapHit;
            ps2xFunctionTableChanged();
        }
        if (rec != 0u)
            g_trap.rec = rec, g_trap.slots = slots, g_trap.cuts = cuts;
        g_trap.zeroV0 = g_trap.zeroV0 || zeroV0;
        return true;
    }

    // A trap armed before a state load never fires: drop it (the loaded RAM is not swapped). Not time based: a hold
    // (F1 panel) may park the EE between the cut and the resume for any time.
    void dropStaleTrap()
    {
        if (g_trap.slot && ps2x::savestate::loadCount() != g_trap.loads)
        {
            std::fprintf(stderr, "[extra-artes] dropped a return trap at 0x%08x after a state load\n", g_trap.ra);
            if (g_trap.rec != 0u && g_trap.rec == g_swapped)
                g_swapped = 0u;
            disarm();
        }
    }

    // A trap is host state, not in a save state: a file written while one is armed would keep the record's areas swapped
    // for good, or (page flip) let the menu take the sound call's result for a Square press. The save waits until the
    // cut-off call has returned.
    const char *saveBusy()
    {
        return g_trap.slot && ps2x::savestate::loadCount() == g_trap.loads ? "an arte page call is unfinished" : nullptr;
    }

    // Swaps a record's areas for one original call. Nested wrapped calls (0x35E5A0 -> 0x35E770) find the swap in place
    // and do nothing. Ends with pc == return address: swap undone here; otherwise the call was cut off: a trap on the
    // return address undoes it when the resumed call returns.
    class Swap
    {
    public:
        Swap(uint8_t *rdram, R5900Context *ctx, uint32_t rec, bool slots, bool cuts) : m_rdram(rdram), m_ctx(ctx)
        {
            dropStaleTrap();
            if (g_swapped != 0u || !valid(rec) || (!slots && !cuts))
                return;
            m_rec = rec, m_slots = slots, m_cuts = cuts;
            m_ra = GPR_U32(ctx, 31), m_sp = GPR_U32(ctx, 29);
            dropForgotten(rdram, rec, slots, cuts);
            swapAreas(rdram, rec, slots, cuts);
            g_swapped = rec;
        }
        ~Swap()
        {
            if (m_rec == 0u)
                return;
            if (m_ctx->pc != m_ra && arm(m_rdram, m_ra, m_sp, m_rec, m_slots, m_cuts, false))
                return; // stays swapped until the resumed call returns
            swapAreas(m_rdram, m_rec, m_slots, m_cuts);
            g_swapped = 0u;
        }
        Swap(const Swap &) = delete;
        Swap &operator=(const Swap &) = delete;

    private:
        uint8_t *m_rdram;
        R5900Context *m_ctx;
        uint32_t m_rec = 0u, m_ra = 0u, m_sp = 0u;
        bool m_slots = false, m_cuts = false;
    };

    bool atEntry(const R5900Context *ctx, uint32_t entry) { return ctx->pc == entry; }

    // ---- menu side (page flag) ----
    void slotShow(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const bool want = atEntry(ctx, kSlotShow) && g_page2.load(std::memory_order_relaxed);
        Swap swap(rdram, ctx, want ? record(rdram, GPR_U32(ctx, 5)) : 0u, true, false);
        g_orig[SlotShow](rdram, ctx, runtime);
    }

    void slotBind(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const bool want = atEntry(ctx, kSlotBind) && g_page2.load(std::memory_order_relaxed);
        const uint32_t menu = GPR_U32(ctx, 4) & 0x1FFFFFFFu;
        Swap swap(rdram, ctx, want ? record(rdram, load32(rdram, menu + 0xA0u)) : 0u, true, false);
        g_orig[SlotBind](rdram, ctx, runtime);
    }

    void cutShow(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const bool want = atEntry(ctx, kCutShow) && g_page2.load(std::memory_order_relaxed);
        Swap swap(rdram, ctx, want ? record(rdram, GPR_U32(ctx, 5)) : 0u, false, true);
        g_orig[CutShow](rdram, ctx, runtime);
    }

    void cutGet(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const bool want = atEntry(ctx, kCutGet) && g_page2.load(std::memory_order_relaxed);
        Swap swap(rdram, ctx, want ? record(rdram, GPR_U32(ctx, 5)) : 0u, false, true);
        g_orig[CutGet](rdram, ctx, runtime);
    }

    // Only the shortcut menu's call. A battle script (BTL 0x6A59E0) also calls it, to put the vanilla shortcuts aside and
    // back; the cheat sends those writes to the second page too when the menu was left there, which loses its data.
    void cutSet(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const bool want = atEntry(ctx, kCutSet) && GPR_U32(ctx, 31) == kCutSetMenuReturn && g_page2.load(std::memory_order_relaxed);
        Swap swap(rdram, ctx, want ? (GPR_U32(ctx, 4) & 0x1FFFFFFFu) : 0u, false, true);
        g_orig[CutSet](rdram, ctx, runtime);
    }

    // Registers of the interrupted call, kept across the guest calls of the page flip.
    struct Regs
    {
        __m128i r[32];
        uint32_t pc;
        uint64_t hi, lo, hi1, lo1;
        uint32_t sa;
    };
    Regs save(const R5900Context *ctx)
    {
        Regs s;
        std::memcpy(s.r, ctx->r, sizeof(s.r));
        s.pc = ctx->pc, s.hi = ctx->hi, s.lo = ctx->lo, s.hi1 = ctx->hi1, s.lo1 = ctx->lo1, s.sa = ctx->sa;
        return s;
    }
    void restore(R5900Context *ctx, const Regs &s)
    {
        std::memcpy(ctx->r, s.r, sizeof(s.r));
        ctx->pc = s.pc, ctx->hi = s.hi, ctx->lo = s.lo, ctx->hi1 = s.hi1, ctx->lo1 = s.lo1, ctx->sa = s.sa;
    }

    void call(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, PS2Runtime::RecompiledFunction fn,
              uint32_t entry, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t ra)
    {
        SET_GPR_U32(ctx, 4, a0);
        SET_GPR_U32(ctx, 5, a1);
        SET_GPR_U32(ctx, 6, a2);
        SET_GPR_U32(ctx, 31, ra);
        ctx->pc = entry;
        fn(rdram, ctx, runtime);
    }

    // The arte menu tick's pad test (a0 = menu, a1 = 0x80): first the cheat's L3 test and page flip.
    // If a flip call is cut off at a checkpoint, the rest of the flip is skipped: the resumed call returns to 0x35C7F8
    // through a trap that clears v0 (no Square action that frame) and undoes a pending swap; the 0x80 test runs on the
    // next tick.
    void padTest(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!atEntry(ctx, kPadTest) || GPR_U32(ctx, 31) != kPadTestReturn || GPR_U32(ctx, 5) != kPadTestMask)
        {
            g_orig[PadTest](rdram, ctx, runtime);
            return;
        }
        const Regs regs = save(ctx);
        const uint32_t menu = GPR_U32(ctx, 4), sp = GPR_U32(ctx, 29);
        call(rdram, ctx, runtime, g_orig[PadTest], kPadTest, menu, kBtnL3, 0u, kPadTestReturn); // leaf
        const bool l3 = GPR_U32(ctx, 2) != 0u;
        restore(ctx, regs);
        if (l3)
        {
            const int unwinding = std::uncaught_exceptions();
            bool cut = true;
            struct OnThrow // a transfer thrown out of a flip call: same handling as a cut-off return
            {
                uint8_t *rdram;
                uint32_t sp;
                int unwinding;
                const bool &cut;
                ~OnThrow()
                {
                    if (cut && std::uncaught_exceptions() > unwinding)
                        (void)arm(rdram, kPadTestReturn, sp, 0u, false, false, true);
                }
            } onThrow{rdram, sp, unwinding, cut};
            const bool page2 = !g_page2.load(std::memory_order_relaxed);
            g_page2.store(page2, std::memory_order_relaxed);
            const uint32_t m = menu & 0x1FFFFFFFu;
            auto done = [&]() {
                if (ctx->pc == kPadTestReturn)
                    return true;
                if (!arm(rdram, kPadTestReturn, sp, 0u, false, false, true) && !g_noTrapLogged++)
                    std::fprintf(stderr, "[extra-artes] page flip cut off and no return trap: the menu may see a "
                                         "stray button this frame\n");
                cut = false; // handled here; the dispatcher resumes the cut-off call
                return false;
            };
            // the cheat's calls, same arguments: slot display of the shown character, selected arte text, sfx 6.
            // The sfx goes last: 0x3A3F20 -> 0x337FA0 -> 0x3385C0 -> 0x3383F0 are tail jumps, so that call always
            // ends with pc on the next jump instead of the return address; the dispatcher runs the rest and returns
            // to 0x35C7F8 through the v0 = 0 trap (the 0x80 test is skipped on the flip frame).
            call(rdram, ctx, runtime, &slotShow, kSlotShow, menu + 0x1F0u, load32(rdram, m + 0x1F0u + 0xA0u), 0u,
                 kPadTestReturn);
            if (!done())
                return;
            const uint32_t sel = load32(rdram, m + 0xE2Cu);
            call(rdram, ctx, runtime, g_info, kInfo, menu + 0x5E0u, load32(rdram, m + 0x14E0u),
                 load32(rdram, m + sel * 4u + 0x298u), kPadTestReturn);
            if (!done())
                return;
            if (g_flips.fetch_add(1u, std::memory_order_relaxed) < 4u)
                std::fprintf(stderr, "[extra-artes] arte menu: page %u\n", page2 ? 2u : 1u);
            call(rdram, ctx, runtime, g_sfx, kSfx, menu, 6u, 0u, kPadTestReturn);
            if (!done())
                return;
            cut = false;
            restore(ctx, regs);
        }
        g_orig[PadTest](rdram, ctx, runtime);
    }

    // ---- battle side (L1 held on the actor's controller) ----
    // The cheat's tests: slots on the held word +0x38, shortcuts on +0x3C (both bit 0x4 = L1).
    uint32_t padWord(const uint8_t *rdram, uint32_t actor, uint32_t offset)
    {
        if (!inRam(actor, 0x250u))
            return 0u;
        const uint32_t ctl = rdram[actor + kActorCtl] >> 6;
        const uint32_t pads = load32(rdram, kPadPtr) & 0x1FFFFFFFu;
        return pads != 0u ? load32(rdram, pads + ctl * kPadStride + offset) : 0u;
    }

    void battle(Fn fn, uint32_t entry, bool slotsToo, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t actor = GPR_U32(ctx, 4) & 0x1FFFFFFFu;
        const bool at = atEntry(ctx, entry);
        const bool slots = at && slotsToo && (padWord(rdram, actor, kPadHeld) & kBtnL1) != 0u;
        const bool cuts = at && (padWord(rdram, actor, kPadHeldCut) & kBtnL1) != 0u;
        const uint32_t rec = (slots || cuts) ? (load32(rdram, actor + kActorRec) & 0x1FFFFFFFu) : 0u;
        const uint32_t ra = GPR_U32(ctx, 31);
        Swap swap(rdram, ctx, rec, slots, cuts);
        g_orig[fn](rdram, ctx, runtime);
        if (fn == BtlArte && rec != 0u && valid(rec) && ctx->pc == ra && GPR_U32(ctx, 2) != 0u &&
            g_battleSwaps.fetch_add(1u, std::memory_order_relaxed) < 8u)
            std::fprintf(stderr, "[extra-artes] battle: L1 held, arte %u from the second set\n", GPR_U32(ctx, 2));
    }
    // 0x665810: arte for a direction (slots) or a shortcut; 0x6656B0: shortcut cast only
    void btlArte(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) { battle(BtlArte, kBtlArte, true, rdram, ctx, runtime); }
    void btlCut(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) { battle(BtlCut, kBtlCut, false, rdram, ctx, runtime); }

    // ---- binding ----
    PS2Runtime::RecompiledFunction *mainSlot(uint32_t address)
    {
        const uint32_t base = g_ps2RecompiledFunctionTableBase, end = g_ps2RecompiledFunctionTableEnd;
        if (address < base || address >= end || (address & 3u) != 0u)
            return nullptr;
        return &g_ps2RecompiledFunctionTable[(address - base) >> 2];
    }
    PS2Runtime::RecompiledFunction *btlSlot(uint32_t address)
    {
        const uint32_t base = g_ps2RecompiledFunctionTableBase_btl, end = g_ps2RecompiledFunctionTableEnd_btl;
        if (address < base || address >= end || (address & 3u) != 0u)
            return nullptr;
        return &g_ps2RecompiledFunctionTable_btl[(address - base) >> 2];
    }
}

void install(PS2Runtime &)
{
    const char *value = std::getenv("PS2X_EXTRA_ARTES");
    if (!(value && std::strcmp(value, "1") == 0))
        return; // default off: nothing bound
    struct Bind
    {
        Fn fn;
        uint32_t address;
        bool btl;
        PS2Runtime::RecompiledFunction wrapper;
    };
    const Bind binds[FnCount] = {
        {SlotShow, kSlotShow, false, &slotShow}, {SlotBind, kSlotBind, false, &slotBind},
        {CutShow, kCutShow, false, &cutShow},    {CutGet, kCutGet, false, &cutGet},
        {CutSet, kCutSet, false, &cutSet},       {PadTest, kPadTest, false, &padTest},
        {BtlArte, kBtlArte, true, &btlArte},     {BtlCut, kBtlCut, true, &btlCut},
    };
    // all or nothing: every slot must hold a generated function before any is replaced
    PS2Runtime::RecompiledFunction *slots[FnCount] = {};
    PS2Runtime::RecompiledFunction *sfx = mainSlot(kSfx), *info = mainSlot(kInfo);
    bool ok = sfx && *sfx && info && *info;
    for (const Bind &b : binds)
    {
        slots[b.fn] = b.btl ? btlSlot(b.address) : mainSlot(b.address);
        ok = ok && slots[b.fn] && *slots[b.fn] && *slots[b.fn] != b.wrapper;
    }
    if (!ok)
    {
        std::fprintf(stderr, "[extra-artes] off: a function to wrap is missing from the tables\n");
        return;
    }
    g_sfx = *sfx, g_info = *info;
    for (const Bind &b : binds)
    {
        g_orig[b.fn] = *slots[b.fn];
        *slots[b.fn] = b.wrapper;
    }
    ps2xFunctionTableChanged();
    ps2x::savestate::registerSaveCheck(&saveBusy);
    std::fprintf(stderr, "[extra-artes] on: L3 in the arte menu flips the slot / shortcut page, L1 held in battle "
                         "uses the second set (record +0x278..+0x28F, as the PS2 code cheat)\n");
}
}
