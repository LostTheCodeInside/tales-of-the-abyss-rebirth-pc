#include "cutscene_skip.h"
#include "ps2x/iop/cri_mixer.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/gs/gs_threaded_backend.h"
#include "runtime/ps2_audio_sink.h"
#include "runtime/ps2_fast_forward.h"
#include "runtime/ps2_input_options.h"
#include "runtime/ps2_save_state.h"
#include "ps2x/iop/iop_subsystem.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

void sub_0011A270_0x11a270(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void sub_00215910_0x215910(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void sub_00335D50_0x335d50(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void sub_0011DA70_0x11da70(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void sub_003383F0_0x3383f0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void sub_0033F750_0x33f750(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void sub_00260AC0_0x260ac0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void sub_00330490_0x330490(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);

// Desk study cutscene-skip-1214 (Ghidra + generated asm + disc scan of the SB7 scripts), USA addresses:
// - Game_Frame sub_0011A270: the main loop calls it once per game frame in every mode.
// - Pad builder sub_00330490 (in Game_Frame): per port (table *0x5D8078, 0x7C each) +0x38 held, +0x3C previous held
//   (= the last +0x38), +0x40 pressed = held & (prev ^ held), +0x44 released, +0x48 repeat. Bits: 0x10 Triangle,
//   0x40 Cross, 0x20 Circle, 0x800 Start.
// - g_Game (*0x5D7808) +0x3AC: the mode word (low 12 bits: 5 movie, 6 field, 8 battle, 9 world map, 0xB skit;
//   0x8000 = the mode's init has run); +0x3C4 the map being entered (!= *0x5D7AE0 while a map loads).
// - The field map object fm (*0x5D7AE4): +0x264 lock bits (2 = event lock, native 0x405 / 0x406; 4 = map intro hold,
//   cleared by native 0x431), +8 bit 0 = NPC talk lock, +0x25C = the oCScenario (32 script threads at +0x14D4, 0x28C
//   each: +0x10 active, +0x254 wait type). sub_00216A90 (native 0x407) = busy = +0x264 != 0 || (+8 & 1); the field
//   blocks the Triangle camp menu with it. The camp menu is open while *0x638A04 != 0 (the mode stays 6).
// - Script_Run sub_00229570, wait types: 3 / 0x17 / 0x1F = a message window closes (Cross confirms it, Circle in the Japanese release),
//   0x16 = a select window's answer (stored into the thread: a choice).
// - Native 0x40F sub_00260AC0: a script reads the pad (puzzles, minigames).
// - Movie mode: Start ends the movie (sub_002ADDC0 -> sub_002ADF80, the same stop as its natural end) when the byte
//   0x5D66EC is set (boot logos / title only; native 0x483 clears it for story movies) or the game has been cleared.
// - Skit mode: left alone: Triangle reaches the game, no ring; Start skips a skit as in the original.
namespace toa::cutscene_skip
{
namespace
{
    constexpr uint32_t kGameFrame = TOA_A(0x11A270u);  // Game_Frame
    constexpr uint32_t kPadBuild = TOA_A(0x330490u);   // pad builder (pad words of every port)
    constexpr uint32_t kFieldTick = TOA_A(0x215A30u);  // the field's update, once per Game_Frame (g_Game+0x39C)
    constexpr uint32_t kAfterTick = TOA_A(0x11A2ACu);  // Game_Frame, where that update returns to
    constexpr uint32_t kNextCall = TOA_A(0x33F750u);   // Game_Frame's first call after it ...
    constexpr uint32_t kNextCallReturn = TOA_A(0x11A2B8u); // ... and where that one returns to
    constexpr uint32_t kPadNative = TOA_A(0x260AC0u);  // script native 0x40F: read the pad
    constexpr uint32_t kPadTable = TOA_A(0x5D8078u);   // pointer to the pad words (port 0 = player 1)
    constexpr uint32_t kGame = TOA_A(0x5D7808u);       // pointer to g_Game
    constexpr uint32_t kFieldMap = TOA_A(0x5D7AE4u);   // pointer to the field map object
    constexpr uint32_t kMenuOpen = TOA_A(0x638A04u);   // camp menu open (menu manager 0x638A00 +4)
    constexpr uint32_t kMovieMaySkip = TOA_A(0x5D66ECu); // byte: Start may end the movie
    constexpr uint32_t kCurMap = TOA_A(0x5D7AE0u);     // current map id
    constexpr uint32_t kSys = TOA_A(0x5D802Cu);        // pointer to g_Sys; byte +0x68 = vblanks per game frame - 1

    constexpr uint32_t kModeOff = 0x3ACu;
    constexpr uint32_t kTickOff = 0x39Cu;   // the mode's update function
    constexpr uint32_t kSoundFree = TOA_A(0x5D7E78u); // first free sound request (+0x14 = the next one)
    constexpr uint32_t kFieldDraw = TOA_A(0x215910u);    // the field's draw (Game_Frame's mode hook g_Game+0x3A4)
    constexpr uint32_t kAnimInterp = TOA_A(0x335D50u);   // HAnim keyframe interpolation (the animation scheme's callback)
    constexpr uint32_t kAnimMatrices = TOA_A(0x11DA70u); // a hierarchy's bone matrices from its interpolated keyframes
    constexpr uint32_t kEffectPlay = TOA_A(0x3383F0u);  // plays a sound effect (a0 id, t2 slot)
    constexpr uint32_t kEffectSlots = TOA_A(0x617860u); // 15 slots of 8 bytes: handle (0 = free), id
    constexpr uint32_t kSoundRoom = 16u;              // fewer free ones than this: the sound thread gets a vblank first
    constexpr uint32_t kClocksOff = 0x3B4u;           // two u32 the vblank handler counts: an idle clock and the play time
    constexpr uint32_t kClockMax = 0xCDFE5FFu;        // where the game stops them (999:59:59)
    constexpr uint32_t kTimersOff = 0x4D5F8u; // five f32 that Game_Frame counts in fields: up, down, up, down, up (+0x1C)
    constexpr uint32_t kNextMapOff = 0x3C4u;
    constexpr uint32_t kLockOff = 0x264u;
    constexpr uint32_t kTalkOff = 0x8u;
    constexpr uint32_t kScenarioOff = 0x25Cu;
    constexpr uint32_t kThreadsOff = 0x14D4u;
    constexpr uint32_t kThreadSize = 0x28Cu;
    constexpr uint32_t kThreadCount = 32u;
    constexpr uint32_t kThreadActiveOff = 0x10u;
    constexpr uint32_t kThreadWaitOff = 0x254u;
    constexpr uint32_t kHeldOff = 0x38u, kPressedOff = 0x40u, kReleasedOff = 0x44u, kRepeatOff = 0x48u;

    constexpr uint32_t kModeMovie = 5u, kModeField = 6u, kModeBattle = 8u, kModeWorldMap = 9u, kModeSkit = 0xBu;

    constexpr uint32_t kTitleMap = 648u; // the title screen is a field map with the event lock set: never a cutscene

    constexpr uint32_t kGuestTriangle = 0x10u, kGuestStart = 0x800u; // the game's pad words
#if defined(TOA_REGION_JP) && TOA_REGION_JP
    constexpr uint32_t kGuestConfirm = 0x20u; // Circle closes a message window (Cross cancels)
#else
    constexpr uint32_t kGuestConfirm = 0x40u; // Cross closes a message window (Circle cancels)
#endif
    constexpr uint16_t kHostTriangle = 1u << 12u;                                         // PadButton::Triangle

    constexpr auto kHold = std::chrono::milliseconds(2000);     // the ring's fill time
    constexpr auto kSkipCap = std::chrono::minutes(10);         // a run never lasts longer
    constexpr auto kCoverMax = std::chrono::milliseconds(1000); // the cover never stays longer than this after the run
    constexpr auto kFreezeWindow = std::chrono::milliseconds(3000); // freeze probe: game frames timed after the cover
    constexpr size_t kFreezeSlots = 512u;   // freeze probe: game frames timed per skip, at most
    constexpr uint32_t kArmFrames = 2u;     // "Skipping..." shown at normal pace before the run (the cover is up)
    constexpr uint32_t kCoverFrames = 4u;   // game frames the cover stays after the run, at least
    constexpr uint32_t kGraceFrames = 600u; // lock without the event bit / a load between two parts of one event
    constexpr uint32_t kFreeFrames = 3u;    // free control this many game frames in a row ends a run
    constexpr uint32_t kKindFrames = 2u;    // the ring survives a scene flicker this long
    constexpr uint32_t kConfirmGap = 2u;    // game frames between two confirm presses (the least: pressed, let go)
    constexpr uint32_t kStallFrames = 192u; // game frames in one unbroken message wait while confirming: stalled, stop
    constexpr uint32_t kTicks = 64u;        // field updates per game frame while skipping (only the last one is drawn)
    constexpr uint32_t kStartGap = 20u;     // game frames between two Start presses (movie)
    constexpr uint32_t kStartTries = 3u;
    constexpr uint32_t kNever = 0x7FFFFFFFu;
    using Clock = std::chrono::steady_clock;

    enum class Kind
    {
        None,
        Cutscene,
        Movie
    };

    enum class State
    {
        Idle,     // nothing; the ring starts when Triangle goes down in a skippable scene
        Filling,  // Triangle held, the ring fills
        Pulse,    // a movie: Start until the mode changes
        Arming,   // a cutscene: the cover is up, the run starts in kArmFrames
        Skipping, // the run
        Cover,    // the run ended: the cover stays until the GS thread has drawn past it
        Release,  // done or cancelled: wait for Triangle to be let go
    };

    struct Scene
    {
        uint32_t mode = 0u;
        bool ready = false;   // the mode's init has run
        bool loading = false; // a map loads (no field map object yet, or the map being entered is not the current one)
        bool menu = false;
        bool busy = false;
        bool cutscene = false;
        bool message = false; // a script thread waits for a message window
        bool title = false;   // the title screen's map
        bool gameTime = true; // every script thread waits for something that only game updates bring on
        bool choice = false;  // a script thread waits for a select window's answer
    };

    bool g_enabled = false;
    bool g_discard = false;
    // Gate knobs (tests only): TOA_CUTSCENE_SKIP_TEST=1x runs a skip at normal speed (no fast-forward, draws, sound:
    // the "full watch" with the same confirm presses); TOA_CUTSCENE_SKIP_DUMP=<file> writes EE RAM (32 MB) at each stop
    // (<file>.<n>, temp + rename).
    bool g_test1x = false;
    const char *g_dump = nullptr;
    uint32_t g_dumps = 0u;

    // shared with the pad filter (IOP thread), the GS thread (fence) and the overlay (main thread)
    std::atomic<bool> g_triangle{false}; // Triangle held by the player
    std::atomic<bool> g_drained{true};   // the GS thread has run everything queued up to the cover's last frame
    bool g_coverMarked = false;          // that mark is queued (once per cover)
    std::atomic<int64_t> g_coverEnd{0};  // steady clock: ui() shows no cover after it; 0 = no limit (ring, run)
    std::atomic<uint32_t> g_ui{0u};      // Show << 16 | progress in 1/1000

    // EE thread only
    State g_state = State::Idle;
    std::atomic<bool> g_skipNow{false}; // g_state == Skipping, for skipping() (autosave)
    std::atomic<uint32_t> g_runsEnded{0u}; // runStop calls, for runsEnded() (autosave)
    Kind g_kind = Kind::None;
    Clock::time_point g_since{};
    uint32_t g_frames = 0u;            // game frames in the state
    uint32_t g_offKind = 0u;           // Filling: game frames the scene was not the ring's kind
    uint32_t g_grace = 0u;             // game frames without the event lock while skipping
    uint32_t g_free = 0u;              // game frames in a row in free control while skipping
    uint32_t g_sincePress = kNever;    // game frames since the last injected press
    uint32_t g_stallPresses = 0u;      // confirm presses since the message wait last cleared
    uint32_t g_starts = 0u;            // Start presses in Pulse
    bool g_mask = false;               // Triangle kept from the game this frame
    bool g_built = false;              // the last pad build ended in padBuildHandler (else it was suspended in between)
    bool g_heldSeen = false;           // g_padHeld is this game frame's (from padBuildHandler or the first update more)
    bool g_rawTriangle = false;        // Triangle held in that build, before it was taken out
    uint32_t g_padHeld = 0u;           // what player 1 holds by the last real pad build (Triangle out while it is kept)
    uint32_t g_inject = 0u;            // the game's pad bits pressed this frame (one frame: an edge)
    int g_movieByte = -1;              // 0x5D66EC before it was set (restored when the movie skip ends), -1 none
    uint64_t g_padReads = 0u;          // native 0x40F calls
    uint64_t g_padReadsSeen = 0u;
    uint32_t g_loads = 0u;             // save states loaded so far (a new one: everything starts over)
    uint64_t g_runFrames = 0u;
    uint32_t g_runConfirms = 0u;
    uint32_t g_posesCut = 0u;            // ANIMCUT: bone pose calls left out in this run (stop line)
    uint32_t g_fxMoved = 0u;      // short effects of this run that took a repeat's slot
    uint32_t g_fxLeft = 0u;       // ... and those left out
    std::string g_fxLeftIds;      // " id" of each effect left out, once
    uint32_t g_runStartMap = 0u;
    bool g_inlineIop = true;             // TOA_CUTSCENE_SKIP_IOP=0 (tests): the IOP stays on its thread
    uint32_t g_tick = 0u;                // field updates run in this game frame
    bool g_clockHeld = false;            // a skipping game frame set g_clockSeen: its updates and the next frame count from there
    uint32_t g_clockLoads = 0u;          // loadCount() when g_clockSeen was set
    std::array<uint32_t, 2> g_clockSeen{}; // the clocks as put right at the last update's end (valid while g_clockHeld): fields since then are host time or a wait
    uint32_t g_clkStart = 0u, g_clkFrames = 0u, g_clkKept = 0u; // run: play time at the start, fields of its game frames, wait fields kept
    constexpr uint32_t kWaitFields = 2u; // one update this long waited for the game (a read after a load), not for the host
    bool g_mixCut = true;                // TOA_CUTSCENE_SKIP_MIXCUT=0: the sound engine mixes while skipping
    bool g_animCut = true;               // TOA_CUTSCENE_SKIP_ANIMCUT=0: every skipped update builds bone poses (default: only the drawn one)
    bool g_noDraw = false;               // TOA_CUTSCENE_SKIP_NODRAW=1 (v0.7.0 study): the field builds no picture while skipping
    uint32_t g_coverFrames = kCoverFrames;        // TOA_CUTSCENE_SKIP_COVERFRAMES=<1..8> (v0.7.0 study)
    std::chrono::milliseconds g_coverMax = kCoverMax; // TOA_CUTSCENE_SKIP_COVERMS=<100..1000> (v0.7.0 study)
    uint32_t g_ticks = kTicks;           // TOA_CUTSCENE_SKIP_TICKS=<1..64> (tests; 1 = no extra updates)
    uint32_t g_confirmGap = kConfirmGap; // TOA_CUTSCENE_SKIP_GAP=<2..60> (tests)

    bool inRam(uint32_t address, uint32_t size)
    {
        return address < PS2_RAM_SIZE && size <= PS2_RAM_SIZE - address;
    }
    uint32_t rd32(const uint8_t *rdram, uint32_t address)
    {
        uint32_t v = 0u;
        address &= 0x1FFFFFFu;
        if (inRam(address, 4u))
            std::memcpy(&v, rdram + address, 4u);
        return v;
    }
    uint32_t rd16(const uint8_t *rdram, uint32_t address)
    {
        uint16_t v = 0u;
        address &= 0x1FFFFFFu;
        if (inRam(address, 2u))
            std::memcpy(&v, rdram + address, 2u);
        return v;
    }
    void wr32(uint8_t *rdram, uint32_t address, uint32_t v)
    {
        address &= 0x1FFFFFFu;
        if (inRam(address, 4u))
            std::memcpy(rdram + address, &v, 4u);
    }

    // Script waits that only the field's own updates bring to an end: timers, actors, the camera, message windows. The
    // rest (voice and sound, loads, menus, movies) also needs the sound processor or the disc, which run by vblanks.
    bool onlyGameTime(uint32_t wait)
    {
        return wait <= 0xEu || wait == 0x13u || wait == 0x15u || wait == 0x17u || wait == 0x1Fu;
    }

    Scene readScene(const uint8_t *rdram)
    {
        Scene s;
        const uint32_t game = rd32(rdram, kGame) & 0x1FFFFFFu;
        if (game == 0u)
        {
            s.loading = true;
            return s;
        }
        const uint32_t word = rd16(rdram, game + kModeOff);
        s.mode = word & 0xFFFu;
        s.ready = (word & 0x8000u) != 0u;
        s.menu = rd32(rdram, kMenuOpen) != 0u;
        if (s.mode != kModeField)
            return s;
        const uint32_t fm = rd32(rdram, kFieldMap) & 0x1FFFFFFu;
        s.title = rd32(rdram, kCurMap) == kTitleMap;
        s.loading = !s.ready || fm == 0u || rd32(rdram, game + kNextMapOff) != rd32(rdram, kCurMap);
        if (s.loading || s.menu)
            return s;
        const uint32_t lock = rd32(rdram, fm + kLockOff);
        s.busy = lock != 0u || (rd32(rdram, fm + kTalkOff) & 1u) != 0u;
        s.cutscene = (lock & 2u) != 0u;
        const uint32_t scenario = rd32(rdram, fm + kScenarioOff) & 0x1FFFFFFu;
        if (scenario == 0u || !inRam(scenario + kThreadsOff, kThreadCount * kThreadSize))
            return s;
        for (uint32_t i = 0u; i < kThreadCount; ++i)
        {
            const uint32_t t = scenario + kThreadsOff + i * kThreadSize;
            if (rd32(rdram, t + kThreadActiveOff) == 0u)
                continue;
            const uint32_t wait = rd32(rdram, t + kThreadWaitOff);
            s.choice = s.choice || wait == 0x16u;
            s.gameTime = s.gameTime && onlyGameTime(wait);
            s.message = s.message || wait == 3u || wait == 0x17u || wait == 0x1Fu;
        }
        return s;
    }

    Kind kindOf(const Scene &s)
    {
        if (!s.ready)
            return Kind::None;
        if (s.mode == kModeMovie)
            return Kind::Movie;
        if (s.mode == kModeField && !s.loading && !s.title && s.cutscene && !s.choice)
            return Kind::Cutscene;
        return Kind::None;
    }

    // The frame counts above are for 30 game frames per second (the retail field). With field60 the field runs at 60 and
    // the counts double, so they last as long as on the PS2; battles, menus, skits and movies count as before.
    uint32_t tickScale(const uint8_t *rdram, const Scene &s)
    {
        const uint32_t sys = rd32(rdram, kSys) & 0x1FFFFFFu;
        return s.mode == kModeField && sys != 0u && inRam(sys, 0x6Cu) && rdram[sys + 0x68u] == 0u ? 2u : 1u;
    }

    void setUi(Show show, float progress)
    {
        const uint32_t p = progress <= 0.0f ? 0u : progress >= 1.0f ? 1000u : static_cast<uint32_t>(progress * 1000.0f);
        g_ui.store((static_cast<uint32_t>(show) << 16) | p, std::memory_order_relaxed);
    }

    // Freeze probe (TOA_CUTSCENE_SKIP_FREEZE=1, v0.7.0 study; counters only, nothing on screen): from a run's end it times the
    // cover (mark queued, GS thread past it, gone) and then, for kFreezeWindow after the cover, every game frame twice: when the
    // EE starts it, and when the GS thread reaches the work queued just before it. A long EE gap = the game stalls; a long GS
    // gap with short EE gaps = the GS thread drains; neither = a still picture. One summary line per skip.
    namespace freeze
    {
        bool g_on = false;
        Clock::time_point g_runEnd{}, g_mark{}, g_gone{};
        bool g_active = false, g_haveMark = false, g_haveGone = false, g_drainedAtGone = false;
        std::array<int64_t, kFreezeSlots> g_ee{};                 // EE thread only
        std::array<std::atomic<uint64_t>, kFreezeSlots> g_gs{};   // GS thread: gen << 48 | us after the run end + 1; 0 = not yet
        size_t g_n = 0u;
        std::atomic<uint32_t> g_gen{0u};                       // a new skip: late GS stores of the last one are dropped

        int64_t now() { return Clock::now().time_since_epoch().count(); }
        uint64_t stamp(uint64_t gen, int64_t base, int64_t t)
        {
            const int64_t us = std::chrono::duration_cast<std::chrono::microseconds>(Clock::duration(t - base)).count();
            return gen << 48 | ((static_cast<uint64_t>(std::max<int64_t>(us, 0)) + 1u) & 0xFFFFFFFFFFFFull);
        }
        double ms(int64_t a, int64_t b) { return std::chrono::duration<double, std::milli>(Clock::duration(b - a)).count(); }

        void runEnded(Clock::time_point t)
        {
            if (!g_on)
                return;
            g_runEnd = t;
            g_active = true;
            g_haveMark = g_haveGone = g_drainedAtGone = false;
            g_n = 0u;
            g_gen.fetch_add(1u, std::memory_order_acq_rel);
            for (auto &v : g_gs)
                v.store(0, std::memory_order_relaxed);
        }
        void marked()
        {
            if (g_active && !g_haveMark)
                g_mark = Clock::now(), g_haveMark = true;
        }
        void coverGone(bool drained)
        {
            if (g_active && !g_haveGone)
                g_gone = Clock::now(), g_haveGone = true, g_drainedAtGone = drained;
        }
        void report(int64_t endT)
        {
            g_active = false;
            const int64_t start = g_gone.time_since_epoch().count();
            double eeMax = 0.0, gsMax = 0.0;
            uint32_t eeLong = 0u, gsLong = 0u, gsMissing = 0u;
            int64_t lastEe = start, lastGs = start;
            for (size_t i = 0; i < g_n; ++i)
            {
                const double e = ms(lastEe, g_ee[i]);
                eeMax = std::max(eeMax, e);
                eeLong += e > 100.0 ? 1u : 0u;
                lastEe = g_ee[i];
                const uint64_t w = g_gs[i].load();
                if (w == 0u || (w >> 48) != (g_gen.load(std::memory_order_relaxed) & 0xFFFFu))
                {
                    ++gsMissing;
                    continue;
                }
                const int64_t g = g_runEnd.time_since_epoch().count() +
                                  std::chrono::duration_cast<Clock::duration>(
                                      std::chrono::microseconds(static_cast<int64_t>((w & 0xFFFFFFFFFFFFull) - 1u))).count();
                const double d = ms(lastGs, g);
                gsMax = std::max(gsMax, d);
                gsLong += d > 100.0 ? 1u : 0u;
                lastGs = g;
            }
            const double tail = ms(lastEe, endT); // a stall that runs past the window
            eeMax = std::max(eeMax, tail);
            eeLong += tail > 100.0 ? 1u : 0u;
            const int64_t end = g_runEnd.time_since_epoch().count();
            std::fprintf(stderr,
                         "[cutscene-skip] freeze: cover mark %.0f ms, gone %.0f ms (%s); then %zu game frames in %.0f ms: "
                         "EE gap max %.0f ms (%u over 100), GS gap max %.0f ms (%u over 100, %u not reached)\n",
                         g_haveMark ? ms(end, g_mark.time_since_epoch().count()) : -1.0, ms(end, start),
                         g_drainedAtGone ? "drained" : "cap", g_n, std::chrono::duration<double, std::milli>(kFreezeWindow).count(),
                         eeMax, eeLong, gsMax, gsLong, gsMissing);
        }
        void gameFrame()
        {
            if (!g_active || !g_haveGone)
                return;
            const int64_t t = now();
            if (Clock::time_point(Clock::duration(t)) - g_gone > kFreezeWindow || g_n >= kFreezeSlots)
            {
                report(t);
                return;
            }
            const size_t i = g_n++;
            g_ee[i] = t;
            const uint64_t gen = g_gen.load(std::memory_order_relaxed) & 0xFFFFu;
            const int64_t base = g_runEnd.time_since_epoch().count();
            if (!GSThreadedBackend::EnqueueInOrderOnActive([i, gen, base](GSRasterBackend &) { g_gs[i].store(stamp(gen, base, now())); }))
                g_gs[i].store(stamp(gen, base, t)); // no GS thread: the work runs on the EE thread
        }
    }

    void enter(State state)
    {
        g_state = state;
        g_skipNow.store(state == State::Skipping, std::memory_order_relaxed);
        g_frames = 0u;
        g_offKind = 0u;
        g_starts = 0u;
        g_sincePress = kNever;
        g_stallPresses = 0u;
    }

    void restoreMovieByte(uint8_t *rdram)
    {
        if (g_movieByte >= 0)
            rdram[kMovieMaySkip & 0x1FFFFFFu] = static_cast<uint8_t>(g_movieByte);
        g_movieByte = -1;
    }

    void allowMovieSkip(uint8_t *rdram)
    {
        uint8_t &b = rdram[kMovieMaySkip & 0x1FFFFFFu];
        if (g_movieByte < 0)
            g_movieByte = b;
        b = 1u;
    }

    void dumpRam(const uint8_t *rdram)
    {
        if (!g_dump || !*g_dump)
            return;
        const std::string path = std::string(g_dump) + "." + std::to_string(g_dumps++);
        const std::string temp = path + ".tmp";
        bool ok = false;
        if (std::FILE *f = std::fopen(temp.c_str(), "wb"))
        {
            ok = std::fwrite(rdram, 1u, PS2_RAM_SIZE, f) == PS2_RAM_SIZE;
            ok = std::fclose(f) == 0 && ok;
        }
        ok = ok && std::rename(temp.c_str(), path.c_str()) == 0;
        std::fprintf(stderr, "[cutscene-skip] RAM %s %s\n", ok ? "written to" : "NOT written:", path.c_str());
    }

    // The run's fast way, all of it on or off: no pacing, draws dropped, the sound muted, the IOP on the EE thread.
    void fastMode(bool on)
    {
        if (on)
            ps2x::ff::setSkip(true);
        ps2x::ff::setDiscardDraws(on && g_discard);
        if (!on)
            ps2x::ff::setSkip(false);
        ps2_audio_sink::setSkipMute(on);
        ps2x::iop::cri::setQuietMix(on && g_mixCut);
        ps2x::iop::IopSubsystem::setInlineBatches(on && g_inlineIop);
    }

    void runStart(uint8_t *rdram)
    {
        g_runFrames = 0u;
        g_runConfirms = 0u;
        g_posesCut = 0u;
        g_fxMoved = g_fxLeft = 0u;
        g_fxLeftIds.clear();
        g_runStartMap = rd32(rdram, kCurMap);
        g_padReadsSeen = g_padReads;
        g_grace = 0u;
        g_free = 0u;
        g_since = Clock::now();
        {
            const uint32_t g = rd32(rdram, kGame) & 0x1FFFFFFu;
            g_clkStart = g && inRam(g, kClocksOff + 8u) ? rd32(rdram, g + kClocksOff + 4u) : 0u;
            g_clkFrames = g_clkKept = 0u;
        }
        if (!g_test1x)
            fastMode(true);
        std::fprintf(stderr, "[cutscene-skip] run%s: map %u\n", g_test1x ? " (test: normal speed)" : "", g_runStartMap);
    }

    void runStop(uint8_t *rdram, const char *why, const Scene &s)
    {
        fastMode(false);
        g_runsEnded.fetch_add(1u, std::memory_order_relaxed);
        restoreMovieByte(rdram);
        const double secs = std::chrono::duration<double>(Clock::now() - g_since).count();
        std::fprintf(stderr, "[cutscene-skip] stop (%s): %.1f s, %llu game frames, %u confirms, map %u -> %u, mode %u%s\n", why,
                     secs, static_cast<unsigned long long>(g_runFrames), g_runConfirms, g_runStartMap, rd32(rdram, kCurMap),
                     s.mode, g_animCut ? (", poses cut " + std::to_string(g_posesCut)).c_str() : "");
        {
            const uint32_t g = rd32(rdram, kGame) & 0x1FFFFFFu;
            const uint32_t now = g && inRam(g, kClocksOff + 8u) ? rd32(rdram, g + kClocksOff + 4u) : 0u;
            std::fprintf(stderr, "[cutscene-skip] clock: play time %+lld fields, game frames %u fields, waits kept %u\n",
                         static_cast<long long>(now) - static_cast<long long>(g_clkStart), g_clkFrames, g_clkKept);
        }
        std::fprintf(stderr, "[cutscene-skip] short effects: %u took a repeat's slot, %u left out%s%s\n", g_fxMoved, g_fxLeft,
                     g_fxLeft ? ", ids" : "", g_fxLeftIds.c_str());
        dumpRam(rdram);
        g_coverMarked = false;
        enter(State::Cover);
        g_since = Clock::now();
        g_coverEnd.store((g_since + g_coverMax).time_since_epoch().count(), std::memory_order_relaxed);
        freeze::runEnded(g_since);
    }

    // A save state was loaded: the game is another moment, so a ring or a run from before it ends here. The movie byte came
    // with the state and stays as it is.
    void stateLoaded(const uint8_t *rdram)
    {
        g_movieByte = -1;
        if (g_state == State::Skipping)
        {
            fastMode(false);
            std::fprintf(stderr, "[cutscene-skip] stop (state loaded): map %u\n", rd32(rdram, kCurMap));
        }
        if (g_state != State::Idle)
        {
            setUi(Show::None, 0.0f);
            enter(State::Release);
        }
    }

    // Once per game frame on the EE thread, before Game_Frame runs. What it decides (g_mask, g_inject) goes into this
    // frame's pad words right after the game builds them (padBuildHandler), so the scene it read is the one that sees it.
    // Also before every update more while skipping (real = false): no pad build comes then, so the frame's pad state stays.
    void frame(uint8_t *rdram, bool real = true)
    {
        if (const uint32_t loads = ps2x::savestate::loadCount(); loads != g_loads)
        {
            g_loads = loads;
            stateLoaded(rdram);
        }
        const Scene s = readScene(rdram);
        const Kind kind = kindOf(s);
        const uint32_t k = tickScale(rdram, s);
        const bool held = g_triangle.load(std::memory_order_relaxed);
        const uint32_t pad = rd32(rdram, kPadTable) & 0x1FFFFFFu;
        const bool padWords = pad != 0u && inRam(pad, 0x7Cu);
        const bool gameSawTriangle = g_built ? g_rawTriangle : padWords && (rd32(rdram, pad + kHeldOff) & kGuestTriangle) != 0u;
        g_inject = 0u;
        if (real)
            freeze::gameFrame();
        ++g_frames;
        if (g_sincePress < kNever)
            ++g_sincePress;
        switch (g_state)
        {
        case State::Idle:
            if (held && kind != Kind::None)
            {
                g_kind = kind;
                enter(State::Filling);
                g_since = Clock::now();
                g_coverEnd.store(0, std::memory_order_relaxed);
                setUi(Show::Ring, 0.0f);
            }
            break;
        case State::Filling:
        {
            g_offKind = kind == g_kind ? 0u : g_offKind + 1u;
            if (!held || g_offKind > kKindFrames * k)
            {
                setUi(Show::None, 0.0f);
                enter(State::Release);
                break;
            }
            const float progress = std::chrono::duration<float>(Clock::now() - g_since).count() /
                                   std::chrono::duration<float>(kHold).count();
            if (progress < 1.0f || g_offKind != 0u)
            {
                setUi(Show::Ring, progress < 1.0f ? progress : 1.0f);
                break;
            }
            if (g_kind == Kind::Cutscene)
            {
                setUi(Show::Skipping, 1.0f);
                enter(State::Arming);
            }
            else
            {
                setUi(Show::Ring, 1.0f);
                std::fprintf(stderr, "[cutscene-skip] movie: Start (the game's own skip)\n");
                enter(State::Pulse);
            }
            break;
        }
        case State::Pulse:
        {
            if (s.mode != kModeMovie || (g_starts >= kStartTries && g_sincePress >= kStartGap))
            {
                restoreMovieByte(rdram);
                setUi(Show::None, 0.0f);
                enter(State::Release);
                break;
            }
            allowMovieSkip(rdram);
            if (g_starts < kStartTries && g_sincePress >= kStartGap)
            {
                g_inject = kGuestStart;
                g_sincePress = 0u;
                ++g_starts;
            }
            break;
        }
        case State::Arming:
            if (kind != Kind::Cutscene)
            {
                setUi(Show::None, 0.0f);
                enter(State::Release);
                break;
            }
            if (g_frames >= kArmFrames * k)
            {
                runStart(rdram);
                enter(State::Skipping);
            }
            break;
        case State::Skipping:
        {
            ++g_runFrames;
            const bool padRead = g_padReads != g_padReadsSeen;
            g_padReadsSeen = g_padReads;
            const bool field = s.ready && s.mode == kModeField && !s.loading;
            g_free = field && !s.busy && !s.menu ? g_free + 1u : 0u;
            const char *why = nullptr;
            if (Clock::now() - g_since > kSkipCap)
                why = "10 minute cap";
            else if (s.choice)
                why = "a choice";
            else if (padRead)
                why = "a script reads the pad";
            else if (s.mode == kModeBattle)
                why = "battle";
            else if (s.mode == kModeWorldMap)
                why = "world map";
            else if (s.mode == kModeSkit)
                why = "a skit"; // it plays normally
            else if (s.title || (s.ready && s.mode <= 3u))
                why = "the title screen";
            else if (s.ready && s.mode >= 0x11u)
                why = "staff roll or minigame"; // 0x11 staff roll, 0x12 / 0x13 minigames: the player's again
            else if (s.menu)
                why = "camp menu";
            else if (g_free > kFreeFrames * k)
                why = "free control";
            else if (g_stallPresses * g_confirmGap > kStallFrames)
                why = "a message window does not close";
            if (why)
            {
                runStop(rdram, why, s);
                break;
            }
            if (field && s.cutscene)
            {
                g_grace = 0u;
                if (!s.message)
                    g_stallPresses = 0u;
                else if (g_sincePress >= g_confirmGap * k)
                {
                    g_inject = kGuestConfirm;
                    g_sincePress = 0u;
                    ++g_stallPresses;
                    ++g_runConfirms;
                }
            }
            else if (s.ready && s.mode == kModeMovie)
            {
                g_grace = 0u;
                allowMovieSkip(rdram);
                if (g_sincePress >= kStartGap)
                {
                    g_inject = kGuestStart;
                    g_sincePress = 0u;
                }
            }
            else if (++g_grace > kGraceFrames * k)
            {
                runStop(rdram, "no event lock", s); // a lock without the event bit, a load or another mode too long
                break;
            }
            if (s.mode != kModeMovie)
                restoreMovieByte(rdram); // a movie skipped inside the run: its byte back once it is over
            break;
        }
        case State::Cover:
            // The cover goes once the GS thread has run the first kCoverFrames frames after the run: until then the screen can
            // still show a picture from before it (the run's draws were dropped, so the display buffers kept it).
            if (g_frames < g_coverFrames * k && Clock::now() - g_since <= g_coverMax)
                break;
            if (!g_coverMarked)
            {
                g_coverMarked = true;
                freeze::marked();
                g_drained.store(false, std::memory_order_relaxed);
                if (!GSThreadedBackend::EnqueueInOrderOnActive([](GSRasterBackend &) { g_drained.store(true, std::memory_order_release); }))
                    g_drained.store(true, std::memory_order_relaxed);
            }
            if (g_drained.load(std::memory_order_acquire) || Clock::now() - g_since > g_coverMax)
            {
                freeze::coverGone(g_drained.load(std::memory_order_acquire));
                setUi(Show::None, 0.0f);
                enter(State::Release);
            }
            break;
        case State::Release:
            if (!held && !gameSawTriangle)
                enter(State::Idle);
            break;
        }
        // Triangle stays away from the game from the ring's start until it is let go and the game's own pad words show
        // that too (they lag the host by a frame or two). Idle never masks: in free control it opens the camp menu as
        // always. The bit goes into "held" before the build, so it is "previous held" in it: no new press can come out,
        // also when the build is suspended half-way and ends without padBuildHandler.
        g_mask = g_state != State::Idle;
        if (!real)
            return;
        if (g_mask && padWords)
            wr32(rdram, pad + kHeldOff, rd32(rdram, pad + kHeldOff) | kGuestTriangle);
        g_built = false;
        g_heldSeen = false;
    }

    void clockHold(uint8_t *rdram);
    void clockMark(uint8_t *rdram);
    void gameFrameHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kGameFrame)
        {
            clockHold(rdram);
            g_tick = 0u;
            frame(rdram);
            clockMark(rdram);
        }
        sub_0011A270_0x11a270(rdram, ctx, runtime);
    }

    // After the game built the pad words: Triangle out, the injected press in (port 0 = player 1). An injected bit is
    // held + pressed + repeat for this frame only; the next build sees it in "previous" and reports its release.
    void padBuildHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const bool entry = ctx->pc == kPadBuild;
        const uint32_t back = GPR_U32(ctx, 31);
        sub_00330490_0x330490(rdram, ctx, runtime);
        if (!entry || ctx->pc != back) // suspended half-way: the words are not built yet, the rest runs without this handler
            return;
        const uint32_t pad = rd32(rdram, kPadTable) & 0x1FFFFFFu;
        if (pad == 0u || !inRam(pad, 0x7Cu))
            return;
        g_rawTriangle = (rd32(rdram, pad + kHeldOff) & kGuestTriangle) != 0u;
        g_built = true;
        g_heldSeen = true;
        g_padHeld = rd32(rdram, pad + kHeldOff) & (g_mask ? ~kGuestTriangle : ~0u);
        if (!g_mask && g_inject == 0u)
            return;
        for (const uint32_t off : {kHeldOff, kPressedOff, kReleasedOff, kRepeatOff})
        {
            uint32_t v = rd32(rdram, pad + off);
            if (g_mask)
                v &= ~kGuestTriangle;
            if (off != kReleasedOff)
                v |= g_inject;
            wr32(rdram, pad + off, v);
        }
    }

    float rdF(const uint8_t *rdram, uint32_t address)
    {
        const uint32_t v = rd32(rdram, address);
        float f = 0.0f;
        std::memcpy(&f, &v, 4u);
        return f;
    }

    // What Game_Frame itself does per game frame besides the mode's update, for an update more: the pad words of player 1
    // (what the player holds stays held, so it is no new press when control comes back; the skip's own press is an edge as
    // always) and the five timers.
    // The vblank handler counts every field into the two clocks (play time); Game_Frame's timers count a fixed step per
    // game frame (FUN_0032e140: (60 / rate) x (vblanks + 1)). A watched scene waits the same vblanks + 1 fields every game
    // frame, so both advance alike. A skipping game frame runs many updates and lasts several times as long, and the clocks
    // would count the extra fields: play time ahead of the timers (battle-tutorial at 64 updates: 52 fields). While
    // skipping, each game frame counts vblanks + 1 fields from where the last one left them, as a watched one does.
    void clockOff(uint8_t *rdram, uint32_t &game, uint32_t &fields)
    {
        game = rd32(rdram, kGame) & 0x1FFFFFFu;
        const uint32_t sys = rd32(rdram, kSys) & 0x1FFFFFFu;
        fields = sys != 0u && inRam(sys, 0x70u) ? rdram[sys + 0x68u] + 1u : 0u;
        if (game == 0u || !inRam(game, kClocksOff + 8u) || fields > 4u) // 0xFF + 1: a movie (no fixed field step)
            fields = 0u;
    }
    void clockHold(uint8_t *rdram) // a real game frame starts
    {
        uint32_t game = 0u, fields = 0u;
        clockOff(rdram, game, fields);
        if (g_state == State::Skipping)
            g_clkFrames += fields;
        if (g_clockHeld && g_tick != 0u && fields != 0u && ps2x::savestate::loadCount() == g_clockLoads) // g_tick: the last frame ran extra updates (a load or a wait keeps its real fields)
            for (uint32_t i = 0u; i < 2u; ++i)
                if (const uint32_t at = game + kClocksOff + 4u * i, now = rd32(rdram, at); now >= g_clockSeen[i]) // below: set back by the game or a cheat
                {
                    const bool wait = now - g_clockSeen[i] >= fields + kWaitFields;
                    if (wait && i == 1u)
                        g_clkKept += now - g_clockSeen[i] - fields;
                    wr32(rdram, at, std::min(g_clockSeen[i] + (wait ? now - g_clockSeen[i] : fields), kClockMax));
                }
        g_clockHeld = false;
    }
    void clockMark(uint8_t *rdram) // after frame(): the run goes on in this game frame
    {
        if (g_state != State::Skipping || g_test1x || readScene(rdram).mode != kModeField)
            return;
        uint32_t game = 0u, fields = 0u;
        clockOff(rdram, game, fields);
        if (fields == 0u)
            return;
        for (uint32_t i = 0u; i < 2u; ++i)
            g_clockSeen[i] = rd32(rdram, game + kClocksOff + 4u * i);
        g_clockHeld = true;
        g_clockLoads = ps2x::savestate::loadCount();
    }

    void frameAround(uint8_t *rdram)
    {
        const uint32_t pad = rd32(rdram, kPadTable) & 0x1FFFFFFu;
        if (pad != 0u && inRam(pad, 0x7Cu))
        {
            if (!g_heldSeen) // this frame's build was suspended half-way (no handler at its end): its words, as built
            {
                g_padHeld = rd32(rdram, pad + kHeldOff) & (g_mask ? ~kGuestTriangle : ~0u);
                g_heldSeen = true;
            }
            const uint32_t was = rd32(rdram, pad + kHeldOff), held = g_padHeld | g_inject;
            wr32(rdram, pad + kHeldOff, held);
            wr32(rdram, pad + kHeldOff + 4u, was);
            wr32(rdram, pad + kPressedOff, g_inject); // a press as padBuildHandler gives it, also while the player holds it
            wr32(rdram, pad + kReleasedOff, was & ~held & ~kGuestTriangle);
            wr32(rdram, pad + kRepeatOff, g_inject);
        }
        const uint32_t sys = rd32(rdram, kSys) & 0x1FFFFFFu;
        const uint32_t timers = (rd32(rdram, kGame) & 0x1FFFFFFu) + kTimersOff;
        const float step = rdF(rdram, sys + 0x70u);
        for (const auto &[off, up] : {std::pair{0u, true}, {4u, false}, {8u, true}, {12u, false}, {0x1Cu, true}})
        {
            const float f = rdF(rdram, timers + off) + (up ? step : -step);
            const float v = std::clamp(f, 0.0f, 9999999.0f);
            uint32_t w = 0u;
            std::memcpy(&w, &v, 4u);
            wr32(rdram, timers + off, w);
        }
        // The play time counts the fields the update stands for, as it does in a scene that is watched.
        g_clkFrames += rdram[sys + 0x68u] + 1u;
        for (uint32_t i = 0u; i < 2u; ++i)
        {
            const uint32_t clock = (rd32(rdram, kGame) & 0x1FFFFFFu) + kClocksOff + 4u * i, now = rd32(rdram, clock);
            const uint32_t add = rdram[sys + 0x68u] + 1u;
            // Held: the clock is put right after every update (a state saved now keeps no host time); fields since the last
            // update are dropped (host time) unless they are a wait of the game's. Below g_clockSeen: set back, followed.
            uint32_t v = now + add;
            if (g_clockHeld && ps2x::savestate::loadCount() == g_clockLoads && now >= g_clockSeen[i])
            {
                const uint32_t waited = now - g_clockSeen[i] >= kWaitFields ? now - g_clockSeen[i] : 0u;
                if (i == 1u)
                    g_clkKept += waited;
                v = g_clockSeen[i] + waited + add;
            }
            v = std::min(v, kClockMax);
            wr32(rdram, clock, v);
            if (g_clockHeld)
                g_clockSeen[i] = v;
        }
    }

    // The game takes its sound requests from a fixed pool that only the sound thread refills, and drops a request (a
    // stop too) when the pool is empty.
    bool soundRoom(const uint8_t *rdram)
    {
        uint32_t n = 0u;
        for (uint32_t at = rd32(rdram, kSoundFree) & 0x1FFFFFFu; n < kSoundRoom && at != 0u && inRam(at, 0x18u);
             at = rd32(rdram, at + 0x14u) & 0x1FFFFFFu)
            ++n;
        return n >= kSoundRoom;
    }

    // While skipping the field runs several whole updates per game frame, at the normal game step, and only the last one is
    // drawn and shown: Game_Frame's first call after the update goes back to the update instead. That is done in the
    // game's own flow (pc and ra), because an update is often suspended by the scheduler half-way and its rest then runs
    // without any handler around it. Every update goes through frame() first, so each stop is seen on the update it
    // belongs to.
    void afterTickHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kNextCall && GPR_U32(ctx, 31) == kNextCallReturn && g_state == State::Skipping && !g_test1x &&
            g_tick + 1u < g_ticks)
        {
            const Scene s = readScene(rdram);
            if (s.mode == kModeField && !s.loading && !s.menu && s.cutscene && s.gameTime && soundRoom(rdram) &&
                (rd32(rdram, (rd32(rdram, kGame) & 0x1FFFFFFu) + kTickOff) & 0x1FFFFFFu) == kFieldTick)
            {
                frame(rdram, false);
                if (g_state == State::Skipping)
                {
                    ++g_tick;
                    frameAround(rdram);
                    SET_GPR_U32(ctx, 31, kAfterTick);
                    ctx->pc = kFieldTick;
                    return;
                }
            }
        }
        sub_0033F750_0x33f750(rdram, ctx, runtime);
    }

    // The game gives a short effect (slot 0xFF) one of the slots 7-14 until the effect has ended. With all eight taken it
    // falls back to slot 0 and forgets the effect there, which then can never be stopped: a loop would go on for good. A
    // skip fires a scene's effects faster than they end, so while skipping a ninth one takes the slot of an effect that
    // sounds already under its own id, else of any id that is there twice. The game stops what a named slot holds (the
    // request its own stop function sends) before it plays there.
    // No effect is lost that way but a repeat. Eight different ones: it is left out, with the answer the game gives for an
    // effect it could not start.
    bool noSlot(const uint8_t *rdram, R5900Context *ctx)
    {
        if (ctx->pc != kEffectPlay || g_state != State::Skipping || g_test1x || (GPR_U32(ctx, 10) & 0xFFFFu) != 0xFFu ||
            ps2x::savestate::loadCount() != g_loads) // a state was loaded since frame() ran: the run is over
            return false;
        const auto id = [&](uint32_t i) { return rd16(rdram, kEffectSlots + 8u * i + 2u); };
        uint32_t slot = 0u;
        for (uint32_t i = 7u; i < 15u; ++i)
        {
            if (rd16(rdram, kEffectSlots + 8u * i) == 0u)
                return false;
            if (id(i) == (GPR_U32(ctx, 4) & 0xFFFFu))
                slot = i;
        }
        for (uint32_t i = 7u; i < 15u && slot == 0u; ++i)
            for (uint32_t j = i + 1u; j < 15u; ++j)
                if (id(i) == id(j))
                    slot = i;
        if (slot != 0u)
        {
            ++g_fxMoved;
            SET_GPR_U32(ctx, 10, slot);
            return false;
        }
        ++g_fxLeft;
        if (const std::string one = " " + std::to_string(GPR_U32(ctx, 4) & 0xFFFFu); (g_fxLeftIds + " ").find(one + " ") == std::string::npos)
            g_fxLeftIds += one;
        SET_GPR_U32(ctx, 2, 0xFFu);
        ctx->pc = GPR_U32(ctx, 31);
        return true;
    }

    // While skipping nothing the field draws is shown (the cover is up): its draw (camera, world, objects, 2D) is not built
    // at all. The first game frame after the stop draws again.
    // While skipping, an update that is not the last of its game frame builds no bone poses: nothing draws them, and the
    // last update builds them from the same keyframes and time. Neither function's result is read by its callers.
    bool animCut(R5900Context *ctx, uint32_t pc)
    {
        if (ctx->pc != pc || !g_animCut || g_state != State::Skipping || g_test1x || g_tick + 1u >= g_ticks ||
            ps2x::savestate::loadCount() != g_loads)
            return false;
        ctx->pc = GPR_U32(ctx, 31);
        ++g_posesCut;
        return true;
    }
    void animInterpHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!animCut(ctx, kAnimInterp))
            sub_00335D50_0x335d50(rdram, ctx, runtime);
    }
    void animMatricesHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!animCut(ctx, kAnimMatrices))
            sub_0011DA70_0x11da70(rdram, ctx, runtime);
    }

    void fieldDrawHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kFieldDraw && g_noDraw && g_state == State::Skipping && !g_test1x &&
            ps2x::savestate::loadCount() == g_loads)
        {
            ctx->pc = GPR_U32(ctx, 31);
            return;
        }
        sub_00215910_0x215910(rdram, ctx, runtime);
    }

    void effectPlayHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!noSlot(rdram, ctx))
            sub_003383F0_0x3383f0(rdram, ctx, runtime);
    }

    void padNativeHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kPadNative)
            ++g_padReads;
        sub_00260AC0_0x260ac0(rdram, ctx, runtime);
    }

    // IOP thread, every poll of player 1's pad: only reads Triangle (the game's pad words are changed in the game).
    uint16_t padFilter(uint16_t buttons)
    {
        g_triangle.store((buttons & kHostTriangle) != 0u, std::memory_order_relaxed);
        return buttons;
    }
}

bool inEventCutscene(const uint8_t *rdram)
{
    const Scene s = readScene(rdram);
    return s.ready && s.mode == kModeField && !s.loading && !s.title && s.cutscene && !s.choice;
}

void install(PS2Runtime &runtime, bool nativeRenderer)
{
    const char *value = std::getenv("TOA_CUTSCENE_SKIP");
    if (value && (std::strcmp(value, "0") == 0 || std::strcmp(value, "off") == 0 || std::strcmp(value, "false") == 0))
    {
        std::fprintf(stderr, "[cutscene-skip] off (TOA_CUTSCENE_SKIP=%s)\n", value);
        return;
    }
    const char *test = std::getenv("TOA_CUTSCENE_SKIP_TEST");
    g_test1x = test && std::strcmp(test, "1x") == 0;
    g_dump = std::getenv("TOA_CUTSCENE_SKIP_DUMP");
    const char *discard = std::getenv("TOA_CUTSCENE_SKIP_DISCARD");
    const char *inlineIop = std::getenv("TOA_CUTSCENE_SKIP_IOP");
    g_inlineIop = !(inlineIop && std::strcmp(inlineIop, "0") == 0);
    if (const char *gap = std::getenv("TOA_CUTSCENE_SKIP_GAP"); gap && *gap)
        g_confirmGap = static_cast<uint32_t>(std::clamp(std::atoi(gap), 2, 60));
    g_discard = nativeRenderer && !(discard && std::strcmp(discard, "0") == 0);
    if (!runtime.replaceFunction(kGameFrame, &gameFrameHandler))
    {
        std::fprintf(stderr, "[cutscene-skip] could not bind 0x%x: no cutscene skip\n", kGameFrame);
        return;
    }
    if (!runtime.replaceFunction(kPadBuild, &padBuildHandler))
    {
        // without the pad builder nothing it decides reaches the game: Game_Frame back as it was, no skip
        runtime.replaceFunction(kGameFrame, &sub_0011A270_0x11a270);
        std::fprintf(stderr, "[cutscene-skip] could not bind 0x%x: no cutscene skip\n", kPadBuild);
        return;
    }
    if (const char *ticks = std::getenv("TOA_CUTSCENE_SKIP_TICKS"); ticks && *ticks)
        g_ticks = static_cast<uint32_t>(std::clamp(std::atoi(ticks), 1, 64));
    const bool nextBound = runtime.replaceFunction(kNextCall, &afterTickHandler);
    if (!nextBound)
        std::fprintf(stderr, "[cutscene-skip] could not bind 0x%x: one update per game frame while skipping\n", kNextCall);
    if (const char *f = std::getenv("TOA_CUTSCENE_SKIP_FREEZE"); f && *f == '1')
        freeze::g_on = true;
    if (const char *c = std::getenv("TOA_CUTSCENE_SKIP_COVERFRAMES"); c && *c)
        g_coverFrames = static_cast<uint32_t>(std::clamp(std::atoi(c), 1, 8));
    if (const char *c = std::getenv("TOA_CUTSCENE_SKIP_COVERMS"); c && *c)
        g_coverMax = std::chrono::milliseconds(std::clamp(std::atoi(c), 100, 1000));
    if (const char *mix = std::getenv("TOA_CUTSCENE_SKIP_MIXCUT"); mix && *mix == '0')
        g_mixCut = false;
    if (const char *cut = std::getenv("TOA_CUTSCENE_SKIP_ANIMCUT"); cut && *cut == '0')
        g_animCut = false;
    if (const char *noDraw = std::getenv("TOA_CUTSCENE_SKIP_NODRAW"); noDraw && *noDraw == '1')
        g_noDraw = true;
    if (!nextBound) // one update per game frame: g_tick stays 0, so every update is the drawn one; no cut
        g_animCut = false;
    if (g_animCut && (!runtime.replaceFunction(kAnimInterp, &animInterpHandler) ||
                      !runtime.replaceFunction(kAnimMatrices, &animMatricesHandler)))
    {
        g_animCut = false;
        std::fprintf(stderr, "[cutscene-skip] could not bind 0x%x / 0x%x: every update builds the bone poses\n", kAnimInterp,
                     kAnimMatrices);
    }
    if (g_animCut)
        std::fprintf(stderr, "[cutscene-skip] anim cut: bone poses only on the drawn update\n");
    if (g_noDraw && !runtime.replaceFunction(kFieldDraw, &fieldDrawHandler))
        std::fprintf(stderr, "[cutscene-skip] could not bind 0x%x: the field still draws while skipping\n", kFieldDraw);
    if (!runtime.replaceFunction(kEffectPlay, &effectPlayHandler))
        std::fprintf(stderr, "[cutscene-skip] could not bind 0x%x: short effects are not limited while skipping\n",
                     kEffectPlay);
    if (!runtime.replaceFunction(kPadNative, &padNativeHandler))
        std::fprintf(stderr, "[cutscene-skip] could not bind 0x%x: a skip does not stop where a script reads the pad\n",
                     kPadNative);
    ps2_host_input::setButtonFilter(&padFilter);
    g_enabled = true;
    std::fprintf(stderr, "[cutscene-skip] on: hold Triangle 2 s in a cutscene or movie (draws dropped while "
                         "skipping: %s%s)\n", g_discard ? "yes" : "no", g_test1x ? ", test: runs at normal speed" : "");
}

bool skipping() noexcept
{
    return g_skipNow.load(std::memory_order_relaxed);
}

uint32_t runsEnded() noexcept
{
    return g_runsEnded.load(std::memory_order_relaxed);
}

Ui ui() noexcept
{
    Ui out;
    if (!g_enabled)
        return out;
    // The cover's limit holds here as well, for a game that makes no frames after the run (a long load): main thread.
    if (const int64_t end = g_coverEnd.load(std::memory_order_relaxed); end != 0 && Clock::now().time_since_epoch().count() > end)
        return out;
    const uint32_t v = g_ui.load(std::memory_order_relaxed);
    out.show = static_cast<Show>(v >> 16);
    out.progress = static_cast<float>(v & 0xFFFFu) / 1000.0f;
    return out;
}
}
