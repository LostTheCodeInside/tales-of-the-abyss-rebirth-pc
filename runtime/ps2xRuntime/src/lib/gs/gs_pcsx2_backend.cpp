#include "runtime/gs/gs_pcsx2_backend.h"
#include "ps2_host_backend.h" // before X11/Xlib.h (its None macro)
#include "runtime/gs/present_stats.h" // fps-cap-1214 (log only)
#include "runtime/gs/gs_aspect.h"
#include "runtime/ps2_movie_view.h"
#include "runtime/ps2_display_options.h" // aspectCap (#24)
#include "runtime/ps2_widescreen.h"
#include "runtime/ps2_hold.h" // gameNow
#include "runtime/ps2_async_vif.h"
#include "runtime/ps2_fast_forward.h"
#include "gif_interp.h" // src/render/interp (toa_interp): PS2X_FRAME_RATE=120
#include "interp_budget.h" // h1-budget: the presents' spacing against the display

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>
#if defined(PS2X_HAS_SDL3)
#include <SDL3/SDL_timer.h>
#endif
#if defined(__APPLE__)
#include <mach-o/dyld.h> // _NSGetExecutablePath (ExeFolder)
#endif

#if (defined(_WIN32) || defined(__linux__)) && __has_include("pcsx2gs_api.h")
#include "pcsx2gs_api.h"
#define PS2X_HAS_PCSX2_GS 1
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#define PS2X_PCSX2GS_CALL __cdecl
#else
// Linux (docs/LINUX.md): libpcsx2gs.so (Vulkan) renders into an X11 child window of the game window.
#include <X11/Xlib.h>
#include <dlfcn.h>
#define PS2X_PCSX2GS_CALL
#endif
#endif

#if PS2X_HAS_PCSX2_GS
static_assert(sizeof(GSVSyncRegs) == sizeof(Pcsx2GsPrivRegs), "GSVSyncRegs must match Pcsx2GsPrivRegs");

namespace ps2x::iop::detail
{
    void commitMemoryCards(const char *by, uint32_t id); // iop_memcard.h
    uint64_t memoryCardCommitProgress();                  // iop_memcard.h
}

namespace
{
    // PS2X_GS_ROBUST=1 (default off; the library's side is pcsx2gs_robust.h): a GS failure the library cannot recover
    // from ends the game here, memory cards committed first; a library vsync (compose + present) over 250 ms is logged.
    bool robustOn()
    {
        static const bool on = [] { const char *v = std::getenv("PS2X_GS_ROBUST"); return v && v[0] == '1' && v[1] == '\0'; }();
        return on;
    }

    void robustFatal(const char *message)
    {
        std::fprintf(stderr, "[gs] the GS cannot go on (%s): committing the memory cards, then exit 3\n", message ? message : "");
        std::fflush(stderr);
        ps2x::iop::detail::commitMemoryCards("gs-fatal", 0u);
        std::fprintf(stderr, "[gs] memory cards committed; exit 3\n");
        std::fflush(stderr);
        std::fflush(stdout);
#if defined(_WIN32)
        // ExitProcess would run pcsx2gs.dll's static destructors (access violation after a device loss, p22c): end the process here.
        TerminateProcess(GetCurrentProcess(), 3);
#endif
        std::_Exit(3);
    }

    // fps-cap-1214 (log only): every present's interval into the present-stats lines (all present paths come here).
    void presentStatsAdd(std::chrono::steady_clock::time_point start, std::chrono::steady_clock::time_point end)
    {
        static ps2x::present_stats::Window pstats{"PCSX2 GS", "present call"};
        const float hz = hostDisplayRefreshHz();
        pstats.add(std::chrono::duration<double, std::milli>(end.time_since_epoch()).count(), std::chrono::duration<double, std::milli>(end - start).count(),
                   hz > 1.0f ? 1000.0 / static_cast<double>(hz) : 0.0);
    }

    std::atomic<uint32_t> g_clientWidth{0u};
    std::atomic<uint32_t> g_clientHeight{0u};
    void movieView(const Pcsx2GsPrivRegs *regs);

    void timedVsync(const Pcsx2GsApi *api, const Pcsx2GsPrivRegs *regs)
    {
        movieView(regs);
        const auto start = std::chrono::steady_clock::now();
        api->vsync(regs);
        const auto end = std::chrono::steady_clock::now();
        presentStatsAdd(start, end);
        if (!robustOn())
            return;
        const double ms = std::chrono::duration<double, std::milli>(end - start).count();
        if (ms > 250.0)
            std::fprintf(stderr, "[gs] present took %.0f ms\n", ms);
    }

    const Pcsx2GsApi *g_api = nullptr;
    void(PS2X_PCSX2GS_CALL *g_setAspect)(uint32_t) = nullptr; // pcsx2gs_set_aspect, when the library has it
    void(PS2X_PCSX2GS_CALL *g_setCustomAspect)(float) = nullptr; // pcsx2gs_set_custom_aspect (ratios other than 4:3 and 16:9), when the library has it
    // pcsx2gs_set_crop / pcsx2gs_draws (a movie without the black bars in its frames), when the library has them
    void(PS2X_PCSX2GS_CALL *g_setCrop)(uint32_t, uint32_t) = nullptr;
    uint64_t(PS2X_PCSX2GS_CALL *g_draws)() = nullptr;
    uint64_t(PS2X_PCSX2GS_CALL *g_vramMb)() = nullptr;          // pcsx2gs_vram_mb, when the library has it
    // pcsx2gs_set_panel / pcsx2gs_present_again (the settings panel, overlay-1212), when the library has them
    void(PS2X_PCSX2GS_CALL *g_setPanel)(const uint8_t *, uint32_t, uint32_t, int32_t, int32_t, uint32_t) = nullptr;
    int(PS2X_PCSX2GS_CALL *g_presentAgain)() = nullptr;
    void(PS2X_PCSX2GS_CALL *g_setSaveIcon)(int) = nullptr; // pcsx2gs_set_save_icon, when the library has it
    const std::chrono::steady_clock::time_point g_processStart = std::chrono::steady_clock::now();

    // PS2X_ASPECT (toa.ini [Display] Aspect) -> the library, at open and after a movie.
    void applyAspectEnv(bool log)
    {
        if (const char *aspect = std::getenv("PS2X_ASPECT"); aspect && *aspect)
        {
            const std::string value(aspect);
            // The wide view's modes other than 16:9 are a free ratio in PCSX2
            const float custom = value == "16:9" ? 0.0f : ps2_widescreen::ratio(value);
            if (custom > 0.0f && g_setCustomAspect)
            {
                g_setCustomAspect(custom);
                if (log)
                    std::fprintf(stderr, "[gs] aspect ratio: %s (PS2X_ASPECT)\n", value.c_str());
            }
            else
            {
                const ps2x::gs::Aspect mode = custom > 0.0f        ? ps2x::gs::Aspect::Stretch
                                              : value == "stretch" ? ps2x::gs::Aspect::Stretch
                                              : value == "16:9"    ? ps2x::gs::Aspect::R16_9
                                                                   : ps2x::gs::Aspect::R4_3;
                ps2x::gs::setAspect(mode);
                if (!log)
                    return;
                if (custom > 0.0f)
                    std::fprintf(stderr, "[gs] aspect ratio: stretch (PS2X_ASPECT %s: the PCSX2 GS library has no "
                                         "pcsx2gs_set_custom_aspect)\n", value.c_str());
                else
                    std::fprintf(stderr, "[gs] aspect ratio: %s (PS2X_ASPECT)\n",
                                 mode == ps2x::gs::Aspect::Stretch ? "stretch" : mode == ps2x::gs::Aspect::R16_9 ? "16:9" : "4:3");
            }
        }
    }

    // How many of the game's own pictures were shown so far: a flip after more draws than a movie frame, a clear and
    // the library's own merges need (ps2_movie_view::Reader ends a stopped movie's rows there).
    uint64_t gamePictures(const Pcsx2GsPrivRegs *regs)
    {
        static uint64_t lastDraws = 0u, lastFb = 0u, pictures = 0u;
        static bool drawn = false;
        const uint64_t draws = g_draws();
        const uint64_t fb = regs->regset1[(regs->regset1[0] & 1u) ? 7 : 9]; // DISPFB1 / DISPFB2
        if (draws - lastDraws > 8u)
            drawn = true;
        if (fb != lastFb && drawn)
        {
            ++pictures;
            drawn = false;
        }
        lastDraws = draws;
        lastFb = fb;
        return pictures;
    }

    // A movie (ps2_movie_view.h): only the rows of its frame that hold the picture (the library's own crop, which keeps
    // the picture's shape), and 4:3 for the whole frame whatever the aspect choice for the game, but not with stretch.
    // GS thread, before a present.
    void movieView(const Pcsx2GsPrivRegs *regs)
    {
        static ps2_movie_view::Reader reader;
        // The clock that stands still while the settings panel holds the game: a movie held for longer than a second keeps its rows.
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(ps2x::hold::gameNow().time_since_epoch()).count();
        const uint64_t tick = static_cast<uint64_t>(ms) / 16u;
        ps2_movie_view::Rows rows = reader.read(tick);
        if (g_setCrop && g_draws)
        {
            // A stopped movie's last frame keeps its rows while the display has the size it had for the movie (512x448).
            static uint64_t size[2] = {};
            if (rows.count)
            {
                size[0] = regs->regset1[8]; // DISPLAY1, DISPLAY2
                size[1] = regs->regset1[10];
            }
            const bool same = size[0] == regs->regset1[8] && size[1] == regs->regset1[10];
            rows = reader.read(tick, same ? 512u : 0u, same ? ps2_movie_view::kFrameRows : 0u, gamePictures(regs));
            const uint32_t top = rows.count ? rows.top : 0u;
            const uint32_t bottom = rows.count && rows.top + rows.count < ps2_movie_view::kFrameRows ? ps2_movie_view::kFrameRows - rows.top - rows.count : 0u;
            static uint32_t shownTop = 0u, shownBottom = 0u;
            if (top != shownTop || bottom != shownBottom)
            {
                shownTop = top;
                shownBottom = bottom;
                g_setCrop(top, bottom);
            }
            // Stretch: the rows fill the window too (the library's crop alone keeps their shape in it).
            static const bool stretch = []
            {
                const char *v = std::getenv("PS2X_ASPECT");
                return v && std::strcmp(v, "stretch") == 0;
            }();
            static float filled = 0.0f;
            const uint32_t w = g_clientWidth.load(std::memory_order_relaxed), h = g_clientHeight.load(std::memory_order_relaxed);
            const float fill = stretch && g_setCustomAspect && top + bottom != 0u && w && h
                                   ? static_cast<float>(w) / static_cast<float>(h) * static_cast<float>(rows.count) / static_cast<float>(ps2_movie_view::kFrameRows)
                                   : 0.0f;
            if (fill != filled)
            {
                filled = fill;
                if (fill > 0.0f)
                    g_setCustomAspect(fill);
                else
                    applyAspectEnv(false);
            }
        }
        static const bool ownAspect = []
        {
            const char *v = std::getenv("PS2X_ASPECT");
            return v && *v && std::strcmp(v, "stretch") != 0 && std::strcmp(v, "4:3") != 0;
        }();
        if (!ownAspect)
            return;
        static int shown = 0; // 0 the game's choice, 1 a movie or the boot logos (4:3), 2 a skit under a wider wide view (16:9, #24)
        const bool movie = rows.count != 0u;
        const float cap = ps2_host_display::aspectCap();
        const int want = movie || (cap > 0.0f && cap <= ps2_widescreen::kGameRatio) ? 1 : cap > 0.0f ? 2 : 0;
        if (want == shown)
            return;
        shown = want;
        if (want == 1)
            ps2x::gs::setAspect(ps2x::gs::Aspect::R4_3);
        else if (want == 2 && g_setCustomAspect)
            g_setCustomAspect(16.0f / 9.0f);
        else if (want == 2)
            ps2x::gs::setAspect(ps2x::gs::Aspect::R16_9);
        else
            applyAspectEnv(false);
    }

#if defined(_WIN32)
    HWND g_parent = nullptr;
    HWND g_child = nullptr;
#else
    // The main thread's own X11 connection (GLFW's stays GLFW's); the library opens another one on the GS thread.
    Display *g_display = nullptr;
    Window g_parent = 0;
    Window g_child = 0;
#endif
    std::atomic<uint64_t> g_presents{0u};

    std::filesystem::path exeDirectory() { return GSPcsx2Backend::ExeFolder(); }

    std::string utf8(const std::filesystem::path &path)
    {
        const std::u8string text = path.u8string();
        return std::string(reinterpret_cast<const char *>(text.data()), text.size());
    }

    int envInt(const char *name, int fallback)
    {
        const char *value = std::getenv(name);
        return (value && *value) ? std::atoi(value) : fallback;
    }

    // D2 (finding 021): while the in-between images do not fit (passes skipped for cost or matching, the game thread
    // waiting for this one), the GIF data and vsyncs go straight to PCSX2's GS as at 60 - no hold, no parse, so the
    // GS draws while the EE produces. Every second a check from the GIF bytes alone: the load at the entry (cost or
    // match against its limit) scaled by the bytes per field now against then; clearly over (> 1.2) -> nothing is
    // parsed. Otherwise a probe starts the interpolator again, at most after 1 s, then 2, 4, 8 s while probes fail.
    // GS thread only (one PCSX2 back end).
    struct Bypass
    {
        int mode = -1;           // PS2X_FRAME_RATE_BYPASS (A/B only): 0 never, 1 always, unset: auto
        bool active = false;     // the 60 path
        bool probing = false;    // the interpolator was started again to try
        bool quiet = false;      // InterpRestart for a probe: the summaries and this state are kept
        uint32_t bad = 0;        // frames in a row skipped for cost or matching
        uint32_t warm = 0;       // probe frames shown without a decision (no previous frame yet, ...)
        double backoffMs = 1000.0;
        std::chrono::steady_clock::time_point probeAt{}, checkAt{};
        uint64_t fieldBytes = 0;  // GIF bytes since the last vsync
        double bytesEma = 0.0;    // GIF bytes per field
        double entryBytes = 0.0, entryLoad = 0.0; // at the entry; load 0: not known (the game thread waited)
        std::chrono::steady_clock::time_point entryAt{}; // when the 60 path was entered (the time escape counts from it)
        uint32_t entered = 0, probes = 0, fields = 0, held = 0; // summary: entries, probes, fields on the 60 path,
                                                                // checks that kept it (no parse)
        static constexpr uint32_t kBadFrames = 3u, kWarmFrames = 8u;
        static constexpr double kMaxBackoffMs = 8000.0;
        static constexpr int64_t kEscapeMs = 8000; // a probe at least this long after the entry, whatever the estimate
    };
    // The module's match budget (the matching stops there). PS2X_FRAME_RATE_MATCH_BUDGET_MS=<ms>: tests only (a host
    // that stops the match, to see the D2 entry and probe of a stopped match); unset or invalid: 4 ms.
    const double kMatchBudgetMs = []
    {
        const char *v = std::getenv("PS2X_FRAME_RATE_MATCH_BUDGET_MS");
        const double ms = v ? std::atof(v) : 0.0;
        return ms > 0.0 && ms <= 100.0 ? ms : 4.0;
    }();
    Bypass g_bp;
    // D2 observe probe (PS2X_FRAME_RATE_OBSERVE=0: the old probe, A/B only): on the 60 path a probe first starts a
    // second interpolator that sees the same GIF data and vsyncs but sends nothing (the GS already has them) and
    // matches each frame. The output is the 60 path's, so a probe that fails costs no frame (a real probe holds a
    // frame: one ~46 ms interval on the PC, fight-boss d4-1111). Only after kGood frames that would get their
    // in-between images (match within 0.6 x the budget) does the real probe start. A failed one: next try after
    // 2, 4, ... up to 64 s, back to 1 s once the GIF bytes per field move by a quarter. GS thread only, as g_bp.
    class DropSink final : public toa::interp::Sink
    {
    public:
        void Gif(const uint8_t *, uint32_t) override {}
        void VSync(const toa::interp::VSyncRegs &, bool, float) override {}
    };
    struct Observe
    {
        std::unique_ptr<DropSink> sink;
        std::unique_ptr<toa::interp::Interpolator> interp; // set while observing
        uint32_t frames = 0, good = 0, busyRun = 0;
        uint32_t other = 0; const char *otherWhy = ""; // frames that decide nothing (the log)
        double backoffMs = 1000.0;
        double failBytes = 0.0; // bytes per field at the last failed one (0: none)
        uint32_t runs = 0, passed = 0; // summary
        static constexpr uint32_t kGood = 4u, kMaxFrames = 12u;
        static constexpr double kMaxBackoffMs = 64000.0, kGoodLoad = 0.6;
    };
    Observe g_obs;
    bool observeOn()
    {
        static const bool on = envInt("PS2X_FRAME_RATE_OBSERVE", 1) != 0;
        return on;
    }
    // M3: GIF data went to the GS outside a pass (the interpolator flushed it: its first vsyncs after a restart or a
    // D2 probe, a draw into the buffer on screen, a read-back) since the last present. Such a vsync shows a new image
    // as at 60, so it is presented even when no frame of its own was shown. GS thread only, as g_bp.
    bool g_flushedGif = false;

    // Tests only (m2_gate.py), none of them in toa.ini or the launcher:
    // - PS2X_FRAME_RATE_PROBE_AT=<field>: a D2 probe whose first vsync on the interpolator is that field (also with
    //   PS2X_FRAME_RATE_BYPASS=1), for a repro at a snapshot field.
    // - PS2X_FRAME_RATE_FLUSH_PRESENT=0 (A/B): the old present after a flush (skipped when the screen had one within
    //   0.9 field), to show that the test catches it.
    // - PS2X_FRAME_RATE_BYPASS_LOG=1: one line per D2 entry and probe, with its field.
    struct BypassTest
    {
        uint64_t probeAt = 0;
        bool flushPresent = true;
        bool log = false;
    };
    const BypassTest &bypassTest()
    {
        static const BypassTest t = []
        {
            BypassTest v;
            v.probeAt = static_cast<uint64_t>(std::max(0, envInt("PS2X_FRAME_RATE_PROBE_AT", 0)));
            v.flushPresent = envInt("PS2X_FRAME_RATE_FLUSH_PRESENT", 1) != 0;
            v.log = envInt("PS2X_FRAME_RATE_BYPASS_LOG", 0) != 0;
            return v;
        }();
        return t;
    }

#if defined(_WIN32)
    // The child window only shows the GS output: mouse input goes through to the game window (HTTRANSPARENT works
    // because both belong to the main thread, which also pumps this window's messages).
    LRESULT CALLBACK ChildProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
    {
        switch (msg)
        {
        case WM_NCHITTEST:
            return HTTRANSPARENT;
        case WM_ERASEBKGND:
            return 1;
        default:
            return DefWindowProcW(hwnd, msg, wparam, lparam);
        }
    }
#else
    // The game window's client size (X11).
    void parentSize(uint32_t &width, uint32_t &height)
    {
        XWindowAttributes attributes{};
        XGetWindowAttributes(g_display, g_parent, &attributes);
        width = static_cast<uint32_t>(std::max(1, attributes.width));
        height = static_cast<uint32_t>(std::max(1, attributes.height));
    }
#endif

    // PS2X_GIF_DUMP=<start seconds>:<fields>:<file>: the GIF stream sent to PCSX2's GS, from the first vsync after
    // <start seconds> of run time, for <fields> fields. Records (little endian): 'M' u32 size + GS local memory at the
    // start, 'G' u32 size + GIF qwords as sent, 'V' u32 size + u64 field + GSVSyncRegs at each vsync.
    // tools/gif_dump.py lists the draws.
    struct GifDump
    {
        double startSeconds = 0.0;
        uint64_t fields = 0u;
        std::FILE *file = nullptr;
        bool active = false;
        bool done = false;
    };

    GifDump &gifDump()
    {
        static GifDump dump = []
        {
            GifDump result;
            const char *value = std::getenv("PS2X_GIF_DUMP");
            unsigned long long fields = 0u;
            char path[512]{};
            if (value && std::sscanf(value, "%lf:%llu:%511[^\n]", &result.startSeconds, &fields, path) == 3)
            {
                result.fields = fields;
                result.file = std::fopen(path, "wb");
            }
            result.done = result.file == nullptr;
            return result;
        }();
        return dump;
    }

    void gifDumpRecord(char type, const void *data, uint32_t size, const void *prefix = nullptr, uint32_t prefixSize = 0u)
    {
        GifDump &dump = gifDump();
        const uint32_t total = size + prefixSize;
        std::fputc(type, dump.file);
        std::fwrite(&total, 4, 1, dump.file);
        if (prefixSize)
            std::fwrite(prefix, 1, prefixSize, dump.file);
        std::fwrite(data, 1, size, dump.file);
    }

    // Bytes per pixel in a host <-> local transfer (PCSX2's trbpp).
    uint32_t transferBits(uint32_t psm)
    {
        switch (psm)
        {
        case 0x00u: case 0x30u: return 32u;
        case 0x01u: case 0x31u: return 24u;
        case 0x02u: case 0x0Au: case 0x32u: case 0x3Au: return 16u;
        case 0x13u: case 0x1Bu: return 8u;
        case 0x14u: case 0x24u: case 0x2Cu: return 4u;
        default: return 32u;
        }
    }
}

// PS2X_FRAME_TIMES with PCSX2's GS: one row per present (vsync), in the columns of the host loop's file (ps2_runtime.cpp)
// so tools/pacing_summary.py and image_cadence.py read it. The image is not hashed (a GPU readback per frame): a field
// counts as a new image when the game flipped (the EE changed DISPFB1/2) since the previous present and drawing data
// (>= 4 KB of GIF) came since the previous flip, as the console shows a new image only at a flip. Counting the fields
// that received drawing data counted a frame drawn across two fields (PS2X_MTVU_VBLANK_WAIT=cadence) twice. The
// DISPFB values at the vsync are not enough: the world map at times flips twice within a field. Two flips since the
// previous present count one now and one at the next present (a flip that landed just after a vsync comes with the
// next field's; 60 fps battles lost 0.3 images/s without the carry). A game that draws without flipping (no flip for 8
// presents) falls back to a field that received drawing data.
bool ps2xHostVsync(std::chrono::steady_clock::time_point &lastVblank, std::chrono::nanoseconds &period) noexcept; // Kernel/host_vsync.cpp

void GSPcsx2Backend::WriteFrameTime(std::chrono::steady_clock::time_point presentStart, bool flipped, bool between)
{
    static std::FILE *file = []() -> std::FILE *
    {
        const char *path = std::getenv("PS2X_FRAME_TIMES");
        std::FILE *f = (path && *path) ? std::fopen(path, "w") : nullptr;
        if (f)
            std::fputs("seconds,field,source_sequence,render_revision,new_source,interval_ms,submit_ms,swap_ms,shared,hash_valid,image_hash,image_changed,start_phase_ms,end_phase_ms,vsync_age_ms\n", f);
        return f;
    }();
    if (!file)
        return;
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - g_processStart).count();
    const double interval = m_lastPresent.time_since_epoch().count() ? std::chrono::duration<double, std::milli>(now - m_lastPresent).count() : 0.0;
    const double present = std::chrono::duration<double, std::milli>(now - presentStart).count();
    const uint64_t drawn = m_gifBytes - m_gifBytesAtPresent;
    bool changed = false;
    if (between)
        changed = true; // PS2X_FRAME_RATE: an in-between image is a new image; the flip counting stays with the real ones
    else if (flipped)
    {
        changed = m_gifBytes - m_gifBytesAtFlip >= 4096u;
        m_gifBytesAtFlip = m_gifBytes;
        m_presentsSinceFlip = 0u;
    }
    else
    {
        m_presentsSinceFlip += m_presentsSinceFlip < 8u ? 1u : 0u;
        changed = m_presentsSinceFlip >= 8u && drawn >= 4096u;
    }
    // Where the present started and ended within the monitor's refresh (ms after its last vblank; -1 = unknown).
    double startPhase = -1.0;
    double endPhase = -1.0;
    std::chrono::steady_clock::time_point lastVblank;
    std::chrono::nanoseconds period{};
    if (ps2xHostVsync(lastVblank, period) && period.count() > 0)
    {
        auto phase = [&](std::chrono::steady_clock::time_point t)
        {
            const int64_t ns = std::chrono::duration_cast<std::chrono::nanoseconds>(t - lastVblank).count() % period.count();
            return static_cast<double>(ns < 0 ? ns + period.count() : ns) / 1e6;
        };
        startPhase = phase(presentStart);
        endPhase = phase(now);
    }
    // From the game thread ending the field to this present's start: the GS thread's backlog plus a PS2X_PRESENT_PACE
    // hold (-1 = unknown). An image that is late here with a small age was late on the EE.
    const double vsyncAge = m_vsyncIssued.time_since_epoch().count()
                                ? std::chrono::duration<double, std::milli>(presentStart - m_vsyncIssued).count()
                                : -1.0;
    std::fprintf(file, "%.6f,%llu,%llu,0,-1,%.4f,%.4f,0,0,1,%llu,%d,%.3f,%.3f,%.3f\n", seconds, static_cast<unsigned long long>(m_fields + 1u),
                 static_cast<unsigned long long>(m_fields + 1u), interval, present, static_cast<unsigned long long>(drawn),
                 changed ? 1 : 0, startPhase, endPhase, vsyncAge);
    m_lastPresent = now;
    if (!between)
        m_gifBytesAtPresent = m_gifBytes;
}

bool GSPcsx2Backend::Requested()
{
    static const bool requested = []
    {
        // The default since PROGRESS §85; PS2X_GS_RENDERER=nativo (config.ini Renderizador=nativo) keeps the port's GS.
        const char *value = std::getenv("PS2X_GS_RENDERER");
        std::string name = (value && *value) ? value : "pcsx2";
        std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (name != "pcsx2")
            return false;
#if defined(_WIN32)
        const std::filesystem::path dll = exeDirectory() / "pcsx2gs.dll";
        HMODULE module = LoadLibraryW(dll.c_str());
        if (!module)
        {
            std::fprintf(stderr, "[gs] PS2X_GS_RENDERER=pcsx2 but %s did not load (error %lu); using the built-in GS\n",
                         dll.string().c_str(), GetLastError());
            return false;
        }
        const auto symbol = [module](const char *name) { return reinterpret_cast<void *>(GetProcAddress(module, name)); };
#else
        const std::filesystem::path dll = exeDirectory() / "libpcsx2gs.so";
        void *module = dlopen(dll.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!module)
        {
            std::fprintf(stderr, "[gs] PS2X_GS_RENDERER=pcsx2 but %s did not load (%s); using the built-in GS\n",
                         dll.string().c_str(), dlerror());
            return false;
        }
        const auto symbol = [module](const char *name) { return dlsym(module, name); };
#endif
        const auto getApi = reinterpret_cast<Pcsx2GsGetApiFn>(symbol("pcsx2gs_get_api"));
        g_api = getApi ? getApi(PCSX2GS_API_VERSION) : nullptr;
        g_setAspect = reinterpret_cast<void(PS2X_PCSX2GS_CALL *)(uint32_t)>(symbol("pcsx2gs_set_aspect"));
        g_setCustomAspect = reinterpret_cast<void(PS2X_PCSX2GS_CALL *)(float)>(symbol("pcsx2gs_set_custom_aspect"));
        g_setCrop = reinterpret_cast<void(PS2X_PCSX2GS_CALL *)(uint32_t, uint32_t)>(symbol("pcsx2gs_set_crop"));
        g_draws = reinterpret_cast<uint64_t(PS2X_PCSX2GS_CALL *)()>(symbol("pcsx2gs_draws"));
        g_vramMb = reinterpret_cast<uint64_t(PS2X_PCSX2GS_CALL *)()>(symbol("pcsx2gs_vram_mb"));
        g_setPanel = reinterpret_cast<void(PS2X_PCSX2GS_CALL *)(const uint8_t *, uint32_t, uint32_t, int32_t, int32_t, uint32_t)>(
            symbol("pcsx2gs_set_panel"));
        g_presentAgain = reinterpret_cast<int(PS2X_PCSX2GS_CALL *)()>(symbol("pcsx2gs_present_again"));
        g_setSaveIcon = reinterpret_cast<void(PS2X_PCSX2GS_CALL *)(int)>(symbol("pcsx2gs_set_save_icon"));
        if (robustOn())
        {
            using SetFatal = void(PS2X_PCSX2GS_CALL *)(void (*)(const char *));
            if (const auto setFatal = reinterpret_cast<SetFatal>(symbol("pcsx2gs_set_fatal_handler")))
                setFatal(robustFatal);
            using SetProgress = void(PS2X_PCSX2GS_CALL *)(uint64_t (*)());
            if (const auto setProgress = reinterpret_cast<SetProgress>(symbol("pcsx2gs_set_fatal_progress")))
                setProgress(ps2x::iop::detail::memoryCardCommitProgress);
            std::fprintf(stderr, "[gs] PS2X_GS_ROBUST=1: %s\n",
                         symbol("pcsx2gs_set_fatal_handler") ? "on" : "the library has no pcsx2gs_set_fatal_handler (older dll)");
        }
        if (!g_api)
        {
            std::fprintf(stderr, "[gs] %s has no matching pcsx2gs_get_api (version %u); using the built-in GS\n",
                         dll.filename().string().c_str(), PCSX2GS_API_VERSION);
            return false;
        }
        std::fprintf(stderr, "[gs] renderer: PCSX2 GS (%s)\n", dll.filename().string().c_str());
        return true;
    }();
    return requested;
}

void GSPcsx2Backend::AttachHostWindow(const HostNativeWindow &parent)
{
    if (!Requested() || parent.kind == HostNativeWindow::Kind::Unknown || g_child)
        return;
#if defined(_WIN32)
    if (parent.kind != HostNativeWindow::Kind::Win32 || !parent.window)
    {
        std::fprintf(stderr, "[gs] PCSX2 GS: the game window is not a Win32 window\n");
        return;
    }
    g_parent = reinterpret_cast<HWND>(static_cast<uintptr_t>(parent.window));
    // The game window must not paint over its child (GLFW already sets WS_CLIPCHILDREN; made sure here).
    SetWindowLongPtrW(g_parent, GWL_STYLE, GetWindowLongPtrW(g_parent, GWL_STYLE) | WS_CLIPCHILDREN);
    WNDCLASSW wc{};
    wc.lpfnWndProc = ChildProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"ps2x_pcsx2_gs";
    RegisterClassW(&wc);
    RECT rect{};
    GetClientRect(g_parent, &rect);
    const uint32_t width = static_cast<uint32_t>(std::max<LONG>(1, rect.right - rect.left));
    const uint32_t height = static_cast<uint32_t>(std::max<LONG>(1, rect.bottom - rect.top));
    g_child = CreateWindowExW(WS_EX_NOPARENTNOTIFY, wc.lpszClassName, L"", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS, 0, 0,
                              static_cast<int>(width), static_cast<int>(height), g_parent, nullptr, wc.hInstance, nullptr);
    if (!g_child)
    {
        std::fprintf(stderr, "[gs] PCSX2 GS: child window creation failed (error %lu)\n", GetLastError());
        return;
    }
    g_clientWidth.store(width);
    g_clientHeight.store(height);
#else
    // parent: the X11 window of the host window. The child selects no input, so the pointer events go on to the game window (X11
    // propagates them to the first ancestor that selected them), and the keyboard focus stays on the game window.
    g_display = XOpenDisplay(nullptr);
    if (!g_display)
    {
        std::fprintf(stderr, "[gs] PCSX2 GS: cannot open the X11 display\n");
        return;
    }
    g_parent = parent.kind == HostNativeWindow::Kind::X11 ? static_cast<Window>(parent.window) : Window{0};
    if (!g_parent)
    {
        std::fprintf(stderr, "[gs] PCSX2 GS: the game window is not an X11 window\n");
        return;
    }
    uint32_t width = 1u, height = 1u;
    parentSize(width, height);
    XSetWindowAttributes attributes{};
    attributes.background_pixel = BlackPixel(g_display, DefaultScreen(g_display));
    g_child = XCreateWindow(g_display, g_parent, 0, 0, width, height, 0, CopyFromParent, InputOutput, CopyFromParent,
                            CWBackPixel, &attributes);
    if (!g_child)
    {
        std::fprintf(stderr, "[gs] PCSX2 GS: child window creation failed\n");
        return;
    }
    XMapWindow(g_display, g_child);
    XSync(g_display, False); // the window exists before the GS thread makes a Vulkan surface for it
    g_clientWidth.store(width);
    g_clientHeight.store(height);
#endif
}

void GSPcsx2Backend::HostTick()
{
    if (!g_child)
        return;
#if defined(_WIN32)
    RECT rect{};
    GetClientRect(g_parent, &rect);
    const uint32_t width = static_cast<uint32_t>(std::max<LONG>(1, rect.right - rect.left));
    const uint32_t height = static_cast<uint32_t>(std::max<LONG>(1, rect.bottom - rect.top));
#else
    uint32_t width = 1u, height = 1u;
    parentSize(width, height);
#endif
    if (width == g_clientWidth.load(std::memory_order_relaxed) && height == g_clientHeight.load(std::memory_order_relaxed))
        return;
#if defined(_WIN32)
    SetWindowPos(g_child, nullptr, 0, 0, static_cast<int>(width), static_cast<int>(height), SWP_NOZORDER | SWP_NOACTIVATE);
#else
    XResizeWindow(g_display, g_child, width, height);
    XFlush(g_display);
#endif
    g_clientWidth.store(width, std::memory_order_relaxed);
    g_clientHeight.store(height, std::memory_order_relaxed);
}

bool GSPcsx2Backend::Active()
{
    return g_child != decltype(g_child){};
}

void GSPcsx2Backend::SetOsd(const char *top, uint32_t topRgba, float topAlpha, const char *bottom)
{
    if (g_api && g_child)
        g_api->set_osd(top, topRgba, topAlpha, bottom);
}

void GSPcsx2Backend::SetMenu(void *draw, void *user)
{
    if (g_api)
        g_api->set_menu(reinterpret_cast<Pcsx2GsMenuFn>(draw), user);
}

void GSPcsx2Backend::SetMenuInput(const void *input)
{
    if (g_api && input)
        g_api->menu_input(static_cast<const Pcsx2GsMenuInput *>(input));
}

uint64_t GSPcsx2Backend::Presents()
{
    return g_presents.load(std::memory_order_relaxed);
}

uint64_t GSPcsx2Backend::VramMB()
{
    return (g_api && g_vramMb) ? g_vramMb() : 0u;
}

bool GSPcsx2Backend::PanelSupported()
{
    return g_api && g_setPanel && g_presentAgain && Active();
}

bool GSPcsx2Backend::PanelArea(uint32_t &width, uint32_t &height)
{
    width = g_clientWidth.load(std::memory_order_relaxed);
    height = g_clientHeight.load(std::memory_order_relaxed);
    return PanelSupported() && width && height;
}

void GSPcsx2Backend::PanelShow(const uint8_t *rgba, uint32_t width, uint32_t height, int32_t x, int32_t y, uint32_t dimRgba)
{
    if (g_api && g_setPanel)
        g_setPanel(rgba, width, height, x, y, dimRgba);
}

void GSPcsx2Backend::SetSaveIcon(bool on)
{
    static bool last = false;
    if (g_api && g_setSaveIcon && on != last)
    {
        last = on;
        g_setSaveIcon(on ? 1 : 0);
    }
}

bool GSPcsx2Backend::RepresentLast()
{
    if (!m_open || !g_api || !g_presentAgain)
        return false;
    // A window resize while held: hand it to the library as VSync does; the present waits for the next tick.
    const uint32_t width = g_clientWidth.load(std::memory_order_relaxed);
    const uint32_t height = g_clientHeight.load(std::memory_order_relaxed);
    if (width != m_width || height != m_height)
    {
        m_width = width;
        m_height = height;
        if (width && height)
            g_api->resize(width, height);
        return false;
    }
    return g_presentAgain() != 0;
}

namespace
{
    bool g_hostUiVisible = false;
}

void GSPcsx2Backend::SetHostUiVisible(bool visible)
{
    if (!g_child || g_hostUiVisible == visible)
        return;
    g_hostUiVisible = visible;
#if defined(_WIN32)
    ShowWindow(g_child, visible ? SW_HIDE : SW_SHOWNA);
#else
    if (visible)
        XUnmapWindow(g_display, g_child);
    else
        XMapWindow(g_display, g_child);
    XFlush(g_display);
#endif
}

bool GSPcsx2Backend::HostUiVisible()
{
    return g_hostUiVisible;
}

GSPcsx2Backend::GSPcsx2Backend() = default;

GSPcsx2Backend::~GSPcsx2Backend()
{
    g_obs.interp.reset(); // an observe interpolator must not outlive the backend
    if (m_open && g_api)
        g_api->close();
}

// The shader cache folder in dataDir: shadercache\. Builds before 0.1.0 named it shadercache_pcsx2\: when only that one
// exists it is renamed once (the compiled shaders are kept); if the rename fails (a file open elsewhere, no write
// right) the old folder stays in use. No cache file is ever deleted here.
static std::filesystem::path shaderCacheFolder(const std::filesystem::path &dataDir)
{
    const std::filesystem::path cache = dataDir / "shadercache";
    const std::filesystem::path old = dataDir / "shadercache_pcsx2";
    std::error_code ec;
    if (std::filesystem::exists(cache, ec) || !std::filesystem::is_directory(old, ec))
        return cache;
    std::filesystem::rename(old, cache, ec);
    if (!ec)
    {
        std::fprintf(stderr, "[gs] shader cache: shadercache_pcsx2 renamed to shadercache\n");
        return cache;
    }
    std::fprintf(stderr, "[gs] shader cache: could not rename shadercache_pcsx2 (%s): it stays in use\n", ec.message().c_str());
    return old;
}

// Opened on the GS thread at its first command, not from Initialize: the main thread (which owns the window and
// pumps its messages) is then free while DXGI creates the swap chain.
bool GSPcsx2Backend::EnsureOpen()
{
    if (m_open)
        return true;
    if (m_failed || !g_api || !g_child)
        return false;
    const std::filesystem::path dir = exeDirectory();
    const std::string resources = utf8(dir / "resources");
    // PS2X_DATA_DIR: a folder for the player's files when the executable's folder is read-only (an installed copy);
    // the shader cache and the HD textures go there. Unset: the executable's folder.
    const char *dataDirValue = std::getenv("PS2X_DATA_DIR");
    const std::filesystem::path dataDir = (dataDirValue && *dataDirValue) ? std::filesystem::path(dataDirValue) : dir;
    const std::filesystem::path cacheDir = shaderCacheFolder(dataDir);
    std::error_code ec;
    std::filesystem::create_directories(cacheDir, ec);
    const std::string cache = utf8(cacheDir);
    m_width = g_clientWidth.load();
    m_height = g_clientHeight.load();
    Pcsx2GsOpenParams params{};
    params.hwnd = reinterpret_cast<void *>(g_child);
    params.width = m_width;
    params.height = m_height;
    params.scale = static_cast<float>(std::clamp(envInt("PS2X_GS_SCALE", 1), 1, 8));
    params.resources = resources.c_str();
    params.cache = cache.c_str();
#if defined(_WIN32) || defined(__APPLE__)
    // mailbox: no tearing, no wait. macOS: MoltenVK on a CAMetalLayer; VKSwapChain::SelectPresentMode takes FIFO when
    // mailbox is not offered.
    constexpr int kDefaultVsync = 2;
#else
    // Linux: present without waiting. NVIDIA offers no mailbox for an X11 window under XWayland, so PCSX2 fell back to
    // FIFO, which made the GS thread wait for the compositor: a 4-fighter fight at ~52 frames/s (minimum 30) instead of
    // 59.7 (docs/LINUX.md). The desktop compositor shows the latest image, as mailbox would.
    constexpr int kDefaultVsync = 0;
#endif
    params.vsync = static_cast<uint32_t>(std::clamp(envInt("PS2X_PCSX2_VSYNC", kDefaultVsync), 0, 2));
    std::fprintf(stderr, "[gs] PCSX2 GS: PS2X_PCSX2_VSYNC=%u (0 immediate, 1 FIFO, 2 mailbox or FIFO)\n", params.vsync);
    params.stretch = envInt("PS2X_PCSX2_STRETCH", 0) != 0 ? 1u : 0u;
    // Image options (pcsx2gs_api.h): PS2X_PCSX2_<KEY> -> key=value. FXAA is on unless PS2X_PCSX2_FXAA=0.
    static constexpr struct
    {
        const char *variable;
        const char *key;
        const char *fallback;
    } kOptions[] = {
        {"PS2X_PCSX2_FXAA", "fxaa", "1"},
        {"PS2X_PCSX2_TEXTURE_FILTERING", "texture_filtering", nullptr},
        {"PS2X_PCSX2_TRILINEAR", "trilinear", nullptr},
        {"PS2X_PCSX2_ANISOTROPY", "anisotropy", nullptr},
        {"PS2X_PCSX2_CAS", "cas", nullptr},
        {"PS2X_PCSX2_CAS_SHARPNESS", "cas_sharpness", nullptr},
        {"PS2X_PCSX2_SHADEBOOST", "shadeboost", nullptr},
        {"PS2X_PCSX2_BRIGHTNESS", "brightness", nullptr},
        {"PS2X_PCSX2_CONTRAST", "contrast", nullptr},
        {"PS2X_PCSX2_SATURATION", "saturation", nullptr},
        {"PS2X_PCSX2_GAMMA", "gamma", nullptr},
        {"PS2X_PCSX2_TV_SHADER", "tv_shader", nullptr},
        {"PS2X_PCSX2_PRESENT_FILTER", "present_filter", nullptr},
        {"PS2X_PCSX2_DITHERING", "dithering", nullptr},
        {"PS2X_PCSX2_BLENDING", "blending", nullptr},
        {"PS2X_PCSX2_TEXTURE_PRECACHE", "texture_precache", nullptr},
    };
    std::string options;
    for (const auto &option : kOptions)
    {
        const char *value = std::getenv(option.variable);
        if (!value || !*value)
            value = option.fallback;
        if (value)
            options += std::string(option.key) + "=" + value + ";";
    }
    // HD textures (PS2X_PCSX2_TEXTURES=0 turns them off): PCSX2's replacement packs, from TexturePackFolder() (the one
    // lookup both renderers use).
    if (envInt("PS2X_PCSX2_TEXTURES", 1) != 0)
    {
        bool fromEnv = false;
        const std::filesystem::path folder = TexturePackFolder(&fromEnv);
        if (std::filesystem::is_directory(folder / "replacements", ec))
            options += "texture_dir=" + utf8(folder) + ";";
        else if (fromEnv)
            std::fprintf(stderr, "[gs] PS2X_PCSX2_TEXTURE_DIR: no replacements folder in %s\n", utf8(folder).c_str());
    }
    // PS2X_PCSX2_TEXTURE_DUMP=<dir> (off unless set): PCSX2 writes each replaceable texture once to <dir>/dumps, named as
    // its replacement loader expects in <dir>/replacements (xbrz-pilot).
    if (const char *dump = std::getenv("PS2X_PCSX2_TEXTURE_DUMP"); dump && *dump)
    {
        // PCSX2 creates <dir>/dumps but not <dir> itself. The value is UTF-8 (as texture_dir= is), also on Windows; a
        // hand-typed value that is not UTF-8 throws in the conversion, and then the folder is left to the player.
        const std::string text(dump);
        try
        {
            std::filesystem::create_directories(std::filesystem::path(std::u8string(text.begin(), text.end())), ec);
        }
        catch (const std::exception &)
        {
            std::fprintf(stderr, "[gs] PS2X_PCSX2_TEXTURE_DUMP: %s is not UTF-8; the folder is not created\n", dump);
        }
        options += std::string("texture_dump=") + dump + ";";
        std::fprintf(stderr, "[gs] texture dump to %s/dumps (PS2X_PCSX2_TEXTURE_DUMP)\n", dump);
    }
    params.options = options.c_str();
    m_open = g_api->open(&params) != 0;
    m_failed = !m_open;
    // PS2X_ASPECT (toa.ini [Display] Aspect): 4:3, 16:9 or stretch. Open starts at 4:3 (or PS2X_PCSX2_STRETCH's fill),
    // so the choice is set after it.
    if (m_open)
        applyAspectEnv(true);
    if (m_open && !m_pendingVram.empty())
    {
        g_api->load_vram(m_pendingVram.data(), static_cast<uint32_t>(m_pendingVram.size()));
        m_pendingVram.clear();
    }
    if (m_open && FrameRate() > 60u)
    {
        InterpRestart();
        std::fprintf(stderr, "[gs] PS2X_FRAME_RATE=%u: in-between images before each game frame (finding 021)\n", FrameRate());
    }
    if (m_failed)
        std::fprintf(stderr, "[gs] PCSX2 GS failed to open; nothing will be drawn\n");
    return m_open;
}

// GS::init and save-state loads: the GS local memory as the state has it. Kept until the GS is open.
void GSPcsx2Backend::Initialize(uint8_t *vram, uint32_t vramSize)
{
    if (!vram || vramSize == 0u)
        return;
    m_pendingVram.assign(vram, vram + vramSize);
    m_vramSize = vramSize;
    m_downloadLeft = 0u;
    if (m_open)
    {
        if (m_interp)
            InterpRestart(); // what is held goes to the GS before the memory is replaced
        g_api->load_vram(m_pendingVram.data(), static_cast<uint32_t>(m_pendingVram.size()));
        m_pendingVram.clear();
    }
}

void GSPcsx2Backend::Reset()
{
    m_downloadLeft = 0u;
    if (m_interp)
        InterpRestart();
    if (m_open)
        g_api->reset();
}

void GSPcsx2Backend::GsReset()
{
    Reset();
}

void GSPcsx2Backend::BeginTransfer(const GSTransferCommand &command)
{
    if (command.direction != 1u)
    {
        m_downloadLeft = 0u;
        return;
    }
    m_download = command;
    const uint64_t bits = static_cast<uint64_t>(command.trxreg.rrw) * command.trxreg.rrh * transferBits(command.bitbltbuf.spsm);
    m_downloadLeft = static_cast<uint32_t>(std::min<uint64_t>((bits + 7u) / 8u, 4u * 1024u * 1024u));
}

uint32_t GSPcsx2Backend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    const uint32_t count = std::min(maxBytes, m_downloadLeft);
    if (count == 0u || !EnsureOpen())
        return 0u;
    InterpFlush(); // the module flushes at the transfer's tag already; nothing may stay held behind a read
    const uint32_t qwc = (count + 15u) / 16u;
    if (dst && qwc * 16u <= maxBytes)
        g_api->read_fifo(dst, qwc);
    else
    {
        static thread_local std::vector<uint8_t> scratch;
        scratch.assign(static_cast<size_t>(qwc) * 16u, 0u);
        g_api->read_fifo(scratch.data(), qwc);
        if (dst)
            std::memcpy(dst, scratch.data(), count);
    }
    m_downloadLeft -= count;
    return count;
}

// Save states: the GS local memory with the render targets written back (the GS is opened lazily, so before its
// first command the memory is still the one Initialize got).
void GSPcsx2Backend::SnapshotVram(std::vector<uint8_t> &out) const
{
    if (!m_open)
    {
        out = m_pendingVram;
        return;
    }
    InterpFlush();
    out.assign(m_vramSize, 0u);
    out.resize(g_api->save_vram(out.data(), static_cast<uint32_t>(out.size())));
}

bool GSPcsx2Backend::ReadTransfer(const GSTransferCommand &command, std::vector<uint8_t> &out)
{
    if (!EnsureOpen())
        return false;
    InterpFlush();
    const GSBitBltBuf &b = command.bitbltbuf;
    const GSTrxPos &p = command.trxpos;
    const uint64_t bitbltbuf = static_cast<uint64_t>(b.sbp & 0x3FFFu) | (static_cast<uint64_t>(b.sbw & 0x3Fu) << 16) |
                               (static_cast<uint64_t>(b.spsm & 0x3Fu) << 24) | (static_cast<uint64_t>(b.dbp & 0x3FFFu) << 32) |
                               (static_cast<uint64_t>(b.dbw & 0x3Fu) << 48) | (static_cast<uint64_t>(b.dpsm & 0x3Fu) << 56);
    const uint64_t trxpos = static_cast<uint64_t>(p.ssax & 0x7FFu) | (static_cast<uint64_t>(p.ssay & 0x7FFu) << 16) |
                            (static_cast<uint64_t>(p.dsax & 0x7FFu) << 32) | (static_cast<uint64_t>(p.dsay & 0x7FFu) << 48) |
                            (static_cast<uint64_t>(p.dir & 3u) << 59);
    const uint64_t trxreg = static_cast<uint64_t>(command.trxreg.rrw & 0xFFFu) | (static_cast<uint64_t>(command.trxreg.rrh & 0xFFFu) << 32);
    const uint64_t bits = static_cast<uint64_t>(command.trxreg.rrw) * command.trxreg.rrh * transferBits(b.spsm);
    out.assign(static_cast<size_t>((bits + 7u) / 8u), 0u);
    if (out.empty())
        return true;
    out.resize(g_api->read_local(out.data(), static_cast<uint32_t>(out.size()), bitbltbuf, trxpos, trxreg));
    return true;
}

GSTransferSnapshot GSPcsx2Backend::GetTransferSnapshot() const
{
    GSTransferSnapshot snapshot;
    snapshot.direction = m_downloadLeft ? 1u : 3u;
    snapshot.localToHostPendingBytes = m_downloadLeft;
    return snapshot;
}

void GSPcsx2Backend::RawGif(const uint8_t *data, uint32_t sizeBytes)
{
    if (sizeBytes >= 16u && EnsureOpen())
    {
        if (m_interp && !g_bp.active)
            m_interp->Gif(data, sizeBytes / 16u); // held up to the vsync that shows its frame
        else
        {
            g_api->gif(data, sizeBytes / 16u);
            if (g_obs.interp)
                g_obs.interp->Gif(data, sizeBytes / 16u); // D2 observe probe: parsed, never sent
        }
        m_gifBytes += sizeBytes;
        if (m_interp)
            g_bp.fieldBytes += sizeBytes;
        if (gifDump().active)
            gifDumpRecord('G', data, sizeBytes & ~15u);
    }
}

void GSPcsx2Backend::VSync(const GSVSyncRegs &regs)
{
    if (!EnsureOpen())
        return;
    const uint32_t width = g_clientWidth.load(std::memory_order_relaxed);
    const uint32_t height = g_clientHeight.load(std::memory_order_relaxed);
    if (width != m_width || height != m_height)
    {
        m_width = width;
        m_height = height;
        g_api->resize(width, height);
    }
    auto presentStart = std::chrono::steady_clock::now();
    bool presented = true;
    if (m_interp)
    {
        g_bp.bytesEma = g_bp.bytesEma * 0.9 + 0.1 * static_cast<double>(g_bp.fieldBytes);
        g_bp.fieldBytes = 0u;
    }
    if (m_interp && !g_bp.active)
    {
        // PS2X_FRAME_RATE=120: the in-between presents, then the real one (fast-forward as below, no in-between).
        if (!InterpVSync(regs))
            return;
        presentStart = m_realStart;
        presented = m_realPresented; // false: a 30 frame scene's frame already had this field's slots
    }
    else
    {
        // Fast-forward: at most ~60 presents a second (~10 while a cutscene skip covers the screen); the field is
        // skipped here (its drawing already ran on the GIF data).
        if (ps2x::ff::active())
        {
            if (presentStart - m_ffLastPresent <
                std::chrono::microseconds(static_cast<int64_t>(ps2x::ff::presentGapMs() * 1000.0)))
                return;
            m_ffLastPresent = presentStart;
        }
        timedVsync(g_api, reinterpret_cast<const Pcsx2GsPrivRegs *>(&regs));
        g_flushedGif = false;
        if (m_interp)
        {
            // D2: the 60 path. The probe starts after this vsync (this frame's data already went to the GS).
            Bypass &b = g_bp;
            ++b.fields;
            bool probe = false;
            bool observed = false; // the observe probe passed: the real probe now
            Observe &o = g_obs;
            if (o.interp)
            {
                // The observe probe's frame (if this vsync shows one): would it get its in-between images?
                const uint64_t before = o.interp->Total().frames;
                float ts[3] = {};
                o.interp->VSync(reinterpret_cast<const toa::interp::VSyncRegs &>(regs), ts,
                                toa::interp::Interpolator::kAskSink);
                // The game thread waits for this one on 2 vsyncs in a row (one read-back is not a load); not asked
                // with PS2X_FRAME_RATE_NO_COST=1 (tests: lavapipe's GS is always behind).
                static const bool noCost = envInt("PS2X_FRAME_RATE_NO_COST", 0) != 0;
                o.busyRun = !noCost && m_waitProbe && m_waitProbe() ? o.busyRun + 1u : 0u;
                const bool busy = o.busyRun >= 2u;
                const toa::interp::FrameStats *st = o.interp->Total().frames != before ? o.interp->Last() : nullptr;
                bool fail = busy || ps2x::ff::active();
                const char *why = busy ? "busy" : fail ? "fast-forward" : "";
                if (st && !fail)
                {
                    ++o.frames;
                    // The drop sink gives no present slot, so a frame matched within the budget ends with
                    // Why::NoPresentSlot (not interpolated): that is the frame that would get its images.
                    const bool matched = st->interpolated || st->whyCode == toa::interp::Why::NoPresentSlot;
                    const bool over = st->whyCode == toa::interp::Why::MatchOverBudget ||
                                      (matched && st->matchMs > Observe::kGoodLoad * kMatchBudgetMs);
                    if (over)
                    {
                        fail = true;
                        why = "match";
                    }
                    else if (matched && ++o.good >= Observe::kGood)
                    {
                        // Passed: the real probe (it still decides on the passes' cost).
                        o.interp.reset();
                        ++o.passed;
                        probe = observed = true;
                    }
                    else
                    {
                        if (!matched)
                        {
                            ++o.other;
                            o.otherWhy = st->why;
                        }
                        if (o.frames >= Observe::kMaxFrames)
                        {
                            fail = true;
                            why = "no frame to match";
                        }
                    }
                }
                if (fail)
                {
                    o.interp.reset();
                    o.failBytes = std::max(1.0, b.bytesEma);
                    b.probeAt = presentStart + std::chrono::microseconds(static_cast<int64_t>(o.backoffMs * 1000.0));
                    if (bypassTest().log)
                        std::fprintf(stderr, "[gs] D2 observe: failed (%s) after %u frames (%u good, %u not matched, "
                                             "last: %s), next in %.0f s\n", why, o.frames, o.good, o.other,
                                     *o.otherWhy ? o.otherWhy : "-", o.backoffMs / 1000.0);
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
            if (b.mode != 1 && !o.interp && !probe && presentStart >= b.checkAt)
            {
                b.checkAt = presentStart + std::chrono::seconds(1);
                const double est = b.entryBytes > 0.0 ? b.entryLoad * b.bytesEma / b.entryBytes : b.entryLoad;
                if (est > 1.2)
                {
                    ++b.held;
                    // Time escape: a wrong estimate (the entry's match stopped early in its work, a scene that got
                    // lighter) does not pin the 60 path; the probe backoff keeps the cost of a wrong try small.
                    probe = presentStart >= b.probeAt && presentStart >= b.entryAt + std::chrono::milliseconds(Bypass::kEscapeMs);
                }
                else
                    probe = presentStart >= b.probeAt;
            }
            // m_fields counts this vsync after it (below): the next vsync is field m_fields + 2.
            const BypassTest &test = bypassTest();
            const bool forced = test.probeAt != 0u && m_fields + 2u == test.probeAt;
            if (probe && !observed && !forced && observeOn())
            {
                // Watch first (a test's forced probe at a field stays the real one).
                probe = false;
                if (!o.sink)
                    o.sink = std::make_unique<DropSink>();
                toa::interp::Config config;
                config.matchBudgetMs = kMatchBudgetMs;
                config.keepFrames = false;
                o.interp = std::make_unique<toa::interp::Interpolator>(*o.sink, config);
                o.frames = o.good = o.busyRun = o.other = 0u;
                o.otherWhy = "";
                ++o.runs;
                if (test.log)
                    std::fprintf(stderr, "[gs] D2 observe: start at field %llu\n",
                                 static_cast<unsigned long long>(m_fields + 2u));
            }
            probe = probe || forced;
            if (probe)
            {
                if (test.log)
                    std::fprintf(stderr, "[gs] D2 probe: first field on the interpolator %llu\n",
                                 static_cast<unsigned long long>(m_fields + 2u));
                g_bp.quiet = true;
                InterpRestart();
                g_bp.quiet = false;
                g_bp.active = false;
                g_bp.probing = true;
                g_bp.warm = 0u;
                ++g_bp.probes;
                m_passEma *= 0.7; // not measured on the 60 path: a lighter scene gets a try
            }
            else if (b.fields == 120u || b.fields % 600u == 0u)
                std::fprintf(stderr, "[gs] frame rate %u: D2 bypass (60 path) %u entries, %u probes, %u checks kept it "
                                     "(no parse), %u fields on it, %u observe probes (%u passed)\n", FrameRate(),
                             b.entered, b.probes, b.held, b.fields, o.runs, o.passed);
        }
    }
    if (presented)
    {
        const uint64_t flips = ps2x::asyncvif::displayFlipCount();
        const uint64_t newFlips = m_flipsAtPresent == ~0ull ? 1u : flips - m_flipsAtPresent;
        m_flipsAtPresent = flips;
        m_flipCredit = static_cast<uint32_t>(std::min<uint64_t>(m_flipCredit + newFlips, 2u));
        const bool flipped = m_flipCredit != 0u;
        m_flipCredit -= flipped ? 1u : 0u;
        WriteFrameTime(presentStart, flipped);
        g_presents.fetch_add(1u, std::memory_order_relaxed);
    }
    if (GifDump &dump = gifDump(); !dump.done)
    {
        if (dump.active)
        {
            const uint64_t field = m_fields;
            gifDumpRecord('V', &regs, sizeof(regs), &field, sizeof(field));
            if (dump.fields-- <= 1u)
            {
                dump.active = false;
                dump.done = true;
                std::fclose(dump.file);
                std::fprintf(stderr, "[gs] PS2X_GIF_DUMP written\n");
            }
        }
        else if (std::chrono::duration<double>(presentStart - g_processStart).count() >= dump.startSeconds)
        {
            std::vector<uint8_t> vram;
            SnapshotVram(vram);
            gifDumpRecord('M', vram.data(), static_cast<uint32_t>(vram.size()));
            dump.active = true;
        }
    }
    // PS2X_PCSX2_SNAPSHOT_DIR=<folder>: the GS image every PS2X_PCSX2_SNAPSHOT_EVERY fields (300) as field-<n>.bmp.
    static const char *snapshotDir = std::getenv("PS2X_PCSX2_SNAPSHOT_DIR");
    static const int snapshotEvery = std::max(1, envInt("PS2X_PCSX2_SNAPSHOT_EVERY", 300));
    ++m_fields;
    if (m_fields == 60u || m_fields % 3600u == 0u)
        std::fprintf(stderr, "[gs] PCSX2 GS: %llu fields, %.1f MB of GIF data\n", static_cast<unsigned long long>(m_fields),
                     static_cast<double>(m_gifBytes) / (1024.0 * 1024.0));
    if (snapshotDir && *snapshotDir && m_fields % static_cast<uint64_t>(snapshotEvery) == 0u)
    {
        const std::string path = (std::filesystem::path(snapshotDir) / ("field-" + std::to_string(m_fields) + ".bmp")).string();
        g_api->snapshot(path.c_str());
    }
}

// ---- PS2X_FRAME_RATE=120 (docs/findings/021-high-fps.md, approach A, M2) ----
// The module (src/render/interp) holds each game frame's GIF data until the vsync that shows it, then sends the GS
// in-between passes (vertices part of the way from the previous frame), each presented, and the real pass last. Here:
// how many in-between images (two presents per field: 1 for a 60 frame scene, 3 for a 30 frame one), the present
// slots (1/120 s apart, a hold in 1 ms steps that ends when the game thread waits for this thread), and the cost check
// (no in-between images when they would not fit in the field, the GS thread is behind, or the matching took over
// 4 ms). Fast-forward: the module flushes each field and the presents are skipped as without it.
namespace
{
    // The two register sets are cast to each other (InterpVSync, InterpSink): same layout, field by field.
    static_assert(sizeof(toa::interp::VSyncRegs) == sizeof(GSVSyncRegs), "toa::interp::VSyncRegs must match GSVSyncRegs");
    static_assert(std::is_standard_layout_v<toa::interp::VSyncRegs> && std::is_standard_layout_v<GSVSyncRegs>,
                  "VSyncRegs and GSVSyncRegs must be standard layout");
    static_assert(sizeof(toa::interp::VSyncRegs::regset1) == sizeof(GSVSyncRegs::regset1) &&
                      offsetof(toa::interp::VSyncRegs, regset1) == offsetof(GSVSyncRegs, regset1) &&
                      offsetof(toa::interp::VSyncRegs, csr) == offsetof(GSVSyncRegs, csr) &&
                      offsetof(toa::interp::VSyncRegs, imr) == offsetof(GSVSyncRegs, imr) &&
                      offsetof(toa::interp::VSyncRegs, busdir) == offsetof(GSVSyncRegs, busdir) &&
                      offsetof(toa::interp::VSyncRegs, siglblid) == offsetof(GSVSyncRegs, siglblid),
                  "toa::interp::VSyncRegs fields must sit where GSVSyncRegs has them");
    constexpr double kFieldMs = 1000.0 / 59.94;
    // Slot length: half a field, 2% short so the presents never fall behind the game's fields.
    constexpr std::chrono::microseconds kSlot{static_cast<int64_t>(kFieldMs * 1000.0 / 2.0 * 0.98)};

    double msSince(std::chrono::steady_clock::time_point t)
    {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
    }

    // PS2X_FRAME_RATE_SNAPSHOTS=1 (tests, with PS2X_PCSX2_SNAPSHOT_DIR): around each snapshot field n the presents of
    // fields n-1 to n+2, real ones as near-<field>.bmp and in-between ones as near-<field>-b<i>.bmp (m2_gate.py compares
    // an in-between image with its neighbours). The folder for this field, or null.
    const char *nearShotDir(uint64_t field)
    {
        static const char *dir = std::getenv("PS2X_PCSX2_SNAPSHOT_DIR");
        static const bool on = envInt("PS2X_FRAME_RATE_SNAPSHOTS", 0) != 0 && dir && *dir;
        static const uint64_t every = static_cast<uint64_t>(std::max(4, envInt("PS2X_PCSX2_SNAPSHOT_EVERY", 300)));
        return on && (field + 1u) % every <= 3u ? dir : nullptr;
    }
}

namespace
{
    constexpr uint32_t kUnlocked = 1000u; // PS2X_FRAME_RATE=unlocked

    double msNow()
    {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    // M3 (finding 021, "M3 design"): each present's t from the time it reaches the screen. Frame N's window starts at
    // its vsync (w, a smoothed clock: a field period apart from the last) and lasts its fields (D); presents sit on
    // a grid P apart that runs on from window to window, so a rate that is not a multiple of the field rate (144 on
    // 59.94 fields: 2.4 a field) spaces its images evenly in time. The present whose t reaches 1 is the real pass.
    // GS thread only (one PCSX2 back end).
    struct M3Clock
    {
        bool on = false;        // clock-driven t (all rates above 60; PS2X_FRAME_RATE_FIXED=1 at 120: M2's t = i/k)
        bool sim = false;       // PS2X_FRAME_RATE_SIM=1 (tests): virtual time, a field = 1/59.94 s, passes are free
        bool noCost = false;    // PS2X_FRAME_RATE_NO_COST=1 (tests): passes counted as free, the probe not asked
        bool snap = false;      // PS2X_FRAME_RATE_SNAP=1: the real image on the grid point nearest t = 1 (A/B)
        bool asked = false;     // Between() was asked this vsync
        bool realHidden = false; // the window's slots are all used: the real pass is not presented
        uint32_t given = 0;     // in-between passes Between() gave this vsync
        uint32_t hidden = 0;    // real passes not presented (summary)
        uint32_t spaced = 0;    // presents a period after a late one (PS2X_FRAME_RATE_SPACING, summary)
        double periodMs = 0.0;  // P; 0 = unlocked (as fast as the passes go)
        double spaceMs = 0.0;   // h1-budget: the presents' spacing (P, the display's period, the guard's)
        double simNow = 0.0;
        double fieldMs = kFieldMs; // measured field period
        double lastVsync = -1.0;
        double winStart = -1.0, winLen = kFieldMs; // the shown frame's window (w, D)
        double candStart = -1.0, candLen = kFieldMs; // the window of the frame this vsync may show
        double nextSlot = -1.0; // the grid's next point
        double target = -1.0;   // the present being held for (-1: now)
        double lastPresent = -1.0;
        float t = 1.0f;         // t of the present being made (the log)
        uint64_t fields = 0;
        std::FILE *tlog = nullptr; // PS2X_FRAME_RATE_TLOG=<file> (tests): field,ms,t,between per present
        uint32_t tlogRows = 0;
        double Now() const { return sim ? simNow : msNow(); }
    };
    M3Clock g_m3;
    toa::interp::PresentBudget g_budget; // h1-budget (GS thread)
}

uint32_t GSPcsx2Backend::FrameRate()
{
    static const uint32_t rate = []
    {
        const char *value = std::getenv("PS2X_FRAME_RATE");
        if (value && std::strcmp(value, "unlocked") == 0)
            return kUnlocked;
        const int asked = (value && *value) ? std::atoi(value) : 60;
        if (asked == 60 || asked == 120 || asked == 144 || asked == 240)
            return static_cast<uint32_t>(asked);
        std::fprintf(stderr, "[gs] PS2X_FRAME_RATE=%s not supported (60, 120, 144, 240, unlocked): 60\n", value);
        return 60u;
    }();
    return rate;
}

struct GSPcsx2Backend::InterpSink final : toa::interp::Sink
{
    explicit InterpSink(GSPcsx2Backend &owner) : m_owner(owner) {}
    void Gif(const uint8_t *data, uint32_t qwc) override
    {
        g_api->gif(data, qwc);
        if (!m_owner.m_passStart.time_since_epoch().count())
            g_flushedGif = true; // no pass open (InterpPass not called): a flush
    }
    void VSync(const toa::interp::VSyncRegs &regs, bool between, float t) override
    {
        g_m3.t = between ? t : 1.0f;
        m_owner.InterpPresent(reinterpret_cast<const GSVSyncRegs &>(regs), between);
    }
    void Pass(bool between) override { m_owner.InterpPass(between); }
    // M3: the next in-between pass's t from the slot its present gets, or the real pass now.
    bool Between(float &t) override
    {
        M3Clock &c = g_m3;
        c.target = -1.0;
        c.asked = true;
        if (c.realHidden)
            return false; // the last slot of the window is used: the real pass now, not presented
        const bool costFree = c.sim || c.noCost;
        if (!costFree && m_owner.m_waitProbe && m_owner.m_waitProbe())
        {
            ++m_owner.m_ilog.holdCut; // the game thread waits: the real image now
            g_budget.Refused(toa::interp::PresentBudget::GameWaits);
            return false;
        }
        const double now = c.Now();
        const double cost = costFree ? 0.0 : m_owner.m_passEma;
        const double slot = std::max(c.nextSlot, now + cost);
        const double tt = (slot - c.candStart) / c.candLen;
        // Every slot shows the image of its own time: a slot inside the window an in-between image at its t, the
        // first slot past the window's end belongs to the next frame's window, so the real pass after in-between
        // images is sent but not presented (the screen shows it as t = 0 of the next window, or, when no new frame
        // comes, at the next vsync). PS2X_FRAME_RATE_SNAP=1 (A/B): the real image in the slot nearest the end instead.
        const double half = 0.5 * (c.spaceMs > 0.0 ? c.spaceMs : std::max(cost, 0.5)) / c.candLen;
        c.target = slot;
        // h1-budget: the display has this one slot in the window (a 60 frame scene on a 60 Hz panel): the real image
        // in it, no in-between pass.
        if (!c.snap && c.given == 0u && g_budget.Capped(c.periodMs) && slot + c.spaceMs >= c.candStart + c.candLen)
        {
            if (tt < 1.0) // past the window's end there is no in-between image without the cap either
                g_budget.Refused(toa::interp::PresentBudget::OneSlot);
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
        if (!costFree && slot + cost + m_owner.m_realEma > c.candStart + c.candLen + c.spaceMs)
        {
            g_budget.Refused(toa::interp::PresentBudget::NoFit);
            c.target = -1.0;
            return false;
        }
        ++c.given;
        t = static_cast<float>(std::clamp(tt, 0.01, 0.99));
        return true;
    }
    GSPcsx2Backend &m_owner;
};

void GSPcsx2Backend::InterpRestart()
{
    if (m_interp)
        m_interp->Flush();
    if (!m_interpSink)
        m_interpSink = std::make_unique<InterpSink>(*this);
    toa::interp::Config config;
    config.matchBudgetMs = kMatchBudgetMs;
    config.keepFrames = false;
    m_interp = std::make_unique<toa::interp::Interpolator>(*m_interpSink, config);
    m_fieldsSinceFrame = 1u;
    m_slotCredit = 2;
    m_passStart = {};
    if (g_bp.quiet)
    {
        // D2 probe: a new interpolator (its register shadow did not see the GIF data sent on the 60 path), the M3
        // clock from the start; the summaries go on.
        const M3Clock keep = g_m3;
        g_m3 = M3Clock{};
        g_m3.on = keep.on;
        g_m3.sim = keep.sim;
        g_m3.noCost = keep.noCost;
        g_m3.snap = keep.snap;
        g_m3.periodMs = keep.periodMs;
        g_m3.spaceMs = keep.spaceMs;
        g_m3.fieldMs = keep.fieldMs;
        g_m3.tlog = keep.tlog;
        g_m3.tlogRows = keep.tlogRows;
        g_m3.hidden = keep.hidden;
        return;
    }
    m_ilog = InterpLog{}; // the summaries count from the start or the last state load
    if (const char *v = std::getenv("PS2X_FRAME_RATE_BYPASS"); v && (*v == '0' || *v == '1'))
        g_bp.mode = *v - '0';
    const int mode = g_bp.mode;
    g_bp = Bypass{};
    g_obs.interp.reset(); // before the move assignment below frees the sink the old interpolator still refers to
    g_obs = Observe{}; // a state load or the first start: no observe probe running, its backoff from 1 s
    g_bp.mode = mode;
    g_bp.active = mode == 1;
    // M3 clock: the rate's present period (PS2X_FRAME_RATE_HZ: the display's exact rate within 5 %, e.g. 144.475).
    const uint32_t rate = FrameRate();
    std::FILE *tlog = g_m3.tlog;
    uint32_t rows = g_m3.tlogRows;
    g_m3 = M3Clock{};
    g_budget.Reset(); // h1-budget: the measured present times and the guard start again
    g_m3.tlog = tlog;
    g_m3.tlogRows = rows;
    g_m3.on = !(rate == 120u && envInt("PS2X_FRAME_RATE_FIXED", 0) != 0);
    g_m3.sim = envInt("PS2X_FRAME_RATE_SIM", 0) != 0;
    g_m3.noCost = envInt("PS2X_FRAME_RATE_NO_COST", 0) != 0;
    g_m3.snap = envInt("PS2X_FRAME_RATE_SNAP", 0) != 0;
    double hz = rate == kUnlocked ? 0.0 : static_cast<double>(rate);
    if (const char *exact = std::getenv("PS2X_FRAME_RATE_HZ"); exact && *exact && hz > 0.0)
    {
        const double h = std::atof(exact);
        if (h > hz * 0.95 && h < hz * 1.05)
            hz = h;
    }
    g_m3.periodMs = hz > 0.0 ? 1000.0 / hz : 0.0;
    g_m3.spaceMs = g_budget.Spacing(g_m3.periodMs, hostDisplayRefreshHz(), msNow());
    static const char *tlogPath = std::getenv("PS2X_FRAME_RATE_TLOG");
    if (tlogPath && *tlogPath && !g_m3.tlog)
    {
        g_m3.tlog = std::fopen(tlogPath, "w");
        if (g_m3.tlog)
            std::fputs("field,ms,t,between\n", g_m3.tlog);
    }
    std::fprintf(stderr, "[gs] frame rate %u: %s t, present period %.3f ms%s%s\n", rate, g_m3.on ? "clock-driven" : "fixed",
                 g_m3.periodMs, g_m3.sim ? ", simulated clock (tests)" : "",
                 mode == 1 ? ", PS2X_FRAME_RATE_BYPASS=1 (A/B: the 60 path)" : mode == 0 ? ", PS2X_FRAME_RATE_BYPASS=0 (A/B)" : "");
    std::fprintf(stderr, "[gs] frame rate present grid (PS2X_PRESENT_GRID): %s at start\n", envInt("PS2X_PRESENT_GRID", 0) != 0 ? "on" : "off"); // fps-cap-1214
    std::fprintf(stderr, "[gs] frame rate present grid real hold (PS2X_PRESENT_GRID_REAL_HOLD): %s at start\n",
                 envInt("PS2X_PRESENT_GRID", 0) != 0 && envInt("PS2X_PRESENT_GRID_REAL_HOLD", 1) != 0 ? "on" : "off"); // fps-cap-1214 P2
    std::fprintf(stderr, "[gs] frame rate present grid g (PS2X_PRESENT_GRID_FROM_START / PS2X_PRESENT_GRID_BETWEEN_HOLD): %s / %s at start\n",
                 envInt("PS2X_PRESENT_GRID", 0) != 0 && envInt("PS2X_PRESENT_GRID_FROM_START", 1) != 0 ? "on" : "off",
                 envInt("PS2X_PRESENT_GRID", 0) != 0 && envInt("PS2X_PRESENT_GRID_BETWEEN_HOLD", 1) != 0 ? "on" : "off"); // fps-cap-1214 g2 / g3
}

void GSPcsx2Backend::InterpFlush() const
{
    if (m_interp)
        m_interp->Flush();
}

void GSPcsx2Backend::InterpPass(bool between)
{
    m_passStart = std::chrono::steady_clock::now();
    if (!between)
    {
        m_frameShown = true;
        m_realStart = m_passStart;
    }
}

void GSPcsx2Backend::InterpPresent(const GSVSyncRegs &regs, bool between)
{
    using Clock = std::chrono::steady_clock;
    const bool ff = ps2x::ff::active();
    M3Clock &c = g_m3;
    bool shotOnly = false; // PS2X_FRAME_RATE_SNAPSHOTS: a real pass not presented, presented for its image only
    if (c.on && !between && !m_frameShown && !ff)
    {
        // No new frame (a 30 frame scene's second field, or the game is late): the window's presents cover it; a
        // present only when the screen has had none for about a field. Flushed data (g_flushedGif) is a new image:
        // presented, else the GS keeps the last image for this field (a frame shown twice, the next one dropped).
        if (!(g_flushedGif && bypassTest().flushPresent) && c.lastPresent >= 0.0 && c.Now() - c.lastPresent < c.fieldMs * 0.9)
            return;
        c.target = -1.0;
        c.t = 1.0f;
    }
    else if (c.on && !between && !ff && c.realHidden)
    {
        c.realHidden = false;
        ++c.hidden;
        m_passStart = {};
        if (!nearShotDir(m_fields + 1u))
            return; // the next slot is the next frame's; the real pass leaves the GS as at 60
        shotOnly = true; // tests: its image for the in-between check, outside the clock (no hold, no TLOG row)
        c.target = -1.0;
    }
    else if (c.on && !between && !ff && !c.asked && c.target < 0.0)
    {
        // A frame without in-between images (cost, matching, passthrough): its real image at the end of its
        // window as the others, on the grid.
        double slot = std::max(c.nextSlot, c.Now());
        if (c.spaceMs > 0.0)
            while ((slot - c.candStart) / c.candLen < 1.0 - 0.5 * c.spaceMs / c.candLen &&
                   slot < c.candStart + c.candLen + c.spaceMs)
                slot += c.spaceMs;
        c.target = slot;
    }
    else if (!c.on && !between && !m_frameShown && m_slotCredit <= 0 && !ff)
        return; // no new frame and its slots were used by the previous frame's in-between images (a 30 frame scene)
    const double sendMs = m_passStart.time_since_epoch().count() ? msSince(m_passStart) : -1.0;
    // fps-cap-1214 D1 PS2X_PRESENT_GRID (here default 0 = as before: on PCSX2 GS it showed fewer new pictures than without; the native
    // renderer has it on by default; =1 turns it on here too): with a frame rate (not unlocked) every present is at least one present
    // spacing after the previous one (its slot, or when it started if later); an in-between whose hold the game thread ends is not presented
    // (presenting it early put two images inside one refresh) and a real image holds on to its slot for up to one spacing.
    static const bool gridKnob = envInt("PS2X_PRESENT_GRID", 0) != 0;
    static double gridLast = -1.0;
    static uint64_t gridPresents = 0, gridHeld = 0, gridDropped = 0, gridRealHolds = 0;
    const bool gridOn = gridKnob && c.on && !ff && !c.sim && !shotOnly && c.spaceMs > 1.0 && c.periodMs > 0.0;
    // FIFO (fps-cap D2): the swap chain paces at the vblank; the floor a little under the spacing (a measured refresh a hair slow).
    static const bool gridFifo = envInt("PS2X_PCSX2_VSYNC", 2) == 1;
    const double gridGap = gridFifo ? 0.95 * c.spaceMs : c.spaceMs;
    // P2 PS2X_PRESENT_GRID_REAL_HOLD (default 1, needs the grid; =0 as the first side build): a real image whose hold the game thread ends
    // more than one spacing before its slot still waits for the floor (one spacing after the previous present), so it never goes out
    // inside the previous present's refresh; it may go before its slot (the game is not held back longer than needed).
    static const bool gridRealFloor = envInt("PS2X_PRESENT_GRID_REAL_HOLD", 1) != 0;
    static uint64_t gridRealFloors = 0, gridBetweenHolds = 0;
    const double gridFloor = gridOn && gridLast >= 0.0 ? gridLast + gridGap : -1.0;
    if (!gridOn)
        gridLast = -1.0;
    else if (gridLast >= 0.0 && c.target < gridLast + gridGap)
    {
        c.target = gridLast + gridGap;
        ++gridHeld;
    }
    if (c.on && !ff)
    {
        // M3: hold until the slot Between() gave (in 1 ms steps, ended when the game thread waits); simulated: the
        // clock jumps there.
        if (c.sim)
            c.simNow = std::max(c.simNow, c.target);
        else if (c.target > 0.0)
        {
            bool realHeld = false;
            for (;;)
            {
                if (m_waitProbe && m_waitProbe())
                {
                    // fps-cap-1214 g3 PS2X_PRESENT_GRID_BETWEEN_HOLD (default 1, needs the grid; =0 as build f): an in-between whose slot is at
                    // most one spacing away keeps it like a real image (the game thread waits at most one spacing) instead of being dropped
                    // on any game thread wait (23-26 % of the in-betweens at field: 108 shows a second at 120).
                    static const bool gridBetweenHold = envInt("PS2X_PRESENT_GRID_BETWEEN_HOLD", 1) != 0;
                    if (gridOn && between && !(gridBetweenHold && c.target - msNow() <= c.spaceMs))
                    {
                        // fps-cap-1214 D1: not presented; the grid goes on as if it had been (the next slot one spacing on).
                        ++gridDropped;
                        c.nextSlot = std::max(c.nextSlot, c.target + c.spaceMs);
                        c.target = -1.0;
                        m_passStart = {};
                        return;
                    }
                    if (gridOn && c.target - msNow() <= c.spaceMs)
                    {
                        if (!realHeld && between)
                            ++gridBetweenHolds;
                        else if (!realHeld) // fps-cap-1214 D1: the real image keeps its slot (at most one spacing)
                            ++gridRealHolds;
                        realHeld = true;
                        const double left = c.target - msNow();
                        if (left > 0.0)
                        {
                            if (left > 1.5)
                            {
#if defined(PS2X_HAS_SDL3)
                                SDL_DelayNS(1000000u);
#else
                                std::this_thread::sleep_for(std::chrono::milliseconds(1));
#endif
                            }
                            else
                                std::this_thread::yield();
                            continue;
                        }
                        break;
                    }
                    if (gridOn && gridRealFloor && gridFloor > msNow())
                    {
                        // P2: early, but not before the floor.
                        if (!realHeld)
                            ++gridRealFloors;
                        realHeld = true;
                        const double left = gridFloor - msNow();
                        if (left > 1.5)
                        {
#if defined(PS2X_HAS_SDL3)
                            SDL_DelayNS(1000000u);
#else
                            std::this_thread::sleep_for(std::chrono::milliseconds(1));
#endif
                        }
                        else
                            std::this_thread::yield();
                        continue;
                    }
                    ++m_ilog.holdCut;
                    break;
                }
                const double left = c.target - msNow();
                if (left <= 0.0)
                    break;
                if (left > 1.5)
                {
#if defined(PS2X_HAS_SDL3)
                    SDL_DelayNS(1000000u);
#else
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
#endif
                }
                else
                    std::this_thread::yield();
            }
        }
    }
    else if (ff)
    {
        // Fast-forward: at most ~60 presents a second, as without PS2X_FRAME_RATE.
        const auto now = Clock::now();
        if (now - m_ffLastPresent < std::chrono::microseconds(static_cast<int64_t>(ps2x::ff::presentGapMs() * 1000.0)))
        {
            m_realFfSkipped = !between;
            m_passStart = {};
            return;
        }
        m_ffLastPresent = now;
    }
    else if (m_nextSlot.time_since_epoch().count())
    {
        for (;;)
        {
            if (m_waitProbe && m_waitProbe())
            {
                ++m_ilog.holdCut;
                break;
            }
            const Clock::duration left = m_nextSlot - Clock::now();
            if (left <= Clock::duration::zero())
                break;
            if (left > std::chrono::microseconds(1500))
            {
#if defined(PS2X_HAS_SDL3)
                SDL_DelayNS(1000000u); // a high resolution timer on Windows (a plain 1 ms sleep can take 15.6 ms)
#else
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
#endif
            }
            else
                std::this_thread::yield();
        }
    }
    if (gridOn)
    {
        const double startMs = msNow();
        // fps-cap-1214 D1: the next floor from the slot when the present started on it (or up to half a spacing late), else from the start
        // (P2: a real image that went before its slot; =0 as the first side build).
        const bool onSlot = c.target > 0.0 && startMs - c.target <= 0.5 * c.spaceMs && (!gridRealFloor || startMs >= c.target - 0.5);
        // fps-cap-1214 g2 PS2X_PRESENT_GRID_FROM_START (default 1; =0 as build f): a present that started after its slot floors the next one
        // from its start; from the slot it let the next present go as little as half a spacing after it (p1 4.4-5 ms at 120, 23 % under one
        // refresh).
        static const bool gridFromStart = envInt("PS2X_PRESENT_GRID_FROM_START", 1) != 0;
        gridLast = onSlot ? (gridFromStart ? std::max(c.target, startMs) : c.target) : startMs;
        if ((++gridPresents % 1200u == 0u || gridPresents == 30u) && ps2x::present_stats::logOn()) // also once early (short runs)
            std::fprintf(stderr, "[gs] frame rate present grid (PS2X_PRESENT_GRID): spacing %.3f ms, %llu presents, %llu held to one spacing after the "
                                 "previous one, %llu in-betweens dropped (the game thread waited), %llu real images kept their slot, %llu held to the floor "
                                 "(PS2X_PRESENT_GRID_REAL_HOLD), %llu in-betweens kept their slot (PS2X_PRESENT_GRID_BETWEEN_HOLD)\n",
                         c.spaceMs, static_cast<unsigned long long>(gridPresents), static_cast<unsigned long long>(gridHeld),
                         static_cast<unsigned long long>(gridDropped), static_cast<unsigned long long>(gridRealHolds),
                         static_cast<unsigned long long>(gridRealFloors), static_cast<unsigned long long>(gridBetweenHolds));
    }
    const auto presentStart = Clock::now();
    timedVsync(g_api, reinterpret_cast<const Pcsx2GsPrivRegs *>(&regs));
    g_flushedGif = false;
    const auto presented = Clock::now();
    m_nextSlot = presented + kSlot;
    --m_slotCredit;
    ++m_ilog.presents;
    if (c.on && !shotOnly)
    {
        // The grid runs on from the slot (not from when the present returned), so the spacing holds; behind it by
        // more than a period (a slow pass, a stall): it starts again from now.
        const double done = c.Now();
        const double from = c.target > 0.0 ? c.target : done;
        c.nextSlot = c.spaceMs > 0.0 ? std::max(from + c.spaceMs, done) : done;
        // Spacing (PS2X_FRAME_RATE_SPACING=0: off, A/B): a present that ended more than half a period after its slot
        // (it started late or blocked in the swap chain) puts the next one a full period after it. Without it the
        // passes that waited go out back to back (2.5-6 ms apart on the PC, user-quick d4-1111), fill the swap
        // chain's queue and the next present blocks there for 12-33 ms: one interval over 25 ms.
        static const bool spacing = envInt("PS2X_FRAME_RATE_SPACING", 1) != 0;
        if (spacing && !c.sim && c.spaceMs > 0.0 && done > from + 0.5 * c.spaceMs)
        {
            c.nextSlot = std::max(c.nextSlot, done + c.spaceMs);
            ++c.spaced;
        }
        c.lastPresent = done;
        c.target = -1.0;
        g_budget.Presented(sendMs, std::chrono::duration<double, std::milli>(presented - presentStart).count(), msNow(),
                           between, !c.sim && !ps2x::ff::active());
        if (c.tlog && c.tlogRows < 500000u)
        {
            std::fprintf(c.tlog, "%llu,%.3f,%.4f,%d\n", static_cast<unsigned long long>(c.fields), done, c.t,
                         between ? 1 : 0);
            if (++c.tlogRows % 120u == 0u)
                std::fflush(c.tlog); // test runs end with a kill
        }
    }
    if (const char *dir = nearShotDir(m_fields + 1u)) // m_fields counts this vsync after it (VSync)
    {
        std::string name = "near-" + std::to_string(m_fields + 1u);
        if (between)
            name += "-b" + std::to_string(++m_betweenShots);
        g_api->snapshot((std::filesystem::path(dir) / (name + ".bmp")).string().c_str());
    }
    // Cost of the pass: sending its GIF data plus the present call (the hold is not counted).
    if (sendMs >= 0.0)
    {
        const double ms = sendMs + std::chrono::duration<double, std::milli>(presented - presentStart).count();
        double &ema = between ? m_passEma : m_realEma;
        ema = ema == 0.0 ? ms : ema * 0.8 + ms * 0.2;
        if (between)
        {
            ++m_ilog.passes;
            m_ilog.passMs += ms;
            m_ilog.passMaxMs = std::max(m_ilog.passMaxMs, ms);
        }
        else
            m_ilog.realMs += ms;
    }
    m_passStart = {};
    if (between)
    {
        WriteFrameTime(presentStart, false, true);
        g_presents.fetch_add(1u, std::memory_order_relaxed); // F3 "Screen"; the game's flips (F3 "Game") are not touched
    }
    else
        m_realPresented = true;
}

bool GSPcsx2Backend::InterpVSync(const GSVSyncRegs &regs)
{
    m_realPresented = false;
    m_realFfSkipped = false;
    m_frameShown = false;
    m_betweenShots = 0u;
    ++m_ilog.fields;
    m_realStart = std::chrono::steady_clock::now();
    m_slotCredit = std::min(m_slotCredit + 2, 2);
    const bool ff = ps2x::ff::active();
    float ts[3] = {};
    uint32_t count = 0u;
    bool costSkip = false;
    bool busy = false; // the game thread waits for this one (D2: straight to the 60 path)
    double costLoad = 0.0; // D2: the passes' cost against its limit
    if (ff)
        m_interp->Flush(); // passthrough while fast-forwarding
    else
    {
        const uint32_t fields = std::min(m_fieldsSinceFrame, 2u);
        const uint32_t k = 2u * fields; // presents for the coming frame
        // PS2X_FRAME_RATE_NO_COST=1 (tests only: lavapipe's CPU GS never fits): in-between images whatever they cost.
        static const bool noCost = envInt("PS2X_FRAME_RATE_NO_COST", 0) != 0;
        busy = !noCost && m_waitProbe && m_waitProbe();
        costLoad = ((k - 1u) * m_passEma + m_realEma) / (kFieldMs * fields * 0.9);
        costSkip = busy || (!noCost && costLoad > 1.0);
        if (costSkip && !busy)
            m_passEma *= 0.95; // not measured while skipped: let it come down so a lighter scene tries again
        if (!costSkip && !g_m3.on)
        {
            count = k - 1u;
            for (uint32_t i = 0; i < count; ++i)
                ts[i] = static_cast<float>(i + 1u) / static_cast<float>(k);
        }
    }
    if (g_m3.on)
    {
        // M3: the window of the frame this vsync may show; the passes' t come from Between().
        M3Clock &c = g_m3;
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
        c.spaceMs = g_budget.Spacing(c.periodMs, hostDisplayRefreshHz(), msNow());
        g_budget.MaybeLog("pcsx2", msNow(), m_passEma);
        c.candLen = std::min(m_fieldsSinceFrame, 2u) * (c.sim ? kFieldMs : c.fieldMs);
        // w: one window after the last one, pulled a tenth of the way to this vsync's time (the GS thread takes the
        // vsync late while it holds the last window's presents); 4 ms off: this vsync's time.
        const double expected = c.winStart + c.winLen;
        c.candStart = c.winStart < 0.0 || std::fabs(now - expected) > 4.0 ? now : expected + 0.1 * (now - expected);
        c.target = -1.0;
        c.asked = false;
        c.realHidden = false;
        c.given = 0u;
        if (!ff)
        {
            // At least one in-between pass and the real one must fit in 90 % of the window.
            static const bool noCost = envInt("PS2X_FRAME_RATE_NO_COST", 0) != 0;
            busy = !noCost && !c.sim && m_waitProbe && m_waitProbe();
            costLoad = (m_passEma + m_realEma) / (0.9 * c.candLen);
            costSkip = busy || (!noCost && !c.sim && costLoad > 1.0);
            if (!costSkip)
                count = toa::interp::Interpolator::kAskSink;
        }
    }
    const uint64_t framesBefore = m_interp->Total().frames;
    m_interp->VSync(reinterpret_cast<const toa::interp::VSyncRegs &>(regs), ts, count);
    if (m_interp->Total().frames == framesBefore)
    {
        m_fieldsSinceFrame += m_fieldsSinceFrame < 1024u ? 1u : 0u;
        if (!m_realPresented && !m_realFfSkipped)
            ++m_ilog.creditSkip;
        return !m_realFfSkipped;
    }
    m_fieldsSinceFrame = 1u;
    if (g_m3.on)
    {
        g_m3.winStart = g_m3.candStart;
        g_m3.winLen = g_m3.candLen;
    }
    // The last 600 shown frames, printed then (as PS2X_PRESENT_PACE's summary).
    InterpLog &log = m_ilog;
    ++log.frames;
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
                    log.why[i] = log.why[i] ? log.why[i] : st->why; // the 8th slot takes the rest under its name
                    ++log.whyCount[i];
                    break;
                }
        }
        if (count > 0u && st->prims > 0u && log.matchCount < 600u)
            log.matchMs[log.matchCount++] = static_cast<float>(st->matchMs);
        // D2: a frame with in-between images (or a cut) is good; one skipped for cost or matching is bad; the rest
        // (fast-forward, no previous frame, read-backs, ...) decides nothing.
        Bypass &b = g_bp;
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
                    g_obs.backoffMs = 1000.0;
                    g_obs.failBytes = 0.0;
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
                b.probeAt = m_realStart + std::chrono::microseconds(static_cast<int64_t>(b.backoffMs * 1000.0));
                b.checkAt = m_realStart + std::chrono::seconds(1);
                b.entryAt = m_realStart;
                // A stopped match: at least the budget it was stopped at. Not extrapolated over the part done: the
                // key-table build runs before any pass, so a match stopped just after it reported done ~ 0 and the
                // extrapolation overstated it up to 20 times (d3ab-verdict, dialogue-night never probed).
                const double matchLoad = std::max(1.0, st->matchMs / kMatchBudgetMs);
                b.entryLoad = busy ? 0.0 : costSkip ? costLoad : matchLoad;
                b.entryBytes = b.bytesEma;
                ++b.entered;
                if (bypassTest().log)
                    std::fprintf(stderr, "[gs] D2 entry (%s): first field on the 60 path %llu, load %.2f\n",
                                 busy ? "busy" : costSkip ? "cost" : "match", static_cast<unsigned long long>(m_fields + 2u),
                                 b.entryLoad);
            }
        }
    }
    // Every 600 frames, and once after the first 120 (short test runs).
    static bool first = true;
    if (log.frames >= 600u || (first && log.frames >= 120u))
    {
        first = false;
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
        std::fprintf(stderr, "[gs] frame rate %u, last %u frames: %u interpolated, %u cut, %u skipped for cost (or "
                             "fast-forward), %u for matching over 4 ms, %u passthrough; match ms p50 %.2f p99 %.2f max "
                             "%.2f; in-between pass %.2f ms mean (max %.2f), real pass %.2f ms mean; %u holds ended by "
                             "the game thread, %u fields without a present; %u presents over %u fields\n",
                     FrameRate(), log.frames, log.interpolated, log.cut, log.skipCost, log.skipMatch, log.passthrough, p50, p99, max,
                     log.passes ? log.passMs / log.passes : 0.0, log.passMaxMs, log.realMs / log.frames, log.holdCut,
                     log.creditSkip, log.presents, log.fields);
        if (g_bp.entered || g_bp.probes || g_obs.runs)
            std::fprintf(stderr, "[gs] frame rate %u: D2 bypass (60 path) %u entries, %u probes, %u checks kept it "
                                 "(no parse), %u fields on it, %u observe probes (%u passed)\n", FrameRate(),
                         g_bp.entered, g_bp.probes, g_bp.held, g_bp.fields, g_obs.runs, g_obs.passed);
        if (log.passthrough)
        {
            std::string reasons;
            for (uint32_t i = 0; i < 8u && log.why[i]; ++i)
                reasons += (i ? ", " : "") + std::string(*log.why[i] ? log.why[i] : "?") + " x" + std::to_string(log.whyCount[i]);
            std::fprintf(stderr, "[gs] frame rate %u, passthrough: %s\n", FrameRate(), reasons.c_str());
        }
        if (g_m3.on)
        {
            std::fprintf(stderr, "[gs] frame rate %u, clock: %u real passes not presented (the slot after "
                                 "the window went to the next frame), %u presents spaced after a late one\n",
                         FrameRate(), g_m3.hidden, g_m3.spaced);
            g_m3.hidden = 0u;
            g_m3.spaced = 0u;
        }
        log = InterpLog{};
    }
    return !m_realFfSkipped;
}

void ps2x::gs::setAspect(Aspect aspect)
{
    if (g_setAspect)
        g_setAspect(aspect == Aspect::Stretch ? 2u : aspect == Aspect::R16_9 ? 1u : 0u);
}

#else // no pcsx2gs_api.h: the built-in GS only

void ps2x::gs::setAspect(Aspect) {}

bool GSPcsx2Backend::Requested() { return false; }
uint32_t GSPcsx2Backend::FrameRate() { return 60u; }
void GSPcsx2Backend::AttachHostWindow(const HostNativeWindow &) {}
void GSPcsx2Backend::HostTick() {}
bool GSPcsx2Backend::Active() { return false; }
void GSPcsx2Backend::SetOsd(const char *, uint32_t, float, const char *) {}
void GSPcsx2Backend::SetMenu(void *, void *) {}
void GSPcsx2Backend::SetMenuInput(const void *) {}
void GSPcsx2Backend::SetHostUiVisible(bool) {}
bool GSPcsx2Backend::HostUiVisible() { return false; }
uint64_t GSPcsx2Backend::Presents() { return 0u; }
uint64_t GSPcsx2Backend::VramMB() { return 0u; }
bool GSPcsx2Backend::PanelSupported() { return false; }
bool GSPcsx2Backend::PanelArea(uint32_t &width, uint32_t &height) { width = height = 0u; return false; }
void GSPcsx2Backend::PanelShow(const uint8_t *, uint32_t, uint32_t, int32_t, int32_t, uint32_t) {}
void GSPcsx2Backend::SetSaveIcon(bool) {}
bool GSPcsx2Backend::RepresentLast() { return false; }
GSPcsx2Backend::GSPcsx2Backend() = default;
GSPcsx2Backend::~GSPcsx2Backend() = default;
bool GSPcsx2Backend::EnsureOpen() { return false; }
void GSPcsx2Backend::Initialize(uint8_t *, uint32_t) {}
void GSPcsx2Backend::Reset() {}
void GSPcsx2Backend::GsReset() {}
void GSPcsx2Backend::BeginTransfer(const GSTransferCommand &) {}
uint32_t GSPcsx2Backend::ConsumeLocalToHostBytes(uint8_t *, uint32_t) { return 0u; }
void GSPcsx2Backend::SnapshotVram(std::vector<uint8_t> &out) const { out.clear(); }
bool GSPcsx2Backend::ReadTransfer(const GSTransferCommand &, std::vector<uint8_t> &) { return false; }
GSTransferSnapshot GSPcsx2Backend::GetTransferSnapshot() const { return {}; }
void GSPcsx2Backend::RawGif(const uint8_t *, uint32_t) {}
void GSPcsx2Backend::VSync(const GSVSyncRegs &) {}
void GSPcsx2Backend::WriteFrameTime(std::chrono::steady_clock::time_point, bool, bool) {}

#endif

// Every platform (also without pcsx2gs_api.h): main.cpp's native texture pack uses the same lookup.
#if defined(_WIN32) && !defined(PS2X_HAS_PCSX2_GS)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#endif

std::filesystem::path GSPcsx2Backend::ExeFolder()
{
#if defined(_WIN32)
    wchar_t path[MAX_PATH] = {};
    const DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
    return length ? std::filesystem::path(path).parent_path() : std::filesystem::current_path();
#elif defined(__APPLE__)
    // No /proc on macOS: the loader's path of the executable (a toa started from another folder still finds its own).
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string self(size, '\0');
    if (size == 0 || _NSGetExecutablePath(self.data(), &size) != 0)
        return std::filesystem::current_path();
    self.resize(std::strlen(self.c_str()));
    std::error_code error;
    const std::filesystem::path real = std::filesystem::canonical(self, error);
    return (error ? std::filesystem::path(self) : real).parent_path();
#else
    std::error_code error;
    const std::filesystem::path self = std::filesystem::read_symlink("/proc/self/exe", error);
    return error ? std::filesystem::current_path() : self.parent_path();
#endif
}

std::filesystem::path GSPcsx2Backend::TexturePackFolder(bool *fromEnv)
{
    const std::filesystem::path exe = ExeFolder();
    const char *textureDir = std::getenv("PS2X_PCSX2_TEXTURE_DIR");
    const bool env = textureDir && *textureDir;
    if (fromEnv)
        *fromEnv = env;
    if (env)
        return std::filesystem::path(textureDir);
    const char *dataDirValue = std::getenv("PS2X_DATA_DIR");
    const std::filesystem::path dataDir = (dataDirValue && *dataDirValue) ? std::filesystem::path(dataDirValue) : exe;
    const std::filesystem::path folder = dataDir / "textures" / TOA_S("SLUS-21386");
    std::error_code ec;
    if (std::filesystem::is_directory(folder / "replacements", ec))
        return folder;
    std::filesystem::path base = exe;
    for (int up = 0; up < 4; ++up, base = base.parent_path())
        if (std::filesystem::is_directory(base / "textures" / TOA_S("SLUS-21386") / "replacements", ec))
            return base / "textures" / TOA_S("SLUS-21386");
    return folder;
}
