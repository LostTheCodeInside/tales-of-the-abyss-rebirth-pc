#include "field60.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_audio.h"
#include "ps2x/iop/iop_subsystem.h"

#include <algorithm>
#include <array>
#include <atomic>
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
    constexpr uint32_t kTiming = 0x32E140u;     // Sys_UpdateFrameTiming
    constexpr uint32_t kIntegrator = 0x28FED0u; // the NPC position integrator (census only)
    constexpr uint32_t kVelocity = 0x28EC00u;   // oCNpc slot 19: sets the per-call move +0x30..0x38
    constexpr uint32_t kSysPtr = 0x5D802Cu;     // g_Sys
    constexpr uint32_t kCurrentMap = 0x5D7AE0u; // the field's current map (src/fast_load.cpp)
    constexpr uint32_t kKickWait = 0x1A4430u; // the function that holds the EE's frame-kick wait (ee_idle_loops)
    constexpr uint32_t kGamePtr = 0x5D7808u;    // g_Game: +0x3AC mode word
    constexpr uint32_t kCount30 = 0x5D8074u;    // 30 / (n+1)
    constexpr uint32_t kCount8 = 0x5D8070u;     // 8 / (n+1)

    int g_level = 0; // 1 = mode 6, 2 = modes 6 and 9
    std::vector<uint32_t> g_halve;
    std::atomic<bool> g_active{false}; // the last timing call ran the field at 60
    std::atomic<uint64_t> g_remaps{0}, g_halved{0}, g_integrated{0}, g_integratedActive{0};
    // Test only (PS2X_FIELD_60_COUNT=1, also with the knob off): per 600 field frames, the share of oCNpc (0x5D0BD0)
    // updates whose integrator changed the position (walking vs standing), so the PC can compare the NPC pause share at 60 and 30.
    constexpr uint32_t kNpcClass = 0x5D0BD0u;
    bool g_npcCount = false;
    std::atomic<uint64_t> g_npcCalls{0}, g_npcMoving{0};
    std::unordered_map<uint32_t, std::array<uint8_t, 12>> g_lastPos; // oCNpc position at its last update (g_seenLock)

    using Clock = std::chrono::steady_clock;
    constexpr uint32_t kFrameReturn = 0x11A288u; // Game_Frame's call of the timing function
    bool g_guard = true;
    double g_limitMs = 20.8;      // a frame period over this missed its vblank (1.25 x 16.68 ms)
    constexpr int kLateMax = 6;   // more late frames than this in a 60-frame window: fall back
    // A window whose mean game frame is over 17 ms runs under ~98 % of real time: the sound queue then drains even with few
    // frames over the late limit (PC 1208d: world map / engeve / sai fell back at means 17.9-21.2 ms after 1-3 s of
    // underruns). Such a window is too slow too.
    constexpr double kMeanMax = 17.0;
    // Rule a (l22): a dip on the VU / GS side (PC 1208f manor: EE CPU flat, wall 19.25 ms) drains the ~60 ms sound queue in
    // ~0.4 s, before a 60-frame window ends. A 20-frame sub-window with a mean over kMeanMax, or 3 frames in a row over the
    // late limit, ends the window early and is judged as too slow at once.
    constexpr int kSubFrames = 20, kConsecLate = 3;
    constexpr double kSubMeanMax = 18.5; // l24: a 20-frame mean over 17 ms is ordinary noise (PC 1208g: one 33 ms frame adds 0.8)
    double g_subSum = 0.0;
    int g_subN = 0, g_consec = 0;
    // At 30 one game frame is one tick of game work: the hold's mean EE work per frame predicts the 60-tick frame. A retry
    // waits (the hold goes on) while that is over 15.5 ms, so a map that cannot hold 60 is not retried into a sound cut.
    constexpr double kRetryWorkMax = 15.5;
    // The calling (EE) thread's CPU time in ms: the hold's EE work per tick at 30 is the CPU time over the window / ticks
    // (wall time minus the frame-kick wait would count the 30-tick idle as work).
    double threadCpuMs()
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
    // l26: the EE's whole wait on the IOP join (spin and sleeps), ms since start. Read at 60 only: at 30 the EE's idle
    // field is spent in the same join, so the 30-tick measure cannot tell real wait from idle.
    double joinWaitMs() { return static_cast<double>(ps2x::iop::IopSubsystem::eeJoinWaitNs()) / 1e6; }
    double g_holdSpin0 = 0.0, g_holdSpinMs = 0.0;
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
    // map keeps that map at 30 until the next map (one log line).
    constexpr double kHoldFirst = 15.0, kHoldMax = 120.0;
    constexpr int kFallsPerMap = 2;
    uint32_t g_map = 0xFFFFFFFFu;
    int g_mapFalls = 0;
    bool g_mapLocked = false;
    // Late stage: wall time the EE spends in the frame-kick wait (sub_001A4430) per frame; the rest of the frame period
    // is EE work. A window whose mean EE work alone is over the 60-tick frame period (16.67 ms) is "EE" (no wait could
    // make it fit); else the wait made it late: "GS / present". (Compared with the 20.8 ms late limit before: a mean of
    // 19.7 ms EE work with no wait was labelled "GS / present".)
    constexpr double kFrame60Ms = 1000.0 / 60.0;
    std::atomic<uint64_t> g_kickWaitUs{0};
    double g_waitSumMs = 0.0;
    uint64_t g_falls = 0u;
    std::mutex g_seenLock;
    std::unordered_set<uint32_t> g_seen;
    bool g_guardAudio = true;
    bool g_audArmed = false;            // a window's audio is judged only after one whole window at 60 (not across a load)
    ps2_audio::HealthSnapshot g_aud0{}; // the audio totals at the current window's start
    constexpr uint64_t kSteerMax = 2400u; // 50 ms of pitched-down frames in a window
    constexpr double kAudioSpeedMin = 0.97;
    uint64_t g_audioFalls = 0u;

    // Why the last window's sound broke ("" = fine), and the window's totals start over.
    std::string audioVerdict()
    {
        const ps2_audio::HealthSnapshot h = ps2_audio::health();
        const ps2_audio::HealthSnapshot a = g_aud0;
        g_aud0 = h;
        const bool armed = g_audArmed;
        g_audArmed = true;
        if (!g_guardAudio || !armed)
            return {};
        char why[160];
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
    bool guardTick(bool field, uint32_t map)
    {
        const Clock::time_point now = Clock::now();
        const bool had = g_last != Clock::time_point{};
        const double ms = had ? std::chrono::duration<double, std::milli>(now - g_last).count() : 0.0;
        const double waitMs = static_cast<double>(g_kickWaitUs.exchange(0u, std::memory_order_relaxed)) / 1000.0;
        g_last = now;
        g_periodMs = ms;
        if (ms > 250.0 || (g_guard && field && map != g_map))
            g_periodSkip = 60; // a state load or a map change: its hitch is not a field frame
        if (!g_guard)
            return true;
        if (field && map != g_map)
        {
            if (g_mapLocked)
                std::fprintf(stderr, "[field60] guard: new map %u, 60 allowed again\n", map);
            g_map = map;
            g_mapFalls = 0;
            g_mapLocked = false;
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
            if (const auto kept = g_learn.locks.find(map); kept != g_learn.locks.end())
            {
                g_mapLocked = true; // kept at 30 by an earlier visit: no entry window, no step up, no hitch
                std::fprintf(stderr, "[field60] guard: map %u stays at 30 (kept in session %u, now %u; steps up again from session %u)\n", map, kept->second,
                             g_learn.session, kept->second + learn::kLockSessions);
            }
        }
        const bool enter = field && had && (!g_guardWasField || map != g_entryMap);
        g_guardWasField = field;
        if (enter && !g_mapLocked)
        {
            g_entryMap = map;
            g_entry = true;
            g_fallback = true;
            g_holdUntil = now;
            g_holdWorkMs = 0.0;
            g_holdN = 0;
            g_retryNoted = false;
        }
        if (g_mapLocked)
            return false;
        if (g_fallback)
        {
            if (!field || !had || ms > 1000.0) // a load or a non-field frame: the window starts again
            {
                g_holdN = 0;
                g_holdWorkMs = 0.0;
                g_holdSpinMs = 0.0;
            }
            else if (g_holdN++ == 0)
            {
                g_holdCpu0 = eeWorkMs(); // this frame starts the window: CPU without the IOP join spin over the next ticks
                g_holdSpin0 = joinSpinMs();
            }
            else
            {
                g_holdWorkMs = eeWorkMs() - g_holdCpu0;
                g_holdSpinMs = joinSpinMs() - g_holdSpin0;
            }
            if (now < g_holdUntil || g_holdN < 60) // no full window at 30 yet: no prediction, no step up
                return false;
            const double holdCpu = g_holdN >= 60 ? g_holdWorkMs / (g_holdN - 1) : 0.0;
            const double holdSpin = g_holdN >= 60 ? g_holdSpinMs / (g_holdN - 1) : 0.0;
            bool joinKnown = false;
            const double holdJoin = learn::joinFor(g_learn, map, joinKnown); // measured at 60 on this map, else the default
            const double holdBase = holdCpu + holdJoin;      // the 60-tick frame's EE need: its CPU and its IOP join wait
            const double holdWork = holdBase * ratioFor(map); // the predicted 60-tick EE work on this machine
            if (holdWork > kRetryWorkMax)
            {
                if (!g_retryNoted && g_entry)
                {
                    ++g_entryHeld;
                    std::fprintf(stderr, "[field60] guard: entry held at 30 (map %u, EE work at 30 %.2f ms per tick, over %.1f; (CPU %.2f + IOP join %.2f %s) x ratio %.2f (%s), IOP join spin %.2f left out), entry hold #%llu\n", map,
                                 holdWork, kRetryWorkMax, holdCpu, holdJoin, joinKnown ? "measured" : "default", ratioFor(map), learn::className(g_class), holdSpin, static_cast<unsigned long long>(g_entryHeld));
                }
                else if (!g_retryNoted)
                    std::fprintf(stderr, "[field60] guard: retry waits (map %u, EE work at 30 %.2f ms per tick, over %.1f; (CPU %.2f + IOP join %.2f %s) x ratio %.2f (%s), IOP join spin %.2f left out)\n", map, holdWork,
                                 kRetryWorkMax, holdCpu, holdJoin, joinKnown ? "measured" : "default", ratioFor(map), learn::className(g_class), holdSpin);
                g_retryNoted = true;
                g_holdWorkMs = 0.0;
                g_holdN = 0;
                g_holdUntil = now + std::chrono::seconds(5);
                return false;
            }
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
            if (g_entry)
            {
                g_entry = false;
                std::fprintf(stderr, "[field60] guard: entry steps up to 60 (map %u, EE work at 30 %.2f ms per tick; (CPU %.2f + IOP join %.2f %s) x ratio %.2f (%s), IOP join spin %.2f left out)\n", map, holdWork, holdCpu,
                             holdJoin, joinKnown ? "measured" : "default", ratioFor(map), learn::className(g_class), holdSpin);
                return true;
            }
            g_retryAt = now;
            std::fprintf(stderr, "[field60] guard: retry 60 after a %.0f s hold (map %u, EE work at 30 %.2f ms per tick; (CPU %.2f + IOP join %.2f %s) x ratio %.2f (%s), IOP join spin %.2f left out)\n", g_holdS, map,
                         holdWork, holdCpu, holdJoin, joinKnown ? "measured" : "default", ratioFor(map), learn::className(g_class), holdSpin);
            return true;
        }
        if (!field || !had)
        {
            g_sumMs = 0.0;
            g_waitSumMs = 0.0;
            g_count = 0;
            g_late = 0;
            g_audArmed = false;
            return !field; // the very first field frame waits for its entry window too (no 60-tick frame in a load)
        }
        if (g_count == 0 && !g_audArmed)
            g_aud0 = ps2_audio::health(); // the first window's start: judged from the next window on
        if (g_count == 0)
        {
            g_winCpu0 = eeWorkMs();
            g_winJoin0 = joinWaitMs();
            g_subSum = 0.0;
            g_subN = 0;
            g_consec = 0;
        }
        g_sumMs += ms < 100.0 ? ms : 100.0;
        g_waitSumMs += waitMs < 100.0 ? waitMs : 100.0;
        if (ms > g_limitMs)
            ++g_late;
        g_consec = ms > g_limitMs ? g_consec + 1 : 0;
        g_subSum += ms < 100.0 ? ms : 100.0;
        const char *early = nullptr;
        if (g_consec >= kConsecLate)
            early = "3 late in a row";
        if (++g_subN >= kSubFrames)
        {
            if (g_subSum / g_subN > kSubMeanMax)
                early = "20-frame mean";
            g_subSum = 0.0;
            g_subN = 0;
        }
        if (++g_count < 60 && !early)
            return true;
        const int frames = g_count;
        const double mean = g_sumMs / g_count;
        const double waitMean = g_waitSumMs / g_count;
        const int late = g_late;
        g_sumMs = 0.0;
        g_waitSumMs = 0.0;
        g_count = 0;
        g_late = 0;
        const double cpu60 = (eeWorkMs() - g_winCpu0) / frames;
        const double join60 = (joinWaitMs() - g_winJoin0) / frames;
        const std::string audio = audioVerdict();
        const bool slowMean = mean > kMeanMax || early != nullptr;
        if (late <= kLateMax && !slowMean && audio.empty())
        {
            if (g_retryAt != Clock::time_point{} && now - g_retryAt > std::chrono::seconds(60))
                g_holdS = kHoldFirst; // stable for a minute: the next fall-back starts from the first hold again
            // A good 60 window: a lower real ratio than the learned one pulls it down a little (a lighter load, a faster PC).
            if (g_stepPred > 0.5)
            {
                const bool fresh = learn::learnJoin(g_learn, map, join60); // a new map / first 60 window this session: save now
                if (g_stepCpu + join60 > 0.5)
                    learn::learnGood(g_learn, g_class, map, (mean - waitMean) / (g_stepCpu + join60));
                if (fresh || ++g_goodSinceSave >= 30 || std::fabs(ratioNow() - g_savedRatio) >= 0.05) // ~30 s, or a real move
                    learnSave();
            }
            return true;
        }
        const bool soon = g_retryAt != Clock::time_point{} && now - g_retryAt < std::chrono::seconds(60);
        g_holdS = soon ? (g_holdS * 2.0 > kHoldMax ? kHoldMax : g_holdS * 2.0) : kHoldFirst;
        const double work = mean - waitMean;
        const bool lock = ++g_mapFalls >= kFallsPerMap;
        if (g_stepPred > 0.5 && (late > kLateMax || slowMean) && work > kFrame60Ms)
        {
            // Every fall-back for the EE's work teaches the ratio (an early one, a few frames only, by half as much); one
            // for the GS / present (the EE's work fits the frame) or the sound teaches nothing.
            const double before = ratioFor(map);
            bool known0 = false;
            const bool measured = frames >= 20; // 20+ frames: its join is a measure (3 late frames alone are a stall)
            if (measured)
                learn::learnJoin(g_learn, map, join60);
            const double base = g_stepCpu + (measured ? join60 : learn::joinFor(g_learn, map, known0));
            const double observed = base > 0.5 ? work / base : learn::kRatioMax; // no prediction under it: the largest
            const bool shortWindow = early != nullptr && frames < 20; // a few late frames may be one stall: half weight
            learn::learnFall(g_learn, g_class, map, observed, shortWindow);
            std::fprintf(stderr, "[field60] learn: map %u, prediction %.2f ms, real EE work %.2f ms (x%.2f) -> ratio %.2f -> %.2f (%s; class %.2f)%s; real EE CPU %.2f + IOP join %.2f, IOP join for this map %.2f; stepped up at %.2f\n",
                         map, base, work, observed, before, ratioFor(map), learn::className(g_class), ratioNow(), shortWindow ? ", short window: half weight" : "", cpu60, join60,
                         learn::joinFor(g_learn, map, known0), g_stepPred);
        }
        if (lock)
        {
            learn::lock(g_learn, map);
            std::fprintf(stderr, "[field60] learn: map %u kept at 30 for this and the next %u session(s)\n", map, learn::kLockSessions - 1u);
        }
        learnSave();
        g_stepPred = 0.0;
        g_goodSinceSave = 0;
        g_fallback = true;
        g_holdWorkMs = 0.0;
        g_holdN = 0;
        g_holdUntil = now + std::chrono::milliseconds(static_cast<int64_t>(g_holdS * 1000.0));
        ++g_falls;
        if (!audio.empty())
            ++g_audioFalls;
        std::fprintf(stderr, "[field60] guard: fall back to 30 (%d of %d frames over %.1f ms, mean %.2f ms: EE work %.2f, kick wait %.2f, EE CPU %.2f; late: %s), %s, fall-back #%llu%s\n",
                     late, frames, g_limitMs, mean, work, waitMean, cpu60,
                     late > kLateMax || slowMean ? (work > kFrame60Ms ? "EE" : "GS / present") : ("audio: " + audio).c_str(),
                     lock ? "this map stays at 30" : (std::string("hold ") + std::to_string(static_cast<int>(g_holdS)) + " s").c_str(),
                     static_cast<unsigned long long>(g_falls), early ? (std::string(" (early: ") + early + ")").c_str() : "");
        if (lock)
            g_mapLocked = true;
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
        g_kickOrig(rdram, ctx, runtime);
        g_kickWaitUs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t0).count()),
                               std::memory_order_relaxed);
    }

    void timing(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        bool active = false;
        const uint32_t sys = load32(rdram, kSysPtr);
        const bool field = ctx->pc == kTiming && sys != 0u && fieldMode(rdram);
        static bool allow = true;
        if (ctx->pc == kTiming && GPR_U32(ctx, 31) == kFrameReturn)
        {
            allow = guardTick(field, load32(rdram, kCurrentMap));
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
        g_active.store(active, std::memory_order_relaxed);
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
    constexpr uint32_t kWmTurn = 0x6BC100u, kWmMoveReturn = 0x6885E4u;
    PS2Runtime::RecompiledFunction g_wmTurnOrig = nullptr;
    std::atomic<uint64_t> g_wmHalved{0};
    void wmTurn(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t out = GPR_U32(ctx, 4);
        const bool site = ctx->pc == kWmTurn && GPR_U32(ctx, 31) == kWmMoveReturn;
        g_wmTurnOrig(rdram, ctx, runtime);
        if (!site || out == 0u || !g_active.load(std::memory_order_relaxed) || gameMode(rdram) != 9u)
            return;
        for (uint32_t i = 0; i < 3u; ++i)
            storeF(rdram, out + 4u * i, 0.5f * loadF(rdram, out + 4u * i));
        if (g_wmHalved.fetch_add(1u, std::memory_order_relaxed) == 0u)
            std::fprintf(stderr, "[field60] world map: party step halved at 60 (first time)\n");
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
    constexpr uint32_t kWmParty = 0x685FF0u, kWmSymbols = 0x69DFA0u, kWmSpawn = 0x6A0A40u, kWmContact = 0x679980u;
    constexpr uint32_t kWmMgr = 0x5D9008u, kWmSlots = 5u, kWmSlotSize = 0xCF0u;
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
        g_wmPartyOrig(rdram, ctx, runtime);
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
    constexpr uint32_t kWalkRun = 0x21C320u;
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
    constexpr uint32_t kPushTest = 0x28DDB0u, kPushCount = 0x5D7BC0u;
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
        return;
    }
    // Default halve list from the field60-1208 audit (per-call movers measured 2x at 60): oCNpc (vtable 0x5D0BD0,
    // shared by its 5 classes). PS2X_FIELD_60_HALVE replaces it (hex list; "none" = empty).
    if (const char *h = std::getenv("PS2X_FIELD_60_HALVE"))
        g_halve = std::string_view(h) == "none" ? std::vector<uint32_t>{} : parseList(h);
    else
        g_halve = {0x5D0BD0u};
    if (const char *g = std::getenv("PS2X_FIELD_60_GUARD"); g && std::string_view(g) == "0")
        g_guard = false;
    if (const char *g = std::getenv("PS2X_FIELD_60_GUARD_AUDIO"); g && std::string_view(g) == "0")
        g_guardAudio = false;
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
        const char *off = lv && std::string_view(lv) == "0" ? "PS2X_FIELD_60_LEARN=0"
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
            std::fprintf(stderr, "[field60] learn: %s, %s, session %u, ratio %.2f (%s; %u fall-back(s) learned), %zu map(s) kept at 30, IOP join %.2f ms for an unmeasured map (%zu map(s) known)\n",
                         g_learnFile.filename().string().c_str(), why.c_str(), g_learn.session, ratioNow(),
                         learn::className(g_class), g_learn.falls[g_class], g_learn.locks.size(), g_learn.joinDef, g_learn.maps.size());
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
    std::fprintf(stderr, "[field60] on: %s at 60 game ticks, %zu actor class(es) with halved per-call moves, guard %s (%.1f ms)%s%s\n",
                 g_level >= 2 ? "towns, dungeons and the world map" : "towns and dungeons", g_halve.size(), g_guard ? "on" : "off", g_limitMs,
                 t ? "" : " (timing NOT bound: off)", i ? "" : " (integrator NOT bound)");
}
} // namespace toa::field60
