// field60 load guard (l28): the judgment of one 60-frame window at 60 ticks, pure (no clock, no I/O), so a unit test can
// feed it window sequences. A late window (frames that missed their vblank, or a mean over 17 ms: the visible symptom)
// counts toward a fall-back only when sustained: kSustainLate late windows within the last kSustainSpan (PC
// guard-fix-1212: one late window in the warehouse, EE need 14.3 ms while forced 60 holds 100 %, held the map at 30). A
// real consequence falls back at once: the sound (an underrun / missing frames / a time-stretch start), kHitchMax frames
// over two vblanks in one window, or a stall (3 frames in a row over twice the late limit; teaches nothing). The stage is
// judged by the EE's need (CPU without the IOP join spin + IOP join wait per frame), not the frame's wall time, which
// also holds GS / VU blocking.
// l29 warm-up (PC guard-fix-1212 l28: the first visit right after a state load ran CPU 17-18 ms per tick for ~20-25 s,
// a returning session ~4-6 s, then ~13): for kWarmUpS after a state load or a map entry only an underrun or a stall falls
// back (or kWarmSlowWindows slow windows in a row, slowwarm-1222), and nothing else in the warm-up teaches, counts toward a lock or toward the sustained
// history.
// l30 (PC l29: Engeve, GS-bound, bounced 4 times on "warm-up: teaches nothing" with 20-28 of 60 frames late and the sound
// at speed 0.79-0.94): the warm-up shields only EE-late / mildly slow windows and only the first underrun fall-back of a
// visit. A GS-bound signal (the stage GS / present and >= 1/3 of the frames late, or the 2nd window of the visit with the
// sound under speed 0.9) is judged as outside the warm-up, and a confirmed fall-back with that signal keeps the map at 30
// at once (lockNow), so a GS-bound map settles after one bounce.
#pragma once
#include <bit>
#include <cstdint>

namespace toa::field60::rules
{
constexpr int kLateMax = 6;        // more late frames than this in a 60-frame window: a late window
// The game thread's work a tick, measured at 30, under which a map steps up to 60. A map that never ran at 60 here is a
// probe. One that did waits until there is more room, so that it does not bounce. The world map ran at 60 above that mark
// (16.5 ms seen at 30, 14.1 to 14.8 at 60: half of its wait for the sound processor falls away), and then stayed at 30 for
// good after one fall; two falls park it all the same.
constexpr double kProbeMax = 17.0, kRetryWorkMax = 15.5, kRetryWorldMax = 16.8;
constexpr uint32_t kWorldMap = 8000u;
constexpr double stepUpLimit(bool ranAt60, uint32_t map) { return !ranAt60 ? kProbeMax : map == kWorldMap ? kRetryWorldMax : kRetryWorkMax; }
constexpr double kMeanMax = 17.0;  // a mean frame over this runs under ~98 % of real time: a late window
constexpr int kSustainLate = 2, kSustainSpan = 4;
constexpr int kHitchMax = 3;       // frames over kHitchMs in one window: visible double frames
constexpr double kHitchMs = 34.0;
constexpr double kFrame60Ms = 1000.0 / 60.0;
constexpr double kWarmUpS = 30.0;
constexpr double kGsSlowSpeed = 0.9; // the sound's speed under this in a GS / present-late window: a GS-bound signal
constexpr int kGsSlowWindows = 2;
// f60-flower-1220 (GitHub #20, flower field on a laptop RTX 3070): where the GPU time is known, a window is GS-bound only
// when the GPU (picture + present per tick) was busy for at least this much of a 60-tick frame. PC f60pace-1220 P0 r2:
// Engeve parked in the warm-up on a window with 20 of 60 late, sound 0.934 and the GPU at 13.7 ms; the EE thread was at
// 16.6 ms (IOP join spin in it), so the late frames were the EE's, labelled GS / present. A fast GPU never reaches this.
constexpr double kGsGpuMinMs = 0.85 * (1000.0 / 60.0);

struct Window
{
    int frames = 60, late = 0, hitches = 0;
    double mean = 16.68, cpu = 0.0, join = 0.0; // cpu / join: per frame, ms
    bool stall = false, audio = false;
    bool warm = false, underrun = false; // l29: inside the warm-up; the sound verdict is an underrun (not speed / stretch)
    double speed = 1.0;                  // l30: the sound's speed at the window's end
    double gpu = -1.0;                   // f60-flower: GPU picture + present ms per tick in the window, < 0 = not measured
    int underruns = 0;                   // f60-flower: the sound queue's underruns in the window
    bool roomRule = false;               // tat302-1222: PS2X_FIELD_60_GUARD_ROOM
    bool gpuWhole = false;               // tat302-1222: the GPU time of (nearly) every frame of the window is in `gpu`
};

// f60-flower (GitHub #20, a 10 ms low-latency sound device at FrameRate 60): a window whose frames were on time (at most
// kSoftLate late, mean within kMeanMax, no hitches, not GS-bound) and whose sound only ran dry up to kSoftUnderruns times
// or switched its time-stretch on (speed not under kSoftSpeed) is a late window for the sustained rule, not a fall-back at once.
constexpr int kSoftLate = 1, kSoftUnderruns = 2;
constexpr double kSoftSpeed = 0.97;
inline bool audioSoft(const Window &w)
{
    return w.audio && !w.stall && w.late <= kSoftLate && w.mean <= kMeanMax && w.hitches < kHitchMax && w.underruns <= kSoftUnderruns &&
           w.speed >= kSoftSpeed;
}

// tat302-1222 (PC tat-ab-1222, Tataroo Valley, the VU thread near its limit): a cluster of late frames of a second or less lets the sound queue run
// dry once or twice, and the field went to 30 for 3 to 6 s although the GPU and the game thread had room (all 14 recorded fall-backs of that map).
// With that much room such a window is a late one for the sustained rule, not a fall-back at once. The GPU time must be measured for the window (the
// timestamps are off for a hidden FPS bar in some settings: 0 or a part of it is no room). The next window with a broken sound is judged as
// before (Visit::soundRun), and so is every one after kRoomTimes such windows (Visit::rooms, forgotten after kRoomForget clean windows in a row).
constexpr double kRoomGpuMs = 12.0, kRoomNeedMs = 15.7, kRoomMeanMax = 18.5, kRoomSpeed = 0.95;
constexpr int kRoomTimes = 3, kRoomForget = 45;
inline double need(const Window &w);
inline bool audioRoom(const Window &w)
{
    return w.roomRule && w.audio && !w.stall && w.gpuWhole && w.gpu > 0.0 && w.gpu < kRoomGpuMs && need(w) < kRoomNeedMs && w.mean <= kRoomMeanMax &&
           w.hitches < kHitchMax && w.underruns <= kSoftUnderruns && w.speed >= kRoomSpeed;
}

// slowwarm-1222 (a Mac M3, the first visit of map 302 with no learning file): the prediction said 16.5 ms, the game thread needed 20.4, and the
// warm-up looked away while the game ran at 80 % speed for 25 to 29 s. kWarmSlowWindows whole windows in a row at 60 in which the game thread alone
// needs more than kSlowMs (under 92 % of the game's speed) end the warm-up's shield: a fall-back that teaches this map, and only this map, what
// it needed. In doubt it stays quiet, a fast PC wrongly held at 30 is worse than one slow first visit: a slowed sound or a slow frame time alone do not
// count, and a fast PC has slow seconds too: one came to four windows in a row twice, on a cold first flight over the world map (needs 18.33, 21.61,
// 21.01, 18.26, then held at 30 by this rule when it took four) and on a later one (20.3, 20.3, 21.7, 18.5, over by itself). That is the longest row in
// 21720 windows of 550 logs. A Mac M3's row does not end by itself, so eight tell them apart: it plays about ten slow seconds once, not 25 to 29.
constexpr double kSlowMs = kFrame60Ms / 0.92;
constexpr int kWarmSlowWindows = 8;
// slowreal-1223 (the plaza of Grand Chokmah, 23.5 to 25.9 ms a tick for eight windows in the warm-up, the game thread's need 13): the game IS too slow at
// 60, whatever the thread. kRealSlowWindows windows in a row under 80 % of the game's speed fall back, in the warm-up and outside it, and the map stays at
// 30 for a good while (Park::slow). The row goes on over a fall and a retry (a try's short window counts when it is that slow, but does not end the row);
// a whole window at 80 % or more ends it, and so do another map and a state load (a new Visit), a battle and a menu (visitLeft). In 450 PC logs with the guard on the longest row is three.
constexpr double kRealSlowMs = kFrame60Ms / 0.8;
constexpr int kRealSlowWindows = 5;
inline bool slowWindow(const Window &w) { return !w.stall && w.frames >= 60 && w.mean > kSlowMs && need(w) > kSlowMs; }

// l30: per map visit (reset with the warm-up): underrun fall-backs the warm-up shielded, slow GS-late windows seen.
// slowwarm-1222: slowRun = slow windows in a row in this stretch at 60 (0 again with a fall-back or outside the field).
// tat302-1222: soundRun = windows in a row with a broken sound (0 again with a step up); rooms = windows audioRoom kept, clean = clean windows in a row.
struct Visit
{
    int warmFalls = 0, slowGs = 0, soundRun = 0, rooms = 0, clean = 0, slowRun = 0;
    int realRun = 0; // slowreal-1223: windows in a row under 80 % speed, over falls and retries
};
// The field is left (a battle, a menu, a load): the windows before and after it are not next to each other.
inline void visitLeft(Visit &v) { v.slowRun = v.realRun = 0; }
// Level B came on or went off: what was slow before says nothing about now.
inline void visitLevelB(Visit &v) { v.realRun = 0; }

enum class Kind { Good, LateIgnored, FallBack };
enum class Why { None, Late, Sustained, Audio, Hitches, Stall, Warm, WarmUnderrun, WarmSlow, RealSlow };

struct Verdict
{
    Kind kind = Kind::Good;
    Why why = Why::None;
    bool eeStage = false;   // the EE's need is over a 60-tick frame
    bool confirmed = false; // counts toward the map's lock
    bool teach = false;     // moves the learned ratio (capped)
    bool lockNow = false;   // l30: a confirmed GS-bound fall-back: keep the map at 30 at once
    bool gsBound = false;   // l30: the window shows the GS-bound signal
    int lateRecent = 0;     // late windows of the last kSustainSpan, this one included
    bool room = false;      // tat302-1222: a broken sound with room to spare (audioRoom), not a fall-back at once
};

inline double need(const Window &w) { return w.cpu + w.join; }

// hist: the late flags of the last windows since the step up (bit 0 = this window), reset on a step up / fall-back.
// visit: the map visit's warm-up counters (reset on a map entry / state load).
inline Verdict judge(uint32_t &hist, const Window &w, Visit &visit)
{
    Verdict v;
    const bool lateWin = !w.stall && (w.late > kLateMax || w.mean > kMeanMax);
    v.eeStage = need(w) > kFrame60Ms;
    const bool slow = !v.eeStage && !w.stall && w.speed < kGsSlowSpeed;
    if (slow)
        ++visit.slowGs;
    const bool gpuBusy = w.gpu < 0.0 || w.gpu >= kGsGpuMinMs; // no GPU numbers: as before
    v.gsBound = gpuBusy && !v.eeStage && !w.stall && (w.late * 3 >= w.frames || (slow && visit.slowGs >= kGsSlowWindows));
    v.room = !v.gsBound && !audioSoft(w) && audioRoom(w) && visit.soundRun == 0 && visit.rooms < kRoomTimes;
    visit.soundRun = w.audio ? visit.soundRun + 1 : 0;
    visit.clean = w.audio || lateWin || w.stall ? 0 : visit.clean + 1;
    if (visit.clean >= kRoomForget)
        visit.rooms = visit.clean = 0;
    visit.rooms += v.room ? 1 : 0;
    const bool soft = !v.gsBound && (audioSoft(w) || v.room);
    visit.slowRun = slowWindow(w) ? visit.slowRun + 1 : 0;
    if (!w.stall && w.mean > kRealSlowMs)
        ++visit.realRun;
    else if (!w.stall && w.frames >= 60)
        visit.realRun = 0;
    if (visit.realRun >= kRealSlowWindows)
    {
        visit.realRun = 0;
        v.kind = Kind::FallBack;
        v.why = Why::RealSlow;
        v.lateRecent = std::popcount(hist);
        v.teach = w.frames >= 60 && need(w) > kSlowMs; // the game thread's own fault: this map's lesson, as WarmSlow
        return v;
    }
    if (w.warm && !v.gsBound)
    {
        v.lateRecent = std::popcount(hist);
        if (visit.slowRun >= kWarmSlowWindows)
        {
            v.kind = Kind::FallBack;
            v.why = Why::WarmSlow;
            v.teach = true; // the prediction holds the map at 30 then: no lock
            return v;       // the history untouched
        }
        if (w.stall || (w.underrun && visit.warmFalls == 0 && !soft))
        {
            v.kind = Kind::FallBack;
            v.why = w.stall ? Why::Stall : Why::WarmUnderrun;
            if (!w.stall)
                ++visit.warmFalls;
            return v; // nothing confirmed, nothing taught, the history untouched
        }
        if (!w.underrun || soft)
        {
            if (lateWin || w.audio || w.hitches >= kHitchMax)
            {
                v.kind = Kind::LateIgnored;
                v.why = Why::Warm;
            }
            return v;
        }
        // a second underrun in the visit's warm-up: a normal fall-back (below)
    }
    hist = ((hist << 1) | (lateWin || soft ? 1u : 0u)) & ((1u << kSustainSpan) - 1u);
    v.lateRecent = std::popcount(hist);
    v.why = w.stall ? Why::Stall : w.audio && !soft ? Why::Audio : w.hitches >= kHitchMax ? Why::Hitches
          : v.lateRecent >= kSustainLate ? Why::Sustained : lateWin || soft ? Why::Late : Why::None;
    if (v.why == Why::None)
        return v;
    if (v.why == Why::Late)
    {
        v.kind = Kind::LateIgnored;
        return v;
    }
    v.kind = Kind::FallBack;
    v.confirmed = v.why != Why::Stall;
    v.teach = v.confirmed && v.eeStage && w.frames >= 20;
    v.lockNow = v.confirmed && v.gsBound;
    return v;
}

// lbrule-1222 (PS2X_LEVELB_AT60=auto): level B (the VU1 geometry on the GPU) in the field at 60, where the VU thread is the limit and the GPU has room for it.
// Read from the kept PC runs of 12-22 (3275 one-second windows, 99 runs, GTX 1650):
//   without it 60 holds while the VU thread's jobs take up to about 14 ms a tick (15 to 16: 93 %, 16 to 17: 63 % of the seconds, from 17 on none);
//   with it 60 holds at up to 16.2 ms of GPU time a picture (picture + one present) in every second, at 16.2 to 16.4 in 88 %, with the textures through the card's sampler; with the filter by
//   hand, whose pictures vary more, at 14.0 to 14.5 in every second and at 16.0 to 16.4 in 33 %; from 16.5 on with neither. The sound slowed from 16.4 on.
// So it comes on when the VU thread needs kLbNeedOn ms a tick and the GPU would stay under kLbGpuOn ms WITH it, and goes off from kLbGpuOff ms. The times are this
// computer's own; the limits belong to the 16.7 ms of a tick, not to a card. What level B costs the GPU is a guess by the amount of VU work until this map has shown it (Engeve 0.2
// to 0.4, Engeve's farm 0.4, Tataroo 0.4 to 0.7 ms per million cycles), then the measured step. The VU thread's need while it is on = its cycles x its time per cycle from before.
constexpr double kLbNeedOn = 12.0, kLbNeedOff = 9.0;  // ms of VU jobs a tick
// gsrule-1224: also where the GS thread is the limit. A run level B takes sends no vertices, so the GS thread's work falls with it (PC, ms a tick at 60: Keterburg's casino, map 519, 15.6 to
// 5.7; Belkend, map 445, 14.7 to 4.7). A reading at 30 has the in-betweens in it: there from kLbSlack30 more.
constexpr double kLbGsOn = 13.5, kLbGsOff = 10.5;     // ms of the GS thread a tick, without level B
constexpr double kLbGpuOn = 16.1, kLbGpuOff = 16.5;   // ms of GPU a picture at 60, level B's own work included
// lbfast-1223 (the plaza of Grand Chokmah, map 582: 24 to 32 ms of VU jobs a tick, 13 to 14 ms of GPU a picture, one refused try after another). Where the game runs slow even at 30 (kLbTickSlow)
// and the VU thread needs kLbNeedMust (37 to 48 ms a tick there, 33.4 with it), it comes on after kLbMust windows, whatever 60 would say: at 30 a picture has 33 ms of GPU time (kLbGpuMust).
// And from kLbNeedKeep on 60 cannot be held without it: going off for the GPU's sake helped nothing (16.51 ms with it, 22.2 ms a tick after it went), so it stays, and the guard decides
// between 60 and 30.
constexpr double kLbNeedMust = 22.0, kLbTickSlow = 36.0, kLbNeedKeep = 17.0, kLbGpuMust = 28.0; // kLbTickSlow: sai_t00e reaches 34.1 ms a tick without it and holds 30
constexpr int kLbMust = 2;
constexpr double kLbSlack30 = 1.5;                    // a map that has not shown its GPU time at 60 yet: at 30 the reading is 0.4 to 1.7 ms higher (the in-betweens beside it), so the
                                                      // limits are looser there; one try at 60 tells the truth, and from then on that counts
constexpr double kLbCostPerMc = 0.45;                 // ms of GPU per million VU cycles; the measured step counts between half and twice of it
constexpr double kLbNsPerCycle = 5.6;                 // a VU cycle on the CPU until this one is measured
constexpr double kLbMinS = 5.0;                       // between two changes
constexpr int kLbEntry = 3, kLbHot = 2, kLbCool = 5, kLbIdle = 10, kLbOffsMax = 3, kLbSettle = 1, kLbAfter = 3;

// One window of the field, all of it at 60 or all of it at 30 ticks a second. pic, present: GPU ms per game picture (pic < 0: not measured), a second in-between
// left out; vuMs: the VU thread's jobs a tick; vuMc: million VU cycles a tick (level B's runs with their estimate).
struct LevelBSeen
{
    double pic = -1.0, present = 0.0, vuMs = 0.0, vuMc = 0.0, now = 0.0;
    bool at60 = true;
    double tick = 0.0; // ms a game tick took, the wait for its time included; 0: not known
    double gsMs = -1.0; // the GS thread's ms a tick; -1: not known
};
struct LevelBAuto
{
    bool on = false;
    int entry = 0;                    // the visit's first windows, all fitting so far; -1: over
    int hot = 0, cool = 0, idle = 0, offs = 0;
    int must = 0;                     // windows in a row at 30 that need it (levelBMust)
    unsigned said = 0;                // the reasons (LbOff, a bit each) this visit's log has
    double changedAt = -1e9;
    double nsPerCycle = kLbNsPerCycle;
    double gsPerMc = 0.0;             // the GS thread's ms per million VU cycles without level B; 0: not seen yet
    bool idled = false, stay = false; // this visit: it went off for want of use; the GS thread needed it again after that
    double cost = -1.0;               // measured GPU step of level B on this map, -1: not yet
    bool before60 = true;             // `before` is of windows at 60
    double before = -1.0, after = 0.0; // pictures' GPU ms in the last windows without it; the sum of the first ones with it
    double at60 = -1.0, ref30 = -1.0; // the GPU ms without level B in the last window at 60, and in the first one at 30 after it; -1: none
    int failed = 0;                   // tries at 60 with level B on that failed since the last one that held, this session
    double mc = 0.0;                  // the last window's million VU cycles a tick
    bool fits = false;                // the last window: level B (on, or if it came on) stays under the GPU limit
    int seen = kLbSettle + kLbAfter + 1; // windows since it came on (past the measuring ones: nothing to measure)
};
inline double levelBNeed(const LevelBAuto &a, const LevelBSeen &w) { return a.on ? w.vuMc * a.nsPerCycle : w.vuMs; }
// What the GS thread needs without level B. While it is on, the reading has its gain in it, so it is the cycles x the time per cycle from before, as for the VU thread.
inline double levelBGsNeed(const LevelBAuto &a, const LevelBSeen &w) { return a.on ? w.vuMc * a.gsPerMc : w.gsMs; }
inline bool levelBWanted(const LevelBAuto &a, const LevelBSeen &w) { return levelBNeed(a, w) >= kLbNeedOn || levelBGsNeed(a, w) >= kLbGsOn + (w.at60 ? 0.0 : kLbSlack30); }
inline double levelBCost(const LevelBAuto &a, const LevelBSeen &w) { return a.cost >= 0.0 ? a.cost : kLbCostPerMc * w.vuMc; }
// The GPU ms a picture at 60 with level B on, as well as it is known: at 60 as measured; at 30 the last reading at 60 plus what the reading at 30 has moved since; without
// one the reading at 30 itself (then the limits are looser, levelBSlack).
inline double levelBGpu(const LevelBAuto &a, const LevelBSeen &w)
{
    if (w.pic < 0.0)
        return -1.0;
    const double cost = levelBCost(a, w), bare = w.pic + w.present - (a.on ? cost : 0.0);
    return cost + (w.at60 || a.at60 < 0.0 ? bare : a.at60 + (a.ref30 < 0.0 ? 0.0 : bare - a.ref30));
}
inline double levelBSlack(const LevelBAuto &a, const LevelBSeen &w) { return w.at60 || a.at60 >= 0.0 || a.failed > 0 ? 0.0 : kLbSlack30; }
// What the windows at 30 show with level B on (or if it came on): this rate's own GPU time, not the one at 60.
inline double levelBGpu30(const LevelBAuto &a, const LevelBSeen &w) { return w.pic < 0.0 ? -1.0 : w.pic + w.present + (a.on ? 0.0 : levelBCost(a, w)); }
inline bool levelBMust(const LevelBAuto &a, const LevelBSeen &w) { return a.offs < kLbOffsMax && !w.at60 && w.tick >= kLbTickSlow && w.pic >= 0.0 && levelBNeed(a, w) >= kLbNeedMust && levelBGpu30(a, w) <= kLbGpuMust; }
// Why it is off although the VU or the GS thread needs it (levelBWanted), for the log.
enum class LbOff { None, NoGpuTime, Gpu, Offs, Waiting };
inline LbOff levelBOff(const LevelBAuto &a, const LevelBSeen &w)
{
    if (a.on || !levelBWanted(a, w))
        return LbOff::None;
    return w.pic < 0.0 ? LbOff::NoGpuTime : a.offs >= kLbOffsMax ? LbOff::Offs : !a.fits && !levelBMust(a, w) ? LbOff::Gpu : LbOff::Waiting;
}
// A new visit of the map: what the map has shown stays (GPU at 60, time per cycle, failed tries, and on with its cost when it held to the end), the counters start again. A cost that did not
// hold is measured anew: the scene can have changed at the switch.
inline void levelBVisit(LevelBAuto &a)
{
    const bool held = a.on && a.offs == 0;
    a.on = held;
    a.cost = held ? a.cost : -1.0;
    a.entry = held ? -1 : 0;
    a.hot = a.cool = a.idle = a.offs = a.must = 0;
    a.idled = a.stay = false;
    a.said = 0u;
    a.seen = kLbSettle + kLbAfter + 1; // the step is measured only where it comes on
    a.changedAt = -1e9;
}
// One window ended. True: the answer changed.
inline bool levelBWindow(LevelBAuto &a, const LevelBSeen &w)
{
    const bool was = a.on, known = w.pic >= 0.0;
    const double need = levelBNeed(a, w), gpu = levelBGpu(a, w), slack = levelBSlack(a, w);
    a.mc = w.vuMc;
    if (known)
    {
        const double bare = w.pic + w.present - (a.on ? levelBCost(a, w) : 0.0);
        if (w.at60)
            a.at60 = bare, a.ref30 = -1.0;
        else if (a.at60 >= 0.0 && a.ref30 < 0.0)
            a.ref30 = bare;
    }
    a.fits = known && gpu <= kLbGpuOn + slack;
    if (!a.on)
    {
        if (w.vuMc > 0.2 && w.vuMs > 0.0)
            a.nsPerCycle += 0.25 * (w.vuMs / w.vuMc - a.nsPerCycle);
        if (w.vuMc > 0.2 && w.gsMs > 0.0 && (w.at60 || a.gsPerMc <= 0.0))
            a.gsPerMc = a.gsPerMc <= 0.0 ? w.gsMs / w.vuMc : a.gsPerMc + 0.25 * (w.gsMs / w.vuMc - a.gsPerMc);
        if (known)
        {
            a.before = a.before < 0.0 || a.before60 != w.at60 ? w.pic : a.before + 0.5 * (w.pic - a.before);
            a.before60 = w.at60;
        }
        const bool fits = levelBWanted(a, w) && a.fits;
        if (a.entry >= 0 && !known)
            ; // the entry goes on
        else if (a.entry >= 0)
        {
            a.entry = fits ? a.entry + 1 : -1;
            a.on = a.entry >= kLbEntry;
        }
        else
        {
            a.cool = fits ? a.cool + 1 : 0;
            a.on = a.cool >= kLbCool && a.offs < kLbOffsMax && w.now - a.changedAt >= kLbMinS;
        }
        a.must = levelBMust(a, w) ? a.must + 1 : 0;
        a.on = a.on || (a.must >= kLbMust && w.now - a.changedAt >= kLbMinS);
        if (a.on)
        {
            a.entry = -1;
            a.stay = a.idled && need < kLbNeedOn;
        }
    }
    else
    {
        // the step, from the first windows after the change's own; a scene that changes at the same moment is kept out by the limits
        if (w.at60 != a.before60)
            a.seen = kLbSettle + kLbAfter + 1; // the other rate: nothing to compare with
        else if (known && a.before >= 0.0 && ++a.seen > kLbSettle && a.seen <= kLbSettle + kLbAfter)
        {
            a.after += w.pic;
            if (a.seen == kLbSettle + kLbAfter)
            {
                const double step = a.after / kLbAfter - a.before, guess = kLbCostPerMc * w.vuMc;
                a.cost = step < 0.5 * guess ? 0.5 * guess : step > 2.0 * guess ? 2.0 * guess : step;
            }
        }
        const bool keep = known && need >= kLbNeedKeep && (w.at60 || levelBGpu30(a, w) <= kLbGpuMust);
        a.hot = !keep && (!known || gpu >= kLbGpuOff + slack) ? a.hot + 1 : 0;
        a.idle = need < kLbNeedOff && levelBGsNeed(a, w) < kLbGsOff && !a.stay ? a.idle + 1 : 0;
        if (w.now - a.changedAt >= kLbMinS && (a.hot >= kLbHot || a.idle >= kLbIdle))
        {
            a.on = false;
            a.idled = a.idled || a.idle >= kLbIdle;
            a.offs += known && a.hot >= kLbHot ? 1 : 0; // no use for it is no fault, nor is a stretch without GPU times (fast forward)
        }
    }
    if (a.on == was)
        return false;
    a.changedAt = w.now;
    a.hot = a.cool = a.idle = a.must = a.seen = 0;
    a.after = 0.0;
    return true;
}
// fightlb-1225: level B in fights (fights run at 60, so no try and no guard). It is on from the first picture, whatever the VU load is, and goes off once where the card has no room
// (the field's kLbGpuOff). It stays off for the rest of that fight; the next one starts with it as soon as windows without it have shown room (kLbFightBack, with its cost).
constexpr double kLbFightBack = 15.0;
constexpr int kLbFightCool = 5, kLbFightBlind = 4; // windows of 30 frames
struct LevelBFight
{
    bool on = false;
    bool noRoom = false; // the card had none the last time: the next fight starts without it
    int hot = 0, cool = 0, blind = 0;
    double cost = -1.0;  // its GPU ms a picture, from the step when it went off; -1: not seen
    double last = -1.0;  // the GPU ms of the last window with it
};
inline void levelBFightStart(LevelBFight &a, bool timed)
{
    a.on = timed && !a.noRoom;
    a.hot = a.cool = a.blind = 0;
    a.last = -1.0;
}
// One window of a fight ended (w.pic < 0: no GPU times). True: it went off.
inline bool levelBFightWindow(LevelBFight &a, const LevelBSeen &w)
{
    const double gpu = w.pic + w.present, guess = kLbCostPerMc * w.vuMc;
    if (w.pic < 0.0)
    {
        a.blind = a.on ? a.blind + 1 : 0;
        a.on = a.on && a.blind < kLbFightBlind;
        return a.blind >= kLbFightBlind;
    }
    a.blind = 0;
    if (!a.on)
    {
        if (a.last >= 0.0) // the first window without it: the step
        {
            a.cost = std::clamp(a.last - gpu, 0.5 * guess, 2.0 * guess);
            a.last = -1.0;
        }
        a.cool = gpu + (a.cost >= 0.0 ? a.cost : guess) <= kLbFightBack ? a.cool + 1 : 0;
        a.noRoom = a.noRoom && a.cool < kLbFightCool;
        return false;
    }
    a.last = gpu;
    const bool keep = w.vuMc * kLbNsPerCycle >= kLbNeedKeep && gpu <= kLbGpuMust; // 60 cannot be held without it either
    a.hot = gpu >= kLbGpuOff && !keep ? a.hot + 1 : 0;
    a.on = a.hot < kLbHot;
    a.noRoom = !a.on;
    return !a.on;
}
// The try at 60 of a map that waits at 30 (beside room(), which knows the GPU alone): without level B the VU thread's jobs must fit into the tick too. They take the
// same time at 30 as at 60 (Engeve's farm, map 60: 18.4 at both); a try over the limit fell every time. vuMs <= 0: not measured (no VU thread).
constexpr double kVuRoomMs = 16.0;
inline bool roomVu(double vuMs, bool levelB) { return levelB || vuMs <= kVuRoomMs; }
// slowreal-1223: the same at a map's entry and after a plain hold. While level B's own rule still looks (its first windows of the visit, or the windows at 30 that need it), the map
// waits at 30 for its answer, at most kVuDecideS: one of its two ways in counts windows at 30 only. After that it is a hold like any other.
constexpr double kVuDecideS = 10.0;
inline bool levelBDeciding(const LevelBAuto &a) { return !a.on && (a.entry >= 0 || a.must > 0); }
// room() reads the share at 30 with the in-betweens beside the pictures and stops Engeve's farm at 0.94 with level B on, which holds 60 there. Where level B is on, its own rule
// knows more: what the map has shown at 60, or one try to see it.
// After kLbTries failed ones it is something else that breaks 60 there: room() and its rare forced tries decide again, until a try holds.
constexpr int kLbTries = 3;
inline bool roomLevelB(bool levelB, const LevelBAuto &a) { return levelB && a.fits && a.failed < kLbTries; }
// A try's GPU ms a picture from its totals: over the pictures measured in the same stretch (the settle's own are in the totals, the try's frame count leaves them out); < 0: under 20.
inline double levelBTryGpu(double flightMs, double presentMs, unsigned long long pictures) { return pictures >= 20u ? (flightMs + presentMs) / static_cast<double>(pictures) : -1.0; }
// A try at 60 ended. gpu: its GPU ms a picture (< 0: not measured, or too few pictures): a strict try can be over before one whole window, and what it showed counts all the same.
inline void levelBTried(LevelBAuto &a, bool held, double gpu)
{
    a.failed = held ? 0 : a.failed + (a.on ? 1 : 0);
    if (gpu < 0.0)
        return;
    LevelBSeen w;
    w.vuMc = a.mc;
    a.at60 = gpu - (a.on ? levelBCost(a, w) : 0.0);
    a.ref30 = -1.0;
}

// entry60 (GitHub issue 20): how the field starts after a map change, a state load, a battle or a menu. Before, every entry
// ran 60 + 60 ticks at 30 (4 s). Resume: the same visit, at 60 when the field was left: 60 from the first field frame (after
// kCalmFast calm ticks when that frame is a load hitch). Known: a map with a measured good cost at 60 (field60_learn.h
// `need`): 60 after kCalmFast calm ticks. First: the settle ends after kCalmFirst calm ticks (at most the old 60), then a
// window of kFirstWindow ticks; a short window over the limit goes on to the full 60 before it decides.
// `barred`: the last fast entry on this map fell back within kFastFallS: this entry is a first visit.
enum class Entry { First, Known, Resume };
constexpr int kCalmFast = 4, kCalmFirst = 8, kFirstWindow = 20, kFullWindow = 60;
constexpr double kCalmMs = 36.0;      // a 30-tick frame without a hitch (33.4 ms)
constexpr double kFastFallS = 5.0;
constexpr int kCleanWindows = 5;      // good 60 windows in a row that make a map known
// The sound queue before an entry steps up: a load drains it (PC 12-17: the manor stepped up 0.11 s after a load, queue 6 ms,
// an underrun). It is back at kQueueReadyMs (a 30-tick frame's sound and a pull of the sound card; a healthy field holds
// 45-60) or 2/3 of a smaller target. Waits at most kQueueWaitS from the moment the entry would have stepped up.
constexpr double kQueueReadyMs = 40.0, kQueueWaitS = 1.0;
inline double queueReady(double targetMs) { return targetMs * 2.0 / 3.0 < kQueueReadyMs ? targetMs * 2.0 / 3.0 : kQueueReadyMs; }
inline bool queueWaits(double queuedMs, double targetMs, double waitedS)
{
    return targetMs > 0.0 && queuedMs < queueReady(targetMs) && waitedS < kQueueWaitS; // target 0: no sound yet
}
// gcentry-1226 (PS2X_FIELD_60_RETURN): a visit too short for kCleanWindows makes the map known too, for this session only: it was left at 60, nothing fell, at least one window was judged and
// not one had many late frames or trouble with the sound, also not one the warm-up let pass (a map that is really too slow has those). Its largest need counts, or what the step up predicted.
struct Stay
{
    int clean = 0;      // good windows of this visit
    bool dirty = false; // a window that was let pass, a fall-back, a try
    double need = 0.0;
    int open = 0;       // late frames since the last window's end
};
inline double stayNeed(const Stay &s, bool at60, double predicted) { return at60 && s.clean > 0 && !s.dirty && s.open <= kLateMax ? (s.need > predicted ? s.need : predicted) : -1.0; }
inline Entry pickEntry(bool barred, bool sameVisitAt60, double need, double limit)
{
    if (barred)
        return Entry::First;
    if (sameVisitAt60)
        return Entry::Resume;
    return need > 0.0 && need <= limit ? Entry::Known : Entry::First;
}
// wmguard-0101 (PS2X_FIELD_60_WORLD_PLACE): the world map is one map with light and heavy places (9 to 15 ms of CPU a tick in one flight). Its CPU ratio was the CPU of every good window at
// 60, wherever the player was by then, over the CPU at 30 of the one place where it stepped up: a step up over the sea and a flight over the forest learned 1.27, and every entry was held at 30.
// Right before and right after a switch, so in one place, it is 0.91 (148 switches on the PC; 95 % of them at most 1.08). So there only the first kNearWindows windows after a step up teach the
// ratio, also in the warm-up (both of its readings are from there), and it counts as at most kWorldCpuMax: where 60 costs more than that, the falls teach it (learnFall).
constexpr int kNearWindows = 3;
constexpr double kWorldCpuMax = 1.0;
inline bool nearStep(int windowsAt60) { return windowsAt60 <= kNearWindows; }
// The other side of it: on the map a heavy place is flown over in seconds. A fall for the game thread's own need (kHeavyMs: none of 276 windows under it fell in a test, 4 of 15
// over it did) waits kHeavyHoldS instead of kQuickS; 8 to 10 s after the three first falls there the place was 1 to 2 ms lighter, 2 s after them two of the three were not. A join spike
// does not make a place heavy: the join counts as at most kPlainJoin (95 % of the seconds are under 2.3).
constexpr double kHeavyMs = 15.5, kHeavyHoldS = 10.0, kPlainJoin = 2.5;
inline double heavyHold(double hold, double cpu60, double join60)
{
    return cpu60 + (join60 < kPlainJoin ? join60 : kPlainJoin) >= kHeavyMs && hold < kHeavyHoldS ? kHeavyHoldS : hold;
}
// One 30-tick frame: its host period and the EE's work in it. Counts calm ticks in a row.
inline int calmTicks(int run, double ms, double work, double limit) { return ms <= kCalmMs && work <= limit ? run + 1 : 0; }

// The l28 form (no warm-up counters kept by the caller).
inline Verdict judge(uint32_t &hist, const Window &w)
{
    Visit visit;
    return judge(hist, w, visit);
}

inline const char *whyName(Why y)
{
    switch (y)
    {
    case Why::Late: return "late window";
    case Why::Sustained: return "sustained";
    case Why::Audio: return "audio";
    case Why::Hitches: return "frames over two vblanks";
    case Why::Stall: return "stall, teaches nothing";
    case Why::Warm: return "warm-up";
    case Why::WarmUnderrun: return "warm-up underrun";
    case Why::RealSlow: return "under 80 % speed";
    default: return "none";
    }
}
// relock-1217: a map that fell back with a lock-worthy fall (two confirmed ones in a visit, or a GS-bound one) is parked at 30
// and tried again in the same session: quickWait (f60-flower, below) after the fall. The time runs on outside the map. A try
// also needs kQuickCalm calm 30-tick windows in a row (calm30) and, where the GPU time is known, room for twice the picture
// (room); in a battle or a load no window counts (a scene no longer stops a try: f60-flower). Without GPU times the wait is
// kQuickMaxS from the kBlindTries-th failed try on: calm windows at 30 prove little there. Until kTryStrict clean windows a try
// ends at its kLateMax + 1st late frame, its first underrun or a late window (tryEnds, trialFails), so a map that cannot hold 60
// shows less than one bad second per try. Only
// kKeepFails falls in one session keep the map for the next session: there its first entry is already a try (strict also
// in the warm-up), one per session; after it the normal waits. kClearS at 60 without a fall-back forgets it all.
constexpr double kTryFirstS = 60.0, kTryMaxS = 480.0, kClearS = 120.0;
constexpr int kTryCalm = 3, kTryStrict = 10, kKeepFails = 3, kBlindTries = 3;
// f60-flower-1220 quick retry (GitHub #20, user: back at 60 in 1-3 s): after any fall-back (a hold or a park) the next step
// up comes kQuickS later (plus one calm 30-tick window, kQuickCalm, measured in that time). A fall within kSoonS of the
// last step up doubles the wait, up to kQuickMaxS; kSoonS at 60 without a fall-back puts it back to kQuickS. A try still
// ends at its kLateMax + 1st late frame (tryEnds), so a failed one is under a second at 60. Worst case (every try fails at
// once, 0.5 s): falls at 0, ~2.5, ~6, ~12.5, ~25, ~49.5 s = 6 in the first minute, then one per ~60 s; a map that holds
// just over kSoonS each time: one per ~32 s. The park's try wait (tryWait, 60-480 s) stays only for the forced try of a map held by
// the prediction (Hold).
constexpr double kQuickS = 1.5, kQuickMaxS = 60.0, kSoonS = 30.0; // 1.5 s: the calm 30-tick window (2 s) decides the first step up
constexpr int kQuickCalm = 1;
inline double quickWait(int backoff)
{
    double s = kQuickS;
    for (int i = 0; i < backoff && s < kQuickMaxS; ++i)
        s *= 2.0;
    return s < kQuickMaxS ? s : kQuickMaxS;
}
// The next hold after a fall-back: doubled after a fall soon after the last step up, else the first one.
inline double quickNext(double hold, bool soon) { return soon ? (hold * 2.0 < kQuickMaxS ? hold * 2.0 : kQuickMaxS) : kQuickS; }
constexpr int kCalmLateMax = 2;       // 30-tick frames over kCalm30Ms in a calm window
constexpr double kCalm30Ms = 36.0;
constexpr double kRoomMax = 0.9;      // the GPU's predicted busy share at 60

struct Park
{
    int fails = 0;        // lock-worthy falls since the last clean stretch, this session
    double readyAt = 0.0; // seconds on the caller's clock: no try before it
    double clean = 0.0;   // seconds at 60 since the last fall-back
    bool kept = false;    // in the learn file
    int triesFailed = 0;  // tries that fell inside their strict windows, this session
    bool entryTried = false, held = false; // a kept map's entry try was made; a try got through its strict windows
    int backoff = 0;      // f60-flower: doublings of kQuickS (falls soon after a step up); kSoonS at 60 resets it
    bool slow = false;    // slowreal-1223: fell because the game was under 80 % speed at 60, and no try has held since
    int slowFalls = 0;    // such falls and the tries that failed after them just as slow; forgotten with the park
    bool slowLb = false;  // level B was on at that fall, or has already brought the next try forward (parkLevelB)
    double gs60 = -1.0, gs30 = -1.0; // the GS thread's CPU ms a tick in that fall's window, and in the first window at 30 after it; < 0: not measured
};
inline double tryWait(int fails)
{
    double s = kTryFirstS;
    for (int i = 1; i < fails && s < kTryMaxS; ++i)
        s *= 2.0;
    return s < kTryMaxS ? s : kTryMaxS;
}
// The map's next run at 60 is a try: it fell back here in this session, or an earlier session kept it.
inline bool trying(const Park &p) { return p.fails > 0 || p.kept; }
// At an entry: the map waits at 30 for its time (else a kept map's entry try, or a kept map that held its try).
inline bool parkWaits(const Park &p) { return p.fails > 0 || (p.entryTried && !p.held); }
// A lock-worthy fall, or any judged fall-back of a try. Returns whether the map is now kept for the next session.
inline bool parkFall(Park &p, double now, bool gpuKnown, bool soon = false)
{
    if (trying(p) && !p.held)
        ++p.triesFailed; // a fall after a try that held is not a failed try
    ++p.fails;
    p.held = false;
    p.clean = 0.0;
    if (soon && quickWait(p.backoff) < kQuickMaxS)
        ++p.backoff;
    p.readyAt = now + (!gpuKnown && p.triesFailed >= kBlindTries ? kQuickMaxS : quickWait(p.backoff));
    if (p.fails >= kKeepFails)
        p.kept = true;
    return p.kept;
}
// slowreal-1223: beside parkFall, for a fall by the real speed (gs60: its window's GS thread ms) and for a failed try after one that was as slow (slowTry: its mean over
// kRealSlowMs): the wait is tryWait's (60 s, doubled up to 480 s), and the next session's first entry is a try. A try that failed on a few late frames near full speed
// waits parkFall's time: what made the place slow may be over. A try that holds ends it; the doubling is forgotten with the park (kClearS).
inline void parkSlow(Park &p, double now, bool fell, bool slowTry, double gs60 = -1.0, bool levelB = false)
{
    if (fell)
        p.slow = true, p.slowLb = levelB, p.gs60 = gs60, p.gs30 = -1.0;
    if (!p.slow || !(fell || slowTry))
        return;
    ++p.slowFalls;
    p.kept = true;
    if (const double at = now + tryWait(p.slowFalls); p.readyAt < at)
        p.readyAt = at;
}
// Level B came on at 30 on a map that fell without it: the next try is kSlowLbS away, once per fall. True: the wait got shorter.
constexpr double kSlowLbS = 3.0;
inline bool parkLevelB(Park &p, double now)
{
    if (!p.slow || p.slowLb)
        return false;
    p.slowLb = true;
    if (p.readyAt <= now + kSlowLbS)
        return false;
    p.readyAt = now + kSlowLbS;
    return true;
}
inline void parkHeld(Park &p) { p.held = true, p.slow = false; }
// The map is entered again before its first window at 30 after the fall: the scene can be another one, the two GS readings would not belong together.
inline void parkEntered(Park &p) { p.gs60 = p.gs30 < 0.0 ? -1.0 : p.gs60; }
// The GS thread at 60 on a map that fell by the real speed: what it took then, moved by what its reading at 30 has moved since. 15.2 to 16.3 ms a tick held 98.8 % of
// the speed and more on the plaza, 17.0 did not. A tick's GS work is the same at both rates; at 30 the reading has the in-betweens in it, so only its change counts.
constexpr double kGsRoomMs = 16.3;
inline double gsAt60(const Park &p, double gsMs30) { return p.gs60 < 0.0 || p.gs30 < 0.0 || gsMs30 < 0.0 ? -1.0 : p.gs60 + gsMs30 - p.gs30; }
inline bool roomGs(const Park &p, double gsMs30) { return !p.slow || gsAt60(p, gsMs30) <= kGsRoomMs; }
// The entry try of a kept map steps up: one per session; left before it held, the map waits like after a fall.
inline void parkEntryTry(Park &p, double now)
{
    if (p.fails == 0 && p.kept && !p.entryTried)
    {
        p.entryTried = true;
        p.readyAt = now + quickWait(p.backoff);
    }
}
// A window at 60 without a fall-back. Returns true once the clean stretch is over: the caller forgets the map's park.
inline bool parkClean(Park &p, double seconds)
{
    if ((p.clean += seconds) >= kSoonS)
        p.backoff = 0; // f60-flower: a calm stretch, the next fall waits kQuickS again
    return p.clean >= kClearS;
}
// f60-flower: a park made after plain holds keeps their backoff: its wait is at least the hold.
inline void parkAtLeast(Park &p, double now, double hold)
{
    if (p.readyAt - now >= hold)
        return;
    p.readyAt = now + hold;
    while (quickWait(p.backoff) < hold && quickWait(p.backoff) < kQuickMaxS)
        ++p.backoff;
}
// f60-flower: a scene (an event, a dialogue, the map's intro) stopped a parked or kept map's try until it ended (on the PC a
// whole flower field visit at 30). No known reason holds it: an unparked map steps up in scenes too, a step up in a scene
// settles like any other, and the scenes that need 30 ticks stay held (kHold30). So it never stops a try now.
constexpr bool kSceneStopsTry = false;
inline bool sceneStopsTry(bool scene, bool waits, const Park &p) { return kSceneStopsTry && scene && (waits || (p.kept && !p.held)); }
// A try's first windows: a late window, a sound problem or double frames end it (judge() would still let one pass).
inline bool trialFails(const Window &w) { return !w.stall && (w.late > kLateMax || w.mean > kMeanMax || w.audio || w.hitches >= kHitchMax); }
// Inside a try's window, frame by frame: it ends now.
inline bool tryEnds(int late, int hitches, bool underrun) { return late > kLateMax || hitches >= kHitchMax || underrun; }
inline bool calm30(int late30, bool soundBad) { return late30 <= kCalmLateMax && !soundBad; }
// Busy shares of the GPU at 30: the pictures (one per tick) and the presents (one per refresh, the same at 60). No numbers: room.
inline double share60(double flightShare, double presentShare) { return flightShare < 0.0 ? -1.0 : 2.0 * flightShare + presentShare; }
inline bool room(double flightShare, double presentShare, double limit = kRoomMax) { return share60(flightShare, presentShare) <= limit; }
// guardpark-1222: with the later window (PS2X_FIELD_60_PARK_LAG=1) a parked map shows two in-betweens per picture instead of about one. The second one's part of
// the present share: `second` of them in a window of `pictures`. It also runs beside the pictures and lengthens them, by about kSecondFlight of its own time
// (GTX 1650, flight and present share with one and with two: Engeve 0.526 0.035 / 0.548 0.068, Grand Chokmah 0.427 0.043 / 0.441 0.069, sai_t00e 0.442 0.042 /
// 0.476 0.067).
constexpr double kSecondFlight = 0.7;
// The present time of a window as 60 would have it, one a picture: at 30 there are two and more (a fast screen, or a game that runs slow), and `second` counts only the parked map's own.
inline double onePresent(double present, double second, double shows, double pictures)
{
    const double rest = present - second, each = shows > pictures && pictures > 0.0 ? present * pictures / shows : present;
    return rest < each ? rest : each;
}
inline double secondShare(double presentShare, double second, double pictures)
{
    if (!(second > 0.0) || !(pictures > 0.0) || !(presentShare > 0.0))
        return 0.0;
    const double part = second / (second + pictures);
    return presentShare * (part < 0.5 ? part : 0.5);
}

// The forced try: a map held at 30 only by a prediction (the EE's need at 60, or the GPU's share for a parked map) cannot
// correct what it learned, as that only moves at 60. So kTryFirstS after the first refusal, then twice as long after every
// failed one up to kTryMaxS, it gets one strict try whatever the prediction says, after kTryCalm windows at 30 without one late
// frame or underrun (forceCalm). The time runs on outside the map. A failed one counts toward no lock and teaches nothing; one
// that holds corrects what the map learned (field60_learn.h learnHeld), and no prediction holds the map until its next fall.
struct Hold
{
    double since = -1.0, readyAt = -1.0; // the first refusal and the forced try's time; < 0 = not held
    int fails = 0;
    bool proven = false;
};
inline void holdStarts(Hold &h, double now)
{
    if (h.readyAt < 0.0)
        h.since = now, h.readyAt = now + tryWait(h.fails + 1);
}
inline void holdEnds(Hold &h) { h.since = h.readyAt = -1.0; } // the map steps up
inline bool forceReady(const Hold &h, double now, int calmWindows) { return h.readyAt >= 0.0 && now >= h.readyAt && calmWindows >= kTryCalm; }
// slowreal-1223: a map held for the VU thread alone may never be calm at 30 (its jobs can be over that tick as well), so kForceLateS later the try comes calm or not.
constexpr double kForceLateS = 60.0;
inline bool forceLate(const Hold &h, double now, bool vuOnly) { return vuOnly && h.readyAt >= 0.0 && now >= h.readyAt + kForceLateS; }
inline void forceFell(Hold &h, double now)
{
    ++h.fails;
    h.proven = false;
    holdEnds(h);
    holdStarts(h, now);
}
inline void forceHeld(Hold &h)
{
    h.fails = 0;
    h.proven = true;
}
// entryprobe-1225: a map whose entry is held by the game thread's estimate alone, and by little, is measured on in windows of 2 s
// (kFullWindow) and steps up once one of them is at most kLookLine over the limit. What is measured at 30 lies about 1 ms over what the
// same place needs at 60 (0.9 in the middle of 139 step ups on the world map, 0.4 to 1.7 on others), so the 13 recorded entries that
// were held at Chesedonia (17.0 to 18.3 ms) stayed over 17.0 for the whole visit; 12 of them come under 17.6 within 4 s. After a fall
// of the map it is over for this session. Not for a parked map, not for the VU thread's work, and not where the map's own share at 60
// is known (its limit is another one), but for the world map.
constexpr double kLookOver = 1.5, kLookLine = 0.6;
inline bool looksAgain(bool fell, bool parked, bool vuHeld, bool ranAt60, uint32_t map, double over)
{
    return !fell && !parked && !vuHeld && (!ranAt60 || map == kWorldMap) && over <= kLookOver;
}
constexpr double lookLimit(bool looks, double limit) { return looks ? limit + kLookLine : limit; }
inline bool forceCalm(int late30, bool underrun) { return calm30(late30, underrun); } // as calm as a normal try needs (PC: 0-3 frames over 36 ms)
// GitHub #23: scripted scenes that never end at 60 game ticks stay at 30 while they run (map + story step of the
// event). Sheridan hangar MEI_I06 (map 395) at story 2021070: at 60 the party's walk to the lift after the old man's
// line never finishes (the scene stood still for minutes while the game ran); at 30 it ends and the story moves on.
struct Hold30
{
    uint32_t map, story;
};
constexpr Hold30 kHold30[] = {{395u, 2021070u}};
inline bool hold30(uint32_t map, uint32_t story)
{
    for (const Hold30 &h : kHold30)
        if (h.map == map && h.story == story)
            return true;
    return false;
}
} // namespace toa::field60::rules
