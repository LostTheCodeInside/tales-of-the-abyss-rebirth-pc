// h1 (finding 021 on the native renderer, gs_native_frame_rate.h): PS2X_FRAME_RATE=120|144|240|unlocked with the
// native back end. The outer GS front end sends this wrapper the raw GIF stream (WantsRawGif). The wrapper holds
// each game frame in src/render/interp until the vsync that shows it and sends the passes through a GS front end of
// its own (an isolated GS object) into the native back end; each pass is presented on the host window.
//
// - M3: each present's t comes from the time it reaches the screen (a grid of presents a period apart that runs on
//   from window to window; the present whose t reaches 1 is the real pass).
// - D1: the match stops at PS2X_FRAME_RATE_MATCH_BUDGET_MS (4 ms) inside the interpolator.
// - D2: frames that cannot get their in-between images (cost, matching, the game thread waiting) put the wrapper on
//   the 60 path: the GIF data goes straight to the inner GS and one present per field, as with the knob off; probes
//   (watched first through a parse that sends nothing) bring it back.
// - Holds end as soon as the game thread waits for the GS thread (the threaded back end's wait probe): the EE<->GS
//   overlap is never blocked. Without the threaded back end (no probe) there are no in-between images.
// Only while the native back end presents itself (the host window attached); otherwise the main loop presents as
// with the knob off and the GIF data goes straight through.

#include "gs_native_frame_rate.h"
#include "live_knobs.h"
#include "runtime/gs/gs_flip_hold.h"
#include "runtime/gs/gs_live_backend.h"
#include "runtime/gs/present_stats.h" // logOn(): PS2X_PRESENT_LOG

#include "interp/gif_interp.h"
#include "interp/interp_budget.h"
#include "native_frame_timing.h"
#include "thread_cpu.h"
#include "warp_show_link.h"
#include "gs_tex_share.h" // sharpentry-1226: paceFrameCost
#include "ps2_host_backend.h"
#include "runtime/gs/gs_backend_state.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_fast_forward.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

namespace toa::interp
{
void SetPictureOnly(bool on); // gif_interp.cpp (nft-warp): no matching, no patching; the cut test uses the draw states only
}

#if defined(_WIN32)
#include <windows.h>
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
#endif

// gs_frontend.cpp: asks the outer GS front end for cooked batches (true) or the raw GIF stream (false), see PS2X_FRAME_RATE_COOKED60.
void ps2xGsRequestCooked(bool cooked);
// gs_frontend.cpp: asks the outer GS front end for the field's vsync tick in order before each VSync (marker kind 4).
void ps2xGsRequestVsyncTicks(bool on);

namespace toa::render
{
    namespace
    {
        // The two register sets are cast to each other: same layout, field by field.
        static_assert(sizeof(toa::interp::VSyncRegs) == sizeof(GSVSyncRegs), "toa::interp::VSyncRegs must match GSVSyncRegs");
        static_assert(std::is_standard_layout_v<toa::interp::VSyncRegs> && std::is_standard_layout_v<GSVSyncRegs>,
                      "VSyncRegs and GSVSyncRegs must be standard layout");
        static_assert(offsetof(toa::interp::VSyncRegs, regset1) == offsetof(GSVSyncRegs, regset1) &&
                          offsetof(toa::interp::VSyncRegs, csr) == offsetof(GSVSyncRegs, csr) &&
                          offsetof(toa::interp::VSyncRegs, imr) == offsetof(GSVSyncRegs, imr) &&
                          offsetof(toa::interp::VSyncRegs, busdir) == offsetof(GSVSyncRegs, busdir) &&
                          offsetof(toa::interp::VSyncRegs, siglblid) == offsetof(GSVSyncRegs, siglblid),
                      "toa::interp::VSyncRegs fields must sit where GSVSyncRegs has them");

        constexpr uint32_t kUnlocked = 1000u;
        constexpr double kFieldMs = 1000.0 / 59.94;
        thread_local int t_nested = 0;

        int envInt(const char *name, int fallback)
        {
            const char *value = std::getenv(name);
            return (value && *value) ? std::atoi(value) : fallback;
        }

        // guard-1222: 1 = a wait for our own pacing in the show queue counts as a blocked present for the present guard (interp_budget.h), as before.
        bool presentGuardRoom()
        {
            static const bool on = envInt("PS2X_PRESENT_GUARD_ROOM", 0) != 0;
            return on;
        }

        // guard2-1222: how much of a present of this thread was a wait for our own pacing (0 without the show thread).
        struct PaceWait
        {
            double from = toa::render::warpShowPaceWaitMs();
            double ms() const { return presentGuardRoom() ? 0.0 : std::max(0.0, toa::render::warpShowPaceWaitMs() - from); }
        };

        double msNow()
        {
            return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
        }

#if defined(_WIN32)
        // The thread's high resolution waitable timer (null where there is none); one per thread, shared by both sleeps below.
        HANDLE paceTimer()
        {
            static thread_local HANDLE timer =
                CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
            return timer;
        }
#endif

        // About 1 ms (a plain Sleep(1) can take 15.6 ms on Windows: a high resolution waitable timer where there is one).
        void sleepAboutMs()
        {
#if defined(_WIN32)
            const HANDLE timer = paceTimer();
            if (timer)
            {
                LARGE_INTEGER due;
                due.QuadPart = -10000; // 1 ms, relative, in 100 ns units
                if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE) && WaitForSingleObject(timer, 100) == WAIT_OBJECT_0)
                    return;
            }
            Sleep(1);
#else
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
#endif
        }

        // pace-lite-1220: sleep about `ms` (under 2 ms) on the high resolution waitable timer; no timer: a yield (the old spin step).
        void sleepUnderMs(double ms)
        {
#if defined(_WIN32)
            const HANDLE timer = paceTimer();
            if (timer && ms > 0.05)
            {
                LARGE_INTEGER due;
                due.QuadPart = -static_cast<LONGLONG>(ms * 10000.0); // relative, in 100 ns units
                if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE) && WaitForSingleObject(timer, 100) == WAIT_OBJECT_0)
                    return;
            }
            std::this_thread::yield();
#else
            if (ms > 0.05)
                std::this_thread::sleep_for(std::chrono::duration<double, std::milli>(ms));
            else
                std::this_thread::yield();
#endif
        }

        // D1: the match budget (PS2X_FRAME_RATE_MATCH_BUDGET_MS, (0, 100], default 4).
        // nft-warp test knob (default off): every in-between slot shows the warp, with no D2 bypass, observe, gpu fit,
        // cost check or CPU match budget in the way (timing the warp's GPU cost; not a play setting). Implies PS2X_FRAME_RATE_WARP=1.
        bool warpForce()
        {
            static const bool on = envInt("PS2X_FRAME_RATE_WARP_FORCE", 0) != 0;
            return on;
        }

        // nft-warp phase 3 (PS2X_FRAME_RATE_WARP_DIRECT=1, test; with WARP=1 or WARP_FORCE=1): the warp without the interpolator. The raw stream goes
        // straight to the native back end as on the 60 path (cooked when PS2X_FRAME_RATE_COOKED60=1), so the GS thread parses nothing for it; a new
        // real frame is the one whose displayed buffer changed at the vsync. Needs a device that can warp (WarpSupported): else the 60 path.
        bool warpDirect()
        {
            static const bool on = envInt("PS2X_FRAME_RATE_WARP_DIRECT", 0) != 0 && (envInt("PS2X_FRAME_RATE_WARP", 0) != 0 || warpForce());
            return on;
        }

        double matchBudgetMs()
        {
            static const double ms = []
            {
                if (warpForce())
                    return 100.0;
                const char *v = std::getenv("PS2X_FRAME_RATE_MATCH_BUDGET_MS");
                const double d = (v && *v) ? std::atof(v) : 4.0;
                return d > 0.0 && d <= 100.0 ? d : 4.0;
            }();
            return ms;
        }

        // PS2X_FRAME_RATE_SIM=1 (tests): t from the field count. The match then runs to its end (no wall-clock
        // budget), so the in-between images and D2's choices do not depend on how fast the host is: two runs give the
        // same images.
        bool simClock()
        {
            static const bool on = envInt("PS2X_FRAME_RATE_SIM", 0) != 0;
            return on;
        }
        double interpBudgetMs() { return simClock() ? 0.0 : matchBudgetMs(); }

        // PS2X_FRAME_RATE_OBSERVE_MEDIAN=1 (measurement, default off): the observe probe judges the median match time of
        // its matched frames against the soft limit instead of each frame.
        bool observeMedian()
        {
            static const bool on = envInt("PS2X_FRAME_RATE_OBSERVE_MEDIAN", 0) != 0;
            return on;
        }

        // D2 tests: PS2X_FRAME_RATE_PROBE_AT=<field> (a probe that first field), PS2X_FRAME_RATE_FLUSH_PRESENT=0 (a
        // flushed frame without a new frame is not presented), PS2X_FRAME_RATE_BYPASS_LOG=1 (entries and probes logged).
        struct BypassTest
        {
            uint64_t probeAt = 0;
            bool flushPresent = true;
            bool log = false;
            uint32_t cookFlip = 0;   // PS2X_FRAME_RATE_COOK_FLIP=N (tests): with COOKED60 on the 60 path the stream flips cooked <-> raw every N fields
            double gpuFieldMs = 0.0; // PS2X_FRAME_RATE_TEST_GPU_MS (tests): the 60 path's GPU ms per field taken as this (a light scene on a slow GPU)
        };
        const BypassTest &bypassTest()
        {
            static const BypassTest test = []
            {
                BypassTest t;
                if (const char *v = std::getenv("PS2X_FRAME_RATE_PROBE_AT"); v && *v)
                    t.probeAt = std::strtoull(v, nullptr, 0);
                t.flushPresent = envInt("PS2X_FRAME_RATE_FLUSH_PRESENT", 1) != 0;
                t.log = envInt("PS2X_FRAME_RATE_BYPASS_LOG", 0) != 0;
                t.cookFlip = static_cast<uint32_t>(envInt("PS2X_FRAME_RATE_COOK_FLIP", 0));
                if (const char *v = std::getenv("PS2X_FRAME_RATE_TEST_GPU_MS"); v && *v)
                    t.gpuFieldMs = std::strtod(v, nullptr);
                return t;
            }();
            return test;
        }

        // PS2X_FRAME_RATE_COOKED60=1 (plan A, default off): while D2 holds the 60 path the outer GS front end builds the batches
        // (the normal native path, on the GIF thread) instead of sending the raw GIF stream the inner front end would parse a
        // second time on the GS thread (nftr0h: plaza at the 144 setting, GS thread 91 % against 73 % at 60).
        bool cooked60()
        {
            static const bool on = envInt("PS2X_FRAME_RATE_COOKED60", 0) != 0;
            return on;
        }

        // The marker packets of gs_frontend.cpp: 16 bytes, a GIF tag with NLOOP 0 and EOP, the magic in bits 16..45, the kind in
        // the top byte of the REGS word (1: batches from here on, 2: the raw stream from here on, 3: the field's GIF bytes,
        // 4: the field's vsync tick, only when asked for).
        constexpr uint32_t kCookMagic = 0x1C0FFEE5u & 0x3FFFFFFFu;
        bool cookMarker(const uint8_t *data, uint32_t size, uint8_t &kind, uint64_t &payload)
        {
            if (size != 16u)
                return false;
            uint64_t lo, hi;
            std::memcpy(&lo, data, 8);
            std::memcpy(&hi, data + 8, 8);
            if (lo != ((uint64_t{1} << 15) | (uint64_t{kCookMagic} << 16)))
                return false;
            kind = static_cast<uint8_t>(hi >> 56);
            payload = hi & 0x00FFFFFFFFFFFFFFull;
            return kind >= 1u && kind <= 4u;
        }

        // D2: a probe is watched first (PS2X_FRAME_RATE_OBSERVE=0: straight to the real probe).
        bool observeOn()
        {
            static const bool on = envInt("PS2X_FRAME_RATE_OBSERVE", 1) != 0;
            return on;
        }

        // The display registers of a vsync (regset1: PMODE 0, SMODE2 2, DISPFB1 7, DISPLAY1 8, DISPFB2 9, DISPLAY2 10,
        // BGCOLOR 14), the only ones the native back end's present reads.
        // vsyncTick: the field's tick from the front end's marker (kind 4, asked for only with PS2X_SCREENSHOT_FIELDS, so the
        // inner back end's screenshots fire above 60 too, or PS2X_NATIVE_TEX_UPSCALE=esrgan, for the item picture), else 0.
        GSPresentationRequest requestOf(const GSVSyncRegs &regs, uint64_t vsyncTick)
        {
            GSPresentationRequest r{};
            r.vsyncTick = vsyncTick;
            r.pmode = regs.regset1[0];
            r.smode2 = regs.regset1[2];
            r.dispfb1 = regs.regset1[7];
            r.display1 = regs.regset1[8];
            r.dispfb2 = regs.regset1[9];
            r.display2 = regs.regset1[10];
            r.bgcolor = regs.regset1[14];
            return r;
        }

        // The back end makeGsBackend gives the inner GS object while it is made (GS::GS); replaced at once.
        class NullBackend final : public GSRasterBackend
        {
        public:
            void Initialize(uint8_t *, uint32_t) override {}
            void Reset() override {}
            void Submit(const GSPrimitiveBatch &) override {}
            void LoadClut(const GSTex0Reg &, const GSTexClutReg &) override {}
            void BeginTransfer(const GSTransferCommand &) override {}
            void UploadImage(const uint8_t *, uint32_t) override {}
            void Flush() override {}
            void TextureFlush() override {}
            void Sync(GSSyncReason) override {}
            PresentationFrame Present(const GSPresentationRequest &) override { return {}; }
            bool ClearFramebuffer(const GSContext &, uint32_t) override { return false; }
            uint32_t ConsumeLocalToHostBytes(uint8_t *, uint32_t) override { return 0u; }
            uint32_t ReadVram(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) const override { return 0u; }
            void WriteVram(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) override {}
            void SnapshotVram(std::vector<uint8_t> &out) const override { out.clear(); }
            GSTransferSnapshot GetTransferSnapshot() const override { return {}; }
        };

        // The inner GS object's back end: the native one, not owned. quiet: the inner object's own set-up and resets
        // stay away from it (the wrapper initializes it once); dropClut: the state-load register replay's TEX0 does
        // not reload the CLUT (the native back end imported the state's).
        class Adapter final : public GSRasterBackend
        {
        public:
            explicit Adapter(GSRasterBackend &native) : m_native(native) {}
            bool quiet = false;
            bool dropClut = false;

            void Initialize(uint8_t *vram, uint32_t size) override
            {
                if (!quiet)
                    m_native.Initialize(vram, size);
            }
            void Reset() override
            {
                if (!quiet)
                    m_native.Reset();
            }
            void Submit(const GSPrimitiveBatch &batch) override { m_native.Submit(batch); }
            bool WantsSpans() const override { return m_native.WantsSpans(); } // gscost-1219 lever 1
            void SubmitSpan(const GSDrawState &s, const GSVertex *v, uint32_t n, uint8_t vc) override { m_native.SubmitSpan(s, v, n, vc); }
            void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) override
            {
                if (!dropClut)
                    m_native.LoadClut(tex0, texclut);
            }
            void BeginTransfer(const GSTransferCommand &command) override { m_native.BeginTransfer(command); }
            void UploadImage(const uint8_t *data, uint32_t size) override { m_native.UploadImage(data, size); }
            void Flush() override
            {
                if (!quiet)
                    m_native.Flush();
            }
            void TextureFlush() override { m_native.TextureFlush(); }
            void Sync(GSSyncReason reason) override
            {
                if (!quiet)
                    m_native.Sync(reason);
            }
            PresentationFrame Present(const GSPresentationRequest &) override { return {}; } // the wrapper presents
            bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override { return m_native.ClearFramebuffer(context, rgba); }
            uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override
            {
                return m_native.ConsumeLocalToHostBytes(dst, maxBytes);
            }
            uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override
            {
                return m_native.ReadVram(psm, base, bw, x, y);
            }
            void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override
            {
                m_native.WriteVram(psm, base, bw, x, y, value);
            }
            void SnapshotVram(std::vector<uint8_t> &out) const override
            {
                if (quiet)
                    out.clear(); // setRasterBackend's hand-off: the inner object has no VRAM yet
                else
                    m_native.SnapshotVram(out);
            }
            GSTransferSnapshot GetTransferSnapshot() const override { return m_native.GetTransferSnapshot(); }

        private:
            GSRasterBackend &m_native;
        };

        // D2 observe probe: parsed by an interpolator, nothing sent.
        struct DropSink final : toa::interp::Sink
        {
            void Gif(const uint8_t *, uint32_t) override {}
            void VSync(const toa::interp::VSyncRegs &, bool, float) override {}
        };

        bool parkLagOn();
        class FrameRateBackend final : public GSRasterBackend, public GSBackendStateAccess, public GSLiveBackend
        {
        public:
            FrameRateBackend(std::unique_ptr<GSRasterBackend> native, NativeFrameSink &sink)
                : m_native(std::move(native)), m_sink(sink), m_adapter(*m_native), m_interpSink(*this)
            {
                // The inner back end's screenshots and the esrgan item picture (the renderer's guest tick: which field's picture
                // update a draw belongs to) need the field's tick (marker kind 4); at 60 the front end's request carries it.
                const char *texUpscale = std::getenv("PS2X_NATIVE_TEX_UPSCALE");
                if (std::getenv("PS2X_SCREENSHOT_FIELDS") != nullptr || (texUpscale && std::string(texUpscale) == "esrgan"))
                    ps2xGsRequestVsyncTicks(true);
            }

            ~FrameRateBackend() override
            {
                m_interp.reset();
                m_obs.interp.reset();
                if (m_inner)
                {
                    m_adapter.quiet = true;
                    if (m_isolated)
                        m_inner->setIsolated(false);
                    m_inner.reset();
                }
                m_native.reset();
                if (m_c.tlog)
                    std::fclose(m_c.tlog); // the rows since the last flush
            }

            // ---- set-up ----
            void Initialize(uint8_t *vram, uint32_t size) override
            {
                // The inner GS object and the native back end share a VRAM copy of their own (the outer front end
                // keeps its own; a state's VRAM comes in here). What the interpolator holds is dropped: it belongs
                // to the VRAM before this one.
                m_interp.reset();
                m_obs.interp.reset();
                const bool resized = m_vram.size() != size;
                if (resized)
                    m_vram.assign(size, 0u);
                if (vram && size)
                    std::memcpy(m_vram.data(), vram, size);
                uint8_t *mine = m_vram.empty() ? nullptr : m_vram.data();
                m_adapter.quiet = true;
                if (!m_inner)
                {
                    ++t_nested; // GS::GS asks the runtime's factory for a back end: frameRatePlaceholder()
                    m_inner = std::make_unique<GS>();
                    --t_nested;
                    m_isolated = m_inner->setIsolated(true);
                    if (!m_isolated)
                        std::fprintf(stderr, "[gs] native frame rate: no isolated GS slot left, the inner GS shares the registers\n");
                    m_inner->setRasterBackend(std::make_unique<AdapterRef>(m_adapter));
                    m_inner->init(mine, size, nullptr);
                }
                else if (resized)
                    m_inner->init(mine, size, nullptr);
                else
                    m_inner->reset(); // a state load: the register replay follows (ps2_save_state.cpp)
                m_adapter.quiet = false;
                m_native->Initialize(mine, size);
                InterpRestart();
            }

            void Reset() override
            {
                InterpFlush();
                if (m_inner)
                    m_inner->reset(); // the native back end gets Flush, Sync(Reset) and Reset from it, as from the outer one
            }

            // ---- the raw GIF stream ----
            bool WantsRawGif() const override { return true; } // asked before Initialize (GS::init)
            // gc-play-1126: DISPFB1/2 may travel in band (PS2X_GS_FLIP_INBAND bit 2); GS::vblank applies them before the VSync.
            ps2x::gsdisp::RawVsyncDisplay m_rawVsyncDisplay;

            void RawGif(const uint8_t *data, uint32_t sizeBytes) override
            {
                if (sizeBytes < 16u || !m_inner)
                    return;
                if (uint8_t kind = 0; sizeBytes == 16u)
                {
                    uint64_t payload = 0;
                    if (cookMarker(data, sizeBytes, kind, payload))
                    {
                        static uint32_t logged = 0u;
                        if (bypassTest().log && kind <= 2u && logged < 12u)
                            std::fprintf(stderr, "[gs] native plan A: marker %u (outer front end %s) at field %llu\n", kind,
                                         kind == 1u ? "cooked" : "raw", static_cast<unsigned long long>(m_fields)), ++logged;
                        if (kind == 1u)
                            m_cooked = true; // batches from here on (Submit, LoadClut, ... below)
                        else if (kind == 2u)
                        {
                            m_cooked = false;
                            m_replay = true; // the register replay (raw bytes) follows: the inner object catches up, no CLUT reload
                        }
                        else if (kind == 4u)
                            m_shotTick.store(payload, std::memory_order_relaxed); // the field's tick (before its VSync)
                        else
                            m_bp.fieldBytes += payload; // the field's GIF bytes (cooked): the cost estimates keep their unit
                        return;
                    }
                }
                const uint32_t qwc = sizeBytes / 16u;
                if (m_replay)
                {
                    // The state load's register replay (one A+D packet): seen by the interpolator's register shadow
                    // and sent now, its TEX0 without a CLUT load.
                    m_replay = false;
                    m_adapter.dropClut = true;
                    if (live())
                    {
                        m_interp->Gif(data, qwc);
                        m_interp->Flush();
                    }
                    else
                        m_inner->processGIFPacket(data, qwc * 16u);
                    m_adapter.dropClut = false;
                    return;
                }
                if (live())
                    m_interp->Gif(data, qwc); // held up to the vsync that shows its frame
                else
                {
                    m_inner->processGIFPacket(data, qwc * 16u);
                    if (m_obs.interp)
                    {
                        const double t0 = msNow();
                        m_obs.interp->Gif(data, qwc); // D2 observe probe: parsed, never sent
                        m_obs.gifMaxMs = std::max(m_obs.gifMaxMs, msNow() - t0);
                    }
                }
                m_bp.fieldBytes += sizeBytes;
            }

            void VSync(const GSVSyncRegs &regs) override;
            void GsReset() override
            {
                InterpRestart();
                m_native->GsReset();
            }

            // ---- calls the outer front end makes in raw mode ----
            // (With PS2X_FRAME_RATE_COOKED60 the outer front end sends batches between the markers 1 and 2: m_cooked, they go to
            // the native back end as the inner front end's calls do.)
            void Submit(const GSPrimitiveBatch &batch) override
            {
                if (m_cooked)
                    m_native->Submit(batch);
            }
            void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) override
            {
                if (m_cooked)
                    m_native->LoadClut(tex0, texclut);
            }
            void BeginTransfer(const GSTransferCommand &command) override
            {
                if (m_cooked)
                    m_native->BeginTransfer(command);
            }
            void UploadImage(const uint8_t *data, uint32_t size) override
            {
                if (m_cooked)
                    m_native->UploadImage(data, size);
            }
            void TextureFlush() override
            {
                if (m_cooked)
                    m_native->TextureFlush();
            }
            void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override
            {
                if (m_cooked)
                    m_native->WriteVram(psm, base, bw, x, y, value);
            }
            bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override
            {
                return m_cooked ? m_native->ClearFramebuffer(context, rgba) : false; // raw: the clear packet follows
            }
            void Flush() override { m_native->Flush(); }
            void Sync(GSSyncReason reason) override
            {
                switch (reason)
                {
                case GSSyncReason::Reset:
                case GSSyncReason::DebugReadback:
                    InterpFlush();
                    m_native->Sync(reason);
                    break;
                case GSSyncReason::LocalToHost:
                    InterpFlush(); // the inner front end syncs the native back end itself when it runs the transfer
                    if (m_cooked)
                        m_native->Sync(reason);
                    break;
                case GSSyncReason::Presentation:
                    if (!m_native->PresentsItself())
                        m_native->Sync(reason);
                    break;
                default: // Finish: the inner front end's own (batches from the outer front end: the native back end's)
                    if (m_cooked)
                        m_native->Sync(reason);
                    break;
                }
            }

            // Without the host window the main loop presents (latchHostPresentationFrame), as with the knob off.
            PresentationFrame Present(const GSPresentationRequest &request) override
            {
                if (m_native->PresentsItself())
                    return {};
                InterpFlush();
                return m_native->Present(request);
            }

            uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override
            {
                InterpFlush();
                return m_native->ConsumeLocalToHostBytes(dst, maxBytes);
            }
            uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override
            {
                InterpFlush();
                return m_native->ReadVram(psm, base, bw, x, y);
            }
            void SnapshotVram(std::vector<uint8_t> &out) const override
            {
                InterpFlush();
                m_native->SnapshotVram(out);
            }
            GSTransferSnapshot GetTransferSnapshot() const override
            {
                InterpFlush();
                return m_native->GetTransferSnapshot();
            }

            bool ExportState(GSBackendState &out) override
            {
                InterpFlush();
                auto *access = dynamic_cast<GSBackendStateAccess *>(m_native.get());
                return access && access->ExportState(out);
            }
            bool ImportState(const GSBackendState &state) override
            {
                auto *access = dynamic_cast<GSBackendStateAccess *>(m_native.get());
                const bool ok = access && access->ImportState(state);
                m_replay = true; // ps2_save_state.cpp sends the register replay next (raw GIF back ends)
                return ok;
            }

            bool CanPresent() const override { return m_native->CanPresent(); }
            bool AttachPresentWindow(const HostNativeWindow &window) override { return m_native->AttachPresentWindow(window); }
            void DetachPresentWindow() override { m_native->DetachPresentWindow(); }
            bool PresentsItself() const override { return m_native->PresentsItself(); }
            bool RepresentLast() override
            {
                auto *live = dynamic_cast<GSLiveBackend *>(m_native.get());
                return live && live->RepresentLast();
            }
            bool LiveSetting(const char *key, int value) override
            {
                auto *live = dynamic_cast<GSLiveBackend *>(m_native.get());
                return live && live->LiveSetting(key, value);
            }
            void WaitPresentSlot() override { m_native->WaitPresentSlot(); }
            bool PresentSlotFree() override { return m_native->PresentSlotFree(); }
            bool SetFrameRateWaitProbe(std::function<bool()> probe) override
            {
                m_waitProbe = std::move(probe);
                return static_cast<bool>(m_waitProbe);
            }
            void SetFrameRateBehindProbe(std::function<uint64_t()> probe) override { m_behindProbe = std::move(probe); }

        private:
            // GS::setRasterBackend takes ownership: a forwarding object, the adapter itself stays here.
            class AdapterRef final : public GSRasterBackend
            {
            public:
                explicit AdapterRef(Adapter &a) : m_a(a) {}
                void Initialize(uint8_t *v, uint32_t s) override { m_a.Initialize(v, s); }
                void Reset() override { m_a.Reset(); }
                void Submit(const GSPrimitiveBatch &b) override { m_a.Submit(b); }
                bool WantsSpans() const override { return m_a.WantsSpans(); } // gscost-1219 lever 1
                void SubmitSpan(const GSDrawState &s, const GSVertex *v, uint32_t n, uint8_t vc) override { m_a.SubmitSpan(s, v, n, vc); }
                void LoadClut(const GSTex0Reg &t, const GSTexClutReg &c) override { m_a.LoadClut(t, c); }
                void BeginTransfer(const GSTransferCommand &c) override { m_a.BeginTransfer(c); }
                void UploadImage(const uint8_t *d, uint32_t s) override { m_a.UploadImage(d, s); }
                void Flush() override { m_a.Flush(); }
                void TextureFlush() override { m_a.TextureFlush(); }
                void Sync(GSSyncReason r) override { m_a.Sync(r); }
                PresentationFrame Present(const GSPresentationRequest &r) override { return m_a.Present(r); }
                bool ClearFramebuffer(const GSContext &c, uint32_t rgba) override { return m_a.ClearFramebuffer(c, rgba); }
                uint32_t ConsumeLocalToHostBytes(uint8_t *d, uint32_t m) override { return m_a.ConsumeLocalToHostBytes(d, m); }
                uint32_t ReadVram(uint32_t p, uint32_t b, uint32_t w, uint32_t x, uint32_t y) const override
                {
                    return m_a.ReadVram(p, b, w, x, y);
                }
                void WriteVram(uint32_t p, uint32_t b, uint32_t w, uint32_t x, uint32_t y, uint32_t v) override
                {
                    m_a.WriteVram(p, b, w, x, y, v);
                }
                void SnapshotVram(std::vector<uint8_t> &o) const override { m_a.SnapshotVram(o); }
                GSTransferSnapshot GetTransferSnapshot() const override { return m_a.GetTransferSnapshot(); }

            private:
                Adapter &m_a;
            };

            struct InterpSink final : toa::interp::Sink
            {
                explicit InterpSink(FrameRateBackend &owner) : o(owner) {}
                void Gif(const uint8_t *data, uint32_t qwc) override
                {
                    if (o.m_warp && o.m_passBetween)
                        return; // nft-warp: an in-between pass draws nothing (the image comes from the real pictures)
                    o.m_inner->processGIFPacket(data, qwc * 16u);
                    if (o.m_passStart < 0.0)
                        o.m_flushedGif = true; // no pass open: a flush
                }
                void VSync(const toa::interp::VSyncRegs &regs, bool between, float t) override
                {
                    o.m_c.t = between ? t : 1.0f;
                    o.InterpPresent(reinterpret_cast<const GSVSyncRegs &>(regs), between);
                }
                void Pass(bool between) override { o.InterpPass(between); }
                bool Between(float &t) override { return o.InterpBetween(t); }
                bool SameAsReal() override { return o.InterpSame(); }
                FrameRateBackend &o;
            };

            // D2 (gs_pcsx2_backend.cpp's M2 autopsy): the 60 path and its probes.
            struct Bypass
            {
                int mode = -1;          // PS2X_FRAME_RATE_BYPASS: -1 adaptive, 0 never (A/B), 1 always (A/B)
                bool active = false;    // on the 60 path
                bool probing = false;   // back on the interpolator, not yet a good frame
                bool quiet = false;     // InterpRestart for a probe: the clock and the summaries go on
                uint32_t bad = 0, warm = 0, cookWaits = 0;
                double gpuPrevNs = -1.0, gpuFieldMs = 0.0; // GPU ms per field on the 60 path (PS2X_NATIVE_FRAME_TIMING>=1 timestamps), EMA
                bool forcePending = false; // a test's forced probe (PS2X_FRAME_RATE_PROBE_AT) waits for the raw stream
                double fpfFields = 0.0, fpfFlips = 0.0; // 60 path fields and display flips (a DISPFB base changed at the vsync), halved at 600
                uint64_t dispPrev = ~0ull;              // the DISPFB bases of the last vsync
                uint32_t skipFit = 0;      // probes not started: the GPU cannot fit the window (PS2X_FRAME_RATE_OBSERVE_MEDIAN)
                double skipGpu = 0.0, skipFpf = 0.0; // gpuFieldMs and frames per field at the last such skip (a scene change ends it)
                bool flipRaw = false;      // PS2X_FRAME_RATE_COOK_FLIP: this half of the flip cycle asks for the raw stream
                bool rawWait = false;      // a probe asked for the raw stream: it stays raw until the observe ends or the probe starts
                uint32_t rawUntil = 0;     // b.fields limit of rawWait (a probe that never started does not pin the raw stream)
                double backoffMs = 1000.0;
                double probeAt = 0.0, checkAt = 0.0, entryAt = 0.0; // msNow() times
                uint64_t fieldBytes = 0;
                double bytesEma = 0.0, entryBytes = 0.0, entryLoad = 0.0;
                uint32_t entered = 0, probes = 0, fields = 0, held = 0;
                uint32_t skipped = 0, skipRun = 0; // presents skipped while the GS thread was behind (h1 B)
                uint32_t behindHist[4] = {0u, 0u, 0u, 0u}; // vsyncs the game thread had queued beyond this field at its present: 0, 1, 2, 3 or more (BYPASS_LOG)
                static constexpr uint32_t kBadFrames = 3, kWarmFrames = 8;
                static constexpr uint32_t kMaxSkipRun = 2; // then a present anyway: the screen goes on while behind
                static constexpr double kMaxBackoffMs = 8000.0, kEscapeMs = 8000.0;
            };

            struct Observe
            {
                DropSink sink;
                std::unique_ptr<toa::interp::Interpolator> interp;
                uint32_t frames = 0, good = 0, busyRun = 0, other = 0;
                double matchMs[4] = {}; // the matched frames' match times (kGood of them), judged together
                const char *otherWhy = "";
                double backoffMs = 1000.0, failBytes = 0.0;
                uint32_t runs = 0, passed = 0;
                double medianMs = 0.0;
                double ctorMs = 0.0, gifMaxMs = 0.0, vsMs = 0.0, parseMs = 0.0, parseMb = 0.0; // where an observe's time goes (BYPASS_LOG line)
                uint32_t fields = 0; // 60 path fields since the start (an observe that gets no frame ends too)
                static constexpr uint32_t kGood = 4, kMaxFrames = 12, kMaxFields = 240;
                static constexpr double kMaxBackoffMs = 64000.0, kGoodLoad = 0.6;
            };

            // PS2X_FRAME_RATE_PASS_SPLIT=1 (measurement, default off): where one pass's wall time and thread CPU go on the GS thread:
            // the send (the GIF data through the inner front end and the back end calls), the hold before the present slot
            // (sleep steps against the yield loop of its last 1.5 ms) and the present call. Index 0 real passes, 1 in-between.
            struct PassSplit
            {
                uint64_t n[2] = {}, holds[2] = {}, yields[2] = {};
                double sendWall[2] = {}, sendCpu[2] = {}, holdWall[2] = {}, holdSleep[2] = {}, holdYield[2] = {}, holdCpu[2] = {},
                       presWall[2] = {}, presCpu[2] = {};
            };
            PassSplit m_split;
            int64_t m_passCpu0 = -1;
            static bool passSplitOn()
            {
                static const bool on = envInt("PS2X_FRAME_RATE_PASS_SPLIT", 0) != 0;
                return on;
            }
            struct InterpLog
            {
                uint32_t frames = 0, interpolated = 0, skipCost = 0, skipMatch = 0, cut = 0, passthrough = 0;
                uint32_t holdCut = 0, creditSkip = 0, passes = 0, presents = 0, fields = 0;
                const char *why[8] = {};
                uint32_t whyCount[8] = {};
                double passMs = 0.0, passMaxMs = 0.0, realMs = 0.0;
                uint32_t matchCount = 0;
                float matchMs[600] = {};
            };

            struct M3Clock
            {
                bool sim = false, noCost = false, snap = false;
                bool asked = false, realHidden = false;
                uint32_t given = 0, hidden = 0, spaced = 0, same = 0;
                double periodMs = 0.0, simNow = 0.0, fieldMs = kFieldMs, lastVsync = -1.0;
                double spaceMs = 0.0; // h1-budget: the presents' spacing (periodMs, the display's period, the guard's)
                double winStart = -1.0, winLen = kFieldMs, candStart = -1.0, candLen = kFieldMs;
                double nextSlot = -1.0, target = -1.0, lastPresent = -1.0;
                double lag = 0.0; // f60-fallback-1222: the window's slots start this much after candStart (ParkLag())
                float t = 1.0f;
                uint64_t fields = 0;
                std::FILE *tlog = nullptr;
                uint32_t tlogRows = 0;
                double Now() const { return sim ? simNow : msNow(); }
            };

            bool live() const { return m_interp && !m_bp.active && m_self && !m_warpDirect; }
            bool waiting() const { return m_waitProbe && m_waitProbe(); }

            void InterpFlush() const
            {
                if (m_interp)
                    m_interp->Flush();
            }

            void realPresent(const GSVSyncRegs &regs)
            {
                m_native->Flush();
                m_native->Present(requestOf(regs, m_shotTick.load(std::memory_order_relaxed)));
            }

            void InterpRestart();
            void InterpPass(bool between);
            bool InterpBetween(float &t);
            bool InterpSame();
            void InterpPresent(const GSVSyncRegs &regs, bool between);
            // nft-warp (PS2X_FRAME_RATE_WARP=1): the in-between images are warped from the last two real pictures on the device.
            // The window's in-between passes draw nothing and only take their slot (WarpRecord); the real pass is drawn into the
            // device's ring first (WarpKeep), then the slots are shown in order, the real picture last (WarpReal).
            void WarpRecord();
            bool WarpReal(const GSVSyncRegs &regs);
            void WarpHold(double target);
            void WarpPaceBetween(double target);
            void PaceFrameStart();
            bool InterpVSync(const GSVSyncRegs &regs);
            bool WarpDirectVSync(const GSVSyncRegs &regs);
            void Path60(double presentStart);
            // The window the in-between frames fill: the fields since the real frame (at most 2) of a 60 Hz field each.
            static double windowMs(const M3Clock &c)
            {
                return 2.0 * (c.sim ? kFieldMs : c.fieldMs);
            }
            // PS2X_FRAME_RATE_BYPASS_LOG: where one observe probe's time went (nftr0k: a 98-137 ms gap came with each probe start).
            void logObserveTime() const
            {
                if (bypassTest().log)
                    std::fprintf(stderr, "[gs] native D2 observe time: construct %.2f ms, parse %.1f ms of %.1f MB (largest packet %.1f ms), "
                                         "vsync parse max %.1f ms, %u fields\n",
                                 m_obs.ctorMs, m_obs.parseMs, m_obs.parseMb, m_obs.gifMaxMs, m_obs.vsMs, m_obs.fields);
            }
            // Real frames per 60 Hz field on the 60 path, over the last 300-600 fields (1: a frame every field, 0.5: every
            // second field): the fields whose vsync shows another DISPFB base than the one before. 1 until 30 fields are seen.
            static double framesPerField(const Bypass &b)
            {
                return b.fpfFields < 30.0 ? 1.0 : std::min(1.0, std::max(0.25, b.fpfFlips / b.fpfFields));
            }
            // GPU ms the window needs on the interpolator: every present of the window (round(window / period)) is a full draw
            // of a frame, about the real frame's GPU time (this scene's GPU ms per field divided by its frames per field).
            // Hypothesis (nftr0h R0e: pass 8.06 ms vs real frame 7.40 ms): a pass costs as much as the real frame.
            // nft-warp: with PS2X_FRAME_RATE_WARP=1 and a device that can (WarpSupported) the window's in-between presents are warp shows, not
            // redraw passes: the check prices the real frame plus a keep and a show per present at PS2X_FRAME_RATE_WARP_GPU_US microseconds each
            // (default 1000 = the 1 ms gate of the order; a hypothesis until the PC measures it) instead of a real frame's GPU time per present.
            // PS2X_FRAME_RATE_GPUFIT=0 (test): the check never refuses (forces the probes of a timing arm).
            bool warpPriced() const
            {
                static const bool knob = envInt("PS2X_FRAME_RATE_WARP", 0) != 0 || warpForce();
                return knob && m_sink.WarpSupported();
            }
            double gpuNeedMs(const Bypass &b, const M3Clock &c, double framesPerFieldRatio) const
            {
                static const bool noFit = envInt("PS2X_FRAME_RATE_GPUFIT", 1) == 0;
                if (noFit)
                    return 0.0;
                const double presents = std::max(1.0, std::floor(windowMs(c) / c.periodMs + 0.5));
                const double frame = b.gpuFieldMs / framesPerFieldRatio;
                if (warpPriced())
                {
                    static const double warpMs = std::clamp(envInt("PS2X_FRAME_RATE_WARP_GPU_US", 1000), 50, 20000) / 1000.0;
                    if (!m_warpPriceLogged)
                    {
                        m_warpPriceLogged = true;
                        std::fprintf(stderr, "[gs] native D2 gpu fit: warp price %.2f ms per show and per keep (PS2X_FRAME_RATE_WARP_GPU_US) instead of the redraw's %.2f ms per present\n", warpMs, frame);
                    }
                    return frame + warpMs * (presents + 1.0);
                }
                return frame * presents;
            }
            mutable bool m_warpPriceLogged = false;
            // GPU ms from the timestamps (no CPU observer: PS2X_FRAME_RATE_OBSERVE_MEDIAN=1 turns them on alone) since the last line: per flight
            // submission (the real field, plus the warp keep) and per present submission (a window present; a warp show with PS2X_FRAME_RATE_WARP=1).
            void logGpuSplit()
            {
                // PS2X_WARP_STAMPS=1: the GS thread's CPU ms per field since the last line (works on Windows too; the same line comes
                // from the native back end's report on the 60 path).
                static const bool stampsOn = [] { const char *v = std::getenv("PS2X_WARP_STAMPS"); return v && *v == '1'; }();
                if (stampsOn)
                {
                    const int64_t now = threadCpuNow();
                    if (m_cpuMark >= 0 && m_fields > m_cpuFieldMark)
                    {
                        const double ms = threadCpuMs(m_cpuMark, now);
                        if (ms >= 0.0)
                            std::fprintf(stderr, "[gs] native GS thread CPU: %.3f ms per field over %llu fields (frame-rate wrapper); warp holds in the vsync op: %.3f ms per field (%llu holds)\n",
                                         ms / static_cast<double>(m_fields - m_cpuFieldMark), static_cast<unsigned long long>(m_fields - m_cpuFieldMark),
                                         m_warpHoldMs / static_cast<double>(m_fields - m_cpuFieldMark), static_cast<unsigned long long>(m_warpHolds));
                        m_warpHoldMs = 0.0;
                        m_warpHolds = 0;
                    }
                    m_cpuMark = now;
                    m_cpuFieldMark = m_fields;
                }
                NativeGpuTiming &g = nativeGpuTiming();
                if (g.state.load(std::memory_order_relaxed) != 1)
                    return;
                const uint64_t fn = g.flightNs.load(std::memory_order_relaxed), fc = g.flightCount.load(std::memory_order_relaxed),
                               pn = g.presentNs.load(std::memory_order_relaxed), pc = g.presentCount.load(std::memory_order_relaxed);
                const uint64_t dfc = fc - m_gpuPrev[1], dpc = pc - m_gpuPrev[3];
                std::fprintf(stderr, "[gs] native GPU (timestamps): %llu flight submissions mean %.3f ms, %llu present submissions mean %.3f ms (since the last line; warp %s)\n",
                             static_cast<unsigned long long>(dfc), dfc ? static_cast<double>(fn - m_gpuPrev[0]) * 1e-6 / static_cast<double>(dfc) : 0.0,
                             static_cast<unsigned long long>(dpc), dpc ? static_cast<double>(pn - m_gpuPrev[2]) * 1e-6 / static_cast<double>(dpc) : 0.0,
                             warpPriced() ? "on" : "off");
                m_gpuPrev[0] = fn;
                m_gpuPrev[1] = fc;
                m_gpuPrev[2] = pn;
                m_gpuPrev[3] = pc;
                // L1 (PS2X_NATIVE_SUBMIT_CHUNK_MS; with PS2X_WARP_STAMPS=1 also knob off, the reference): the field's flush to end, the chunks.
                {
                    static uint64_t prev[11] = {};
                    static uint32_t prevHist[NativeGpuTiming::kPostBins] = {};
                    const uint64_t now[11] = {g.postNs.load(std::memory_order_relaxed),       g.postCount.load(std::memory_order_relaxed),
                                              g.chunkNs.load(std::memory_order_relaxed),      g.chunkCount.load(std::memory_order_relaxed),
                                              g.chunkSubmits.load(std::memory_order_relaxed), g.chunkBusy.load(std::memory_order_relaxed),
                                              g.leadNs.load(std::memory_order_relaxed),       g.leadCount.load(std::memory_order_relaxed),
                                              g.flushNoChunk.load(std::memory_order_relaxed), g.flushSpanNs.load(std::memory_order_relaxed),
                                              g.flushSpanCount.load(std::memory_order_relaxed)};
                    const uint64_t flushes = now[1] - prev[1];
                    if (flushes)
                    {
                        uint32_t hist[NativeGpuTiming::kPostBins];
                        uint64_t total = 0;
                        for (int i = 0; i < NativeGpuTiming::kPostBins; ++i)
                        {
                            const uint32_t v = g.postHist[i].load(std::memory_order_relaxed);
                            hist[i] = v - prevHist[i];
                            prevHist[i] = v;
                            total += hist[i];
                        }
                        const auto upTo = [&](double q) {
                            uint64_t acc = 0;
                            for (int i = 0; i < NativeGpuTiming::kPostBins; ++i)
                                if (static_cast<double>(acc += hist[i]) >= q * static_cast<double>(total))
                                    return 0.5 * (i + 1);
                            return 0.5 * NativeGpuTiming::kPostBins;
                        };
                        static const char *const knob = std::getenv("PS2X_NATIVE_SUBMIT_CHUNK_MS");
                        const uint64_t timed = now[3] - prev[3];
                        std::fprintf(stderr,
                                     "[gs] native submit chunks (PS2X_NATIVE_SUBMIT_CHUNK_MS=%s, %s): %llu flushes, flush to end mean %.3f ms, p50 <= %.1f, "
                                     "p90 <= %.1f, max %.2f ms; %.2f chunks per flush (%llu points passed at a busy seat), chunk GPU mean %.3f ms over %llu; "
                                     "tail: the flush's own GPU %.3f ms, last chunk %.3f ms before the flush (%llu flushes with a chunk, %llu without)\n",
                                     knob && *knob ? knob : "0", g.chunkMode.load(std::memory_order_relaxed) == 1 ? "on" : "off",
                                     static_cast<unsigned long long>(flushes), static_cast<double>(now[0] - prev[0]) * 1e-6 / static_cast<double>(flushes),
                                     upTo(0.5), upTo(0.9), static_cast<double>(g.postMaxNs.exchange(0, std::memory_order_relaxed)) * 1e-6,
                                     static_cast<double>(now[4] - prev[4]) / static_cast<double>(flushes), static_cast<unsigned long long>(now[5] - prev[5]),
                                     timed ? static_cast<double>(now[2] - prev[2]) * 1e-6 / static_cast<double>(timed) : 0.0,
                                     static_cast<unsigned long long>(timed),
                                     now[10] > prev[10] ? static_cast<double>(now[9] - prev[9]) * 1e-6 / static_cast<double>(now[10] - prev[10]) : 0.0,
                                     now[7] > prev[7] ? static_cast<double>(now[6] - prev[6]) * 1e-6 / static_cast<double>(now[7] - prev[7]) : 0.0,
                                     static_cast<unsigned long long>(now[7] - prev[7]), static_cast<unsigned long long>(now[8] - prev[8]));
                    }
                    for (int i = 0; i < 11; ++i)
                        prev[i] = now[i];
                }
                // PS2X_WARP_STAMPS=1: where the flight's GPU time goes (per flight, means of the same flights), by op and by warp keep stage.
                static const char *const kName[14] = {"other", "scope", "store", "load", "decode", "batchcopies", "batchdecodes", "gswrite",
                                                      "gsread", "copy", "writetarget", "readback", "merge", "settle"};
                static const char *const wName[5] = {"merge", "luma", "flow1", "flow2", "filter"};
                uint64_t segs = 0;
                for (int k = 0; k < NativeGpuTiming::kGpuKinds; ++k)
                    segs += g.kindSegs[k].load(std::memory_order_relaxed);
                if (segs && dfc)
                {
                    std::string line = "[gs] native GPU stamps, ms per flight over " + std::to_string(dfc) + " flights:";
                    char buf[64];
                    for (int k = 0; k < 14; ++k)
                    {
                        const uint64_t ns = g.kindNs[k].load(std::memory_order_relaxed);
                        if (ns > m_kindPrev[k] + 1000u)
                        {
                            std::snprintf(buf, sizeof buf, " %s %.2f", kName[k], static_cast<double>(ns - m_kindPrev[k]) * 1e-6 / static_cast<double>(dfc));
                            line += buf;
                        }
                        m_kindPrev[k] = ns;
                    }
                    const uint64_t st = g.kindNs[NativeGpuTiming::kGpuKindStart].load(std::memory_order_relaxed);
                    std::snprintf(buf, sizeof buf, " start %.2f", static_cast<double>(st - m_kindPrev[15]) * 1e-6 / static_cast<double>(dfc));
                    line += buf;
                    m_kindPrev[15] = st;
                    line += "; warp keep:";
                    for (int k = 0; k < 5; ++k)
                    {
                        const uint64_t ns = g.warpNs[k].load(std::memory_order_relaxed);
                        std::snprintf(buf, sizeof buf, " %s %.2f", wName[k], static_cast<double>(ns - m_warpPrev[k]) * 1e-6 / static_cast<double>(dfc));
                        line += buf;
                        m_warpPrev[k] = ns;
                    }
                    std::fprintf(stderr, "%s\n", line.c_str());
                }
            }
            uint64_t m_gpuPrev[4] = {};
            int64_t m_cpuMark = -1;
            double m_warpHoldMs = 0.0;
            double m_paceCpuEma = -1.0, m_paceLeft = 0.0, m_paceHoldCpu = 0.0; // pace-b-1220 guard: GS thread only
            bool m_lockReal = false; // blk60c-1220: the last real frame had no in-between (battle lock, KEEPONLY): no present grid; GS thread only
            int64_t m_paceCpuMark = -1;
            uint64_t m_warpHolds = 0;
            uint64_t m_cpuFieldMark = 0;
            uint64_t m_kindPrev[16] = {}, m_warpPrev[8] = {};
            double m_parsePrev = 0.0;

            std::unique_ptr<GSRasterBackend> m_native;
            NativeFrameSink &m_sink;
            Adapter m_adapter;
            std::unique_ptr<GS> m_inner;
            bool m_isolated = false;
            std::vector<uint8_t> m_vram;
            bool m_replay = false;
            bool m_cooked = false; // the outer front end sends batches (PS2X_FRAME_RATE_COOKED60), not the raw stream
            std::atomic<uint64_t> m_shotTick{0u}; // the last field's tick (marker kind 4, PS2X_SCREENSHOT_FIELDS only), else 0
            std::function<bool()> m_waitProbe;
            std::function<uint64_t()> m_behindProbe;

            InterpSink m_interpSink;
            std::unique_ptr<toa::interp::Interpolator> m_interp;
            bool m_self = false; // the native back end presented itself at the last vsync
            double m_enter60 = -1.0; // msNow() when the last 60 path field began (PS2X_FRAME_RATE_BYPASS_LOG: gaps between fields)
            bool m_flushedGif = false;
            Bypass m_bp;
            Observe m_obs;
            InterpLog m_log;
            M3Clock m_c;
            toa::interp::PresentBudget m_budget; // h1-budget
            bool m_firstSummary = true;
            uint64_t m_fields = 0;
            uint32_t m_liveRate = 0; // overlay-1212: the panel's frame rate this clock follows (0 = as started)
            uint32_t m_fieldsSinceFrame = 1;
            double m_passEma = 0.0, m_realEma = 0.0;
            double m_passStart = -1.0, m_realStart = 0.0, m_ffLastPresent = -1e9;
            bool m_frameShown = false, m_realPresented = false, m_realFfSkipped = false;
            GSVSyncRegs m_lastRegs{}; // the D2 observe probe's vsync
            bool m_warpCut = false; // nft-warp: the frame is a cut (InterpSame): its pending slot shows the new picture
            bool m_warp = false, m_passBetween = false; // nft-warp: on for this frame; the open pass is an in-between one
            struct WarpPend
            {
                double target;
                float t;
            };
            WarpPend m_warpPend[16] = {};
            uint32_t m_warpPendN = 0;
            bool m_warpDirect = false;       // nft-warp phase 3: no interpolator (warpDirect())
            int32_t m_dispLast = -1;         // the displayed buffer at the last vsync (warp direct: a new frame = it changed)
            std::vector<uint32_t> m_dispSeen; // the buffers seen displayed
            const bool m_fieldArmed = fieldBetweenArmed60();
            bool m_field30 = false, m_fieldKept = false;
            uint64_t m_fieldSpans = 0, m_fieldFrames = 0;
            double m_field60PresentEnd = -1e9, m_field60PresentMs = 0.0; // play-hang-1221: the armed 60-tick path's last present: its end, its length
            double m_flightMs = 0.0, m_keepOff = 0.0, m_parkLag = 0.0; // f60-fallback-1222: the late-show policy's flight, window start to keep, the window's delay
            double ParkLag();
            void ParkLine();
            // The moment of the game each show stands for (a vsync, or between two). It grows from show to show; after a long frame two pictures can come closer
            // together than their window is long, and the window's nominal times then overlap the ones already shown (counted; no older picture is shown).
            // `shownAt`: when it goes on the
            // screen (its slot, or the call's end when that was later); the difference is how old the movement is.
            void NoteMoment(double at, double shownAt = -1.0)
            {
                if (!m_fieldArmed || m_c.sim)
                    return;
                if (m_moment >= 0.0 && at < m_moment - 0.5)
                    ++m_momentOverlap;
                else if (m_moment >= 0.0 && at < m_moment + 0.5)
                    ++m_momentSame;
                m_moment = at;
                ++m_moments;
                if (m_field30 && shownAt > 0.0 && parkLagOn())
                {
                    m_ageSum += shownAt - at;
                    m_ageMax = std::max(m_ageMax, shownAt - at);
                    m_lagSum += m_c.lag;
                    m_lagMax = std::max(m_lagMax, m_c.lag);
                    if (++m_ageN >= 600u) // about 10 s
                        ParkLine();
                }
            }
            double m_moment = -1.0;
            uint64_t m_moments = 0, m_momentOverlap = 0, m_momentSame = 0, m_ageN = 0;
            double m_ageSum = 0.0, m_ageMax = 0.0, m_lagSum = 0.0, m_lagMax = 0.0;
            uint64_t m_spanFields = 0, m_spanBetweens = 0, m_spanTaken = 0; // the current span (field at 30 / not): fields, in-betweens sent / taken
            void FieldSpan(bool on);
            uint32_t m_gate[7] = {}; // nft-warp-mac: which VSync path each field took (no window, no probe, no interpolator, D2 60 path, interpolator without a frame, interpolator frame)
            uint32_t m_gateFields = 0;
            void gateCount(uint32_t path);
        };

        // One line after 300 and again after 3000 VSyncs of this wrapper (PS2X_FRAME_RATE only): why a run shows no in-between images.
        void FrameRateBackend::gateCount(uint32_t path)
        {
            ++m_gate[path];
            ++m_gateFields;
            if (m_gateFields != 300u && m_gateFields != 3000u)
                return;
            std::fprintf(stderr, "[gs] native frame rate %u, VSync paths over %u fields: no host window %u, no GS probe %u, no interpolator %u, D2 60 path %u, "
                                 "interpolator without a frame %u, interpolator frame %u, warp direct %u; presents itself %d, between shown %d, warp supported %d, wait probe %d\n",
                         nativeFrameRate(), m_gateFields, m_gate[0], m_gate[1], m_gate[2], m_gate[3], m_gate[4], m_gate[5], m_gate[6], m_native->PresentsItself() ? 1 : 0,
                         m_sink.BetweenShown() ? 1 : 0, m_sink.WarpSupported() ? 1 : 0, m_waitProbe ? 1 : 0);
        }

        void FrameRateBackend::InterpRestart()
        {
            if (m_interp)
                m_interp->Flush();
            toa::interp::Config config;
            config.matchBudgetMs = interpBudgetMs();
            config.keepFrames = false;
            config.skipSame = envInt("PS2X_FRAME_RATE_SKIP_SAME", 1) != 0; // 0: every slot presents (A/B)
            m_interp = std::make_unique<toa::interp::Interpolator>(m_interpSink, config);
            m_fieldsSinceFrame = 1u;
            m_passStart = -1.0;
            if (m_fieldArmed)
                parkLagOn(); // its line
            if (m_field30)
                FieldSpan(false);
            if (m_bp.quiet)
            {
                // A probe (or the window came back): a new interpolator (its register shadow did not see the data
                // sent straight), the clock from the start; the summaries go on.
                const M3Clock keep = m_c;
                m_c = M3Clock{};
                m_c.sim = keep.sim;
                m_c.noCost = keep.noCost;
                m_c.snap = keep.snap;
                m_c.periodMs = keep.periodMs;
                m_c.spaceMs = keep.spaceMs;
                m_c.fieldMs = keep.fieldMs;
                m_c.tlog = keep.tlog;
                m_c.tlogRows = keep.tlogRows;
                m_c.hidden = keep.hidden;
                return;
            }
            m_log = InterpLog{}; // the summaries count from the start or the last state load
            if (const char *v = std::getenv("PS2X_FRAME_RATE_BYPASS"); v && (*v == '0' || *v == '1'))
                m_bp.mode = *v - '0';
            if (warpForce() || warpDirect())
                m_bp.mode = 0; // no D2 bypass, probes or observe
            const int mode = m_bp.mode;
            m_bp = Bypass{};
            m_obs.interp.reset();
            m_obs = Observe{};
            m_bp.mode = mode;
            m_warpDirect = warpDirect();
            m_bp.active = mode == 1 || m_warpDirect; // warp direct: the data goes straight to the native back end (no interpolator)
            m_dispLast = -1;
            m_dispSeen.clear();
            const uint32_t rate = nativeFrameRate();
            std::FILE *tlog = m_c.tlog;
            const uint32_t rows = m_c.tlogRows;
            m_c = M3Clock{};
            m_budget.Reset(); // h1-budget: the measured present times and the guard start again
            m_c.tlog = tlog;
            m_c.tlogRows = rows;
            m_c.sim = simClock();
            m_c.noCost = envInt("PS2X_FRAME_RATE_NO_COST", 0) != 0 || warpForce() || m_warpDirect;
            m_c.snap = envInt("PS2X_FRAME_RATE_SNAP", 0) != 0;
            double hz = rate == kUnlocked ? 0.0 : static_cast<double>(rate);
            if (const char *exact = std::getenv("PS2X_FRAME_RATE_HZ"); exact && *exact && hz > 0.0)
            {
                const double h = std::atof(exact);
                if (h > hz * 0.95 && h < hz * 1.05)
                    hz = h;
            }
            m_c.periodMs = hz > 0.0 ? 1000.0 / hz : 0.0;
            m_budget.FollowDisplayWhenUnlocked(true); // hz-over-1218 B2: unlocked follows a known display rate
            m_c.spaceMs = m_budget.Spacing(m_c.periodMs, hostDisplayRefreshHz(), msNow());
            static const char *tlogPath = std::getenv("PS2X_FRAME_RATE_TLOG");
            if (tlogPath && *tlogPath && !m_c.tlog)
            {
                m_c.tlog = std::fopen(tlogPath, "w");
                if (m_c.tlog)
                    std::fputs("field,ms,t,between\n", m_c.tlog);
            }
            std::fprintf(stderr, "[gs] native frame rate %u: clock-driven t, present period %.3f ms, match budget %.1f ms%s%s%s\n",
                         rate, m_c.periodMs, matchBudgetMs(), m_c.sim ? ", simulated clock (tests, the match without the budget)" : "",
                         warpForce() ? ", PS2X_FRAME_RATE_WARP_FORCE=1 (test: warp shown in every slot; no D2, observe, gpu fit, cost check; match budget 100 ms)" : mode == 1 ? ", PS2X_FRAME_RATE_BYPASS=1 (A/B: the 60 path)" : mode == 0 ? ", PS2X_FRAME_RATE_BYPASS=0 (A/B)" : "",
                         m_waitProbe ? "" : "; no GS thread (PS2X_GS_THREAD=0): no in-between images");
        }

        void FrameRateBackend::InterpPass(bool between)
        {
            m_passStart = msNow();
            m_passBetween = between;
            if (passSplitOn())
                m_passCpu0 = threadCpuNow();
            if (!between)
            {
                m_frameShown = true;
                m_realStart = m_passStart;
            }
        }

        // M3: the next in-between pass's t from the slot its present gets, or the real pass now.
        bool FrameRateBackend::InterpBetween(float &t)
        {
            M3Clock &c = m_c;
            c.target = -1.0;
            c.asked = true;
            if (c.realHidden)
                return false; // the last slot of the window is used: the real pass now, not presented
            if (!m_sink.BetweenShown())
                return false; // the window would not get them (the renderer failed): the real pass at once
            const bool costFree = c.sim || c.noCost;
            if (!costFree && waiting())
            {
                ++m_log.holdCut; // the game thread waits: the real image now
                m_budget.Refused(toa::interp::PresentBudget::GameWaits);
                return false;
            }
            const double now = c.Now();
            // nft-warp: the first slot waits for the real pass (drawn first), the others cost a show.
            const double cost = costFree ? 0.0 : m_warp && c.given == 0u ? m_realEma : m_passEma;
            if (m_warp && m_warpPendN >= 16u)
                return false;
            double slot = std::max(c.nextSlot, now + cost);
            if (c.lag > 0.0 && slot < c.candStart + c.lag - 0.5 * c.spaceMs)
                slot = c.candStart + c.lag; // the delay starts (or grew by more than half a slot)
            const double tt = (slot - c.candStart - c.lag) / c.candLen;
            // A slot inside the window shows an in-between image at its t; the first slot past the window's end
            // belongs to the next frame's window, so the real pass after in-between images is sent but not presented.
            // PS2X_FRAME_RATE_SNAP=1 (A/B): the real image in the slot nearest the end instead.
            const double half = 0.5 * (c.spaceMs > 0.0 ? c.spaceMs : std::max(cost, 0.5)) / c.candLen;
            c.target = slot;
            // h1-budget: the display has this one slot in the window (a 60 frame scene on a 60 Hz panel): the real
            // image in it, no in-between pass.
            if (!c.snap && c.given == 0u && m_budget.Capped(c.periodMs) && slot + c.spaceMs >= c.candStart + c.lag + c.candLen)
            {
                if (tt < 1.0) // past the window's end there is no in-between image without the cap either
                    m_budget.Refused(toa::interp::PresentBudget::OneSlot);
                return false;
            }
            if (c.snap ? tt >= 1.0 - half : tt >= 1.0)
            {
                if (!c.snap && c.given > 0u)
                {
                    c.realHidden = true;
                    c.target = -1.0;
                }
                return false;
            }
            // The real pass must still fit in the window after this one (real time only).
            if (!costFree && slot + cost + (m_warp ? 0.0 : m_realEma) > c.candStart + c.lag + c.candLen + c.spaceMs)
            {
                m_budget.Refused(toa::interp::PresentBudget::NoFit);
                c.target = -1.0;
                return false;
            }
            ++c.given;
            t = static_cast<float>(std::clamp(tt, 0.01, 0.99));
            return true;
        }

        // M3: the in-between pass just presented is the frame unchanged (a cut, or nothing moves): it stands for the
        // frame's real image, so the window's other slots get no present and the real pass is sent but not presented.
        bool FrameRateBackend::InterpSame()
        {
            if (ps2x::ff::active())
                return false;
            M3Clock &c = m_c;
            c.target = -1.0;
            c.realHidden = true;
            ++c.same;
            m_warpCut = m_warp; // nft-warp: the pending slot shows the new picture itself, not a warp
            return true;
        }

        // nft-warp: an in-between pass's slot (the grid advances as if it had been presented); its image is shown by WarpReal.
        void FrameRateBackend::WarpRecord()
        {
            M3Clock &c = m_c;
            if (m_warpPendN < 16u)
                m_warpPend[m_warpPendN++] = WarpPend{c.target, c.t};
            const double done = c.Now();
            const double from = c.target > 0.0 ? c.target : done;
            c.nextSlot = c.spaceMs > 0.0 ? std::max(from + c.spaceMs, done) : done;
            c.target = -1.0;
            m_passStart = -1.0;
        }

        // Hold until the slot (1 ms steps, ended when the game thread waits); simulated: the clock jumps there.
        void FrameRateBackend::WarpHold(double target)
        {
            M3Clock &c = m_c;
            if (c.sim)
            {
                c.simNow = std::max(c.simNow, target);
                return;
            }
            if (target <= 0.0)
                return;
            // PS2X_FRAME_RATE_WARP_NOHOLD=1 (test): no hold, the slots are presented back to back (the present waits pace them).
            static const bool noHold = envInt("PS2X_FRAME_RATE_WARP_NOHOLD", 0) != 0;
            if (noHold)
                return;
            const double h0 = msNow();
            for (;;)
            {
                if (waiting())
                {
                    ++m_log.holdCut;
                    break;
                }
                const double left = target - msNow();
                if (left <= 0.0)
                    break;
                if (left > 1.5)
                    sleepAboutMs();
                else
                    std::this_thread::yield();
            }
            m_warpHoldMs += msNow() - h0;
            ++m_warpHolds;
        }

        // pace-b-1220 (PS2X_PRESENT_BETWEEN_PACE, default 1 since blk60b-1220 PC: field 141.5 shows/s at the lowest delay; =0 off): the GS thread posts each in-between about a third of a
        // slot before its show instead of all of them at once, so a present queue cap of 2 keeps them.
        bool betweenPaceOn()
        {
            static const bool on = envInt("PS2X_PRESENT_BETWEEN_PACE", 1) != 0;
            return on;
        }

        // pace-b-1220 guard: a real frame's holds stay inside the GS thread's spare time, the real frame's length minus the GS thread's CPU ms
        // per real frame (EMA, its own holds left out; up at once, down slowly) minus 2 ms. A field60-off real frame spans 2 fields (about 33.4 ms):
        // qcap-1220 GS CPU mean field 3.3 ms, Engeve 14.4 ms. No valid CPU sample: no budget.
        void FrameRateBackend::PaceFrameStart()
        {
            m_paceLeft = 0.0;
            if (!betweenPaceOn() || m_c.sim || !toa::render::warpShowThreadActive().load(std::memory_order_relaxed))
            {
                m_paceCpuMark = -1;
                m_paceHoldCpu = 0.0;
                m_paceCpuEma = -1.0; // a restart measures again
                return;
            }
            const int64_t now = threadCpuNow();
            if (now < 0)
                m_paceCpuEma = -1.0; // no thread CPU clock: no hold (never a stale budget)
            else if (m_paceCpuMark >= 0)
            {
                const double ms = threadCpuMs(m_paceCpuMark, now) - m_paceHoldCpu;
                if (ms >= 0.0)
                    m_paceCpuEma = toa::render::paceFrameCost(m_paceCpuEma, ms, toa::render::entryBlackNow().load(std::memory_order_relaxed));
                else
                    m_paceCpuEma = -1.0;
            }
            m_paceCpuMark = now;
            m_paceHoldCpu = 0.0;
            const double frame = m_c.candLen > 0.0 ? m_c.candLen : kFieldMs;
            if (m_paceCpuEma >= 0.0)
                m_paceLeft = std::max(0.0, frame - m_paceCpuEma - 2.0);
        }

        // pace-b-1220: leave a third of a slot for the submit. Never chase a late presenter or wait for room here; never past the frame's
        // spare GS time (PaceFrameStart); the game thread waiting (waiting()) ends the hold at the next check, about 1 ms.
        void FrameRateBackend::WarpPaceBetween(double target)
        {
            auto *pace = toa::render::warpBetweenPace();
            if (!pace)
                return;
            const bool on = betweenPaceOn();
            if (!pace->decided)
            {
                pace->decided = true;
                std::fprintf(stderr, "[gs] in-between pacing (PS2X_PRESENT_BETWEEN_PACE): %s\n",
                             on ? "on (one third of a slot ahead, inside the GS thread's spare time)" : "off");
            }
            if (!on || (nativeFrameRate() <= 60u && !fieldBetweenArmed60()))
                return;
            if (m_paceLeft <= 0.0)
            {
                ++pace->noRoom;
                return;
            }
            const double spacing = m_c.spaceMs;
            const double start = msNow();
            const double until = std::min(target - spacing / 3.0, start + m_paceLeft);
            const int64_t cpu0 = threadCpuNow();
            double now = start;
            double check = start;
            bool held = false;
            while (now < until && !waiting())
            {
                // Check the display once per ms, not on every yield. No presenter lock across a hold.
                if (now >= check)
                {
                    if (!pace->canWait(now, spacing))
                        break;
                    check = now + 1.0;
                }
                held = true;
                if (until - now > 1.5)
                    sleepAboutMs();
                else if (toa::render::paceLiteOn())
                    sleepUnderMs(std::min(until, check) - now); // pace-lite-1220: to the target (or the next 1 ms check), no spin
                else
                    std::this_thread::yield();
                now = msNow();
            }
            if (held)
            {
                ++pace->paced;
                pace->waitMs += now - start;
                m_paceLeft -= now - start;
                const double cpu = cpu0 >= 0 ? threadCpuMs(cpu0, threadCpuNow()) : -1.0;
                if (cpu > 0.0)
                {
                    m_paceHoldCpu += cpu;
                    pace->holdCpuMs += cpu;
                }
            }
        }

        // nft-warp: the real pass of a new frame is complete. Keep it in the device's ring, show the window's slots (the
        // in-between images warped at their t), then the real picture. False: the device did not keep it (the ordinary present).
        bool FrameRateBackend::WarpReal(const GSVSyncRegs &regs)
        {
            M3Clock &c = m_c;
            // engeve-gs-1212 unshown: PS2X_FRAME_RATE_WARP_SHOW_UNSHOWN=1 (default off): a real frame whose window got no show at all
            // (its window was past when the GS thread finished it: no in-between slot shown and the real picture "not presented")
            // shows its real picture in the next free slot instead of never reaching the screen. Counted either way; the
            // count is printed every 600 real frames with PS2X_NATIVE_WAIT_STATS=1 only.
            static const bool showUnshown = envInt("PS2X_FRAME_RATE_WARP_SHOW_UNSHOWN", 0) != 0;
            static const bool unshownLog = envInt("PS2X_NATIVE_WAIT_STATS", 0) != 0; // no periodic line in play logs
            static uint64_t unFrames = 0, unZero = 0, unShown = 0, unHiddenWithShows = 0;
            uint32_t frameShows = 0;
            // fps-cap-1214 D1 PS2X_PRESENT_GRID (default 1; =0 as before): with the show thread and a frame rate (not unlocked), every show
            // is presented at least one present spacing after the previous one, and an in-between whose slot has passed while a newer
            // slot is also due is dropped (it would only queue behind it), so no show goes out above the frame rate.
            static const bool gridKnob = envInt("PS2X_PRESENT_GRID", 1) != 0;
            const bool gridOn = gridKnob && !m_lockReal && !c.sim && c.spaceMs > 1.0 && c.periodMs > 0.0 &&
                                toa::render::warpShowThreadActive().load(std::memory_order_relaxed);
            static uint64_t gridFrames = 0, gridDropped = 0;
            // FIFO (PS2X_PCSX2_VSYNC=1: fps-cap D2 at the refresh): the swap chain paces the presents at the vblank; the floor sits a little
            // under the spacing so a measured refresh a hair slower than the panel's never makes a show miss its vblank.
            static const bool fifo = [] { const char *v = std::getenv("PS2X_PCSX2_VSYNC"); return v && *v && std::atoi(v) == 1; }();
            const double gridGap = fifo ? 0.95 * c.spaceMs : c.spaceMs;
            const double t0 = msNow();
            m_native->Flush();
            const GSPresentationRequest keep = requestOf(regs, m_shotTick.load(std::memory_order_relaxed));
            const bool kept = m_sink.WarpKeep(keep);
            if (m_field30)
                m_fieldKept = toa::render::stretchHasPicture(m_fieldKept, kept, ps2x::fliphold::held(keep.dispfb1));
            if (!kept)
                return false;
            const double keepMs = msNow() - t0;
            const double sendMs = (m_passStart >= 0.0 ? t0 - m_passStart : 0.0) + keepMs;
            const GSPresentationRequest request = requestOf(regs, m_shotTick.load(std::memory_order_relaxed));
            // PS2X_FRAME_RATE_WARP_SHOWTHREAD=1 with the device's presenter thread running: the target time goes to the
            // presenter (warpShowTarget), which paces the shows and takes the present calls off this thread. Simulated clock: no target.
            auto show = [&](double target, float t, bool between)
            {
                const bool threaded = toa::render::warpShowThreadActive().load(std::memory_order_relaxed);
                if (threaded)
                {
                    // pace-b-1220: before timing WarpShow, never a cut or a slot snapped to the real picture.
                    if (between && !c.sim && t < 0.999f && target > 0.0 && c.spaceMs > 0.0 && c.lag <= 0.0) // (a later window: posted at once, both warps right behind the flight)
                        WarpPaceBetween(target);
                    // fps-cap-1214 D1: the presenter shows it at least one present spacing after the previous show (no spacing: unlocked).
                    toa::render::warpShowGap().store(gridOn ? gridGap : -1.0, std::memory_order_relaxed);
                    toa::render::warpShowTarget().store(c.sim ? -1.0 : target, std::memory_order_relaxed);
                }
                else
                    WarpHold(target);
                c.t = t;
                const uint32_t skips0 = toa::render::warpShowSkips().load(std::memory_order_relaxed);
                const PaceWait paceWait;
                const double s0 = msNow();
                m_sink.WarpShow(request, t);
                if (m_fieldArmed && between && t < 1.0f)
                    ++m_spanBetweens;
                if (toa::render::warpShowSkips().load(std::memory_order_relaxed) == skips0)
                {
                    if (m_fieldArmed && between && t < 1.0f)
                        ++m_spanTaken;
                    if (m_field30 && between && t < 1.0f && !frameShows)
                        ++m_fieldFrames;
                    else if (m_field30 && between && t < 1.0f && c.lag > 0.0)
                        toa::render::parkSecondShows().fetch_add(1u, std::memory_order_relaxed);
                    ++frameShows; // Count only shows the device took.
                    NoteMoment(c.candStart - (1.0 - static_cast<double>(t)) * c.candLen, std::max(c.Now(), target)); // without the presenter's own wait
                }
                const double presented = msNow();
                ++m_log.presents;
                const double done = c.Now();
                const double from = target > 0.0 ? target : done;
                c.nextSlot = c.spaceMs > 0.0 ? std::max(from + c.spaceMs, done) : done;
                static const bool spacing = envInt("PS2X_FRAME_RATE_SPACING", 1) != 0;
                if (spacing && !c.sim && c.spaceMs > 0.0 && done > from + 0.5 * c.spaceMs)
                {
                    c.nextSlot = std::max(c.nextSlot, done + c.spaceMs);
                    ++c.spaced;
                }
                c.lastPresent = c.lag > 0.0 ? std::max(done, target) : done; // a later window: posted ahead, on the screen until then
                if (c.tlog && c.tlogRows < 500000u)
                {
                    std::fprintf(c.tlog, "%llu,%.3f,%.4f,%d\n", static_cast<unsigned long long>(c.fields), done, c.t, between ? 1 : 0);
                    if (++c.tlogRows % 120u == 0u)
                        std::fflush(c.tlog);
                }
                const double paceMs = paceWait.ms();
                m_budget.Presented(between ? 0.0 : sendMs, presented - s0, presented, between, !c.sim, paceMs);
                const double showMs = std::max(0.0, presented - s0 - paceMs); // what a show costs: not the wait for its time
                double &ema = between ? m_passEma : m_realEma;
                const double ms = between ? showMs : sendMs + showMs;
                ema = ema == 0.0 ? ms : ema * 0.8 + ms * 0.2;
                if (between)
                {
                    ++m_log.passes;
                    m_log.passMs += ms;
                    m_log.passMaxMs = std::max(m_log.passMaxMs, ms);
                }
                else
                    m_log.realMs += ms;
            };
            // F2 (PS2X_FRAME_RATE_WARP_LATESKIP=1, default off, needs the show thread and the GPU timestamps: PS2X_WARP_STAMPS=1): an in-between warps the newest
            // real picture, so it cannot be on screen before that picture's flight is done on the GPU (flight GPU ms from the timestamps, smoothed). A slot whose
            // target is earlier than the flight's end (less half a slot) would only block the presenter inside its present call and arrive late in a burst:
            // it is not shown (its slot stays as recorded). The shows left are evenly spaced.
            static const bool lateSkip = envInt("PS2X_FRAME_RATE_WARP_LATESKIP", 0) != 0;
            double cutoff = -1.0;
            if (lateSkip && !c.sim && toa::render::warpShowThreadActive().load(std::memory_order_relaxed))
            {
                static double flightEma = 0.0;
                static uint64_t prevFn = 0, prevFc = 0, frames = 0, seen = 0, skipped = 0;
                NativeGpuTiming &g = nativeGpuTiming();
                if (g.state.load(std::memory_order_relaxed) == 1)
                {
                    // L1: with submit chunks a field's flights are split; the shows wait for its flush to end (from its submission).
                    const bool post = g.chunkMode.load(std::memory_order_relaxed) == 1;
                    const uint64_t fn = (post ? g.postNs : g.flightNs).load(std::memory_order_relaxed),
                                   fc = (post ? g.postCount : g.flightCount).load(std::memory_order_relaxed);
                    if (fc > prevFc && fn >= prevFn)
                    {
                        const double ms = static_cast<double>(fn - prevFn) * 1e-6 / static_cast<double>(fc - prevFc);
                        flightEma = flightEma == 0.0 ? ms : flightEma * 0.9 + ms * 0.1;
                    }
                    prevFn = fn;
                    prevFc = fc;
                }
                else if (frames == 0)
                    std::fprintf(stderr, "[gs] native warp late-show policy (PS2X_FRAME_RATE_WARP_LATESKIP): off, the GPU timestamps are not on (PS2X_WARP_STAMPS=1)\n");
                if (flightEma > 0.0)
                    cutoff = t0 + flightEma - 0.5 * c.spaceMs;
                m_flightMs = flightEma;
                const double off = std::clamp(t0 - c.candStart, 0.0, 8.0);
                m_keepOff = off > m_keepOff ? off : m_keepOff + (off - m_keepOff) * 0.05;
                ++frames;
                seen += m_warpPendN;
                for (uint32_t i = 0; i < m_warpPendN; ++i)
                    if (cutoff > 0.0 && m_warpPend[i].target > 0.0 && m_warpPend[i].target < cutoff)
                        ++skipped;
                if (frames == 1 || frames % 600u == 0u)
                    std::fprintf(stderr, "[gs] native warp late-show policy (PS2X_FRAME_RATE_WARP_LATESKIP): flight GPU %.2f ms (smoothed), %llu in-betweens skipped of %llu over %llu real frames\n",
                                 flightEma, static_cast<unsigned long long>(skipped), static_cast<unsigned long long>(seen), static_cast<unsigned long long>(frames));
            }
            // PS2X_FRAME_RATE_WARP_REAL=1 / 3 (battle-smooth-1128, default off): an in-between slot within half a slot of the new real
            // picture (t >= 1 - half a slot of the frame) shows that picture itself, so a 60-frame scene at 144 gets one sharp real
            // picture per frame again (without it every shown image there is an in-between). The slot times do not change.
            static const int realKnob = envInt("PS2X_FRAME_RATE_WARP_REAL", 0);
            static const bool realSnap = realKnob == 1 || realKnob == 3;
            static uint64_t snapped = 0, snapSeen = 0, snapFrames = 0;
            const double gridNow = gridOn ? msNow() : 0.0;
            const bool gridPost = gridOn && toa::render::presentGridPost(); // fps-cap-1214 N2
            static uint64_t gridPostLate = 0, gridQueued = 0;
            // fps-cap-1214 h (b): see warp_show_link.h. The real picture and the ordinary presents are never left out here.
            const double queueLimit = gridPost && toa::render::warpShowPredict() ? toa::render::presentGridQueueLimit() : 0.0;
            if (static bool told = false; gridPost && !told)
            {
                told = true;
                std::fprintf(stderr, "[gs] native present queue rules: end floor band %.3f spacings (PS2X_PRESENT_GRID_END_BAND), queue limit %.3f spacings "
                                     "(PS2X_PRESENT_GRID_QUEUE_LIMIT; 0 = off)\n",
                             toa::render::presentGridEndBand(), toa::render::presentGridQueueLimit());
            }
            PaceFrameStart(); // pace-b-1220 guard: the spare GS time of this real frame
            for (uint32_t i = 0; i < m_warpPendN; ++i)
            {
                if (cutoff > 0.0 && m_warpPend[i].target > 0.0 && m_warpPend[i].target < cutoff)
                {
                    toa::render::warpShowLateSkips().push_back(m_warpPend[i].target); // the device writes it to the stamp file
                    continue;
                }
                if (gridOn && i + 1u < m_warpPendN && m_warpPend[i + 1u].target > 0.0 && m_warpPend[i + 1u].target <= gridNow)
                {
                    ++gridDropped; // fps-cap-1214 D1: a newer slot is due too, this one would only queue behind it
                    toa::render::warpShowLateSkips().push_back(m_warpPend[i].target);
                    continue;
                }
                if (gridPost && m_warpPend[i].target > 0.0)
                {
                    // fps-cap-1214 N2: an in-between that cannot go out within half a spacing of its slot (the post grid or the clock is past
                    // it, or the presenter's last show started more than half a spacing late) is not made. The presenter's queue then never
                    // runs behind the clock (the drift that grew to 42 ms) and the shows that go out are the ones on time. The real picture
                    // is always shown (the in-betweens after it give way).
                    const double last = toa::render::warpShowGridPostLast().load(std::memory_order_relaxed);
                    const double allowed = std::max(msNow(), last > 0.0 ? last + gridGap : 0.0);
                    // fps-cap-1214 g1 PS2X_PRESENT_GRID_POST_LAG (default 0; =1 as build f): the presenter-late part of the rule. Off: a
                    // GPU-bound presenter (present calls of 6-17 ms at Engeve) no longer makes every in-between give way (only reals at
                    // 16.7 / 33 ms); skipping did not make the presenter faster.
                    static const bool lagRule = envInt("PS2X_PRESENT_GRID_POST_LAG", 0) != 0;
                    const bool late = allowed > m_warpPend[i].target + 0.5 * gridGap ||
                                      (lagRule && toa::render::warpShowGridLag().load(std::memory_order_relaxed) > 0.5 * gridGap);
                    if (late)
                    {
                        ++gridPostLate;
                        toa::render::warpShowLateSkips().push_back(m_warpPend[i].target);
                        continue;
                    }
                    if (queueLimit > 0.0)
                    {
                        // The device moves a post to one spacing after the previous one: compare with the slot it really gets.
                        const double slot = std::max(m_warpPend[i].target, last > 0.0 ? last + gridGap : 0.0);
                        // GitHub issue 14: show() below may stop the show thread (a swapchain out of date after alt-tab, minimize or a
                        // resize), which empties warpShowPredict() after queueLimit was taken. Checked again here: an empty one is
                        // never called (std::bad_function_call ended the game); the limit is then left out for the rest of this frame.
                        const std::function<double(double)> &predict = toa::render::warpShowPredict();
                        if (!predict)
                        {
                            if (static bool toldStop = false; !toldStop)
                            {
                                toldStop = true;
                                std::fprintf(stderr, "[gs] native present queue limit: the show thread stopped during a frame's shows (swapchain "
                                                     "change); the limit is left out until it runs again\n");
                            }
                        }
                        else if (predict(gridGap) > slot + queueLimit * gridGap)
                        {
                            ++gridQueued;
                            toa::render::warpShowLateSkips().push_back(m_warpPend[i].target);
                            continue;
                        }
                    }
                }
                float slotT = m_warpCut ? 0.999f : m_warpPend[i].t;
                if (realSnap)
                {
                    ++snapSeen;
                    if (c.spaceMs > 0.0 && c.candLen > 0.0 && static_cast<double>(slotT) >= 1.0 - 0.5 * c.spaceMs / c.candLen)
                    {
                        slotT = 1.0f;
                        ++snapped;
                    }
                }
                show(m_warpPend[i].target, slotT, true);
            }
            if (realSnap && (++snapFrames == 1 || snapFrames % 600u == 0u))
                std::fprintf(stderr, "[gs] native warp: PS2X_FRAME_RATE_WARP_REAL=%d: slots within half a slot of the real picture show it: %llu of %llu in-between slots over %llu real frames\n",
                             realKnob, static_cast<unsigned long long>(snapped), static_cast<unsigned long long>(snapSeen), static_cast<unsigned long long>(snapFrames));
            m_warpCut = false;
            m_warpPendN = 0;
            m_passStart = -1.0;
            c.t = 1.0f;
            if (gridOn && (++gridFrames % 600u == 0u || gridFrames == 30u) && ps2x::present_stats::logOn()) // also once early (short runs)
                std::fprintf(stderr, "[gs] native present grid (PS2X_PRESENT_GRID): spacing %.3f ms, %llu late in-between slots dropped over %llu real frames\n",
                             c.spaceMs, static_cast<unsigned long long>(gridDropped), static_cast<unsigned long long>(gridFrames));
            if (gridPost && (gridFrames % 600u == 0u || gridFrames == 30u) && ps2x::present_stats::logOn())
                std::fprintf(stderr, "[gs] native post grid (PS2X_PRESENT_GRID_POST): %llu in-betweens not made (past their slot or the presenter late by half a spacing) "
                                     "over %llu real frames\n",
                             static_cast<unsigned long long>(gridPostLate), static_cast<unsigned long long>(gridFrames));
            if (queueLimit > 0.0 && (gridFrames % 600u == 0u || gridFrames == 30u) && ps2x::present_stats::logOn())
                std::fprintf(stderr, "[gs] native present queue limit (PS2X_PRESENT_GRID_QUEUE_LIMIT): %llu in-betweens not made over %llu real frames\n",
                             static_cast<unsigned long long>(gridQueued), static_cast<unsigned long long>(gridFrames));
            ++unFrames;
            if (c.realHidden && frameShows == 0u)
                ++unZero;
            else if (c.realHidden)
                ++unHiddenWithShows;
            if (unshownLog && unFrames % 600u == 0u)
                std::fprintf(stderr, "[gs] native warp unshown frames (PS2X_FRAME_RATE_WARP_SHOW_UNSHOWN=%d): %llu real frames, %llu with no show (window past), "
                                     "%llu of them shown in the next slot; %llu real pictures hidden after in-between shows\n",
                             showUnshown ? 1 : 0, static_cast<unsigned long long>(unFrames), static_cast<unsigned long long>(unZero),
                             static_cast<unsigned long long>(unShown), static_cast<unsigned long long>(unHiddenWithShows));
            if (c.realHidden && showUnshown && frameShows == 0u)
            {
                c.realHidden = false; // shown below in the next free slot (c.target < 0 here: the slot rule picks it)
                c.target = -1.0;
                ++unShown;
            }
            if (c.realHidden)
            {
                // The last slot of the window is used: the real picture is not shown (kept, counted as at 60).
                c.realHidden = false;
                ++c.hidden;
                return true;
            }
            if (!c.asked && c.target < 0.0)
            {
                double slot = std::max(c.nextSlot, c.Now());
                if (c.spaceMs > 0.0)
                    while ((slot - c.candStart) / c.candLen < 1.0 - 0.5 * c.spaceMs / c.candLen &&
                           slot < c.candStart + c.candLen + c.spaceMs)
                        slot += c.spaceMs;
                c.target = slot;
            }
            const double target = c.target;
            c.target = -1.0;
            show(target, 1.0f, false);
            m_realPresented = true;
            return true;
        }

        void FrameRateBackend::InterpPresent(const GSVSyncRegs &regs, bool between)
        {
            const bool ff = ps2x::ff::active();
            M3Clock &c = m_c;
            if (toa::render::presentGridPost())
            {
                // fps-cap-1214 N1: the spacing the device stamps every post with (warp shows and the ordinary present alike); none while
                // fast-forwarding, on the simulated clock, without the show thread or without a frame rate spacing (unlocked).
                static const bool fifo = [] { const char *v = std::getenv("PS2X_PCSX2_VSYNC"); return v && *v && std::atoi(v) == 1; }();
                const bool on = !ff && !m_lockReal && !c.sim && c.spaceMs > 1.0 && c.periodMs > 0.0 &&
                                toa::render::warpShowThreadActive().load(std::memory_order_relaxed);
                toa::render::warpShowGridPostGap().store(on ? (fifo ? 0.95 * c.spaceMs : c.spaceMs) : -1.0, std::memory_order_relaxed);
            }
            int fcSrc = 4; // fps-cap-1214 g (log only): why this ordinary present is posted (warpShowSource)
            if (m_warp && !ff)
            {
                if (between)
                {
                    WarpRecord();
                    return;
                }
                if (m_frameShown && WarpReal(regs))
                    return;
                if (m_frameShown)
                    fcSrc = 3;
                m_warpPendN = 0; // the device cannot (or no new frame): the ordinary present
            }
            if (!between && !m_frameShown && !ff)
            {
                // No new frame (a 30 frame scene's second field, or the game is late): the window's presents cover it;
                // a present only when the screen has had none for about a field. Flushed data is a new image.
                if (!(m_flushedGif && bypassTest().flushPresent) && c.lastPresent >= 0.0 && c.Now() - c.lastPresent < c.fieldMs * 0.9)
                    return;
                // fps-cap-1214 g4 PS2X_PRESENT_GRID_POST_COVER (default 1, needs PS2X_PRESENT_GRID_POST; =0 as build f): with the show thread
                // c.lastPresent is when the GS thread posted the window's shows, not when they go out; the shows still queued on the post
                // grid cover the screen up to the last post's time. No ordinary present (the last image again) while they do: on the grid it
                // took a slot, pushed every later show back (latency +7..+10 ms at field) and made in-betweens give way.
                static const bool gridCover = envInt("PS2X_PRESENT_GRID_POST_COVER", 1) != 0;
                static uint64_t coverSkips = 0;
                if (gridCover && toa::render::presentGridPost() && toa::render::warpShowGridPostGap().load(std::memory_order_relaxed) > 0.0 &&
                    !(m_flushedGif && bypassTest().flushPresent) &&
                    toa::render::warpShowGridPostLast().load(std::memory_order_relaxed) > msNow() - c.fieldMs * 0.9)
                {
                    if ((++coverSkips % 1200u == 0u || coverSkips == 30u) && ps2x::present_stats::logOn())
                        std::fprintf(stderr, "[gs] native post grid cover (PS2X_PRESENT_GRID_POST_COVER): %llu ordinary presents not posted (queued shows cover "
                                             "the screen)\n",
                                     static_cast<unsigned long long>(coverSkips));
                    return;
                }
                c.target = -1.0;
                c.t = 1.0f;
                fcSrc = 1;
            }
            else if (!between && !ff && c.realHidden)
            {
                c.realHidden = false;
                ++c.hidden;
                m_passStart = -1.0;
                // The next slot is the next frame's; the real pass leaves the GS as at 60 and the native back end
                // counts and checks the field as at 60.
                m_native->Flush();
                m_sink.FieldHidden(requestOf(regs, m_shotTick.load(std::memory_order_relaxed)));
                return;
            }
            else if (!between && !ff && !c.asked && c.target < 0.0)
            {
                // A frame without in-between images (cost, matching, passthrough): its real image at the end of its
                // window as the others, on the grid.
                double slot = std::max(c.nextSlot, c.Now());
                if (c.spaceMs > 0.0)
                    while ((slot - c.candStart) / c.candLen < 1.0 - 0.5 * c.spaceMs / c.candLen &&
                           slot < c.candStart + c.candLen + c.spaceMs)
                        slot += c.spaceMs;
                c.target = slot;
                if (fcSrc == 4)
                    fcSrc = 2;
            }
            const double sendMs = m_passStart >= 0.0 ? msNow() - m_passStart : -1.0;
            const bool split = passSplitOn() && !ff && !c.sim && m_passStart >= 0.0;
            const int64_t cpuHold0 = split ? threadCpuNow() : -1;
            const double holdT0 = split ? msNow() : 0.0;
            double holdSleep = 0.0, holdYield = 0.0;
            uint64_t holdYields = 0u;
            bool held = false;
            if (!ff)
            {
                // Hold until the slot (1 ms steps, ended when the game thread waits); simulated: the clock jumps there.
                if (c.sim)
                    c.simNow = std::max(c.simNow, c.target);
                else if (c.target > 0.0)
                    for (;;)
                    {
                        if (waiting())
                        {
                            ++m_log.holdCut;
                            break;
                        }
                        const double left = c.target - msNow();
                        if (left <= 0.0)
                            break;
                        held = true;
                        const double t0 = split ? msNow() : 0.0;
                        if (left > 1.5)
                            sleepAboutMs();
                        else
                        {
                            std::this_thread::yield();
                            ++holdYields;
                        }
                        if (split)
                            (left > 1.5 ? holdSleep : holdYield) += msNow() - t0;
                    }
            }
            else
            {
                // Fast-forward: at most ~60 presents a second.
                const double now = msNow();
                if (now - m_ffLastPresent < ps2x::ff::presentGapMs())
                {
                    m_realFfSkipped = !between;
                    m_passStart = -1.0;
                    return;
                }
                m_ffLastPresent = now;
            }
            const PaceWait paceWait;
            const double presentStart = msNow();
            const int64_t cpuPres0 = split ? threadCpuNow() : -1;
            m_native->Flush();
            if (between)
                m_sink.PresentBetween(requestOf(regs, m_shotTick.load(std::memory_order_relaxed)));
            else
            {
                toa::render::warpShowSource().store(fcSrc, std::memory_order_relaxed);
                m_native->Present(requestOf(regs, m_shotTick.load(std::memory_order_relaxed)));
            }
            m_flushedGif = false;
            const double presented = msNow();
            const double paceMs = paceWait.ms();
            if (split)
            {
                const int64_t cpuEnd = threadCpuNow();
                const double sendCpu = threadCpuMs(m_passCpu0, cpuHold0), holdCpu = threadCpuMs(cpuHold0, cpuPres0),
                             presCpu = threadCpuMs(cpuPres0, cpuEnd);
                if (sendCpu >= 0.0 && holdCpu >= 0.0 && presCpu >= 0.0) // Windows: -1 for the first second
                {
                    PassSplit &sp = m_split;
                    const int i = between ? 1 : 0;
                    ++sp.n[i];
                    sp.holds[i] += held ? 1u : 0u;
                    sp.yields[i] += holdYields;
                    sp.sendWall[i] += sendMs;
                    sp.sendCpu[i] += sendCpu;
                    sp.holdWall[i] += presentStart - holdT0;
                    sp.holdSleep[i] += holdSleep;
                    sp.holdYield[i] += holdYield;
                    sp.holdCpu[i] += holdCpu;
                    sp.presWall[i] += presented - presentStart;
                    sp.presCpu[i] += presCpu;
                }
            }
            ++m_log.presents;
            {
                // The grid runs on from the slot, so the spacing holds; behind it by more than a period: from now.
                const double done = c.Now();
                const double from = c.target > 0.0 ? c.target : done;
                c.nextSlot = c.spaceMs > 0.0 ? std::max(from + c.spaceMs, done) : done;
                // Spacing (PS2X_FRAME_RATE_SPACING=0: off, A/B): a present that ended more than half a period after its
                // slot puts the next one a full period after it (passes back to back fill the swap chain's queue).
                static const bool spacing = envInt("PS2X_FRAME_RATE_SPACING", 1) != 0;
                if (spacing && !c.sim && c.spaceMs > 0.0 && done > from + 0.5 * c.spaceMs)
                {
                    c.nextSlot = std::max(c.nextSlot, done + c.spaceMs);
                    ++c.spaced;
                }
                c.lastPresent = done;
                c.target = -1.0;
                if (c.tlog && c.tlogRows < 500000u)
                {
                    std::fprintf(c.tlog, "%llu,%.3f,%.4f,%d\n", static_cast<unsigned long long>(c.fields), done, c.t, between ? 1 : 0);
                    if (++c.tlogRows % 120u == 0u)
                        std::fflush(c.tlog); // test runs end with a kill
                }
            }
            m_budget.Presented(sendMs, presented - presentStart, presented, between, !c.sim && !ff, paceMs);
            // Cost of the pass: its GIF data through the inner front end plus the present call (not the hold).
            if (sendMs >= 0.0)
            {
                const double ms = sendMs + std::max(0.0, presented - presentStart - paceMs);
                double &ema = between ? m_passEma : m_realEma;
                ema = ema == 0.0 ? ms : ema * 0.8 + ms * 0.2;
                if (between)
                {
                    ++m_log.passes;
                    m_log.passMs += ms;
                    m_log.passMaxMs = std::max(m_log.passMaxMs, ms);
                }
                else
                    m_log.realMs += ms;
            }
            m_passStart = -1.0;
            if (!between)
                m_realPresented = true;
        }

        bool FrameRateBackend::InterpVSync(const GSVSyncRegs &regs)
        {
            m_lockReal = false; // blk60c-1220: the battle lock is warp direct's only
            m_realPresented = false;
            m_realFfSkipped = false;
            m_frameShown = false;
            ++m_log.fields;
            m_realStart = msNow();
            const bool ff = ps2x::ff::active();
            {
                static const bool warpKnob = envInt("PS2X_FRAME_RATE_WARP", 0) != 0 || warpForce(); // default off
                m_warp = warpKnob && !ff && m_sink.WarpSupported();
                toa::interp::SetPictureOnly(warpKnob && m_sink.WarpSupported()); // the CPU match is not needed: the GPU makes the in-between images
                m_warpPendN = 0u;
                m_warpCut = false;
            }
            uint32_t count = 0u;
            bool costSkip = false;
            bool busy = false;     // the game thread waits for this one (D2: straight to the 60 path)
            double costLoad = 0.0; // D2: the passes' cost against its limit
            if (ff)
                m_interp->Flush(); // passthrough while fast-forwarding
            M3Clock &c = m_c;
            ++c.fields;
            // Simulated: the vsync's own time (the clock may be past it: the last window's real present).
            const double now = c.sim ? static_cast<double>(c.fields) * kFieldMs : msNow();
            if (c.sim)
                c.simNow = std::max(c.simNow, now);
            if (c.lastVsync >= 0.0 && !c.sim)
            {
                const double d = now - c.lastVsync;
                if (d > 0.5 * kFieldMs && d < 1.5 * kFieldMs)
                    c.fieldMs = c.fieldMs * 0.95 + d * 0.05;
            }
            c.lastVsync = now;
            // h1-budget: the spacing against the display (re-read each field: the window may change monitor).
            c.spaceMs = m_budget.Spacing(c.periodMs, hostDisplayRefreshHz(), msNow());
            m_budget.MaybeLog("native", msNow(), m_passEma);
            c.candLen = std::min(m_fieldsSinceFrame, 2u) * (c.sim ? kFieldMs : c.fieldMs);
            // w: one window after the last one, pulled a tenth of the way to this vsync's time; 4 ms off: this time.
            const double expected = c.winStart + c.winLen;
            c.candStart = c.winStart < 0.0 || std::fabs(now - expected) > 4.0 ? now : expected + 0.1 * (now - expected);
            c.target = -1.0;
            c.asked = false;
            c.realHidden = false;
            c.given = 0u;
            if (!ff)
            {
                // At least one in-between pass and the real one must fit in 90 % of the window.
                busy = !c.noCost && !c.sim && waiting();
                costLoad = (m_passEma + m_realEma) / (0.9 * c.candLen);
                costSkip = busy || (!c.noCost && !c.sim && costLoad > 1.0);
                if (costSkip && !busy)
                    m_passEma *= 0.95; // not measured while skipped: let it come down so a lighter scene tries again
                if (!costSkip)
                    count = toa::interp::Interpolator::kAskSink;
            }
            float ts[3] = {};
            const uint64_t framesBefore = m_interp->Total().frames;
            m_interp->VSync(reinterpret_cast<const toa::interp::VSyncRegs &>(regs), ts, count);
            if (m_interp->Total().frames == framesBefore)
            {
                m_fieldsSinceFrame += m_fieldsSinceFrame < 1024u ? 1u : 0u;
                if (!m_realPresented && !m_realFfSkipped)
                    ++m_log.creditSkip;
                return !m_realFfSkipped;
            }
            m_fieldsSinceFrame = 1u;
            c.winStart = c.candStart;
            c.winLen = c.candLen;
            InterpLog &log = m_log;
            ++log.frames;
            const double budget = matchBudgetMs();
            if (const toa::interp::FrameStats *st = m_interp->Last())
            {
                if (st->interpolated)
                    ++(st->cut ? log.cut : log.interpolated);
                else if (ff || costSkip)
                    ++log.skipCost;
                else if (st->whyCode == toa::interp::Why::MatchOverBudget)
                    ++log.skipMatch;
                else
                {
                    ++log.passthrough;
                    for (uint32_t i = 0; i < 8u; ++i)
                        if (!log.why[i] || std::strcmp(log.why[i], st->why) == 0 || i == 7u)
                        {
                            log.why[i] = log.why[i] ? log.why[i] : st->why; // the 8th slot takes the rest
                            ++log.whyCount[i];
                            break;
                        }
                }
                if (count > 0u && st->prims > 0u && log.matchCount < 600u)
                    log.matchMs[log.matchCount++] = static_cast<float>(st->matchMs);
                // D2: a frame with in-between images (or a cut) is good; one skipped for cost or matching is bad; the
                // rest (fast-forward, no previous frame, read-backs, ...) decides nothing.
                Bypass &b = m_bp;
                const bool good = st->interpolated;
                const bool bad = !ff && !st->interpolated && (costSkip || st->whyCode == toa::interp::Why::MatchOverBudget);
                if (b.mode != 0)
                {
                    bool enter = false;
                    if (b.probing)
                    {
                        if (good)
                        {
                            b.probing = false;
                            b.backoffMs = 1000.0;
                            m_obs.backoffMs = 1000.0;
                            m_obs.failBytes = 0.0;
                        }
                        else if (bad || ++b.warm > Bypass::kWarmFrames)
                        {
                            enter = true;
                            b.backoffMs = std::min(b.backoffMs * 2.0, Bypass::kMaxBackoffMs);
                        }
                    }
                    else if (good)
                        b.bad = 0u;
                    else if (bad)
                    {
                        b.bad = busy ? Bypass::kBadFrames : b.bad + 1u;
                        enter = b.bad >= Bypass::kBadFrames;
                    }
                    if (enter)
                    {
                        // What the interpolator holds (the next frame's first draws) goes to the GS now.
                        m_interp->Flush();
                        b.active = true;
                        b.probing = false;
                        b.bad = 0u;
                        b.probeAt = m_realStart + b.backoffMs;
                        b.checkAt = m_realStart + 1000.0;
                        b.entryAt = m_realStart;
                        // A stopped match: at least the budget it was stopped at (not extrapolated).
                        const double matchLoad = std::max(1.0, st->matchMs / budget);
                        b.entryLoad = busy ? 0.0 : costSkip ? costLoad : matchLoad;
                        b.entryBytes = b.bytesEma;
                        ++b.entered;
                        if (bypassTest().log)
                            std::fprintf(stderr, "[gs] native D2 entry (%s): first field on the 60 path %llu, load %.2f\n",
                                         busy ? "busy" : costSkip ? "cost" : "match", static_cast<unsigned long long>(m_fields + 2u),
                                         b.entryLoad);
                    }
                }
            }
            // Every 600 frames, and once after the first 120 (short test runs).
            if (log.frames >= 600u || (m_firstSummary && log.frames >= 120u))
            {
                m_firstSummary = false;
                float p50 = 0.0f, p99 = 0.0f, max = 0.0f;
                if (log.matchCount)
                {
                    float *m = log.matchMs;
                    const uint32_t n = log.matchCount;
                    std::sort(m, m + n);
                    p50 = m[n / 2u];
                    p99 = m[std::min(n - 1u, n * 99u / 100u)];
                    max = m[n - 1u];
                }
                const uint32_t rate = nativeFrameRate();
                std::fprintf(stderr, "[gs] native frame rate %u, last %u frames: %u interpolated, %u cut, %u skipped for cost (or "
                                     "fast-forward), %u for matching over %.1f ms, %u passthrough; match ms p50 %.2f p99 %.2f max "
                                     "%.2f; in-between pass %.2f ms mean (max %.2f), real pass %.2f ms mean; %u holds ended by "
                                     "the game thread, %u fields without a present; %u presents over %u fields\n",
                             rate, log.frames, log.interpolated, log.cut, log.skipCost, log.skipMatch, budget, log.passthrough, p50,
                             p99, max, log.passes ? log.passMs / log.passes : 0.0, log.passMaxMs, log.realMs / log.frames,
                             log.holdCut, log.creditSkip, log.presents, log.fields);
                if (passSplitOn() && (m_split.n[0] || m_split.n[1]))
                {
                    // Per pass, means in ms: wall / thread CPU of the send, of the hold (wall: sleep + yield loop, the yield
                    // calls per pass) and of the present call; the CPU of a wait is ~0, of a yield loop ~its wall.
                    for (int i = 1; i >= 0; --i)
                    {
                        const PassSplit &sp = m_split;
                        const double n = sp.n[i] ? static_cast<double>(sp.n[i]) : 1.0;
                        if (sp.n[i])
                            std::fprintf(stderr, "[gs] native pass split, %s passes (%llu, %llu held): send wall %.2f cpu %.2f; hold wall %.2f "
                                                 "(sleep %.2f, yield %.2f, %.1f yields) cpu %.2f; present call wall %.2f cpu %.2f\n",
                                         i ? "in-between" : "real", static_cast<unsigned long long>(sp.n[i]),
                                         static_cast<unsigned long long>(sp.holds[i]), sp.sendWall[i] / n, sp.sendCpu[i] / n,
                                         sp.holdWall[i] / n, sp.holdSleep[i] / n, sp.holdYield[i] / n, static_cast<double>(sp.yields[i]) / n,
                                         sp.holdCpu[i] / n, sp.presWall[i] / n, sp.presCpu[i] / n);
                    }
                    m_split = PassSplit{};
                }
                logGpuSplit();
                {
                    // CPU of the interpolator per frame: the parse (every frame) and the match (p50 above; ~0 in picture-only mode, nft-warp).
                    const double pm = m_interp->Total().parseMs;
                    if (pm < m_parsePrev)
                        m_parsePrev = 0.0; // a new interpolator
                    std::fprintf(stderr, "[gs] native interp CPU: parse %.2f ms per frame over %u frames, match p50 %.2f ms (picture-only %s)\n",
                                 log.frames ? (pm - m_parsePrev) / log.frames : 0.0, log.frames, p50, warpPriced() ? "on" : "off");
                    m_parsePrev = pm;
                }
                if (m_bp.entered || m_bp.probes || m_obs.runs)
                    std::fprintf(stderr, "[gs] native frame rate %u: D2 bypass (60 path) %u entries, %u probes, %u checks kept it "
                                         "(no parse), %u fields on it, %u observe probes (%u passed)%s\n",
                                 rate, m_bp.entered, m_bp.probes, m_bp.held, m_bp.fields, m_obs.runs, m_obs.passed,
                                 cooked60() ? (", cooked 60 path on, " + std::to_string(m_bp.cookWaits) + " probe starts waited for the raw stream").c_str() : "");
                if (log.passthrough)
                {
                    std::string reasons;
                    for (uint32_t i = 0; i < 8u && log.why[i]; ++i)
                        reasons += (i ? ", " : "") + std::string(*log.why[i] ? log.why[i] : "?") + " x" + std::to_string(log.whyCount[i]);
                    std::fprintf(stderr, "[gs] native frame rate %u, passthrough: %s\n", rate, reasons.c_str());
                }
                std::fprintf(stderr, "[gs] native frame rate %u, clock: %u real passes not presented (the slot after the window "
                                     "went to the next frame), %u presents spaced after a late one, %u frames shown once (a cut or nothing moved, in the count before)\n",
                             rate, m_c.hidden, m_c.spaced, m_c.same);
                m_c.hidden = 0u;
                m_c.spaced = 0u;
                m_c.same = 0u;
                log = InterpLog{};
            }
            return !m_realFfSkipped;
        }

        // park-1222 PS2X_FIELD_60_PARK_LAG (default 1): a map that fell back to 30 ticks shows two in-betweens per game picture, at their own t. Both need the new
        // picture finished on the GPU (about 18 ms after the vsync at Engeve on a GTX 1650), and the late-show policy leaves out the slot before that:
        // one picture of 30 instead of two. The window starts later by just enough for that policy: the flight less half a slot, never more than one
        // slot. It follows the GPU time slowly (at most 0.5 ms per picture, 1.5 % of its movement), so a lighter scene gets a shorter delay by itself.
        // Only where the presents are 15 ms apart or more (60 Hz): nothing else was measured, and at 120 and 144 the window stays where it was. 0: no
        // delay, as before.
        bool parkLagOn()
        {
            static const bool on = []
            {
                const bool v = envInt("PS2X_FIELD_60_PARK_LAG", 1) != 0;
                std::fprintf(stderr, "[gs] field at 30 ticks: the pictures' window %s (PS2X_FIELD_60_PARK_LAG=%d)\n",
                             v ? "waits for the GPU time less half a slot" : "starts at the vsync", v ? 1 : 0);
                return v;
            }();
            return on;
        }

        double FrameRateBackend::ParkLag()
        {
            const double space = m_c.spaceMs;
            // parkon-1222: not in a stretch's first 120 fields. After a battle or a map entry the field stands at 30 for about a second and then goes to 60: the
            // delay would slide in for nothing and end with a step of the movement. fell-1222: a fall of the guard from 60 keeps the map at 30 for seconds: at once.
            static const bool atOnce = []
            {
                const char *v = std::getenv("PS2X_FIELD_60_PARK_LAG_FELL"); // =0: after 2 s then too
                const bool on = !(v && *v == '0');
                std::fprintf(stderr, "[gs] field at 30 ticks: after a fall of the guard from 60 the later window starts %s (PS2X_FIELD_60_PARK_LAG_FELL)\n", on ? "at once" : "after 2 s");
                return on;
            }();
            const bool early = m_spanFields < 120u && !(atOnce && toa::render::fieldFellTo30().load(std::memory_order_relaxed));
            if (!parkLagOn() || early || m_flightMs <= 0.0 || space < 15.0 || !toa::render::warpShowThreadActive().load(std::memory_order_relaxed))
                return m_parkLag = 0.0;
            if (m_flightMs > 0.95 * m_c.candLen && m_c.candLen > 1.5 * kFieldMs) // the GPU needs the whole picture's length: a delay of one slot shows nothing more
                return m_parkLag = std::max(0.0, m_parkLag - 0.5);
            const double need = std::clamp(m_keepOff + m_flightMs + 1.0 - 0.5 * space, 0.0, std::min(space, kFieldMs));
            if (need > m_parkLag) // from 0 at the start of a span: slides in over about a second, the movement 1.5 % slower
                m_parkLag += std::min(0.5, need - m_parkLag);
            else if (need < m_parkLag - 2.0)
                m_parkLag -= 0.1;
            return m_parkLag;
        }

        void FrameRateBackend::ParkLine()
        {
            if (m_ageN)
                std::fprintf(stderr, "[gs] field at 30 ticks: %llu shows, their movement %.1f ms old on average (longest %.1f); window %.1f ms after the vsync (longest %.1f), "
                                     "flight %.1f ms, vsync to keep %.1f ms; so far %llu shows with a nominal overlap, %llu of the same moment\n",
                             static_cast<unsigned long long>(m_ageN), m_ageSum / static_cast<double>(m_ageN), m_ageMax, m_lagSum / static_cast<double>(m_ageN), m_lagMax,
                             m_flightMs, m_keepOff, static_cast<unsigned long long>(m_momentOverlap), static_cast<unsigned long long>(m_momentSame));
            m_ageN = 0;
            m_ageSum = m_ageMax = m_lagSum = m_lagMax = 0.0;
        }

        void FrameRateBackend::FieldSpan(bool on)
        {
            if (m_field30 == on)
                return;
            if (!on)
                ParkLine();
            m_field30 = on;
            m_fieldKept = false;
            m_parkLag = 0.0;
            m_c.lag = 0.0;
            if (on)
            {
                ++m_fieldSpans;
                // Plain presents did not advance the flip history or the clock.
                m_dispLast = -1;
                m_dispSeen.clear();
                m_fieldsSinceFrame = 1u;
                m_c.winStart = m_c.candStart = m_c.lastVsync = -1.0;
                m_c.winLen = m_c.candLen = m_c.fieldMs = kFieldMs;
                m_c.nextSlot = m_c.target = m_c.lastPresent = -1.0;
                m_warpPendN = 0u;
                m_passStart = -1.0;
                m_flushedGif = false;
                m_lockReal = true; // No grid until the ring has a picture from this span.
                m_paceCpuMark = -1;
                m_paceCpuEma = -1.0;
                m_paceHoldCpu = m_paceLeft = 0.0;
            }
            else
            {
                warpShowTarget().store(-1.0, std::memory_order_relaxed);
                warpShowGap().store(-1.0, std::memory_order_relaxed);
                warpShowGridPostGap().store(-1.0, std::memory_order_relaxed);
            }
            std::fprintf(stderr, "[gs] field at 30 ticks: in-betweens %s (span %llu, %llu real frames with in-betweens so far; the span before: %llu fields, "
                                 "%llu in-betweens sent, %llu taken; %llu shows so far, %llu with a nominal overlap, %llu of the same moment)\n",
                         on ? "on" : "off", static_cast<unsigned long long>(m_fieldSpans), static_cast<unsigned long long>(m_fieldFrames),
                         static_cast<unsigned long long>(m_spanFields), static_cast<unsigned long long>(m_spanBetweens), static_cast<unsigned long long>(m_spanTaken),
                         static_cast<unsigned long long>(m_moments), static_cast<unsigned long long>(m_momentOverlap), static_cast<unsigned long long>(m_momentSame));
            m_spanFields = m_spanBetweens = m_spanTaken = 0;
        }

        // nft-warp phase 3: one vsync with the warp and no interpolator. The preamble is InterpVSync's (the clock); a new real frame is the one
        // whose displayed buffer changed (Interpolator::VSync's flip rule); its window's slots are asked as the interpolator's would be, the real
        // picture is kept and the slots shown by WarpReal. Another field: InterpPresent's "no new frame" present (only after about a field of silence).
        bool FrameRateBackend::WarpDirectVSync(const GSVSyncRegs &regs)
        {
            m_realPresented = false;
            m_realFfSkipped = false;
            m_frameShown = false;
            ++m_log.fields;
            m_realStart = msNow();
            m_warp = true;
            m_warpPendN = 0u;
            m_warpCut = false;
            M3Clock &c = m_c;
            ++c.fields;
            const double now = c.sim ? static_cast<double>(c.fields) * kFieldMs : msNow();
            if (c.sim)
                c.simNow = std::max(c.simNow, now);
            if (c.lastVsync >= 0.0 && !c.sim)
            {
                const double d = now - c.lastVsync;
                if (d > 0.5 * kFieldMs && d < 1.5 * kFieldMs)
                    c.fieldMs = c.fieldMs * 0.95 + d * 0.05;
            }
            c.lastVsync = now;
            c.spaceMs = m_budget.Spacing(c.periodMs, hostDisplayRefreshHz(), msNow());
            m_budget.MaybeLog("native", msNow(), m_passEma);
            c.candLen = std::min(m_fieldsSinceFrame, 2u) * (c.sim ? kFieldMs : c.fieldMs);
            const double expected = c.winStart + c.winLen;
            c.candStart = c.winStart < 0.0 || std::fabs(now - expected) > 4.0 ? now : expected + 0.1 * (now - expected);
            c.target = -1.0;
            c.asked = false;
            c.realHidden = false;
            c.given = 0u;
            if (cooked60())
                ps2xGsRequestCooked(true); // the outer front end builds the batches: this thread parses nothing
            // The displayed buffer (Interpolator::VSync's rule).
            const uint64_t pmode = regs.regset1[0];
            const bool en1 = pmode & 1u, en2 = (pmode >> 1) & 1u;
            const uint32_t fb1 = static_cast<uint32_t>(regs.regset1[7] & 0x1FFu), fb2 = static_cast<uint32_t>(regs.regset1[9] & 0x1FFu);
            bool newBuffer = false;
            for (uint32_t fb : {en1 ? fb1 : ~0u, en2 ? fb2 : ~0u})
                if (fb != ~0u && std::find(m_dispSeen.begin(), m_dispSeen.end(), fb) == m_dispSeen.end())
                {
                    m_dispSeen.push_back(fb);
                    newBuffer = true;
                }
            const bool first = m_dispSeen.empty() || m_dispLast < 0;
            const int32_t shown = static_cast<int32_t>(en2 ? fb2 : fb1);
            const bool flip = shown != m_dispLast;
            m_dispLast = shown;
            if (first || newBuffer || !flip)
            {
                m_fieldsSinceFrame += m_fieldsSinceFrame < 1024u ? 1u : 0u;
                InterpPresent(regs, false); // no new frame: the window's presents cover it (a present after about a field of silence)
                if (!m_realPresented && !m_realFfSkipped)
                    ++m_log.creditSkip;
                return !m_realFfSkipped;
            }
            // A new frame: the slots of its window (as the interpolator's ShowFrame asks them), then the real picture.
            float t = 0.0f;
            uint32_t slots = 0u;
            // PS2X_FRAME_RATE_WARP_KEEPONLY=1 (test): the keep and the real show only, no in-between slot (the real picture at once): the warp's cost without its shows.
            static const bool keepOnly = envInt("PS2X_FRAME_RATE_WARP_KEEPONLY", 0) != 0;
            // blk60-1220 PS2X_BATTLE_LOCK60 (default 1; =0 as before): in battle (the game's mode word, 8) a real frame gets no in-between
            // slot, as KEEPONLY: the real pictures at the game's 60, so the present queue cap is back at 2 there (warpBetweensLive) and the
            // boss-delay case (battle at 120 / 144) is today's 60 path's. Simulated clock (recordings, replays): never.
            static const bool battleKnob = envInt("PS2X_BATTLE_LOCK60", 1) != 0;
            static bool battleTold = false, battleWas = false;
            static uint64_t battleFrames = 0, battleSpans = 0;
            if (!battleTold)
            {
                battleTold = true;
                std::fprintf(stderr, "[gs] battle lock (PS2X_BATTLE_LOCK60): %s\n", battleKnob ? "on: no in-betweens in battle, real pictures at 60" : "off");
            }
            const bool battleNow = battleKnob && !c.sim && toa::render::gameInBattle().load(std::memory_order_relaxed);
            if (battleNow != battleWas)
            {
                battleWas = battleNow;
                battleSpans += battleNow ? 1u : 0u;
                std::fprintf(stderr, "[gs] battle lock: %s (battle %llu, %llu real frames locked so far)\n", battleNow ? "battle starts, in-betweens off" : "battle ends, in-betweens on",
                             static_cast<unsigned long long>(battleSpans), static_cast<unsigned long long>(battleFrames));
            }
            battleFrames += battleNow ? 1u : 0u;
            // The EE may have left 30 ticks since VSync. Only a successful keep primes the ring.
            const bool left30 = m_fieldArmed && !fieldAt30Ticks().load(std::memory_order_relaxed);
            if (left30)
                FieldSpan(false);
            const bool noBetween = keepOnly || battleNow || left30 || (m_fieldArmed && !m_fieldKept);
            c.lag = m_field30 && !noBetween && !c.sim ? ParkLag() : 0.0;
            // blk60c-1220 (blk60b-1220 PC arm g): real-only frames use no present grid (D1 floor, N1 post grid). The grid has no catch-up and
            // the lock drops no real picture, so one show behind stayed behind for the whole battle (every picture ~33 ms late at random);
            // without the grid the queue drains (battle delay p50 0.2 / p99 0.4 ms at 120 and 144). The fields until the next real frame keep it.
            if (noBetween != m_lockReal)
            {
                static bool lockGridTold = false;
                if (noBetween && !lockGridTold)
                {
                    lockGridTold = true;
                    std::fprintf(stderr, "[gs] battle lock: no present grid in frames without in-betweens (the queue drains)\n");
                }
                m_lockReal = noBetween;
            }
            toa::render::warpBetweensLive().store(!noBetween, std::memory_order_relaxed);
            if (noBetween)
                c.asked = true;
            while (!noBetween && slots < toa::interp::Interpolator::kMaxAsked && m_warpPendN < 16u && InterpBetween(t))
            {
                InterpPass(true);
                c.t = t;
                InterpPresent(regs, true);
                ++slots;
            }
            InterpPass(false);
            c.t = 1.0f;
            InterpPresent(regs, false);
            m_fieldsSinceFrame = 1u;
            c.winStart = c.candStart;
            c.winLen = c.candLen;
            InterpLog &log = m_log;
            ++log.frames;
            if (slots)
                ++log.interpolated;
            if (log.frames >= 600u || (m_firstSummary && log.frames >= 120u))
            {
                m_firstSummary = false;
                const uint32_t rate = nativeFrameRate();
                std::fprintf(stderr, "[gs] native frame rate %u, last %u frames: %u interpolated, %u cut, 0 skipped for cost (or fast-forward), 0 for matching over %.1f ms, "
                                     "%u passthrough; match ms p50 0.00 p99 0.00 max 0.00; in-between pass %.2f ms mean (max %.2f), real pass %.2f ms mean; %u holds ended by "
                                     "the game thread, %u fields without a present; %u presents over %u fields (warp direct: no interpolator)\n",
                             rate, log.frames, log.interpolated, log.cut, matchBudgetMs(), log.passthrough, log.passes ? log.passMs / log.passes : 0.0, log.passMaxMs,
                             log.frames ? log.realMs / log.frames : 0.0, log.holdCut, log.creditSkip, log.presents, log.fields);
                logGpuSplit();
                std::fprintf(stderr, "[gs] native interp CPU: parse 0.00 ms per frame over %u frames, match p50 0.00 ms (picture-only on; warp direct: no interpolator)\n", log.frames);
                std::fprintf(stderr, "[gs] native frame rate %u, clock: %u real passes not presented (the slot after the window went to the next frame), %u presents spaced after a late one, "
                                     "%u frames shown once (a cut or nothing moved, in the count before)\n",
                             rate, m_c.hidden, m_c.spaced, m_c.same);
                m_c.hidden = 0u;
                m_c.spaced = 0u;
                m_c.same = 0u;
                log = InterpLog{};
            }
            return !m_realFfSkipped;
        }

        // D2's 60 path after its present: the observe probe, the 1 s check and the probe start.
        void FrameRateBackend::Path60(double presentStart)
        {
            Bypass &b = m_bp;
            ++b.fields;
            bool probe = false;
            bool observed = false; // the observe probe passed: the real probe now
            Observe &o = m_obs;
            const double budget = matchBudgetMs();
            if (nativeGpuTiming().state.load(std::memory_order_relaxed) == 1)
            {
                // The GPU time of the work submitted since the last field (the timed submissions read so far): the cost of a
                // frame the CPU numbers do not show (the observe probe's check below).
                const double ns = static_cast<double>(nativeGpuTiming().ns.load(std::memory_order_relaxed));
                if (b.gpuPrevNs >= 0.0)
                {
                    const double ms = (ns - b.gpuPrevNs) * 1e-6;
                    b.gpuFieldMs = b.gpuFieldMs == 0.0 ? ms : b.gpuFieldMs * 0.9 + ms * 0.1;
                }
                b.gpuPrevNs = ns;
                if (bypassTest().gpuFieldMs > 0.0)
                    b.gpuFieldMs = bypassTest().gpuFieldMs;
            }
            {
                // The game's real frames per field (the observe's few frames start mid-frame and miss the lead-in fields).
                const uint64_t disp = (m_lastRegs.regset1[7] & 0x1ffull) | ((m_lastRegs.regset1[9] & 0x1ffull) << 9);
                if (b.dispPrev != ~0ull)
                {
                    b.fpfFields += 1.0;
                    b.fpfFlips += disp != b.dispPrev ? 1.0 : 0.0;
                    if (b.fpfFields >= 600.0)
                    {
                        b.fpfFields *= 0.5;
                        b.fpfFlips *= 0.5;
                    }
                }
                b.dispPrev = disp;
            }
            if (b.rawWait && !o.interp && b.fields >= b.rawUntil)
                b.rawWait = false; // the probe never started
            const uint32_t flipN = bypassTest().cookFlip;
            if (flipN != 0u && b.fields % flipN == 0u)
                b.flipRaw = !b.flipRaw; // test: a forced flip every flipN fields, whatever the probes do
            if (cooked60() && !o.interp && !b.rawWait)
                ps2xGsRequestCooked(!(flipN != 0u && b.flipRaw)); // D2 holds the 60 path: the outer front end builds the batches (not while a probe waits for the raw stream or the observe parses it)
            if (o.interp)
            {
                // Would the observe probe's frame (if this vsync shows one) get its in-between images?
                const uint64_t before = o.interp->Total().frames;
                float ts[3] = {};
                const double vs0 = msNow();
                toa::interp::SetPictureOnly(warpPriced());
                o.interp->VSync(reinterpret_cast<const toa::interp::VSyncRegs &>(m_lastRegs), ts, toa::interp::Interpolator::kAskSink);
                o.vsMs = std::max(o.vsMs, msNow() - vs0);
                // The game thread waits for this one on 2 vsyncs in a row (one read-back is not a load).
                o.busyRun = !m_c.noCost && waiting() ? o.busyRun + 1u : 0u;
                const bool busy = o.busyRun >= 2u;
                const toa::interp::FrameStats *st = o.interp->Total().frames != before ? o.interp->Last() : nullptr;
                bool fail = busy || ps2x::ff::active();
                const char *why = busy ? "busy" : fail ? "fast-forward" : "";
                if (!fail && ++o.fields > Observe::kMaxFields)
                {
                    fail = true; // no frame to judge in time (nothing parsed): the observe always ends
                    why = "timeout";
                }
                if (st && !fail)
                {
                    ++o.frames;
                    // The drop sink gives no present slot: a frame matched within the budget ends with
                    // Why::NoPresentSlot (not interpolated), the frame that would get its images.
                    const bool matched = st->interpolated || st->whyCode == toa::interp::Why::NoPresentSlot;
                    // A frame that stopped at the budget fails the probe at once. The soft limit (kGoodLoad of the budget):
                    // default, each matched frame must be under it; PS2X_FRAME_RATE_OBSERVE_MEDIAN=1 (measurement, default
                    // off): the median of the kGood matched frames. A scene whose frames take 2.1 ms at the median (f5) has
                    // about 4 in 10 over 2.4 ms, and one over-limit frame failed 6 of 7 probes (nftr0h).
                    const bool over = st->whyCode == toa::interp::Why::MatchOverBudget ||
                                      (matched && !observeMedian() && !m_c.sim && st->matchMs > Observe::kGoodLoad * budget);
                    if (over)
                    {
                        fail = true;
                        why = "match";
                    }
                    else
                    {
                        if (matched)
                        {
                            o.matchMs[o.good++] = st->matchMs; // o.good < kGood here
                            if (o.good >= Observe::kGood)
                            {
                                double s[Observe::kGood];
                                std::copy(o.matchMs, o.matchMs + Observe::kGood, s);
                                std::sort(s, s + Observe::kGood);
                                o.medianMs = 0.5 * (s[Observe::kGood / 2u - 1u] + s[Observe::kGood / 2u]);
                                if (observeMedian() && !m_c.sim && o.medianMs > Observe::kGoodLoad * budget)
                                {
                                    fail = true;
                                    why = "match time";
                                }
                                else if (observeMedian() && !m_c.sim && m_c.periodMs > 0.0 && b.gpuFieldMs > 0.0 &&
                                         gpuNeedMs(b, m_c, framesPerField(b)) > 0.9 * windowMs(m_c))
                                {
                                    // Every present of the window (round(window / period)) costs about a real frame's GPU time
                                    // (gpuNeedMs) and they do not fit the window: a pass the CPU can build is not one the GPU can
                                    // draw in time (hypothesis: the same scene again costs the real frame's GPU ms).
                                    fail = true;
                                    why = "gpu time";
                                }
                                else
                                {
                                    o.parseMs = o.interp->Total().parseMs;
                                    o.parseMb = o.interp->Total().bytes / 1048576.0;
                                    o.interp.reset();
                                    ++o.passed;
                                    probe = observed = true;
                                    if (bypassTest().log)
                                        std::fprintf(stderr, "[gs] native D2 observe: passed (median match %.2f ms; GPU %.2f ms per field, %.2f frames per field, window needs %.2f of %.2f)\n",
                                                     o.medianMs, b.gpuFieldMs, framesPerField(b), m_c.periodMs > 0.0 ? gpuNeedMs(b, m_c, framesPerField(b)) : 0.0, 0.9 * windowMs(m_c));
                                    logObserveTime();
                                }
                            }
                        }
                        else
                        {
                            ++o.other;
                            o.otherWhy = st->why;
                        }
                        if (!fail && !observed && o.frames >= Observe::kMaxFrames)
                        {
                            fail = true;
                            why = "no frame to match";
                        }
                    }
                }
                if (fail)
                {
                    o.parseMs = o.interp->Total().parseMs;
                    o.parseMb = o.interp->Total().bytes / 1048576.0;
                    o.interp.reset();
                    b.rawWait = false; // the stream goes back to the batches
                    o.failBytes = std::max(1.0, b.bytesEma);
                    b.probeAt = presentStart + o.backoffMs;
                    if (bypassTest().log)
                        std::fprintf(stderr, "[gs] native D2 observe: failed (%s) after %u frames (%u matched, %u not matched, "
                                             "last: %s; median match %.2f ms of %.2f allowed; GPU %.2f ms per field, %.2f frames per field, window needs %.2f of %.2f), next in %.0f s\n",
                                     why, o.frames, o.good, o.other, *o.otherWhy ? o.otherWhy : "-", o.medianMs,
                                     Observe::kGoodLoad * budget, b.gpuFieldMs, framesPerField(b), m_c.periodMs > 0.0 ? gpuNeedMs(b, m_c, framesPerField(b)) : 0.0,
                                     0.9 * windowMs(m_c), o.backoffMs / 1000.0);
                    logObserveTime();
                    if (!ps2x::ff::active())
                        o.backoffMs = std::min(o.backoffMs * 2.0, Observe::kMaxBackoffMs); // fast-forward: no failure
                }
            }
            else if (b.mode != 1 && o.failBytes > 0.0 && std::fabs(b.bytesEma - o.failBytes) > 0.25 * o.failBytes)
            {
                // The scene changed since the last failed observe probe: the next one soon again.
                o.failBytes = 0.0;
                o.backoffMs = 1000.0;
                b.probeAt = std::min(b.probeAt, presentStart);
            }
            if (b.skipGpu > 0.0 && !o.interp &&
                (std::fabs(b.gpuFieldMs - b.skipGpu) > 0.2 * b.skipGpu || std::fabs(framesPerField(b) - b.skipFpf) > 0.2 * b.skipFpf))
            {
                // The scene's GPU cost or frame rate moved since the last skip: look again soon.
                b.skipGpu = 0.0;
                o.backoffMs = 1000.0;
                b.probeAt = std::min(b.probeAt, presentStart);
            }
            // noparse-1224: never with warp direct. The first fields, before the device can warp, come through here as well; an observe started
            // then was never ended (WarpDirectVSync does not come here), and its interpolator parsed the whole GIF stream for the rest of the run.
            if (b.mode != 1 && !m_warpDirect && !o.interp && !probe && presentStart >= b.checkAt)
            {
                b.checkAt = presentStart + 1000.0;
                const double est = b.entryBytes > 0.0 ? b.entryLoad * b.bytesEma / b.entryBytes : b.entryLoad;
                if (est > 1.2)
                {
                    ++b.held;
                    // Time escape: a wrong estimate does not pin the 60 path; the probe backoff keeps a wrong try cheap.
                    probe = presentStart >= b.probeAt && presentStart >= b.entryAt + Bypass::kEscapeMs;
                }
                else
                    probe = presentStart >= b.probeAt;
            }
            if (probe && !b.forcePending && observeMedian() && !m_c.sim && m_c.periodMs > 0.0 && b.gpuFieldMs > 0.0 &&
                gpuNeedMs(b, m_c, framesPerField(b)) > 0.9 * windowMs(m_c))
            {
                // The 60 path already knows the GPU does not fit the window (the observe's GPU check would refuse): no raw switch,
                // no observe, no interpolator. The probe comes back after the backoff, or at once when the scene's GPU ms per
                // field or frames per field move by more than 20 % (a lighter scene may fit).
                probe = false;
                ++b.skipFit;
                b.skipGpu = b.gpuFieldMs;
                b.skipFpf = framesPerField(b);
                b.probeAt = presentStart + o.backoffMs;
                if (bypassTest().log && b.skipFit <= 12u)
                    std::fprintf(stderr, "[gs] native D2 probe skipped (gpu fit, %s price: needs %.2f of %.2f ms; GPU %.2f ms per field, %.2f frames per field), next in %.0f s\n",
                                 warpPriced() ? "warp" : "redraw", gpuNeedMs(b, m_c, framesPerField(b)), 0.9 * windowMs(m_c), b.gpuFieldMs, framesPerField(b), o.backoffMs / 1000.0);
                if (!ps2x::ff::active())
                    o.backoffMs = std::min(o.backoffMs * 2.0, Observe::kMaxBackoffMs);
            }
            if (!probe && cooked60() && m_cooked && bypassTest().probeAt != 0u && m_fields + 2u == bypassTest().probeAt)
                b.forcePending = true; // the forced probe also waits for the raw stream
            if ((probe || b.forcePending) && cooked60() && m_cooked)
            {
                // A probe parses the raw stream: ask for it and start once the stream has switched (the marker 2), checked
                // again at the next field.
                ps2xGsRequestCooked(false);
                if (!b.rawWait)
                {
                    b.rawWait = true;
                    b.rawUntil = b.fields + 120u;
                }
                probe = false;
                b.checkAt = presentStart;
                ++m_bp.cookWaits;
            }
            // m_fields counts this vsync after it: the next vsync is field m_fields + 2.
            const BypassTest &test = bypassTest();
            const bool forced = (test.probeAt != 0u && m_fields + 2u == test.probeAt && !(cooked60() && m_cooked)) ||
                                (b.forcePending && !m_cooked);
            if (forced)
                b.forcePending = false;
            if (probe && !observed && !forced && observeOn())
            {
                probe = false; // watch first (a test's forced probe stays the real one)
                toa::interp::Config config;
                config.matchBudgetMs = interpBudgetMs();
                config.keepFrames = false;
                const double c0 = msNow();
                o.interp = std::make_unique<toa::interp::Interpolator>(o.sink, config);
                o.ctorMs = msNow() - c0;
                o.gifMaxMs = o.vsMs = o.parseMs = o.parseMb = 0.0;
                o.frames = o.good = o.busyRun = o.other = o.fields = 0u;
                o.medianMs = 0.0;
                o.otherWhy = "";
                ++o.runs;
                if (test.log)
                    std::fprintf(stderr, "[gs] native D2 observe: start at field %llu\n", static_cast<unsigned long long>(m_fields + 2u));
            }
            probe = probe || forced;
            if (probe)
            {
                if (test.log)
                    std::fprintf(stderr, "[gs] native D2 probe: first field on the interpolator %llu\n",
                                 static_cast<unsigned long long>(m_fields + 2u));
                b.rawWait = false;
                b.quiet = true;
                InterpRestart();
                b.quiet = false;
                b.active = false;
                b.probing = true;
                b.warm = 0u;
                b.skipRun = 0u;
                ++b.probes;
                m_passEma *= 0.7; // not measured on the 60 path: a lighter scene gets a try
            }
            else if (b.fields == 120u || b.fields % 600u == 0u)
                std::fprintf(stderr, "[gs] native frame rate %u: D2 bypass (60 path) %u entries, %u probes, %u checks kept it "
                                     "(no parse), %u fields on it, %u observe probes (%u passed), %u probes skipped (gpu fit), %u presents skipped "
                                     "(GS thread behind)%s\n",
                             nativeFrameRate(), b.entered, b.probes, b.held, b.fields, o.runs, o.passed, b.skipFit, b.skipped,
                             cooked60() ? (m_cooked ? ", outer front end cooked" : ", outer front end raw") : "");
            if (b.fields == 120u || b.fields % 600u == 0u)
                logGpuSplit();
            if (bypassTest().log && (b.fields == 120u || b.fields % 600u == 0u) && b.behindHist[0] + b.behindHist[1] + b.behindHist[2] + b.behindHist[3] > 0u)
                std::fprintf(stderr, "[gs] native frame rate %u: queued vsyncs behind the presented field: 0 %u, 1 %u, 2 %u, 3 or more %u\n", nativeFrameRate(),
                             b.behindHist[0], b.behindHist[1], b.behindHist[2], b.behindHist[3]);
        }

        void FrameRateBackend::VSync(const GSVSyncRegs &regs)
        {
            m_lastRegs = regs;
            // overlay-1212: a frame rate picked in the settings panel (above 60 only): the present period follows it.
            if (const uint32_t live = live::frameRate.load(std::memory_order_relaxed); live && live != m_liveRate)
            {
                m_liveRate = live;
                double hz = live == kUnlocked ? 0.0 : static_cast<double>(live);
                if (const char *exact = std::getenv("PS2X_FRAME_RATE_HZ"); exact && *exact && hz > 0.0)
                {
                    const double h = std::atof(exact);
                    if (h > hz * 0.95 && h < hz * 1.05)
                        hz = h;
                }
                m_c.periodMs = hz > 0.0 ? 1000.0 / hz : 0.0;
                m_budget.EndWidening(msNow()); // hz-over-1218: the old rate's guard widening ends with it
                m_c.spaceMs = m_budget.Spacing(m_c.periodMs, hostDisplayRefreshHz(), msNow());
                std::fprintf(stderr, "[gs] native frame rate %u: set in the settings panel, present period %.3f ms\n", live, m_c.periodMs);
            }
            if (m_cpuMark < 0)
            {
                m_cpuMark = threadCpuNow(); // the first window of the GS thread CPU line (PS2X_WARP_STAMPS=1) starts here
                m_cpuFieldMark = m_fields;
            }
            const bool self = m_native->PresentsItself();
            if (self != m_self)
            {
                // The host window came (a new interpolator: its register shadow did not see the data sent straight)
                // or went (the main loop presents again; what is held goes to the GS now).
                if (self && m_interp)
                {
                    m_bp.quiet = true;
                    InterpRestart();
                    m_bp.quiet = false;
                }
                else
                    InterpFlush();
                m_self = self;
            }
            if (!self || !m_waitProbe || !m_interp)
            {
                if (m_field30)
                    FieldSpan(false);
                toa::render::warpBetweensLive().store(false, std::memory_order_relaxed); // blk60-1220: no in-betweens here, present queue cap 2
                gateCount(!self ? 0u : !m_waitProbe ? 1u : 2u);
                // No host window: the main loop presents (Present below). No GS thread: one present per field.
                if (cooked60() && m_cooked)
                    ps2xGsRequestCooked(false); // this path takes the raw stream
                InterpFlush();
                if (self && !(ps2x::ff::active() && msNow() - m_ffLastPresent < ps2x::ff::presentGapMs()))
                {
                    m_ffLastPresent = msNow();
                    realPresent(regs);
                }
                ++m_fields;
                return;
            }
            m_bp.bytesEma = m_bp.bytesEma * 0.9 + 0.1 * static_cast<double>(m_bp.fieldBytes);
            m_bp.fieldBytes = 0u;
            if (m_warpDirect)
            {
                m_bp.active = true; // (the 60 path's checks never hand the data to the interpolator while warp direct is on)
                if (m_fieldArmed)
                    ++m_spanFields;
                if (m_fieldArmed && !fieldAt30Ticks().load(std::memory_order_relaxed))
                {
                    FieldSpan(false);
                    warpBetweensLive().store(false, std::memory_order_relaxed);
                    if (cooked60())
                        ps2xGsRequestCooked(true);
                    // play-hang-1221: this path presents every field, and a field without a GPU target (the boot) is a slow CPU merge:
                    // the GS thread fell a hundred fields behind and whoever waited for it (the held notice) stood still. After a
                    // present of more than 33 ms, 2 fields behind: no present for up to 100 ms. Quick presents (play) are never left out.
                    const bool ff = ps2x::ff::active();
                    const double nowMs = msNow();
                    const bool late = !ff && m_behindProbe && m_behindProbe() >= 2u && m_field60PresentMs > 33.0 && nowMs - m_field60PresentEnd < 100.0;
                    if (late)
                    {
                        m_native->Flush();
                        m_sink.FieldHidden(requestOf(regs, m_shotTick.load(std::memory_order_relaxed)));
                    }
                    else if (!(ff && nowMs - m_ffLastPresent < ps2x::ff::presentGapMs()))
                    {
                        m_ffLastPresent = nowMs;
                        const PaceWait paceWait;
                        NoteMoment(nowMs);
                        realPresent(regs);
                        m_field60PresentEnd = msNow();
                        m_field60PresentMs = m_field60PresentEnd - nowMs - paceWait.ms(); // guard2-1222: pictures that wait for their time are not slow
                    }
                    ++m_fields;
                    return;
                }
                if (!ps2x::ff::active() && m_sink.WarpSupported())
                {
                    if (m_fieldArmed)
                        FieldSpan(true);
                    const bool shown = WarpDirectVSync(regs);
                    gateCount(6u);
                    if (!shown)
                        return;
                    ++m_fields;
                    return;
                }
                if (m_field30)
                    FieldSpan(false);
            }
            // blk60-1220: every path below (fast-forward, no warp support, the interpolator's own path, D2's 60 path) keeps main's
            // present queue cap 2; only WarpDirectVSync's in-betweens raise it to 4 (the value is not left from an earlier direct frame).
            toa::render::warpBetweensLive().store(false, std::memory_order_relaxed);
            if (!m_bp.active)
            {
                const uint64_t framesBefore = m_interp->Total().frames;
                const bool shown = InterpVSync(regs);
                gateCount(m_interp->Total().frames == framesBefore ? 4u : 5u);
                if (!shown)
                    return; // fast-forward skipped this field's present
                ++m_fields;
                return;
            }
            gateCount(3u);
            // D2's 60 path: one present per field, as with the knob off (fast-forward: at most ~60 a second). While
            // the GS thread is behind (the game thread has ended the next field already) this field's present is
            // skipped, as the knob-off present skips fields behind WaitPresentSlot (h1 decision B): the next field's
            // image replaces it at once, and a present's CPU cost on a slow GS host (lavapipe: 11..16 ms) would delay
            // that image and hold up the game thread. The field is counted as a shown one (FieldHidden); at most
            // kMaxSkipRun in a row, so the screen goes on while the GS thread stays behind.
            // PS2X_FRAME_RATE_SKIP_BEHIND=0: every field presented (A/B).
            const double presentStart = msNow();
            if (ps2x::ff::active())
            {
                if (presentStart - m_ffLastPresent < ps2x::ff::presentGapMs())
                    return;
                m_ffLastPresent = presentStart;
            }
            else
            {
                static const bool skipBehind = envInt("PS2X_FRAME_RATE_SKIP_BEHIND", 1) != 0;
                // PS2X_FRAME_RATE_SKIP_BEHIND_MIN=<n> (default 1 = the rule above): skip only when the game thread has ended at least n
                // more fields (nft-skip-fix: on a GS thread that is only briefly behind, n = 1 skips 2-3 % of the presents and each skip
                // is a 2-field gap; n = 2 keeps the skip for a real backlog).
                static const uint64_t skipMin = static_cast<uint64_t>(std::clamp(envInt("PS2X_FRAME_RATE_SKIP_BEHIND_MIN", 1), 1, 8));
                const uint64_t behind = m_behindProbe ? m_behindProbe() : 0u;
                if (bypassTest().log && m_behindProbe)
                    ++m_bp.behindHist[std::min<uint64_t>(behind, 3u)];
                if (skipBehind && m_behindProbe && m_bp.skipRun < Bypass::kMaxSkipRun && behind >= skipMin)
                {
                    ++m_bp.skipRun;
                    ++m_bp.skipped;
                    m_native->Flush();
                    m_sink.FieldHidden(requestOf(regs, m_shotTick.load(std::memory_order_relaxed)));
                    Path60(presentStart);
                    ++m_fields;
                    return;
                }
            }
            m_bp.skipRun = 0u;
            realPresent(regs);
            m_flushedGif = false;
            const double afterPresent = msNow();
            Path60(presentStart);
            if (bypassTest().log)
            {
                // (nftr0k) the 100-160 ms spikes of nftr0j came with each observe probe start: where does the time go? A gap
                // between two 60 path fields over 60 ms is printed with what this field's call spent (present, Path60) and the
                // observe state: a gap the call does not explain was spent before it (the GS thread waiting for data or busy).
                const double pres = afterPresent - presentStart, path = msNow() - afterPresent;
                const double gap = m_enter60 < 0.0 ? 0.0 : presentStart - m_enter60;
                if (gap > 60.0 || pres > 25.0 || path > 15.0)
                    std::fprintf(stderr, "[gs] native slow 60-path field %llu: gap %.1f ms since the field before, present %.1f ms, path60 %.1f ms (observe %s, %s)\n",
                                 static_cast<unsigned long long>(m_fields), gap, pres, path, m_obs.interp ? "running" : "off",
                                 m_bp.rawWait ? "raw requested" : m_cooked ? "cooked" : "raw");
            }
            m_enter60 = presentStart;
            ++m_fields;
        }
    }

    uint32_t nativeFrameRate()
    {
        if (const uint32_t live = live::frameRate.load(std::memory_order_relaxed)) // overlay-1212: the panel's pick
            return live;
        static const uint32_t rate = []
        {
            const char *v = std::getenv("PS2X_FRAME_RATE");
            if (!v || !*v)
                return 60u;
            if (std::strcmp(v, "unlocked") == 0)
                return kUnlocked;
            const int r = std::atoi(v);
            if (r == 60 || r == 120 || r == 144 || r == 240)
                return static_cast<uint32_t>(r);
            std::fprintf(stderr, "[gs] native frame rate: PS2X_FRAME_RATE=%s is not 60, 120, 144, 240 or unlocked: 60\n", v);
            return 60u;
        }();
        return rate;
    }

    bool fieldBetweenArmed60()
    {
#ifdef __APPLE__
        return false;
#else
        static const bool armed = []
        {
            const char *field = std::getenv("PS2X_FIELD_60");
            if (!field || (std::strcmp(field, "1") != 0 && std::strcmp(field, "2") != 0))
                return false;
            const char *rate = std::getenv("PS2X_FRAME_RATE");
            if ((rate && std::strcmp(rate, "60") != 0) || live::frameRate.load(std::memory_order_relaxed) ||
                nativeFrameRate() != 60u || std::getenv("PS2X_GS_RECORD") || simClock())
                return false;
            // Only on the warp-direct path (main sets its knobs at 60 for this): without it the wrapper would run its interpolator at 60.
            if (!warpDirect())
                return false;
            const char *v = std::getenv("PS2X_FIELD_60_FALLBACK_BETWEEN");
            const bool on = !v || std::strcmp(v, "0") != 0;
            std::fprintf(stderr, "[gs] field 30-tick in-betweens at 60 (PS2X_FIELD_60_FALLBACK_BETWEEN): %s (field60=%s)\n",
                         on ? "on" : "off", field);
            return on;
        }();
        return armed;
#endif
    }

    bool frameRateNested() { return t_nested != 0; }

    std::unique_ptr<GSRasterBackend> frameRatePlaceholder() { return std::make_unique<NullBackend>(); }

    std::unique_ptr<GSRasterBackend> wrapFrameRate(std::unique_ptr<GSRasterBackend> native, NativeFrameSink &sink)
    {
        if (!native)
            return native;
        std::fprintf(stderr, "[gs] native frame rate %u: in-between frames on (PS2X_FRAME_RATE)\n", nativeFrameRate());
        std::fprintf(stderr, "[gs] native present guard: waits for our own pacing %s (PS2X_PRESENT_GUARD_ROOM)\n",
                     presentGuardRoom() ? "count as blocked presents" : "left out");
        return std::make_unique<FrameRateBackend>(std::move(native), sink);
    }
}
