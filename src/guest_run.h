#pragma once
// A small coroutine that calls the game's own functions one after another from a wrapped one, as in sound_menu.cpp: its frame is
// on the guest stack, so a save state made in the middle goes on, and its return address `resume` is a code address without a
// function table entry of its own. The steps are made again from the frame: decide from guest memory only, and always make
// the same number of them.
#include "extras_page.h"

#include "ps2_error_stop.h"
#include "ps2_runtime_macros.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <utility>

namespace toa::guest_run
{
    using extras_menu::page::Run;

    enum Field : uint32_t
    {
        kMagic = 0u, kKind = 4u, kStep = 8u, kRa = 0xCu, kSerial = 0x10u, kSp = 0x14u, kResult = 0x18u /* $v0 at the end */,
        kValue = 0x1Cu /* $v0 of the last call */, kArg = 0x20u /* four */, kOwn = 0x30u /* the module's */,
    };

    struct Runner
    {
        uint32_t resume, magic, size; // size: of the frame, a multiple of 16
        void (*build)(Run &);
        const char *name;
        Run run{};
        uint32_t serial = 0u;

        // The wrapped function `entry` begins, and not as a step of ours.
        [[nodiscard]] bool entered(const R5900Context *ctx, uint32_t entry) const { return ctx->pc == entry && GPR_U32(ctx, 31) != resume; }

        void start(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t kind, std::initializer_list<uint32_t> args)
        {
            using namespace extras_menu::page;
            const uint32_t sp = GPR_U32(ctx, 29), f = (sp - size) & ~15u;
            std::memset(g_ram + (f & kRamMask), 0, size);
            wr(f + kKind, kind);
            wr(f + kRa, GPR_U32(ctx, 31));
            wr(f + kSerial, ++serial);
            wr(f + kSp, sp);
            uint32_t at = f + kArg;
            for (const uint32_t a : args)
                wr(at, a), at += 4u;
            wr(f, magic);
            SET_GPR_U32(ctx, 29, f);
            go(rdram, ctx, runtime);
        }
        void resumed(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            using namespace extras_menu::page;
            const uint32_t f = GPR_U32(ctx, 29);
            if (rd(f) != magic)
            {
                std::fprintf(stderr, "[%s] resume without a frame (sp 0x%08X): the game cannot go on\n", name, f);
                ps2x::stopOnError(*runtime);
                return;
            }
            wr(f + kValue, GPR_U32(ctx, 2));
            go(rdram, ctx, runtime);
        }

    private:
        void go(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            using namespace extras_menu::page;
            const uint32_t f = GPR_U32(ctx, 29);
            for (;;)
            {
                if (run.frame != f || run.serial != rd(f + kSerial))
                {
                    Run made{f, rd(f + kSerial), {}};
                    build(made);
                    run = std::move(made);
                }
                const uint32_t step = rd(f + kStep);
                if (step >= run.steps.size())
                    break;
                wr(f + kStep, step + 1u);
                const Call c = run.steps[step]();
                if (c.target == 0u)
                    continue;
                for (int i = 0; i < 8; ++i)
                    SET_GPR_U32(ctx, 4 + i, c.a[static_cast<size_t>(i)]);
                for (size_t i = 0u; i < c.f.size(); ++i)
                    ctx->f[12u + i] = c.f[i];
                SET_GPR_U32(ctx, 31, resume);
                if (!runtime->dispatchGuestBranch(rdram, ctx, c.target, resume - 8u, resume, PS2Runtime::GuestBranchKind::DirectCall, "JAL"))
                    return; // the scheduler goes on; the call comes back to `resume`
                wr(f + kValue, GPR_U32(ctx, 2));
            }
            const uint32_t ra = rd(f + kRa);
            wr(f, 0u);
            SET_GPR_U32(ctx, 2, rd(f + kResult));
            SET_GPR_U32(ctx, 31, ra);
            SET_GPR_U32(ctx, 29, rd(f + kSp));
            run = {};
            ctx->pc = ra;
        }
    };
}
