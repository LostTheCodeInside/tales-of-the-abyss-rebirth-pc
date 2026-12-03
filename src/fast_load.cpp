// Finding 009, "Fast loading". Two waits of the console the port does not need, cut only where nothing in flight
// depends on them (on by default since 2026-11-14: PS2X_FAST_LOAD=0 or toa.ini [Game] FastLoad=0 turns it off; =log adds diagnostics,
// =log0 the same diagnostics with everything at the game's pace; the world map included):
//
// Map change. A field map load (sub_00217380) is EE work: thread 1 never blocks while it decodes and sets up the
// map; the vblanks it takes come from the EE cycles the port charges per loop back-edge (g_ps2xEeLoopCycles). While a
// field (or the world map) loads another field map, loops are charged at most g_loadLoop cycles (4), so the load needs
// fewer vblanks; the charge is restored when the map is current or after kMaxTicks vblanks. CRI's file server thread
// (thread 6, entry 0x1E05B8, one chunk per pass) also skips its sleep (sub_001E0958) when the pass it just ran read a
// sector and no sound slot still holds a bank to upload (finding 020: a bank's upload runs one job per vblank and the
// reads after it must not outrun it); at most kBurst passes per wake-up. A battle's way back to the world map is cut
// the same way, with the game's loop charge while a bank uploads. Fades, animations, movies, the battles themselves and
// loading a save from the title keep the game's pace.
//
// Memory card. The game polls libmc once a frame (sub_002E0860 -> sceMcSync); when a result comes back, the next
// command is issued only on a later frame. After a result has been taken (no command in flight) and the card object is
// still busy, the poll runs once more in the same frame. Commands, their order and every IOP-side wait are the
// game's; GetInfo (the idle presence check) keeps its own pace; error results reach the game as before.
//
// Card screens. The boot card check and the Load list hold their screens for fixed frame counts after the card has
// answered (boot state 1: 90, 3: 60, 4: 60 once its message is shown; list state 1: 90). Before each update the
// timer is raised to that minimum, so the game takes its own branch on that frame; boot state 1 and the list state 1
// only once the card check is done. Fades, messages, error states and pad prompts keep the game's pace.
//
// Item pictures (camp menu lists, 2026-11-28). The description box's picture object (update sub_00352790, reset
// sub_00352B00 on every cursor move: timer 0, a read in flight cancelled) counts the frame delta up to 90 before it
// reads the picture, so a picture shows ~1.5 s after the cursor stops. Before an update the timer is raised to 90 once
// it has counted kPictureHold frames with a picture pending and no read running; the read, decode and fade-in are the
// game's, and every move still resets the object first, so a moving cursor never shows another item's picture.
//
// State is kept as guest facts, not host call frames (a guest wait unwinds the host stack).

#include "fast_load.h"
#include "render/gs_item_picture.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ee_scheduler.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

void sub_00217380_0x217380(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void sub_001E0958_0x1e0958(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void sub_0032BBF0_0x32bbf0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void sub_002E0860_0x2e0860(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void sub_002C8240_0x2c8240(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void sub_003B0DF0_0x3b0df0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void sub_003884A0_0x3884a0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void sub_00352790_0x352790(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);

extern uint32_t g_ps2xEeLoopCycles; // Kernel/EeScheduler.cpp (PS2X_EE_LOOP_CYCLES): EE cycles per loop back-edge
extern uint32_t g_ps2xEeLoopCap;    // its cap under "auto"

namespace toa::fast_load
{
namespace
{
    constexpr uint32_t kMapLoad = 0x217380u;    // field: load the map at *(system + 0x3C4)
    constexpr uint32_t kSleep = 0x1E0958u;      // CRI's threads: SleepThread()
    constexpr uint32_t kServerReturn = 0x1E0668u; // the file server thread's call of it (0x1E0660)
    constexpr uint32_t kCdRead = 0x111E10u;     // sceCdRead (HLE)
    constexpr uint32_t kFrameWait = 0x32BBF0u;  // CRI loader: wait for the next vblank (log only)
    constexpr uint32_t kSystemPtr = 0x5D7808u;  // *(gp - 0x5CE8): the system object
    constexpr uint32_t kNextMap = 0x3C4u;       // system + 0x3C4: the map to load
    constexpr uint32_t kCurrentMap = 0x5D7AE0u; // the field's current map (set once the load returned)
    constexpr uint32_t kFrameCounter = 0x5D65BCu; // the game's frame counter: still while a map loads
    constexpr uint32_t kWorldInit = 0x2C8240u;    // the world map's set-up: stores map 8000 early, then loads on
    constexpr uint32_t kResumeFrames = 4u;        // world map loaded: its frames run again
    constexpr uint32_t kWorldMap = 8000u;
    constexpr uint32_t kTitle = 648u;           // the title screen's map id: a saved game's first map comes from it
    constexpr uint32_t kFieldMaps = 640u;       // ids below: field maps (648 title, 649 scripted battles, 8000 world)
    constexpr uint32_t kSlots = 0x608320u;      // 7 sound slots of 0x24 bytes, bank still to upload at +0xC
    constexpr uint32_t kSlotCount = 7u;
    constexpr uint32_t kSlotSize = 0x24u;
    constexpr uint32_t kBurst = 32u;            // server passes per wake-up at most
    constexpr uint64_t kMaxTicks = 1200u;       // a map load that takes longer is not ours to hurry (20 s)
    constexpr uint32_t kRamSize = 0x02000000u;

    PS2Runtime::RecompiledFunction g_cdRead = nullptr;
    uint64_t g_cdReads = 0u;        // sceCdRead calls (the EE thread only: no lock)
    uint64_t g_readsAtSleep = 0u;   // g_cdReads when the server thread last came to its sleep
    uint32_t g_target = 0u;         // the map being loaded; 0: none
    uint64_t g_since = 0u;          // the vblank tick of its start
    uint32_t g_frames = 0u;         // world map: the game's frame counter at its set-up; ~0u: field map
    uint32_t g_burst = 0u;          // passes run in this wake-up without sleeping
    uint32_t g_lastMap = 0u;        // the current map at the server's last sleep (0: none seen yet)
    uint32_t g_lastMode = 0u;       // the main loop's mode word at the server's last sleep (0: none seen yet)
    bool g_bankGuard = false;       // this load keeps the game's loop charge while a sound bank uploads
    bool g_bankHeld = false;        // the loop charge is the game's right now (a bank uploads)
    uint64_t g_heldTicks = 0u;      // server sleeps with the charge held for a bank, in this load
    uint64_t g_saved = 0u;          // passes run without sleeping, in all
    bool g_log = false;
    bool g_hurry = true; // false under PS2X_FAST_LOAD=log0: the same diagnostics at the game's own pace
    // Cycles per loop back-edge while a map loads (default 16). 4: 46 vblanks to 24 on map 73->60 with the host still
    // keeping up (1 and 2 load in 20 but the host falls behind the vblanks). PS2X_FAST_LOAD_LOOP for tests.
    uint32_t g_loadLoop = 4u;
    uint32_t g_savedLoop = 0u, g_savedCap = 0u;

    // PS2X_FAST_LOAD=log: per vblank of a map load, the loader's vblank waits, the server's sleeps and CD reads.
    struct Tick
    {
        uint16_t waits, sleeps, reads;
    };
    constexpr size_t kTraceTicks = 240u;
    Tick g_trace[kTraceTicks] = {};

    Tick *traceTick(PS2Runtime *runtime)
    {
        if (!g_log || g_target == 0u)
            return nullptr;
        const uint64_t at = runtime->eeScheduler().currentVSyncTick() - g_since;
        return at < kTraceTicks ? &g_trace[at] : nullptr;
    }

    void printTrace(uint64_t ticks)
    {
        std::fprintf(stderr, "[fast-load] per vblank (loader waits/server sleeps/CD reads):");
        for (uint64_t i = 0; i < ticks && i < kTraceTicks; ++i)
            std::fprintf(stderr, " %u/%u/%u", g_trace[i].waits, g_trace[i].sleeps, g_trace[i].reads);
        std::fprintf(stderr, "\n");
        std::memset(g_trace, 0, sizeof(g_trace));
    }

    uint32_t read32(const uint8_t *rdram, uint32_t address)
    {
        const uint32_t phys = address & 0x1FFFFFFFu;
        uint32_t value = 0u;
        if (phys <= kRamSize - 4u)
            std::memcpy(&value, rdram + phys, sizeof(value));
        return value;
    }

    bool bankUploading(const uint8_t *rdram)
    {
        for (uint32_t slot = 0u; slot < kSlotCount; ++slot)
        {
            if (read32(rdram, kSlots + slot * kSlotSize + 0xCu) != 0u)
                return true;
        }
        return false;
    }

    void cdRead(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++g_cdReads;
        if (Tick *tick = traceTick(runtime))
            ++tick->reads;
        g_cdRead(rdram, ctx, runtime);
    }

    // Charge the EE's loops less until the map is loaded: the load is the EE's own work (decompression, set-up),
    // counted in EE cycles that pace the vblanks, and the host runs it far faster.
    void begin(uint32_t target, uint32_t frames, PS2Runtime *runtime)
    {
        if (g_target == 0u && g_hurry)
        {
            g_savedLoop = g_ps2xEeLoopCycles;
            g_savedCap = g_ps2xEeLoopCap;
            if (g_ps2xEeLoopCycles != 0u)
                g_ps2xEeLoopCycles = std::min(g_ps2xEeLoopCycles, g_loadLoop);
            g_ps2xEeLoopCap = std::min(g_ps2xEeLoopCap, g_loadLoop);
        }
        g_bankGuard = false;
        g_bankHeld = false;
        g_heldTicks = 0u;
        g_target = target;
        g_frames = frames;
        g_since = runtime->eeScheduler().currentVSyncTick();
    }

    void mapLoad(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kMapLoad)
        {
            const uint32_t from = read32(rdram, kCurrentMap);
            const uint32_t system = read32(rdram, kSystemPtr);
            const uint32_t to = system ? read32(rdram, system + kNextMap) : 0u;
            // Into a field map or the world map from a field map, the world map or the title (a saved game's map);
            // not back from a battle (the same map again).
            const bool fromMap = (from != 0u && from < kFieldMaps) || from == kWorldMap || from == kTitle;
            if (g_log)
                std::fprintf(stderr, "[fast-load] map load %u -> %u, mode 0x%x (before 0x%x)\n", from, to,
                             system ? read32(rdram, system + 0x3ACu) & 0xFFFFu : 0u,
                             system ? read32(rdram, system + 0x3ACu) >> 16 : 0u);
            const bool toMap = (to != 0u && to < kFieldMaps) || to == kWorldMap;
            // Into a field map from the world map (on foot into a town, a landing): the world map's teardown clears
            // the current map (0xFFFFFF) and sets mode 6, whose set-up loads the map here; the mode word holds the
            // current mode (low half) and the one before (high half, 9 = the world map).
            const uint32_t mode = system ? read32(rdram, system + 0x3ACu) : 0u;
            const bool fromWorld = from == 0xFFFFFFu && ((mode >> 16) & 0xFFFu) == 9u && (mode & 0xFFFu) == 6u &&
                                   to != 0u && to < kFieldMaps;
            if ((fromMap && toMap && from != to) || fromWorld)
            {
                begin(to, ~0u, runtime);
                if (g_log && fromWorld)
                    std::fprintf(stderr, "[fast-load] world map -> map %u (mode 6 after 9) at tick %llu\n", to,
                                 static_cast<unsigned long long>(g_since));
                else if (g_log)
                    std::fprintf(stderr, "[fast-load] map %u -> %u at tick %llu\n", from, to,
                                 static_cast<unsigned long long>(g_since));
            }
        }
        sub_00217380_0x217380(rdram, ctx, runtime);
    }

    // Into the world map (from a field map, or a saved game from the title); not back from a battle on it (map 8000
    // already). The world map stores its map id at the start of its set-up and loads on with its frames still.
    void worldInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kWorldInit)
        {
            const uint32_t from = read32(rdram, kCurrentMap);
            if (g_log)
                std::fprintf(stderr, "[fast-load] world map set-up from map %u at tick %llu\n", from,
                             static_cast<unsigned long long>(runtime->eeScheduler().currentVSyncTick()));
            if (from != kWorldMap)
                begin(kWorldMap, read32(rdram, kFrameCounter), runtime);
        }
        sub_002C8240_0x2c8240(rdram, ctx, runtime);
    }

    bool loading(const uint8_t *rdram, PS2Runtime *runtime)
    {
        if (g_target == 0u)
            return false;
        const uint64_t now = runtime->eeScheduler().currentVSyncTick();
        const bool current = read32(rdram, kCurrentMap) == g_target;
        const bool loaded = current && (g_frames == ~0u || read32(rdram, kFrameCounter) - g_frames >= kResumeFrames);
        if (loaded || now - g_since > kMaxTicks)
        {
            if (g_log)
                printTrace(now - g_since);
            if (g_log)
                std::fprintf(stderr, "[fast-load] map %u %s after %llu vblanks, %llu passes without a sleep%s\n",
                             g_target, loaded ? "loaded" : "not loaded", static_cast<unsigned long long>(now - g_since),
                             static_cast<unsigned long long>(g_saved), g_bankGuard ? ", after battle" : "");
            if (g_log && g_bankGuard)
                std::fprintf(stderr, "[fast-load] after battle: loop charge held for a bank upload at %llu sleeps\n",
                             static_cast<unsigned long long>(g_heldTicks));
            g_target = 0u;
            g_saved = 0u;
            g_bankGuard = false;
            g_bankHeld = false;
            if (g_hurry)
            {
                g_ps2xEeLoopCycles = g_savedLoop;
                g_ps2xEeLoopCap = g_savedCap;
            }
            return false;
        }
        return true;
    }

    // Field -> world map through the main loop's mode 9 (on foot out of a field, the Albiore): the field overlay
    // (0x69D310) stores map 8000 and the world map loads on with its frames still, through neither the field's map
    // load nor the world map's set-up. Seen here, once a vblank, as the current map changing from a field map to 8000;
    // a battle on the world map (8000 before and after) and a saved game from the title (map 648, worldInit) do not.
    void fieldToWorld(const uint8_t *rdram, PS2Runtime *runtime)
    {
        const uint32_t map = read32(rdram, kCurrentMap);
        const uint32_t last = g_lastMap;
        g_lastMap = map;
        if (g_target != 0u || map != kWorldMap || last == 0u || last >= kFieldMaps)
            return;
        if (g_log)
            std::fprintf(stderr, "[fast-load] field map %u -> world map seen at tick %llu\n", last,
                         static_cast<unsigned long long>(runtime->eeScheduler().currentVSyncTick()));
        begin(kWorldMap, read32(rdram, kFrameCounter), runtime);
    }

    // Battle -> world map: the battle ends with mode 9 after 8 on map 8000 (current before, during and after the
    // battle), and the world map loads on with its frames still (~2 s: EE set-up and CD reads), through neither the
    // world map's set-up nor a map load. Seen here, once a vblank, as the mode word's edge from 8 to 9 after 8; the
    // word stays 9 after 8 for the rest of that world map visit, so only the edge starts it. Field battles (6 after 8:
    // the map stays, no load), world map -> battle (8 after 9) and field -> world map (9 after 6, fieldToWorld) do not.
    // The return registers the world map's sound banks again: the loop charge is the game's while one uploads.
    void battleToWorld(const uint8_t *rdram, PS2Runtime *runtime)
    {
        const uint32_t system = read32(rdram, kSystemPtr);
        const uint32_t mode = system ? read32(rdram, system + 0x3ACu) : 0u;
        const uint32_t last = g_lastMode;
        g_lastMode = mode;
        if (g_target != 0u || read32(rdram, kCurrentMap) != kWorldMap || (mode & 0xFFFu) != 9u ||
            ((mode >> 16) & 0xFFFu) != 8u || (last & 0xFFFu) != 8u)
            return;
        if (g_log)
            std::fprintf(stderr, "[fast-load] battle -> world map (mode 9 after 8) at tick %llu\n",
                         static_cast<unsigned long long>(runtime->eeScheduler().currentVSyncTick()));
        begin(kWorldMap, read32(rdram, kFrameCounter), runtime);
        g_bankGuard = true;
    }

    // A guarded load: the game's loop charge while a sound slot holds a bank to upload, the load's charge otherwise.
    void guardBanks(const uint8_t *rdram)
    {
        if (!g_hurry || !g_bankGuard || g_target == 0u)
            return;
        const bool uploading = bankUploading(rdram);
        if (uploading)
            ++g_heldTicks;
        if (uploading == g_bankHeld)
            return;
        g_bankHeld = uploading;
        g_ps2xEeLoopCycles = uploading || g_savedLoop == 0u ? g_savedLoop : std::min(g_savedLoop, g_loadLoop);
        g_ps2xEeLoopCap = uploading ? g_savedCap : std::min(g_savedCap, g_loadLoop);
    }

    void sleep(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kSleep && GPR_U32(ctx, 31) == kServerReturn)
        {
            if (Tick *tick = traceTick(runtime))
                ++tick->sleeps;
            fieldToWorld(rdram, runtime);
            battleToWorld(rdram, runtime);
            const bool active = loading(rdram, runtime); // once a vblank at least: ends the load when it is done
            guardBanks(rdram);
            const bool progressed = g_cdReads != g_readsAtSleep;
            g_readsAtSleep = g_cdReads;
            if (g_hurry && active && progressed && g_burst < kBurst && !bankUploading(rdram))
            {
                ++g_burst;
                ++g_saved;
                ctx->pc = kServerReturn; // back to the server loop: the next pass at once
                return;
            }
            g_burst = 0u;
        }
        sub_001E0958_0x1e0958(rdram, ctx, runtime);
    }
}

namespace
{
    // Memory card. The game polls libmc once a frame (sub_0011A270 -> sub_002E0860(0x615300) -> sceMcSync(1), 0x113058):
    // a finished command's result goes to the result handler (sub_002DD5D0), and only on a later frame, with no command
    // in flight, does its state machine (sub_002DE5C0) issue the next one. Right after a result was taken (nothing in
    // flight, the result is back on the EE) the poll runs once more, so the next command leaves in the same frame. The
    // commands, their order and their results stay the game's; a write is never cut short (the IOP takes its time).
    constexpr uint32_t kCardPoll = 0x2E0860u;
    constexpr uint32_t kMcCommand = 0x3F32C8u;  // libmc: the command in flight, 0 = none
    constexpr uint32_t kMcGetInfo = 1u;         // libmc command numbers: 1 GetInfo
    constexpr uint32_t kCardBusy = 0x180u;      // card object + 0x180: the game's card work is running
    uint32_t g_cardCommand = 0u;                // log: the command seen in flight
    uint64_t g_cardIssued = 0u, g_cardDone = 0u;

    void noteIssue(const uint8_t *rdram, uint64_t now)
    {
        const uint32_t command = read32(rdram, kMcCommand);
        if (!g_log || command == 0u || g_cardCommand != 0u)
            return;
        g_cardCommand = command;
        g_cardIssued = now;
        std::fprintf(stderr, "[fast-load] card cmd 0x%x issued by tick %llu (%llu after the last result)\n", command,
                     static_cast<unsigned long long>(now), static_cast<unsigned long long>(now - g_cardDone));
    }

    void cardPoll(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc != kCardPoll)
        {
            sub_002E0860_0x2e0860(rdram, ctx, runtime);
            return;
        }
        const uint64_t now = runtime->eeScheduler().currentVSyncTick();
        const uint32_t object = GPR_U32(ctx, 4);
        const uint32_t ra = GPR_U32(ctx, 31);
        const uint32_t before = read32(rdram, kMcCommand);
        noteIssue(rdram, now);
        sub_002E0860_0x2e0860(rdram, ctx, runtime);
        if (before == 0u || read32(rdram, kMcCommand) != 0u)
            return; // no result taken this frame
        const bool idleCheck = before == kMcGetInfo;
        if (g_log && g_cardCommand != 0u)
        {
            std::fprintf(stderr, "[fast-load] card cmd 0x%x result at tick %llu (%llu after its issue)\n", g_cardCommand,
                         static_cast<unsigned long long>(now), static_cast<unsigned long long>(now - g_cardIssued));
            g_cardCommand = 0u;
            g_cardDone = now;
        }
        // GetInfo is also the game's idle card-presence poll: it keeps its own pace.
        if (!g_hurry || idleCheck || ctx->pc != ra || object == 0u || read32(rdram, object + kCardBusy) == 0u)
            return;
        SET_GPR_U32(ctx, 4, object); // the same poll again: now its state machine's turn
        ctx->pc = kCardPoll;
        sub_002E0860_0x2e0860(rdram, ctx, runtime);
        noteIssue(rdram, now);
    }

    // Card screens: boot card check (object 0x649F20, update sub_003B0DF0, state +0xA0, timer +0x230) and the Load
    // list (object 0x646D90, update sub_003884A0, state +0x884, timer +0x88C). Each update adds the frame delta to
    // the timer, then compares it with the state's minimum.
    constexpr uint32_t kBootScreen = 0x3B0DF0u;
    constexpr uint32_t kListScreen = 0x3884A0u;
    constexpr uint32_t kCardStatus = 0x61550Cu; // card object + 0x20C: 2 = check done
    constexpr uint8_t kCheckDone = 2u;

    void raiseTimer(uint8_t *rdram, uint32_t timer, float minimum, uint32_t state, const char *screen)
    {
        const uint32_t phys = timer & 0x1FFFFFFFu;
        if (phys > kRamSize - 4u)
            return;
        float t = 0.0f;
        std::memcpy(&t, rdram + phys, sizeof(t));
        if (!(t < minimum)) // also leaves a NaN alone
            return;
        std::memcpy(rdram + phys, &minimum, sizeof(minimum));
        if (g_log)
            std::fprintf(stderr, "[fast-load] %s state %u: timer %.0f -> %.0f\n", screen, state, t, minimum);
    }

    bool checkDone(const uint8_t *rdram)
    {
        return rdram[kCardStatus & 0x1FFFFFFFu] == kCheckDone;
    }

    void bootScreen(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t object = GPR_U32(ctx, 4);
        if (g_hurry && ctx->pc == kBootScreen && object != 0u)
        {
            const uint32_t state = read32(rdram, object + 0xA0u);
            const uint32_t timer = object + 0x230u;
            uint32_t bits = read32(rdram, timer);
            float t = 0.0f;
            std::memcpy(&t, &bits, sizeof(t));
            // State 1 opens its "checking" message on its first frame and resets the timer then: one frame counted
            // after that (t > 0) keeps the message on screen.
            if (state == 1u && t > 0.0f && checkDone(rdram))
                raiseTimer(rdram, timer, 90.0f, state, "boot card check");
            else if (state == 3u || state == 4u)
                raiseTimer(rdram, timer, 60.0f, state, "boot card check");
        }
        sub_003B0DF0_0x3b0df0(rdram, ctx, runtime);
    }

    void listScreen(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t object = GPR_U32(ctx, 4);
        if (g_hurry && ctx->pc == kListScreen && object != 0u && read32(rdram, object + 0x884u) == 1u &&
            checkDone(rdram))
            raiseTimer(rdram, object + 0x88Cu, 90.0f, 1u, "load list");
        sub_003884A0_0x3884a0(rdram, ctx, runtime);
    }

    // Item picture object: +0xD4 timer (float, frame deltas), +0xD8 sectors to read (0: no picture), +0xFC picture
    // pending, +0x100 read running.
    constexpr uint32_t kPictureUpdate = 0x352790u;
    constexpr float kPictureWait = 90.0f;  // the game's own threshold
    constexpr float kPictureHold = 15.0f;  // frames the cursor rests first: above the menus' key repeat

    void pictureUpdate(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t object = GPR_U32(ctx, 4);
        if (g_hurry && ctx->pc == kPictureUpdate && object != 0u &&
            read32(rdram, object + 0xFCu) == 1u && read32(rdram, object + 0xD8u) != 0u &&
            read32(rdram, object + 0x100u) == 0u)
        {
            const uint32_t bits = read32(rdram, object + 0xD4u);
            float t = 0.0f;
            std::memcpy(&t, &bits, sizeof(t));
            if (t >= kPictureHold) // also leaves a NaN alone
                raiseTimer(rdram, object + 0xD4u, kPictureWait, 0u, "item picture");
        }
        const bool update = ctx->pc == kPictureUpdate; // ctx->pc moves on in the call
        sub_00352790_0x352790(rdram, ctx, runtime);
        // texture upscaling "esrgan": publish the picture for the native renderer (host reads only). +0x08 sprite, its
        // quad's first and last corner at +0x40/+0x44 and +0x100/+0x104 (640x480 menu space), +0x104 of the object: shown.
        if (update && object != 0u)
        {
            toa::render::ItemPicture p;
            p.tick = runtime->memory().gs().vsyncTick.load(std::memory_order_relaxed);
            const uint32_t sprite = read32(rdram, object + 0x08u);
            p.active = read32(rdram, object + 0x104u) == 1u && sprite != 0u;
            if (p.active)
            {
                const auto f = [&](uint32_t at) { const uint32_t b = read32(rdram, sprite + at); float v = 0.0f; std::memcpy(&v, &b, sizeof(v)); return v; };
                p.x0 = f(0x40u);
                p.y0 = f(0x44u);
                p.x1 = f(0x100u);
                p.y1 = f(0x104u);
            }
            toa::render::publishItemPicture(p);
        }
    }

    void frameWait(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kFrameWait)
            if (Tick *tick = traceTick(runtime))
                ++tick->waits;
        sub_0032BBF0_0x32bbf0(rdram, ctx, runtime);
    }
}

void install(PS2Runtime &runtime)
{
    const char *value = std::getenv("PS2X_FAST_LOAD");
    g_hurry = !(value && std::strcmp(value, "log0") == 0);
    g_log = value && (std::strcmp(value, "log") == 0 || !g_hurry);
    // On unless PS2X_FAST_LOAD / toa.ini [Game] FastLoad says 0 (or any other value that is not 1, log or log0).
    if (!g_log && value && *value && std::strcmp(value, "1") != 0)
    {
        std::fprintf(stderr, "[fast-load] off (PS2X_FAST_LOAD=%s / toa.ini FastLoad=0): loading at the game's own pace\n", value);
        return;
    }
    if (!g_log)
        std::fprintf(stderr, "[fast-load] on (the default; PS2X_FAST_LOAD=0 or toa.ini [Game] FastLoad=0 turns it off)\n");
    if (const char *loop = std::getenv("PS2X_FAST_LOAD_LOOP"); loop && *loop)
        g_loadLoop = static_cast<uint32_t>(std::max(1, std::atoi(loop)));
    g_cdRead = runtime.lookupFunction(kCdRead);
    if (!g_cdRead || !runtime.replaceFunction(kCdRead, &cdRead) || !runtime.replaceFunction(kMapLoad, &mapLoad) ||
        !runtime.replaceFunction(kSleep, &sleep))
    {
        std::fprintf(stderr, "[fast-load] could not bind its functions: loading at the game's own pace\n");
        if (g_cdRead)
            runtime.replaceFunction(kCdRead, g_cdRead);
        runtime.replaceFunction(kMapLoad, &sub_00217380_0x217380);
        runtime.replaceFunction(kSleep, &sub_001E0958_0x1e0958);
        return;
    }
    if (!runtime.replaceFunction(kWorldInit, &worldInit))
        std::fprintf(stderr, "[fast-load] could not bind the world map's set-up: it loads at the game's pace\n");
    if (!runtime.replaceFunction(kCardPoll, &cardPoll))
        std::fprintf(stderr, "[fast-load] could not bind the card poll: memory card at the game's pace\n");
    if (!runtime.replaceFunction(kBootScreen, &bootScreen) || !runtime.replaceFunction(kListScreen, &listScreen))
    {
        std::fprintf(stderr, "[fast-load] could not bind the card screens: they keep the game's pace\n");
        runtime.replaceFunction(kBootScreen, &sub_003B0DF0_0x3b0df0);
        runtime.replaceFunction(kListScreen, &sub_003884A0_0x3884a0);
    }
    if (!runtime.replaceFunction(kPictureUpdate, &pictureUpdate))
    {
        std::fprintf(stderr, "[fast-load] could not bind the item pictures: they keep the game's pace\n");
        runtime.replaceFunction(kPictureUpdate, &sub_00352790_0x352790);
    }
    if (g_log)
        runtime.replaceFunction(kFrameWait, &frameWait);
}
}
