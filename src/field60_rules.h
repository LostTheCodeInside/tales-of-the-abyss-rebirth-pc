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
// back, and nothing in the warm-up teaches, counts toward a lock or toward the sustained history.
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

// l30: per map visit (reset with the warm-up): underrun fall-backs the warm-up shielded, slow GS-late windows seen.
struct Visit
{
    int warmFalls = 0, slowGs = 0;
};

enum class Kind { Good, LateIgnored, FallBack };
enum class Why { None, Late, Sustained, Audio, Hitches, Stall, Warm, WarmUnderrun };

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
    const bool soft = !v.gsBound && audioSoft(w);
    if (w.warm && !v.gsBound)
    {
        v.lateRecent = std::popcount(hist);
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
inline Entry pickEntry(bool barred, bool sameVisitAt60, double need, double limit)
{
    if (barred)
        return Entry::First;
    if (sameVisitAt60)
        return Entry::Resume;
    return need > 0.0 && need <= limit ? Entry::Known : Entry::First;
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
