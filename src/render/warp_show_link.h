// nft-warp-1 show thread (PS2X_FRAME_RATE_WARP_SHOWTHREAD=1): the two values the frame-rate wrapper and the Vulkan device pass each
// other without a change of the device interface (function-local statics of inline functions: one object per process). Test link only;
// a merge into main turns them into PresentMerge / Device members.
//   active: the device's presenter thread runs (set by the device, read by the wrapper: no WarpHold on the GS thread then).
//   target: msNow() time (steady_clock ms) the next show should be presented at, or < 0 (none: simulated clock, non-warp presents).
#pragma once

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <vector>

namespace toa::render
{
    inline std::atomic<bool> &warpShowThreadActive()
    {
        static std::atomic<bool> value{false};
        return value;
    }

    inline std::atomic<double> &warpShowTarget()
    {
        static std::atomic<double> value{-1.0};
        return value;
    }
    // boss-delay-1217: warp shows (PresentMerge::warp = 2) that did not reach the window (left out, timed out, failed); GS thread only. The
    // wrapper counts a show of a frame only when this did not move, so a frame whose in-betweens were all left out still gets its real picture.
    inline std::atomic<uint32_t> &warpShowSkips()
    {
        static std::atomic<uint32_t> value{0};
        return value;
    }
    // fps-cap-1214 D1 (PS2X_PRESENT_GRID, default 1): the frame rate's present spacing for the next show, or < 0 (no grid: the device's
    // minimum gap only, as before; toa.ini unlocked has no spacing). Set by the wrapper with the target, taken by the device with it.
    inline std::atomic<double> &warpShowGap()
    {
        static std::atomic<double> value{-1.0};
        return value;
    }
    // fps-cap-1214 N1/N2 (PS2X_PRESENT_GRID_POST, default 1, needs PS2X_PRESENT_GRID): the GS thread's post grid. gridPostGap: the present
    // spacing while a frame rate grid is on (< 0: off; set by the wrapper before each present, warp or ordinary); gridPostLast: the target
    // of the last post (GS thread only: the device stamps every post at >= last + gap, so no post goes to the presenter unpaced).
    inline bool presentGridPost()
    {
        static const bool on = []
        {
            const char *g = std::getenv("PS2X_PRESENT_GRID");
            const char *v = std::getenv("PS2X_PRESENT_GRID_POST");
            return !(g && *g && std::atoi(g) == 0) && !(v && *v && std::atoi(v) == 0);
        }();
        return on;
    }
    inline std::atomic<double> &warpShowGridPostGap()
    {
        static std::atomic<double> value{-1.0};
        return value;
    }
    inline std::atomic<double> &warpShowGridPostLast()
    {
        static std::atomic<double> value{-1.0};
        return value;
    }
    // N2: ms the presenter's last gridded show started after its target (the presenter writes, the wrapper reads; a show held to the
    // previous call's end, N1b, makes it lag: the wrapper then drops in-betweens until it is back on time).
    inline std::atomic<double> &warpShowGridLag()
    {
        static std::atomic<double> value{0.0};
        return value;
    }
    // guard2-1222 (the device adds, the wrapper reads; two threads with PS2X_NATIVE_RENDER_THREAD=1): total ms the GS thread waited for room or an image in the show queue
    // while the presenter only held a show back for its time (its own pacing). A wait on a present or acquire call is not in here.
    inline std::atomic<double> &warpShowPaceWaitMs()
    {
        static std::atomic<double> value{0.0};
        return value;
    }
    inline double presentGridEnv(const char *name, double def, double hi)
    {
        const char *v = std::getenv(name);
        if (!v || !*v)
            return def;
        char *end = nullptr;
        const double d = std::strtod(v, &end);
        return end != v && d >= 0.0 && d <= hi ? d : def; // not a number, NaN or out of range: the default
    }
    // fps-cap-1214 h (a) PS2X_PRESENT_GRID_END_BAND (spacings, default 0.04; =0 as build g): the end floor (N1b) acts only when it is later
    // than the grid by more than this. Without the band a present call a little longer than usual moved the whole grid each time, and the
    // presenter's queue ran 13-25 ms behind the posts.
    inline double presentGridEndBand()
    {
        static const double v = presentGridEnv("PS2X_PRESENT_GRID_END_BAND", 0.04, 1.0);
        return v;
    }
    // fps-cap-1214 h (b) PS2X_PRESENT_GRID_QUEUE_LIMIT (spacings, default 1; =0 off): an in-between the presenter could only start more than
    // this after its slot (the shows queued before it, one spacing each) is not made, so the queue empties again after a slow stretch.
    inline double presentGridQueueLimit()
    {
        static const double v = presentGridEnv("PS2X_PRESENT_GRID_QUEUE_LIMIT", 1.0, 8.0);
        return v;
    }
    // GS thread only: when a gridded show posted now could start (ms, the targets' clock) for a spacing, or < 0 (nothing known). Set by the
    // device while its presenter thread runs.
    inline std::function<double(double)> &warpShowPredict()
    {
        static std::function<double(double)> value;
        return value;
    }
    // pace-b-1220: GS thread only, like warpShowPredict. The device supplies the slow-display check while the presenter runs.
    struct WarpBetweenPace
    {
        std::function<bool(double, double)> canWait;
        bool decided = false;
        uint64_t paced = 0;
        uint64_t noRoom = 0; // pace-b-1220 guard: in-betweens posted at once, no spare GS time in the frame
        double waitMs = 0.0;
        double holdCpuMs = 0.0; // pace-lite-1220 probe: GS thread CPU spent inside the holds (log only)
    };
    // pace-lite-1220 (PS2X_PACE_LITE, default 1; =0 as before): the in-between hold sleeps to its target instead of spinning
    // its last 1.5 ms, and the show skips the swapchain clear when its picture covers the whole image.
    inline bool paceLiteOn()
    {
        static const bool on = [] { const char *v = std::getenv("PS2X_PACE_LITE"); return !(v && *v == '0'); }();
        return on;
    }
    inline WarpBetweenPace *&warpBetweenPace()
    {
        static WarpBetweenPace *value = nullptr;
        return value;
    }
    // fps-cap-1214 g (log only): why the next ordinary present (no warp target) is posted: 1 no new frame (the last image again), 2 a frame
    // without in-betweens, 3 the warp declined the frame, 4 other; 0 = not from the frame rate path. The wrapper sets it, the device's post
    // takes it (counted per source in the exit line).
    inline std::atomic<int> &warpShowSource()
    {
        static std::atomic<int> value{0};
        return value;
    }
    // fps-cap-1214 D3 (PS2X_PRESENT_COUNT_SHOWN, default 1): the FPS counter counts the show thread's presents, not the GS thread's posts.
    inline bool presentCountShown()
    {
        static const bool on = []
        {
            const char *v = std::getenv("PS2X_PRESENT_COUNT_SHOWN");
            return !(v && *v && std::atoi(v) == 0);
        }();
        return on;
    }
    // GS thread: the last presentMerged went to the presenter thread (a post, not a present).
    inline bool &warpShowPostedViaThread()
    {
        thread_local bool value = false;
        return value;
    }
    // play-hang-1221: the overlay of this thread's current present holds the in-game panel's list (set by the presenter, read by the
    // device when it posts the show), and the presents that carried it and reached vkQueuePresentKHR (on either thread).
    inline bool &presentCarriesPanel()
    {
        thread_local bool value = false;
        return value;
    }
    inline std::atomic<uint64_t> &panelShownPresents()
    {
        static std::atomic<uint64_t> value{0};
        return value;
    }
    // Both counts for the side build's log line: warp shows posted (GS thread), presents the show thread made.
    inline std::atomic<uint64_t> &warpShowPostCount()
    {
        static std::atomic<uint64_t> value{0};
        return value;
    }
    inline std::atomic<uint64_t> &warpShowShownCount()
    {
        static std::atomic<uint64_t> value{0};
        return value;
    }
    // F2 (PS2X_FRAME_RATE_WARP_LATESKIP=1): the targets of the in-betweens the wrapper did not show (they could not be on screen before the real
    // flight finished on the GPU), handed to the device, which writes them to the stamp file as 'L' rows. GS thread only (both sides run on it).
    inline std::vector<double> &warpShowLateSkips()
    {
        static std::vector<double> value;
        return value;
    }
    // A stretch at 30 ticks: is the ring's newest picture one of this stretch, so that in-betweens may start from it? After a keep: `had` before it, `kept` its
    // answer, `heldFlip`: the picture was an early flip's (gs_flip_hold.h). Such a flip brings no picture, so when nothing is kept for it nothing changes: false at the
    // start of the stretch stays false, and inside it the ring's newest picture is still the one on the screen. A real picture that was not kept: false.
    inline bool stretchHasPicture(bool had, bool kept, bool heldFlip) { return kept || (heldFlip && had); }
    // guardpark-1222: the second in-between pictures shown while a map is at 30 ticks with the later window (PS2X_FIELD_60_PARK_LAG=1), all so far: written
    // by the frame-rate wrapper (GS thread), read by the field60 guard, which leaves their GPU time out: 60 ticks do not need them.
    inline std::atomic<uint64_t> &parkSecondShows()
    {
        static std::atomic<uint64_t> value{0};
        return value;
    }
    // blk60-1220: the game's mode word says battle (g_Game+0x3AC low 12 bits == 8); written once per field by the EE thread's field hook
    // (autosave.cpp tick), read by the frame-rate wrapper on the GS thread (a field late at most).
    inline std::atomic<bool> &gameInBattle()
    {
        static std::atomic<bool> value{false};
        return value;
    }
    // f60-60ib-1220: at FrameRate 60 with field60 on, in-betweens while the field runs at 30 game ticks (PS2X_FIELD_60_FALLBACK_BETWEEN,
    // default on, =0 off); decided once at start, defined in gs_native_frame_rate.cpp (declared here: that header is in every game file).
    bool fieldBetweenArmed60();
    // f60-60ib-1220: the game frame's timing call ran the field at 30 ticks (field60.cpp timing, EE thread; read by the wrapper on the GS thread).
    inline std::atomic<bool> &fieldAt30Ticks()
    {
        static std::atomic<bool> value{false};
        return value;
    }
    // fell-1222: the stretch at 30 ticks began with a fall-back of the guard straight from 60 (field60.cpp, EE thread), so it lasts for seconds: the later window
    // (gs_native_frame_rate.cpp ParkLag) starts at once. After a battle, a map entry or a talk it is false: there the field is often at 30 for a second only.
    inline std::atomic<bool> &fieldFellTo30()
    {
        static std::atomic<bool> value{false};
        return value;
    }
    // One game frame: `fell` = the answer before it, `was60` = the frame before ran in the field at 60, `field` / `at60` = this one, `guard` = the guard holds 30 (not a map entry waiting for its first step up).
    inline bool fellTo30(bool fell, bool was60, bool field, bool at60, bool guard) { return field && !at60 && (fell || (was60 && guard)); }
    // blk60-1220: the frame-rate wrapper's last real frame had in-between slots (warp direct with in-betweens on, not the battle lock); set
    // by the wrapper, read by the device's default present queue cap (4 with in-betweens, 2 without).
    inline std::atomic<bool> &warpBetweensLive()
    {
        static std::atomic<bool> value{false};
        return value;
    }
} // namespace toa::render
