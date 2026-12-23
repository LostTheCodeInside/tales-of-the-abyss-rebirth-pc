#include "field60.h"
#include "runtime/ps2_hold.h"
#include "runtime/ps2_fast_forward.h"
#include "field60_rules.h"
#include "field60_talk.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_audio.h"
#include "runtime/ps2_save_state.h"
#include "runtime/ps2_audio_level.h"
#include "runtime/vu_load.h"
#include "runtime/gs/gs_levelb.h"
#include "ps2x/iop/iop_subsystem.h"
#include "render/native_frame_timing.h"
#include "render/thread_cpu.h"
#include "render/warp_show_link.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <time.h>
#endif
#include "field60_learn.h" // after ps2_runtime.h: it may pull <windows.h> (macros)

// field60-1208: field scenes at 60 game ticks per second (timestep-1208, field60-1208.md).
// The game keeps one byte, g_Sys+0x68 = n = vblanks per game frame - 1, and derives from it in Sys_UpdateFrameTiming
// (sub_0032E140) the frame time dt (+0x6C), the step in 60 Hz units (+0x70) and the flip interval (sub_001A60A8).
// Towns, dungeons and the world map use n = 1 (30 fps); battle, menus and skits n = 0. Most game code scales by step
// or dt, and the n readers are written for both values, so the field runs at n = 0 when it is let: Game_Frame calls
// Sys_UpdateFrameTiming every frame, and every main-ELF writer of n = 1 (Field_Update's per-frame reset included)
// calls it right after the write. The wrapper turns n = 1 into 0 there, in modes 6 (field) and 9 (world map, =2),
// and puts the two frame counts the writers derived from n = 1 (gp 0x5D8074 = 30/(n+1), 0x5D8070 = 8/(n+1)) at their
// n = 0 values. Any other n (0, 0xFF for movies) passes through.
// Per-call movers: NPCs move through the integrator sub_0028FED0 (position += a per-call delta, no step), so at 60
// ticks they would walk twice as fast. For the actor classes in the halve list (vptr values, PS2X_FIELD_60_HALVE,
// hex, comma separated), the integrator's move is halved while the field runs at 60. A class not in the list is
// not halved; each class is logged once when it first moves at 60 (the audit's census).
// Load guard: the field runs at 60 only while the host keeps up. Game_Frame's call of the timing function (return
// address 0x11A288) marks each game frame. In each window of 60 frames at n = 0, a frame whose host-time period is
// over PS2X_FIELD_60_GUARD_MS (default 20.8 ms = 1.25 vblanks: it missed its vblank) is late; more than 6 late frames
// (10 %) make the field fall back to n = 1 (30) for a hold (15 s, doubled after each fall-back within 60 s of the last
// retry, at most 120 s), then it tries 60 again. A few long frames (a load) stay under the count. One log line per
// switch. PS2X_FIELD_60_GUARD=0: no guard (host functional gates).
// Audio rule (the sound must not break at 60): a window at 60 also falls back when the host audio queue (ps2_audio::health)
// ran dry in it, played over 50 ms pitched down for a speed dip, switched its time-stretch on, or its smoothed speed is
// under 0.97 - the EE kept its frames but not real time. The first window after a map change or a retry is not judged
// (a load leaves the queue low). Late stage "audio". PS2X_FIELD_60_GUARD_AUDIO=0: frame time only.
// l27 (guard-fix-1212): the prediction scales the 30-tick CPU by the map's measured CPU ratio (60 / 30; Windows reads the
// CPU from the thread's cycle counter), a map that never ran at 60 here probes under 17 ms, the frames right after an
// entry / load / step up are settle frames (not measured, only a real stall falls back), and one fall-back moves a learned
// ratio only part of the way.
void sub_0032E140_0x32e140(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void sub_0028FED0_0x28fed0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void sub_0028EC00_0x28ec00(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void sub_0021C320_0x21c320(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void sub_0028DDB0_0x28ddb0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);

// The FIELD overlay's function table (src/overlays.cpp): the world map's per-tick party move lives there.
extern const uint32_t g_ps2RecompiledFunctionTableBase_field;
extern const uint32_t g_ps2RecompiledFunctionTableEnd_field;
extern PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable_field[];

namespace toa::field60
{
namespace
{
    constexpr uint32_t kRamMask = (32u << 20) - 1u;
    constexpr uint32_t kTiming = TOA_A(0x32E140u);     // Sys_UpdateFrameTiming
    constexpr uint32_t kIntegrator = TOA_A(0x28FED0u); // the NPC position integrator (census only)
    constexpr uint32_t kVelocity = TOA_A(0x28EC00u);   // oCNpc slot 19: sets the per-call move +0x30..0x38
    constexpr uint32_t kSysPtr = TOA_A(0x5D802Cu);     // g_Sys
    constexpr uint32_t kCurrentMap = TOA_A(0x5D7AE0u); // the field's current map (src/fast_load.cpp)
    constexpr uint32_t kFieldMapObj = TOA_A(0x5D7AE4u); // the field map object: +0x264 lock bits, +8 bit 0 NPC talk (cutscene_skip.cpp)
    constexpr uint32_t kKickWait = TOA_A(0x1A4430u); // the function that holds the EE's frame-kick wait (ee_idle_loops)
    constexpr uint32_t kGamePtr = TOA_A(0x5D7808u);    // g_Game: +0x3AC mode word
    constexpr uint32_t kCount30 = TOA_A(0x5D8074u);    // 30 / (n+1)
    constexpr uint32_t kCount8 = TOA_A(0x5D8070u);     // 8 / (n+1)
    constexpr uint32_t kVarTable = TOA_A(0x5F4FC0u);   // pointer to the script variables: 8 B each, int value at +4
    constexpr uint32_t kStoryVar = 0x88u;              // story progress (src/wm_music.cpp)

    int g_level = 0; // 1 = mode 6, 2 = modes 6 and 9
    std::vector<uint32_t> g_halve;
    std::atomic<bool> g_active{false}; // the last timing call ran the field at 60
    std::atomic<uint64_t> g_remaps{0}, g_halved{0}, g_integrated{0}, g_integratedActive{0};
    // Test only (PS2X_FIELD_60_COUNT=1, also with the knob off): per 600 field frames, the share of oCNpc (0x5D0BD0)
    // updates whose integrator changed the position (walking vs standing), so the PC can compare the NPC pause share at 60 and 30.
    constexpr uint32_t kNpcClass = TOA_A(0x5D0BD0u);
    bool g_npcCount = false;
    std::atomic<uint64_t> g_npcCalls{0}, g_npcMoving{0};
    std::unordered_map<uint32_t, std::array<uint8_t, 12>> g_lastPos; // oCNpc position at its last update (g_seenLock)

    using Clock = std::chrono::steady_clock;
    constexpr uint32_t kFrameReturn = TOA_A(0x11A288u); // Game_Frame's call of the timing function
    bool g_guard = true;
    double g_limitMs = 20.8;      // a frame period over this missed its vblank (1.25 x 16.68 ms)
    using rules::kLateMax;        // more late frames than this in a 60-frame window: a late window (field60_rules.h)
    // A window whose mean game frame is over 17 ms runs under ~98 % of real time: the sound queue then drains even with few
    // frames over the late limit (PC 1208d: world map / engeve / sai fell back at means 17.9-21.2 ms after 1-3 s of
    // underruns). Such a window is too slow too.
    using rules::kMeanMax;
    // l22 rule a (a 20-frame sub-window / 3 late in a row ending a window early) is gone in l28: one short dip no longer
    // falls back; a dip that drains the sound falls back on the sound verdict at the window's end, a real stall (3 frames
    // in a row over twice the late limit) at once.
    constexpr int kConsecLate = 3;
    // l28: the 60-tick window's verdict (sustained late windows / consequences / stall, stage by the EE's need):
    // rules::judge in field60_rules.h; g_lateHist = its late-window history since the step up.
    uint32_t g_lateHist = 0u;
    int g_hitches = 0;
    int g_consec = 0;
    // At 30 one game frame is one tick of game work: the hold's mean EE work per frame predicts the 60-tick frame. A retry
    // waits (the hold goes on) while that is over 15.5 ms, so a map that cannot hold 60 is not retried into a sound cut.
    constexpr double kRetryWorkMax = 15.5;
    // l27: a map that never ran at 60 on this machine (no CPU ratio and no fall-back ratio of its own) steps up while the
    // prediction is under kProbeMax: its first 60 windows measure the real cost (a probe; the late rules still guard it).
    constexpr double kProbeMax = 17.0;
    // l27 transients: the first kEntrySettle field frames after a map entry or a load do not count toward the 30-tick
    // window (the load's own work); the first kStepSettle frames after a step up are judged only by a hard rule (3 frames
    // in a row over twice the late limit: a real stall), and teach nothing.
    constexpr int kEntrySettle = 60, kStepSettle = 30;
    static_assert(rules::kSceneGap == kStepSettle + 2 * 60, "field60_talk.h: kSceneGap = the step settle + two full windows");
    int g_entrySettle = 0, g_stepSettle = 0, g_settleConsec = 0;
    double g_stepCpuR = 1.0; // the CPU ratio the current 60 run stepped up with
    // The calling (EE) thread's CPU time in ms: the hold's EE work per tick at 30 is the CPU time over the window / ticks
    // (wall time minus the frame-kick wait would count the 30-tick idle as work).
    // l27: Windows reads it from QueryThreadCycleTime (render/thread_cpu.h: TSC cycles while the thread ran, at the TSC rate
    // measured against steady_clock), not GetThreadTimes: those are charged per clock tick to the thread that runs at the
    // tick, which mis-counts a thread that runs in short bursts (the EE at 30). tickCpuMs() keeps the old clock for the
    // diagnostic line. Linux / macOS: CLOCK_THREAD_CPUTIME_ID (exact) for both.
    double tickCpuMs();
    double threadCpuMs()
    {
#if defined(_WIN32)
        // Cycles since the calling thread started (the guard and the kick-wait hook read it on the EE thread only).
        const double ms = toa::render::threadCpuMs(0, toa::render::threadCpuNow());
        static double offset = -1.0; // the tick clock's value when the cycle clock became valid (one continuous scale)
        if (ms < 0.0)
            return tickCpuMs();
        if (offset < 0.0)
            offset = tickCpuMs() - ms;
        return ms + offset;
#else
        return tickCpuMs();
#endif
    }
    double tickCpuMs()
    {
#if defined(_WIN32)
        FILETIME c, e, k, u;
        if (!GetThreadTimes(GetCurrentThread(), &c, &e, &k, &u))
            return 0.0;
        const auto v = [](const FILETIME &f) { return (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
        return static_cast<double>(v(k) + v(u)) / 10000.0;
#else
        timespec t{};
        if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t) != 0)
            return 0.0;
        return static_cast<double>(t.tv_sec) * 1000.0 + static_cast<double>(t.tv_nsec) / 1e6;
#endif
    }
    // l25: the EE thread's CPU minus the time it spun waiting for IOP batches (IopSubsystem::eeJoinSpinNs, sleeps left
    // out). At 30 ticks the second field of a tick is mostly that spin; at 60 it is game work, so the 30-tick CPU with the
    // spin overstated the 60-tick frame (warehouse 461 on Linux: 10.5 ms per tick with it, 8.1 without, 6.9 real at 60).
    double joinSpinMs() { return static_cast<double>(ps2x::iop::IopSubsystem::eeJoinSpinNs()) / 1e6; }
    double eeWorkMs() { return threadCpuMs() - joinSpinMs(); }
    // slowreal-1223: the GS thread's CPU ms a tick since `from` (a ps2x::gsload::cpu reading); -1: not known.
    double gsMsSince(int64_t from, int ticks)
    {
        const double ms = ticks > 0 ? toa::render::threadCpuMs(from, ps2x::gsload::cpu.load(std::memory_order_relaxed)) : -1.0;
        return ms < 0.0 ? -1.0 : ms / ticks;
    }
    // l26: the EE's whole wait on the IOP join (spin and sleeps), ms since start. Read at 60 only: at 30 the EE's idle
    // field is spent in the same join, so the 30-tick measure cannot tell real wait from idle.
    double joinWaitMs() { return static_cast<double>(ps2x::iop::IopSubsystem::eeJoinWaitNs()) / 1e6; }
    double g_holdSpin0 = 0.0, g_holdSpinMs = 0.0;
    double g_holdJoin0 = 0.0, g_holdJoinMs = 0.0; // l29: IOP join wait over the 30-tick window (an unseen map's join estimate)
    Clock::time_point g_warmUntil{}; // l29: the warm-up after a state load / map entry ends here (field60_rules.h)
    rules::Visit g_visit;             // l30: this map visit's warm-up counters
    double g_holdCpu0 = 0.0;   // thread CPU ms at the hold window's start
    double g_winCpu0 = 0.0;    // thread CPU ms at the 60-tick window's start
    double g_winJoin0 = 0.0;   // l26: IOP join wait at the window's start
    // l26 (field60_learn.h): the learned ratio of the real 60-tick EE work to the prediction at 30, per present-rate class,
    // and the maps kept at 30, across sessions (a file in the data folder) unless learning is off (then in memory only).
    learn::State g_learn;
    int g_class = 1;                 // the present rate's class (PS2X_FRAME_RATE)
    learn::Writer *g_writer = nullptr; // null: nothing persisted (PS2X_FIELD_60_LEARN=0, the gates' --det, no data folder)
    double g_stepPred = 0.0;         // the prediction (CPU + join) x 1 of the current 60 run; 0 = none
    double g_stepCpu = 0.0;          // its CPU part (per tick at 30, spin left out)
    int g_goodSinceSave = 0;
    double g_savedRatio = 1.0;       // the class's ratio at the last save
    std::filesystem::path g_learnFile;
    uint64_t g_exeId = 0u;
    void learnSave()
    {
        if (g_writer)
            g_writer->post(learn::format(g_learn));
        g_goodSinceSave = 0;
        g_savedRatio = g_learn.ratio[g_class];
    }
    double ratioNow() { return g_learn.ratio[g_class]; }
    double ratioFor(uint32_t map) { return learn::ratioFor(g_learn, g_class, map); } // max(class, the map's own)
    double g_holdWorkMs = 0.0;
    int g_holdN = 0;
    bool g_retryNoted = false;
    // Entry at 30: every map (a map change, a state load, the field again after a battle or a menu mode) starts at 30 and
    // steps up to 60 only when the first 60 frames' EE work per tick at 30 is under kRetryWorkMax, so a heavy map never
    // cuts the sound right after its load. Not a fall-back (counted apart).
    bool g_entry = false;
    uint32_t g_entryMap = 0xFFFFFFFFu;
    bool g_guardWasField = false;
    uint32_t g_guardLoads = 0u; // savestate::loadCount() at the last guard frame: a state load is a new entry, also on the same map
    // entry60 (GitHub issue 20; field60_rules.h Entry). PS2X_FIELD_60_ENTRY=0 = the old entry, for tests.
    bool g_entryFast = true;
    rules::Entry g_entryKind = rules::Entry::First;
    int g_calm = 0;             // calm ticks in a row at 30 since the entry
    int g_entryWindow = rules::kFullWindow; // the 30-tick window of the next decision
    double g_workAt = -1.0;     // the EE's work clock at the last field frame of the entry
    bool g_leftAt60 = false;    // the last field frame ran at 60
    int g_cleanRun = 0;         // good 60 windows in a row, and their summed EE need
    double g_cleanNeed = 0.0;
    int g_needSinceSave = 0;
    int64_t g_barMap = -1;      // the next entry on this map is a first visit
    std::chrono::steady_clock::time_point g_enterAt{}, g_fastAt{}; // this entry's start; the last fast entry's step up
    uint64_t g_entryHeld = 0u; // entries that stayed at 30 past their first window
    int g_late = 0;
    bool g_fallback = false;      // the guard holds the field at 30
    std::atomic<bool> g_ownN{false};        // n=0 in the field system was written by the remap, not by the game
    std::atomic<uint64_t> g_restores{0};    // n put back to 1 at a fall-back
    uint64_t g_frames60 = 0u, g_frames30 = 0u; // game frames in field modes at n = 0 / n = 1 since the last share line
    double g_periodMs = 0.0;                     // the last game frame's host period (guardTick)
    int g_periodSkip = 0;                        // frames left out of the period stats after a load hitch / map change
    std::vector<float> g_period60, g_period30;   // field frame periods since the last share line (at most 600 together)

    // " frame ms at 60 p50/p99 a/b, at 30 c/d" of the window's field frames ("-" for none), and the window starts over.
    double g_joinAt = -1.0, g_join60Ms = 0.0, g_join30Ms = 0.0; // l26b: IOP join wait per field frame, at 60 / at 30
    std::string joinText()
    {
        char b[96];
        std::snprintf(b, sizeof b, "; IOP join per frame at 60 %s, at 30 %s ms",
                      g_frames60 ? std::to_string(g_join60Ms / static_cast<double>(g_frames60)).substr(0, 5).c_str() : "-",
                      g_frames30 ? std::to_string(g_join30Ms / static_cast<double>(g_frames30)).substr(0, 5).c_str() : "-");
        g_join60Ms = g_join30Ms = 0.0;
        return b;
    }
    std::string periodText()
    {
        auto q = [](std::vector<float> &v, char *out, size_t size) {
            if (v.empty())
            {
                std::snprintf(out, size, "-");
                return;
            }
            std::sort(v.begin(), v.end());
            const auto at = [&](double f) { return v[static_cast<size_t>(f * static_cast<double>(v.size() - 1u) + 0.5)]; };
            std::snprintf(out, size, "%.1f/%.1f", at(0.5), at(0.99));
        };
        char a[32], b[32], line[96];
        q(g_period60, a, sizeof a);
        q(g_period30, b, sizeof b);
        std::snprintf(line, sizeof line, "; frame ms p50/p99 at 60 %s, at 30 %s", a, b);
        g_period60.clear();
        g_period30.clear();
        return line;
    }
    Clock::time_point g_last{}, g_holdUntil{}, g_retryAt{};
    double g_sumMs = 0.0;
    int g_count = 0;
    double g_holdS = 15.0;
    // Calmer policy (PC run 1: 7 switches in 70 s): first hold 15 s, doubling up to 120 s; the second fall-back on one
    // map parks it (relock-1217, field60_rules.h): the next try comes after 60 s, then twice as long after each failed one.
    constexpr double kHoldFirst = rules::kQuickS; // f60-flower: was 15 s, doubling up to 120 s (rules::quickNext now)
    constexpr int kFallsPerMap = 2;
    uint32_t g_map = 0xFFFFFFFFu;
    int g_mapFalls = 0;
    std::unordered_map<uint32_t, rules::Park> g_parks; // relock-1217: maps that fell back, this session (game maps: under 700)
    std::unordered_map<uint32_t, rules::Hold> g_holds;  // maps a prediction held at 30, this session
    int g_strict = 0;        // a try's first windows left: one late window ends it
    bool g_forced = false;   // this try is a forced one (rules::Hold)
    uint32_t g_forcedMap = 0u;
    rules::Hold g_forcedHold; // its map's record as the try began
    struct CalmRun { int n = 0, late = 0, windows = 0; uint64_t under0 = 0u; } g_calm30; // windows at 30 without a late frame, in a row
    uint64_t g_calm30Under = 0u; // underruns at the last guard frame that reached the calm-window count (its baseline)
    int g_calmWindows = 0;   // calm 30-tick windows in a row
    int g_holdLate = 0;      // 30-tick frames over kCalm30Ms in the window
    double g_holdWallMs = 0.0;
    double g_gpuFlight = -1.0, g_gpuPresent = 0.0; // the GPU's busy shares in the last window at 30, -1 = not measured
    uint64_t g_holdSecond0 = 0u; // guardpark-1222: parkSecondShows() at the hold window's start
    uint64_t g_holdVu0 = 0u;     // lbrule-1222: the VU thread's time in jobs at the hold window's start
    int64_t g_holdGs0 = -1;      // slowreal-1223: the GS thread's CPU there
    Clock::time_point g_vuWaitFrom{}; // this entry waits at 30 for level B's own rule since then ({}: it does not)
    bool g_scene = false;    // an event, a dialogue or a map intro holds the field (set before guardTick)
    struct GpuMs { bool known = false; double flight = 0.0, present = 0.0; uint64_t flights = 0u; };
    GpuMs gpuMs()
    {
        const auto &g = toa::render::nativeGpuTiming();
        if (g.state.load(std::memory_order_relaxed) != 1)
            return {};
        return {true, static_cast<double>(g.flightNs.load(std::memory_order_relaxed)) / 1e6, static_cast<double>(g.presentNs.load(std::memory_order_relaxed)) / 1e6,
                g.flightCount.load(std::memory_order_relaxed)};
    }
    // tat302-1222: nearly every one of `frames` frames between the two reads had its GPU time measured (the times come in a few frames late).
    // Else the difference is only a part of the GPU's work: the timestamps were off, or on for a part of the time (a hidden FPS bar).
    bool gpuWhole(const GpuMs &from, const GpuMs &to, int frames)
    {
        return from.known && to.known && static_cast<double>(to.flights - from.flights) >= 0.8 * frames;
    }
    GpuMs g_holdGpu0{}, g_tryGpu0{}, g_winGpu0{}; // g_winGpu0: f60-flower, the guard window's start
    double g_roomMax = rules::kRoomMax; // PS2X_FIELD_60_TRY_ROOM=<share> (test): the room limit of a try
    // A try's record, from its step up to its end (a fall-back) or its last strict window.
    Clock::time_point g_tryAt{};
    uint64_t g_tryUnder0 = 0u, g_tryUnder = 0u;
    int g_tryFrames = 0, g_tryLate = 0, g_tries = 0, g_tryWindows = 0;
    double g_tryCpu = 0.0, g_tryJoin = 0.0; // per frame, summed over the try's windows
    double g_tryPredicted = -1.0;
    double seconds(Clock::time_point t) { return std::chrono::duration<double>(t.time_since_epoch()).count(); }
    rules::Park *parkOf(uint32_t map)
    {
        if (const auto it = g_parks.find(map); it != g_parks.end())
            return &it->second;
        if (!g_learn.locks.count(map))
            return nullptr;
        rules::Park &p = g_parks[map]; // kept by an earlier session: its first entry is a try
        p.kept = true;
        return &p;
    }
    void tryStarts(Clock::time_point now, rules::Park *p, bool entry) // p: null for a forced try on a map that is not parked
    {
        if (entry)
        {
            rules::parkEntryTry(*p, seconds(now));
            g_gpuFlight = -1.0; // an entry has no calm windows at 30: nothing predicted
            g_gpuPresent = 0.0;
        }
        g_strict = rules::kTryStrict;
        g_tryAt = now;
        g_tryGpu0 = gpuMs();
        g_tryUnder0 = g_tryUnder = ps2_audio::health().underruns;
        g_tryFrames = g_tryLate = g_tryWindows = 0;
        g_tryCpu = g_tryJoin = 0.0;
        g_tryPredicted = rules::share60(g_gpuFlight, g_gpuPresent);
        ++g_tries;
    }
    std::unordered_map<uint32_t, rules::LevelBAuto> g_lbMaps; // lbrule-1222: what each map has shown of level B, this session (levelBTick)
    void tryEnded(uint32_t map, Clock::time_point now, bool held)
    {
        if (g_tryAt == Clock::time_point{})
            return;
        const GpuMs gpu = gpuMs();
        const double wall = std::chrono::duration<double, std::milli>(now - g_tryAt).count();
        const bool known = gpu.known && g_tryGpu0.known && wall > 0.0;
        std::fprintf(stderr, "[field60] try: #%d map %u %s after %.2f s, %d frames at 60, %d late, %llu underrun(s); GPU share predicted %.2f, measured %.2f (picture %.2f + present %.2f), limit %.2f; -1: not measured\n", g_tries, map,
                     held ? (g_forced ? "(forced) held" : "held") : g_forced ? "(forced) failed" : "failed", wall / 1000.0, g_tryFrames, g_tryLate, static_cast<unsigned long long>(ps2_audio::health().underruns - g_tryUnder0), g_tryPredicted,
                     known ? (gpu.flight - g_tryGpu0.flight + gpu.present - g_tryGpu0.present) / wall : -1.0, known ? (gpu.flight - g_tryGpu0.flight) / wall : -1.0,
                     known ? (gpu.present - g_tryGpu0.present) / wall : -1.0, g_roomMax);
        if (const auto lb = g_lbMaps.find(map); lb != g_lbMaps.end())
            rules::levelBTried(lb->second, held, known ? rules::levelBTryGpu(gpu.flight - g_tryGpu0.flight, gpu.present - g_tryGpu0.present, gpu.flights - g_tryGpu0.flights) : -1.0);
        g_tryAt = {};
    }
    // A fall that parks the map: the time of the next try; three in a session keep it for the next one.
    // realSlow: it fell because the game was too slow at 60, gs60 = the GS thread's ms a tick then; slowTry: its last window was that slow (rules::parkSlow).
    void park(uint32_t map, Clock::time_point now, bool soon, bool realSlow = false, bool slowTry = false, double gs60 = -1.0)
    {
        if (!parkOf(map))
            g_parks[map] = rules::Park{};
        rules::Park &p = g_parks[map];
        rules::parkFall(p, seconds(now), gpuMs().known, soon);
        rules::parkSlow(p, seconds(now), realSlow, slowTry, gs60, toa_lbgpu::g_mode == 4 && toa_lbgpu::g_take.load(std::memory_order_relaxed));
        const bool keep = p.kept;
        rules::parkAtLeast(p, seconds(now), g_holdS); // a plain hold's backoff carries into the park
        if (keep)
            learn::lock(g_learn, map);
        g_calmWindows = 0;
        g_strict = 0;
        const double wait = p.readyAt - seconds(now);
        g_holdUntil = now + std::chrono::milliseconds(static_cast<int64_t>(wait * 1000.0));
        std::fprintf(stderr, "[field60] guard: map %u parked at 30, fall %d of this session, next try in %.0f s%s%s\n", map, p.fails, wait, p.slow ? " (it was under 80 % speed at 60)" : "",
                     keep ? "; kept: the next session's first entry there is a try" : "");
    }
    // A try ends for a reason that is not the map's own (a map change, a battle): neither held nor failed. A forced one is due
    // again as soon as the map is calm at 30.
    void tryDropped()
    {
        if (g_forced)
            g_holds[g_forcedMap] = g_forcedHold;
        g_strict = 0;
        g_forced = false;
        g_tryAt = {};
        g_calm30 = {};
    }
    // A forced try fell back: the next one later; it counts toward no lock and teaches nothing.
    void forcedFell(uint32_t map, Clock::time_point now, rules::Park *parked)
    {
        tryEnded(map, now, false);
        rules::Hold &h = g_holds[map];
        rules::forceFell(h, seconds(now));
        if (parked)
            parked->clean = 0.0; // a failed try ends the clean stretch: only 120 s at 60 in a row forget the map's falls
        if (parked && parked->readyAt < h.readyAt)
            parked->readyAt = h.readyAt;
        g_forced = false;
        g_strict = 0;
        g_calmWindows = 0;
        g_calm30 = {};
        g_holdS = 15.0;
        g_holdUntil = now + std::chrono::milliseconds(static_cast<int64_t>((parked ? parked->readyAt - seconds(now) : g_holdS) * 1000.0));
        std::fprintf(stderr, "[field60] guard: forced try failed (map %u), the next one in %.0f s; no fall counted, nothing learned\n", map, h.readyAt - seconds(now));
    }
    // A forced try got through its strict windows: what it measured replaces what held the map.
    void forcedHeld(uint32_t map)
    {
        rules::forceHeld(g_holds[map]);
        g_forced = false;
        if (g_tryWindows < 1 || !(g_stepCpu > 0.5))
            return;
        const double cpu = g_tryCpu / g_tryWindows, join = g_tryJoin / g_tryWindows, cpuR = learn::clampCpu(cpu / g_stepCpu);
        const double r0 = ratioFor(map);
        learn::learnHeld(g_learn, g_class, map, cpu / g_stepCpu, join, (cpu + join) / (g_stepCpu * cpuR + join));
        g_stepCpuR = cpuR;
        learnSave();
        std::fprintf(stderr, "[field60] learn: map %u holds 60 (forced try, EE need %.2f ms = CPU %.2f + IOP join %.2f): ratio %.2f -> %.2f, CPU ratio %.2f; no prediction holds it until its next fall\n", map, cpu + join, cpu,
                     join, r0, ratioFor(map), cpuR);
    }
    // Late stage (l28): a window whose EE need (CPU without the IOP join spin + IOP join wait per frame) is over the
    // 60-tick frame period is "EE"; else something else made it late (GS / VU blocking, present): "GS / present". The
    // frame-kick wait (sub_001A4430) wall time is still measured (log lines, the window lines).
    std::atomic<uint64_t> g_kickWaitUs{0};
    std::atomic<uint64_t> g_kickCpuNs{0}; // l27: EE thread CPU inside the frame-kick wait (the 30-tick idle field runs there)
    // l27 test knobs: PS2X_FIELD_60_GUARD_DIAG=1 prints one "[field60] window:" line per 60 field frames at one rate (per
    // tick: EE CPU on both clocks, IOP join spin, CPU and wall time in the frame-kick wait, IOP join wait, frame period);
    // PS2X_FIELD_60_GUARD_ALT=<5..120 s> alternates the field between 30 and 60 every that many seconds, with no guard
    // decision and no learning (both rates measured in one run of one scene).
    bool g_diag = false;
    double g_altS = 0.0;
    bool g_prevAllow = true; // what guardTick returned for the frame that just ended
    struct DiagWindow
    {
        int n = 0;
        bool at60 = false;
        uint32_t map = 0xFFFFFFFFu;
        double cpu0 = 0.0, tick0 = 0.0, spin0 = 0.0, join0 = 0.0, wallMs = 0.0, kickWallMs = 0.0;
        int late = 0;
        GpuMs gpu0{};
        uint64_t kickCpu0 = 0u;
        int64_t gsCpu0 = -1; // slowreal-1223: the GS thread
        int64_t vuCpu0 = 0; // tat302-1222: the VU thread, the waits for it, the sound
        uint64_t vuBusy0 = 0u, vuCycles0 = 0u, settle0 = 0u;
        ps2_audio::HealthSnapshot sound0{};
        double slowMs = 0.0;
    } g_dw;
    double tickCpuMs();
    double threadCpuMs();
    double joinSpinMs();
    double joinWaitMs();
    double g_soundSlowMs = 0.0; // field time so far with the sound under 0.97 of its speed
    void diagStart(bool at60, uint32_t map)
    {
        g_dw.n = 0;
        g_dw.at60 = at60;
        g_dw.map = map;
        g_dw.cpu0 = threadCpuMs();
        g_dw.tick0 = tickCpuMs();
        g_dw.spin0 = joinSpinMs();
        g_dw.join0 = joinWaitMs();
        g_dw.kickCpu0 = g_kickCpuNs.load(std::memory_order_relaxed);
        g_dw.wallMs = 0.0;
        g_dw.kickWallMs = 0.0;
        g_dw.late = 0;
        g_dw.gpu0 = gpuMs();
        g_dw.vuCpu0 = ps2x::vuload::cpu.load(std::memory_order_relaxed);
        g_dw.gsCpu0 = ps2x::gsload::cpu.load(std::memory_order_relaxed);
        g_dw.vuBusy0 = ps2x::vuload::busyNs.load(std::memory_order_relaxed);
        g_dw.vuCycles0 = ps2x::vuload::cycles.load(std::memory_order_relaxed);
        g_dw.settle0 = ps2x::vuload::settleNs.load(std::memory_order_relaxed);
        g_dw.sound0 = ps2_audio::health();
        g_dw.slowMs = 0.0;
    }
    // One game frame ended: it ran at the rate guardTick returned for it (g_prevAllow). A window restarts on a rate change,
    // a map change, a non-field frame or a frame over 100 ms (a load).
    void diagFrame(bool field, uint32_t map, double ms, double waitMs)
    {
        if (!g_diag)
            return;
        if (field && ms > 0.0 && ms < 250.0 && ps2_audio::health().speed < 0.97)
            g_soundSlowMs += ms;
        if (!field || ms <= 0.0 || ms > 100.0 || map != g_dw.map || g_prevAllow != g_dw.at60)
        {
            diagStart(g_prevAllow, map);
            return;
        }
        g_dw.wallMs += ms;
        if (ms > (g_dw.at60 ? g_limitMs : rules::kCalm30Ms))
            ++g_dw.late;
        g_dw.kickWallMs += waitMs;
        if (ps2_audio::health().speed < 0.97)
            g_dw.slowMs += ms;
        if (++g_dw.n < 60)
            return;
        const double n = static_cast<double>(g_dw.n);
        const GpuMs gpu = gpuMs();
        const double kickCpu = static_cast<double>(g_kickCpuNs.load(std::memory_order_relaxed) - g_dw.kickCpu0) / 1e6;
        std::fprintf(stderr, "[field60] window: map %u at %d, %d frames, per tick ms: EE CPU %.2f (tick clock %.2f), IOP join spin %.2f, kick-wait CPU %.2f, kick-wait wall %.2f, IOP join wait %.2f, frame %.2f, late %d, GPU picture %.2f, GPU present %.2f%s\n",
                     map, g_dw.at60 ? 60 : 30, g_dw.n, (threadCpuMs() - g_dw.cpu0) / n, (tickCpuMs() - g_dw.tick0) / n, (joinSpinMs() - g_dw.spin0) / n,
                     kickCpu / n, g_dw.kickWallMs / n, (joinWaitMs() - g_dw.join0) / n, g_dw.wallMs / n, g_dw.late,
                     gpu.known ? (gpu.flight - g_dw.gpu0.flight) / n : -1.0, gpu.known ? (gpu.present - g_dw.gpu0.present) / n : -1.0, g_scene ? ", scene" : "");
        // tat302-1222: the VU thread per tick: CPU and wall time in its jobs, VU1 cycles run (more ms for the same cycles = a slower core), the game
        // thread's waits for the VU / GIF / GS chain at a field's end; the sound: underruns, stretch starts, ms with the output under 0.97.
        const ps2_audio::HealthSnapshot sound = ps2_audio::health();
        const uint64_t vuCycles = ps2x::vuload::cycles.load(std::memory_order_relaxed);
        std::fprintf(stderr, "[field60] vu: map %u at %d, per tick: CPU %.2f ms, in jobs %.2f ms, %.0f k cycles, game thread waits for it %.2f ms; level B %s; sound: %llu underrun(s), %llu stretch start(s), slow %.0f ms, speed now %.3f; so far %llu, %llu, %.0f ms\n",
                     map, g_dw.at60 ? 60 : 30, toa::render::threadCpuMs(g_dw.vuCpu0, ps2x::vuload::cpu.load(std::memory_order_relaxed)) / n,
                     static_cast<double>(ps2x::vuload::busyNs.load(std::memory_order_relaxed) - g_dw.vuBusy0) / 1e6 / n,
                     vuCycles >= g_dw.vuCycles0 ? static_cast<double>(vuCycles - g_dw.vuCycles0) / 1e3 / n : -1.0,
                     static_cast<double>(ps2x::vuload::settleNs.load(std::memory_order_relaxed) - g_dw.settle0) / 1e6 / n,
                     toa_lbgpu::g_mode == 4 ? (toa_lbgpu::g_take.load(std::memory_order_relaxed) ? "on" : "off") : "not started",
                     static_cast<unsigned long long>(sound.underruns - g_dw.sound0.underruns), static_cast<unsigned long long>(sound.stretchStarts - g_dw.sound0.stretchStarts),
                     g_dw.slowMs, sound.speed, static_cast<unsigned long long>(sound.underruns), static_cast<unsigned long long>(sound.stretchStarts), g_soundSlowMs);
        std::fprintf(stderr, "[field60] gs: map %u at %d, GS thread %.2f ms a tick\n", map, g_dw.at60 ? 60 : 30, gsMsSince(g_dw.gsCpu0, g_dw.n));
        diagStart(g_dw.at60, map);
    }

    // tat302-1222, lbrule-1222 PS2X_LEVELB_AT60=auto: one game frame ended (it ran at 60 or 30 ticks). Level B takes runs only in the field, where the VU
    // thread is the limit and the GPU has room (rules::levelBWindow). Changed here, at a frame's end; the VU thread takes it from its next run on.
    struct LevelBField
    {
        uint32_t map = 0xFFFFFFFFu;
        uint64_t loads = 0u;
        bool at60 = false;
        int n = 0;
        GpuMs gpu0{};
        uint64_t shows0 = 0u;
        double from = 0.0;
        uint64_t second0 = 0u, vuBusy0 = 0u, vuCycles0 = 0u;
        int watch = 0; // frames left of the second after a change
        double worstMs = 0.0;
        int changes = 0;
    } g_lbf;
    bool levelBOurs() // its rule decides here (rules::levelBWindow)
    {
        static const bool ours = toa_lbgpu::autoAsked() && toa_lbgpu::markBatchesAsked(); // as startLevelB: above 60 it is always open
        return ours && toa_lbgpu::g_mode == 4;
    }
    // slowreal-1223: level B came on or went off on this map: the guard's row of slow windows starts anew, and a map parked for being too slow gets its try soon.
    void levelBChanged(uint32_t map, bool on)
    {
        rules::visitLevelB(g_visit);
        const auto it = g_parks.find(map);
        const Clock::time_point now = ps2x::hold::gameNow();
        if (!on || it == g_parks.end() || !rules::parkLevelB(it->second, seconds(now)))
            return;
        if (g_fallback && map == g_map)
            g_holdUntil = std::min(g_holdUntil, now + std::chrono::milliseconds(static_cast<int64_t>(rules::kSlowLbS * 1000.0)));
        std::fprintf(stderr, "[field60] guard: map %u was too slow at 60 without level B, now it is on: next try in %.0f s\n", map, rules::kSlowLbS);
    }
    void levelBTick(bool field, uint32_t map, bool ran60)
    {
        if (!levelBOurs())
            return;
        LevelBField &f = g_lbf;
        if (!toa_lbgpu::g_buffersMade.load(std::memory_order_acquire)) // no memory at the start (its line says so), or another renderer
            return;                                                    // g_take is false from the start on
        if (f.watch > 0)
        {
            f.worstMs = std::max(f.worstMs, g_periodMs);
            if (--f.watch == 0)
                std::fprintf(stderr, "[lbgpu] by itself: longest frame in the second after change %d: %.1f ms; its pipelines so far: %u, %.1f ms in all, longest %.1f ms\n", f.changes, f.worstMs,
                             toa_lbgpu::g_pipes.load(std::memory_order_relaxed), toa_lbgpu::g_pipesUs.load(std::memory_order_relaxed) / 1000.0,
                             toa_lbgpu::g_pipeMaxUs.load(std::memory_order_relaxed) / 1000.0);
        }
        if (!field)
        {
            f.n = 0;
            toa_lbgpu::g_take.store(false, std::memory_order_relaxed);
            return;
        }
        if (g_lbMaps.size() > 256u && g_lbMaps.find(map) == g_lbMaps.end())
            g_lbMaps.clear();
        rules::LevelBAuto &rule = g_lbMaps[map];
        const uint64_t loads = ps2x::savestate::loadCount();
        if (map != f.map || loads != f.loads)
        {
            f.map = map;
            f.loads = loads;
            f.n = 0;
            rules::levelBVisit(rule);
            if (rule.on)
            {
                ++f.changes;
                f.watch = 60;
                f.worstMs = 0.0;
                std::fprintf(stderr, "[lbgpu] by itself: level B on (map %u held it at the last visit), change %d\n", map, f.changes);
            }
        }
        const auto start = [&]
        {
            f.n = 1;
            f.at60 = ran60;
            f.from = seconds(ps2x::hold::gameNow());
            f.gpu0 = gpuMs();
            f.shows0 = toa::render::nativeGpuTiming().presentCount.load(std::memory_order_relaxed);
            f.second0 = toa::render::parkSecondShows().load(std::memory_order_relaxed);
            f.vuBusy0 = ps2x::vuload::busyNs.load(std::memory_order_relaxed);
            f.vuCycles0 = ps2x::vuload::cycles.load(std::memory_order_relaxed);
        };
        if (f.n == 0 || ran60 != f.at60 || g_periodMs > 100.0) // a window holds frames of one rate and no load
            start();
        else if (++f.n > (!rule.on && rule.entry >= 0 ? 30 : 60)) // short windows at the map's entry
        {
            const GpuMs gpu = gpuMs();
            const double frames = f.n - 1;
            const uint64_t cycles = ps2x::vuload::cycles.load(std::memory_order_relaxed);
            rules::LevelBSeen w;
            w.now = seconds(ps2x::hold::gameNow());
            w.at60 = ran60;
            w.tick = (w.now - f.from) * 1000.0 / frames;
            w.vuMs = static_cast<double>(ps2x::vuload::busyNs.load(std::memory_order_relaxed) - f.vuBusy0) / 1e6 / frames;
            w.vuMc = cycles >= f.vuCycles0 ? static_cast<double>(cycles - f.vuCycles0) / 1e6 / frames : 0.0; // a loaded state sets them back
            if (gpuWhole(f.gpu0, gpu, f.n - 1))
            {
                // At 30 the pictures' further in-betweens are left out: at 60 there is one present a picture.
                const double present = (gpu.present - f.gpu0.present) / frames;
                const double second = rules::secondShare(present, static_cast<double>(toa::render::parkSecondShows().load(std::memory_order_relaxed) - f.second0), frames);
                w.pic = std::max(0.0, (gpu.flight - f.gpu0.flight) / frames - rules::kSecondFlight * second);
                w.present = rules::onePresent(present, second, static_cast<double>(toa::render::nativeGpuTiming().presentCount.load(std::memory_order_relaxed) - f.shows0), frames);
            }
            const double need = rules::levelBNeed(rule, w), whole = rules::levelBGpu(rule, w), cost = rules::levelBCost(rule, w), slack = rules::levelBSlack(rule, w);
            if (rules::levelBWindow(rule, w))
            {
                levelBChanged(map, rule.on);
                ++f.changes;
                f.watch = 60;
                f.worstMs = 0.0;
                std::fprintf(stderr, "[lbgpu] by itself: level B %s (map %u at %d: VU thread needs %.2f ms a tick, on from %.0f, off under %.0f; GPU %.2f ms a picture with it, its part %.2f, on up to %.1f, "
                                     "off from %.1f), change %d\n",
                             rule.on ? "on" : "off", map, ran60 ? 60 : 30, need, rules::kLbNeedOn, rules::kLbNeedOff, whole, cost, rules::kLbGpuOn + slack, rules::kLbGpuOff + slack, f.changes);
            }
            // Never silent: off although the VU thread needs it, each reason once a visit.
            else if (const rules::LbOff why = rules::levelBOff(rule, w); why != rules::LbOff::None && why != rules::LbOff::Waiting && !(rule.said & 1u << static_cast<unsigned>(why)))
            {
                rule.said |= 1u << static_cast<unsigned>(why);
                if (why == rules::LbOff::NoGpuTime)
                    std::fprintf(stderr, "[lbgpu] by itself: no GPU time measured for a window (map %u): level B stays off until there is one\n", map);
                else
                    std::fprintf(stderr, "[lbgpu] by itself: level B stays off (map %u at %d: VU thread needs %.2f ms a tick, on from %.0f; GPU %.2f ms a picture with it, on up to %.1f%s)\n", map, ran60 ? 60 : 30,
                                 need, rules::kLbNeedOn, whole, rules::kLbGpuOn + slack, why == rules::LbOff::Offs ? ", gone off too often on this visit" : "");
            }
            start();
        }
        // PS2X_LEVELB_AUTO_ALT=<seconds> (test): on and off in turn every that many seconds, whatever the GPU time says.
        static const double alt = [] { const char *v = std::getenv("PS2X_LEVELB_AUTO_ALT"); return v ? std::atof(v) : 0.0; }();
        const bool take = alt > 0.0 ? std::fmod(seconds(ps2x::hold::gameNow()), 2.0 * alt) < alt : rule.on;
        if (alt > 0.0 && take != toa_lbgpu::g_take.load(std::memory_order_relaxed))
        {
            ++f.changes;
            f.watch = 60;
            f.worstMs = 0.0;
            std::fprintf(stderr, "[lbgpu] by itself: level B %s (test, PS2X_LEVELB_AUTO_ALT), change %d\n", take ? "on" : "off", f.changes);
        }
        toa_lbgpu::g_take.store(take, std::memory_order_relaxed);
    }
    bool g_guardRoom = true;            // tat302-1222: PS2X_FIELD_60_GUARD_ROOM (rules::audioRoom), =0: as before
    uint64_t g_winSettle0 = 0u, g_winVuBusy0 = 0u;
    int64_t g_winGs0 = -1; // slowreal-1223
    double g_waitSumMs = 0.0;
    uint64_t g_falls = 0u;
    std::mutex g_seenLock;
    std::unordered_set<uint32_t> g_seen;
    bool g_guardAudio = true;
    bool g_audArmed = false;            // a window's audio is judged only after one whole window at 60 (not across a load)
    ps2_audio::HealthSnapshot g_aud0{}; // the audio totals at the current window's start
    int g_audUnder = 0;                 // f60-flower: underruns in the last judged window
    constexpr uint64_t kSteerMax = 2400u; // 50 ms of pitched-down frames in a window
    constexpr double kAudioSpeedMin = 0.97;
    uint64_t g_audioFalls = 0u;

    const char *entryName()
    {
        return g_entryKind == rules::Entry::Known ? "known good" : g_entryKind == rules::Entry::Resume ? "same visit" : "first visit";
    }
    // entry60: an entry that is ready to step up waits for the sound queue to refill (field60_rules.h). Fills the log text once it is over.
    Clock::time_point g_soundSince{};
    char g_soundText[112] = "";
    bool soundWaits(Clock::time_point now)
    {
        const ps2_audio::QueueLevel q = ps2_audio::queueLevel();
        if (g_soundSince == Clock::time_point{})
            g_soundSince = now;
        const double waited = std::chrono::duration<double>(now - g_soundSince).count();
        if (g_entryFast && g_guardAudio && rules::queueWaits(q.queuedMs, q.targetMs, waited))
            return true;
        std::snprintf(g_soundText, sizeof g_soundText, "; sound queue %.0f of %.0f ms, waited %.2f s for it, %llu underrun(s) so far", q.queuedMs, q.targetMs, waited,
                      static_cast<unsigned long long>(ps2_audio::health().underruns));
        return false;
    }
    // Every fall-back: the map's good cost is gone; one soon after a fast entry makes the next entry there a first visit.
    void entryFell(uint32_t map, Clock::time_point now)
    {
        g_cleanRun = 0;
        g_cleanNeed = 0.0;
        const bool cleared = learn::clearNeed(g_learn, map);
        if (const auto it = g_holds.find(map); it != g_holds.end())
            it->second.proven = false;
        if (g_fastAt != Clock::time_point{} && std::chrono::duration<double>(now - g_fastAt).count() < rules::kFastFallS)
        {
            g_barMap = map;
            std::fprintf(stderr, "[field60] guard: fast entry fell back after %.1f s (map %u): the next entry there is a first visit\n",
                         std::chrono::duration<double>(now - g_fastAt).count(), map);
        }
        g_fastAt = {};
        if (cleared)
            learnSave();
    }

    // Why the last window's sound broke ("" = fine), and the window's totals start over.
    std::string audioVerdict()
    {
        const ps2_audio::HealthSnapshot h = ps2_audio::health();
        const ps2_audio::HealthSnapshot a = g_aud0;
        g_aud0 = h;
        const bool armed = g_audArmed;
        g_audArmed = true;
        g_audUnder = 0;
        if (!g_guardAudio || !armed)
            return {};
        char why[160];
        g_audUnder = static_cast<int>(std::min<uint64_t>(h.underruns - a.underruns, 1000u));
        if (h.underruns > a.underruns)
            std::snprintf(why, sizeof why, "%llu underrun(s)", static_cast<unsigned long long>(h.underruns - a.underruns));
        else if (h.stretchStarts > a.stretchStarts)
            std::snprintf(why, sizeof why, "time-stretch on, speed %.3f", h.speed);
        else if (h.steeredFrames - a.steeredFrames > kSteerMax)
            std::snprintf(why, sizeof why, "%.0f ms pitched down", static_cast<double>(h.steeredFrames - a.steeredFrames) / 48.0);
        else if (h.speed < kAudioSpeedMin)
            std::snprintf(why, sizeof why, "speed %.3f", h.speed);
        else
            return {};
        return why;
    }

    // One game frame ended (Game_Frame's timing call). Returns whether the field may run at 60 now.
    bool guardDecide(bool field, uint32_t map);
    bool guardTick(bool field, uint32_t map, bool hold)
    {
        // f60-talk-1219 (issue 20, field60_talk.h): read every frame, so the held / skip branches below keep the baseline
        static rules::SceneEdge sceneEdge;
        const bool sceneChanged = rules::sceneEdge(sceneEdge, field, g_scene);
        if (field && hold)
        {
            // GitHub #23 (rules::hold30): a scripted scene that needs 30 runs at 30 with no guard window, try or
            // lesson; the guard's next field frame after it counts as a new visit (the gap re-arms the warm-up).
            tryDropped(); // a try that ran into the scene: no result
            g_sumMs = 0.0; // f60-flower: the open window starts again after the scene (its GPU / CPU start would span it)
            g_waitSumMs = 0.0;
            g_count = 0;
            g_late = 0;
            g_prevAllow = false;
            g_leftAt60 = false;
            return false;
        }
        // A cutscene skip runs the field at 30 (half the game's work per second of scene); the guard neither counts nor learns
        // meanwhile: afterwards it goes on where it was, with a new window (a try that runs is dropped, as for a battle).
        // After the hold30 branch, so a held scene stays as hold30 leaves it. TOA_CUTSCENE_SKIP_FIELD30=0 (tests): as before.
        static const bool hold30 = []
        {
            const char *v = std::getenv("TOA_CUTSCENE_SKIP_FIELD30");
            return !(v && *v == '0');
        }();
        if (hold30 && ps2x::ff::skipping())
        {
            // g_last stays: the skip's time is a gap as after hold30. The warm-up and the period skip are armed here as well,
            // so a skip under 1 s gets them too (counted from its last frame).
            g_periodSkip = 60;
            g_warmUntil = ps2x::hold::gameNow() + std::chrono::milliseconds(static_cast<int64_t>(rules::kWarmUpS * 1000.0));
            g_visit = rules::Visit{};
            g_calm30Under = ps2_audio::health().underruns; // the skip's (muted) underruns are not the next calm window's
            g_sumMs = 0.0;
            g_waitSumMs = 0.0;
            g_count = 0;
            g_late = 0;
            g_consec = 0;
            g_cleanRun = 0;
            g_cleanNeed = 0.0;
            g_holdWorkMs = 0.0;
            g_holdN = 0;
            g_calm = 0;
            g_workAt = -1.0;
            g_soundSince = {};
            if (g_tryAt != Clock::time_point{})
                tryDropped();
            g_calmWindows = 0;
            g_calm30 = {};
            g_holdLate = 0;
            g_holdWallMs = 0.0;
            g_audArmed = false;
            if (g_stepSettle > 0 || !g_fallback)
            {
                g_stepSettle = kStepSettle; // at 60 again after the run: as after a step up
                g_settleConsec = 0;
                g_lateHist = 0u;
            }
            if (g_entry)
                g_entrySettle = kEntrySettle;
            g_prevAllow = false;
            return false;
        }
        if (rules::sceneSettles(sceneEdge, sceneChanged, field && map == g_map && ps2x::savestate::loadCount() == g_guardLoads && !g_fallback && g_prevAllow))
        {
            // f60-talk-1219: a dialogue / scene starts or ends at 60: settle as after a step up (only a stall falls) and start
            // the open window again, as the skip branch above does. The field stays at 60, so what runs across the edge stays
            // The slow-frame run (a stall over the edge is a stall: the settle's run goes on from the
            // open window's run, which starts again with each window as before; at a window's or a settle's last frame it is 0),
            // a forced try's late frames (on through the settle, as after a step up; its double frames start with the next
            // window, as after a step up), and the late-window history (a slow dialogue is judged by the windows after the
            // settle). Not on a map change or a state load frame: the entry takes that frame, the gap stays.
            if (g_stepSettle <= 0)
                g_settleConsec = g_count > 0 ? g_consec : 0;
            g_sumMs = 0.0;
            g_waitSumMs = 0.0;
            g_count = 0;
            if (!g_forced)
            {
                g_late = 0;
                g_hitches = 0;
            }
            g_stepSettle = kStepSettle;
            std::fprintf(stderr, "[field60] guard: talk/scene %s at 60 (map %u): settle %d frames, open window restarted\n", g_scene ? "starts" : "ends", map, kStepSettle);
        }
        g_prevAllow = guardDecide(field, map);
        if (field)
            g_leftAt60 = g_prevAllow;
        return g_prevAllow;
    }
    bool guardDecide(bool field, uint32_t map)
    {
        // The settings panel's pause (overlay-1212) does not count: a clock that stands while the game is held, so a
        // hold is neither a gap ("state load" over 1 s) nor time that runs the holds and retries out.
        const Clock::time_point now = ps2x::hold::gameNow();
        const bool had = g_last != Clock::time_point{};
        const double ms = had ? std::chrono::duration<double, std::milli>(now - g_last).count() : 0.0;
        const double waitMs = static_cast<double>(g_kickWaitUs.exchange(0u, std::memory_order_relaxed)) / 1000.0;
        g_last = now;
        g_periodMs = ms;
        if (const uint32_t loads = ps2x::savestate::loadCount(); loads != g_guardLoads)
        {
            // a state load: the next FIELD frame is a new map entry, also on the same map and also when the load lands in a
            // battle or a menu first (kept until a field frame): the map change below starts the visit's counts, warm-up and
            // open window again, and a load is never the same visit
            g_guardLoads = loads;
            g_map = 0xFFFFFFFFu;
            g_entryMap = 0xFFFFFFFFu;
            g_leftAt60 = false;
        }
        if (!field)
            rules::visitLeft(g_visit);
        if (!field && g_strict > 0)
            g_tryUnder = ps2_audio::health().underruns; // outside field play: its underruns are not the try's
        if (ms > 250.0 || (g_guard && field && map != g_map))
            g_periodSkip = 60; // a state load or a map change: its hitch is not a field frame
        if (ms > 1000.0 || (g_guard && field && map != g_map))
        {
            // l29 warm-up, l30: armed by a state load (> 1 s) or a map entry only, not by a rate switch's hitch
            g_warmUntil = now + std::chrono::milliseconds(static_cast<int64_t>(rules::kWarmUpS * 1000.0));
            g_visit = rules::Visit{};
        }
        diagFrame(field, map, ms, waitMs);
        if (!g_guard)
            return true;
        if (g_altS > 0.0)
        {
            static Clock::time_point altStart{};
            if (!field)
                return true;
            if (altStart == Clock::time_point{})
                altStart = now;
            return static_cast<int64_t>(std::chrono::duration<double>(now - altStart).count() / g_altS) % 2 == 1; // 30 first
        }
        if (field && map != g_map)
        {
            g_map = map;
            g_mapFalls = 0;
            tryDropped(); // left in the middle of a try: no result
            g_fallback = false;
            g_holdWorkMs = 0.0;
            g_holdN = 0;
            g_retryNoted = false;
            g_holdS = kHoldFirst;
            g_sumMs = 0.0;
            g_waitSumMs = 0.0;
            g_count = 0;
            g_late = 0;
            g_audArmed = false;
            g_stepPred = 0.0;
            if (const rules::Park *p = parkOf(map); p && p->fails == 0)
                std::fprintf(stderr, "[field60] guard: map %u was kept at 30 in session %u, now %u: this entry is a try\n", map, g_learn.locks[map], g_learn.session);
        }
        const bool enter = field && had && (!g_guardWasField || map != g_entryMap);
        g_guardWasField = field;
        const bool sameVisit = map == g_entryMap && g_leftAt60 && !g_fallback && !g_forced;
        rules::Park *const parked = field ? parkOf(map) : nullptr;
        if (enter && parked)
            rules::parkEntered(*parked);
        if (enter && parked && rules::parkWaits(*parked) && !sameVisit)
        {
            // relock-1217: the map fell back in this session: at 30 until its next try (parkedWindow below), no entry window
            const double left = parked->readyAt - seconds(now);
            std::fprintf(stderr, "[field60] guard: map %u parked at 30 (fall %d of this session), next try in %.0f s\n", map, parked->fails, left < 0.0 ? 0.0 : left);
            g_entryMap = map;
            g_entry = false;
            g_entrySettle = kEntrySettle;
            g_fallback = true;
            g_holdUntil = now + std::chrono::milliseconds(left > 0.0 ? static_cast<int64_t>(left * 1000.0) : 0);
            g_holdWorkMs = 0.0;
            g_holdN = 0;
            g_calmWindows = 0;
            g_retryNoted = false;
            tryDropped();
            g_fastAt = {};
            g_cleanRun = 0;
            g_cleanNeed = 0.0;
        }
        else if (enter)
        {
            const double need = learn::needFor(g_learn, map);
            g_entryKind = g_entryFast ? rules::pickEntry(g_barMap == static_cast<int64_t>(map), sameVisit, need, kRetryWorkMax) : rules::Entry::First;
            if (g_barMap == static_cast<int64_t>(map))
                g_barMap = -1;
            if (g_entryKind != rules::Entry::Resume)
                tryDropped();
            g_calm30 = {};
            g_calm = 0;
            g_workAt = -1.0;
            g_entryWindow = g_entryFast ? rules::kFirstWindow : rules::kFullWindow;
            g_enterAt = now;
            g_vuWaitFrom = {};
            g_soundSince = {};
            g_soundText[0] = '\0';
            g_fastAt = {};
            g_cleanRun = 0;
            g_cleanNeed = 0.0;
            g_entryMap = map;
            g_entry = true;
            g_entrySettle = kEntrySettle;
            g_fallback = true;
            g_holdUntil = now;
            g_holdWorkMs = 0.0;
            g_holdN = 0;
            g_retryNoted = false;
        }
        const bool waits = g_fallback && !g_entry && parked && rules::parkWaits(*parked); // at 30 until a try
        // the underrun count before this frame: a calm window's baseline includes its first frame's underruns (an 80 ms
        // first frame with an underrun is not calm; stale after early returns = more underruns counted, never fewer)
        const uint64_t underNow = ps2_audio::health().underruns, underBefore = g_calm30Under;
        g_calm30Under = underNow;
        if (g_fallback)
        {
            // The forced try's calm windows, next to the windows of the prediction: 60 field frames at 30 each.
            if (!field || !had || ms > 1000.0 || g_entrySettle > 0) // f60-flower: a scene no longer stops the forced try's calm windows
                g_calm30 = {};
            else
            {
                if (g_calm30.n == 0)
                    g_calm30.late = 0, g_calm30.under0 = underBefore;
                g_calm30.late += ms > rules::kCalm30Ms ? 1 : 0;
                if (++g_calm30.n >= rules::kFullWindow)
                {
                    g_calm30.windows = rules::forceCalm(g_calm30.late, g_guardAudio && underNow > g_calm30.under0) ? g_calm30.windows + 1 : 0;
                    g_calm30.n = 0;
                }
            }
        }
        if (g_fallback && parked && rules::sceneStopsTry(g_scene, waits, *parked)) // f60-flower: never now (kSceneStopsTry)
        {
            g_holdN = 0; // an event, a dialogue or the map's intro: no try, its windows do not count
            g_holdWorkMs = 0.0;
            g_calmWindows = 0;
            return false;
        }
        if (g_fallback && g_entry && g_entryFast && field && had && g_entrySettle > 0)
        {
            const bool fast = g_entryKind != rules::Entry::First;
            const double work = eeWorkMs(), limit = fast ? kRetryWorkMax : kProbeMax;
            const bool direct = enter && g_entryKind == rules::Entry::Resume && ms <= rules::kCalmMs; // no load hitch: at once
            g_calm = ms > 1000.0 || g_workAt < 0.0 ? 0 : rules::calmTicks(g_calm, ms, work - g_workAt, limit);
            g_workAt = work;
            if (fast && (direct || g_calm >= rules::kCalmFast))
            {
                if (soundWaits(now))
                    return false;
                if (g_entryKind == rules::Entry::Known)
                    g_stepPred = g_stepCpu = 0.0; // no 30-tick window: this run teaches no ratio
                g_holdWorkMs = 0.0;
                g_holdN = 0;
                g_entry = false;
                g_entrySettle = 0;
                g_fallback = false;
                g_sumMs = 0.0;
                g_waitSumMs = 0.0;
                g_count = 0;
                g_late = 0;
                g_audArmed = false;
                g_stepSettle = kStepSettle;
                g_settleConsec = 0;
                g_lateHist = 0u;
                g_fastAt = now;
                g_retryAt = now; // f60-flower: a fall soon after this step up backs off too
                if (parked && !parked->held && g_entryKind != rules::Entry::Resume)
                    tryStarts(now, parked, true);
                std::fprintf(stderr, "[field60] guard: fast entry at 60 (map %u, %s, EE need at 60 %.2f ms, under %.1f), %.2f s after the entry%s\n", map,
                             entryName(), learn::needFor(g_learn, map), limit, std::chrono::duration<double>(now - g_enterAt).count(), g_soundText);
                return true;
            }
            if (!fast && g_calm >= rules::kCalmFirst)
                g_entrySettle = 1; // the load's own frames are over: this frame ends the settle
        }
        if (g_fallback)
        {
            if (!field || !had || ms > 1000.0) // a load or a non-field frame: the window starts again
            {
                g_holdN = 0;
                g_calmWindows = 0;
                g_holdWorkMs = 0.0;
                g_holdSpinMs = 0.0;
                g_holdJoinMs = 0.0;
                if (ms > 1000.0)
                    g_entrySettle = kEntrySettle;
            }
            else if (g_entrySettle > 0) // l27: a load's / map entry's own frames are not the map's cost
            {
                --g_entrySettle;
                g_holdN = 0;
                g_holdWorkMs = 0.0;
                g_holdSpinMs = 0.0;
                g_holdJoinMs = 0.0;
            }
            else if (g_holdN++ == 0)
            {
                g_holdLate = ms > rules::kCalm30Ms ? 1 : 0; // the window's first frame counts too (its late frame and underrun)
                g_holdWallMs = 0.0;
                g_holdGpu0 = gpuMs();
                g_holdSecond0 = toa::render::parkSecondShows().load(std::memory_order_relaxed);
                g_holdVu0 = ps2x::vuload::busyNs.load(std::memory_order_relaxed);
                g_holdGs0 = ps2x::gsload::cpu.load(std::memory_order_relaxed);
                if (waits)
                {
                    g_aud0 = ps2_audio::health(), g_audArmed = true; // audioVerdict at the window's end: its sound
                    g_aud0.underruns = underBefore;
                }
                g_holdCpu0 = eeWorkMs(); // this frame starts the window: CPU without the IOP join spin over the next ticks
                g_holdSpin0 = joinSpinMs();
                g_holdJoin0 = joinWaitMs();
            }
            else
            {
                g_holdLate += ms > rules::kCalm30Ms ? 1 : 0;
                g_holdWallMs += ms;
                g_holdWorkMs = eeWorkMs() - g_holdCpu0;
                g_holdSpinMs = joinSpinMs() - g_holdSpin0;
                g_holdJoinMs = joinWaitMs() - g_holdJoin0;
            }
            const int window = g_entry ? g_entryWindow : rules::kFullWindow;
            const auto held = g_holds.find(map);
            const bool proven = held != g_holds.end() && held->second.proven; // a forced try held here: no prediction holds the map
            const bool hadHold = held != g_holds.end();
            bool force = false;
            // slowreal-1223: the other threads' ms a tick at 30. Their work belongs to a game tick, so it is the same at 60 (the GS thread's reading has the in-betweens in it).
            const double vuMs30 = g_holdN >= window ? static_cast<double>(ps2x::vuload::busyNs.load(std::memory_order_relaxed) - g_holdVu0) / 1e6 / std::max(1, g_holdN - 1) : 0.0;
            const double gsMs30 = g_holdN >= window ? gsMsSince(g_holdGs0, g_holdN - 1) : -1.0;
            const bool levelB30 = toa_lbgpu::g_mode == 4 && toa_lbgpu::g_take.load(std::memory_order_relaxed);
            if (parked && parked->slow && parked->gs30 < 0.0 && g_holdN >= window)
                parked->gs30 = gsMs30;
            if (waits && g_holdN >= window)
            {
                const GpuMs gpu = gpuMs();
                g_gpuFlight = gpu.known && g_holdGpu0.known ? (gpu.flight - g_holdGpu0.flight) / g_holdWallMs : -1.0;
                g_gpuPresent = gpu.known && g_holdGpu0.known ? (gpu.present - g_holdGpu0.present) / g_holdWallMs : 0.0;
                if (const double second = rules::secondShare(g_gpuPresent, static_cast<double>(toa::render::parkSecondShows().load(std::memory_order_relaxed) - g_holdSecond0),
                                                             g_holdN);
                    second > 0.0 && g_gpuFlight >= 0.0)
                {
                    g_gpuFlight = std::max(0.0, g_gpuFlight - rules::kSecondFlight * second);
                    g_gpuPresent -= second;
                }
                const bool calm = rules::calm30(g_holdLate, !audioVerdict().empty());
                g_audArmed = false;
                const double vuMs = vuMs30;
                const bool levelB = levelB30;
                const bool room = proven || ((rules::room(g_gpuFlight, g_gpuPresent, g_roomMax) || rules::roomLevelB(levelB, g_lbMaps[map])) && rules::roomVu(vuMs, levelB) && rules::roomGs(*parked, gsMs30));
                if (now >= g_holdUntil && calm && !room)
                {
                    rules::Hold &h = g_holds[map]; // only the GPU's predicted share holds it
                    rules::holdStarts(h, seconds(now));
                    force = rules::forceReady(h, seconds(now), g_calm30.n > 0 && !rules::forceCalm(g_calm30.late, g_guardAudio && ps2_audio::health().underruns > g_calm30.under0) ? 0 : g_calm30.windows); // the open window calm so far too
                }
                g_calmWindows = calm && room ? g_calmWindows + 1 : 0;
                if (now >= g_holdUntil && g_calmWindows == 0 && !g_retryNoted)
                {
                    g_retryNoted = true;
                    std::fprintf(stderr, "[field60] guard: try waits (map %u, %d of 60 frames over %.0f ms at 30, GPU share %.2f + present %.2f%s; VU thread %.2f ms a tick, level B %s; GS thread %.2f, at 60 %.2f)\n", map, g_holdLate,
                                 rules::kCalm30Ms, g_gpuFlight, g_gpuPresent, room ? "" : ": no room for 60", vuMs, levelB ? "on" : "off", gsMs30, rules::gsAt60(*parked, gsMs30));
                }
                if (!force && (now < g_holdUntil || g_calmWindows < rules::kQuickCalm)) // f60-flower: one calm window (was kTryCalm)
                {
                    g_holdN = 0; // the next window
                    g_holdWorkMs = 0.0;
                    return false;
                }
            }
            if (now < g_holdUntil || g_holdN < window) // no full window at 30 yet: no prediction, no step up
                return false;
            const double holdCpu = g_holdN >= window ? g_holdWorkMs / (g_holdN - 1) : 0.0;
            const double holdSpin = g_holdN >= window ? g_holdSpinMs / (g_holdN - 1) : 0.0;
            bool joinKnown = false;
            double holdJoin = learn::joinFor(g_learn, map, joinKnown); // measured at 60 on this map, else the default
            // l29: no map measured yet (the default is 0): half the 30-tick join wait per tick (PC: 3.6 at 30, 1.4-1.7 at 60)
            const bool joinEst = !joinKnown && !(g_learn.joinDef > 0.0) && g_holdN >= window;
            if (joinEst)
                holdJoin = 0.5 * g_holdJoinMs / (g_holdN - 1);
            bool cpuKnown = false;
            const double cpuR = learn::cpuFor(g_learn, map, cpuKnown);  // l27: CPU at 60 / CPU at 30, measured on this map or the default
            const double holdBase = holdCpu * cpuR + holdJoin; // the 60-tick frame's EE need: its CPU and its IOP join wait
            const double holdWork = holdBase * ratioFor(map);  // the predicted 60-tick EE work on this machine
            const auto own = g_learn.maps.find(map);
            // l29: a map counts as known (the 15.5 limit) once its CPU ratio is measured; a fall-back ratio alone (no good
            // 60 window yet, e.g. a warm-up fall-back) leaves it a probe (17.0) - PC l28: CPU 14.86 x the default 1.00
            // + join 1.65 = 16.5 waited for good while the real 60-tick need was ~14.
            const bool ranAt60 = cpuKnown;
            (void)own;
            const double limit = ranAt60 ? kRetryWorkMax : kProbeMax;
            char cpuText[64];
            std::snprintf(cpuText, sizeof cpuText, "CPU %.2f x %.2f %s", holdCpu, cpuR, cpuKnown ? "measured" : "default");
            // slowreal-1223: the VU thread's jobs must fit into a tick at 60 as well, where level B does not take them. Where level B can come on by itself (it needs its buffers and
            // the GPU's times), the map first waits at 30 for its rule, in short windows, so that it goes on as soon as there is an answer.
            const bool vuHeld = !waits && !rules::roomVu(vuMs30, levelB30); // a parked map's try has asked already (room)
            bool deciding = false;
            if (vuHeld && levelBOurs() && toa_lbgpu::g_buffersMade.load(std::memory_order_acquire) && gpuMs().known)
                if (const auto lb = g_lbMaps.find(map); lb == g_lbMaps.end() || rules::levelBDeciding(lb->second))
                    deciding = g_vuWaitFrom == Clock::time_point{} || now - g_vuWaitFrom < std::chrono::duration<double>(rules::kVuDecideS);
            if (deciding && holdWork <= limit && !proven && !force)
            {
                if (g_vuWaitFrom == Clock::time_point{})
                {
                    g_vuWaitFrom = now;
                    std::fprintf(stderr, "[field60] guard: waits at 30 for level B (map %u): the VU thread needs %.2f ms a tick, 60 has room for %.0f without it; GS thread %.2f\n", map, vuMs30, rules::kVuRoomMs, gsMs30);
                }
                g_holdWorkMs = 0.0;
                g_holdN = 0;
                return false;
            }
            const bool over = holdWork > limit || vuHeld;
            if (over && !proven && window < rules::kFullWindow)
            {
                g_entryWindow = rules::kFullWindow; // entry60: over the limit in the short window: measure on to the full one
                return false;
            }
            if (over && !proven && !force)
            {
                rules::Hold &h = g_holds[map];
                rules::holdStarts(h, seconds(now));
                force = rules::forceReady(h, seconds(now), g_calm30.n > 0 && !rules::forceCalm(g_calm30.late, g_guardAudio && ps2_audio::health().underruns > g_calm30.under0) ? 0 : g_calm30.windows); // the open window calm so far too
                force = force || rules::forceLate(h, seconds(now), vuHeld && holdWork <= limit);
                if (g_diag && !force) // relock60-1218b: what a prediction-held map's forced try waits for
                    std::fprintf(stderr, "[field60] hold: map %u, forced try due at %.0f s (now %.0f), calm 30-tick windows %d of %d\n", map, h.readyAt, seconds(now),
                                 g_calm30.windows, rules::kTryCalm);
            }
            const auto otherThreads = [&](const char *what)
            {
                std::fprintf(stderr, "[field60] guard: %s (map %u): the other threads at 30: GS %.2f ms a tick, VU %.2f (level B %s%s)%s\n", what, map, gsMs30, vuMs30, levelB30 ? "on" : "off",
                             deciding ? ", may come on" : "", vuHeld ? ": the VU thread's work does not fit into a tick at 60" : "");
            };
            if (over && !proven && !force)
            {
                if (!g_retryNoted)
                    otherThreads("held at 30");
                if (holdWork <= limit)
                    ; // the line above says why
                else if (!g_retryNoted && g_entry)
                {
                    ++g_entryHeld;
                    std::fprintf(stderr, "[field60] guard: entry held at 30 (map %u, EE work at 30 %.2f ms per tick, over %.1f (%s); (%s + IOP join %.2f %s) x ratio %.2f (%s), IOP join spin %.2f left out), entry hold #%llu\n", map,
                                 holdWork, limit, ranAt60 ? "known map" : "probe", cpuText, holdJoin, joinKnown ? "measured" : joinEst ? "estimate" : "default", ratioFor(map), learn::className(g_class), holdSpin, static_cast<unsigned long long>(g_entryHeld));
                }
                else if (!g_retryNoted)
                    std::fprintf(stderr, "[field60] guard: retry waits (map %u, EE work at 30 %.2f ms per tick, over %.1f (%s); (%s + IOP join %.2f %s) x ratio %.2f (%s), IOP join spin %.2f left out)\n", map, holdWork,
                                 limit, ranAt60 ? "known map" : "probe", cpuText, holdJoin, joinKnown ? "measured" : joinEst ? "estimate" : "default", ratioFor(map), learn::className(g_class), holdSpin);
                g_retryNoted = true;
                g_holdWorkMs = 0.0;
                g_holdN = 0;
                g_holdUntil = now + std::chrono::seconds(5);
                return false;
            }
            if (g_entry && soundWaits(now))
                return false; // the 30-tick window runs on meanwhile
            otherThreads("step up");
            g_holdWorkMs = 0.0;
            g_holdN = 0;
            g_retryNoted = false;
            g_fallback = false;
            g_sumMs = 0.0;
            g_waitSumMs = 0.0;
            g_count = 0;
            g_audArmed = false;
            g_stepPred = holdBase;
            g_stepCpu = holdCpu;
            g_stepCpuR = cpuR;
            g_stepSettle = kStepSettle;
            g_settleConsec = 0;
            g_lateHist = 0u;
            g_strict = 0;
            if (!waits)
                g_gpuFlight = -1.0, g_gpuPresent = 0.0; // measured in a parked map's windows only
            if (force || (parked && !(g_entry && parked->held)))
                tryStarts(now, parked, g_entry && !force);
            if (force && parked && g_entry)
                rules::parkEntryTry(*parked, seconds(now)); // a forced first try on a kept map is its entry try: a failure waits
            g_forced = force;
            if (force)
                g_forcedMap = map, g_forcedHold = g_holds[map];
            g_calmWindows = 0;
            rules::Hold *const hold = hadHold || force ? &g_holds[map] : nullptr;
            const double heldS = hold && hold->since >= 0.0 ? seconds(now) - hold->since : 0.0;
            if (hold)
                rules::holdEnds(*hold);
            g_calm30 = {};
            if (force)
            {
                g_entry = false;
                g_retryAt = now;
                std::fprintf(stderr, "[field60] guard: forced try at 60 (map %u, held at 30 by the prediction for %.0f s: EE work %.2f ms per tick, limit %.1f, (%s + IOP join %.2f %s) x ratio %.2f (%s); GPU share at 60 %.2f, limit %.2f; -1: not measured)\n",
                             map, heldS, holdWork, limit, cpuText, holdJoin, joinKnown ? "measured" : joinEst ? "estimate" : "default", ratioFor(map), learn::className(g_class),
                             rules::share60(g_gpuFlight, g_gpuPresent), g_roomMax);
                return true;
            }
            if (g_entry)
            {
                g_entry = false;
                g_retryAt = now; // f60-flower: a fall soon after this step up backs off too
                std::fprintf(stderr, "[field60] guard: entry steps up to 60 (map %u, EE work at 30 %.2f ms per tick, under %.1f (%s); (%s + IOP join %.2f %s) x ratio %.2f (%s), IOP join spin %.2f left out), %s, %.2f s after the entry%s\n", map, holdWork,
                             limit, ranAt60 ? "known map" : "probe", cpuText, holdJoin, joinKnown ? "measured" : joinEst ? "estimate" : "default", ratioFor(map), learn::className(g_class), holdSpin, entryName(),
                             std::chrono::duration<double>(now - g_enterAt).count(), g_soundText);
                return true;
            }
            g_retryAt = now;
            if (parked)
                std::fprintf(stderr, "[field60] guard: try 60 again (map %u, after fall %d of this session, GPU share at 30 %.2f + present %.2f, at 60 %.2f; -1: not measured)\n", map,
                             parked->fails, g_gpuFlight, g_gpuPresent, rules::share60(g_gpuFlight, g_gpuPresent));
            else
                std::fprintf(stderr, "[field60] guard: retry 60 after a %.0f s hold (map %u, EE work at 30 %.2f ms per tick, under %.1f (%s); (%s + IOP join %.2f %s) x ratio %.2f (%s), IOP join spin %.2f left out)\n", g_holdS, map,
                             holdWork, limit, ranAt60 ? "known map" : "probe", cpuText, holdJoin, joinKnown ? "measured" : joinEst ? "estimate" : "default", ratioFor(map), learn::className(g_class), holdSpin);
            return true;
        }
        if (!field || !had)
        {
            g_sumMs = 0.0;
            g_waitSumMs = 0.0;
            g_count = 0;
            g_late = 0;
            g_audArmed = false;
            g_visit.slowRun = 0;
            return !field; // the very first field frame waits for its entry window too (no 60-tick frame in a load)
        }
        if (g_stepSettle > 0)
        {
            // l27: the frames right after a step up (the switch itself, caches, the pipelines filling): only a real stall
            // falls back, and it teaches nothing and does not count toward the map's lock.
            --g_stepSettle;
            g_settleConsec = ms > 2.0 * g_limitMs ? g_settleConsec + 1 : 0;
            // A forced try's late frames count from the step up on, into its first window: it costs less than a second.
            g_late = g_forced ? g_late + (ms > g_limitMs ? 1 : 0) : 0;
            const bool settleLate = g_forced && rules::tryEnds(g_late, 0, g_guardAudio && ps2_audio::health().underruns > g_tryUnder);
            if (g_settleConsec >= kConsecLate || settleLate)
            {
                g_stepSettle = 0;
                g_late = 0;
                g_stepPred = 0.0;
                g_fallback = true;
                g_holdWorkMs = 0.0;
                g_holdN = 0;
                g_holdS = rules::quickNext(g_holdS, true); // f60-flower: right after a step up = soon, so a settle loop backs off
                g_holdUntil = now + std::chrono::milliseconds(static_cast<int64_t>(g_holdS * 1000.0));
                ++g_falls;
                std::fprintf(stderr, "[field60] guard: fall back to 30 (settle: %d frames in a row over %.1f ms right after the step up; teaches nothing), hold %d s, fall-back #%llu\n",
                             kConsecLate, 2.0 * g_limitMs, static_cast<int>(g_holdS), static_cast<unsigned long long>(g_falls));
                entryFell(map, now);
                if (g_forced)
                    forcedFell(map, now, parked);
                else if (parked)
                {
                    tryEnded(map, now, false);
                    park(map, now, true);
                    learnSave();
                }
                return false;
            }
            g_sumMs = 0.0;
            g_waitSumMs = 0.0;
            g_count = 0;
            g_audArmed = false;
            return true;
        }
        if (g_count == 0 && !g_audArmed)
            g_aud0 = ps2_audio::health(); // the first window's start: judged from the next window on
        if (g_count == 0)
        {
            g_winCpu0 = eeWorkMs();
            g_winJoin0 = joinWaitMs();
            g_winGpu0 = gpuMs();
            g_winSettle0 = ps2x::vuload::settleNs.load(std::memory_order_relaxed);
            g_winVuBusy0 = ps2x::vuload::busyNs.load(std::memory_order_relaxed);
            g_winGs0 = ps2x::gsload::cpu.load(std::memory_order_relaxed);
            g_consec = 0;
            g_hitches = 0;
        }
        g_sumMs += ms < 100.0 ? ms : 100.0;
        g_waitSumMs += waitMs < 100.0 ? waitMs : 100.0;
        if (ms > g_limitMs)
            ++g_late;
        if (ms > rules::kHitchMs)
            ++g_hitches;
        // l28: only a real stall ends a window early (3 frames in a row over twice the late limit); it falls back but
        // teaches nothing (one stall is not the map's cost).
        g_consec = ms > 2.0 * g_limitMs ? g_consec + 1 : 0;
        const bool stall = g_consec >= kConsecLate;
        if (g_strict > 0)
        {
            ++g_tryFrames;
            g_tryLate += ms > g_limitMs ? 1 : 0;
        }
        const bool ends = g_strict > 0 && rules::tryEnds(g_late, g_hitches, g_guardAudio && ps2_audio::health().underruns > g_tryUnder); // relock-1217: not a full bad second
        if (++g_count < 60 && !stall && !ends)
            return true;
        const int frames = g_count;
        const double mean = g_sumMs / g_count;
        const double waitMean = g_waitSumMs / g_count;
        const int late = g_late;
        const int hitches = g_hitches;
        g_sumMs = 0.0;
        g_waitSumMs = 0.0;
        g_count = 0;
        g_late = 0;
        const double cpu60 = (eeWorkMs() - g_winCpu0) / frames;   // EE CPU per frame without the IOP join spin
        const double join60 = (joinWaitMs() - g_winJoin0) / frames; // IOP join wait per frame
        const double need = cpu60 + join60; // l28: what the EE really needs per 60-tick frame (no GS / VU blocking in it)
        std::string audio = audioVerdict();
        rules::Window win;
        win.frames = frames;
        win.late = late;
        win.hitches = hitches;
        win.mean = mean;
        win.cpu = cpu60;
        win.join = join60;
        win.stall = stall;
        win.audio = !audio.empty();
        win.warm = now < g_warmUntil;
        win.underrun = audio.find("underrun") != std::string::npos;
        win.underruns = win.underrun ? g_audUnder : 0;
        win.speed = ps2_audio::health().speed;
        win.roomRule = g_guardRoom;
        if (const GpuMs gpu = gpuMs(); gpu.known && g_winGpu0.known)
        {
            win.gpu = (gpu.flight - g_winGpu0.flight + gpu.present - g_winGpu0.present) / (frames > 1 ? frames - 1 : 1); // the start is read after the window's first frame
            win.gpuWhole = gpuWhole(g_winGpu0, gpu, frames - 1);
        }
        rules::Verdict verdict = rules::judge(g_lateHist, win, g_visit);
        const bool underrun = g_strict > 0 && g_guardAudio && ps2_audio::health().underruns > g_tryUnder;
        if (underrun && audio.empty())
            audio = "underrun in a try";
        if (g_strict > 0)
        {
            ++g_tryWindows;
            g_tryCpu += cpu60;
            g_tryJoin += join60;
            --g_strict;
            if (verdict.kind != rules::Kind::FallBack && (rules::trialFails(win) || underrun))
            {
                verdict.kind = rules::Kind::FallBack; // one late window ends a try; it teaches nothing
                verdict.why = win.audio || underrun ? rules::Why::Audio : rules::Why::Late;
            }
            else if (g_strict == 0 && verdict.kind != rules::Kind::FallBack && (parked || g_forced))
            {
                if (parked)
                    rules::parkHeld(*parked);
                tryEnded(map, now, true);
                if (g_forced)
                    forcedHeld(map);
            }
        }
        if (verdict.kind != rules::Kind::FallBack && parked && rules::parkClean(*parked, mean * frames / 1000.0))
        {
            std::fprintf(stderr, "[field60] guard: map %u held 60 for %.0f s: its %d fall(s)%s are forgotten\n", map, rules::kClearS, parked->fails, parked->kept ? " and its lock" : "");
            g_learn.locks.erase(map);
            g_parks.erase(map); // `parked` is not used after this: the window did not fall back
            learnSave();
        }
        const int lateRecent = verdict.lateRecent;
        if (verdict.kind == rules::Kind::Good)
        {
            // entry60: clean windows in a row make the map known good, also inside the warm-up (a short visit counts).
            ++g_cleanRun;
            g_cleanNeed += need;
            bool save = false;
            // a try's strict windows first (g_strict): an interrupted try teaches nothing
            if (g_strict == 0 && g_cleanRun == rules::kCleanWindows)
                save = learn::learnNeed(g_learn, map, g_cleanNeed / rules::kCleanWindows);
            else if (g_strict == 0 && g_cleanRun > rules::kCleanWindows)
                save = learn::learnNeed(g_learn, map, need) || ++g_needSinceSave >= 60;
            if (save)
            {
                g_needSinceSave = 0;
                learnSave();
            }
        }
        else if (verdict.kind == rules::Kind::LateIgnored)
            g_cleanRun = 0, g_cleanNeed = 0.0;
        if (verdict.kind == rules::Kind::LateIgnored)
        {
            if (verdict.why == rules::Why::Warm)
                std::fprintf(stderr, "[field60] guard: warm-up window ignored (%d of %d frames over %.1f ms, mean %.2f ms; EE need %.2f = CPU %.2f + IOP join %.2f%s%s)\n",
                             late, frames, g_limitMs, mean, need, cpu60, join60, audio.empty() ? "" : verdict.room ? "; the sound broke with room to spare, audio: " : "; audio: ", audio.c_str());
            else
                std::fprintf(stderr, "[field60] guard: late window ignored (%d of %d frames over %.1f ms, mean %.2f ms; EE need %.2f = CPU %.2f + IOP join %.2f; %d of the last %d windows late%s%s)\n",
                             late, frames, g_limitMs, mean, need, cpu60, join60, lateRecent, rules::kSustainSpan,
                             audio.empty() ? "" : verdict.room ? "; the sound broke with room to spare, audio: " : "; on time, audio: ", audio.c_str());
            return true; // neither good nor a fall-back: teaches nothing
        }
        if (verdict.kind == rules::Kind::Good && win.warm)
            return true; // l29: a good warm-up window teaches nothing either (its CPU is not the map's)
        if (verdict.kind == rules::Kind::Good)
        {
            if (g_retryAt != Clock::time_point{} && now - g_retryAt > std::chrono::duration<double>(rules::kSoonS))
                g_holdS = kHoldFirst; // f60-flower: calm for kSoonS (was a minute): the next fall-back starts from the first hold again
            // A good 60 window: the measured CPU ratio, the map's IOP join, and the ratio decays toward the real need.
            if (g_stepPred > 0.5 && !g_forced) // a forced try: only once it held (forcedHeld)
            {
                bool fresh = learn::learnJoin(g_learn, map, join60); // a new map / first 60 window this session: save now
                if (g_stepCpu > 0.5 && learn::learnCpu(g_learn, map, cpu60 / g_stepCpu)) // l27: the measured CPU ratio
                    fresh = true;
                if (g_stepCpu * g_stepCpuR + join60 > 0.5)
                    learn::learnGood(g_learn, g_class, map, need / (g_stepCpu * g_stepCpuR + join60));
                if (fresh || ++g_goodSinceSave >= 30 || std::fabs(ratioNow() - g_savedRatio) >= 0.05) // ~30 s, or a real move
                    learnSave();
            }
            return true;
        }
        // f60-flower quick retry: kQuickS after a fall-back, doubled (up to kQuickMaxS) when it falls within kSoonS of the
        // last step up (was 15 s / 60 s / 120 s, and 5 s after a warm-up underrun); the retry still needs a calm window and a
        // prediction under the limit.
        const bool soon = g_retryAt != Clock::time_point{} && now - g_retryAt < std::chrono::duration<double>(rules::kSoonS);
        g_holdS = rules::quickNext(g_holdS, soon);
        const bool eeStage = verdict.eeStage;
        // A confirmed fall-back (sustained or with a consequence, not a stall) counts toward the map's lock; one for the
        // EE (its need over the frame) teaches the ratio by at most a capped step (field60_learn.h).
        // A forced try's fall does neither.
        const bool forced = g_forced;
        const bool lock = !forced && verdict.confirmed && (++g_mapFalls >= kFallsPerMap || verdict.lockNow); // l30: GS-bound: at once
        if (verdict.teach && !forced && g_stepPred > 0.5)
        {
            const double before = ratioFor(map);
            bool known0 = false;
            const bool warmSlow = verdict.why == rules::Why::WarmSlow || verdict.why == rules::Why::RealSlow; // slowwarm-1222: a lesson for this map alone (an IOP join measured here would count for unmeasured maps too)
            if (!warmSlow)
                learn::learnJoin(g_learn, map, join60); // no CPU ratio from a late window (a blocked EE reads low CPU per tick)
            const double base = g_stepCpu * g_stepCpuR + join60;
            const double observed = base > 0.5 ? need / base : learn::kRatioMax;
            learn::learnFall(g_learn, g_class, map, observed, false, warmSlow);
            std::fprintf(stderr, "[field60] learn: map %u, prediction %.2f ms, real EE need %.2f ms (x%.2f) -> ratio %.2f -> %.2f (%s; class %.2f); real EE CPU %.2f + IOP join %.2f, IOP join for this map %.2f, CPU ratio %.2f; stepped up at %.2f\n",
                         map, base, need, observed, before, ratioFor(map), learn::className(g_class), ratioNow(), cpu60, join60,
                         learn::joinFor(g_learn, map, known0), learn::cpuFor(g_learn, map, known0), g_stepPred);
        }
        g_stepPred = 0.0;
        g_goodSinceSave = 0;
        g_fallback = true;
        g_holdWorkMs = 0.0;
        g_holdN = 0;
        g_lateHist = 0u;
        g_visit.soundRun = g_visit.slowRun = 0;
        g_holdUntil = now + std::chrono::milliseconds(static_cast<int64_t>(g_holdS * 1000.0));
        const bool realSlow = verdict.why == rules::Why::RealSlow;
        const bool parks = !forced && (lock || parked || realSlow);
        const double gs60 = gsMsSince(g_winGs0, frames);
        ++g_falls;
        if (!audio.empty())
            ++g_audioFalls;
        const std::string why = verdict.why == rules::Why::Stall ? std::string("stall: 3 frames in a row over ") + std::to_string(static_cast<int>(2.0 * g_limitMs)) + " ms; teaches nothing"
                                : verdict.why == rules::Why::Audio ? "audio: " + audio
                                : verdict.why == rules::Why::WarmUnderrun ? "warm-up: " + audio + "; teaches nothing"
                                : verdict.why == rules::Why::WarmSlow ? "warm-up: the game thread over " + std::to_string(rules::kSlowMs).substr(0, 4) + " ms in " + std::to_string(rules::kWarmSlowWindows) + " windows in a row" + (audio.empty() ? "" : "; audio: " + audio)
                                : realSlow ? "under " + std::to_string(static_cast<int>(100.0 * rules::kFrame60Ms / rules::kRealSlowMs + 0.5)) + " % speed in " + std::to_string(rules::kRealSlowWindows) + " windows in a row, whatever the thread" + (audio.empty() ? "" : "; audio: " + audio)
                                : verdict.why == rules::Why::Late ? std::string("late window in a try")
                                : verdict.why == rules::Why::Hitches ? std::to_string(hitches) + " frames over " + std::to_string(static_cast<int>(rules::kHitchMs)) + " ms"
                                                                     : std::to_string(lateRecent) + " of the last " + std::to_string(rules::kSustainSpan) + " windows late";
        // tat302-1222: what was short of time. The VU thread: busy for most of the tick, and the game thread waited (1 ms a tick and more, at the
        // fields' ends; that wait covers the GIF and GS threads too) or it was busy nearly the whole tick; and the GPU was not. "set off by the sound": the late frames alone would not have been a fall-back.
        const double settle60 = static_cast<double>(ps2x::vuload::settleNs.load(std::memory_order_relaxed) - g_winSettle0) / 1e6 / frames;
        const double vu60 = static_cast<double>(ps2x::vuload::busyNs.load(std::memory_order_relaxed) - g_winVuBusy0) / 1e6 / frames;
        const bool vuStage = !eeStage && win.gpu < rules::kGsGpuMinMs && vu60 >= 12.0 && (settle60 >= 1.0 || vu60 >= 14.0);
        const bool bySound = verdict.why == rules::Why::Audio || verdict.why == rules::Why::WarmUnderrun;
        std::fprintf(stderr, "[field60] guard: fall back to 30 (%d of %d frames over %.1f ms, mean %.2f ms: EE need %.2f = CPU %.2f + IOP join %.2f, kick wait %.2f; late: %s (VU thread %.1f ms a tick, waited for %.1f; GS thread %.1f)%s; %s%s), %s, fall-back #%llu\n",
                     late, frames, g_limitMs, mean, need, cpu60, join60, waitMean, eeStage ? "EE" : vuStage ? "VU thread" : "GS / present", vu60, settle60, gs60, bySound ? ", set off by the sound" : "", why.c_str(), verdict.gsBound ? "; GS-bound" : "",
                     forced ? "a forced try" : parks ? "this map is parked" : (std::string("hold ") + std::to_string(static_cast<int>(g_holdS)) + " s").c_str(),
                     static_cast<unsigned long long>(g_falls));
        entryFell(map, now);
        if (forced)
            forcedFell(map, now, parked);
        else if (parks)
        {
            tryEnded(map, now, false);
            park(map, now, soon, realSlow, !stall && mean > rules::kRealSlowMs, gs60);
        }
        learnSave();
        return false;
    }

    uint32_t load32(const uint8_t *rdram, uint32_t address)
    {
        uint32_t v = 0u;
        std::memcpy(&v, rdram + (address & kRamMask), sizeof v);
        return v;
    }
    void store32(uint8_t *rdram, uint32_t address, uint32_t v) { std::memcpy(rdram + (address & kRamMask), &v, sizeof v); }
    float loadF(const uint8_t *rdram, uint32_t address)
    {
        float v = 0.0f;
        std::memcpy(&v, rdram + (address & kRamMask), sizeof v);
        return v;
    }
    void storeF(uint8_t *rdram, uint32_t address, float v) { std::memcpy(rdram + (address & kRamMask), &v, sizeof v); }

    uint32_t gameMode(const uint8_t *rdram)
    {
        const uint32_t game = load32(rdram, kGamePtr);
        if (game == 0u)
            return 0u;
        uint16_t mode = 0u;
        std::memcpy(&mode, rdram + ((game + 0x3ACu) & kRamMask), sizeof mode);
        return mode & 0xFFFu;
    }

    bool fieldMode(const uint8_t *rdram)
    {
        if (g_level == 0)
            return false;
        const uint32_t mode = gameMode(rdram);
        return mode == 6u || (g_level >= 2 && mode == 9u);
    }

    void npcLine()
    {
        const uint64_t calls = g_npcCalls.exchange(0u), moving = g_npcMoving.exchange(0u);
        std::fprintf(stderr, "[field60] npc: %llu of %llu oCNpc updates moved (%.1f %%), n=%s\n", static_cast<unsigned long long>(moving),
                     static_cast<unsigned long long>(calls), calls ? 100.0 * static_cast<double>(moving) / static_cast<double>(calls) : 0.0,
                     g_active.load(std::memory_order_relaxed) ? "0" : "1");
    }

    // Test only (PS2X_FIELD_60_TRACE=hex,hex..., up to 8): calls of those guest functions per 600 vblanks of game
    // time (play time g_Game+0x3B8), one log line each window; works with the knob off too (A/B of sound triggers).
    constexpr int kTraceMax = 8;
    uint32_t g_traceAddr[kTraceMax] = {};
    PS2Runtime::RecompiledFunction g_traceOrig[kTraceMax] = {};
    uint64_t g_traceCount[kTraceMax] = {};
    int g_traceN = 0;
    uint32_t g_traceStart = 0u;
    uint32_t g_traceWindow = 600u; // PS2X_FIELD_60_TRACE_WINDOW (vblanks, 30..6000)
    template <int I>
    void traced(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++g_traceCount[I];
        g_traceOrig[I](rdram, ctx, runtime);
    }
    constexpr PS2Runtime::RecompiledFunction kTraced[kTraceMax] = {&traced<0>, &traced<1>, &traced<2>, &traced<3>,
                                                       &traced<4>, &traced<5>, &traced<6>, &traced<7>};
    void traceWindow(const uint8_t *rdram)
    {
        if (g_traceN == 0)
            return;
        const uint32_t game = load32(rdram, kGamePtr);
        if (game == 0u)
            return;
        const uint32_t vb = load32(rdram, game + 0x3B8u);
        if (g_traceStart == 0u || vb < g_traceStart)
        {
            g_traceStart = vb;
            for (int i = 0; i < g_traceN; ++i)
                g_traceCount[i] = 0u;
            return;
        }
        if (vb - g_traceStart < g_traceWindow)
            return;
        std::string line;
        for (int i = 0; i < g_traceN; ++i)
        {
            char item[48];
            std::snprintf(item, sizeof item, " %06x=%llu", g_traceAddr[i], static_cast<unsigned long long>(g_traceCount[i]));
            line += item;
            g_traceCount[i] = 0u;
        }
        std::fprintf(stderr, "[field60] trace %u vblanks (n=%u):%s integrator %llu (active %llu, halved %llu)\n", vb - g_traceStart,
                     rdram[(load32(rdram, kSysPtr) + 0x68u) & kRamMask], line.c_str(),
                     static_cast<unsigned long long>(g_integrated.load()), static_cast<unsigned long long>(g_integratedActive.load()),
                     static_cast<unsigned long long>(g_halved.load()));
        g_traceStart = vb;
    }

    PS2Runtime::RecompiledFunction g_kickOrig = nullptr;
    void kickWait(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const Clock::time_point t0 = Clock::now();
        const double c0 = threadCpuMs();
        g_kickOrig(rdram, ctx, runtime);
        const double cpu = threadCpuMs() - c0;
        if (cpu > 0.0)
            g_kickCpuNs.fetch_add(static_cast<uint64_t>(cpu * 1e6), std::memory_order_relaxed);
        g_kickWaitUs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t0).count()),
                               std::memory_order_relaxed);
    }

    // Animation clips (GitHub issue 17): a clip's channel gets its time step (+0x30, seconds per game tick) once, when it is
    // made (sub_0020F180: g_Sys dt) or when a script sets its speed (sub_0024F230), and the per-tick advance sub_0020A6A0 adds
    // it without a look at the tick rate. After a 30 -> 60 switch every live clip would play at twice its speed, after
    // 60 -> 30 at half. So the switch rescales the step of every live channel. They all come from one RwFreeList
    // (g_Sys+0x32C), whose use bits name the live ones. The rate the steps are written for is kept in a padding byte after
    // n (g_Sys+0x69, read by no game code), so it travels with a save state. 0 = unknown (a state or a boot before this).
    constexpr uint32_t kClipUnit = 0x69u, kClipPool = 0x32Cu, kClipSize = 0x48u, kClipsPerBlock = 0x200u, kClipBits = kClipsPerBlock / 8u;
    constexpr uint8_t kUnit30 = 30u, kUnit60 = 60u;
    void clipUnits(uint8_t *rdram, uint32_t sys, uint8_t want)
    {
        uint8_t &unit = rdram[(sys + kClipUnit) & kRamMask];
        if (unit == want)
            return;
        const uint8_t was = unit;
        const uint32_t pool = load32(rdram, sys + kClipPool);
        if (pool == 0u)
            return; // not made yet: no clip is live
        unit = want;
        if (was == 0u && want == kUnit30)
            return; // the game's own rate
        static bool logged = false;
        if (load32(rdram, pool) != kClipSize || load32(rdram, pool + 4u) != kClipsPerBlock || load32(rdram, pool + 8u) != kClipBits ||
            load32(rdram, pool + 12u) != 4u)
        {
            if (!logged)
                std::fprintf(stderr, "[field60] animation clip pool 0x%x has an unknown layout: clip speeds are not rescaled\n", pool);
            logged = true;
            return;
        }
        const float scale = want == kUnit60 ? 0.5f : 2.0f;
        const uint32_t head = pool + 0x10u;
        uint32_t live = 0u;
        uint32_t block = load32(rdram, head);
        for (int guard = 0; block != 0u && block != head && guard < 64; ++guard, block = load32(rdram, block))
        {
            const uint32_t first = (block + 8u + kClipBits + 3u) & ~3u;
            for (uint32_t i = 0u; i < kClipsPerBlock; ++i)
            {
                if ((rdram[(block + 8u + i / 8u) & kRamMask] & (0x80u >> (i & 7u))) == 0u)
                    continue;
                const uint32_t step = first + i * kClipSize + 0x30u;
                const float v = loadF(rdram, step);
                if (was == 0u && std::fabs(v) < 0.0167f && std::fabs(v) > 0.0166f)
                    continue; // unknown rate: 1/60 is a clip already made at 60 (a state saved by 0.5.0)
                storeF(rdram, step, v * scale);
                ++live;
            }
        }
        if (!logged)
            std::fprintf(stderr, "[field60] clip speeds follow the tick rate: %u live clip(s) rescaled for %u ticks (first time)\n", live, want);
        logged = true;
    }

    // This tick runs at 60 because of the remap: not on the maps the game itself runs at 60, whose counts are made for it.
    bool g_ownTick = false; // EE thread only
    bool ownTicks() { return g_ownTick; }

    // Clip blending: while a clip blends into the next one, the advance sub_0020A6A0 adds 1 per game tick to the channel's
    // blend counter (+0x3C) and ends the blend at the length (+0x38, in ticks: 4 or 8 in the field). At 60 ticks that is
    // half the time, at every change of animation. So before the advance the counter of every channel that will count goes
    // half a tick back. Nothing is stored: right after a switch in the middle of a blend and after a state load. The
    // Japanese release counts in whole numbers: there the counter rests on every second tick.
    // A blend of one tick is the scripts' hard cut and stays one tick: a script that starts a clip this way waits a single
    // tick before it reads the model. At two ticks Baticul's lifts were read half way between two clips when the party
    // arrived on them, and the party rode beside the lift (GitHub #29).
    constexpr uint32_t kAdvance = TOA_A(0x20A6A0u);
    PS2Runtime::RecompiledFunction g_advanceOrig = nullptr;
    bool g_restTick = false; // EE thread only: flips once per game tick
    void advance(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kAdvance && ownTicks())
        {
            uint32_t channel = load32(rdram, GPR_U32(ctx, 4) + 8u);
            for (int guard = 0; channel != 0u && guard < 64; ++guard, channel = load32(rdram, channel + 0x40u))
            {
                if (load32(rdram, channel + 4u) == 0u)
                    continue;
                uint8_t &state = rdram[(channel + 0xCu) & kRamMask];
                const uint32_t flags = load32(rdram, channel + 0x34u);
                if ((flags & 0x80000000u) != 0u && (state & 0x80u) == 0u)
                {
                    state |= 0x80u; // a requested blend starts here, as in the function itself
                    store32(rdram, channel + 0x3Cu, 0u);
                }
                if ((state & 0x80u) == 0u || (flags & 2u) != 0u)
                    continue;
#if defined(TOA_REGION_JP) && TOA_REGION_JP
                if (load32(rdram, channel + 0x38u) <= 1u)
                    continue;
                if (g_restTick)
                    store32(rdram, channel + 0x3Cu, load32(rdram, channel + 0x3Cu) - 1u);
#else
                if (loadF(rdram, channel + 0x38u) <= 1.0f)
                    continue;
                storeF(rdram, channel + 0x3Cu, loadF(rdram, channel + 0x3Cu) - 0.5f);
#endif
            }
        }
        g_advanceOrig(rdram, ctx, runtime);
    }

    // Effect particles (smoke, water, light of a map): a particle gets its move (+0x3C..), turn (+0x30..), damping (+0x88)
    // and pull (+0x8C) per tick once, times the g_Sys step of the tick it is made in (sub_002C2970), and sub_002C26F0 adds
    // them every tick. After a 30 -> 60 switch a live particle flew at twice its speed, after 60 -> 30 at half, and the
    // pull, added to the move every tick, was twice as strong at 60 without any switch. So particles are always made in
    // 30-tick units, and a 60 tick does half a step with them. The random turn (one tick in four) rolls every second tick.
    // A particle that plays an animation keeps its time step like a clip (+0x98, +0xA0): both follow the tick's dt.
    // g_Sys+0x6A (padding, as +0x69) = 1: the live particles are in 30-tick units. 0 in a state saved at 60 before this:
    // they are converted once, at the manager's next update (sub_002BD660).
    constexpr uint32_t kParticleMake = TOA_A(0x2C2970u), kParticleTick = TOA_A(0x2C26F0u), kEffects = TOA_A(0x2BD660u);
    constexpr uint32_t kEffectUnit = 0x6Au, kRandomTurn = 0x4000000u;
    PS2Runtime::RecompiledFunction g_particleMakeOrig = nullptr, g_particleTickOrig = nullptr, g_effectsOrig = nullptr;
    bool g_effectConvert = false; // EE thread only
    void scaleF(uint8_t *rdram, uint32_t address, float k) { storeF(rdram, address, k * loadF(rdram, address)); }
    void particleMake(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t sys = load32(rdram, kSysPtr);
        if (ctx->pc != kParticleMake || sys == 0u || !ownTicks())
        {
            g_particleMakeOrig(rdram, ctx, runtime);
            return;
        }
        const float step = loadF(rdram, sys + 0x70u);
        storeF(rdram, sys + 0x70u, 2.0f);
        g_particleMakeOrig(rdram, ctx, runtime);
        storeF(rdram, sys + 0x70u, step);
    }
    void particleTick(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t emitter = GPR_U32(ctx, 4), particle = GPR_U32(ctx, 5), sys = load32(rdram, kSysPtr);
        if (ctx->pc != kParticleTick || emitter == 0u || particle == 0u || sys == 0u || !fieldMode(rdram))
        {
            g_particleTickOrig(rdram, ctx, runtime);
            return;
        }
        if (load32(rdram, emitter + 0x30u) != 0u)
        {
            const float was = loadF(rdram, particle + 0x98u), dt = loadF(rdram, sys + 0x6Cu);
            if (was > 0.016f && was < 0.034f && dt > 0.016f && dt < 0.034f && std::fabs(was - dt) > 0.01f)
            {
                storeF(rdram, particle + 0x98u, dt);
                scaleF(rdram, particle + 0xA0u, dt / was);
            }
        }
        if (!ownTicks())
        {
            g_particleTickOrig(rdram, ctx, runtime);
            return;
        }
        const uint32_t flags = load32(rdram, emitter + 0x14Cu);
        float keep[5]; // turn x y z, damping, pull
        constexpr uint32_t kKeep[5] = {0x30u, 0x34u, 0x38u, 0x88u, 0x8Cu};
        for (uint32_t i = 0; i < 5u; ++i)
        {
            keep[i] = loadF(rdram, particle + kKeep[i]);
            storeF(rdram, particle + kKeep[i], (i == 4u ? 0.25f : 0.5f) * keep[i]);
        }
        for (uint32_t i = 0; i < 3u; ++i)
            scaleF(rdram, particle + 0x3Cu + 4u * i, 0.5f);
        if (g_restTick && (flags & kRandomTurn) != 0u)
            store32(rdram, emitter + 0x14Cu, flags & ~kRandomTurn);
        g_particleTickOrig(rdram, ctx, runtime);
        if (g_restTick && (flags & kRandomTurn) != 0u)
            store32(rdram, emitter + 0x14Cu, flags);
        for (uint32_t i = 0; i < 3u; ++i)
            scaleF(rdram, particle + 0x3Cu + 4u * i, 2.0f);
        for (uint32_t i = 0; i < 5u; ++i)
            storeF(rdram, particle + kKeep[i], keep[i]);
    }
    void effects(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kEffects && g_effectConvert)
        {
            g_effectConvert = false;
            uint32_t emitter = load32(rdram, GPR_U32(ctx, 4) + 0x28u);
            for (int e = 0; emitter != 0u && e < 1024; ++e, emitter = load32(rdram, emitter + 4u))
            {
                uint32_t particle = load32(rdram, emitter + 0x10u);
                for (int i = 0; particle != 0u && i < 4096; ++i, particle = load32(rdram, particle + 4u))
                    for (uint32_t f : {0x30u, 0x34u, 0x38u, 0x3Cu, 0x40u, 0x44u, 0x88u, 0x8Cu})
                        scaleF(rdram, particle + f, 2.0f);
            }
        }
        g_effectsOrig(rdram, ctx, runtime);
    }

    // A script's picture fading in: the set-up sub_00316DE0 divides the fade by frames * g_Sys step (2 at 30 ticks, 1 at
    // 60) and the per-tick sub_00316C30 adds the result, so at 60 ticks it ran four times as fast. The stored value
    // (+0x81C) stays in 30-tick units, whatever the rate it is set up at, and each 60 tick adds half of it.
    constexpr uint32_t kPictureMake = TOA_A(0x316DE0u), kPictureTick = TOA_A(0x316C30u), kPictureFade = 0x81Cu;
    PS2Runtime::RecompiledFunction g_pictureMakeOrig = nullptr, g_pictureTickOrig = nullptr;
    void pictureMake(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t picture = GPR_U32(ctx, 4);
        const bool scale = ctx->pc == kPictureMake && picture != 0u && ownTicks() && load32(rdram, picture + 0x7Cu) != 0u;
        g_pictureMakeOrig(rdram, ctx, runtime);
        if (scale)
            storeF(rdram, picture + kPictureFade, 0.5f * loadF(rdram, picture + kPictureFade));
    }
    void pictureTick(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t picture = GPR_U32(ctx, 4);
        if (ctx->pc != kPictureTick || picture == 0u || !ownTicks())
        {
            g_pictureTickOrig(rdram, ctx, runtime);
            return;
        }
        const float fade = loadF(rdram, picture + kPictureFade);
        storeF(rdram, picture + kPictureFade, 0.5f * fade);
        g_pictureTickOrig(rdram, ctx, runtime);
        storeF(rdram, picture + kPictureFade, fade);
    }

    void timing(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        bool active = false;
        const uint32_t sys = load32(rdram, kSysPtr);
        const bool field = ctx->pc == kTiming && sys != 0u && fieldMode(rdram);
        static bool allow = true;
        if (ctx->pc == kTiming && GPR_U32(ctx, 31) == kFrameReturn)
        {
            const uint32_t fm = field && gameMode(rdram) == 6u ? load32(rdram, kFieldMapObj) : 0u;
            g_scene = fm != 0u && (load32(rdram, fm + 0x264u) != 0u || (load32(rdram, fm + 8u) & 1u) != 0u);
            const uint32_t map = load32(rdram, kCurrentMap);
            const uint32_t vars = load32(rdram, kVarTable);
            static const bool holdScenes = []
            {
                const char *v = std::getenv("PS2X_FIELD_60_HOLD30"); // =0 (tests): the listed scenes run at 60 too
                return !v || std::string_view(v) != "0";
            }();
            const bool hold = field && holdScenes && vars != 0u && rules::hold30(map, load32(rdram, vars + kStoryVar * 8u + 4u));
            static bool held = false;
            if (hold != held)
            {
                held = hold;
                std::fprintf(stderr, "[field60] map %u: %s\n", map, hold ? "a scene that needs 30 ticks runs, held at 30" : "the held scene ended");
            }
            const bool ran60 = g_prevAllow;
            allow = guardTick(field, map, hold);
            levelBTick(field && !hold && !ps2x::ff::skipping(), map, ran60);
            traceWindow(rdram);
            if (g_npcCount && g_level == 0 && sys != 0u && (gameMode(rdram) == 6u || gameMode(rdram) == 9u))
            {
                // knob off, count only: the field frame period too, so both arms of a test print the same measure
                if (g_periodSkip > 0)
                    --g_periodSkip;
                else if (g_periodMs > 0.0 && g_period30.size() < 600u)
                    g_period30.push_back(static_cast<float>(g_periodMs));
                if (++g_frames30 >= 600u)
                {
                    std::fprintf(stderr, "[field60] period (knob off)%s\n", periodText().c_str());
                    if (gameMode(rdram) == 6u)
                        npcLine(); // one line per 600 field frames at 30
                    g_frames30 = 0u;
                }
            }
            static bool wasField = false;
            if (!field && wasField && g_frames60 + g_frames30 > 0u)
            {
                // Leaving the field (a battle, a menu mode, the world map at =1): the partial window's share line.
                std::fprintf(stderr, "[field60] share: %llu of %llu field frames at 60 (%.1f %%), fall-backs %llu (left the field%s)\n",
                             static_cast<unsigned long long>(g_frames60), static_cast<unsigned long long>(g_frames60 + g_frames30),
                             100.0 * static_cast<double>(g_frames60) / static_cast<double>(g_frames60 + g_frames30),
                             static_cast<unsigned long long>(g_falls), ("; mode " + std::to_string(sys ? gameMode(rdram) : 0u) + periodText() + joinText()).c_str());
                if (g_npcCount)
                    npcLine();
                g_frames60 = 0u;
                g_frames30 = 0u;
            }
            wasField = field;
            if (field)
            {
                (allow ? g_frames60 : g_frames30) += 1u;
                const double jn = joinWaitMs();
                if (g_joinAt >= 0.0 && jn - g_joinAt < 200.0)
                    (allow ? g_join60Ms : g_join30Ms) += jn - g_joinAt;
                g_joinAt = jn;
                if (g_periodSkip > 0)
                    --g_periodSkip;
                else if (g_periodMs > 0.0 && g_period60.size() + g_period30.size() < 600u)
                    (allow ? g_period60 : g_period30).push_back(static_cast<float>(g_periodMs));
                if (g_frames60 + g_frames30 >= 600u)
                {
                    // One line per 600 field frames: the share of game frames at 60 (the PC packet's measure).
                    std::fprintf(stderr, "[field60] share: %llu of %llu field frames at 60 (%.1f %%), fall-backs %llu%s\n",
                                 static_cast<unsigned long long>(g_frames60), static_cast<unsigned long long>(g_frames60 + g_frames30),
                                 100.0 * static_cast<double>(g_frames60) / static_cast<double>(g_frames60 + g_frames30),
                                 static_cast<unsigned long long>(g_falls), (periodText() + joinText()).c_str());
                    if (g_npcCount)
                        npcLine();
                    g_frames60 = 0u;
                    g_frames30 = 0u;
                }
            }
        }
        bool remapped = false;
        if (field && rdram[(sys + 0x68u) & kRamMask] == 0u && rdram[(sys + kClipUnit) & kRamMask] == kUnit60)
            g_ownN.store(true, std::memory_order_relaxed); // a state saved at 60 by another run (the world map sets n on entry only)
        if (field && allow)
        {
            uint8_t &n = rdram[(sys + 0x68u) & kRamMask];
            if (n == 1u)
            {
                n = 0u;
                if (load32(rdram, kCount30) == 15u)
                    store32(rdram, kCount30, 30u);
                if (load32(rdram, kCount8) == 4u)
                    store32(rdram, kCount8, 8u);
                remapped = true;
                g_ownN.store(true, std::memory_order_relaxed);
                if (g_remaps.fetch_add(1u, std::memory_order_relaxed) == 0u)
                    std::fprintf(stderr, "[field60] field at 60 game ticks (first remap of n=1)\n");
            }
            active = n == 0u;
        }
        else if (field && g_ownN.load(std::memory_order_relaxed))
        {
            // A fall-back (or a held 30) on a map whose own code does not write n each frame (the world map: n is set
            // on entry only): the n=0 of the remap would stay and the map would keep 60 ticks with no halving (party
            // and symbols 2x). Put back the 30-tick n and its two counters the remap changed.
            uint8_t &n = rdram[(sys + 0x68u) & kRamMask];
            if (n == 0u)
            {
                n = 1u;
                if (load32(rdram, kCount30) == 30u)
                    store32(rdram, kCount30, 15u);
                if (load32(rdram, kCount8) == 8u)
                    store32(rdram, kCount8, 4u);
                if (g_restores.fetch_add(1u, std::memory_order_relaxed) == 0u)
                    std::fprintf(stderr, "[field60] 30-tick n put back at a fall-back (first time; map 0x%x, mode %u)\n",
                                 load32(rdram, kCurrentMap), gameMode(rdram));
            }
            g_ownN.store(false, std::memory_order_relaxed);
        }
        if (active && g_ownN.load(std::memory_order_relaxed))
            clipUnits(rdram, sys, kUnit60);
        else if (g_level != 0 && sys != 0u && rdram[(sys + 0x68u) & kRamMask] == 1u)
            clipUnits(rdram, sys, kUnit30); // in every mode: clips made in a load or a scene outside the field are at 30 too
        g_active.store(active, std::memory_order_relaxed);
        g_ownTick = active && (remapped || (gameMode(rdram) == 9u && g_ownN.load(std::memory_order_relaxed)));
        if (ctx->pc == kTiming && GPR_U32(ctx, 31) == kFrameReturn)
        {
            if (g_level != 0)
            {
                static bool was60 = false; // fell-1222: the game frame before
                std::atomic<bool> &fell = toa::render::fieldFellTo30();
                fell.store(toa::render::fellTo30(fell.load(std::memory_order_relaxed), was60, field, active, g_fallback && !g_entry), std::memory_order_relaxed);
                was60 = field && active;
                toa::render::fieldAt30Ticks().store(field && !active, std::memory_order_relaxed);
            }
            g_restTick = !g_restTick; // the frame's own call only: the field may set the timing a second time in a tick
        }
        if (g_level != 0 && sys != 0u)
        {
            uint8_t &unit = rdram[(sys + kEffectUnit) & kRamMask];
            if (unit == 0u && (g_ownTick || rdram[(sys + 0x68u) & kRamMask] == 1u))
            {
                g_effectConvert = fieldMode(rdram) && loadF(rdram, sys + 0x6Cu) < 0.02f; // dt of the tick before: a state saved at 60
                unit = 1u;
            }
        }
        sub_0032E140_0x32e140(rdram, ctx, runtime);
    }

    // Field60 off (PS2X_FIELD_60=0, the launcher's default since GitHub issue 25) and a save state made at 60 by a run with
    // it on: the world map sets n (g_Sys+0x68) on entry only, so its n=0 would stay and the map would run at 60 ticks with
    // no halving (party and symbols 2x) until the next map change. The same test as the knob's own (n=0 with the clip
    // unit at 60: a state saved at 60 by another run) puts back the 30-tick n, the two counters the remap changed and the
    // clip speeds. Nothing else runs at off: no 60 ticks, no guard, no learn file. A run that never had field60 on never
    // has the clip unit at 60, so this writes nothing there.
    void offPutBack(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t sys = load32(rdram, kSysPtr);
        const uint32_t mode = sys != 0u ? gameMode(rdram) : 0u; // fieldMode() is false at level 0: the field and the world map
        if (ctx->pc == kTiming && (mode == 6u || mode == 9u) && rdram[(sys + 0x68u) & kRamMask] == 0u &&
            rdram[(sys + kClipUnit) & kRamMask] == kUnit60)
        {
            rdram[(sys + 0x68u) & kRamMask] = 1u;
            if (load32(rdram, kCount30) == 30u)
                store32(rdram, kCount30, 15u);
            if (load32(rdram, kCount8) == 8u)
                store32(rdram, kCount8, 4u);
            clipUnits(rdram, sys, kUnit30);
            if (g_restores.fetch_add(1u, std::memory_order_relaxed) == 0u)
                std::fprintf(stderr, "[field60] off: a state saved at 60, 30-tick n put back (map 0x%x, mode %u)\n",
                             load32(rdram, kCurrentMap), mode);
        }
        sub_0032E140_0x32e140(rdram, ctx, runtime);
    }

    bool listed(uint32_t vptr)
    {
        for (uint32_t v : g_halve)
            if (v == vptr)
                return true;
        return false;
    }

    // Census: every class that moves through the integrator at 60 is logged once.
    void integrator(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t actor = GPR_U32(ctx, 4);
        g_integrated.fetch_add(1u, std::memory_order_relaxed);
        // PS2X_FIELD_60_COUNT=1: an oCNpc update counts as moving when the integrator changes its position.
        const bool count = g_npcCount && ctx->pc == kIntegrator && actor != 0u && load32(rdram, actor + 4u) == kNpcClass;
        if (count)
        {
            // moved = the position at this update's entry differs from the one at its last update's entry
            std::array<uint8_t, 12> pos{};
            std::memcpy(pos.data(), rdram + ((actor + 0x18u) & kRamMask), pos.size());
            std::lock_guard<std::mutex> lock(g_seenLock);
            if (g_lastPos.size() > 512u)
                g_lastPos.clear();
            const auto it = g_lastPos.find(actor);
            if (it != g_lastPos.end())
            {
                g_npcCalls.fetch_add(1u, std::memory_order_relaxed);
                if (it->second != pos)
                    g_npcMoving.fetch_add(1u, std::memory_order_relaxed);
            }
            g_lastPos[actor] = pos;
        }
        if (ctx->pc == kIntegrator && g_active.load(std::memory_order_relaxed) && actor != 0u)
        {
            g_integratedActive.fetch_add(1u, std::memory_order_relaxed);
            const uint32_t vptr = load32(rdram, actor + 4u);
            std::lock_guard<std::mutex> lock(g_seenLock);
            if (g_seen.insert(vptr).second)
                std::fprintf(stderr, "[field60] class vptr %08x moves at 60: %s\n", vptr, listed(vptr) ? "halved (list)" : "not halved (not in the list)");
        }
        sub_0028FED0_0x28fed0(rdram, ctx, runtime);
    }

    // The per-call move of a listed class is set here (a speed vector turned by the actor's frame); the integrator
    // and the collision then use it. At 60 ticks it is halved, so the class keeps its 30-tick wall-clock speed.
    // World map (FIELD overlay field_sub_00685FF0): each tick the party moves by the stick velocity turned by the
    // camera yaw in sub 0x6BC100 (called from 0x6885DC), then the result is added to the party position (M+0x5C8 /
    // 0x5D0, M+0x574 / 0x57C). At 60 ticks the turned step is halved, so the party keeps its 30-tick wall-clock speed.
    // The Albiore and the ship (M+0x550 = 1 / 2) step the same way: their velocity M+0x614..0x61C turned by their yaw
    // M+0x59C in 0x6BC100, called from 0x68A8C8 and 0x68CE58, then added to M+0x574..0x57C; those steps are halved too
    // (their turn: wmCraftTurn).
    constexpr uint32_t kWmTurn = TOA_A(0x6BC100u), kWmMoveReturn = TOA_A(0x6885E4u), kWmCraftReturnA = TOA_A(0x68A8D0u),
                       kWmCraftReturnB = TOA_A(0x68CE60u);
    PS2Runtime::RecompiledFunction g_wmTurnOrig = nullptr;
    std::atomic<uint64_t> g_wmHalved{0}, g_wmCraftHalved{0};
    void wmTurn(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t out = GPR_U32(ctx, 4), ra = GPR_U32(ctx, 31);
        const bool walk = ra == kWmMoveReturn, craft = ra == kWmCraftReturnA || ra == kWmCraftReturnB;
        const bool site = ctx->pc == kWmTurn && (walk || craft);
        g_wmTurnOrig(rdram, ctx, runtime);
        if (!site || out == 0u || !g_active.load(std::memory_order_relaxed) || gameMode(rdram) != 9u)
            return;
        for (uint32_t i = 0; i < 3u; ++i)
            storeF(rdram, out + 4u * i, 0.5f * loadF(rdram, out + 4u * i));
        if ((walk ? g_wmHalved : g_wmCraftHalved).fetch_add(1u, std::memory_order_relaxed) == 0u)
            std::fprintf(stderr, "[field60] world map: %s step halved at 60 (first time)\n", walk ? "party" : "ship / Albiore");
    }

    bool bindField(uint32_t address, PS2Runtime::RecompiledFunction fn, PS2Runtime::RecompiledFunction &orig)
    {
        const uint32_t base = g_ps2RecompiledFunctionTableBase_field, end = g_ps2RecompiledFunctionTableEnd_field;
        if (address < base || address >= end || (address & 3u) != 0u)
            return false;
        PS2Runtime::RecompiledFunction &slot = g_ps2RecompiledFunctionTable_field[(address - base) >> 2];
        if (slot == fn)
            return true;
        if (!slot)
            return false;
        orig = slot;
        slot = fn;
        return true;
    }

    // World map enemy symbols (FIELD overlay, 5 slots at M + k*0xCF0, M = *0x5D9008). Each game tick the party mover
    // 0x685FF0 counts the walk counter M+0x100C (+1 walking / -1 standing; spawns wait for 30) and the after-escape
    // grace M+0x56C down, the symbol mover / AI 0x69DFA0 steps the symbols and their AI timers, the spawner 0x6A0A40
    // counts its timer M+0x49A4 down, and 0x679980 (contact, despawn, draw) counts each symbol's contact cooldown
    // +0x4C44 down. At 60 ticks the mover and the spawner run on every second tick, the mover's step is halved (see
    // wmSymbols) and the three counters are put back on the other tick, so symbols spawn, roam and meet the party at
    // their 30-tick wall-clock rate.
    constexpr uint32_t kWmParty = TOA_A(0x685FF0u), kWmSymbols = TOA_A(0x69DFA0u), kWmSpawn = TOA_A(0x6A0A40u), kWmContact = TOA_A(0x679980u);
    constexpr uint32_t kWmMgr = TOA_A(0x5D9008u), kWmSlots = 5u, kWmSlotSize = 0xCF0u;
    PS2Runtime::RecompiledFunction g_wmPartyOrig = nullptr, g_wmSymbolsOrig = nullptr, g_wmSpawnOrig = nullptr,
                                   g_wmContactOrig = nullptr;
    std::atomic<uint32_t> g_wmTick{0};
    std::atomic<bool> g_wmOdd{false}; // this tick is the second of a 30-tick pair: symbol logic rests
    std::atomic<uint64_t> g_wmRests{0};
    // per 600 party-mover calls at 60 on the world map: calls of each hook and how many rested (log line)
    std::atomic<uint64_t> g_wmParties{0}, g_wmSymRuns{0}, g_wmSymRests{0}, g_wmSpawnRuns{0}, g_wmSpawnRests{0};

    bool wmAt60(const uint8_t *rdram)
    {
        return g_active.load(std::memory_order_relaxed) && gameMode(rdram) == 9u && load32(rdram, kWmMgr) != 0u;
    }

    // The Albiore / ship turn: each tick M+0x59C += turn rate M+0x630 (degrees, (-180, 180]); the same tick copies it to
    // M+0x5A8 and to the model's facing (camera slot + 0x1B4 = yaw + 180). At 60 the tick's turn is halved, so the craft
    // turns at its 30-tick wall-clock rate. Larger changes (> 20 degrees: a set, not a turn) are left alone.
    float wmWrap(float a)
    {
        if (a <= -180.0f)
            a += 360.0f;
        if (a > 180.0f)
            a -= 360.0f;
        return a;
    }
    std::atomic<uint64_t> g_wmCraftTurns{0};
    void wmCraftTurn(uint8_t *rdram, uint32_t m, float before)
    {
        const float after = loadF(rdram, m + 0x59Cu), d = wmWrap(after - before);
        if (!(d != 0.0f && d >= -20.0f && d <= 20.0f))
            return;
        const float mid = wmWrap(before + 0.5f * d);
        storeF(rdram, m + 0x59Cu, mid);
        if (loadF(rdram, m + 0x5A8u) == after)
            storeF(rdram, m + 0x5A8u, mid);
        const uint32_t idx = load32(rdram, m + 0x158u), face = m + idx * 0x138u + 0x1B4u;
        if (idx < 16u && loadF(rdram, face) == wmWrap(after + 180.0f))
            storeF(rdram, face, wmWrap(mid + 180.0f));
        if (g_wmCraftTurns.fetch_add(1u, std::memory_order_relaxed) == 0u)
            std::fprintf(stderr, "[field60] world map: ship / Albiore turn halved at 60 (first time)\n");
    }

    // The craft speeds up, brakes and starts / stops turning by a fixed amount per tick: velocity M+0x614..0x61C moves
    // toward its target in 0x6BB9C0, the turn rate M+0x630 (degrees) in 0x6BB5D0. At 60 the tick's change of each is
    // halved, so the craft reaches top speed, stops and swings into a turn at its 30-tick wall-clock rate. Called before
    // wmCraftTurn, so the halved turn rate's change is in place when the yaw step is halved.
    std::atomic<uint64_t> g_wmCraftRamps{0};
    void wmCraftRamp(uint8_t *rdram, uint32_t m, const float before[4])
    {
        bool changed = false;
        for (uint32_t i = 0; i < 4u; ++i)
        {
            const uint32_t at = m + (i < 3u ? 0x614u + 4u * i : 0x630u);
            const float now = loadF(rdram, at);
            if (now == before[i] || !(now - before[i] == now - before[i])) // unchanged, or NaN / inf
                continue;
            storeF(rdram, at, before[i] + 0.5f * (now - before[i]));
            changed = true;
        }
        if (changed && g_wmCraftRamps.fetch_add(1u, std::memory_order_relaxed) == 0u)
            std::fprintf(stderr, "[field60] world map: ship / Albiore speed-up and braking halved at 60 (first time)\n");
    }

    void wmParty(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const bool on = wmAt60(rdram);
        const uint32_t m = load32(rdram, kWmMgr);
        const bool odd = on && (g_wmTick.fetch_add(1u, std::memory_order_relaxed) & 1u) != 0u;
        g_wmOdd.store(odd, std::memory_order_relaxed);
        if (on && g_wmParties.fetch_add(1u, std::memory_order_relaxed) % 600u == 599u)
            std::fprintf(stderr, "[field60] world map: 600 party moves at 60: symbol mover ran %llu / rested %llu, spawner ran %llu / rested %llu\n",
                         static_cast<unsigned long long>(g_wmSymRuns.exchange(0u)), static_cast<unsigned long long>(g_wmSymRests.exchange(0u)),
                         static_cast<unsigned long long>(g_wmSpawnRuns.exchange(0u)), static_cast<unsigned long long>(g_wmSpawnRests.exchange(0u)));
        const uint32_t walk = on ? load32(rdram, m + 0x100Cu) : 0u, grace = on ? load32(rdram, m + 0x56Cu) : 0u;
        const uint8_t craft = on ? rdram[(m + 0x550u) & kRamMask] : 0u;
        const float yaw = on ? loadF(rdram, m + 0x59Cu) : 0.0f;
        float ramp[4] = {}; // velocity M+0x614..0x61C, turn rate M+0x630
        for (uint32_t i = 0; on && i < 4u; ++i)
            ramp[i] = loadF(rdram, m + (i < 3u ? 0x614u + 4u * i : 0x630u));
        g_wmPartyOrig(rdram, ctx, runtime);
        if ((craft == 1u || craft == 2u) && rdram[(m + 0x550u) & kRamMask] == craft)
        {
            wmCraftRamp(rdram, m, ramp);
            wmCraftTurn(rdram, m, yaw);
        }
        if (!odd)
            return;
        const uint32_t w = load32(rdram, m + 0x100Cu), g = load32(rdram, m + 0x56Cu);
        if (w == walk + 1u || w == walk - 1u)
            store32(rdram, m + 0x100Cu, walk);
        if (static_cast<int32_t>(grace) > 0 && g == grace - 1u)
            store32(rdram, m + 0x56Cu, grace);
    }

    void wmRest(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, PS2Runtime::RecompiledFunction orig,
                std::atomic<uint64_t> &runs, std::atomic<uint64_t> &rests)
    {
        const bool at60 = wmAt60(rdram);
        if (!g_wmOdd.load(std::memory_order_relaxed) || !at60)
        {
            if (at60)
                runs.fetch_add(1u, std::memory_order_relaxed);
            return orig(rdram, ctx, runtime);
        }
        rests.fetch_add(1u, std::memory_order_relaxed);
        ctx->pc = GPR_U32(ctx, 31); // skipped call: back to the caller
        if (g_wmRests.fetch_add(1u, std::memory_order_relaxed) == 0u)
            std::fprintf(stderr, "[field60] world map: enemy symbols at the 30-tick rate (first time)\n");
    }
    // The mover's step is the symbol's walk animation motion gathered since its last run (the animation runs every
    // tick in 0x679980), so on a run after a rest it moves two ticks' worth: the run's position change (+0x4BC8..4BD0,
    // and its copy +0x4BE0..4BE8 when the run wrote one) is halved.
    void wmSymbols(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const bool half = !g_wmOdd.load(std::memory_order_relaxed) && wmAt60(rdram);
        const uint32_t m = load32(rdram, kWmMgr);
        float pos[kWmSlots][3] = {};
        for (uint32_t k = 0; half && k < kWmSlots; ++k)
            for (uint32_t i = 0; i < 3u; ++i)
                pos[k][i] = loadF(rdram, m + k * kWmSlotSize + 0x4BC8u + 4u * i);
        wmRest(rdram, ctx, runtime, g_wmSymbolsOrig, g_wmSymRuns, g_wmSymRests);
        for (uint32_t k = 0; half && k < kWmSlots; ++k)
        {
            const uint32_t at = m + k * kWmSlotSize + 0x4BC8u;
            for (uint32_t i = 0; i < 3u; i += 2u) // x and z: y follows the ground
            {
                const float now = loadF(rdram, at + 4u * i);
                if (now == pos[k][i])
                    continue;
                const float mid = pos[k][i] + 0.5f * (now - pos[k][i]);
                storeF(rdram, at + 4u * i, mid);
                if (loadF(rdram, at + 0x18u + 4u * i) == now)
                    storeF(rdram, at + 0x18u + 4u * i, mid);
            }
        }
    }
    void wmSpawn(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) { wmRest(rdram, ctx, runtime, g_wmSpawnOrig, g_wmSpawnRuns, g_wmSpawnRests); }

    void wmContact(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const bool odd = g_wmOdd.load(std::memory_order_relaxed) && wmAt60(rdram);
        const uint32_t m = load32(rdram, kWmMgr);
        float cool[kWmSlots] = {};
        for (uint32_t k = 0; odd && k < kWmSlots; ++k)
            cool[k] = loadF(rdram, m + k * kWmSlotSize + 0x4C44u);
        g_wmContactOrig(rdram, ctx, runtime);
        for (uint32_t k = 0; odd && k < kWmSlots; ++k)
            if (cool[k] > 0.0f && loadF(rdram, m + k * kWmSlotSize + 0x4C44u) == cool[k] - 1.0f)
                storeF(rdram, m + k * kWmSlotSize + 0x4C44u, cool[k]);
    }

    bool bindWorldMap()
    {
        const bool turn = bindField(kWmTurn, &wmTurn, g_wmTurnOrig);
        const bool sym = bindField(kWmParty, &wmParty, g_wmPartyOrig) && bindField(kWmSymbols, &wmSymbols, g_wmSymbolsOrig) &&
                         bindField(kWmSpawn, &wmSpawn, g_wmSpawnOrig) && bindField(kWmContact, &wmContact, g_wmContactOrig);
        if (!sym)
            std::fprintf(stderr, "[field60] world map: enemy symbols NOT bound (FIELD table): they spawn and roam 2x at 60\n");
        return turn;
    }

    void velocity(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t actor = GPR_U32(ctx, 4);
        const bool entry = ctx->pc == kVelocity; // a resume inside the function (a state saved there) is left alone
        sub_0028EC00_0x28ec00(rdram, ctx, runtime);
        if (!entry || actor == 0u || !g_active.load(std::memory_order_relaxed) || !listed(load32(rdram, actor + 4u)))
            return;
        for (uint32_t i = 0; i < 3u; ++i)
            storeF(rdram, actor + 0x30u + 4u * i, 0.5f * loadF(rdram, actor + 0x30u + 4u * i));
        g_halved.fetch_add(1u, std::memory_order_relaxed);
    }

    // The party leader's walk / run pick (sub_0021C320, called from the player state update): |per-tick move +0x30..0x38|
    // under 14 picks walk (state 0x301, clip 4), from 14 up run (0x302, clip 5). The move is the stick times 10.032 times
    // the step (g_Sys+0x70: 2 at 30 ticks, 1 at 60), so at 60 a full-stick run (~20 at 30) fell under 14 and the leader
    // walked: the slow walk cycle (1.18 s against the run's 0.58 s) and half the footsteps (SE 50). At 60 the pick sees
    // the move scaled to 30 ticks (x 2 / step) and the real move is put back after, so walk and run switch at the same
    // stick as at 30. The only run-state setter by speed in the field (0x302 is set only here and in 0x21BC30, a reset);
    // NPCs get motions from scripts and the world map party picks run from the stick (> 0.9, FIELD 0x685FF0).
    constexpr uint32_t kWalkRun = TOA_A(0x21C320u);
    std::atomic<uint64_t> g_walkRunScaled{0};
    void walkRun(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t actor = GPR_U32(ctx, 4), sys = load32(rdram, kSysPtr);
        const float step = sys != 0u ? loadF(rdram, sys + 0x70u) : 2.0f;
        if (ctx->pc != kWalkRun || actor == 0u || !g_active.load(std::memory_order_relaxed) || !(step > 0.25f && step < 1.99f))
        {
            sub_0021C320_0x21c320(rdram, ctx, runtime);
            return;
        }
        const float k = 2.0f / step;
        float real[3], seen[3];
        for (uint32_t i = 0; i < 3u; ++i)
        {
            real[i] = loadF(rdram, actor + 0x30u + 4u * i);
            seen[i] = real[i] * k;
            storeF(rdram, actor + 0x30u + 4u * i, seen[i]);
        }
        sub_0021C320_0x21c320(rdram, ctx, runtime);
        for (uint32_t i = 0; i < 3u; ++i)
            if (loadF(rdram, actor + 0x30u + 4u * i) == seen[i]) // a value the state change wrote stays
                storeF(rdram, actor + 0x30u + 4u * i, real[i]);
        if (g_walkRunScaled.fetch_add(1u, std::memory_order_relaxed) == 0u)
            std::fprintf(stderr, "[field60] walk/run pick sees the 30-tick move at 60 (first time)\n");
    }

    // The leader's push-through (collision test sub_0028DDB0): while the leader (flag 0x20) keeps walking into a pushable
    // actor the global 0x5D7BC0 counts up once per blocked tick; at 30 (0x1E) the move goes through. At 60 ticks that is
    // 0.5 s instead of 1 s, so at 60 the game sees half of a host-side count (60 blocked ticks = 1 s go through).
    constexpr uint32_t kPushTest = TOA_A(0x28DDB0u), kPushCount = TOA_A(0x5D7BC0u);
    uint32_t g_pushTicks = 0u; // EE thread only
    void pushTest(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const bool entry = ctx->pc == kPushTest; // a resume inside the function (a state saved there) is left alone
        if (!entry || !g_active.load(std::memory_order_relaxed))
        {
            sub_0028DDB0_0x28ddb0(rdram, ctx, runtime);
            if (entry)
                g_pushTicks = load32(rdram, kPushCount) * 2u;
            return;
        }
        const uint32_t before = load32(rdram, kPushCount);
        if (before != g_pushTicks / 2u)
            g_pushTicks = before * 2u; // the counter was set elsewhere (a state load, a 30-tick stretch)
        sub_0028DDB0_0x28ddb0(rdram, ctx, runtime);
        const uint32_t after = load32(rdram, kPushCount);
        if (after == before + 1u)
        {
            ++g_pushTicks;
            store32(rdram, kPushCount, g_pushTicks / 2u);
        }
        else if (after != before)
            g_pushTicks = after * 2u; // a reset (0) or a change this hook does not know
    }

    std::vector<uint32_t> parseList(const char *text)
    {
        std::vector<uint32_t> out;
        std::string s = text ? text : "";
        size_t at = 0u;
        while (at < s.size())
        {
            size_t end = s.find(',', at);
            if (end == std::string::npos)
                end = s.size();
            const std::string item = s.substr(at, end - at);
            char *stop = nullptr;
            const unsigned long v = std::strtoul(item.c_str(), &stop, 16);
            if (!item.empty() && stop && *stop == '\0' && v != 0ul && v <= 0xFFFFFFFFul)
                out.push_back(static_cast<uint32_t>(v));
            else if (!item.empty())
                std::fprintf(stderr, "[field60] PS2X_FIELD_60_HALVE: '%s' is not a hex vptr, ignored\n", item.c_str());
            at = end + 1u;
        }
        return out;
    }
} // namespace

void installTrace(PS2Runtime &runtime)
{
    for (uint32_t a : parseList(std::getenv("PS2X_FIELD_60_TRACE")))
    {
        if (g_traceN >= kTraceMax || a == kTiming || a == kIntegrator || a == kVelocity)
            continue;
        g_traceAddr[g_traceN] = a;
        g_traceOrig[g_traceN] = runtime.lookupFunction(a);
        if (g_traceOrig[g_traceN] && runtime.replaceFunction(a, kTraced[g_traceN]))
            ++g_traceN;
    }
    if (const char *w = std::getenv("PS2X_FIELD_60_TRACE_WINDOW"))
    {
        const unsigned long v = std::strtoul(w, nullptr, 10);
        if (v >= 30ul && v <= 6000ul)
            g_traceWindow = static_cast<uint32_t>(v);
    }
    if (g_traceN > 0)
        std::fprintf(stderr, "[field60] trace: %d function(s), calls per %u vblanks\n", g_traceN, g_traceWindow);
}

void setLearnFile(const std::filesystem::path &path)
{
    g_learnFile = path;
    g_exeId = learn::exeIdentity();
}

bool sceneOn() { return g_scene; }
bool at60() { return g_active.load(std::memory_order_relaxed); }

void install(PS2Runtime &runtime)
{
    const char *value = std::getenv("PS2X_FIELD_60");
    installTrace(runtime);
    if (const char *c = std::getenv("PS2X_FIELD_60_COUNT"); c && std::string_view(c) == "1")
        g_npcCount = true;
    if ((g_traceN > 0 || g_npcCount) && (!value || std::string_view(value) == "0"))
    {
        g_level = 0; // test only: the wrappers count, the field stays at 30
        runtime.replaceFunction(kTiming, &timing);
        if (g_npcCount)
            runtime.replaceFunction(kIntegrator, &integrator);
        if (g_npcCount)
            std::fprintf(stderr, "[field60] count only (PS2X_FIELD_60_COUNT=1, knob off): oCNpc updates that move per 600 field frames\n");
        return;
    }
    if (!value)
        return;
    const std::string_view v(value);
    g_level = v == "1" ? 1 : v == "2" ? 2 : 0;
    if (g_level == 0)
    {
        if (!v.empty() && v != "0")
            std::fprintf(stderr, "[field60] PS2X_FIELD_60=%s: not 0, 1 or 2, off\n", value);
        runtime.replaceFunction(kTiming, &offPutBack); // a state saved at 60 loaded at off (GitHub issue 25)
        return;
    }
    // Default halve list from the field60-1208 audit (per-call movers measured 2x at 60): oCNpc (vtable 0x5D0BD0,
    // shared by its 5 classes). PS2X_FIELD_60_HALVE replaces it (hex list; "none" = empty).
    if (const char *h = std::getenv("PS2X_FIELD_60_HALVE"))
        g_halve = std::string_view(h) == "none" ? std::vector<uint32_t>{} : parseList(h);
    else
        g_halve = {TOA_A(0x5D0BD0u)};
    if (const char *g = std::getenv("PS2X_FIELD_60_GUARD"); g && std::string_view(g) == "0")
        g_guard = false;
    if (const char *g = std::getenv("PS2X_FIELD_60_GUARD_AUDIO"); g && std::string_view(g) == "0")
        g_guardAudio = false;
    if (const char *e = std::getenv("PS2X_FIELD_60_ENTRY"); e && std::string_view(e) == "0")
    {
        g_entryFast = false;
        std::fprintf(stderr, "[field60] entry: old (60 + 60 ticks at 30 on every entry; PS2X_FIELD_60_ENTRY=0)\n");
    }
    if (const char *g = std::getenv("PS2X_FIELD_60_GUARD_DIAG"); g && std::string_view(g) == "1")
    {
        g_diag = true;
        std::fprintf(stderr, "[field60] guard window lines on (PS2X_FIELD_60_GUARD_DIAG=1)\n");
    }
    if (const char *g = std::getenv("PS2X_FIELD_60_GUARD_ROOM"); g && std::string_view(g) == "0")
        g_guardRoom = false;
    if (const char *r = std::getenv("PS2X_FRAME_RATE"); r && *r && std::strtol(r, nullptr, 10) != 60) // above 60 (or unlocked): not measured there, as before
        g_guardRoom = false;
    std::fputs(g_guardRoom ? "[field60] guard: a short break of the sound with room to spare waits one more window (PS2X_FIELD_60_GUARD_ROOM=1, at 60 only)\n"
                           : "[field60] guard: a break of the sound falls back at once (PS2X_FIELD_60_GUARD_ROOM=0)\n", stderr);
    if (g_guard)
        std::fprintf(stderr, "[field60] guard: quick retry, %.0f s after a fall-back, doubled up to %.0f s on a fall within %.0f s of a step up, %.0f s at 60 resets it\n",
                     rules::kQuickS, rules::kQuickMaxS, rules::kSoonS, rules::kSoonS);
    if (const char *g = std::getenv("PS2X_FIELD_60_TRY_ROOM"); g && *g)
    {
        const double v = std::atof(g);
        g_roomMax = v >= 0.1 && v <= 100.0 ? v : rules::kRoomMax;
        std::fprintf(stderr, "[field60] try room limit %.2f (PS2X_FIELD_60_TRY_ROOM, test)\n", g_roomMax);
    }
    if (const char *g = std::getenv("PS2X_FIELD_60_GUARD_ALT"); g && *g)
    {
        const double sec = std::strtod(g, nullptr);
        if (sec >= 5.0 && sec <= 120.0 && g_guard)
        {
            g_altS = sec;
            std::fprintf(stderr, "[field60] guard test: the field alternates 30 / 60 every %.0f s (PS2X_FIELD_60_GUARD_ALT): no guard decision, no learning\n", sec);
        }
        else
            std::fprintf(stderr, "[field60] PS2X_FIELD_60_GUARD_ALT=%s: not 5..120 s with the guard on, ignored\n", g);
    }
    if (const char *g = std::getenv("PS2X_FIELD_60_GUARD_MS"))
    {
        const double ms = std::strtod(g, nullptr);
        if (ms >= 1.0 && ms <= 100.0)
            g_limitMs = ms;
        else
            std::fprintf(stderr, "[field60] PS2X_FIELD_60_GUARD_MS=%s: not 1..100, %.1f kept\n", g, g_limitMs);
    }
    const bool t = runtime.replaceFunction(kTiming, &timing);
    if (g_guard)
    {
        // l26: the present rate's class and the learned ratio. Off (in memory only, from 1.0): PS2X_FIELD_60_LEARN=0 or
        // PS2X_MTVU=0 (the gates' --det: a run never depends on an earlier one), or no data folder from main.
        const char *rate = std::getenv("PS2X_FRAME_RATE");
        const double hz = rate && *rate ? std::strtod(rate, nullptr) : 60.0;
        g_class = learn::rateClass(hz);
        const char *lv = std::getenv("PS2X_FIELD_60_LEARN");
        const char *mtvu = std::getenv("PS2X_MTVU");
        const char *off = g_altS > 0.0 ? "PS2X_FIELD_60_GUARD_ALT test"
                          : lv && std::string_view(lv) == "0" ? "PS2X_FIELD_60_LEARN=0"
                          : mtvu && std::string_view(mtvu) == "0" ? "PS2X_MTVU=0, the gates' --det"
                          : g_learnFile.empty() ? "no data folder" : nullptr;
        if (off)
        {
            g_learn = learn::State{};
            std::fprintf(stderr, "[field60] learn: off (%s): ratio from 1.00 this session only, %s\n", off, learn::className(g_class));
        }
        else
        {
            std::string why;
            g_learn = learn::load(g_learnFile, g_exeId, why);
            learn::startSession(g_learn);
            g_writer = new learn::Writer(g_learnFile); // never freed: its thread may still write at the process end
            std::fprintf(stderr, "[field60] learn: %s, %s, session %u, ratio %.2f (%s; %u fall-back(s) learned), %zu map(s) kept at 30, IOP join %.2f ms for an unmeasured map (%zu map(s) known), CPU ratio %.2f for an unmeasured map\n",
                         g_learnFile.filename().string().c_str(), why.c_str(), g_learn.session, ratioNow(),
                         learn::className(g_class), g_learn.falls[g_class], g_learn.locks.size(), g_learn.joinDef, g_learn.maps.size(), g_learn.cpuDef);
            learnSave();
        }
        g_kickOrig = runtime.lookupFunction(kKickWait);
        if (!g_kickOrig || !runtime.replaceFunction(kKickWait, &kickWait))
            std::fprintf(stderr, "[field60] guard: frame-kick wait 0x%x not bound: no late-stage split\n", kKickWait);
    }
    const bool w = g_level >= 2 && bindWorldMap();
    if (g_level >= 2 && !w)
        std::fprintf(stderr, "[field60] world map: party move NOT bound (FIELD table slot 0x%x): the party moves 2x at 60\n", kWmTurn);
    const bool i = runtime.replaceFunction(kIntegrator, &integrator) && runtime.replaceFunction(kVelocity, &velocity);
    if (!runtime.replaceFunction(kPushTest, &pushTest))
        std::fprintf(stderr, "[field60] push-through test 0x%x NOT bound: walking into an NPC goes through after 0.5 s at 60\n", kPushTest);
    if (!runtime.replaceFunction(kWalkRun, &walkRun))
        std::fprintf(stderr, "[field60] walk/run pick 0x%x NOT bound: the leader walks at full stick at 60\n", kWalkRun);
    const auto hook = [&](uint32_t address, PS2Runtime::RecompiledFunction fn, PS2Runtime::RecompiledFunction &orig, const char *what)
    {
        orig = runtime.lookupFunction(address);
        if (!orig || !runtime.replaceFunction(address, fn))
            std::fprintf(stderr, "[field60] %s 0x%x NOT bound: it runs too fast at 60\n", what, address);
    };
    hook(kAdvance, &advance, g_advanceOrig, "clip blending");
    hook(kParticleMake, &particleMake, g_particleMakeOrig, "effect particles");
    hook(kParticleTick, &particleTick, g_particleTickOrig, "effect particle steps");
    hook(kEffects, &effects, g_effectsOrig, "effect manager");
    hook(kPictureMake, &pictureMake, g_pictureMakeOrig, "picture fade set-up");
    hook(kPictureTick, &pictureTick, g_pictureTickOrig, "picture fade");
    std::fprintf(stderr, "[field60] on: %s at 60 game ticks, %zu actor class(es) with halved per-call moves, guard %s (%.1f ms)%s%s\n",
                 g_level >= 2 ? "towns, dungeons and the world map" : "towns and dungeons", g_halve.size(), g_guard ? "on" : "off", g_limitMs,
                 t ? "" : " (timing NOT bound: off)", i ? "" : " (integrator NOT bound)");
    if (g_guard && g_altS <= 0.0)
        std::fprintf(stderr, "[field60] talk settle on: a talk / scene flag change at 60 settles %d frames (at most once per %d field frames)\n", kStepSettle, rules::kSceneGap);
}
} // namespace toa::field60
