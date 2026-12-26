// Native versions of hot EE routines (finding 019, (c)): the field data's LZSS decoder and the libc memcpy and memset,
// which the recompiled code runs one guest instruction at a time (a pc store per instruction, an address check per
// access, a call per loop iteration).
//
// Each routine is its guest code line for line, on host variables: the same RAM writes in the same order, the same
// final registers (all 128 bits), branch_pc, and the same cycles at the same backward branches (the charge
// PS2Runtime::eeCheckpointDue makes for the n the generated code passes there), so an event falls due at the same
// iteration and the scheduler sees the same state. A routine takes a call only when every address it touches at entry
// is plain EE RAM; where a later iteration would touch an address outside it (I/O, scratchpad, the mirrors above
// 0x10000000), it stops at that loop head and the recompiled function carries on from its resume entry there.
//
// TOA_EE_NATIVE=1 binds them; =verify runs the routine on a copy first (the context, and RAM pages copied on write),
// then the recompiled code for real, and compares the context, the written pages and the deferred cycles. Calls in
// which either side meets the scheduler are counted as not compared. Results go to stderr.
#include "ee_native.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ee_scheduler.h"
#include "runtime/ps2_save_state.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <memory>
#include <type_traits>
#include <utility>
#include <unordered_map>
#include <vector>

// The recompiled functions (generated/): the fallback, and the comparison under verify.
void sub_00335560_0x335560(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void sub_00281D28_0x281d28(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void sub_0022C1E0_0x22c1e0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void sub_00292250_0x292250(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void sub_00281EE0_0x281ee0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void sub_0022CC40_0x22cc40(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void sub_00291F80_0x291f80(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void sub_00292150_0x292150(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void sub_0032AFE0_0x32afe0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
// Written by the build (tools/gen_local.py, right after the recompiler) from the player's own disc.
#include TOA_EE_NATIVE_GEN_DECL

// The deferred-checkpoint budget and the loop charge (Kernel/EeScheduler.cpp; PS2Runtime::eeCheckpointDue).
extern uint64_t g_ps2xEeDeferred;
extern std::atomic<uint64_t> g_ps2xEeDeferBudget;
extern uint32_t g_ps2xEeLoopCycles;
extern uint32_t g_ps2xEeLoopCap;
extern bool g_ps2xEeCycleStats;

namespace toa::ee_native
{
namespace
{
    // Below PS2_IO_BASE every address is EE RAM, read and written at addr & PS2_RAM_MASK (Ps2IsSpecialAddress).
    constexpr uint32_t kPlainEnd = PS2_IO_BASE;
    static_assert(!Ps2IsSpecialAddress(kPlainEnd - 1u) && Ps2IsSpecialAddress(kPlainEnd));
    static_assert(std::is_trivially_copyable_v<R5900Context>);

    constexpr uint64_t sx(uint32_t v) { return static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(v))); }
    constexpr uint32_t lo32(uint64_t v) { return static_cast<uint32_t>(v); }

    // [reg + offset, + bytes) is plain RAM.
    inline bool plain(uint64_t reg, uint32_t offset, uint32_t bytes)
    {
        const uint32_t a = lo32(reg) + offset;
        return a < kPlainEnd && kPlainEnd - a >= bytes;
    }

    // A byte count the guest code keeps sign-extended, at most the size of RAM, over plain RAM from <reg>.
    inline bool plainCount(uint64_t reg, uint64_t count)
    {
        return count == 0u || plain(reg, 0u, static_cast<uint32_t>(count));
    }
    inline bool saneCount(uint64_t count) { return count == sx(lo32(count)) && count <= PS2_RAM_SIZE; }

    inline uint64_t getLo(const R5900Context *c, int r)
    {
        uint64_t v;
        std::memcpy(&v, &c->r[r], 8);
        return v;
    }
    inline uint64_t getHi(const R5900Context *c, int r)
    {
        uint64_t v;
        std::memcpy(&v, reinterpret_cast<const uint8_t *>(&c->r[r]) + 8, 8);
        return v;
    }
    inline void setLo(R5900Context *c, int r, uint64_t v) { std::memcpy(&c->r[r], &v, 8); }
    inline void setHi(R5900Context *c, int r, uint64_t v) { std::memcpy(reinterpret_cast<uint8_t *>(&c->r[r]) + 8, &v, 8); }

    struct Q // a quadword, low half first
    {
        uint64_t lo, hi;
    };

    // EE RAM as the generated code's fast path reads and writes it (FAST_READ*/FAST_WRITE*, ps2_runtime_macros.h).
    struct DirectRam
    {
        uint8_t *ram;
        uint8_t ld8(uint32_t a) const { return ram[a & PS2_RAM_MASK]; }
        void st8(uint32_t a, uint8_t v) { ram[a & PS2_RAM_MASK] = v; }
        uint16_t ld16(uint32_t a) const { return Ps2FastRead16(ram, a); }
        void st16(uint32_t a, uint16_t v) { Ps2FastWrite16(ram, a, v); }
        uint32_t ld32(uint32_t a) const { return Ps2FastRead32(ram, a); }
        void st32(uint32_t a, uint32_t v) { Ps2FastWrite32(ram, a, v); }
        uint64_t ld64(uint32_t a) const
        {
            const uint32_t o = a & PS2_RAM_MASK;
            uint64_t v = 0;
            if (o <= PS2_RAM_SIZE - 8u)
                std::memcpy(&v, ram + o, 8);
            else
                for (uint32_t i = 0; i < 8u; ++i)
                    v |= uint64_t(ram[(o + i) & PS2_RAM_MASK]) << (8u * i);
            return v;
        }
        void st64(uint32_t a, uint64_t v)
        {
            const uint32_t o = a & PS2_RAM_MASK;
            if (o <= PS2_RAM_SIZE - 8u)
                std::memcpy(ram + o, &v, 8);
            else
                for (uint32_t i = 0; i < 8u; ++i)
                    ram[(o + i) & PS2_RAM_MASK] = uint8_t(v >> (8u * i));
        }
        Q ld128(uint32_t a) const
        {
            Q q;
            std::memcpy(&q, ram + (a & ~0xFu & PS2_RAM_MASK), 16);
            return q;
        }
        void st128(uint32_t a, Q q) { std::memcpy(ram + (a & ~0xFu & PS2_RAM_MASK), &q, 16); }
    };

    // RAM for the copy under verify: reads see the real RAM, writes go to pages copied from it.
    struct ShadowRam
    {
        const uint8_t *ram;
        std::unordered_map<uint32_t, std::unique_ptr<uint8_t[]>> pages; // RAM offset >> 12 -> that page as written

        uint8_t ld8(uint32_t a) const
        {
            const uint32_t o = a & PS2_RAM_MASK;
            const auto it = pages.find(o >> 12);
            return it == pages.end() ? ram[o] : it->second[o & 0xFFFu];
        }
        void st8(uint32_t a, uint8_t v)
        {
            const uint32_t o = a & PS2_RAM_MASK;
            std::unique_ptr<uint8_t[]> &page = pages[o >> 12];
            if (!page)
            {
                page = std::make_unique<uint8_t[]>(4096);
                std::memcpy(page.get(), ram + (o & ~0xFFFu), 4096);
            }
            page[o & 0xFFFu] = v;
        }
        uint16_t ld16(uint32_t a) const { return uint16_t(ld8(a) | (uint32_t(ld8(a + 1u)) << 8)); }
        void st16(uint32_t a, uint16_t v)
        {
            st8(a, uint8_t(v));
            st8(a + 1u, uint8_t(v >> 8));
        }
        uint32_t ld32(uint32_t a) const
        {
            uint32_t v = 0;
            for (uint32_t i = 0; i < 4u; ++i)
                v |= uint32_t(ld8(a + i)) << (8u * i);
            return v;
        }
        void st32(uint32_t a, uint32_t v)
        {
            for (uint32_t i = 0; i < 4u; ++i)
                st8(a + i, uint8_t(v >> (8u * i)));
        }
        uint64_t ld64(uint32_t a) const
        {
            uint64_t v = 0;
            for (uint32_t i = 0; i < 8u; ++i)
                v |= uint64_t(ld8(a + i)) << (8u * i);
            return v;
        }
        void st64(uint32_t a, uint64_t v)
        {
            for (uint32_t i = 0; i < 8u; ++i)
                st8(a + i, uint8_t(v >> (8u * i)));
        }
        Q ld128(uint32_t a) const { return Q{ld64(a & ~0xFu), ld64((a & ~0xFu) + 8u)}; }
        void st128(uint32_t a, Q q)
        {
            st64(a & ~0xFu, q.lo);
            st64((a & ~0xFu) + 8u, q.hi);
        }
    };

    // The cycles eeCheckpointDue charges a backward branch whose generated code passes <n>.
    inline uint32_t charge(uint32_t n) { return g_ps2xEeLoopCycles ? g_ps2xEeLoopCycles : std::min(n, g_ps2xEeLoopCap); }

    enum class Exit
    {
        Returned, // ran to its jr $ra
        Unwound,  // eeCheckpointDue asked to unwind; the context is at that loop head
        Stopped,  // the context is at a loop head the routine does not pass: the recompiled function's to go on from
    };

    uint64_t g_copySlowEdges = 0; // verify: the copy's backward branches that would have called the scheduler
    // PS2X_EE_DISPATCH_FASTPATH (ps2_runtime.cpp reads it the same way): the copy charges a guest call or return as
    // dispatchGuestBranch would, which does not take the deferred budget when it is 0.
    bool g_dispatchFastPath = true;

    // eeCheckpointDue for <cycles> at once.
    inline bool checkpointOf(PS2Runtime *runtime, uint32_t cycles)
    {
        const uint32_t kept = g_ps2xEeLoopCycles;
        g_ps2xEeLoopCycles = cycles; // read by the call only: no guest code runs inside it
        const bool due = runtime->eeCheckpointDue(cycles);
        g_ps2xEeLoopCycles = kept;
        return due;
    }

// A backward branch to <head>, whose generated code passes <n> (charged <c>): eeCheckpointDue's fast path inline (its
// deferred budget, read at every branch as there: other threads lower it), its full call with the registers written
// back otherwise. On the copy (kCopy) the scheduler is not called: it goes on as if it had said "not due" (verify
// then compares the registers and the RAM, not the cycles).
#define EE_NATIVE_BRANCH(n, c, head)                                                                                   \
    do                                                                                                                 \
    {                                                                                                                  \
        const uint64_t next_ = deferred + (c);                                                                         \
        if (next_ < g_ps2xEeDeferBudget.load(std::memory_order_relaxed))                                               \
            deferred = next_;                                                                                          \
        else if constexpr (kCopy)                                                                                      \
            deferred = next_, ++g_copySlowEdges;                                                                       \
        else                                                                                                           \
        {                                                                                                              \
            store();                                                                                                   \
            ctx->pc = (head);                                                                                          \
            g_ps2xEeDeferred = deferred;                                                                               \
            const bool due_ = runtime->eeCheckpointDue(n);                                                             \
            deferred = g_ps2xEeDeferred;                                                                               \
            if (due_)                                                                                                  \
                return Exit::Unwound;                                                                                  \
            load();                                                                                                    \
        }                                                                                                              \
    } while (0)

// EE_NATIVE_BRANCH for the decoder: the registers go back to the context only when the call
// unwinds (nothing the scheduler does before that looks at them; the idle-loop watch reads the pc and gp).
#define EE_NATIVE_BRANCH_LEAN(n, c, head)                                                                              \
    do                                                                                                                 \
    {                                                                                                                  \
        const uint64_t next_ = deferred + (c);                                                                         \
        if (next_ < g_ps2xEeDeferBudget.load(std::memory_order_relaxed))                                               \
            deferred = next_;                                                                                          \
        else if constexpr (kCopy)                                                                                      \
            deferred = next_, ++g_copySlowEdges;                                                                       \
        else                                                                                                           \
        {                                                                                                              \
            ctx->pc = (head);                                                                                          \
            g_ps2xEeDeferred = deferred;                                                                               \
            const bool due_ = runtime->eeCheckpointDue(n);                                                             \
            deferred = g_ps2xEeDeferred;                                                                               \
            if (due_)                                                                                                  \
            {                                                                                                          \
                store();                                                                                               \
                return Exit::Unwound;                                                                                  \
            }                                                                                                          \
        }                                                                                                              \
    } while (0)

// Stop at loop head <head> unless <cond> (the next iteration's addresses are plain RAM).
#define EE_NATIVE_STOP_UNLESS(cond, head)                                                                              \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(cond))                                                                                                   \
        {                                                                                                              \
            store();                                                                                                   \
            ctx->pc = (head);                                                                                          \
            return Exit::Stopped;                                                                                      \
        }                                                                                                              \
    } while (0)

    // sub_00335560: LZSS decoder. Output a0, input [a1, a2), 4 KB window a3 (first filled with the game's pattern:
    // zeros, then byte pairs), flag byte | 0xFF00, a match is 2 bytes: offset b0 | (b1 & 0xF0) << 4, length
    // (b1 & 0xF) + 3. Saves s0-s3 with sq below sp. Charges: the generated code's (weighted path costs).
    // A whole flag bit (a byte, or a match) goes in one step while its cycles fit in what is left of the deferred
    // budget: the branches in it would all have taken the fast path. The registers after it are the loop's own.
    // TOA_WM_TILE_KEEP (default on, =0 off): the world map unpacks its ground again and again while the party walks, the camera
    // turns or the airship flies, up to half a megabyte in one tick, several emulated fields each time. For the calls from
    // those two places the last unpacked files are kept: the same bytes again are copied (the packed bytes are compared
    // whole), new ones are unpacked in one go, and either costs a cycle per 16 bytes. RAM and registers are the decoder's.
    // The callers are known by the return address sub_00335100 saved.
    struct TileKeep
    {
        struct File
        {
            std::vector<uint8_t> packed, bytes;
            uint8_t window[0x1000];
            uint64_t regs[7]; // at, v1, t0, t2, t3, t4, t5
            uint32_t branch = 0u;
            uint64_t used = 0u;
        };
        bool on = false;
        File file[8]; // the five sectors in view and what a turn back needs: under 7 MB
        uint64_t clock = 0u, calls = 0u, copied = 0u;
    };
    TileKeep g_tiles; // EE thread only
    struct Lzss
    {
        static constexpr uint32_t kUnpackReturn = TOA_A(0x335178u); // sub_00335100's call of the decoder returns here
        static constexpr uint32_t kTileReturn = TOA_A(0x67F7E4u);   // FIELD sub_0067F5F0: a ground tile
        static constexpr uint32_t kSectorReturn = TOA_A(0x6BA014u); // FIELD sub_006B98A0: a sector's tile data
        static constexpr uint32_t kMostPacked = 1024u * 1024u, kMostBytes = 2048u * 1024u;
        // A call of the world map's (sp as at the entry).
        static bool tileCall(const DirectRam &ram, const R5900Context *ctx, uint32_t sp)
        {
            if (!g_tiles.on || lo32(getLo(ctx, 31)) != kUnpackReturn || !plain(sp, 0u, 4u))
                return false;
            const uint32_t caller = ram.ld32(sp);
            return caller == kTileReturn || caller == kSectorReturn;
        }

        // The decoder's own loop on host memory; <window> as the set-up left it. False: too long, or more input than there is.
        static bool unpack(TileKeep::File &f)
        {
            const uint8_t *in = f.packed.data(), *const end = in + f.packed.size() - 2u; // two bytes past the end are in <packed>
            static std::vector<uint8_t> room(kMostBytes); // EE thread only
            uint8_t *out = room.data(), *const last = out + kMostBytes - 18u;
            uint32_t flags = 0u, at = 4078u, b0 = 0u, t2 = 0u, t3 = 0u, t4 = 0u, t5 = 0u;
            bool match = false, any = false;
            while (in < end)
            {
                if (out > last)
                    return false;
                flags >>= 1;
                if ((flags & 0x100u) == 0u)
                    flags = *in++ | 0xFF00u;
                b0 = in[0];
                if ((flags & 1u) != 0u)
                {
                    f.window[at] = uint8_t(b0), *out++ = uint8_t(b0);
                    at = (at + 1u) & 0xFFFu, in += 1, t2 = b0, match = false;
                    continue;
                }
                const uint32_t b1 = in[1], count = (b1 & 0xFu) + 3u, from = b0 | ((b1 & 0xF0u) << 4);
                in += 2;
                if (from + 18u <= 0x1000u && at + 18u <= 0x1000u && at - from >= 18u) // no wrap, nothing read back
                {
                    uint8_t run[18];
                    std::memcpy(run, f.window + from, 18), std::memcpy(out, run, 18);
                    std::memcpy(f.window + at, run, count);
                }
                else
                    for (uint32_t k = 0u; k < count; ++k)
                        out[k] = f.window[(at + k) & 0xFFFu] = f.window[(from + k) & 0xFFFu];
                out += count, at = (at + count) & 0xFFFu;
                t2 = out[-1], t3 = count - 1u, t4 = from, t5 = count, match = any = true;
            }
            if (in != end && in != end + 1 && in != end + 2)
                return false;
            f.bytes.assign(room.data(), out);
            const uint64_t regs[7] = {any ? 1u : 0u, at, flags, t2, t3, t4, t5};
            std::memcpy(f.regs, regs, sizeof regs);
            f.branch = match ? TOA_A(0x335804u) : TOA_A(0x335844u);
            f.used = any ? 1u : 0u; // no match in it: the caller leaves those registers alone
            f.packed.push_back(uint8_t(in - end)); // how far past the end the last token read
            return true;
        }

        // The whole file at <in>, <size> bytes, with its output at <out> and the window at <window>; null: unpack as always.
        static const TileKeep::File *tile(DirectRam &ram, uint32_t in, uint32_t size, uint32_t out, uint32_t window, uint32_t sp)
        {
            if (size < 16u || size > kMostPacked || !plain(in, 0u, size + 2u) || !plain(out, 0u, kMostBytes) || !plain(window, 0u, 0x1000u))
                return nullptr;
            TileKeep &k = g_tiles;
            ++k.calls, ++k.clock;
            TileKeep::File *f = nullptr, *oldest = &k.file[0];
            for (TileKeep::File &have : k.file)
            {
                if (have.packed.size() == size + 3u && std::memcmp(have.packed.data(), ram.ram + in, size + 2u) == 0)
                    f = &have;
                if (have.used < oldest->used)
                    oldest = &have;
            }
            if (f)
                ++k.copied;
            else
            {
                f = oldest;
                f->packed.assign(ram.ram + in, ram.ram + in + size + 2u);
                std::memcpy(f->window, ram.ram + window, 0x1000u);
                if (!unpack(*f) || f->used == 0u)
                {
                    f->packed.clear(), f->used = 0u;
                    return nullptr;
                }
            }
            f->used = k.clock + 1u;
            const uint32_t bytes = uint32_t(f->bytes.size());
            const auto apart = [](uint32_t a, uint32_t an, uint32_t b, uint32_t bn) { return a + an <= b || b + bn <= a; };
            if (!apart(out, bytes, in, size + 2u) || !apart(out, bytes, window, 0x1000u) || !apart(out, bytes, sp, 0x44u) || !apart(window, 0x1000u, in, size + 2u))
                return nullptr; // it reads what it writes: byte by byte
            std::memcpy(ram.ram + out, f->bytes.data(), bytes);
            std::memcpy(ram.ram + window, f->window, 0x1000u);
            if (k.calls == 600u)
                std::fprintf(stderr, "[ee-native] world map: of 600 ground files %llu were still kept\n", static_cast<unsigned long long>(k.copied));
            return f;
        }

        static constexpr uint32_t kEntry = TOA_A(0x335560u);
        static constexpr const char *kName = "lzss sub_00335560";
        static constexpr PS2Runtime::RecompiledFunction kRecompiled = &sub_00335560_0x335560;
        // The loop heads, where an unwound call resumes (the generated function's resume entries): bound too, so a
        // decode the scheduler interrupts goes on natively. Each is the label of the same name below.
        static constexpr uint32_t kHeads[] = {TOA_A(0x335578u), TOA_A(0x3355F4u), TOA_A(0x335630u), TOA_A(0x335788u), TOA_A(0x3357D8u), TOA_A(0x335810u)};
        static bool resumes(uint32_t pc)
        {
            return std::find(std::begin(kHeads), std::end(kHeads), pc) != std::end(kHeads);
        }

        static bool admit(const R5900Context *ctx)
        {
            const uint32_t sp = lo32(getLo(ctx, 29)); // the four sq / lq: below sp at the entry, from sp after it
            const uint32_t save = (ctx->pc == kEntry ? sp - 64u : sp) & ~0xFu;
            return save < kPlainEnd && kPlainEnd - save >= 64u && plain(getLo(ctx, 7), 0u, 0x1000u);
        }

        template <class Ram, bool kCopy>
        static Exit run(Ram &ram, R5900Context *ctx, PS2Runtime *runtime, uint64_t &deferred)
        {
            (void)runtime;
            uint64_t at, v1, a0, a1, t0, t1, t2, t3, t4, t5, t6, t7, s0, s1, s2, s3, t8, t9, sp;
            uint32_t bpc;
            const uint64_t a2 = getLo(ctx, 6), a3 = getLo(ctx, 7);
            const uint32_t a3w = lo32(a3);
            const auto load = [&]
            {
                at = getLo(ctx, 1), v1 = getLo(ctx, 3), a0 = getLo(ctx, 4), a1 = getLo(ctx, 5);
                t0 = getLo(ctx, 8), t1 = getLo(ctx, 9), t2 = getLo(ctx, 10), t3 = getLo(ctx, 11);
                t4 = getLo(ctx, 12), t5 = getLo(ctx, 13), t6 = getLo(ctx, 14), t7 = getLo(ctx, 15);
                s0 = getLo(ctx, 16), s1 = getLo(ctx, 17), s2 = getLo(ctx, 18), s3 = getLo(ctx, 19);
                t8 = getLo(ctx, 24), t9 = getLo(ctx, 25), sp = getLo(ctx, 29);
                bpc = ctx->branch_pc;
            };
            const auto store = [&]
            {
                setLo(ctx, 1, at), setLo(ctx, 3, v1), setLo(ctx, 4, a0), setLo(ctx, 5, a1);
                setLo(ctx, 8, t0), setLo(ctx, 9, t1), setLo(ctx, 10, t2), setLo(ctx, 11, t3);
                setLo(ctx, 12, t4), setLo(ctx, 13, t5), setLo(ctx, 14, t6), setLo(ctx, 15, t7);
                setLo(ctx, 16, s0), setLo(ctx, 17, s1), setLo(ctx, 18, s2), setLo(ctx, 19, s3);
                setLo(ctx, 24, t8), setLo(ctx, 25, t9), setLo(ctx, 29, sp);
                ctx->branch_pc = bpc;
                ctx->in_delay_slot = false;
            };
            load();
            const uint32_t c19 = charge(19u), c20 = charge(20u), c128 = charge(128u), c17 = charge(17u),
                           c25 = charge(25u);
            switch (ctx->pc) // a resume at a loop head: the registers are loaded, on from its label
            {
            case TOA_A(0x335578u): goto l578;
            case TOA_A(0x3355F4u): goto l5f4;
            case TOA_A(0x335630u): goto l630;
            case TOA_A(0x335788u): goto l788;
            case TOA_A(0x3357D8u): goto l7d8;
            case TOA_A(0x335810u): goto l810;
            default: break;
            }

            sp = sx(lo32(sp) - 64u);
            t1 = 0u;
            ram.st128(lo32(sp) + 48u, Q{s3, getHi(ctx, 19)});
            ram.st128(lo32(sp) + 32u, Q{s2, getHi(ctx, 18)});
            ram.st128(lo32(sp) + 16u, Q{s1, getHi(ctx, 17)});
            ram.st128(lo32(sp) + 0u, Q{s0, getHi(ctx, 16)});
        l578: // window: zeros
            t0 = sx(a3w + lo32(t1));
            ram.st8(lo32(t0) + 0u, 0u);
            t1 = sx(lo32(t1) + 8u);
            ram.st8(lo32(t0) + 1u, 0u);
            v1 = static_cast<int64_t>(t1) < 4070 ? 1u : 0u;
            for (uint32_t k = 2u; k <= 6u; ++k)
                ram.st8(lo32(t0) + k, 0u);
            bpc = TOA_A(0x3355A0u); // bne v1, zero; delay: sb zero, 7(t0)
            ram.st8(lo32(t0) + 7u, 0u);
            if (v1 != 0u)
            {
                EE_NATIVE_BRANCH_LEAN(19u, c19, TOA_A(0x335578u));
                goto l578;
            }
            t0 = sx(a3w + lo32(t1));
            v1 = sx(lo32(t1) + 1u);
            ram.st8(lo32(t0), 0u);
            v1 = sx(a3w + lo32(v1));
            ram.st8(lo32(v1), 0u);
            t7 = 0u;
            v1 = sx(lo32(t1) + 2u);
            t0 = sx(a3w + lo32(v1));
            v1 = sx(lo32(t1) + 3u);
            ram.st8(lo32(t0), 0u);
            v1 = sx(a3w + lo32(v1));
            ram.st8(lo32(v1), 0u);
            v1 = sx(lo32(t1) + 4u);
            t0 = sx(a3w + lo32(v1));
            v1 = sx(lo32(t1) + 5u);
            ram.st8(lo32(t0), 0u);
            v1 = sx(a3w + lo32(v1));
            t0 = 0u;
            ram.st8(lo32(v1), 0u);
        l5f4: // window: i, 0 x 4 for i = 0..255
            v1 = sx(a3w + lo32(t7));
            for (uint32_t k = 0u; k < 8u; k += 2u)
            {
                ram.st8(lo32(v1) + k, uint8_t(t0));
                ram.st8(lo32(v1) + k + 1u, 0u);
            }
            t0 = sx(lo32(t0) + 1u);
            v1 = static_cast<int64_t>(t0) < 256 ? 1u : 0u;
            {
                const bool taken = v1 != 0u; // bne v1, zero; delay: addiu t7, t7, 8
                bpc = TOA_A(0x335620u);
                t7 = sx(lo32(t7) + 8u);
                if (taken)
                {
                    EE_NATIVE_BRANCH_LEAN(20u, c20, TOA_A(0x3355F4u));
                    goto l5f4;
                }
            }
            t6 = 0u;
            t5 = 255u;
        l630: // window: i, 0xFF x 3, i for i = 0..255, eight runs per iteration
            t0 = sx(a3w + lo32(t7));
            v1 = sx(lo32(t7) + 7u);
            ram.st8(lo32(t0) + 0u, uint8_t(t6));
            s2 = sx(a3w + lo32(v1));
            ram.st8(lo32(t0) + 1u, uint8_t(t5));
            v1 = sx(lo32(t7) + 14u);
            ram.st8(lo32(t0) + 2u, uint8_t(t6));
            t4 = sx(a3w + lo32(v1));
            ram.st8(lo32(t0) + 3u, uint8_t(t5));
            v1 = sx(lo32(t7) + 21u);
            ram.st8(lo32(t0) + 4u, uint8_t(t6));
            t2 = sx(a3w + lo32(v1));
            ram.st8(lo32(t0) + 5u, uint8_t(t5));
            s0 = sx(lo32(t7) + 35u);
            s1 = sx(lo32(t6) + 1u);
            ram.st8(lo32(t0) + 6u, uint8_t(t6));
            ram.st8(lo32(s2) + 0u, uint8_t(s1));
            v1 = sx(lo32(t7) + 28u);
            ram.st8(lo32(s2) + 1u, uint8_t(t5));
            t0 = sx(a3w + lo32(v1));
            ram.st8(lo32(s2) + 2u, uint8_t(s1));
            s3 = sx(a3w + lo32(s0));
            ram.st8(lo32(s2) + 3u, uint8_t(t5));
            t8 = sx(lo32(t7) + 49u);
            ram.st8(lo32(s2) + 4u, uint8_t(s1));
            s0 = sx(lo32(t7) + 42u);
            ram.st8(lo32(s2) + 5u, uint8_t(t5));
            t9 = sx(a3w + lo32(t8));
            ram.st8(lo32(s2) + 6u, uint8_t(s1));
            t3 = sx(lo32(t6) + 2u);
            ram.st8(lo32(t4) + 0u, uint8_t(t3));
            s1 = sx(a3w + lo32(s0));
            ram.st8(lo32(t4) + 1u, uint8_t(t5));
            t1 = sx(lo32(t6) + 3u);
            ram.st8(lo32(t4) + 2u, uint8_t(t3));
            v1 = sx(lo32(t6) + 4u);
            ram.st8(lo32(t4) + 3u, uint8_t(t5));
            s2 = sx(lo32(t6) + 5u);
            ram.st8(lo32(t4) + 4u, uint8_t(t3));
            s0 = sx(lo32(t6) + 6u);
            ram.st8(lo32(t4) + 5u, uint8_t(t5));
            t8 = sx(lo32(t6) + 7u);
            ram.st8(lo32(t4) + 6u, uint8_t(t3));
            t6 = sx(lo32(t6) + 8u);
            ram.st8(lo32(t2) + 0u, uint8_t(t1));
            t3 = static_cast<int64_t>(t6) < 256 ? 1u : 0u;
            ram.st8(lo32(t2) + 1u, uint8_t(t5));
            t7 = sx(lo32(t7) + 56u);
            for (uint32_t k = 2u; k <= 6u; k += 2u)
            {
                ram.st8(lo32(t2) + k, uint8_t(t1));
                if (k < 6u)
                    ram.st8(lo32(t2) + k + 1u, uint8_t(t5));
            }
            for (const auto &[base, value] : {std::pair{t0, v1}, std::pair{s3, s2}, std::pair{s1, s0}})
                for (uint32_t k = 0u; k <= 6u; ++k)
                    ram.st8(lo32(base) + k, uint8_t(k & 1u ? t5 : value));
            for (uint32_t k = 0u; k <= 5u; ++k)
                ram.st8(lo32(t9) + k, uint8_t(k & 1u ? t5 : t8));
            {
                const bool taken = t3 != 0u; // bne t3, zero; delay: sb t8, 6(t9)
                bpc = TOA_A(0x335770u);
                ram.st8(lo32(t9) + 6u, uint8_t(t8));
                if (taken)
                {
                    EE_NATIVE_BRANCH_LEAN(128u, c128, TOA_A(0x335630u));
                    goto l630;
                }
            }
            at = a1 < a2 ? 1u : 0u;
            v1 = 4078u;
            {
                const bool taken = at == 0u; // beq at, zero; delay: daddu t0, zero, zero
                bpc = TOA_A(0x335780u);
                t0 = 0u;
                if (taken)
                    goto l850;
            }
            if constexpr (std::is_same_v<Ram, DirectRam> && !kCopy)
                if (tileCall(ram, ctx, lo32(sp) + 64u) && a2 - a1 <= kMostPacked)
                    if (const TileKeep::File *f = tile(ram, lo32(a1), lo32(a2 - a1), lo32(a0), a3w, lo32(sp)))
                    {
                        const uint32_t bytes = uint32_t(f->bytes.size());
                        a0 = sx(lo32(a0) + bytes), a1 = a2 + f->packed.back(), t1 = 0u, bpc = f->branch;
                        at = f->regs[0], v1 = f->regs[1], t0 = f->regs[2], t2 = f->regs[3], t3 = f->regs[4], t4 = f->regs[5], t5 = f->regs[6];
                        const uint32_t c = bytes / 16u + 1u;
                        if (deferred + c < g_ps2xEeDeferBudget.load(std::memory_order_relaxed))
                            deferred += c;
                        else
                        {
                            ctx->pc = TOA_A(0x335810u); // the loop's end test: nothing left, on to the return
                            g_ps2xEeDeferred = deferred;
                            const bool due = checkpointOf(runtime, c);
                            deferred = g_ps2xEeDeferred;
                            if (due)
                            {
                                store();
                                return Exit::Unwound;
                            }
                        }
                        goto l850;
                    }
        l788: // next flag bit; a new flag byte every eighth
            EE_NATIVE_STOP_UNLESS(plain(a1, 0u, 3u) && plain(a0, 0u, 1u), TOA_A(0x335788u));
            {
                const uint64_t budget = g_ps2xEeDeferBudget.load(std::memory_order_relaxed);
                uint64_t flags = lo32(t0) >> 1;
                uint32_t in = lo32(a1);
                if ((flags & 0x100u) == 0u)
                    flags = ram.ld8(in++) | 0xFF00u;
                const uint32_t b0 = ram.ld8(in);
                if ((flags & 1u) != 0u)
                {
                    const bool more = in + 1u < a2;
                    const uint64_t next = deferred + c25 + (more ? c25 : 0u);
                    if (next < budget)
                    {
                        ram.st8(a3w + lo32(v1), uint8_t(b0));
                        ram.st8(lo32(a0), uint8_t(b0));
                        deferred = next, t0 = flags, a1 = in + 1u, a0 = sx(lo32(a0) + 1u), v1 = (v1 + 1u) & 0xFFFu;
                        t2 = b0, t1 = more ? 1u : 0u, bpc = TOA_A(0x335844u);
                        if (more)
                            goto l788;
                        goto l850;
                    }
                }
                else
                {
                    const uint32_t b1 = ram.ld8(in + 1u), count = (b1 & 0xFu) + 3u;
                    const bool more = in + 2u < a2;
                    const uint64_t next = deferred + uint64_t(count - 1u) * c17 + (more ? c25 : 0u);
                    if (next < budget && plain(a0, 0u, count))
                    {
                        const uint32_t from = b0 | ((b1 & 0xF0u) << 4), to = lo32(a0);
                        uint32_t at_ = lo32(v1);
                        uint8_t v = 0u;
                        bool whole = false;
                        if constexpr (std::is_same_v<Ram, DirectRam>)
                        {
                            // in one copy: no wrap in the window, no byte of it read back after it was written, the output elsewhere
                            whole = from + count <= 0x1000u && at_ + count <= 0x1000u && at_ - from >= count && (to + count <= a3w || to - a3w >= 0x1000u);
                            if (whole)
                            {
                                const uint8_t *source = ram.ram + a3w + from;
                                uint8_t *window = ram.ram + a3w + at_, *output = ram.ram + to;
                                if (count >= 8u) // 8 to 18 bytes: the first 8, the middle, the last 8
                                {
                                    uint64_t x, y, z;
                                    std::memcpy(&x, source, 8), std::memcpy(&y, source + (count - 8u) / 2u, 8), std::memcpy(&z, source + count - 8u, 8);
                                    for (uint8_t *d : {window, output})
                                        std::memcpy(d, &x, 8), std::memcpy(d + (count - 8u) / 2u, &y, 8), std::memcpy(d + count - 8u, &z, 8);
                                }
                                else // 3 to 7 bytes
                                {
                                    uint16_t x, y;
                                    uint8_t mid[3];
                                    std::memcpy(&x, source, 2), std::memcpy(&y, source + count - 2u, 2), std::memcpy(mid, source + (count - 3u) / 2u, 3);
                                    for (uint8_t *d : {window, output})
                                        std::memcpy(d, &x, 2), std::memcpy(d + (count - 3u) / 2u, mid, 3), std::memcpy(d + count - 2u, &y, 2);
                                }
                                v = output[count - 1u];
                                at_ = (at_ + count) & 0xFFFu;
                            }
                        }
                        for (uint32_t k = 0u; k < count && !whole; ++k)
                        {
                            v = uint8_t(ram.ld8(a3w + ((from + k) & 0xFFFu)));
                            ram.st8(a3w + at_, v);
                            at_ = (at_ + 1u) & 0xFFFu;
                            ram.st8(to + k, v);
                        }
                        deferred = next, t0 = flags, a1 = in + 2u, a0 = sx(to + count), v1 = at_;
                        t2 = v, t3 = count - 1u, t4 = from, t5 = count, at = 1u, t1 = more ? 1u : 0u, bpc = TOA_A(0x335804u);
                        if (more)
                            goto l788;
                        goto l850;
                    }
                }
            }
            t0 = sx(lo32(t0) >> 1);
            t1 = t0 & 0x100u;
            if (t1 != 0u)
                goto l7a8;
            t0 = ram.ld8(lo32(a1));
            t0 |= 0xFF00u;
            a1 = sx(lo32(a1) + 1u);
        l7a8:
            t1 = t0 & 1u;
            if (t1 != 0u)
                goto l828;
            t3 = ram.ld8(lo32(a1) + 1u);
            t5 = 0u;
            t4 = ram.ld8(lo32(a1));
            t1 = t3 & 0xF0u;
            t2 = sx(lo32(t1) << 4);
            a1 = sx(lo32(a1) + 2u);
            t1 = t3 & 0xFu;
            t4 |= t2;
            t3 = sx(lo32(t1) + 2u);
        l7d8: // match: one byte from the window
            EE_NATIVE_STOP_UNLESS(plain(a0, 0u, 1u), TOA_A(0x3357D8u));
            t1 = sx(lo32(t5) + lo32(t4));
            t2 = t1 & 0xFFFu;
            t5 = sx(lo32(t5) + 1u);
            t2 = sx(a3w + lo32(t2));
            t1 = sx(a3w + lo32(v1));
            t2 = ram.ld8(lo32(t2));
            v1 = sx(lo32(v1) + 1u);
            at = t3 < t5 ? 1u : 0u;
            v1 &= 0xFFFu;
            ram.st8(lo32(t1), uint8_t(t2));
            ram.st8(lo32(a0), uint8_t(t2));
            {
                const bool taken = at == 0u; // beq at, zero; delay: addiu a0, a0, 1
                bpc = TOA_A(0x335804u);
                a0 = sx(lo32(a0) + 1u);
                if (taken)
                {
                    EE_NATIVE_BRANCH_LEAN(17u, c17, TOA_A(0x3357D8u));
                    goto l7d8;
                }
            }
        l810:
            t1 = a1 < a2 ? 1u : 0u;
            if (t1 != 0u)
            {
                EE_NATIVE_BRANCH_LEAN(25u, c25, TOA_A(0x335788u));
                goto l788;
            }
            goto l850;
        l828: // literal
            t2 = ram.ld8(lo32(a1));
            t1 = sx(a3w + lo32(v1));
            v1 = sx(lo32(v1) + 1u);
            v1 &= 0xFFFu;
            ram.st8(lo32(t1), uint8_t(t2));
            a1 = sx(lo32(a1) + 1u);
            ram.st8(lo32(a0), uint8_t(t2));
            bpc = TOA_A(0x335844u); // beq zero, zero; delay: addiu a0, a0, 1
            a0 = sx(lo32(a0) + 1u);
            EE_NATIVE_BRANCH_LEAN(25u, c25, TOA_A(0x335810u));
            goto l810;
        l850:
        {
            const Q q3 = ram.ld128(lo32(sp) + 48u), q2 = ram.ld128(lo32(sp) + 32u), q1 = ram.ld128(lo32(sp) + 16u),
                    q0 = ram.ld128(lo32(sp) + 0u);
            s3 = q3.lo, s2 = q2.lo, s1 = q1.lo, s0 = q0.lo;
            bpc = TOA_A(0x335860u); // jr ra; delay: addiu sp, sp, 64
            sp = sx(lo32(sp) + 64u);
            store();
            setHi(ctx, 19, q3.hi), setHi(ctx, 18, q2.hi), setHi(ctx, 17, q1.hi), setHi(ctx, 16, q0.hi);
            ctx->pc = lo32(getLo(ctx, 31));
            return Exit::Returned;
        }
        }
    };

    // sub_00281D28: memcpy(a0, a1, a2), returns a0. Quadwords while 32 or more bytes are left and both pointers are
    // 16-aligned, then doublewords, then bytes.
    struct Memcpy
    {
        static constexpr uint32_t kEntry = TOA_A(0x281D28u);
        static constexpr const char *kName = "memcpy sub_00281D28";
        static constexpr PS2Runtime::RecompiledFunction kRecompiled = &sub_00281D28_0x281d28;

        static bool admit(const R5900Context *ctx)
        {
            const uint64_t count = getLo(ctx, 6);
            return saneCount(count) && plainCount(getLo(ctx, 4), count) && plainCount(getLo(ctx, 5), count);
        }
        static bool resumes(uint32_t) { return false; } // (an unwind inside it is rare: resumed by the recompiled code)

        template <class Ram, bool kCopy>
        static Exit run(Ram &ram, R5900Context *ctx, PS2Runtime *runtime, uint64_t &deferred)
        {
            (void)runtime;
            uint64_t v0, v0h, v1, v1h, a0, a1, a2, a3, t0;
            uint32_t bpc;
            const auto load = [&]
            {
                v0 = getLo(ctx, 2), v0h = getHi(ctx, 2), v1 = getLo(ctx, 3), v1h = getHi(ctx, 3);
                a0 = getLo(ctx, 4), a1 = getLo(ctx, 5), a2 = getLo(ctx, 6), a3 = getLo(ctx, 7), t0 = getLo(ctx, 8);
                bpc = ctx->branch_pc;
            };
            const auto store = [&]
            {
                setLo(ctx, 2, v0), setHi(ctx, 2, v0h), setLo(ctx, 3, v1), setHi(ctx, 3, v1h);
                setLo(ctx, 4, a0), setLo(ctx, 5, a1), setLo(ctx, 6, a2), setLo(ctx, 7, a3), setLo(ctx, 8, t0);
                ctx->branch_pc = bpc;
                ctx->in_delay_slot = false;
            };
            load();
            const uint32_t c16 = charge(16u), c10 = charge(10u);

            t0 = a0;
            v0 = a2 < 32u ? 1u : 0u;
            {
                const bool taken = v0 != 0u; // bne v0, zero; delay: daddu v1, t0, zero
                bpc = TOA_A(0x281D30u);
                v1 = t0;
                if (taken)
                    goto lda4;
            }
            v0 = (a1 | t0) & 0xFu;
            if (v0 != 0u) // bnel v0, zero; delay (when taken): addiu a2, a2, -1
            {
                bpc = TOA_A(0x281D40u);
                a2 = sx(lo32(a2) - 1u);
                goto lda8;
            }
            a3 = t0;
        ld4c: // 32 bytes as two quadwords
        {
            const Q q = ram.ld128(lo32(a1));
            v1 = q.lo, v1h = q.hi;
        }
            a2 = sx(lo32(a2) - 32u);
            a1 = sx(lo32(a1) + 16u);
            a0 = a2 < 32u ? 1u : 0u;
            ram.st128(lo32(a3), Q{v1, v1h});
            a3 = sx(lo32(a3) + 16u);
            {
                const Q q = ram.ld128(lo32(a1));
                v0 = q.lo, v0h = q.hi;
            }
            a1 = sx(lo32(a1) + 16u);
            ram.st128(lo32(a3), Q{v0, v0h});
            {
                const bool taken = a0 == 0u; // beq a0, zero; delay: addiu a3, a3, 16
                bpc = TOA_A(0x281D70u);
                a3 = sx(lo32(a3) + 16u);
                if (taken)
                {
                    EE_NATIVE_BRANCH(16u, c16, TOA_A(0x281D4Cu));
                    goto ld4c;
                }
            }
            v0 = a2 < 8u ? 1u : 0u;
            {
                const bool taken = v0 != 0u; // bne v0, zero; delay: daddu v1, a3, zero
                bpc = TOA_A(0x281D7Cu);
                v1 = a3;
                if (taken)
                    goto lda4;
            }
        ld84: // a doubleword
            v1 = ram.ld64(lo32(a1));
            a2 = sx(lo32(a2) - 8u);
            a1 = sx(lo32(a1) + 8u);
            v0 = a2 < 8u ? 1u : 0u;
            ram.st64(lo32(a3), v1);
            {
                const bool taken = v0 == 0u; // beq v0, zero; delay: addiu a3, a3, 8
                bpc = TOA_A(0x281D98u);
                a3 = sx(lo32(a3) + 8u);
                if (taken)
                {
                    EE_NATIVE_BRANCH(10u, c10, TOA_A(0x281D84u));
                    goto ld84;
                }
            }
            v1 = a3;
        lda4:
            a2 = sx(lo32(a2) - 1u);
        lda8:
            v0 = sx(0xFFFFFFFFu);
            {
                const bool taken = a2 == v0; // beq a2, v0; delay: daddu a0, v0, zero
                bpc = TOA_A(0x281DACu);
                a0 = v0;
                if (taken)
                    goto ldd0;
            }
        ldb4: // a byte
            v0 = ram.ld8(lo32(a1));
            a2 = sx(lo32(a2) - 1u);
            a1 = sx(lo32(a1) + 1u);
            ram.st8(lo32(v1), uint8_t(v0));
            v1 = sx(lo32(v1) + 1u);
            if (a2 != a0)
            {
                EE_NATIVE_BRANCH(10u, c10, TOA_A(0x281DB4u));
                goto ldb4;
            }
        ldd0:
            bpc = TOA_A(0x281DD0u); // jr ra; delay: daddu v0, t0, zero
            v0 = t0;
            store();
            ctx->pc = lo32(getLo(ctx, 31));
            return Exit::Returned;
        }
    };

    // sub_00281EE0: memset(a0, a1, a2), returns a0. From a 16-aligned a0 with 8 or more bytes: the byte copied over a
    // quadword (pcpyh, pcpyld), quadwords while 32 or more are left, then doublewords; then bytes.
    struct Memset
    {
        static constexpr uint32_t kEntry = TOA_A(0x281EE0u);
        static constexpr const char *kName = "memset sub_00281EE0";
        static constexpr PS2Runtime::RecompiledFunction kRecompiled = &sub_00281EE0_0x281ee0;

        static bool admit(const R5900Context *ctx)
        {
            const uint64_t count = getLo(ctx, 6);
            return saneCount(count) && plainCount(getLo(ctx, 4), count);
        }
        static bool resumes(uint32_t) { return false; }

        template <class Ram, bool kCopy>
        static Exit run(Ram &ram, R5900Context *ctx, PS2Runtime *runtime, uint64_t &deferred)
        {
            (void)runtime;
            uint64_t v0, v1, v1h, a2, a3, t0, t0h, t1, t2;
            uint32_t bpc;
            const uint64_t a0 = getLo(ctx, 4), a1 = getLo(ctx, 5);
            const auto load = [&]
            {
                v0 = getLo(ctx, 2), v1 = getLo(ctx, 3), v1h = getHi(ctx, 3), a2 = getLo(ctx, 6), a3 = getLo(ctx, 7);
                t0 = getLo(ctx, 8), t0h = getHi(ctx, 8), t1 = getLo(ctx, 9), t2 = getLo(ctx, 10);
                bpc = ctx->branch_pc;
            };
            const auto store = [&]
            {
                setLo(ctx, 2, v0), setLo(ctx, 3, v1), setHi(ctx, 3, v1h), setLo(ctx, 6, a2), setLo(ctx, 7, a3);
                setLo(ctx, 8, t0), setHi(ctx, 8, t0h), setLo(ctx, 9, t1), setLo(ctx, 10, t2);
                ctx->branch_pc = bpc;
                ctx->in_delay_slot = false;
            };
            load();
            const uint32_t c10 = charge(10u), c9 = charge(9u);

            v0 = a2 < 8u ? 1u : 0u;
            {
                const bool taken = v0 != 0u; // bne v0, zero; delay: daddu v1, a0, zero
                bpc = TOA_A(0x281EE4u);
                v1 = a0;
                if (taken)
                    goto lf60;
            }
            v0 = a0 & 0xFu;
            {
                const bool taken = v0 != 0u; // bne v0, zero; delay: daddu a3, a0, zero
                bpc = TOA_A(0x281EF0u);
                a3 = a0;
                if (taken)
                    goto lf60;
            }
            t1 = a1 & 0xFFu;
            t2 = a2 < 32u ? 1u : 0u;
            t0 = t1;
            v1 = t0 << 8;
            t0 = v1 | t1;
            v1 = (t0 & 0xFFFFu) * 0x0001000100010001ull; // pcpyh v1, t0
            v1h = (t0h & 0xFFFFu) * 0x0001000100010001ull;
            {
                const bool taken = t2 != 0u; // bne t2, zero; delay: sltiu v0, a2, 8
                bpc = TOA_A(0x281F10u);
                v0 = a2 < 8u ? 1u : 0u;
                if (taken)
                    goto lf4c;
            }
            t0 = v1, t0h = v1; // pcpyld t0, v1, v1
        lf1c: // 32 bytes as two quadwords
            ram.st128(lo32(a3), Q{t0, t0h});
            a2 = sx(lo32(a2) - 32u);
            a3 = sx(lo32(a3) + 16u);
            v0 = a2 < 32u ? 1u : 0u;
            ram.st128(lo32(a3), Q{t0, t0h});
            {
                const bool taken = v0 == 0u; // beq v0, zero; delay: addiu a3, a3, 16
                bpc = TOA_A(0x281F30u);
                a3 = sx(lo32(a3) + 16u);
                if (taken)
                {
                    EE_NATIVE_BRANCH(10u, c10, TOA_A(0x281F1Cu));
                    goto lf1c;
                }
            }
            bpc = TOA_A(0x281F38u); // beq zero, zero; delay: sltiu v0, a2, 8
            v0 = a2 < 8u ? 1u : 0u;
            goto lf4c;
        lf40: // a doubleword (stored in the branch's delay slot below)
            a2 = sx(lo32(a2) - 8u);
            a3 = sx(lo32(a3) + 8u);
            v0 = a2 < 8u ? 1u : 0u;
        lf4c:
            if (v0 == 0u) // beql v0, zero; delay (when taken): sd v1, 0(a3)
            {
                bpc = TOA_A(0x281F54u);
                ram.st64(lo32(a3), v1);
                EE_NATIVE_BRANCH(9u, c9, TOA_A(0x281F40u));
                goto lf40;
            }
            v1 = a3;
        lf60:
            v0 = sx(0xFFFF0000u) | 0xFFFFu;
            a2 = sx(lo32(a2) - 1u);
            if (a2 == v0)
                goto lf98;
        lf7c: // a byte
            ram.st8(lo32(v1), uint8_t(a1));
            a2 = sx(lo32(a2) - 1u);
            v1 = sx(lo32(v1) + 1u);
            if (a2 != v0)
            {
                EE_NATIVE_BRANCH(9u, c9, TOA_A(0x281F7Cu));
                goto lf7c;
            }
        lf98:
            bpc = TOA_A(0x281F98u); // jr ra; delay: daddu v0, a0, zero
            v0 = a0;
            store();
            ctx->pc = lo32(getLo(ctx, 31));
            return Exit::Returned;
        }
    };

    // The FPU as the generated code computes it (ps2_runtime_macros.h FPU_*: operand alignment, clamping instead of
    // inf/NaN, the C.cond compare keys, the divide's fcr31 flags), on host floats.
    inline float fbits(uint32_t b)
    {
        float f;
        std::memcpy(&f, &b, 4);
        return f;
    }
    inline uint32_t fword(float f)
    {
        uint32_t b;
        std::memcpy(&b, &f, 4);
        return b;
    }
    inline float fadd(float a, float b) { return ps2FpuAdd(a, b); }
    inline float fsub(float a, float b) { return ps2FpuSub(a, b); }
    inline float fmul(float a, float b) { return ps2FpuClamp(a * b); }
    inline uint32_t fcond(uint32_t fcr31, bool c) { return c ? (fcr31 | 0x800000u) : (fcr31 & ~0x800000u); }
    inline bool feq(float a, float b) { return ps2FpuCompareKey(a) == ps2FpuCompareKey(b); }
    inline bool flt(float a, float b) { return ps2FpuCompareKey(a) < ps2FpuCompareKey(b); }
    inline bool fle(float a, float b) { return ps2FpuCompareKey(a) <= ps2FpuCompareKey(b); }

    // dispatchGuestBranch's charge for a guest call (DirectCall), on the copy (which does not call the scheduler).
    // The callee's return is a plain pc = ra in the generated code: no charge.
    inline void copyDispatchCharge(uint64_t &deferred)
    {
        const uint64_t next = deferred + EeScheduler::kGuestDispatchCycles;
        if (!(g_dispatchFastPath && next < g_ps2xEeDeferBudget.load(std::memory_order_relaxed)))
            ++g_copySlowEdges;
        deferred = next;
    }

    // sub_00292150: where the segment [a1, a2] (3 floats each) crosses the plane through a3 with normal t0. Returns
    // 0 (parallel), 2 (outside [0, 1]) or 1 and writes the point to a0. A leaf without loops or calls: no cycle
    // charge.
    struct Coll292150
    {
        static constexpr uint32_t kEntry = TOA_A(0x292150u);
        static constexpr const char *kName = "collision sub_00292150";
        static constexpr PS2Runtime::RecompiledFunction kRecompiled = &sub_00292150_0x292150;

        static bool admit(const R5900Context *ctx)
        {
            return plain(getLo(ctx, 4), 0u, 12u) && plain(getLo(ctx, 5), 0u, 12u) && plain(getLo(ctx, 6), 0u, 12u) &&
                   plain(getLo(ctx, 7), 0u, 12u) && plain(getLo(ctx, 8), 0u, 12u);
        }
        static bool resumes(uint32_t) { return false; }

        template <class Ram, bool kCopy>
        static Exit run(Ram &ram, R5900Context *ctx, PS2Runtime *runtime, uint64_t &deferred)
        {
            (void)runtime, (void)deferred;
            const uint32_t a0 = lo32(getLo(ctx, 4)), a1 = lo32(getLo(ctx, 5)), a2 = lo32(getLo(ctx, 6));
            const uint32_t a3 = lo32(getLo(ctx, 7)), t0 = lo32(getLo(ctx, 8));
            const auto ld = [&](uint32_t a) { return fbits(ram.ld32(a)); };
            uint32_t fcr31 = ctx->fcr31, bpc;
            uint64_t v0;
            float f0, f1, f2, f3, f4, f5, f6, f7, f8, f9, f10, f11, f12, f13, acc;
            f11 = ld(a1 + 4u), f2 = ld(a3 + 4u), f13 = ld(a1), f0 = ld(a2), f9 = ld(a1 + 8u), f1 = ld(a3 + 8u);
            f5 = ld(a2 + 4u);
            f10 = fsub(f11, f2);
            f7 = fsub(f0, f13);
            f3 = ld(a3);
            f8 = fsub(f9, f1);
            f2 = ld(a2 + 8u);
            f6 = fsub(f5, f11);
            f0 = ld(t0 + 4u);
            f12 = fsub(f13, f3);
            f4 = ld(t0);
            acc = fmul(f6, f0);
            f1 = ld(t0 + 8u);
            f5 = fsub(f2, f9);
            acc = fadd(acc, fmul(f7, f4));
            f3 = fbits(0u);
            f2 = fadd(acc, fmul(f5, f1));
            fcr31 = fcond(fcr31, feq(f3, f2));
            bpc = TOA_A(0x2921ACu); // bc1t; delay: daddu v0, zero, zero
            v0 = 0u;
            if (fcr31 & 0x800000u)
                goto ret; // b (nop delay) to the jr
            f0 = fmul(f10, f0);
            v0 = sx(0x33D60000u) | 0xBF95u;
            acc = fadd(f3, f0);
            f0 = fadd(acc, fmul(f12, f4));
            acc = fadd(f3, f0);
            f1 = fadd(acc, fmul(f8, f1));
            f0 = -f2;
            f1 = ps2FpuDivide(fcr31, f1, f0);
            f0 = fbits(lo32(v0));
            f1 = fadd(f1, f0);
            f0 = fmul(f7, f1);
            f0 = fadd(f13, f0);
            ram.st32(a0, fword(f0));
            f0 = fmul(f6, f1);
            f0 = fadd(f11, f0);
            ram.st32(a0 + 4u, fword(f0));
            f0 = fmul(f5, f1);
            f0 = fadd(f9, f0);
            fcr31 = fcond(fcr31, flt(f1, f3));
            bpc = TOA_A(0x292208u); // bc1t; delay: swc1 f0, 8(a0)
            ram.st32(a0 + 8u, fword(f0));
            if (fcr31 & 0x800000u)
            {
                v0 = 2u;
                goto ret;
            }
            v0 = sx(0x3F800000u);
            f0 = fbits(0x3F800000u);
            fcr31 = fcond(fcr31, fle(f1, f0));
            bpc = TOA_A(0x292220u); // bc1f; delay: addiu v0, zero, 2
            v0 = 2u;
            if (!(fcr31 & 0x800000u))
                goto ret;
            bpc = TOA_A(0x292228u); // b; delay: addiu v0, zero, 1
            v0 = 1u;
        ret:
            {
                const float f[14] = {f0, f1, f2, f3, f4, f5, f6, f7, f8, f9, f10, f11, f12, f13};
                std::memcpy(ctx->f, f, sizeof f);
            }
            ctx->f_acc = acc;
            ctx->fcr31 = fcr31;
            setLo(ctx, 2, v0);
            ctx->branch_pc = bpc;
            ctx->in_delay_slot = false;
            ctx->pc = lo32(getLo(ctx, 31)); // jr $ra (without PS2X_STRICT_RETURN_DIAGNOSTICS: no dispatch)
            return Exit::Returned;
        }
    };

    // sub_00291F80: segment [a1, a2] against triangle (a3, t0, t1) with normal t2; the point to a0. Calls
    // sub_00292150 (through dispatchGuestBranch, as the generated code; on the copy: Coll292150 inline), then 1 if
    // the point is on the inner side of all three edges. Saves s0-s4 (sq) and ra in a 0xC0 frame, which holds the
    // edge vectors.
    struct Coll291F80
    {
        static constexpr uint32_t kEntry = TOA_A(0x291F80u);
        static constexpr const char *kName = "collision sub_00291F80";
        static constexpr PS2Runtime::RecompiledFunction kRecompiled = &sub_00291F80_0x291f80;

        static bool admit(const R5900Context *ctx)
        {
            const uint32_t sp = lo32(getLo(ctx, 29));
            if ((sp & 0xFu) != 0u || sp < 0xC0u || !plain(sp - 0xC0u, 0u, 0xC0u))
                return false;
            for (const int r : {4, 5, 6, 7, 8, 9, 10})
                if (!plain(getLo(ctx, r), 0u, 12u))
                    return false;
            return true;
        }
        static bool resumes(uint32_t) { return false; }

        template <class Ram, bool kCopy>
        static Exit run(Ram &ram, R5900Context *ctx, PS2Runtime *runtime, uint64_t &deferred)
        {
            uint64_t v0, v1, a0, a1, a2, t0, sp, ra, sLo[5], sHi[5];
            float f[13], acc;
            uint32_t fcr31, bpc;
            const auto load = [&]
            {
                v0 = getLo(ctx, 2), v1 = getLo(ctx, 3), a0 = getLo(ctx, 4), a1 = getLo(ctx, 5), a2 = getLo(ctx, 6);
                t0 = getLo(ctx, 8), sp = getLo(ctx, 29), ra = getLo(ctx, 31);
                for (int i = 0; i < 5; ++i)
                    sLo[i] = getLo(ctx, 16 + i), sHi[i] = getHi(ctx, 16 + i);
                std::memcpy(f, ctx->f, sizeof f);
                acc = ctx->f_acc, fcr31 = ctx->fcr31, bpc = ctx->branch_pc;
            };
            const auto store = [&]
            {
                setLo(ctx, 2, v0), setLo(ctx, 3, v1), setLo(ctx, 4, a0), setLo(ctx, 5, a1), setLo(ctx, 6, a2);
                setLo(ctx, 8, t0), setLo(ctx, 29, sp), setLo(ctx, 31, ra);
                for (int i = 0; i < 5; ++i)
                    setLo(ctx, 16 + i, sLo[i]), setHi(ctx, 16 + i, sHi[i]);
                std::memcpy(ctx->f, f, sizeof f);
                ctx->f_acc = acc, ctx->fcr31 = fcr31, ctx->branch_pc = bpc;
                ctx->in_delay_slot = false;
            };
            load();
            const uint32_t c60 = charge(60u);
            const auto ld = [&](uint64_t reg, uint32_t off) { return fbits(ram.ld32(lo32(reg) + off)); };
            const auto st = [&](uint32_t off, float v) { ram.st32(lo32(sp) + off, fword(v)); };

            sp = sx(lo32(sp) - 0xC0u);
            ram.st64(lo32(sp) + 0x50u, ra);
            for (int i = 4; i >= 0; --i) // sq s4 .. s0 at 0x40 .. 0 (each before its daddu below)
                ram.st128(lo32(sp) + 0x10u * uint32_t(i), Q{sLo[i], sHi[i]});
            sLo[4] = a0, sLo[3] = getLo(ctx, 7), sLo[2] = getLo(ctx, 8), sLo[1] = getLo(ctx, 9), sLo[0] = getLo(ctx, 10);
            ra = sx(TOA_A(0x291FB8u)); // jal sub_00292150; delay: daddu t0, s0, zero
            bpc = TOA_A(0x291FB0u);
            t0 = sLo[0];
            store();
            if constexpr (kCopy)
            {
                copyDispatchCharge(deferred);
                ctx->pc = Coll292150::kEntry;
                if (Coll292150::run<Ram, true>(ram, ctx, runtime, deferred) != Exit::Returned || ctx->pc != TOA_A(0x291FB8u))
                    return Exit::Stopped;
            }
            else
            {
                ctx->pc = Coll292150::kEntry;
                g_ps2xEeDeferred = deferred;
                const bool ok = runtime->dispatchGuestBranch(ram.ram, ctx, Coll292150::kEntry, TOA_A(0x291FB0u), TOA_A(0x291FB8u),
                                                             PS2Runtime::GuestBranchKind::DirectCall, "JAL");
                deferred = g_ps2xEeDeferred;
                if (!ok)
                    return Exit::Unwound; // the context is the callee's, as the generated code leaves it
            }
            load();

            v0 &= 0xFFu;
            v1 = 1u;
            if (v0 != v1) // bne (nop delay)
            {
                v0 = 0u;
                goto epilogue;
            }
            {
                float &f0 = f[0], &f1 = f[1], &f2 = f[2], &f3 = f[3], &f4 = f[4], &f5 = f[5], &f6 = f[6];
                float &f7 = f[7], &f8 = f[8], &f9 = f[9], &f10 = f[10], &f11 = f[11], &f12 = f[12];
                f12 = ld(sLo[4], 0u);
                a2 = 0u;
                f11 = ld(sLo[3], 0u);
                a1 = sx(lo32(sp) + 0x90u);
                f10 = ld(sLo[4], 4u);
                a0 = sx(lo32(sp) + 0x60u);
                f9 = ld(sLo[3], 4u), f8 = ld(sLo[4], 8u), f7 = ld(sLo[3], 8u), f1 = ld(sLo[2], 0u);
                f0 = fsub(f12, f11), st(0x90u, f0);
                f0 = fsub(f10, f9), st(0x94u, f0);
                f0 = fsub(f8, f7), st(0x98u, f0);
                f0 = fsub(f12, f1), st(0x9Cu, f0);
                f0 = fsub(f1, f11);
                f4 = ld(sLo[1], 0u);
                st(0x60u, f0);
                f6 = ld(sLo[2], 4u), f3 = ld(sLo[1], 4u), f5 = ld(sLo[2], 8u), f2 = ld(sLo[1], 8u);
                f0 = fsub(f12, f4), st(0xA8u, f0);
                f0 = fsub(f11, f4), st(0x78u, f0);
                f0 = fsub(f10, f6), st(0xA0u, f0);
                f0 = fsub(f10, f3), st(0xACu, f0);
                f0 = fsub(f8, f5), st(0xA4u, f0);
                f0 = fsub(f8, f2), st(0xB0u, f0);
                f0 = fsub(f6, f9), st(0x64u, f0);
                f0 = fsub(f9, f3);
                f1 = fsub(f4, f1);
                st(0x6Cu, f1), st(0x7Cu, f0);
                f1 = fsub(f3, f6);
                f0 = fsub(f5, f7);
                st(0x70u, f1), st(0x68u, f0);
                f1 = fsub(f2, f5);
                f0 = fsub(f7, f2);
                f10 = ld(sLo[0], 4u), f9 = ld(sLo[0], 0u), f8 = ld(sLo[0], 8u);
                f2 = fbits(0u);
                st(0x74u, f1), st(0x80u, f0);
            l20a4: // one edge: (edge x (point - vertex)) . normal
                f6 = ld(a0, 0u), f1 = ld(a1, 4u), f5 = ld(a1, 0u), f0 = ld(a0, 4u), f7 = ld(a1, 8u), f4 = ld(a0, 8u);
                acc = fmul(f6, f1);
                f3 = fsub(acc, fmul(f0, f5));
                acc = fmul(f0, f7);
                f1 = fsub(acc, fmul(f4, f1));
                acc = fmul(f4, f5);
                f0 = fsub(acc, fmul(f6, f7));
                acc = fmul(f0, f10);
                acc = fadd(acc, fmul(f1, f9));
                f0 = fadd(acc, fmul(f3, f8));
                fcr31 = fcond(fcr31, flt(f0, f2));
                bpc = TOA_A(0x2920E4u); // bc1t; delay: daddu v0, v1, zero
                v0 = v1;
                if (!(fcr31 & 0x800000u))
                    v0 = 0u;
                v0 ^= 1u;
                if (v0 == 0u) // bnez (nop delay); else b, delay: daddu v0, zero, zero
                {
                    bpc = TOA_A(0x2920FCu);
                    v0 = 0u;
                    goto epilogue;
                }
                a2 = sx(lo32(a2) + 1u);
                a1 = sx(lo32(a1) + 12u);
                v0 = static_cast<int64_t>(a2) < 3 ? 1u : 0u;
                bpc = TOA_A(0x292110u); // bnez; delay: addiu a0, a0, 12
                a0 = sx(lo32(a0) + 12u);
                if (v0 != 0u)
                {
                    EE_NATIVE_BRANCH(60u, c60, TOA_A(0x2920A4u));
                    goto l20a4;
                }
                bpc = TOA_A(0x292118u); // b; delay: addiu v0, zero, 1
                v0 = 1u;
            }
        epilogue:
            ra = ram.ld64(lo32(sp) + 0x50u);
            for (int i = 4; i >= 0; --i)
            {
                const Q q = ram.ld128(lo32(sp) + 0x10u * uint32_t(i));
                sLo[i] = q.lo, sHi[i] = q.hi;
            }
            bpc = TOA_A(0x29213Cu); // jr ra; delay: addiu sp, sp, 0xC0
            sp = sx(lo32(sp) + 0xC0u);
            store();
            ctx->pc = lo32(ra);
            return Exit::Returned;
        }
    };

    // sub_0022CC40: the ray [a2, a3] against the triangles of the map cells a0 holds: the nearest hit to t0 goes to a1,
    // its list entry is returned (0: none). For every list entry the game calls sub_00291F10 (does the triangle face the
    // ray?, then sub_00291F80), and for a hit sub_0018F830 (its distance). Over open ground every
    // triangle faces the ray and nearly none is hit, so where a test ends is found here in plain floats, with a margin
    // far above the EE's rounding; the test itself runs only where that is not certain, and for hits. What the tests
    // passed over would have left behind is made up where somebody can see it: <seen>. Cycles are charged for every call
    // and backward branch as the generated code does.
    // Object: +0 base, +4 parts of 24 bytes (u8 kind: 1 = solid by t2, 2 = none; +8 vertices, +0xC normals, +0x10
    // triangles, from the base), u8 +0x14 cells, +0x18 their lists (u16 count; from +0x40 u16 part, u16 triangle).
    // Triangle: u16 vertices[3], u16 normal, u16 flags (skipped if any of t1's), u8[2].
    struct Coll22CC40
    {
        static constexpr uint32_t kEntry = TOA_A(0x22CC40u);
        static constexpr const char *kName = "map ray sub_0022CC40";
        static constexpr PS2Runtime::RecompiledFunction kRecompiled = &sub_0022CC40_0x22cc40;

        // Where it goes on after the scheduler took the thread away inside it: one ray through a town meets thousands of
        // triangles, and about every second one is interrupted.
        enum At
        {
            Cell,     // 0x22CCB8: a cell
            List,     // back from the prefetch
            Triangle, // 0x22CCE0: a triangle
            Tested,   // back from sub_00291F10
            Measured, // back from sub_0018F830
        };
        static constexpr uint32_t kResumes[] = {TOA_A(0x22CCB8u), TOA_A(0x22CCC8u), TOA_A(0x22CCE0u), TOA_A(0x22CDC4u), TOA_A(0x22CE14u)}; // as At

        static bool admit(const R5900Context *ctx)
        {
            const uint32_t sp = lo32(getLo(ctx, 29));
            if (ctx->pc != kEntry)
            {
                if ((sp & 0xFu) != 0u || sp < 0x110u || !plain(sp - 0x110u, 0u, 0x200u) || !plain(getLo(ctx, 22), 0u, 0x18u + 4u * 256u))
                    return false;
                for (const int r : {20, 21, 23, 30})
                    if (!plain(getLo(ctx, r), 0u, 12u))
                        return false;
                return getLo(ctx, 19) < 256u;
            }
            if ((sp & 0xFu) != 0u || sp < 0x200u || !plain(sp - 0x200u, 0u, 0x200u) || !plain(getLo(ctx, 4), 0u, 0x18u + 4u * 256u))
                return false;
            for (const int r : {5, 6, 7, 8})
                if (!plain(getLo(ctx, r), 0u, 12u))
                    return false;
            return true;
        }
        static bool resumes(uint32_t pc) { return std::find(std::begin(kResumes), std::end(kResumes), pc) != std::end(kResumes); }

        template <class Ram, bool kCopy>
        static Exit run(Ram &ram, R5900Context *ctx, PS2Runtime *runtime, uint64_t &deferred)
        {
            const bool fresh = ctx->pc == kEntry;
            At at = fresh ? Cell : At(std::find(std::begin(kResumes), std::end(kResumes), ctx->pc) - std::begin(kResumes));
            const uint32_t sp = lo32(getLo(ctx, 29)) - (fresh ? 0xF0u : 0u);
            const uint32_t object = lo32(getLo(ctx, fresh ? 4 : 22)), out = lo32(getLo(ctx, fresh ? 5 : 21));
            const uint64_t from = getLo(ctx, fresh ? 6 : 23), to = getLo(ctx, fresh ? 7 : 30), origin = getLo(ctx, fresh ? 8 : 20);
            const uint64_t v0Hi = fresh ? getHi(ctx, 2) : ram.ld64(sp + 0xB8u);
            const uint32_t solid = fresh ? lo32(getLo(ctx, 10)) : ram.ld32(sp + 0xCCu);
            const uint32_t skip = fresh ? lo32(getLo(ctx, 9)) & 0xFFFFu : ram.ld32(sp + 0xB0u);
            const uint32_t c22 = charge(22u), c60 = charge(60u), c19 = charge(19u), c2 = charge(2u);
            const auto zero = [](float v) { return v == 0.f; };
            const auto ld = [&](uint32_t a) { return fbits(ram.ld32(a)); };
            const auto set = [&](int r, uint64_t v) { setLo(ctx, r, v); };
            const auto setA = [&](int r, uint32_t v) { setLo(ctx, r, sx(v)); }; // the result of a 32-bit operation

            // the ray, y2 and the direction
            float y2, dx, dy, dz;
            const auto aim = [&]
            {
                const uint32_t a = lo32(from), b = lo32(to);
                y2 = ld(b + 4u);
                dz = fsub(ld(b + 8u), ld(a + 8u)), dx = fsub(ld(b), ld(a)), dy = fsub(y2, ld(a + 4u));
            };
            aim();

            // The triangles passed over since the last <seen>, by where their test ends. Two that end at the same place
            // write the same registers and the same stack, so only the last one of each kind is kept; <seen> runs those
            // in their order.
            enum End : uint32_t
            {
                None,     // a part that is none
                Flagged,  // a flag of t1's
                FacesOff, // sub_00291F10: faces away
                Parallel, // sub_00292150: 0
                Beside,   // sub_00292150: 2, the plane is not within the ray
                Edge1,    // outside of an edge
                Edge2,
                Edge3,
                kEnds,
                Unsure = kEnds, // or a hit: the test itself decides
            };
            struct Passed
            {
                uint64_t corners, index;
                uint32_t vertices, normals, entry;
                uint32_t triangles, triangle, flags; // Flagged; None: its table, part and kind
                uint32_t order;
            } passed[kEnds];
            uint32_t passedOrder = 0u, passedEnds = 0u; // a bit for each End
            uint32_t entry = fresh ? 0u : lo32(getLo(ctx, 17)); // s1
            uint64_t index = getLo(ctx, 18); // s2: the caller's until the first list

            const auto callRegisters = [&](uint64_t corners, uint32_t vertices, uint32_t normals) // at the jal to sub_00291F10
            {
                const uint32_t i0 = uint32_t(corners) & 0xFFFFu, i1 = uint32_t(corners) >> 16;
                const uint32_t i2 = uint32_t(corners >> 32) & 0xFFFFu, i3 = uint32_t(corners >> 48);
                setA(2, normals), setA(3, 12u * i3);
                setA(4, sp + 0xD0u), setHi(ctx, 4, v0Hi);
                set(5, from), set(6, to);
                setA(7, vertices + 12u * i0), setA(8, vertices + 12u * i1), setA(9, vertices + 12u * i2);
                setA(10, normals + 12u * i3), setA(11, 3u * i2);
                set(31, TOA_A(0x22CDC4u));
            };
            const auto facing = [&](uint32_t normal) // sub_00291F10's sum and the registers after its compare: does it face the ray?
            {
                const float nx = ld(normal), nz = ld(normal + 8u);
                const float acc = fadd(fmul(dy, ld(normal + 4u)), fmul(dx, nx)), dot = fadd(acc, fmul(dz, nz));
                const float f[8] = {dot, fbits(0u), dy, y2, nx, dx, nz, dz};
                std::memcpy(ctx->f, f, sizeof f);
                ctx->f_acc = acc;
                const bool faces = fle(dot, fbits(0u));
                ctx->fcr31 = fcond(ctx->fcr31, faces);
                return faces;
            };
            // Where the test of a triangle ends, or Unsure. The EE's operations are off from the host's by a few units of
            // the last place each (1.2e-7); kOff allows sixteen for every operand's size. False for a NaN: every answer
            // but Unsure needs a comparison that holds.
            const auto endOf = [&](uint32_t vertices, uint64_t corners, uint32_t normal) -> End
            {
                constexpr float kOff = 2e-6f, kTiny = 1e-20f, kHuge = 1e15f;
                const float n[3] = {ld(normal), ld(normal + 4u), ld(normal + 8u)}, d[3] = {dx, dy, dz};
                const float a0 = d[0] * n[0], a1 = d[1] * n[1], a2 = d[2] * n[2];
                const float along = a0 + a1 + a2, alongSize = std::fabs(a0) + std::fabs(a1) + std::fabs(a2);
                if (!(alongSize < kHuge)) [[unlikely]]
                    return Unsure;
                if (along > alongSize * kOff * 4.f + kTiny)
                    return FacesOff;
                const uint32_t corner[3] = {vertices + 12u * (uint32_t(corners) & 0xFFFFu), vertices + 12u * (uint32_t(corners) >> 16),
                                            vertices + 12u * (uint32_t(corners >> 32) & 0xFFFFu)};
                if (!plain(corner[0], 0u, 12u) || !plain(corner[1], 0u, 12u) || !plain(corner[2], 0u, 12u)) [[unlikely]]
                    return Unsure;
                const uint32_t start = lo32(from);
                const float p[3] = {ld(start), ld(start + 4u), ld(start + 8u)};
                float v[3][3], most = 0.f; // the largest coordinate of all
                for (int i = 0; i < 3; ++i)
                {
                    most = std::max(most, std::fabs(p[i])), most = std::max(most, std::fabs(d[i]));
                    for (int c = 0; c < 3; ++c)
                        v[c][i] = ld(corner[c] + 4u * uint32_t(i)), most = std::max(most, std::fabs(v[c][i]));
                }
                const float nSize = std::fabs(n[0]) + std::fabs(n[1]) + std::fabs(n[2]);
                if (!(most < 1e7f) || !(nSize < 1e3f)) [[unlikely]]
                    return Unsure;
                if (zero(a0) && zero(a1) && zero(a2)) // every product is nothing, not only their sum
                    return (zero(d[0]) || zero(n[0])) && (zero(d[1]) || zero(n[1])) && (zero(d[2]) || zero(n[2])) ? Parallel : Unsure;
                const float toward = -along;
                if (!(toward > alongSize * 1e-3f + 1e-6f))
                    return Unsure;
                // the plane is <above> / toward of the way along the ray
                const float above = (p[0] - v[0][0]) * n[0] + (p[1] - v[0][1]) * n[1] + (p[2] - v[0][2]) * n[2];
                const float aboveOff = (2.f * most * nSize + alongSize) * kOff + kTiny;
                if (above < -aboveOff || above > toward + aboveOff)
                    return Beside;
                if (!(above > aboveOff && above < toward - aboveOff))
                    return Unsure;
                const float way = above / toward, wayOff = 2.f * aboveOff / toward + kOff;
                const float dSize = std::max(std::fabs(d[0]), std::max(std::fabs(d[1]), std::fabs(d[2])));
                const float point[3] = {p[0] + d[0] * way, p[1] + d[1] * way, p[2] + d[2] * way};
                const float pointOff = dSize * wayOff + 2.f * most * kOff;
                for (uint32_t c = 0; c < 3u; ++c)
                {
                    const float *here = v[c], *there = v[c == 2u ? 0u : c + 1u];
                    const float e[3] = {there[0] - here[0], there[1] - here[1], there[2] - here[2]};
                    const float w[3] = {point[0] - here[0], point[1] - here[1], point[2] - here[2]};
                    const float side = (e[0] * w[1] - e[1] * w[0]) * n[2] + (e[1] * w[2] - e[2] * w[1]) * n[0] + (e[2] * w[0] - e[0] * w[2]) * n[1];
                    const float eSize = std::max(std::fabs(e[0]), std::max(std::fabs(e[1]), std::fabs(e[2])));
                    const float wSize = std::max(std::fabs(w[0]), std::max(std::fabs(w[1]), std::fabs(w[2])));
                    const float eOff = 2.f * most * kOff, wOff = pointOff + 2.f * most * kOff;
                    const float sideOff = 2.f * nSize * (eSize * wOff + wSize * eOff + eOff * wOff + eSize * wSize * 4.f * kOff) + kTiny;
                    if (side < -sideOff)
                        return End(Edge1 + c);
                    if (!(side > sideOff))
                        return Unsure;
                }
                return Unsure; // a hit
            };
            const auto pass = [&](End end, const Passed &what)
            {
                passed[end] = what, passed[end].order = passedOrder++, passedEnds |= 1u << end;
            };
            const auto seen = [&]
            {
                while (passedEnds != 0u)
                {
                    uint32_t end = kEnds;
                    for (uint32_t i = 0; i < kEnds; ++i)
                        if ((passedEnds >> i & 1u) != 0u && (end == kEnds || passed[i].order < passed[end].order))
                            end = i;
                    passedEnds &= ~(1u << end);
                    const Passed &t = passed[end];
                    if (end == None)
                        set(3, t.flags), setA(4, t.triangle), setA(5, t.triangles);
                    else if (end == Flagged)
                    {
                        setA(3, t.vertices), set(4, t.flags & skip), setHi(ctx, 4, v0Hi);
                        set(5, t.flags), setA(6, t.triangles), setA(7, t.triangle);
                    }
                    else
                    {
                        setA(17, t.entry), set(18, t.index); // the test puts them on its stack
                        callRegisters(t.corners, t.vertices, t.normals);
                        ram.st64(sp - 0x10u, TOA_A(0x22CDC4u));
                        facing(t.normals + 12u * uint32_t(t.corners >> 48));
                        if (end != FacesOff)
                        {
                            setA(29, sp - 0x10u), set(31, TOA_A(0x291F70u));
                            ctx->pc = TOA_A(0x291F80u);
                            uint64_t charged = 0u; // it is already
                            const auto edges = g_copySlowEdges;
                            (void)Coll291F80::run<Ram, true>(ram, ctx, runtime, charged);
                            g_copySlowEdges = edges;
                            set(31, ram.ld64(sp - 0x10u)), setA(29, sp);
                        }
                    }
                }
                passedOrder = 0u;
                setA(17, entry), set(18, index);
            };
            // A guest call's charge, as dispatchGuestBranch: true if the scheduler wants the thread back.
            const auto call = [&](uint32_t target)
            {
                const uint64_t next = deferred + EeScheduler::kGuestDispatchCycles;
                if (g_dispatchFastPath && next < g_ps2xEeDeferBudget.load(std::memory_order_relaxed)) [[likely]]
                {
                    deferred = next;
                    return false;
                }
                if constexpr (kCopy)
                {
                    deferred = next, ++g_copySlowEdges;
                    return false;
                }
                seen();
                ctx->pc = target;
                g_ps2xEeDeferred = deferred;
                const bool due = runtime->eeScheduler().checkpointDue(EeScheduler::kGuestDispatchCycles);
                deferred = g_ps2xEeDeferred;
                aim();
                return due;
            };
            // A backward branch's, as eeCheckpointDue.
            const auto branch = [&](uint32_t n, uint32_t c, uint32_t head)
            {
                const uint64_t next = deferred + c;
                if (next < g_ps2xEeDeferBudget.load(std::memory_order_relaxed)) [[likely]]
                {
                    deferred = next;
                    return false;
                }
                if constexpr (kCopy)
                {
                    deferred = next, ++g_copySlowEdges;
                    return false;
                }
                seen();
                ctx->pc = head;
                g_ps2xEeDeferred = deferred;
                const bool due = runtime->eeCheckpointDue(n);
                deferred = g_ps2xEeDeferred;
                aim();
                return due;
            };

            ctx->in_delay_slot = false;
            uint32_t cells = 1u, cell = fresh ? 0u : lo32(getLo(ctx, 19));
            if (fresh) // the frame
            {
                ram.st64(sp + 0xA0u, getLo(ctx, 31));
                ram.st128(sp + 0x90u, Q{getLo(ctx, 30), getHi(ctx, 30)});
                for (int i = 7; i >= 0; --i)
                    ram.st128(sp + 0x10u + 0x10u * uint32_t(i), Q{getLo(ctx, 16 + i), getHi(ctx, 16 + i)});
                ram.st32(sp, fword(ctx->f[20]));
                ram.st32(sp + 0xCCu, solid);
                set(30, to), set(23, from), set(22, getLo(ctx, 4)), set(21, getLo(ctx, 5)), set(20, origin), set(19, 0u);
                setA(29, sp), setA(3, 0xBF800000u);
                ctx->f[20] = fbits(0xBF800000u);
                cells = ram.ld8(object + 0x14u);
                set(2, cells != 0u ? 1u : 0u);
                ram.st32(sp + 0xC8u, 0u);
                if (cells != 0u)
                {
                    ram.st128(sp + 0xB0u, Q{skip, v0Hi});
                    set(2, skip), set(16, getLo(ctx, 4));
                }
            }
            if (cells != 0u)
            {
                for (;;) // 0x22CCB8: a cell
                {
                    const uint32_t s0 = object + 4u * cell;
                    if (at == Cell)
                    {
                        const uint32_t list = ram.ld32(s0 + 0x18u);
                        if (!plain(list, 0u, 0x44u))
                        {
                            ctx->pc = TOA_A(0x22CCB8u);
                            return Exit::Stopped;
                        }
                        setA(2, list), entry = list + 0x40u;
                        setA(17, entry), setA(4, entry), set(31, TOA_A(0x22CCC8u));
                        ctx->branch_pc = TOA_A(0x22CCC0u);
                        if (call(TOA_A(0x2929C0u))) // a prefetch
                            return Exit::Unwound;
                    }
                    uint32_t count = 1u; // inside the list already
                    if (at <= List)
                    {
                        const uint32_t list = ram.ld32(s0 + 0x18u);
                        index = 0u;
                        count = plain(list, 0u, 2u) ? ram.ld16(list) : 0u;
                        set(2, count), set(1, count != 0u ? 1u : 0u), set(18, 0u);
                        at = Triangle;
                    }
                    while (count != 0u) // 0x22CCE0: a triangle
                    {
                        if (at > Triangle) [[unlikely]]
                        {
                            const bool measured = at == Measured;
                            at = Triangle;
                            if (measured)
                                keep(ram, ctx, sp, out, entry);
                            else if (getLo(ctx, 2) != 0u && hit(ram, ctx, sp, lo32(origin), out, entry, call))
                                return Exit::Unwound;
                            aim();
                            goto next;
                        }
                        {
                        const uint32_t base = ram.ld32(object), table = ram.ld32(object + 4u);
                        const bool entryPlain = plain(entry, 0u, 4u);
                        const uint32_t part = entryPlain ? table + 24u * ram.ld16(entry) : 0u;
                        const bool partPlain = entryPlain && plain(part, 0u, 24u);
                        const uint32_t type = partPlain ? ram.ld8(part) : 0u;
                        if (partPlain && (type == 2u || (type == 1u && solid == 0u)))
                            pass(None, {0u, 0u, 0u, 0u, 0u, table, part, type, 0u});
                        else
                        {
                            const uint32_t vertices = partPlain ? base + ram.ld32(part + 8u) : 0u, normals = partPlain ? base + ram.ld32(part + 0xCu) : 0u;
                            const uint32_t triangles = partPlain ? base + ram.ld32(part + 0x10u) : 0u;
                            const uint32_t triangle = partPlain ? triangles + 12u * ram.ld16(entry + 2u) : 0u;
                            const uint64_t corners = partPlain && plain(triangle, 0u, 12u) ? ram.ld64(triangle) : 0u;
                            const uint32_t normal = normals + 12u * uint32_t(corners >> 48);
                            if (!partPlain || !plain(triangle, 0u, 12u) || !plain(normal, 0u, 12u)) [[unlikely]]
                            {
                                seen();
                                ctx->pc = TOA_A(0x22CCE0u);
                                return Exit::Stopped;
                            }
                            const uint32_t bits = ram.ld16(triangle + 8u);
                            if ((bits & skip) != 0u)
                                pass(Flagged, {0u, 0u, vertices, 0u, 0u, triangles, triangle, bits, 0u});
                            else
                            {
                                const End end = endOf(vertices, corners, normal);
                                // its calls and the edges' loop, if the scheduler wants none of them
                                const uint64_t next = deferred + EeScheduler::kGuestDispatchCycles * (end == FacesOff ? 1u : 3u) +
                                                      (end > Edge1 ? uint64_t{c60} * (end - Edge1) : 0u);
                                if (end != Unsure && g_dispatchFastPath && next < g_ps2xEeDeferBudget.load(std::memory_order_relaxed)) [[likely]]
                                {
                                    deferred = next;
                                    pass(end, {corners, index, vertices, normals, entry, 0u, 0u, 0u, 0u});
                                    goto next;
                                }
                                if (call(TOA_A(0x291F10u))) [[unlikely]]
                                {
                                    callRegisters(corners, vertices, normals);
                                    ctx->branch_pc = TOA_A(0x22CDBCu);
                                    return Exit::Unwound;
                                }
                                ram.st64(sp - 0x10u, TOA_A(0x22CDC4u));
                                if (seen(), callRegisters(corners, vertices, normals), facing(normal))
                                {
                                    ctx->branch_pc = TOA_A(0x291F58u);
                                    setA(29, sp - 0x10u), set(31, TOA_A(0x291F70u));
                                    if (call(TOA_A(0x291F80u))) [[unlikely]]
                                        return Exit::Unwound;
                                    ctx->pc = TOA_A(0x291F80u);
                                    if (!Coll291F80::admit(ctx)) [[unlikely]]
                                    {
                                        if constexpr (kCopy)
                                            return Exit::Stopped; // verify compares nothing then
                                        else
                                        {
                                            g_ps2xEeDeferred = deferred;
                                            sub_00291F80_0x291f80(ram.ram, ctx, runtime);
                                            deferred = g_ps2xEeDeferred;
                                        }
                                    }
                                    else if (const Exit exit = Coll291F80::run<Ram, kCopy>(ram, ctx, runtime, deferred); exit != Exit::Returned)
                                        return exit;
                                    if (ctx->pc != TOA_A(0x291F70u)) [[unlikely]]
                                        return Exit::Unwound;
                                    set(31, ram.ld64(sp - 0x10u));
                                    setA(29, sp);
                                    if (getLo(ctx, 2) != 0u && hit(ram, ctx, sp, lo32(origin), out, entry, call))
                                        return Exit::Unwound;
                                    aim(); // the hit may lie on the ray's own numbers
                                }
                            }
                        }
                        }
                    next: // 0x22CE60
                        ++index, entry += 4u;
                        const uint32_t list = ram.ld32(s0 + 0x18u);
                        const bool more = index < (plain(list, 0u, 2u) ? ram.ld16(list) : 0u);
                        if (!more)
                            break;
                        if (branch(22u, c22, TOA_A(0x22CCE0u))) [[unlikely]]
                        {
                            set(2, 1u);
                            ctx->branch_pc = TOA_A(0x22CE70u);
                            return Exit::Unwound;
                        }
                    }
                    if (count != 0u)
                        seen();
                    // 0x22CE78
                    at = Cell;
                    cells = ram.ld8(object + 0x14u);
                    ++cell;
                    const bool more = cell < cells;
                    set(2, more ? 1u : 0u), set(19, cell), setA(16, object + 4u * cell);
                    ctx->branch_pc = TOA_A(0x22CE84u);
                    if (!more)
                        break;
                    if (branch(19u, c19, TOA_A(0x22CCB8u)))
                        return Exit::Unwound;
                }
                if (branch(2u, c2, TOA_A(0x22CCA4u)))
                    return Exit::Unwound;
            }
            setA(2, ram.ld32(sp + 0xC8u));
            set(31, ram.ld64(sp + 0xA0u));
            ctx->f[20] = ld(sp);
            {
                const Q q = ram.ld128(sp + 0x90u);
                set(30, q.lo), setHi(ctx, 30, q.hi);
            }
            for (int i = 7; i >= 0; --i)
            {
                const Q q = ram.ld128(sp + 0x10u + 0x10u * uint32_t(i));
                set(16 + i, q.lo), setHi(ctx, 16 + i, q.hi);
            }
            setA(29, sp + 0xF0u);
            ctx->branch_pc = TOA_A(0x22CEC0u);
            ctx->pc = lo32(getLo(ctx, 31));
            return Exit::Returned;
        }

        // 0x22CDCC: the point at sp + 0xD0 is on the triangle: kept if it is nearer to <origin> than the last. The registers
        // are the context's here. True: sub_0018F830's call asked to unwind.
        template <class Ram, class Call>
        static bool hit(Ram &ram, R5900Context *ctx, uint32_t sp, uint32_t origin, uint32_t out, uint32_t entry, const Call &call)
        {
            const auto ld = [&](uint32_t a) { return fbits(ram.ld32(a)); };
            float *const f = ctx->f;
            setLo(ctx, 4, sx(sp + 0xE0u));
            f[3] = ld(sp + 0xD4u), f[2] = ld(origin + 4u), f[5] = ld(sp + 0xD0u), f[4] = ld(origin), f[0] = ld(origin + 8u), f[1] = ld(sp + 0xD8u);
            f[2] = fsub(f[3], f[2]), f[4] = fsub(f[5], f[4]);
            ram.st32(sp + 0xE4u, fword(f[2]));
            f[0] = fsub(f[1], f[0]);
            setLo(ctx, 2, sx(sp + 0xE8u));
            ram.st32(sp + 0xE0u, fword(f[4]));
            setLo(ctx, 31, TOA_A(0x22CE14u));
            ctx->branch_pc = TOA_A(0x22CE0Cu);
            ram.st32(sp + 0xE8u, fword(f[0]));
            if (call(TOA_A(0x18F830u)))
                return true;
            f[0] = ld(sp + 0xE0u), f[2] = ld(sp + 0xE4u);
            f[0] = fmul(f[0], f[0]);
            f[1] = ld(sp + 0xE8u);
            f[2] = fmul(f[2], f[2]), f[1] = fmul(f[1], f[1]);
            f[0] = fadd(fadd(f[0], f[2]), f[1]);
            f[0] = ps2FpuSqrt(ctx->fcr31, f[0]);
            keep(ram, ctx, sp, out, entry);
            return false;
        }

        // 0x22CE14: f0 is the hit's distance.
        template <class Ram>
        static void keep(Ram &ram, R5900Context *ctx, uint32_t sp, uint32_t out, uint32_t entry)
        {
            const auto ld = [&](uint32_t a) { return fbits(ram.ld32(a)); };
            float *const f = ctx->f;
            f[1] = fbits(0xBF800000u); // f20: no hit yet
            const bool first = feq(f[1], f[20]);
            ctx->fcr31 = fcond(ctx->fcr31, first);
            if (!first)
            {
                const bool farther = fle(f[20], f[0]);
                ctx->fcr31 = fcond(ctx->fcr31, farther);
                if (farther)
                    return;
            }
            f[1] = ld(sp + 0xD4u);
            ram.st32(sp + 0xC8u, entry);
            f[2] = ld(sp + 0xD0u), f[20] = f[0], f[0] = ld(sp + 0xD8u);
            ram.st32(out, fword(f[2])), ram.st32(out + 4u, fword(f[1])), ram.st32(out + 8u, fword(f[0]));
        }
    };

    // sub_0022C1E0: is entry a1 of the map cells a0 holds the same part and triangle as an earlier one? 1 or 0. A ground
    // shadow asks it for every triangle under it, so the compares grow with the square of their number: over a town's
    // ground some ten thousand a tick. They are made here four at a time, with the generated code's charge for each and
    // its registers at the end.
    struct Same22C1E0
    {
        static constexpr uint32_t kEntry = TOA_A(0x22C1E0u);
        static constexpr const char *kName = "same triangle sub_0022C1E0";
        static constexpr PS2Runtime::RecompiledFunction kRecompiled = &sub_0022C1E0_0x22c1e0;
        static constexpr uint32_t kFind = TOA_A(0x22C200u), kCell = TOA_A(0x22C25Cu), kCompare = TOA_A(0x22C278u); // loop heads

        static bool admit(const R5900Context *ctx) { return plain(getLo(ctx, 4), 0u, 0x18u + 4u * 256u); }
        static bool resumes(uint32_t) { return false; }

        template <class Ram, bool kCopy>
        static Exit run(Ram &ram, R5900Context *ctx, PS2Runtime *runtime, uint64_t &deferred)
        {
            uint64_t at, v0, v1, a0, a1, a2, a3, t0, t1, t2, t3, t4;
            uint32_t bpc;
            const auto load = [&]
            {
                at = getLo(ctx, 1), v0 = getLo(ctx, 2), v1 = getLo(ctx, 3), a0 = getLo(ctx, 4), a1 = getLo(ctx, 5);
                a2 = getLo(ctx, 6), a3 = getLo(ctx, 7), t0 = getLo(ctx, 8), t1 = getLo(ctx, 9), t2 = getLo(ctx, 10);
                t3 = getLo(ctx, 11), t4 = getLo(ctx, 12), bpc = ctx->branch_pc;
            };
            const auto store = [&]
            {
                setLo(ctx, 1, at), setLo(ctx, 2, v0), setLo(ctx, 3, v1), setLo(ctx, 4, a0), setLo(ctx, 5, a1);
                setLo(ctx, 6, a2), setLo(ctx, 7, a3), setLo(ctx, 8, t0), setLo(ctx, 9, t1), setLo(ctx, 10, t2);
                setLo(ctx, 11, t3), setLo(ctx, 12, t4), ctx->branch_pc = bpc;
                ctx->in_delay_slot = false;
            };
            load();
            const uint32_t c13 = charge(13u);

            v0 = 0u;
            bpc = TOA_A(0x22C1E0u); // beqz a1; delay: daddu v0, zero, zero
            if (a1 == 0u)
                goto ret;
            t0 = ram.ld8(lo32(a0) + 0x14u);
            v0 = sx(lo32(a1) - 1u);
            at = t0 != 0u ? 1u : 0u;
            t1 = 0u;
            bpc = TOA_A(0x22C1F4u); // beqz at; delay: daddu t1, zero, zero
            if (at != 0u)
            {
                a3 = a0;
                for (;;) // 0x22C200: which cell holds the entry
                {
                    const uint32_t list = ram.ld32(lo32(a3) + 0x18u);
                    EE_NATIVE_STOP_UNLESS(plain(list, 0u, 2u), kFind);
                    a2 = ram.ld16(list);
                    v1 = a1 < a2 ? 1u : 0u;
                    if (v1 != 0u) // bnez (nop delay)
                    {
                        a2 = sx(lo32(t1) << 2);
                        v1 = sx(lo32(a1) << 2);
                        a1 = sx(ram.ld32(lo32(a2) + lo32(a0) + 0x18u));
                        v1 = sx(lo32(v1) + lo32(a1));
                        t3 = sx(lo32(v1) + 0x40u);
                        break;
                    }
                    t1 = sx(lo32(t1) + 1u);
                    a1 = sx(lo32(a1) - lo32(a2));
                    v1 = t1 < t0 ? 1u : 0u;
                    bpc = TOA_A(0x22C220u); // bnez v1; delay: addiu a3, a3, 4
                    a3 = sx(lo32(a3) + 4u);
                    if (v1 == 0u)
                    {
                        bpc = TOA_A(0x22C228u); // b; delay: sltu at, zero, t0
                        break;
                    }
                    EE_NATIVE_BRANCH(13u, c13, kFind);
                }
            }
            at = t0 != 0u ? 1u : 0u;
            t1 = 0u;
            bpc = TOA_A(0x22C254u); // beqz at; delay: daddu t1, zero, zero
            if (at == 0u)
                goto none;
            for (;;) // 0x22C25C: a cell
            {
                {
                    const uint32_t list = ram.ld32(lo32(a0) + 0x18u);
                    const uint32_t count = plain(list, 0u, 2u) ? ram.ld16(list) : 0u;
                    EE_NATIVE_STOP_UNLESS(plain(list, 0u, 0x40u + 4u * count) && plain(t3, 0u, 4u), kCell);
                    v1 = sx(list), t4 = 0u, a3 = count;
                }
                at = a3 != 0u ? 1u : 0u;
                t2 = sx(lo32(v1) + 0x40u);
                bpc = TOA_A(0x22C26Cu); // beqz at; delay: addiu t2, v1, 0x40
                if (at != 0u)
                {
                    a2 = ram.ld16(lo32(t3));
                    const uint32_t wanted = ram.ld32(lo32(t3));
                    for (;;) // 0x22C278: an entry
                    {
                        // Four that are all different, with an entry to look at and a charge inside the budget after each.
                        while (v0 >= 4u && a3 - t4 > 4u)
                        {
                            const uint64_t next = deferred + 4u * uint64_t{c13};
                            if (next >= g_ps2xEeDeferBudget.load(std::memory_order_relaxed))
                                break;
                            const uint32_t e = lo32(t2);
                            const __m128i entries = _mm_set_epi64x(static_cast<int64_t>(ram.ld64(e + 8u)), static_cast<int64_t>(ram.ld64(e)));
                            const __m128i key = _mm_set1_epi32(static_cast<int32_t>(wanted));
                            if (_mm_movemask_epi8(_mm_cmpeq_epi32(entries, key)) != 0)
                                break;
                            if ((_mm_movemask_epi8(_mm_cmpeq_epi16(entries, key)) & 0x3333) != 0) // the same part: its triangle is read
                                a1 = wanted >> 16;
                            deferred = next;
                            t4 += 4u, t2 = sx(lo32(t2) + 16u), v0 -= 4u;
                            v1 = 1u;
                            bpc = TOA_A(0x22C2B0u);
                        }
                        v1 = ram.ld16(lo32(t2));
                        if (a2 == v1)
                        {
                            a1 = wanted >> 16;
                            v1 = ram.ld16(lo32(t2) + 2u);
                            if (a1 == v1)
                            {
                                bpc = TOA_A(0x22C294u); // b; delay: addiu v0, zero, 1
                                v0 = 1u;
                                goto ret;
                            }
                        }
                        if (v0 == 0u) // beqz (nop delay)
                            goto ret;
                        t4 = sx(lo32(t4) + 1u);
                        t2 = sx(lo32(t2) + 4u);
                        v1 = t4 < a3 ? 1u : 0u;
                        bpc = TOA_A(0x22C2B0u); // bnez v1; delay: addiu v0, v0, -1
                        v0 = sx(lo32(v0) - 1u);
                        if (v1 == 0u)
                            break;
                        EE_NATIVE_BRANCH(13u, c13, kCompare);
                    }
                }
                t1 = sx(lo32(t1) + 1u);
                v1 = t1 < t0 ? 1u : 0u;
                bpc = TOA_A(0x22C2C0u); // bnez v1; delay: addiu a0, a0, 4
                a0 = sx(lo32(a0) + 4u);
                if (v1 == 0u)
                    break;
                EE_NATIVE_BRANCH(13u, c13, kCell);
            }
        none:
            bpc = TOA_A(0x22C2C8u); // b; delay: daddu v0, zero, zero
            v0 = 0u;
        ret:
            store();
            ctx->pc = lo32(getLo(ctx, 31));
            return Exit::Returned;
        }
    };

    // sub_00292250: the points of the segments [a2, a3] (point to a0) and [t0, t1] (point to a1) that are nearest to each
    // other, and their distance (f0). A segment is its middle and half of its length as a vector, a place on it is -1..1. The
    // game compares every place with 1 in double precision, in software: ten calls for a compare, up to four compares.
    // Here the compare is made on the float's own bits; the last one's registers and stack bytes are written at the end,
    // where the cycles of all calls are charged at once: they come close to the budget by themselves.
    struct Gap292250
    {
        static constexpr uint32_t kEntry = TOA_A(0x292250u);
        static constexpr const char *kName = "segment distance sub_00292250";
        static constexpr PS2Runtime::RecompiledFunction kRecompiled = &sub_00292250_0x292250;
        static constexpr uint32_t kFrame = 0x100u, kBelow = 0x70u; // its own stack frame, and what the calls use under it
        static constexpr uint32_t kFraction = (1u << 23) - 1u;

        static bool admit(const R5900Context *ctx)
        {
            const uint32_t sp = lo32(getLo(ctx, 29));
            if ((sp & 0xFu) != 0u || sp < kFrame + kBelow || !plain(sp - kFrame - kBelow, 0u, kFrame + kBelow))
                return false;
            const uint32_t low = (sp - kFrame - kBelow) & PS2_RAM_MASK;
            for (const int r : {4, 5, 6, 7, 8, 9})
            {
                const uint32_t p = lo32(getLo(ctx, r));
                if (!plain(p, 0u, 12u) || (((p & PS2_RAM_MASK) - low + 11u) & PS2_RAM_MASK) < kFrame + kBelow + 11u) // on the stack frame
                    return false;
            }
            return true;
        }
        static bool resumes(uint32_t) { return false; }

        template <class Ram, bool kCopy>
        static Exit run(Ram &ram, R5900Context *ctx, PS2Runtime *runtime, uint64_t &deferred)
        {
            struct V
            {
                float x, y, z;
            };
            const uint32_t sp = lo32(getLo(ctx, 29)) - kFrame, below = sp - kBelow;
            const uint32_t outA = lo32(getLo(ctx, 4)), outB = lo32(getLo(ctx, 5));
            const uint32_t c2 = charge(2u), kCall = EeScheduler::kGuestDispatchCycles;
            uint32_t fcr31 = ctx->fcr31, cost = 0u;
            float acc;
            const auto point = [&](int r)
            {
                const uint32_t p = lo32(getLo(ctx, r));
                return V{fbits(ram.ld32(p)), fbits(ram.ld32(p + 4u)), fbits(ram.ld32(p + 8u))};
            };
            const float half = fbits(0x3F000000u), zero = fbits(0u);
            const auto halfOf = [&](const V &from, const V &to)
            { return V{fmul(fsub(to.x, from.x), half), fmul(fsub(to.y, from.y), half), fmul(fsub(to.z, from.z), half)}; };
            const auto plus = [&](const V &a, const V &b) { return V{fadd(a.x, b.x), fadd(a.y, b.y), fadd(a.z, b.z)}; };

            const V a0 = point(6), a1 = point(7), b0 = point(8), b1 = point(9);
            const V a = halfOf(a0, a1), b = halfOf(b0, b1), am = plus(a, a0), bm = plus(b, b0);
            const V d{fsub(am.x, bm.x), fsub(am.y, bm.y), fsub(am.z, bm.z)};

            float f0, f1, f2, f7 = b0.z, f8 = b0.y, f9 = b0.x, f12 = 0.0f;
            const auto length = [&](const V &v) // sub_0018F830
            {
                f0 = fmul(v.x, v.x), f2 = fmul(v.y, v.y), f1 = fmul(v.z, v.z);
                f0 = fadd(fadd(f0, f2), f1);
                f0 = ps2FpuSqrt(fcr31, f0);
                cost += kCall;
            };

            // The compare of |place| with 1.0: more -> 1, equal -> 0, less -> -1.
            uint64_t a2 = 0u, a3 = 0u;
            uint32_t kind = 0u;
            bool compared = false, moved = false;
            const auto compare = [&](float place) -> int
            {
                f12 = place;
                const uint32_t bits = fword(place), exponent = (bits >> 23) & 0xFFu, mantissa = bits & kFraction;
                kind = exponent == 0u ? 2u : 3u;
                if (exponent != 0u)
                {
                    a2 = sx(exponent - 127u);
                    a3 = uint64_t{(mantissa << 7) | 0x40000000u} << 30;
                    ram.st32(below + 8u, exponent - 127u);
                    ram.st64(below + 0x10u, (uint64_t{mantissa} << 37) | (uint64_t{1} << 60));
                }
                else // a zero: what the last compare left on the stack is read
                {
                    a2 = compared ? 0u : sx(ram.ld32(below + 0x48u));
                    a3 = uint64_t{compared ? 0x3FF00000u : ram.ld32(below + 0x4Cu)} << 30;
                    ram.st64(below + 0x10u, 2u | (uint64_t{bits >> 31} << 32));
                }
                ram.st32(below + 0x18u, lo32(a2));
                compared = true;
                const int result = exponent == 0u ? -1 : (bits & 0x7FFFFFFFu) > 0x3F800000u ? 1 : (bits & 0x7FFFFFFFu) == 0x3F800000u ? 0 : -1;
                moved |= result != 0; // its movz takes the whole register
                cost += 10u * kCall + (exponent == 0u ? 2u : result == 0 ? 3u : 4u) * c2;
                return result;
            };
            uint64_t v0 = 0u;
            const auto clamp = [&](float &place)
            {
                fcr31 = fcond(fcr31, flt(place, zero));
                const uint32_t end = (fcr31 & 0x800000u) != 0u ? 0xBF800000u : 0x3F800000u;
                v0 = sx(end);
                place = fbits(end);
            };

            V c; // the vector between the two at the end; on the way the one from a place to the other middle
            float s, t; // the places on a and b
            const V cross{fsub(fmul(b.y, a.z), fmul(b.z, a.y)), fsub(fmul(b.z, a.x), fmul(b.x, a.z)), fsub(fmul(b.x, a.y), fmul(b.y, a.x))};
            const auto fromA = [&] // the place on b nearest to the one on a
            {
                c = V{fadd(fmul(a.x, s), d.x), fadd(fmul(a.y, s), d.y), fadd(fmul(a.z, s), d.z)};
                length(b);
                f0 = fmul(f0, f0);
                acc = fmul(b.y, c.y);
                acc = fadd(acc, fmul(b.x, c.x));
                f1 = fadd(acc, fmul(b.z, c.z));
                t = ps2FpuDivide(fcr31, f1, f0);
            };
            const auto fromB = [&] // the place on a nearest to the one on b
            {
                c = V{fsub(d.x, fmul(b.x, t)), fsub(d.y, fmul(b.y, t)), fsub(d.z, fmul(b.z, t))};
                length(a);
                f0 = fmul(f0, f0);
                acc = fmul(a.y, c.y);
                acc = fadd(acc, fmul(a.x, c.x));
                f1 = fadd(acc, fmul(a.z, c.z));
                f0 = ps2FpuDivide(fcr31, f1, f0);
                s = FPU_NEG_S(f0);
            };

            length(cross);
            fcr31 = fcond(fcr31, feq(f0, zero));
            if ((fcr31 & 0x800000u) != 0u) // parallel
            {
                acc = fadd(zero, fmul(b.y, d.y));
                acc = fadd(zero, fadd(acc, fmul(b.x, d.x)));
                t = fadd(acc, fmul(b.z, d.z));
                s = zero;
            }
            else
            {
                const float square = fmul(f0, f0);
                acc = fadd(zero, fmul(cross.y, d.z));
                f9 = fsub(acc, fmul(cross.z, d.y));
                acc = fadd(zero, fmul(cross.z, d.x));
                f8 = fsub(acc, fmul(cross.x, d.z));
                acc = fadd(zero, fmul(cross.x, d.y));
                f7 = fsub(acc, fmul(cross.y, d.x));
                acc = fadd(zero, fmul(f8, b.y));
                acc = fadd(zero, fadd(acc, fmul(f9, b.x)));
                const float onA = fadd(acc, fmul(f7, b.z));
                acc = fadd(zero, fmul(f8, a.y));
                acc = fadd(zero, fadd(acc, fmul(f9, a.x)));
                const float onB = fadd(acc, fmul(f7, a.z));
                s = ps2FpuDivide(fcr31, onA, square);
                t = ps2FpuDivide(fcr31, onB, square);
                c = V{f9, f8, f7};
                cost += c2; // the branch back
            }

            uint32_t last; // where the last compare returned to
            int result;
            if (compare(s) <= 0)
            {
                last = TOA_A(0x2927E0u);
                if ((result = compare(t)) > 0)
                {
                    clamp(t);
                    fromB();
                    last = TOA_A(0x2928A4u);
                    if ((result = compare(s)) > 0)
                        clamp(s);
                }
                cost += c2;
            }
            else
            {
                clamp(s);
                const bool inside = compare(t) <= 0;
                fromA();
                last = TOA_A(0x2924D8u);
                if ((result = compare(t)) > 0)
                    clamp(t);
                if (!inside)
                {
                    fromB();
                    last = TOA_A(0x292660u);
                    if ((result = compare(s)) > 0)
                        clamp(s);
                }
            }
            if (result <= 0)
                v0 = 0u;

            const V pa{fadd(fmul(a.x, s), am.x), fadd(fmul(a.y, s), am.y), fadd(fmul(a.z, s), am.z)};
            const V pb{fadd(fmul(b.x, t), bm.x), fadd(fmul(b.y, t), bm.y), fadd(fmul(b.z, t), bm.z)};
            c = V{fsub(pb.x, pa.x), fsub(pb.y, pa.y), fsub(pb.z, pa.z)};

            // the stack: its own frame, then what the last compare's calls left
            const uint64_t ra = getLo(ctx, 31);
            for (int r = 0; r < 11; ++r)
                ram.st32(sp + 4u * uint32_t(r), fword(ctx->f[20 + r]));
            for (int r = 0; r < 8; ++r)
                ram.st128(sp + 0x30u + 0x10u * uint32_t(r), Q{getLo(ctx, 16 + r), getHi(ctx, 16 + r)});
            ram.st64(sp + 0xB0u, ra);
            const auto put = [&](uint32_t at, const V &v) { ram.st32(sp + at, fword(v.x)), ram.st32(sp + at + 4u, fword(v.y)), ram.st32(sp + at + 8u, fword(v.z)); };
            put(0xC0u, c), put(0xD0u, cross), put(0xE0u, b), put(0xF0u, a);
            const uint32_t place = fword(f12) & 0x7FFFFFFFu;
            ram.st64(below, kind);
            ram.st64(below + 0x20u, 3u);
            ram.st32(below + 0x28u, 0u);
            ram.st64(below + 0x30u, uint64_t{1} << 60);
            ram.st64(below + 0x40u, kind == 2u ? 0u : (uint64_t{(place >> 23) + 896u} << 52) | (uint64_t{place & kFraction} << 29));
            ram.st64(below + 0x48u, 0x3FF0000000000000u);
            ram.st64(below + 0x50u, sx(sp + 0xE8u));
            ram.st64(below + 0x58u, TOA_A(0x100270u));
            ram.st64(below + 0x60u, last);

            ram.st32(outA, fword(pa.x)), ram.st32(outB, fword(pb.x));
            ram.st32(outA + 4u, fword(pa.y)), ram.st32(outA + 8u, fword(pa.z));
            ram.st32(outB + 4u, fword(pb.y)), ram.st32(outB + 8u, fword(pb.z));
            length(c);

            const bool sameExponent = kind == 3u && (place >> 23) == 127u;
            setLo(ctx, 2, v0), setLo(ctx, 3, 0x3FF00000u), setLo(ctx, 4, sx(sp + 0xC0u)), setLo(ctx, 5, sx(below + 0x20u));
            if (moved)
                setHi(ctx, 2, getHi(ctx, 15));
            setLo(ctx, 6, a2), setLo(ctx, 7, a3);
            setLo(ctx, 11, kind == 2u ? 0u : (place >> 23) + 896u);
            setLo(ctx, 12, kind == 2u ? 0x3FFu : sx((place >> 23) - 127u));
            setLo(ctx, 13, kind == 2u ? 3u : sameExponent ? (uint64_t{place & kFraction} << 37) | (uint64_t{1} << 60) : 0u);
            setLo(ctx, 14, 0u);
            setLo(ctx, 15, static_cast<uint64_t>(static_cast<int64_t>(result)));
            ctx->f[0] = f0, ctx->f[1] = f1, ctx->f[2] = f2, ctx->f[3] = pb.x, ctx->f[4] = pa.z, ctx->f[5] = pa.y, ctx->f[6] = pa.x;
            ctx->f[7] = f7, ctx->f[8] = f8, ctx->f[9] = f9, ctx->f[12] = f12;
            ctx->f_acc = acc, ctx->fcr31 = fcr31;
            ctx->branch_pc = TOA_A(0x292928u), ctx->in_delay_slot = false;
            ctx->pc = lo32(ra);

            const uint64_t next = deferred + cost;
            if (next < g_ps2xEeDeferBudget.load(std::memory_order_relaxed))
                deferred = next;
            else if constexpr (kCopy)
                deferred = next, ++g_copySlowEdges;
            else
            {
                g_ps2xEeDeferred = deferred;
                const bool due = checkpointOf(runtime, cost);
                deferred = g_ps2xEeDeferred;
                if (due)
                    return Exit::Unwound; // back at the caller, where the call returned to
            }
            return Exit::Returned;
        }
    };

    // sub_0032AFE0: the heap check - walks a pool's used list and free list (gp-relative pool table, a0 = pool
    // index), asserting every block's alignment, bounds, back link and size, and returns the free bytes minus the
    // headers (v0). It writes nothing but its saved ra. Each part between loop heads is computed on a copy of the
    // registers first: a part that would assert (call sub_00105B88) or read outside plain RAM is not run; the routine
    // stops at the loop head before it (at the entry: with nothing changed) and the recompiled function runs it.
    // The world map asks for it every tick, over some ten thousand blocks spread through RAM. The lists change only in the
    // six functions of the allocator (kHeapWriters): each, at its entry and wherever it is resumed, drops what is kept
    // here. A call then walks the kept numbers with the same charge at the same branches, and reads the last two blocks of
    // each list to have the registers the walk leaves. TOA_EE_HEAP_KEEP=0: every call reads all blocks.
    struct HeapKeep
    {
        bool on = false, valid = false;
        uint32_t gp = 0u, pool = 0u;
        uint32_t loaded = 0u; // the state loads so far: other RAM after each
        struct Used { uint32_t block, sum; };
        struct Free { uint32_t block, sum, bytes; };
        std::vector<Used> used; // block, bytes before it
        std::vector<Free> free;
        uint64_t calls = 0u, kept = 0u, walked = 0u;
    };
    HeapKeep g_heap; // EE thread only

    struct Pool32AFE0
    {
        static constexpr uint32_t kEntry = TOA_A(0x32AFE0u);
        static constexpr const char *kName = "heap check sub_0032AFE0";
        static constexpr PS2Runtime::RecompiledFunction kRecompiled = &sub_0032AFE0_0x32afe0;
        static constexpr uint32_t kUsed = TOA_A(0x32B0B4u), kFree = TOA_A(0x32B1E8u); // the two loop heads

        static bool admit(const R5900Context *ctx) { return plain(getLo(ctx, 29), 0xFFFFFFF0u, 16u); }
        static bool resumes(uint32_t) { return false; }

        struct Regs
        {
            uint64_t at, v0, v1, a0, a1, a2, a3, t0, t1, t2, sp, ra;
            uint32_t bpc;
        };
        enum class Next
        {
            AtUsed, // reached a loop head from above
            AtFree,
            BackUsed, // its backward branch
            BackFree,
            Return,
            Bail, // would assert or read outside plain RAM: not run
        };

        // From <from> (the entry after its sd, or a loop head) to the next loop head or the return.
        template <class Ram>
        static Next part(const Ram &ram, Regs &s, uint32_t from, uint32_t gp)
        {
#define EE_NATIVE_RD(dst, base, off)                                                                                   \
    do                                                                                                                 \
    {                                                                                                                  \
        const uint32_t a_ = lo32(base) + (off);                                                                        \
        if (!(a_ < kPlainEnd && kPlainEnd - a_ >= 4u))                                                                 \
            return Next::Bail;                                                                                         \
        dst = sx(ram.ld32(a_));                                                                                        \
    } while (0)
            constexpr uint64_t kMsg = TOA_A(0x5B0000u); // lui a0, 0x5B (the assert's message), in the branches' delay slots
            uint64_t loaded;
            bool taken;
            if (from == kUsed)
                goto used;
            if (from == kFree)
                goto freeList;
            EE_NATIVE_RD(s.a2, gp, 0xFFFFAB20u);
            taken = s.a2 == 0u; // beqz a2; delay: daddu v0, zero, zero
            s.bpc = TOA_A(0x32AFF0u), s.v0 = 0u;
            if (taken)
                return Next::Bail;
            s.at = static_cast<int64_t>(s.a0) < 0 ? 1u : 0u;
            if (s.at != 0u)
                return Next::Bail;
            EE_NATIVE_RD(s.a1, gp, 0xFFFFAB24u);
            s.at = static_cast<int64_t>(s.a0) < static_cast<int64_t>(s.a1) ? 1u : 0u;
            taken = s.at == 0u; // beqz at; delay: sll a1, a0, 1
            s.bpc = TOA_A(0x32B00Cu), s.a1 = sx(lo32(s.a0) << 1);
            if (taken)
                return Next::Bail;
            s.a0 = sx(lo32(s.a1) + lo32(s.a0));
            s.a0 = sx(lo32(s.a0) << 2);
            s.t1 = sx(lo32(s.a2) + lo32(s.a0));
            EE_NATIVE_RD(s.t0, s.t1, 0u);
            s.at = static_cast<int64_t>(s.t0) < 0 ? 1u : 0u;
            if (s.at != 0u)
                return Next::Bail;
            EE_NATIVE_RD(s.a1, s.t1, 8u);
            if (s.a1 != 0u)
            {
                EE_NATIVE_RD(loaded, s.a1, 0u);
                taken = loaded == 0u; // beqz a0; delay: lui a0, 0x5B
                s.bpc = TOA_A(0x32B040u), s.a0 = kMsg;
                if (!taken)
                    return Next::Bail;
            }
            if (s.a1 == 0u)
                goto afterUsed;
            EE_NATIVE_RD(s.a3, gp, 0xFFFFAB28u);
            EE_NATIVE_RD(s.a2, gp, 0xFFFFAB2Cu);
            return Next::AtUsed;
        used: // a used block a1
            s.at = s.a1 < s.a3 ? 1u : 0u;
            taken = s.at != 0u; // bnez at; delay: lui a0, 0x5B
            s.bpc = TOA_A(0x32B0B8u), s.a0 = kMsg;
            if (taken)
                return Next::Bail;
            s.at = s.a1 < s.a2 ? 1u : 0u;
            if (s.at == 0u)
                return Next::Bail;
            s.a0 = s.a1 & 0xFu;
            taken = s.a0 != 0u;
            s.bpc = TOA_A(0x32B0D0u), s.a0 = kMsg;
            if (taken)
                return Next::Bail;
            EE_NATIVE_RD(s.t2, s.a1, 4u);
            if (s.t2 != 0u)
            {
                EE_NATIVE_RD(loaded, s.t2, 0u);
                taken = loaded == s.a1; // beq a0, a1; delay: lui a0, 0x5B
                s.bpc = TOA_A(0x32B0E8u), s.a0 = kMsg;
                if (!taken)
                    return Next::Bail;
            }
            EE_NATIVE_RD(s.a1, s.a1, 8u);
            s.a0 = s.a1 < 32u ? 1u : 0u;
            taken = s.a0 != 0u;
            s.bpc = TOA_A(0x32B134u), s.a0 = kMsg;
            if (taken)
                return Next::Bail;
            s.a0 = s.a1 & 0xFu;
            taken = s.a0 != 0u;
            s.bpc = TOA_A(0x32B140u), s.a0 = kMsg;
            if (taken)
                return Next::Bail;
            s.v1 = sx(lo32(s.v1) + lo32(s.a1));
            s.at = 0 < static_cast<int64_t>(s.v1) ? 1u : 0u;
            taken = s.at == 0u;
            s.bpc = TOA_A(0x32B150u), s.a0 = kMsg;
            if (taken)
                return Next::Bail;
            s.at = static_cast<int64_t>(s.t0) < static_cast<int64_t>(s.v1) ? 1u : 0u;
            taken = s.at != 0u; // bnez at; delay: addiu a1, zero, 939
            s.bpc = TOA_A(0x32B15Cu), s.a1 = 939u;
            if (taken)
                return Next::Bail;
            taken = s.t2 != 0u; // bnez t2; delay: daddu a1, t2, zero
            s.bpc = TOA_A(0x32B164u), s.a1 = s.t2;
            if (taken)
                return Next::BackUsed;
        afterUsed:
            EE_NATIVE_RD(s.t2, s.t1, 4u);
            if (s.t2 != 0u)
            {
                EE_NATIVE_RD(loaded, s.t2, 0u);
                taken = loaded == 0u;
                s.bpc = TOA_A(0x32B180u), s.a0 = kMsg;
                if (!taken)
                    return Next::Bail;
            }
            if (s.t2 == 0u)
                goto end;
            EE_NATIVE_RD(s.a3, gp, 0xFFFFAB28u);
            EE_NATIVE_RD(s.a2, gp, 0xFFFFAB2Cu);
            return Next::AtFree;
        freeList: // a free block t2
            s.at = s.t2 < s.a3 ? 1u : 0u;
            taken = s.at != 0u;
            s.bpc = TOA_A(0x32B1ECu), s.a0 = kMsg;
            if (taken)
                return Next::Bail;
            s.at = s.t2 < s.a2 ? 1u : 0u;
            taken = s.at == 0u; // beqz at; delay: addiu a1, zero, 950
            s.bpc = TOA_A(0x32B1F8u), s.a1 = 950u;
            if (taken)
                return Next::Bail;
            s.a0 = s.t2 & 0xFu;
            taken = s.a0 != 0u;
            s.bpc = TOA_A(0x32B204u), s.a0 = kMsg;
            if (taken)
                return Next::Bail;
            EE_NATIVE_RD(s.t1, s.t2, 4u);
            if (s.t1 != 0u)
            {
                EE_NATIVE_RD(loaded, s.t1, 0u);
                taken = loaded == s.t2;
                s.bpc = TOA_A(0x32B21Cu), s.a0 = kMsg;
                if (!taken)
                    return Next::Bail;
            }
            EE_NATIVE_RD(s.a1, s.t2, 8u);
            s.a0 = s.a1 < 32u ? 1u : 0u;
            taken = s.a0 != 0u;
            s.bpc = TOA_A(0x32B268u), s.a0 = kMsg;
            if (taken)
                return Next::Bail;
            s.a0 = s.a1 & 0xFu;
            taken = s.a0 != 0u;
            s.bpc = TOA_A(0x32B274u), s.a0 = kMsg;
            if (taken)
                return Next::Bail;
            taken = s.t1 == 0u; // beqz t1; delay: addu a0, t2, a1
            s.bpc = TOA_A(0x32B27Cu), s.a0 = sx(lo32(s.t2) + lo32(s.a1));
            if (!taken)
            {
                s.a0 = s.a0 < s.t1 ? 1u : 0u; // the next free block lies above this one's end
                if (s.a0 == 0u)
                    return Next::Bail;
            }
            s.v1 = sx(lo32(s.v1) + lo32(s.a1));
            s.a0 = sx(lo32(s.a1) - 16u);
            s.at = 0 < static_cast<int64_t>(s.v1) ? 1u : 0u;
            taken = s.at == 0u; // beqz at; delay: addu v0, v0, a0
            s.bpc = TOA_A(0x32B2DCu), s.v0 = sx(lo32(s.v0) + lo32(s.a0));
            if (taken)
                return Next::Bail;
            s.at = static_cast<int64_t>(s.t0) < static_cast<int64_t>(s.v1) ? 1u : 0u;
            if (s.at != 0u)
                return Next::Bail;
            taken = s.t1 != 0u; // bnez t1; delay: daddu t2, t1, zero
            s.bpc = TOA_A(0x32B2F0u), s.t2 = s.t1;
            if (taken)
                return Next::BackFree;
        end:
            taken = s.v1 != s.t0; // bne v1, t0 (the blocks add up to the pool); delay: lui a0, 0x5B
            s.bpc = TOA_A(0x32B2F8u), s.a0 = kMsg;
            if (taken)
                return Next::Bail;
            s.bpc = TOA_A(0x32B300u); // b; delay: ld ra, 0(sp)
            s.ra = ram.ld64(lo32(s.sp));
            s.bpc = TOA_A(0x32B334u); // jr ra; delay: addiu sp, sp, 16
            s.sp = sx(lo32(s.sp) + 16u);
            return Next::Return;
#undef EE_NATIVE_RD
        }

        // The registers at the loop head of block <i> of the kept list: from the two blocks before it, as the walk has
        // them (a register the second one leaves alone holds what the first one wrote).
        template <class Ram>
        static Regs atUsed(const Ram &ram, const Regs &base, size_t i, uint32_t gp)
        {
            Regs s = base;
            const size_t from = i - std::min<size_t>(i, 2u);
            s.a1 = sx(g_heap.used[from].block), s.v1 = sx(g_heap.used[from].sum);
            for (size_t k = from; k < i; ++k)
                part(ram, s, kUsed, gp);
            return s;
        }
        template <class Ram>
        static Regs atFree(const Ram &ram, const Regs &base, size_t i, uint32_t gp)
        {
            Regs s = base;
            const size_t from = i - std::min<size_t>(i, 2u);
            s.t2 = sx(g_heap.free[from].block), s.v1 = sx(g_heap.free[from].sum), s.v0 = sx(g_heap.free[from].bytes);
            for (size_t k = from; k < i; ++k)
                part(ram, s, kFree, gp);
            return s;
        }

        // The kept lists are those of this call (walks them once if not); false: a check fails, the routine walks itself.
        template <class Ram>
        static bool keep(const Ram &ram, Regs t, Next next, uint32_t gp, uint32_t pool)
        {
            HeapKeep &h = g_heap;
            const uint32_t loaded = ps2x::savestate::loadCount();
            if (++h.calls == 3600u) // about a minute on the world map; once, for the record
                std::fprintf(stderr, "[ee-native] heap check: of 3600 calls %llu from the kept lists, %llu read %zu blocks\n",
                             static_cast<unsigned long long>(h.kept), static_cast<unsigned long long>(h.walked), h.used.size() + h.free.size());
            if (h.valid && h.gp == gp && h.pool == pool && h.loaded == loaded)
            {
                ++h.kept;
                return true;
            }
            h.valid = false;
            h.used.clear(), h.free.clear();
            for (;;)
            {
                uint32_t head = kFree;
                if (next == Next::AtUsed || next == Next::BackUsed)
                    head = kUsed, h.used.push_back({lo32(t.a1), lo32(t.v1)});
                else if (next == Next::AtFree || next == Next::BackFree)
                    h.free.push_back({lo32(t.t2), lo32(t.v1), lo32(t.v0)});
                else if (next == Next::Return)
                    break;
                else
                    return false;
                if (h.used.size() + h.free.size() > 0x40000u) // more blocks than fit in RAM: a ring
                    return false;
                next = part(ram, t, head, gp);
            }
            h.gp = gp, h.pool = pool, h.loaded = loaded;
            h.valid = true;
            ++h.walked;
            return true;
        }

        template <class Ram, bool kCopy>
        static Exit run(Ram &ram, R5900Context *ctx, PS2Runtime *runtime, uint64_t &deferred)
        {
            (void)runtime;
            static constexpr int kReg[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 29, 31};
            Regs s;
            const auto load = [&]
            {
                uint64_t *r = &s.at;
                for (int i = 0; i < 12; ++i)
                    r[i] = getLo(ctx, kReg[i]);
                s.bpc = ctx->branch_pc;
            };
            const auto store = [&]
            {
                const uint64_t *r = &s.at;
                for (int i = 0; i < 12; ++i)
                    setLo(ctx, kReg[i], r[i]);
                ctx->branch_pc = s.bpc;
                ctx->in_delay_slot = false;
            };
            static_assert(offsetof(Regs, ra) == 11 * sizeof(uint64_t));
            load();
            const uint32_t gp = lo32(getLo(ctx, 28));
            const uint32_t c35 = charge(35u), c39 = charge(39u);
            const Regs entry = s;
            // The entry: addiu sp, sp, -16; daddu v1, zero, zero; sd ra, 0(sp). The sd is made even when the rest is
            // not run: the recompiled function then stores the same doubleword there again.
            Regs t = s;
            t.sp = sx(lo32(s.sp) - 16u);
            t.v1 = 0u;
            ram.st64(lo32(t.sp), t.ra);
            Next next = part(ram, t, kEntry, gp);
            if (next == Next::Bail)
                return Exit::Stopped; // nothing changed but the sd: the recompiled function runs it from the entry
            if (g_heap.on && next != Next::Return && keep(ram, t, next, gp, lo32(entry.a0)))
            {
                // <count> branches back to <head>, charged <c> each; false: unwound before pass <at> of it.
                size_t at = 0;
                const auto branches = [&](size_t count, uint32_t n, uint32_t c, uint32_t head) -> bool
                {
                    for (at = 1; at <= count; ++at)
                    {
                        const uint64_t budget = g_ps2xEeDeferBudget.load(std::memory_order_relaxed);
                        if (deferred + c < budget)
                        {
                            const size_t fit = std::min<size_t>(count - at + 1u, size_t((budget - 1u - deferred) / c));
                            deferred += uint64_t(fit) * c;
                            at += fit - 1u;
                        }
                        else if constexpr (kCopy)
                            deferred += c, ++g_copySlowEdges;
                        else
                        {
                            ctx->pc = head;
                            g_ps2xEeDeferred = deferred;
                            const bool due = runtime->eeCheckpointDue(n);
                            deferred = g_ps2xEeDeferred;
                            if (due)
                                return false;
                        }
                    }
                    return true;
                };
                if (next == Next::AtUsed)
                {
                    const Regs base = t;
                    const size_t last = g_heap.used.size() - 1u;
                    const bool through = branches(last, 35u, c35, kUsed);
                    t = atUsed(ram, base, through ? last : at, gp);
                    if (!through)
                    {
                        s = t;
                        store();
                        return Exit::Unwound;
                    }
                    next = part(ram, t, kUsed, gp);
                }
                if (next == Next::AtFree)
                {
                    const Regs base = t;
                    const size_t last = g_heap.free.size() - 1u;
                    const bool through = branches(last, 39u, c39, kFree);
                    t = atFree(ram, base, through ? last : at, gp);
                    if (!through)
                    {
                        s = t;
                        store();
                        return Exit::Unwound;
                    }
                    next = part(ram, t, kFree, gp);
                }
                s = t;
                store();
                ctx->pc = lo32(s.ra);
                return Exit::Returned;
            }
            for (;;)
            {
                s = t;
                uint32_t head;
                switch (next)
                {
                case Next::Return:
                    store();
                    ctx->pc = lo32(s.ra);
                    return Exit::Returned;
                case Next::BackUsed:
                    EE_NATIVE_BRANCH(35u, c35, kUsed);
                    head = kUsed;
                    break;
                case Next::BackFree:
                    EE_NATIVE_BRANCH(39u, c39, kFree);
                    head = kFree;
                    break;
                case Next::AtUsed: head = kUsed; break;
                default: head = kFree; break;
                }
                t = s;
                next = part(ram, t, head, gp);
                if (next == Next::Bail)
                {
                    store();
                    ctx->pc = head;
                    return Exit::Stopped;
                }
            }
        }
    };

    // The routines tools/gen_local.py makes from recompiled functions (generated/ee_native): each runs the generated
    // statements on a local copy of the context (LocalContext, not constructed: load() fills what the function
    // uses) and writes it back (store()) wherever the recompiled code would let anything else see the context.
    union LocalContext
    {
        R5900Context c;
        LocalContext() {}
        ~LocalContext() {}
    };
    inline __m128i qToVec(Q q)
    {
        __m128i v;
        std::memcpy(&v, &q, 16);
        return v;
    }
    inline Q vecToQ(__m128i v)
    {
        Q q;
        std::memcpy(&q, &v, 16);
        return q;
    }

#if defined(_MSC_VER) && !defined(__clang__)
#define EN_INLINE // MSVC has no such attribute on a lambda; it inlines them on its own at /O2
#else
#define EN_INLINE __attribute__((always_inline))
#endif
// The context fields a special-address LoadN/StoreN and SignalException read or write: PS2Memory's read/write
// paths never see a context, and raiseCop0Exception (ps2_runtime.cpp) uses only pc, branch_pc, in_delay_slot and
// the cop0 registers, which the local copy never holds (gen_local.py refuses any field it does not list). Syncing
// just these three keeps those slow paths small, so the whole register file is written back only at calls, loop
// checkpoints and the return.
// The GPRs of a generated routine: gl[n] / gh[n], the low / high 64 bits of r[n], in the shapes (and result types)
// of ps2_runtime_macros.h's GPR_* / SET_GPR_* (a scalar set keeps the high half, as Ps2SetGprScalar64 does).
#define EN_GU32(n) (((n) == 0) ? 0U : static_cast<uint32_t>(gl[n]))
#define EN_GS32(n) (((n) == 0) ? 0 : static_cast<int32_t>(gl[n]))
#define EN_GU64(n) (((n) == 0) ? 0ULL : static_cast<uint64_t>(gl[n]))
#define EN_GS64(n) (((n) == 0) ? 0LL : static_cast<int64_t>(gl[n]))
#define EN_GVEC(n) (((n) == 0) ? _mm_setzero_si128() : _mm_set_epi64x(int64_t(gh[n]), int64_t(gl[n])))
#define EN_SGS32(n, val)                                                                                               \
    do                                                                                                                 \
    {                                                                                                                  \
        if ((n) != 0)                                                                                                  \
            gl[n] = uint64_t((int64_t)(int32_t)(val));                                                                 \
    } while (0)
#define EN_SGZE32(n, val)                                                                                              \
    do                                                                                                                 \
    {                                                                                                                  \
        if ((n) != 0)                                                                                                  \
            gl[n] = uint64_t((int64_t)(uint32_t)(val));                                                                \
    } while (0)
#define EN_SG64(n, val)                                                                                                \
    do                                                                                                                 \
    {                                                                                                                  \
        if ((n) != 0)                                                                                                  \
            gl[n] = uint64_t((int64_t)(val));                                                                          \
    } while (0)
#define EN_SGVEC(n, val)                                                                                               \
    do                                                                                                                 \
    {                                                                                                                  \
        if ((n) != 0)                                                                                                  \
        {                                                                                                              \
            const __m128i v_ = (val);                                                                                  \
            gl[n] = uint64_t(_mm_cvtsi128_si64(v_));                                                                   \
            gh[n] = uint64_t(_mm_extract_epi64(v_, 1));                                                                \
        }                                                                                                              \
    } while (0)
#define EN_EXC_OUT() (rctx->pc = ctx->pc, rctx->branch_pc = ctx->branch_pc, rctx->in_delay_slot = ctx->in_delay_slot)
#define EN_EXC_IN() (ctx->pc = rctx->pc, ctx->branch_pc = rctx->branch_pc, ctx->in_delay_slot = rctx->in_delay_slot)
// A load of <bits> through <ld> (plain RAM) or runtime->Load<bits> (a special address: on the copy, a stop).
#define EN_LOAD_FN(name, T, bits, ld)                                                                                  \
    const auto name = [&](uint32_t a) EN_INLINE -> T                                                                   \
    {                                                                                                                  \
        if (PS2Runtime::isSpecialAddress(a)) [[unlikely]]                                                              \
        {                                                                                                              \
            if constexpr (kCopy)                                                                                       \
            {                                                                                                          \
                stop = true;                                                                                           \
                return T{};                                                                                            \
            }                                                                                                          \
            else                                                                                                       \
            {                                                                                                          \
                EN_EXC_OUT();                                                                                          \
                const T v = runtime->Load##bits(ram.ram, rctx, a);                                                     \
                EN_EXC_IN();                                                                                           \
                return v;                                                                                              \
            }                                                                                                          \
        }                                                                                                              \
        return ld;                                                                                                     \
    };                                                                                                                 \
    (void)name
#define EN_STORE_FN(name, T, bits, st)                                                                                 \
    const auto name = [&](uint32_t a, T v) EN_INLINE                                                                   \
    {                                                                                                                  \
        if (PS2Runtime::isSpecialAddress(a)) [[unlikely]]                                                              \
        {                                                                                                              \
            if constexpr (kCopy)                                                                                       \
                stop = true;                                                                                           \
            else                                                                                                       \
            {                                                                                                          \
                EN_EXC_OUT();                                                                                          \
                runtime->Store##bits(ram.ram, rctx, a, v);                                                             \
                EN_EXC_IN();                                                                                           \
            }                                                                                                          \
            return;                                                                                                    \
        }                                                                                                              \
        st;                                                                                                            \
    };                                                                                                                 \
    (void)name
#define EN_MEMORY_ACCESS                                                                                               \
    (void)stop;                                                                                                        \
    EN_LOAD_FN(enRd8, uint8_t, 8, ram.ld8(a));                                                                         \
    EN_LOAD_FN(enRd16, uint16_t, 16, ram.ld16(a));                                                                     \
    EN_LOAD_FN(enRd32, uint32_t, 32, ram.ld32(a));                                                                     \
    EN_LOAD_FN(enRd64, uint64_t, 64, ram.ld64(a));                                                                     \
    EN_LOAD_FN(enRd128, __m128i, 128, qToVec(ram.ld128(a)));                                                           \
    EN_STORE_FN(enWr8, uint8_t, 8, ram.st8(a, v));                                                                     \
    EN_STORE_FN(enWr16, uint16_t, 16, ram.st16(a, v));                                                                 \
    EN_STORE_FN(enWr32, uint32_t, 32, ram.st32(a, v));                                                                 \
    EN_STORE_FN(enWr64, uint64_t, 64, ram.st64(a, v));                                                                 \
    EN_STORE_FN(enWr128, __m128i, 128, ram.st128(a, vecToQ(v)));
#define EN_RD8(addr) enRd8(uint32_t(addr))
// FAST_READ<n>: the generated code reads a constant address of plain RAM with no special-address check.
#define EN_FRD8(addr) ram.ld8(uint32_t(addr))
#define EN_FRD32(addr) ram.ld32(uint32_t(addr))
#define EN_FRD64(addr) ram.ld64(uint32_t(addr))
#define EN_FRD128(addr) qToVec(ram.ld128(uint32_t(addr) & ~0xFu))
#define EN_RD16(addr) enRd16(uint32_t(addr))
#define EN_RD32(addr) enRd32(uint32_t(addr))
#define EN_RD64(addr) enRd64(uint32_t(addr))
#define EN_RD128(addr) enRd128(uint32_t(addr) & ~0xFu)
#define EN_WR8(addr, val) enWr8(uint32_t(addr), uint8_t(val))
#define EN_WR16(addr, val) enWr16(uint32_t(addr), uint16_t(val))
#define EN_WR32(addr, val) enWr32(uint32_t(addr), uint32_t(val))
#define EN_WR64(addr, val) enWr64(uint32_t(addr), uint64_t(val))
#define EN_WR128(addr, val) enWr128(uint32_t(addr) & ~0xFu, (val))
// A guest call (jal) to <target> from <site>, returning to <fall>: dispatchGuestBranch on the real run; on the copy
// its charge, then the callee's generated routine, which must come back to <fall>.
#define EN_CALL(target, site, fall, Callee)                                                                            \
    do                                                                                                                 \
    {                                                                                                                  \
        if constexpr (kCopy)                                                                                           \
        {                                                                                                              \
            if (stop)                                                                                                  \
                return Exit::Stopped;                                                                                  \
            store();                                                                                                   \
            copyDispatchCharge(deferred);                                                                              \
            rctx->pc = (target);                                                                                       \
            if (Callee::template run<Ram, true>(ram, rctx, runtime, deferred) != Exit::Returned ||                     \
                rctx->pc != (fall))                                                                                    \
                return Exit::Stopped;                                                                                  \
            load();                                                                                                    \
        }                                                                                                              \
        else                                                                                                           \
        {                                                                                                              \
            store();                                                                                                   \
            g_ps2xEeDeferred = deferred;                                                                               \
            const bool ok_ = runtime->dispatchGuestBranch(ram.ram, rctx, (target), (site), (fall),                     \
                                                          PS2Runtime::GuestBranchKind::DirectCall, "JAL");             \
            deferred = g_ps2xEeDeferred;                                                                               \
            if (!ok_)                                                                                                  \
                return Exit::Unwound;                                                                                  \
            load();                                                                                                    \
        }                                                                                                              \
    } while (0)
// A backward branch whose generated code passes <n> to eeCheckpointDue, the context's pc at the loop head.
#define EN_LOOP(n)                                                                                                     \
    do                                                                                                                 \
    {                                                                                                                  \
        if constexpr (kCopy)                                                                                           \
            if (stop)                                                                                                  \
                return Exit::Stopped;                                                                                  \
        const uint64_t next_ = deferred + charge(n);                                                                   \
        if (next_ < g_ps2xEeDeferBudget.load(std::memory_order_relaxed))                                               \
            deferred = next_;                                                                                          \
        else if constexpr (kCopy)                                                                                      \
            deferred = next_, ++g_copySlowEdges;                                                                       \
        else                                                                                                           \
        {                                                                                                              \
            store();                                                                                                   \
            g_ps2xEeDeferred = deferred;                                                                               \
            const bool due_ = runtime->eeCheckpointDue(n);                                                             \
            deferred = g_ps2xEeDeferred;                                                                               \
            if (due_)                                                                                                  \
                return Exit::Unwound;                                                                                  \
            load();                                                                                                    \
        }                                                                                                              \
    } while (0)
#define EN_SIGNAL(e)                                                                                                   \
    [&]                                                                                                                \
    {                                                                                                                  \
        if constexpr (kCopy)                                                                                           \
            stop = true;                                                                                               \
        else                                                                                                           \
        {                                                                                                              \
            EN_EXC_OUT();                                                                                              \
            runtime->SignalException(rctx, (e));                                                                       \
            EN_EXC_IN();                                                                                               \
        }                                                                                                              \
    }()
// A break (the div-by-zero guard before a div): handleBreak raises the cop0 breakpoint exception on the context (epc,
// cause, EXL; pc and in_delay_slot are set again right after it); the copy stops, as for EN_SIGNAL.
#define EN_BREAK()                                                                                                     \
    [&]                                                                                                                \
    {                                                                                                                  \
        if constexpr (kCopy)                                                                                           \
            stop = true;                                                                                               \
        else                                                                                                           \
        {                                                                                                              \
            EN_EXC_OUT();                                                                                              \
            runtime->handleBreak(ram.ram, rctx);                                                                       \
            EN_EXC_IN();                                                                                               \
        }                                                                                                              \
    }()
// A jump to another function (j, a tail call): the real run hands it to dispatchGuestBranch, which charges it, sets
// pc to the target and returns false, so the recompiled function returns and the game's dispatcher runs the target
// (the call chain unwinds like the generated code's); the copy stops there (the real run unwound: not compared).
#define EN_JUMP(target, site)                                                                                          \
    do                                                                                                                 \
    {                                                                                                                  \
        if constexpr (kCopy)                                                                                           \
            return Exit::Stopped;                                                                                      \
        else                                                                                                           \
        {                                                                                                              \
            store();                                                                                                   \
            g_ps2xEeDeferred = deferred;                                                                               \
            const bool ok_ = runtime->dispatchGuestBranch(ram.ram, rctx, (target), (site), 0u,                         \
                                                          PS2Runtime::GuestBranchKind::DirectJump, "J");               \
            deferred = g_ps2xEeDeferred;                                                                               \
            (void)ok_; /* always false for a jump */                                                                   \
            return Exit::Unwound;                                                                                      \
        }                                                                                                              \
    } while (0)
#define EN_SET_ACC(res) (ctx->f_acc = (res))
#define EN_RET()                                                                                                       \
    do                                                                                                                 \
    {                                                                                                                  \
        if constexpr (kCopy)                                                                                           \
            if (stop)                                                                                                  \
                return Exit::Stopped;                                                                                  \
        store();                                                                                                       \
        return Exit::Returned;                                                                                         \
    } while (0)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-label"
#include TOA_EE_NATIVE_GEN
#pragma clang diagnostic pop
#undef EN_INLINE
#undef EN_EXC_OUT
#undef EN_GU32
#undef EN_GS32
#undef EN_GU64
#undef EN_GS64
#undef EN_GVEC
#undef EN_SGS32
#undef EN_SGZE32
#undef EN_SG64
#undef EN_SGVEC
#undef EN_EXC_IN
#undef EN_LOAD_FN
#undef EN_STORE_FN
#undef EN_MEMORY_ACCESS
#undef EN_RD8
#undef EN_FRD8
#undef EN_FRD32
#undef EN_FRD64
#undef EN_FRD128
#undef EN_RD32
#undef EN_RD64
#undef EN_RD128
#undef EN_WR8
#undef EN_WR32
#undef EN_WR64
#undef EN_WR128
#undef EN_CALL
#undef EN_JUMP
#undef EN_SET_ACC
#undef EN_LOOP
#undef EN_SIGNAL
#undef EN_RET

#undef EE_NATIVE_BRANCH
#undef EE_NATIVE_STOP_UNLESS

    enum class Mode
    {
        Off,
        On,
        Verify,
    };
    Mode g_mode = Mode::Off;

    struct Counters // written by the EE thread only; atomic so the exit summary may read them while it still runs
    {
        std::atomic<uint64_t> calls{0}, compared{0}, withoutCycles{0}, skipped{0}, mismatches{0};
    };

    template <class R>
    Counters &counters()
    {
        static Counters c;
        return c;
    }

    // TOA_EE_NATIVE=verify only: one final summary line per bound routine at process exit (the running lines come
    // at the first identical call and every 4096 calls, so a short run would show only the first).
    struct Tracked
    {
        const char *name;
        Counters *counters;
    };
    Tracked g_tracked[16];
    std::atomic<size_t> g_trackedCount{0};

    void printExitSummary()
    {
        const size_t count = g_trackedCount.load(std::memory_order_acquire);
        for (size_t i = 0; i < count; ++i)
        {
            const Counters &n = *g_tracked[i].counters;
            std::fprintf(stderr, "[ee-native] verify %s at exit: %" PRIu64 " calls, %" PRIu64 " identical (%" PRIu64
                         " of them through the scheduler: cycles not compared), %" PRIu64 " not compared (stopped or"
                         " unwound), %" PRIu64 " mismatches\n", g_tracked[i].name, n.calls.load(), n.compared.load(),
                         n.withoutCycles.load(), n.skipped.load(), n.mismatches.load());
        }
        std::fflush(stderr);
    }

    template <class R>
    void track() // install() only, before the EE runs; each routine once
    {
        const size_t count = g_trackedCount.load(std::memory_order_relaxed);
        for (size_t i = 0; i < count; ++i)
            if (g_tracked[i].counters == &counters<R>())
                return;
        if (count >= std::size(g_tracked))
            return;
        g_tracked[count] = {R::kName, &counters<R>()};
        g_trackedCount.store(count + 1, std::memory_order_release);
    }

    // TOA_EE_NATIVE=verify: the routine on a copy, then the recompiled code for real; compare. Where the scheduler
    // took part (the real run called it, or the copy reached a branch that would have), the real run's events may
    // have moved the cycles: then the registers and the RAM are compared if it returned (it did not unwind).
    template <class R>
    void verify(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        Counters &n = counters<R>();
        const auto copy = std::make_unique<R5900Context>();
        std::memcpy(static_cast<void *>(copy.get()), ctx, sizeof(R5900Context));
        ShadowRam ram{rdram, {}};
        uint64_t deferred = g_ps2xEeDeferred;
        const uint64_t cycle = runtime->eeScheduler().currentCycle();
        g_copySlowEdges = 0;
        const Exit exit = R::template run<ShadowRam, true>(ram, copy.get(), runtime, deferred);
        const uint64_t copySlowEdges = g_copySlowEdges; // before the real run: a nested verify (a call) resets it
        R::kRecompiled(rdram, ctx, runtime);
        ++n.calls;
        const bool scheduler = copySlowEdges != 0u || runtime->eeScheduler().currentCycle() != cycle;
        if (exit != Exit::Returned || (scheduler && ctx->pc != copy->pc))
        {
            ++n.skipped; // the copy stopped (not plain RAM ahead), or the real run unwound
            return;
        }
        if (scheduler)
            deferred = g_ps2xEeDeferred;
        char what[160] = {};
        if (std::memcmp(copy.get(), ctx, sizeof(R5900Context)) != 0)
        {
            size_t at = 0;
            const auto *a = reinterpret_cast<const uint8_t *>(copy.get()), *b = reinterpret_cast<const uint8_t *>(ctx);
            while (at < sizeof(R5900Context) && a[at] == b[at])
                ++at;
            at &= ~size_t(3);
            uint32_t wa = 0, wb = 0;
            std::memcpy(&wa, a + at, 4), std::memcpy(&wb, b + at, 4);
            std::snprintf(what, sizeof what, "context byte 0x%zx (not a GPR, pc or branch_pc): native %08x recompiled %08x",
                          at, wa, wb);
            for (int r = 0; r < 32; ++r)
                if (std::memcmp(&copy->r[r], &ctx->r[r], 16) != 0)
                {
                    std::snprintf(what, sizeof what, "r%d native %016" PRIx64 "_%016" PRIx64 " recompiled %016" PRIx64
                                  "_%016" PRIx64, r, getHi(copy.get(), r), getLo(copy.get(), r), getHi(ctx, r),
                                  getLo(ctx, r));
                    break;
                }
            if (copy->pc != ctx->pc)
                std::snprintf(what, sizeof what, "pc native 0x%x recompiled 0x%x", copy->pc, ctx->pc);
            else if (copy->branch_pc != ctx->branch_pc)
                std::snprintf(what, sizeof what, "branch_pc native 0x%x recompiled 0x%x", copy->branch_pc,
                              ctx->branch_pc);
        }
        else if (deferred != g_ps2xEeDeferred)
            std::snprintf(what, sizeof what, "deferred cycles native %" PRIu64 " recompiled %" PRIu64, deferred,
                          g_ps2xEeDeferred);
        else
            for (const auto &[page, bytes] : ram.pages)
                if (std::memcmp(bytes.get(), rdram + (page << 12), 4096) != 0)
                {
                    uint32_t i = 0;
                    while (bytes[i] == rdram[(page << 12) + i])
                        ++i;
                    std::snprintf(what, sizeof what, "RAM 0x%x native 0x%02x recompiled 0x%02x", (page << 12) + i,
                                  bytes[i], rdram[(page << 12) + i]);
                    break;
                }
        if (what[0])
        {
            if (++n.mismatches <= 16u)
                std::fprintf(stderr, "[ee-native] verify %s MISMATCH (a0 0x%x a1 0x%x a2 0x%x): %s\n", R::kName,
                             lo32(getLo(copy.get(), 4)), lo32(getLo(copy.get(), 5)), lo32(getLo(copy.get(), 6)), what);
        }
        else
            ++n.compared, n.withoutCycles += scheduler;
        if (n.compared == 1u || (n.calls & 0xFFFu) == 0u)
            std::fprintf(stderr, "[ee-native] verify %s: %" PRIu64 " calls, %" PRIu64 " identical (%" PRIu64
                         " of them through the scheduler: cycles not compared), %" PRIu64 " not compared (stopped or"
                         " unwound), %" PRIu64 " mismatches\n", R::kName, n.calls.load(), n.compared.load(),
                         n.withoutCycles.load(), n.skipped.load(), n.mismatches.load());
    }

    // The allocator's writers: what is kept of the heap goes before and after each of them runs.
    struct HeapWriter
    {
        uint32_t entry, bytes;
    };
    constexpr HeapWriter kHeapWriters[] = {{TOA_A(0x32B340u), 0x70u}, {TOA_A(0x32B3B0u), 0x80u}, {TOA_A(0x32B430u), 0x30u},
                                           {TOA_A(0x32B460u), 0x80u}, {TOA_A(0x32B4E0u), 0x160u}, {TOA_A(0x32B640u), 0xB0u}};
    PS2Runtime::RecompiledFunction g_heapWriter[std::size(kHeapWriters)] = {};
    template <size_t kIndex>
    void heapWriter(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_heap.valid = false;
        g_heapWriter[kIndex](rdram, ctx, runtime);
        g_heap.valid = false;
    }
    template <size_t kIndex>
    bool bindHeapWriter(PS2Runtime &runtime) // at its entry and at every pc it can be resumed at
    {
        const HeapWriter &w = kHeapWriters[kIndex];
        if (!runtime.hasFunction(w.entry))
            return false;
        const PS2Runtime::RecompiledFunction own = runtime.lookupFunction(w.entry);
        g_heapWriter[kIndex] = own;
        bool bound = true;
        for (uint32_t pc = w.entry; pc < w.entry + w.bytes; pc += 4u)
            if (runtime.hasFunction(pc) && runtime.lookupFunction(pc) == own)
                bound = runtime.replaceFunction(pc, &heapWriter<kIndex>) && bound;
        return bound;
    }
    template <size_t... kIndex>
    bool bindHeapWriters(PS2Runtime &runtime, std::index_sequence<kIndex...>)
    {
        return (bindHeapWriter<kIndex>(runtime) && ...);
    }

    // The bound handler: the routine for calls it takes, the recompiled function otherwise (a resume entry, a pointer
    // outside plain RAM, PS2X_EE_CYCLE_STATS counting every backward branch) and after a stop.
    template <class R>
    void handler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if ((ctx->pc != R::kEntry && !R::resumes(ctx->pc)) || g_ps2xEeCycleStats || !R::admit(ctx)) [[unlikely]]
        {
            R::kRecompiled(rdram, ctx, runtime);
            return;
        }
        if (g_mode == Mode::Verify) [[unlikely]]
        {
            verify<R>(rdram, ctx, runtime);
            return;
        }
        DirectRam ram{rdram};
        uint64_t deferred = g_ps2xEeDeferred;
        const Exit exit = R::template run<DirectRam, false>(ram, ctx, runtime, deferred);
        g_ps2xEeDeferred = deferred;
        if (exit == Exit::Stopped) [[unlikely]]
            R::kRecompiled(rdram, ctx, runtime);
    }
}

void install(PS2Runtime &runtime)
{
    const char *value = std::getenv("TOA_EE_NATIVE");
    const char *field60 = std::getenv("PS2X_FIELD_60");
    const bool field60On = field60 && (std::strcmp(field60, "1") == 0 || std::strcmp(field60, "2") == 0);
    const bool base = value && *value && std::strcmp(value, "0") != 0;
    g_mode = base && std::strcmp(value, "verify") == 0 ? Mode::Verify : Mode::On;
    bool bound = true;
    // The decoder (TOA_EE_NATIVE_LZSS=0: the recompiled one) and the heap check that keeps its lists (TOA_EE_HEAP_KEEP=0).
    const auto wanted = [](const char *name)
    {
        const char *v = std::getenv(name);
        return !(v && std::strcmp(v, "0") == 0);
    };
    if (wanted("TOA_EE_NATIVE_LZSS"))
    {
        bound = runtime.replaceFunction(Lzss::kEntry, &handler<Lzss>);
        for (const uint32_t head : Lzss::kHeads)
            bound = runtime.replaceFunction(head, &handler<Lzss>) && bound;
        if (g_mode == Mode::Verify)
            track<Lzss>();
        const char *tiles = std::getenv("TOA_WM_TILE_KEEP");
        g_tiles.on = !(tiles && std::strcmp(tiles, "0") == 0);
        std::fprintf(stderr, "[ee-native] %s: on%s; the world map's ground files: %s\n", Lzss::kName, bound ? "" : " (NOT all bound)", g_tiles.on ? "kept" : "unpacked every time (TOA_WM_TILE_KEEP=0)");
    }
    if (wanted("TOA_EE_HEAP_KEEP"))
    {
        g_heap.on = bindHeapWriters(runtime, std::make_index_sequence<std::size(kHeapWriters)>{});
        bound = runtime.replaceFunction(Pool32AFE0::kEntry, &handler<Pool32AFE0>);
        if (g_mode == Mode::Verify)
            track<Pool32AFE0>();
        std::fprintf(stderr, "[ee-native] %s: %s\n", Pool32AFE0::kName, g_heap.on && bound ? "keeps its lists between changes" : "NOT all bound, reads every block");
    }
    if (g_mode == Mode::Verify)
        std::atexit(printExitSummary);
    if (!base && !field60On) // the field at 60 ticks turns the collision tests on below (TOA_EE_NATIVE_EXTRA)
        return;
    bound = true;
    if (base)
    {
        bound = runtime.replaceFunction(Memcpy::kEntry, &handler<Memcpy>) &&
                runtime.replaceFunction(Memset::kEntry, &handler<Memset>);
        std::fprintf(stderr, "[ee-native] TOA_EE_NATIVE=%s: %s, %s%s\n", value, Memcpy::kName, Memset::kName,
                     bound ? "" : " (NOT all bound)");
        const bool verifying = g_mode == Mode::Verify;
        if (verifying)
        {
            track<Memcpy>(), track<Memset>();
        }
        // TOA_EE_NATIVE_SKIN=1 (default off): the bone palette sub_0011FE80, generated from the recompiled code.
        const char *skin = std::getenv("TOA_EE_NATIVE_SKIN");
        const char *fastPath = std::getenv("PS2X_EE_DISPATCH_FASTPATH");
        g_dispatchFastPath = !(fastPath && *fastPath == '0');
        if (skin && *skin && std::strcmp(skin, "0") != 0)
        {
            const bool skinBound = runtime.replaceFunction(Skin11FE80::kEntry, &handler<Skin11FE80>);
            if (verifying)
                track<Skin11FE80>();
            std::fprintf(stderr, "[ee-native] TOA_EE_NATIVE_SKIN=%s: %s%s\n", skin, Skin11FE80::kName,
                         skinBound ? "" : " (NOT bound)");
        }
        // TOA_EE_NATIVE_COLL=1 (default off): the collision query sub_0022D2E0, generated from the recompiled code, at
        // its entry and its resume entries (a call that unwound, e.g. the j tail call in sub_002930C0, goes on natively).
        const char *coll = std::getenv("TOA_EE_NATIVE_COLL");
        if (coll && *coll && std::strcmp(coll, "0") != 0)
        {
            bool collBound = true;
            for (const uint32_t e : Coll22D2E0::kEntries)
                collBound = runtime.replaceFunction(e, &handler<Coll22D2E0>) && collBound;
            if (verifying)
                track<Coll22D2E0>();
            std::fprintf(stderr, "[ee-native] TOA_EE_NATIVE_COLL=%s: %s%s\n", coll, Coll22D2E0::kName,
                         collBound ? "" : " (NOT bound)");
        }
        // TOA_EE_NATIVE_ADPCM=1 (default off): the ADPCM block decoder sub_001DACD0, generated from the recompiled code,
        // at its entry and its resume entries (where a scheduler stop in one of its loops goes on).
        const char *adpcm = std::getenv("TOA_EE_NATIVE_ADPCM");
        if (adpcm && *adpcm && std::strcmp(adpcm, "0") != 0)
        {
            bool adpcmBound = true;
            for (const uint32_t e : Adpcm1DACD0::kEntries)
                adpcmBound = runtime.replaceFunction(e, &handler<Adpcm1DACD0>) && adpcmBound;
            if (verifying)
                track<Adpcm1DACD0>();
            std::fprintf(stderr, "[ee-native] TOA_EE_NATIVE_ADPCM=%s: %s%s\n", adpcm, Adpcm1DACD0::kName,
                         adpcmBound ? "" : " (NOT bound)");
        }
    }
    const bool verifying = g_mode == Mode::Verify;
    // TOA_EE_NATIVE_RAY: the rays the characters and the camera send into the map, up to 1.5 ms of a tick in Engeve. On by
    // default with the field at 60 ticks, 0 turns it off.
    const char *ray = std::getenv("TOA_EE_NATIVE_RAY");
    if ((!ray || !*ray) && field60On)
        ray = "1 (PS2X_FIELD_60)";
    if (ray && *ray && std::strcmp(ray, "0") != 0)
    {
        bool rayBound = runtime.replaceFunction(Coll22CC40::kEntry, &handler<Coll22CC40>);
        for (const uint32_t pc : Coll22CC40::kResumes)
            rayBound = runtime.replaceFunction(pc, &handler<Coll22CC40>) && rayBound;
        if (verifying)
            track<Coll22CC40>();
        std::fprintf(stderr, "[ee-native] TOA_EE_NATIVE_RAY=%s: %s%s\n", ray, Coll22CC40::kName, rayBound ? "" : " (NOT bound)");
    }
    // TOA_EE_NATIVE_SAME: the ground shadows' search for triangles they already have. On by default with the field at 60
    // ticks, 0 turns it off.
    const char *same = std::getenv("TOA_EE_NATIVE_SAME");
    if ((!same || !*same) && field60On)
        same = "1 (PS2X_FIELD_60)";
    if (same && *same && std::strcmp(same, "0") != 0)
    {
        const bool sameBound = runtime.replaceFunction(Same22C1E0::kEntry, &handler<Same22C1E0>);
        if (verifying)
            track<Same22C1E0>();
        std::fprintf(stderr, "[ee-native] TOA_EE_NATIVE_SAME=%s: %s%s\n", same, Same22C1E0::kName, sameBound ? "" : " (NOT bound)");
    }
    // TOA_EE_NATIVE_GAP: the distance between two segments, for the characters and the ships at the walls and the ground. On by
    // default with the field at 60 ticks, 0 turns it off.
    const char *gap = std::getenv("TOA_EE_NATIVE_GAP");
    if ((!gap || !*gap) && field60On)
        gap = "1 (PS2X_FIELD_60)";
    if (gap && *gap && std::strcmp(gap, "0") != 0)
    {
        const bool gapBound = runtime.replaceFunction(Gap292250::kEntry, &handler<Gap292250>);
        if (verifying)
            track<Gap292250>();
        std::fprintf(stderr, "[ee-native] TOA_EE_NATIVE_GAP=%s: %s%s\n", gap, Gap292250::kName, gapBound ? "" : " (NOT bound)");
    }
    // TOA_EE_NATIVE_EXTRA=1 (default off): also the heap check and the collision tests. With the field at 60 ticks
    // (PS2X_FIELD_60=1|2) on by default: the collision tests are hot there (warehouse 461: ~8 % of the EE);
    // TOA_EE_NATIVE_EXTRA=0 turns them off again.
    const char *extra = std::getenv("TOA_EE_NATIVE_EXTRA");
    if ((!extra || !*extra) && field60On)
        extra = "1 (PS2X_FIELD_60)";
    if (!extra || !*extra || std::strcmp(extra, "0") == 0)
        return;
    bound = runtime.replaceFunction(Pool32AFE0::kEntry, &handler<Pool32AFE0>) &&
            runtime.replaceFunction(Coll291F80::kEntry, &handler<Coll291F80>) &&
            runtime.replaceFunction(Coll292150::kEntry, &handler<Coll292150>);
    if (verifying)
        track<Pool32AFE0>(), track<Coll291F80>(), track<Coll292150>();
    std::fprintf(stderr, "[ee-native] TOA_EE_NATIVE_EXTRA=%s: %s, %s, %s%s\n", extra, Pool32AFE0::kName,
                 Coll291F80::kName, Coll292150::kName, bound ? "" : " (NOT all bound)");
}
}
