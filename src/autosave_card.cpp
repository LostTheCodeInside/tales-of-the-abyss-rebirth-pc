#include "autosave_card.h"
#include "battle_retry.h"

#include "ps2_error_stop.h"
#include "ps2_runtime.h"
#include "runtime/ps2_save_state.h"
#include "ps2_runtime_macros.h"
#include "runtime/ee_scheduler.h"
#include "ps2x/iop/iop_subsystem.h"
#include "ps2x/iop/toasave.h"
#include "cutscene_skip.h"
#include "save_commit.h"
#include "save_thumb.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <initializer_list>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <sstream>
#include <memory>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

// The game's card manager (one object, 0x615300) runs every card job as an asynchronous state machine from the
// per-frame system tick (sub_0011A270 -> sub_002E0860 -> sub_002DE5C0). It is only open (+0x180 = 1) while a save /
// load screen is up: the screen opens it (sub_002E07F0), scans the slots (sub_002E0470), and closes it when it leaves
// (sub_002E06D0: buffers freed, slot table cleared). So an autosave is a session of its own, stepped by our wrapper
// around sub_002E0860 (the game's main thread, where the manager itself does its work):
//   open -> scan -> save (or load, for "Continue") -> close.
// The save does what sub_002E03D0(manager, slot) does, which only writes fields:
//   slot -> +0x238; +0x284 = 1 for a new save (slot flag 0x800 clear), 0 for an overwrite; the save counters at
//   g_Game + 0x2144 + 0xC and 0x615660 + 0xC go up by one (sub_00291A00, capped at 9999); +0x27C = 0;
//   job +0x20C = 0x18, state +0x20D = 0x29.
// From there it is a save like the player's: save_commit holds its card writes until the job has ended. Then the card worker
// writes every file once, complete, off the game thread (handOver). Without save_commit there are no autosaves.
// The hooks here wrap the ones that are bound already (save_commit's and fast_load's card poll, fast_load's list).
// A finished job leaves its result in the job byte (0x1A saved, 0x1B-0x1D failed) with state 2; a few card polls later
// the job byte is 2 again (sub_002DCFD0).
//
// A save / load screen that opens during our session: it finds the manager open (its own open does nothing then), its
// scan waits for our session's end, and the manager is the screen's from then on (it closes it). If that screen closes
// first, its close is skipped and the manager is ours to close again. The session's phase is in a spare byte of the
// manager, so a save state taken during it carries it.
//
// The two guest calls (open, close) have their return address at kResume (padding between two functions, no function
// of its own) with a small frame on the guest stack: a call that gives way to the scheduler comes back there.
//
// The reserved slot is ours when no file and no used slot is there, or when its toasave file still has the SHA-256
// recorded in savedata/<game>/autosave.json after our last write; anything else is the player's save and is never
// written. "pending" in that note covers a process that ends during the write: the file is then either the old or the
// new one (toasave commits by rename), known by "sha256" and "next"; install() records which before the game runs.
//
// The player opens the Save / Load list while our write runs: the list's rescan (sub_002E0470) would overwrite the job
// byte and cut the write off. The rescan then waits: its entry only notes "due" and the list's update (sub_003884A0)
// holds the list in its inert state 0 until the write has ended, then does the rescan and lets the list go on.
// Both marks live in a padding byte of the manager (+0x20E: no game code reads or writes it), so a save state taken in
// between carries them.
extern std::atomic<uint64_t> g_ps2xEeDeferBudget; // runtime EeScheduler.cpp: cycles until the next checkpoint

namespace ps2x::iop // runtime iop_emulator.cpp
{
    void testHoldNextRpc(uint32_t ms);
}
namespace ps2x::iop::detail // runtime iop_memcard.cpp
{
    bool cardSaveUnwritten(); // the card image has changes that are not in the save files
    bool finishCardSaveInBackground(ps2x::toasave::CardSave save);
    uint32_t cardFreeClusters();
    bool cardSaveBusy();
    bool cardSaveHeld(); // a save's changes wait for the end of its job
    void abandonCardSave();
    void endGivenUpSave(const std::string &keep);
    void onCardWorker(std::function<void()> task);
}

namespace toa::autosave_card
{
namespace card = ps2x::iop::detail;
namespace
{
    constexpr uint32_t kManager = TOA_A(0x615300u);
    constexpr uint32_t kGamePtr = TOA_A(0x5D7808u);
    constexpr uint32_t kSysRecord = TOA_A(0x615660u);
    constexpr uint32_t kMenuOpen = TOA_A(0x638A04u); // the menu manager has a menu open (0: none)
    constexpr uint32_t kRecordPtr = TOA_A(0x5D780Cu);
    constexpr uint32_t kRescanEntry = TOA_A(0x2E0470u), kListUpdateEntry = TOA_A(0x3884A0u);
    constexpr uint32_t kListStateOff = 0x884u;
    constexpr uint32_t kCardFlags = 0x204u, kMark = 0x20Eu;
    // The mark byte: bits 0-2 the session's phase, then the flags.
    enum Phase : uint8_t
    {
        kNone = 0u,
        kOpen = 1u,   // the next frame opens the manager and scans
        kScan = 2u,   // the slot scan runs
        kWrite = 3u,  // our save runs
        kLoad = 4u,   // our load runs
        kClose = 5u,  // the next frame closes the manager
        kPhaseMask = 7u,
    };
    constexpr uint8_t kMarkRescan = 8u;  // a screen's scan waits for the session's end
    constexpr uint8_t kMarkOwned = 16u;  // the manager is open for us: we close it
    constexpr uint8_t kMarkForLoad = 32u; // the session is a load ("Continue")
    constexpr uint8_t kMarkAll = 63u;
    constexpr uint32_t kMaxScan = 1200u; // frames for the scan (about 20 s)
    constexpr uint32_t kTickEntry = TOA_A(0x2E0860u), kOpenEntry = TOA_A(0x2E07F0u), kCloseEntry = TOA_A(0x2E06D0u);
    constexpr uint32_t kResume = TOA_A(0x2E08DCu);
    constexpr uint32_t kFrameMagic = 0x41534356u, kFrameSize = 0x20u; // guest frame: magic, ra, 1 = open / 0 = close
    constexpr uint32_t kHeapIndex = TOA_A(0x5D68ACu), kHeaps = TOA_A(0x5D8010u);
    constexpr uint32_t kMinFreeBlock = 1u << 20; // the manager's buffers take about 150 KB in a save
    constexpr uint32_t kCardPresent = 0x180u, kSlotFlags = 0x28Cu, kSlotCount = 0x20u;
    constexpr uint32_t kSaveSize = 0x4u; // of one save with the system data, in KB
    constexpr uint32_t kReqSlot = 0x238u, kNewSave = 0x284u, kReqClear = 0x27Cu, kJob = 0x20Cu, kState = 0x20Du;
    constexpr uint32_t kSaveCounterGame = 0x2144u, kCounter = 0xCu, kCounterMax = 9999u;
    constexpr uint32_t kFlagUsed = 0x800u;
    constexpr uint8_t kIdle = 2u, kJobSave = 0x18u, kStateSave = 0x29u, kJobSaved = 0x1Au, kJobFailed = 0x1Bu;
    constexpr uint32_t kRamMask = PS2_RAM_SIZE - 1u;

    uint8_t *g_rdram = nullptr;
    std::filesystem::path g_folder; // savedata/SLUS-21386 (toasave) or empty
    // All file work of an autosave runs on the card worker (a frame at 60 Hz has 16.7 ms): the check that the slot is
    // ours, the note, the save's files. The game thread only copies the changed card pages and reads these answers.
    enum class Check : uint8_t { None, Runs, Free, Ours, Players };
    std::atomic<Check> g_check{Check::None};
    bool g_available = false; // install() found everything it needs: no save of ours without it (SaveFormat=card, no one-step saves)
    enum class Written : uint8_t { None, Good, Waits, Failed }; // Waits: the disk refused, the card's next commit tries again
    std::atomic<Written> g_written{Written::None}; // the worker's result for the save of this session
    uint8_t g_result = 0u; // the game's result byte when the files went to the worker (the game clears it a frame later)
    int64_t g_worstUs = 0;                         // our longest stretch on the game thread in this session, in one frame

    struct Timed // adds the port's own time on the game thread
    {
        std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        ~Timed()
        {
            const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
            g_worstUs = std::max<int64_t>(g_worstUs, us);
        }
    };
    uint32_t g_scanFrames = 0u;
    uint32_t g_scanAgain = 0u; // scans started again because the card check dropped the one before
    using Handler = PS2Runtime::RecompiledFunction;
    Handler g_tick = nullptr, g_open = nullptr, g_close = nullptr, g_rescan = nullptr, g_list = nullptr, g_build = nullptr, g_lock = nullptr; // what was bound
    Load g_load = Load::Failed; // the last "Continue" load
    bool g_loadWaits = false;   // the title menu has not taken that load's end yet

    uint32_t rd32(uint32_t a)
    {
        uint32_t v = 0u;
        std::memcpy(&v, g_rdram + (a & kRamMask & ~3u), 4u);
        return v;
    }
    void wr32(uint32_t a, uint32_t v) { std::memcpy(g_rdram + (a & kRamMask & ~3u), &v, 4u); }
    uint8_t rd8(uint32_t a) { return g_rdram[a & kRamMask]; }
    void wr8(uint32_t a, uint8_t v) { g_rdram[a & kRamMask] = v; }

    bool slotUsed()
    {
        const uint32_t table = rd32(kManager + kSlotFlags);
        return table != 0u && (rd32(table + kSlot * 4u) & kFlagUsed) != 0u;
    }

    // A first autosave takes room on the card. The game's own test for a new save is size <= free; here a new save of the
    // player's must still fit after it, as long as one of the other slots is empty. The free space is the card's own: the
    // manager's number is from the time of a save state after one was loaded.
    bool roomForTwo()
    {
        const uint32_t table = rd32(kManager + kSlotFlags), size = rd32(kManager + kSaveSize), room = card::cardFreeClusters();
        bool empty = false;
        for (uint32_t i = 0; table != 0u && i < kSlot; ++i)
            empty = empty || (rd32(table + i * 4u) & kFlagUsed) == 0u;
        return size != 0u && room / (empty ? 2u : 1u) >= size;
    }

    void bumpCounter(uint32_t object)
    {
        const uint32_t v = rd32(object + kCounter) + 1u;
        wr32(object + kCounter, v > kCounterMax ? kCounterMax : v);
    }

    // toasave names a slot's file after the number in the game's directory name, which counts from 0
    // (BASLUS-21386_TOA_049 -> save-049.toasave for slot 49).
    std::filesystem::path slotFile()
    {
        char name[32];
        std::snprintf(name, sizeof name, "save-%03u.toasave", kSlot);
        return g_folder / name;
    }

    // The hash, the note and the rule whose file the slot holds are shared with the launcher (toasave.h).
    namespace own = ps2x::toasave::autosave;
    using own::contentHash;

    std::string fileHash(const std::filesystem::path &file)
    {
        std::ifstream in(file, std::ios::binary);
        if (!in)
            return {};
        return contentHash(std::vector<uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()));
    }

    std::filesystem::path noteFile() { return g_folder / own::kNoteName; }

    using Note = own::Note;

    Note readNote()
    {
        std::ifstream in(noteFile());
        std::stringstream text;
        text << in.rdbuf();
        return own::parseNote(text.str());
    }

    bool writeNote(const Note &note) // on the disk before the save's file is
    {
        const std::string text = "{\n  \"slot\": " + std::to_string(kSlot) + ",\n  \"sha256\": \"" + note.sha256 +
                                 "\",\n  \"pending\": " + (note.pending ? "true" : "false") +
                                 (note.next.empty() ? std::string() : ",\n  \"next\": \"" + note.next + "\"") + "\n}\n";
        std::error_code error;
        std::filesystem::create_directories(g_folder, error);
        std::string why;
        if (ps2x::toasave::writeAtomic(noteFile(), std::vector<uint8_t>(text.begin(), text.end()), why))
            return true;
        std::fprintf(stderr, "[autosave-card] autosave.json not written (%s)\n", why.c_str());
        return false;
    }

    bool slotFileThere()
    {
        std::error_code error;
        return std::filesystem::exists(slotFile(), error) || error; // an error counts as "there": never overwritten
    }

    // The slot's file is the autosave: the one of the last complete write, or, when the process ended during a write, the
    // one that was on its way. Anything else (the player's save, one the launcher imported) is never written over.
    bool fileIsOurs(const Note &note)
    {
        return own::owns(note, fileHash(slotFile()));
    }

    // After a write that did not end well: the file is the old autosave or the new one, or another save was put there.
    void settleNote(const Note &note)
    {
        writeNote({fileIsOurs(note) ? fileHash(slotFile()) : note.sha256, false, {}});
    }

    bool ownsSlot()
    {
        if (!slotFileThere())
            return !slotUsed();
        return fileIsOurs(readNote());
    }

    void checkSlotOnWorker()
    {
        g_check.store(Check::Runs, std::memory_order_release);
        card::onCardWorker([] {
            Check answer = Check::Players; // a check that fails (it throws) leaves the slot alone, as a save of the player's
            try
            {
                answer = !slotFileThere() ? Check::Free : fileIsOurs(readNote()) ? Check::Ours : Check::Players;
            }
            catch (const std::exception &error)
            {
                std::fprintf(stderr, "[autosave-card] the slot check failed: %s\n", error.what());
            }
            g_check.store(answer, std::memory_order_release);
        });
    }

    bool checkedOurs() // as ownsSlot(), from the worker's answer
    {
        const Check answer = g_check.load(std::memory_order_acquire);
        return answer == Check::Ours || (answer == Check::Free && !slotUsed());
    }

    bool cardReady() // present, formatted, scanned (the game's own test, sub_002E0620's)
    {
        const uint32_t flags = rd32(kManager + kCardFlags);
        return rd32(kManager + kCardPresent) != 0u && (flags & 2u) == 0u && (flags & 5u) == 5u && (flags & 0x80u) != 0u;
    }

    uint8_t mark() { return rd8(kManager + kMark); }

    uint8_t phase() { return mark() <= kMarkAll ? mark() & kPhaseMask : static_cast<uint8_t>(kNone); }
    void setPhase(uint8_t p) { wr8(kManager + kMark, static_cast<uint8_t>((mark() & ~kPhaseMask) | p)); }
    void flag(uint8_t bit, bool on) { wr8(kManager + kMark, static_cast<uint8_t>(on ? mark() | bit : mark() & ~bit)); }
    bool sessionRuns() { return phase() != kNone; }

    // The manager works on a job. 0x17-0x19, 0x1E, 0x1F, 0x22, 0x23: its "busy" codes.
    bool jobRuns()
    {
        const uint8_t job = rd8(kManager + kJob);
        return rd8(kManager + kState) != kIdle || (job >= 0x17u && job <= 0x19u) || job == 0x1Eu || job == 0x1Fu ||
               job == 0x22u || job == 0x23u;
    }

    // The game's heap has one free block with room to spare (its operator new does not return without memory). Free list
    // as sub_0032B4E0 walks it: next at +4, size at +8.
    toa::autosave::Result requestSession();

    // ---- The save at the start of an event ----------------------------------------------------------------------------
    // The game builds the save's data many fields after the request (state 0x30: sub_002E2850), when the event has
    // already changed flags and party. So this save is built from a copy of the state before the event. The builder reads
    // g_Game and the 0x8000 bytes at *0x5F4FBC, nothing else; its first call (sub_002C85C0) refreshes a few parts of
    // g_Game from the field object, which the copy does itself. It is built before the job starts: if that fails, the
    // card is not touched at all (the job deletes the slot's old save before it builds the new one). The game's own run
    // of the builder later gives the block, and the data made here goes into it.
    //   free control       -> a new copy every game frame: the last one is the state right before the event's first command
    //   a map loads        -> a new copy without the field parts; they follow at the first frame of the new map (an event
    //                         that starts on entering it finds the player at the entrance)
    //   anything else      -> the copy stays. An event cutscene, or a battle out of an event, requests the save; plain
    //                         talk, chests and shops end in free control, and the next copy replaces it.
    constexpr uint32_t kFieldPtr = TOA_A(0x5D7AE4u), kCurMap = TOA_A(0x5D7AE0u), kBuildEntry = TOA_A(0x2E2850u);
    constexpr uint32_t kLockEntry = TOA_A(0x216A80u), kScriptLockRa = TOA_A(0x269D94u); // the event lock; its call for script native 0x405
    constexpr uint32_t kBlockPtr = TOA_A(0x5F4FBCu), kBlockSize = 0x8000u, kGameSize = 0x4DD00u;
    constexpr uint32_t kFieldExtra = TOA_A(0x5E60DCu);
    constexpr uint32_t kTitleMap = 648u, kEventBattleMap = 649u;
    // The overlay in the shared range (id in its header: 3 = FIELD, also the world map). For a map number of 8000 or more the
    // builder calls into the FIELD overlay (0x2E40E8: map < 0x1F40, else 0x6BD550 from 0x2E41FC); with the battle or movie
    // overlay there that call has no target and the game stops. The map is the copy's (the last free control, maybe the map
    // before the event) or the live one.
    constexpr uint32_t kOverlayId = TOA_A(0x64B884u), kOverlayField = 3u, kFieldOverlayMaps = 8000u;
    constexpr uint32_t kModeField = 6u, kModeMovie = 5u, kModeBattle = 8u, kModeWorld = 9u;
    constexpr uint32_t kModeGameOver = 12u, kModeGameOverLoad = 13u;

    struct Copy
    {
        std::vector<uint8_t> game, block;
        uint32_t gameAt = 0u, blockAt = 0u; // guest addresses (0: no copy)
        bool fieldParts = false;
    };
    Copy g_before;                // the state before the event, kept up to date outside one
    Copy g_use;                   // the one the running save is built from
    Copy g_live;                  // the live state while the builder runs on g_use
    bool g_eventSave = false;     // the session saves g_use
    bool g_eventDone = true;      // this event has its save (or gives none); free control clears it
    bool g_eventWants = false;    // the event waits for the card
    bool g_scriptLock = false;    // the event lock was set by a script (a chest, a save point and a warp set it as well)
    uint32_t g_freeFrames = 0u;   // game frames of free control in a row
    // A door's way through and a question ("To Field") are locked by a script too. Only an event that goes on for 3 s of the
    // game's time on one map (an open question not counted), or that leads into a battle or a movie, gives a save; the
    // copy is from before its start either way.
    uint32_t g_sceneMap = 0u, g_sceneFields = 0u, g_sceneAt = 0u;
    uint32_t g_runsSeen = 0u; // toa::cutscene_skip::runsEnded() at the last field tick
    bool g_sceneSkip = false; // the last count was of a skipped event frame (src/cutscene_skip.cpp: many updates in one)
    constexpr uint32_t kSceneFields = 180u;
    constexpr uint32_t kEventOver = 30u; // an event that goes on over a map change shows a few free frames in between
    bool g_swapped = false;       // g_use is in guest memory
    bool g_hangs = false;         // said once
    std::chrono::steady_clock::time_point g_hangSince; // the give-up (real time: the game's frame rate varies)
    std::chrono::steady_clock::time_point g_loadSince; // Continue's load was asked for
    uint32_t g_loadIdle = 0u;     // frames since the load's session ended, the title menu not having taken its end

    // How long a given-up save, or Continue's load, may still run before the session ends without it: only a job that
    // never ends gets there (the longest given-up job measured ended after 73 s). TOA_AUTOSAVE_TEST_HANG_CAP=<ms> for tests.
    std::chrono::milliseconds hangCap()
    {
        static const std::chrono::milliseconds cap = []
        {
            const char *v = std::getenv("TOA_AUTOSAVE_TEST_HANG_CAP");
            const unsigned long n = v != nullptr ? std::strtoul(v, nullptr, 10) : 0ul;
            return std::chrono::milliseconds(n != 0ul && n < 3600000ul ? n : 240000ul);
        }();
        return cap;
    }

    // TOA_AUTOSAVE_TEST_LOAD_HANG=1: Continue's load never ends (tests only).
    bool testLoadHangs()
    {
        static const bool hangs = [] { const char *v = std::getenv("TOA_AUTOSAVE_TEST_LOAD_HANG"); return v != nullptr && v[0] == '1'; }();
        return hangs;
    }

    bool pastCap(std::chrono::steady_clock::time_point since) { return std::chrono::steady_clock::now() - since >= hangCap(); }
    uint64_t g_requestTick = 0u;  // the frame our save's job was asked for
    std::vector<uint8_t> g_built; // an event save's data, built before its job starts
    bool g_cardFailed = false;    // a save failed half way: no autosaves until the next start
    bool g_noData = false;        // such a job ran without it: the save must not reach its file
    bool g_drain = false;         // a job past the cap: the manager closes once no card RPC of it is in flight
    constexpr uint32_t kBuiltObject = 0x254u; // in the manager: what holds the save's data, with the builder's block
    constexpr uint32_t kBuiltPtr = 4u, kBuiltLength = 0xCu, kBuiltSize = 0xBFC8u;
    constexpr uint32_t kBuiltSums = 0x10u; // in the block: the sums of 0x20-0x213 (the list's part) and of 0x214 to the end
    uint32_t g_swapField = 0u, g_lastLock = 0u, g_stateLoads = 0u;

    bool inRam(uint32_t at, uint32_t size) { return (at & kRamMask) >= 0x100000u && (at & kRamMask) + size <= PS2_RAM_SIZE; }

    void take(Copy &to)
    {
        to.gameAt = rd32(kGamePtr);
        to.blockAt = rd32(kBlockPtr);
        if (!inRam(to.gameAt, kGameSize))
        {
            to.gameAt = 0u;
            return;
        }
        const uint8_t *game = g_rdram + (to.gameAt & kRamMask);
        to.game.assign(game, game + kGameSize);
        if (inRam(to.blockAt, kBlockSize))
        {
            const uint8_t *block = g_rdram + (to.blockAt & kRamMask);
            to.block.assign(block, block + kBlockSize);
        }
        else
            to.blockAt = 0u;
        to.fieldParts = false;
    }

    void put(const Copy &from)
    {
        std::memcpy(g_rdram + (from.gameAt & kRamMask), from.game.data(), from.game.size());
        if (from.blockAt != 0u)
            std::memcpy(g_rdram + (from.blockAt & kRamMask), from.block.data(), from.block.size());
    }

    void copyGuest(uint8_t *to, uint32_t from, uint32_t size)
    {
        if (inRam(from, size))
            std::memcpy(to, g_rdram + (from & kRamMask), size);
    }

    void takeFieldParts(Copy &to) // sub_002C85C0
    {
        const uint32_t field = rd32(kFieldPtr), leader = field != 0u ? rd32(field + 0x104u) : 0u;
        to.fieldParts = true;
        if (leader == 0u)
            return;
        uint8_t *game = to.game.data();
        copyGuest(game + 0x3CCu, leader + 0x18u, 12u); // x, y, z (the game copies all three)
        copyGuest(game + 0x3D8u, leader + 0x58u, 4u);
        copyGuest(game + 0x4D848u, rd32(field + 0xC4u), 0x300u);
        copyGuest(game + 0x4DB68u, field + 0xDCu, 0x10u);
        copyGuest(game + 0x4DB78u, field + 0x20u, 0x10u);
        copyGuest(game + 0x4DC48u, kFieldExtra, 0x84u);
    }

    // Once per game frame, before the manager's step.
    void watchEvents()
    {
        if (const uint32_t loads = ps2x::savestate::loadCount(); loads != g_stateLoads)
        {
            // The state before this event is not known: nothing until the player has had control.
            g_stateLoads = loads;
            g_before.gameAt = 0u;
            g_eventDone = true;
            g_eventWants = false;
            g_built.clear();
            g_eventSave = false; // a state never holds a save session (setSaveBlocker)
            g_drain = false;
            g_loadWaits = false;
            if (phase() != kNone && (mark() & kMarkForLoad) == 0u)
                g_check.store(Check::None, std::memory_order_release); // an answer from before the load says nothing about the slot now
        }
        // Continue's end not taken by the title menu 2 s after its session (a reset, another screen): states go on.
        if (g_loadWaits && !sessionRuns())
            g_loadWaits = ++g_loadIdle <= 120u;
        else
            g_loadIdle = 0u;
        const uint32_t game = rd32(kGamePtr);
        if (game == 0u || !g_available || g_cardFailed)
            return;
        if (!toa::autosave::enabled())
        {
            // Off (also switched off live in the panel, sq-markers-070): nothing from before the switch may go into a
            // save after a later live on (that waits for a map change, then starts from a fresh snapshot).
            g_before.gameAt = 0u;
            g_eventDone = true;
            g_eventWants = false;
            return;
        }
        const uint32_t word = rd32(game + 0x3ACu) & 0xFFFFu, mode = word & 0xFFFu, map = rd32(kCurMap), field = rd32(kFieldPtr);
        const bool ready = (word & 0x8000u) != 0u;
        if (map == kTitleMap)
        {
            g_before.gameAt = 0u;
            g_eventDone = true;
            g_eventWants = false;
            return;
        }
        if (const uint8_t job = rd32(kManager + kCardPresent) != 0u ? rd8(kManager + kJob) : uint8_t{0u};
            job == 0x1Fu || job == 0x20u || mode == kModeGameOver || mode == kModeGameOverLoad)
        {
            g_before.gameAt = 0u; // the player loads another game: nothing of this one goes into a save of that one
            g_eventDone = true;
            g_eventWants = false;
            return;
        }
        const bool loading = !ready || field == 0u || rd32(game + 0x3C4u) != map;
        if ((mode == kModeField || mode == kModeWorld) && loading)
            return; // an event right on entering a map: the copy is from the last free control, before the way in
        if (mode == kModeField || mode == kModeWorld)
        {
            const bool wasLocked = g_scriptLock;
            const uint32_t runsEnded = toa::cutscene_skip::runsEnded();
            const bool runEnded = runsEnded != g_runsSeen;
            g_runsSeen = runsEnded;
            if ((rd32(field + 0x264u) & 2u) == 0u)
                g_scriptLock = false;
            g_lastLock = rd32(field + 0x264u) | ((rd32(field + 8u) & 1u) << 16);
            // A skipped event can pass its 180th field and end within one game frame: its time up to the end still counts,
            // so it gets the save a watched one gets (g_before is the state before it either way).
            const uint32_t gap = rd32(game + 0x3B8u) - g_sceneAt;
            const bool late = (g_sceneSkip || (wasLocked && (toa::cutscene_skip::skipping() || runEnded))) && !g_eventDone && !g_eventWants && g_before.gameAt == game && map == g_sceneMap &&
                              gap <= 256u && g_sceneFields + gap >= kSceneFields &&
                              toa::autosave::playerHasControl(g_rdram);
            g_sceneSkip = false;
            if (late)
            {
                std::fprintf(stderr, "[autosave-card] an event cutscene starts on map %u (locks %X; skipped, it ended in the same frame)\n", map, g_lastLock);
                g_eventWants = true;
            }
            else if (toa::autosave::playerHasControl(g_rdram))
            {
                if (rd32(kMenuOpen) != 0u)
                    return;
                if ((g_eventDone || g_eventWants) && ++g_freeFrames < kEventOver)
                    return;
                g_sceneFields = 0u;
                {
                    // TOA_AUTOSAVE_TEST_COPY_TIME=1 (tests): the copy's cost, every 600 copies the mean and the worst
                    static const bool timed = std::getenv("TOA_AUTOSAVE_TEST_COPY_TIME") != nullptr;
                    static uint64_t sumNs = 0u, worstNs = 0u, copies = 0u;
                    const auto start = timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                    take(g_before);
                    takeFieldParts(g_before);
                    if (timed)
                    {
                        const uint64_t ns = static_cast<uint64_t>(
                            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
                        sumNs += ns;
                        worstNs = std::max(worstNs, ns);
                        if (++copies % 600u == 0u)
                        {
                            std::fprintf(stderr, "[autosave-card] test: copy before events %llu times, mean %.1f us, worst %.1f us\n",
                                         static_cast<unsigned long long>(copies), sumNs / 600.0 / 1000.0, worstNs / 1000.0);
                            sumNs = worstNs = 0u;
                        }
                    }
                }
                g_eventDone = g_eventWants = false;
                return;
            }
            else
            {
                g_freeFrames = 0u;
                if (g_before.gameAt != 0u && !g_before.fieldParts)
                    takeFieldParts(g_before);
            }
        }
        if (!g_eventDone && !g_eventWants && g_before.gameAt == game)
        {
            const uint32_t now = rd32(game + 0x3B8u); // the game's count of vblanks
            if (map != g_sceneMap)
                g_sceneFields = 0u;
            else if (g_scriptLock && toa::cutscene_skip::inEventCutscene(g_rdram) &&
                     now - g_sceneAt <= (toa::cutscene_skip::skipping() ? 256u : 30u)) // a skip: up to 64 updates a frame
            {
                g_sceneFields += now - g_sceneAt;
                g_sceneSkip = toa::cutscene_skip::skipping();
            }
            g_sceneMap = map;
            g_sceneAt = now;
            const bool cutscene = g_sceneFields >= kSceneFields || (g_scriptLock && mode == kModeMovie);
            const bool battle = mode == kModeBattle && (map == kEventBattleMap || (g_lastLock & 3u) != 0u);
            if (cutscene || battle)
            {
                std::fprintf(stderr, "[autosave-card] %s starts on map %u (locks %X)\n", battle ? "an event's battle" : "an event cutscene", map, g_lastLock);
                g_eventWants = true;
            }
            else if (mode == kModeBattle)
                g_eventDone = true; // a plain encounter
        }
        if (!g_eventWants)
            return;
        switch (requestSession())
        {
        case toa::autosave::Result::Started:
            g_use = g_before;
            g_eventSave = true;
            toa::save_thumb::captureForSave();
            toa::autosave::eventSaved();
            break;
        case toa::autosave::Result::Busy:
            if (sessionRuns() || rd32(kManager + kCardPresent) != 0u)
                break; // a write still runs: this event gives none
            return;    // the card worker is not done yet: next frame
        default: break;
        }
        g_eventWants = false;
        g_eventDone = true;
    }

    void lockHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kLockEntry && GPR_U32(ctx, 31) == kScriptLockRa)
            g_scriptLock = true;
        g_lock(rdram, ctx, runtime);
    }

    const char *stampSaveBlocked();

    const char *stateBlocked()
    {
        // Also while Continue loads the autosave, up to the frame the title menu takes its end: a state from then would
        // come back with the Load list open over the game.
        if (g_loadWaits)
            return "the autosave is being loaded";
        if (const char *why = stampSaveBlocked())
            return why;
        if (const char *why = toa::battle_retry::stateBlocked())
            return why;
        if (!sessionRuns())
            return nullptr;
        return (mark() & kMarkForLoad) != 0u ? "the autosave is being loaded" : "an autosave is being written";
    }

    void putLive()
    {
        put(g_live);
        wr32(kFieldPtr, g_swapField);
        g_swapped = false;
    }

    // TOA_AUTOSAVE_TEST_PARTS=<n>[,<limit>] (tests): the builder is made to return early n times, and its block is compared
    // with the one of a run before it that was not. With a limit the first one is given up after that many parts.
    struct TestParts
    {
        uint32_t cut = 0u, limit = 100000u;
    };
    const TestParts &testParts()
    {
        static const TestParts parts = []
        {
            TestParts p;
            if (const char *value = std::getenv("TOA_AUTOSAVE_TEST_PARTS"))
            {
                char *end = nullptr;
                p.cut = static_cast<uint32_t>(std::strtoul(value, &end, 10));
                if (*end == ',')
                    p.limit = static_cast<uint32_t>(std::strtoul(end + 1, nullptr, 10));
            }
            return p;
        }();
        return parts;
    }

    // The builder only computes: it takes one block of the heap and copies, with no wait and no call into the kernel. A
    // checkpoint that asks for the scheduler (another thread posted an event) makes it return early, with ctx->pc where it
    // goes on. It goes on at once, here, the way the scheduler would call it: the game never runs on the copy, the save
    // never holds two moments, and nothing the builder did already is done twice. False: not at its end after `limit` parts
    // (counted on until its block is there, so that it is never left inside the heap's code). The object's block is null before.
    bool runBuilder(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t cut, uint32_t limit)
    {
        const uint32_t object = GPR_U32(ctx, 4);
        const uint32_t back = GPR_U32(ctx, 31);
        uint32_t parts = 0u;
        for (Handler next = g_build; parts < limit || !inRam(rd32(object + kBuiltPtr), kBuiltSize); next = runtime->lookupFunction(ctx->pc))
        {
            g_ps2xEeDeferBudget.store(~uint64_t{0}, std::memory_order_relaxed); // no checkpoint on the way
            if (parts++ < cut)
                runtime->eeScheduler().postEvent(EeEvent{EeEventType::ExternalWake, ~0u, 0u}); // nothing waits for it
            next(rdram, ctx, runtime);
            if (ctx->pc == back || !runtime->hasFunction(ctx->pc))
                break;
        }
        if (ctx->pc == back && parts == 1u)
            return true;
        if (limit > 1u)
            std::fprintf(stderr, "[autosave-card] the save's data was built in %u parts%s\n", parts, ctx->pc != back ? ", not complete" : "");
        return ctx->pc == back;
    }

    void putUse()
    {
        put(g_use);
        g_swapField = rd32(kFieldPtr);
        wr32(kFieldPtr, 0u); // sub_002C85C0 then leaves the copy's field parts alone
        g_swapped = true;
    }

    // The builder on g_use, outside a job, into g_built; its object is the manager's own, which is idle. False: not complete.
    bool buildUse(uint8_t *rdram, const R5900Context &at, PS2Runtime *runtime)
    {
        const uint32_t object = kManager + kBuiltObject;
        const uint32_t freeBlock = rd32(rd32(object) + 0xCu); // the object's own clean-up (sub_002E0FB0)
        // The copy goes back to where it was taken from: if the game has moved either block since (a map change during the
        // scan), writing it there would overwrite what lives there now.
        static bool testMoved = std::getenv("TOA_AUTOSAVE_TEST_MOVED") != nullptr; // tests: the first event save finds the block moved
        const uint32_t blockNow = std::exchange(testMoved, false) ? rd32(kBlockPtr) + 0x10u : rd32(kBlockPtr);
        if (g_use.gameAt == 0u || g_use.gameAt != rd32(kGamePtr) || (g_use.blockAt != 0u && g_use.blockAt != blockNow) ||
            !runtime->hasFunction(freeBlock))
        {
            if (g_use.gameAt != 0u)
                std::fprintf(stderr, "[autosave-card] the game's data moved since the copy before the event: the event's save is not built\n");
            return false;
        }
        uint32_t copyMap = 0u;
        std::memcpy(&copyMap, g_use.game.data() + 0x3C4u, sizeof copyMap);
        if ((copyMap >= kFieldOverlayMaps || rd32(kCurMap) >= kFieldOverlayMaps) && rd32(kOverlayId) != kOverlayField)
        {
            std::fprintf(stderr, "[autosave-card] map %u / %u needs the field overlay, overlay %u is loaded: the event's save is not built\n",
                         copyMap, rd32(kCurMap), rd32(kOverlayId));
            return false;
        }
        wr32(object + kBuiltPtr, 0u); // as the job does before its own run
        const auto call = [&at](uint32_t function)
        {
            R5900Context ctx = at;
            SET_GPR_U32((&ctx), 4, object);
            SET_GPR_U32((&ctx), 5, kSlot);
            SET_GPR_U32((&ctx), 29, (GPR_U32((&at), 29) & ~0xFu) - 0x80u);
            SET_GPR_U32((&ctx), 31, kResume); // never run: the loops below end there
            ctx.pc = function;
            return ctx;
        };
        const auto build = [&](uint32_t cut, uint32_t limit, std::vector<uint8_t> &bytes)
        {
            R5900Context ctx = call(kBuildEntry);
            const bool whole = runBuilder(rdram, &ctx, runtime, cut, limit);
            const uint32_t block = rd32(object + kBuiltPtr);
            if (!inRam(block, kBuiltSize))
                return false;
            bytes.assign(g_rdram + (block & kRamMask), g_rdram + (block & kRamMask) + kBuiltSize);
            std::fill_n(bytes.begin() + 0x18, 8, uint8_t{0}); // two words the builder never writes and no sum covers: what the heap held before
            ctx = call(freeBlock);
            while (ctx.pc != kResume && runtime->hasFunction(ctx.pc))
            {
                g_ps2xEeDeferBudget.store(~uint64_t{0}, std::memory_order_relaxed);
                runtime->lookupFunction(ctx.pc)(rdram, &ctx, runtime);
            }
            return whole && ctx.pc == kResume;
        };
        const TestParts &test = testParts();
        static bool given = false; // the test's limit: the first save only, the next one has to work
        std::vector<uint8_t> want;
        bool whole = false;
        take(g_live);
        try
        {
            putUse();
            if (test.cut != 0u) [[unlikely]]
            {
                build(0u, ~0u, want);
                putLive();
                putUse();
            }
            whole = build(test.cut, std::exchange(given, true) ? TestParts{}.limit : test.limit, g_built);
        }
        catch (...) // the thread leaves the builder for a wait or an exit
        {
            g_ps2xEeDeferBudget.store(0u, std::memory_order_relaxed);
            putLive();
            g_built.clear();
            throw;
        }
        g_ps2xEeDeferBudget.store(0u, std::memory_order_relaxed); // the next checkpoint renews it
        putLive();
        if (!want.empty())
        {
            std::fprintf(stderr, "[autosave-card] test: the block of the interrupted run is %s", want == g_built ? "equal" : "different at");
            for (size_t i = 0u, shown = 0u; i < std::min(want.size(), g_built.size()) && shown < 32u; ++i)
                if (want[i] != g_built[i])
                    ++shown, std::fprintf(stderr, " 0x%zX:%02X/%02X", i, want[i], g_built[i]);
            std::fputc('\n', stderr);
        }
        if (!whole)
            g_built.clear();
        return whole;
    }

    // The job's own run of the builder for an event's save: only its block is needed, the state it changes goes back.
    // Without the data (no known way leads there) the block gets sums that do not match: the state in the middle of an
    // event is never a save, not on the card and not in the file.
    void buildHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc != kBuildEntry || g_swapped || phase() != kWrite || !g_eventSave) [[likely]]
        {
            // A map change's save is built from the live game some frames after the request: if an event, a battle or a
            // menu has begun in between, that moment is no save. It is dropped as an event's save without its data is:
            // the card gets back what it held, the file stays.
            if (ctx->pc == kBuildEntry && !g_swapped && phase() == kWrite && !g_eventSave) [[unlikely]]
            {
                const uint64_t now = runtime->eeScheduler().currentVSyncTick();
                static bool testLost = std::getenv("TOA_AUTOSAVE_TEST_NO_CONTROL") != nullptr; // tests: the first one finds no control
                // A door's script has named the next map already (g_Game + 0x3C4) while the old one still stands.
                const uint32_t game = rd32(kGamePtr);
                const bool leaves = game != 0u && rd32(game + 0x3C4u) != rd32(kCurMap);
                const bool control = !std::exchange(testLost, false) && !leaves && toa::autosave::playerHasControl(g_rdram);
                std::fprintf(stderr, "[autosave-card] the save's data is built %llu frames after the request%s\n",
                             static_cast<unsigned long long>(now >= g_requestTick ? now - g_requestTick : 0u),
                             control ? "" : ", the player has no control any more: dropped, the one before stays");
                if (!control)
                    g_noData = true;
                // The builder's first call (sub_002C85C0) puts the leader's place and the map's state into g_Game, for the
                // save. A door's script has put the place on the next map into the same words (+0x3CC) until that map reads
                // it: written over, the party comes out at the old map's numbers there, off the floor (GitHub issue 41). On
                // the PS2 only a save screen does that. So g_Game gets them back once the block is built.
                struct Part
                {
                    uint32_t at, size;
                };
                static constexpr Part kParts[] = {{0x3CCu, 0x10u}, {0x4D848u, 0x300u}, {0x4DB68u, 0x10u}, {0x4DB78u, 0x10u}, {0x4DC48u, 0x84u}};
                std::array<uint8_t, 0x3B4> kept{};
                const auto parts = [&](bool back)
                {
                    uint32_t from = 0u;
                    for (const Part &part : kParts)
                    {
                        if (inRam(game + part.at, part.size))
                        {
                            uint8_t *ram = g_rdram + ((game + part.at) & kRamMask);
                            std::memcpy(back ? ram : kept.data() + from, back ? kept.data() + from : ram, part.size);
                        }
                        from += part.size;
                    }
                };
                parts(false);
                const auto done = [&]
                {
                    g_ps2xEeDeferBudget.store(0u, std::memory_order_relaxed); // the next checkpoint renews it
                    parts(true);
                };
                try
                {
                    runBuilder(rdram, ctx, runtime, 0u, ~0u); // whole, before anything else of the game runs
                }
                catch (...)
                {
                    done();
                    throw;
                }
                done();
                return;
            }
            g_build(rdram, ctx, runtime);
            return;
        }
        const R5900Context start = *ctx;
        const uint32_t object = GPR_U32(ctx, 4);
        Timed timed;
        std::vector<uint8_t> built = std::exchange(g_built, {});
        static bool lost = std::getenv("TOA_AUTOSAVE_TEST_NO_DATA") != nullptr; // tests: the first event save has none
        if (std::exchange(lost, false))
            built.clear();
        if (built.size() != kBuiltSize) [[unlikely]]
        {
            std::fprintf(stderr, "[autosave-card] an event's save without its data: dropped\n");
            g_noData = true;
            built.assign(kBuiltSize, 0u);
            std::fill_n(built.begin() + kBuiltSums, 8, uint8_t{0xFF});
        }
        take(g_live);
        g_swapField = rd32(kFieldPtr);
        wr32(kFieldPtr, 0u);
        const auto back = []
        {
            g_ps2xEeDeferBudget.store(0u, std::memory_order_relaxed);
            if (g_live.gameAt != 0u)
                put(g_live);
            wr32(kFieldPtr, g_swapField);
        };
        try
        {
            runBuilder(rdram, ctx, runtime, 0u, 1u);
        }
        catch (...)
        {
            back();
            throw;
        }
        back();
        if (const uint32_t block = rd32(object + kBuiltPtr); inRam(block, kBuiltSize))
        {
            std::copy(built.begin(), built.end(), g_rdram + (block & kRamMask));
            wr32(object + kBuiltLength, kBuiltSize);
            *ctx = start; // whatever was left of it: the block is whole
            ctx->pc = GPR_U32(ctx, 31);
        }
    }

    bool heapHasRoom()
    {
        uint32_t node = rd32(rd32(kHeaps) + rd32(kHeapIndex) * 12u + 4u);
        for (int i = 0; node != 0u && i < 4096; ++i, node = rd32(node + 4u))
            if (rd32(node + 8u) >= kMinFreeBlock && rd32(node + 8u) < PS2_RAM_SIZE)
                return true;
        return false;
    }

    // sub_002E0470's writes: forget the slot table and scan the card again.
    void rescanNow()
    {
        if (rd32(kManager + kCardPresent) == 0u)
        {
            wr8(kManager + kJob, 0u);
            return;
        }
        if (const uint32_t record = rd32(kRecordPtr))
            wr32(record + 0x20128u, 0u);
        for (const uint32_t off : {0x288u, 0x274u, 0x278u, 0x264u, 0x268u, 0x26Cu, 0x298u, 0x27Cu})
            wr32(kManager + off, 0u);
        const uint32_t flags = rd32(kManager + kSlotFlags), bytes = rd32(kManager + 0x294u);
        const uint32_t count = rd32(kManager + kSlotCount);
        for (uint32_t i = 0; i < count && i < 256u; ++i)
        {
            wr32(flags + i * 4u, 0u);
            wr8(bytes + i, 0u);
        }
        wr32(kManager + 0x270u, rd32(kManager + 0x21Cu));
        wr32(kManager + kCardFlags, rd32(kManager + kCardFlags) & ~0x80u);
        wr8(kManager + kJob, 0x22u);
        wr8(kManager + kState, 0x41u);
    }

    // save_commit: the files of a save are due. Ours go to the worker: "pending", the files, the note with their hash.
    // The game's job is over by then, but our session (and so the icon, and a list that waits) goes on until the worker
    // is done. Without the note nothing is written: the next run could not tell our file from the player's.
    // A job that failed (a full card) leaves a part of a save on the card and maybe broken system data: the card gets back
    // what it held before the job, as the files do, so the player can still save and load. When the disk refuses the files, the card's next
    // commit tries them again, with the note. Another save put in slot 50's file meanwhile stays.
    bool handOver(bool ended)
    {
        if (phase() != kWrite)
            return false;
        if (!ended) // the job hangs: the hold stays to its end, which gives the card back what it held; nothing is written
        {
            if (!std::exchange(g_hangs, true))
            {
                g_hangSince = std::chrono::steady_clock::now();
                card::abandonCardSave();
                g_result = kJobFailed;
                std::fprintf(stderr, "[autosave-card] the save to slot %u has not ended after 30 s: given up, its file stays as it was\n", kSlot);
            }
            return true;
        }
        if (g_hangs) // the given-up job ended after all: save_commit drops what it wrote
            return false;
        Timed timed;
        const uint8_t job = rd8(kManager + kJob);
        g_result = g_noData && job == kJobSaved ? kJobFailed : job;
        ps2x::toasave::CardSave save;
        save.failed = g_result != kJobSaved;
        save.keep = slotFile().filename().string();
        // asked again when the disk refused; the player may have saved to the slot by then
        save.beforeFile = [ours = std::make_shared<std::string>()](const std::string &file, const std::vector<uint8_t> &bytes) {
            using ps2x::toasave::FileStep;
            if (file != slotFile().filename().string())
                return FileStep::Write;
            const std::string hash = contentHash(bytes);
            if (ours->empty())
                *ours = hash;
            else if (*ours != hash)
                return FileStep::Write;
            const Note note = readNote();
            if (slotFileThere() && !fileIsOurs(note))
                return FileStep::Keep;
            return writeNote({note.sha256, true, hash}) ? FileStep::Write : FileStep::Refuse;
        };
        save.late = [] {
            settleNote(readNote());
            std::fprintf(stderr, "[autosave-card] the save to slot %u that waited for the disk is in its file now\n", kSlot);
        };
        save.after = [](bool written, bool waits) {
            if (const Note note = readNote(); note.pending && !waits)
                settleNote(note);
            g_written.store(written ? Written::Good : waits ? Written::Waits : Written::Failed, std::memory_order_release);
        };
        return card::finishCardSaveInBackground(std::move(save));
    }

    // The session came to nothing: a map change's save is asked for again, an event's is not (its moment is over).
    void again()
    {
        if (g_eventSave)
            std::fprintf(stderr, "[autosave-card] no save at this event: a list is open or there is no memory for it\n");
        else
            toa::autosave::askAgain();
    }

    void endSession()
    {
        setPhase((mark() & kMarkOwned) != 0u ? kClose : kNone);
    }

    // The scan is done: the save itself (false: not now, the next chance is asked again).
    bool startWrite(uint8_t *rdram, const R5900Context &at, PS2Runtime *runtime)
    {
        const uint32_t game = rd32(kGamePtr);
        // A screen waits, or the player has no control any more (an event, a battle): not this moment.
        if (game == 0u || (mark() & kMarkRescan) != 0u || (!g_eventSave && !toa::autosave::playerHasControl(g_rdram)))
            return false;
        if (!toa::autosave::enabled()) // a save state taken during a session, loaded with autosave off
            return true;
        if (!cardReady() || rd32(kManager + kSlotCount) <= kSlot || !checkedOurs())
        {
            std::fprintf(stderr, "[autosave-card] the card or slot %u is not ours to write: no autosave (card flags %X, slot check %d)\n", kSlot,
                         rd32(kManager + kCardFlags), static_cast<int>(g_check.load()));
            return true;
        }
        if (card::cardSaveUnwritten()) // the disk refuses an earlier save: the next one could not go out in one step
        {
            std::fprintf(stderr, "[autosave-card] an earlier save is not in its files yet: no autosave\n");
            return true;
        }
        if (!slotUsed() && !roomForTwo())
        {
            std::fprintf(stderr, "[autosave-card] the card has no room for an autosave next to a new save of yours (free %u, one save %u): no autosave\n",
                         card::cardFreeClusters(), rd32(kManager + kSaveSize));
            return true;
        }
        g_built.clear();
        g_noData = false;
        g_requestTick = runtime->eeScheduler().currentVSyncTick();
        if (g_eventSave)
        {
            const uint32_t count = rd32(game + kSaveCounterGame + kCounter) + 1u, saves = count > kCounterMax ? kCounterMax : count;
            std::memcpy(g_use.game.data() + kSaveCounterGame + kCounter, &saves, sizeof saves);
            if (!buildUse(rdram, at, runtime))
            {
                std::fprintf(stderr, "[autosave-card] the data of this save is not complete: the card is not written%s\n", slotUsed() ? ", the one before stays" : "");
                return true;
            }
        }
        g_written.store(Written::None, std::memory_order_release);
        g_result = 0u;
        g_hangs = false;
        if (!g_eventSave)
            toa::save_thumb::captureForSave(); // the picture in the list: the screen as it is now
        wr32(kManager + kReqSlot, kSlot);
        wr32(kManager + kNewSave, slotUsed() ? 0u : 1u);
        bumpCounter(game + kSaveCounterGame);
        bumpCounter(kSysRecord);
        wr32(kManager + kReqClear, 0u);
        wr8(kManager + kJob, kJobSave);
        wr8(kManager + kState, kStateSave);
        setPhase(kWrite);
        std::fprintf(stderr, "[autosave-card] save to slot %u started\n", kSlot);
        return true;
    }

    void startLoadJob()
    {
        if (!cardReady() || !slotUsed())
        {
            std::fprintf(stderr, "[autosave-card] slot %u is not on the card: no load\n", kSlot);
            g_load = Load::Failed;
            endSession();
            return;
        }
        wr32(kManager + kReqSlot, kSlot); // sub_002E03A0(manager, slot)
        wr8(kManager + kJob, 0x1Fu);
        wr8(kManager + kState, 0x3Cu);
        setPhase(kLoad);
        static const uint32_t holdMs = [] { const char *v = std::getenv("TOA_AUTOSAVE_TEST_RPC_HOLD_MS"); return v != nullptr ? static_cast<uint32_t>(std::strtoul(v, nullptr, 10)) : 0u; }();
        if (holdMs != 0u) // tests: the load's card call stays in flight past the cap
            ps2x::iop::testHoldNextRpc(holdMs);
    }

    // One frame of the session, before the manager's own step. True: a guest call is due (open or close).
    // A job past the cap: closing the manager frees the buffers a card RPC still in flight writes into, so the close waits
    // for its end (the game's own step goes on meanwhile). True: close now, before the game's step.
    bool drained()
    {
        if (ps2x::iop::IopSubsystem *iop = ps2x::iop::IopSubsystem::current(); iop != nullptr && iop->hasPendingRpc())
        {
            static uint32_t said = 0u;
            if (said++ % 300u == 0u)
                std::fprintf(stderr, "[autosave-card] a card RPC of the ended job is still in flight: the manager stays open until it ends\n");
            return false;
        }
        g_drain = false;
        endSession();
        std::fprintf(stderr, "[autosave-card] no card RPC in flight: the manager closes\n");
        return phase() == kClose;
    }

    bool step(uint8_t *rdram, const R5900Context &at, PS2Runtime *runtime)
    {
        if (g_drain)
            return drained();
        Timed timed;
        const uint8_t job = rd8(kManager + kJob);
        switch (phase())
        {
        case kOpen:
        case kClose: return true;
        case kScan:
            ++g_scanFrames;
            // The first card check after a state load (or with another card) drops the scan and leaves the job idle with the
            // card there and the slots not read; the game's own screens then scan again as well.
            if (!jobRuns() && rd32(kManager + kCardPresent) != 0u && (rd32(kManager + kCardFlags) & 0x87u) == 5u && g_scanAgain < 5u &&
                g_scanFrames >= 30u * (g_scanAgain + 1u))
            {
                ++g_scanAgain;
                rescanNow();
                return false;
            }
            // "idle" without a ready card in the first two seconds: the card's check has not come round yet
            if (g_scanFrames <= (jobRuns() ? kMaxScan : cardReady() ? 0u : 120u))
                return false;
            if (g_check.load(std::memory_order_acquire) == Check::Runs && g_scanFrames <= kMaxScan)
                return false; // the worker still reads our slot's file
            if (!jobRuns() && rd32(kManager + kCardPresent) != 0u)
            {
                if ((mark() & kMarkForLoad) != 0u)
                {
                    startLoadJob();
                    return false;
                }
                if (startWrite(rdram, at, runtime))
                {
                    if (phase() != kWrite)
                        endSession();
                    return false;
                }
                again();
            }
            else
                std::fprintf(stderr, "[autosave-card] the card scan did not end (job 0x%02X): no autosave\n", job);
            g_load = Load::Failed;
            endSession();
            return false;
        case kWrite:
            // save_commit hands the files over in the poll that ends the job; the session lasts until they are written.
            // Still held: the job was ended from outside the poll, which hands over right after this step.
            // Given up (g_hangs): the card stays held and nothing of the job is written, but the job still runs to its end,
            // so the game takes the card's last answer from the IOP (a closed manager would leave it there, and with it every
            // save state waiting for a safe point); its end gives the card back what it held.
            // At most hangCap(): a job that never ends must not keep the session (and save states) waiting, nor the hold
            // keep later saves from the disk.
            if (jobRuns() || card::cardSaveBusy() || (!g_hangs && card::cardSaveHeld()))
            {
                if (!g_hangs || !pastCap(g_hangSince))
                    return false;
                std::fprintf(stderr, "[autosave-card] the given-up save to slot %u still runs %lld s later: the session ends without it, no more autosaves until the game is started again\n", kSlot,
                             static_cast<long long>(std::chrono::duration_cast<std::chrono::seconds>(hangCap()).count()));
                card::endGivenUpSave(slotFile().filename().string());
                g_cardFailed = true;
                g_drain = true;
                return drained();
            }
            if (const uint8_t result = g_result != 0u ? g_result : job; result == kJobSaved && g_written.load(std::memory_order_acquire) == Written::Waits)
                std::fprintf(stderr, "[autosave-card] save to slot %u: its file was not written, the one before stays until the disk takes the new one\n", kSlot);
            else if (result == kJobSaved && g_written.load(std::memory_order_acquire) == Written::Failed)
                std::fprintf(stderr, "[autosave-card] save to slot %u: its file was not written, the one before stays\n", kSlot);
            else if (result == kJobSaved)
                std::fprintf(stderr, "[autosave-card] save to slot %u done, at most %lld us in a frame on the game thread\n", kSlot,
                             static_cast<long long>(g_worstUs));
            else
            {
                g_cardFailed = g_hangs || !g_noData; // without its data the card itself is fine, unless the job hung
                std::fprintf(stderr, "[autosave-card] save to slot %u failed (card result 0x%02X): the one before stays%s\n", kSlot, result,
                             g_cardFailed ? ", no more autosaves until the game is started again" : "");
            }
            endSession();
            return false;
        case kLoad:
            if (jobRuns() || testLoadHangs())
                return false;
            g_load = job == 0x20u ? Load::Done : Load::Failed;
            endSession();
            return false;
        default: return false;
        }
    }

    void finishCall(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t f = GPR_U32(ctx, 29);
        const uint32_t ra = rd32(f + 4u);
        wr32(f, 0u);
        SET_GPR_U32(ctx, 29, f + kFrameSize);
        SET_GPR_U32(ctx, 31, ra);
        if (rd32(f + 8u) != 0u) // opened: scan, as the game's screens do right after
        {
            rescanNow();
            g_scanFrames = 0u;
            g_scanAgain = 0u;
            setPhase(kScan);
        }
        else
            wr8(kManager + kMark, 0u);
        SET_GPR_U32(ctx, 4, kManager);
        ctx->pc = kTickEntry;
        g_tick(rdram, ctx, runtime);
    }

    void resumeHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (rd32(GPR_U32(ctx, 29)) != kFrameMagic)
        {
            std::fprintf(stderr, "[autosave-card] resume without a frame (sp 0x%08X): the game cannot go on\n", GPR_U32(ctx, 29));
            ps2x::stopOnError(*runtime);
            return;
        }
        finishCall(rdram, ctx, runtime);
    }

    void stampTick(uint8_t *rdram, const R5900Context &at, PS2Runtime *runtime);

    // The manager's per-frame step (the game's main thread).
    void managerTickHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kTickEntry && GPR_U32(ctx, 4) == kManager && !g_swapped)
        {
            watchEvents();
            stampTick(rdram, *ctx, runtime);
        }
        if (ctx->pc == kTickEntry && GPR_U32(ctx, 4) == kManager && sessionRuns() && step(rdram, *ctx, runtime)) [[unlikely]]
        {
            const bool open = phase() == kOpen;
            if (open && (rd32(kManager + kCardPresent) != 0u || !heapHasRoom()))
            {
                // a screen has the manager open, or there is no memory for its buffers: ask again later
                wr8(kManager + kMark, 0u);
                g_load = Load::Failed;
                again();
            }
            else
            {
                if (open)
                    flag(kMarkOwned, true);
                const uint32_t f = GPR_U32(ctx, 29) - kFrameSize;
                wr32(f, kFrameMagic);
                wr32(f + 4u, GPR_U32(ctx, 31));
                wr32(f + 8u, open ? 1u : 0u);
                SET_GPR_U32(ctx, 29, f);
                SET_GPR_U32(ctx, 4, kManager);
                SET_GPR_U32(ctx, 31, kResume);
                if (runtime->dispatchGuestBranch(rdram, ctx, open ? kOpenEntry : kCloseEntry, kResume - 8u, kResume,
                                                 PS2Runtime::GuestBranchKind::DirectCall, "JAL"))
                    finishCall(rdram, ctx, runtime);
                return; // else the scheduler goes on; the call comes back to kResume
            }
        }
        g_tick(rdram, ctx, runtime);
    }

    // A screen opens the manager: from now on it is the screen's (its own open does nothing on an open manager).
    void openHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kOpenEntry && GPR_U32(ctx, 31) != kResume && GPR_U32(ctx, 4) == kManager && sessionRuns()) [[unlikely]]
        {
            if (phase() == kOpen) // not begun yet: the screen goes first
            {
                const bool load = (mark() & kMarkForLoad) != 0u;
                wr8(kManager + kMark, 0u);
                if (load)
                    g_load = Load::Failed; // Continue's load is not taken up: the title menu opens the Load list
                else
                    again();
            }
            else
            {
                flag(kMarkOwned, false);
                if (phase() == kClose)
                    setPhase(kNone);
            }
        }
        g_open(rdram, ctx, runtime);
    }

    // A screen closes the manager during the session: not now, the session closes it at its end.
    void closeHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kCloseEntry && GPR_U32(ctx, 31) != kResume && GPR_U32(ctx, 4) == kManager && sessionRuns()) [[unlikely]]
        {
            flag(kMarkRescan, false);
            flag(kMarkOwned, true);
            ctx->pc = GPR_U32(ctx, 31);
            return;
        }
        g_close(rdram, ctx, runtime);
    }

    void rescanHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kRescanEntry && GPR_U32(ctx, 4) == kManager && sessionRuns()) [[unlikely]]
        {
            flag(kMarkRescan, true);
            std::fprintf(stderr, "[autosave-card] save / load list opened during the autosave: it waits\n");
            ctx->pc = GPR_U32(ctx, 31);
            return;
        }
        g_rescan(rdram, ctx, runtime);
    }

    void listUpdateHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kListUpdateEntry && mark() <= kMarkAll && (mark() & kMarkRescan) != 0u) [[unlikely]]
        {
            const uint32_t state = GPR_U32(ctx, 4) + kListStateOff;
            if (sessionRuns())
                wr32(state, 0u); // the list's inert state: it draws, and waits
            else
            {
                wr8(kManager + kMark, 0u);
                rescanNow();
                wr32(state, 1u); // "reading the card", as right after the list opened
            }
        }
        g_list(rdram, ctx, runtime);
    }

    // ---- "50 Auto" in the Save and Load lists ---------------------------------------------------------------------
    // sub_00383E90 fills the six visible rows of both lists. Per row it prints the slot number ("%d") into a buffer on
    // its stack, makes the row's text object of it (sub_00350ED0), then sub_00350B80 turns each digit glyph into the
    // list's digit picture and hides any other glyph. For the autosave slot's row, while its file is the autosave
    // (toasave.h autosaveOwns, the rule the launcher uses as well), those two calls get "50 Auto" instead: the text
    // object takes the longer text, and sub_00350B80 only sees the two digit glyphs, so the word stays in the game's
    // font. Display only: nothing is written to the card or the save, and the list's order is the game's own.
    constexpr uint32_t kTextEntry = TOA_A(0x350ED0u), kDigitsEntry = TOA_A(0x350B80u);
    constexpr uint32_t kRowTextRa = TOA_A(0x383F60u), kRowDigitsRa = TOA_A(0x383F74u); // the number's two calls in sub_00383E90
    constexpr uint32_t kGlyphNext = 0x184u, kGlyphChar = 0x188u, kTextFirstGlyph = 0x4u;
    constexpr char kRowMark[] = "50 Auto";
    Handler g_text = nullptr, g_digits = nullptr;
#if defined(TOA_REGION_JP) && TOA_REGION_JP
    // The Japanese font's letters fill their 10 x 12 cell down to its lower edge, where the row's play time begins. The
    // word's letters get a lower cell with the same upper edge, so that they end clear of it; the row's own digits keep the
    // game's size.
    constexpr uint32_t kPlaceEntry = TOA_A(0x346560u), kRowPlaceRa = TOA_A(0x383FB0u); // puts a text at its place
    constexpr uint32_t kGlyphHeight = 0x154u, kGlyphY = 0x174u; // the cell's height, and its middle within the text
    constexpr float kRowHeight = 12.0f, kRowWordHeight = 10.5f;
    Handler g_place = nullptr;
#endif

    // The glyph of digit `d`. The USA game keeps one byte per glyph, the Japanese game the full-width Shift-JIS pair.
    bool glyphIs(uint32_t glyph, char d)
    {
#if defined(TOA_REGION_JP) && TOA_REGION_JP
        return rd8(glyph + kGlyphChar) == 0x82u && rd8(glyph + kGlyphChar + 1u) == uint8_t(0x4F + (d - '0'));
#else
        return rd8(glyph + kGlyphChar) == uint8_t(d);
#endif
    }

    bool textIs(uint32_t at, std::string_view text)
    {
        if (!inRam(at, uint32_t(text.size()) + 1u))
            return false;
        for (size_t i = 0; i < text.size(); ++i)
            if (rd8(at + uint32_t(i)) != uint8_t(text[i]))
                return false;
        return rd8(at + uint32_t(text.size())) == 0u;
    }


    // The "AUTO" stamp across the party panel of the Load list while the cursor is on No. 50 and it holds the
    // autosave. It is one more quad of the game's own 2D list (RenderWare Im2D, drawn right after the panel's
    // front-most group), so the menu's fades, the wide view and both renderers treat it as the panel itself.
    constexpr uint32_t kMenu = TOA_A(0x646D90u), kMenuClass = TOA_A(0x5D3820u), kMenuState = TOA_A(0x647614u);
    constexpr uint32_t kMenuMode = TOA_A(0x646E30u), kRowAt = TOA_A(0x6475ACu), kRowTop = TOA_A(0x646F84u);
    constexpr uint32_t kCharaStat = TOA_A(0x647030u), kMember = TOA_A(0x6470D0u), kMemberSize = 0xB0u;
    constexpr uint32_t kGroupEntry = TOA_A(0x363EF0u); // draws one priority group of the 2D list
    constexpr uint32_t kMenu2D = TOA_A(0x6179A0u);     // the 2D list: 128 groups of 0x420 B, one per priority
    constexpr uint32_t kRenderStateSet = TOA_A(0x5E8C48u), kIm2DPrimitive = TOA_A(0x5E8C58u); // engine function words
    constexpr uint32_t kRasterCreate = TOA_A(0x199550u), kRasterFromImage = TOA_A(0x1992A8u), kRasterDestroy = TOA_A(0x199650u); // RwRaster Create, SetFromImage, Destroy
    constexpr uint32_t kImageCreate = TOA_A(0x198470u), kImageAllocate = TOA_A(0x198580u), kImageDestroy = TOA_A(0x198510u); // RwImage
    constexpr uint32_t kStampW = 512u, kStampH = 128u;
    constexpr uint8_t kStampInk[3] = {130u, 92u, 12u}; // the gold-brown of the menu's frame
    constexpr uint8_t kStampRuns[] = {
#include "autosave_stamp.inc"
    };
    Handler g_group = nullptr;
    uint32_t g_stamp = 0u;     // its RenderWare raster in guest memory
    std::chrono::steady_clock::time_point g_stampSeen;      // the last frame that wanted it
    std::chrono::steady_clock::time_point g_stampSaveAsked; // the last time a state save waited for it to go
    uint32_t g_stampTicks = 0u, g_stampDrawTick = 0u;     // frames (stampTick) and the frame of its last draw
    uint32_t g_stampLoads = 0u;                           // the state load count it was made under
    bool g_stampWanted = false; // this frame shows it (stampTick)
    bool g_stampOff = false;   // the raster could not be made: no stamp this run

    float rdf(uint32_t a)
    {
        float f;
        std::memcpy(&f, g_rdram + (a & kRamMask & ~3u), 4u);
        return f;
    }
    void wrf(uint32_t a, float f) { std::memcpy(g_rdram + (a & kRamMask & ~3u), &f, 4u); }

    // A guest function, run to its return (its stack below sp).
    uint32_t guestCall(uint8_t *rdram, const R5900Context &at, PS2Runtime *runtime, uint32_t function, std::initializer_list<uint32_t> args, uint32_t sp)
    {
        R5900Context ctx = at;
        uint32_t reg = 4u;
        for (uint32_t arg : args)
        {
            SET_GPR_U32((&ctx), reg, arg); // the macro reads its register index twice: no ++ inside
            ++reg;
        }
        SET_GPR_U32((&ctx), 29, sp);
        SET_GPR_U32((&ctx), 31, kResume);
        ctx.pc = function;
        // The calls made here end in well under 100,000 steps (the image to raster copy, the longest, in about 66,000).
        for (uint32_t steps = 0u; ctx.pc != kResume && steps < 1000000u && runtime->hasFunction(ctx.pc); ++steps)
            runtime->lookupFunction(ctx.pc)(rdram, &ctx, runtime);
        return ctx.pc == kResume ? GPR_U32((&ctx), 2) : 0u;
    }

    bool stampWanted()
    {
        if (rd32(kMenu) != kMenuClass || (rd32(kMenu + 0x38u) & 1u) == 0u || rd32(kMenuState) != 2u || rd32(kMenuMode) == 1u)
            return false;
        static uint32_t frames = 0u; // the slot file is read when the cursor comes to No. 50, then twice a second
        static bool owns = false;
        if (rd32(kRowAt) + rd32(kRowTop) != kSlot || g_folder.empty())
            return frames = 0u, false;
        if (frames++ % 30u == 0u)
            owns = ps2x::toasave::autosave::autosaveOwns(g_folder);
        return owns;
    }

    bool stampRasterLives()
    {
        return inRam(g_stamp, 0x40u) && rd32(g_stamp) == g_stamp && rd32(g_stamp + 0xCu) == kStampW && rd32(g_stamp + 0x10u) == kStampH &&
               rd32(g_stamp + 0x14u) == 32u;
    }

    // As the game makes its own pictures (sub_00332810): an RGBA image, filled here, handed to a new texture raster
    // (RwRasterSetFromImage converts it to the GS layout), then the image is dropped.
    bool makeStamp(uint8_t *rdram, const R5900Context &at, PS2Runtime *runtime, uint32_t sp)
    {
        const uint32_t image = guestCall(rdram, at, runtime, kImageCreate, {kStampW, kStampH, 32u}, sp);
        if (image == 0u || !inRam(image, 0x20u))
            return false;
        const auto dropImage = [&] { guestCall(rdram, at, runtime, kImageDestroy, {image}, sp); };
        if (rd32(image + 4u) != kStampW || rd32(image + 8u) != kStampH || rd32(image + 0xCu) != 32u ||
            guestCall(rdram, at, runtime, kImageAllocate, {image}, sp) != image)
        {
            dropImage();
            return false;
        }
        const uint32_t pixels = rd32(image + 0x14u), stride = rd32(image + 0x10u);
        if (stride != kStampW * 4u || !inRam(pixels, kStampW * 4u * kStampH))
        {
            dropImage();
            return false;
        }
        uint32_t i = 0u;
        for (size_t r = 0u; r + 1u < sizeof kStampRuns; r += 2u)
            for (uint32_t n = 0u; n < kStampRuns[r + 1u] && i < kStampW * kStampH; ++n, ++i)
            {
                uint8_t *px = g_rdram + ((pixels + (i / kStampW) * stride + (i % kStampW) * 4u) & kRamMask);
                px[0] = kStampInk[0];
                px[1] = kStampInk[1];
                px[2] = kStampInk[2];
                px[3] = kStampRuns[r]; // 255 = opaque: the driver turns it into the GS's alpha
            }
        const uint32_t raster = guestCall(rdram, at, runtime, kRasterCreate, {kStampW, kStampH, 32u, 0x0504u}, sp);
        if (raster != 0u && inRam(raster, 0x40u))
        {
            g_stamp = raster; // checked as a whole below, then kept or freed
            if (guestCall(rdram, at, runtime, kRasterFromImage, {raster, image}, sp) != raster || !stampRasterLives())
            {
                guestCall(rdram, at, runtime, kRasterDestroy, {raster}, sp);
                g_stamp = 0u;
            }
        }
        dropImage();
        std::fprintf(stderr, "[autosave-card] stamp raster 0x%08X (%ux%u)\n", g_stamp, rd32(g_stamp + 0xCu), rd32(g_stamp + 0x10u));
        return g_stamp != 0u;
    }

    void drawStamp(uint8_t *rdram, const R5900Context &at, PS2Runtime *runtime)
    {
        // The first member's portrait: its depth and 1/w are the ones the stamp is drawn with.
        float x0, y0, x1, y1;
        uint32_t model = 0u;
        for (uint32_t m = 0u; m < 6u; ++m)
        {
            const uint32_t widget = kMember + m * kMemberSize, count = rd32(widget + 4u), sprites = rd32(widget + 8u);
            if (count > 64u || !inRam(sprites, count * 400u))
                return;
            // Only the portrait (sprite 6) is drawn on the Load list: the status sprites before it are unlinked and keep
            // their template corners (0,0 and a zero 1/w, which would leave every texel at the raster's corner).
            if (count <= 6u)
                continue;
            const uint32_t sprite = sprites + 6u * 400u, pri = rd32(sprite + 0x2Cu), base = sprite + 0x40u;
            if (pri >= 128u || rd32(sprite + 0x34u) != kMenu2D + pri * 0x420u || !std::isfinite(rdf(base + 0x18u)) || rdf(base + 0x18u) <= 0.0f)
                continue;
            model = base;
            break;
        }
        if (model == 0u)
            return;
        // The party panel (six member cards) has a fixed place on the Load list, in the game's 512x448 2D space.
        x0 = 112.0f, y0 = 134.0f, x1 = 505.0f, y1 = 393.0f;
        // Corners in screen space (the raster is 512x448 for a 4:3 picture), rotated along the panel's diagonal.
        const float sx = 1.25f, sy = 480.0f / 448.0f;
        const float w = (x1 - x0) * sx, h = (y1 - y0) * sy, cx = (x0 + x1) * 0.5f * sx, cy = (y0 + y1) * 0.5f * sy;
        const float angle = std::atan2(h, w), length = 0.86f * std::sqrt(w * w + h * h), height = length * kStampH / kStampW;
        const float ax = std::cos(angle) * length * 0.5f, ay = -std::sin(angle) * length * 0.5f;
        const float bx = std::sin(angle) * height * 0.5f, by = std::cos(angle) * height * 0.5f;
        const uint32_t sp = (GPR_U32((&at), 29) & ~0xFu) - 0x400u, verts = sp + 0x100u;
        const float alpha = std::min(255.0f, std::max(0.0f, rdf(model + 0x2Cu) * 0.8f)); // follows the panel's own fade
        uint32_t k = 0u;
        for (int sa : {-1, 1})
            for (int sb : {-1, 1})
            {
                const uint32_t vertex = verts + (k++) * 0x40u;
                std::memcpy(g_rdram + (vertex & kRamMask), g_rdram + (model & kRamMask), 0x40u); // z, rhw as the panel's
                wrf(vertex, (cx + sa * ax + sb * bx) / sx);
                wrf(vertex + 4u, (cy + sa * ay + sb * by) / sy);
                wrf(vertex + 0x10u, sa < 0 ? 0.0f : 1.0f);
                wrf(vertex + 0x14u, sb < 0 ? 0.0f : 1.0f);
                wrf(vertex + 0x20u, 128.0f), wrf(vertex + 0x24u, 128.0f), wrf(vertex + 0x28u, 128.0f), wrf(vertex + 0x2Cu, alpha);
            }
        // The texture raster render state (RwRenderStateSet keeps it at gp - 0x5AC0, USA) is put back after the draw.
        const uint32_t bound = rd32(GPR_U32((&at), 28) - TOA_A(0x5AC0u));
        if (guestCall(rdram, at, runtime, rd32(kRenderStateSet), {1u, g_stamp}, sp) != 0u) // else: no stamp this pass
            guestCall(rdram, at, runtime, rd32(kIm2DPrimitive), {4u, verts, 4u}, sp);
        guestCall(rdram, at, runtime, rd32(kRenderStateSet), {1u, bound}, sp);
        g_stampDrawTick = g_stampTicks;
    }

    void stampAt(uint8_t *rdram, const R5900Context &at, PS2Runtime *runtime)
    {
        // Only the raster made under the state now running (a load can come back before the next stampTick).
        if (!g_stampWanted || g_stampLoads != ps2x::savestate::loadCount() || !stampRasterLives())
            return;
        drawStamp(rdram, at, runtime);
    }

    // The raster is made and freed only here, at the card manager's per-frame step on the game's main thread (between
    // frames, outside any RenderWare call or draw pass), in every scene. The draw pass only draws it.
    void stampTick(uint8_t *rdram, const R5900Context &at, PS2Runtime *runtime)
    {
        // A loaded state brings back a guest heap the raster was not made in (or one where it was, then freed): the
        // pointer is dropped, never used or destroyed there. A state saved while the stamp is shown keeps its own copy.
        static uint32_t loads = ps2x::savestate::loadCount();
        if (const uint32_t now = ps2x::savestate::loadCount(); now != loads) [[unlikely]]
        {
            loads = now;
            g_stamp = 0u;
        }
        ++g_stampTicks;
        const auto now = std::chrono::steady_clock::now();
        // A state save waits until the raster is gone (stampSaveBlocked), so no state ever holds it. The stamp stays away
        // for 2 s after the save last asked: the runtime's own waits (a DMA end, an IOP call) may come first for a while.
        const bool saving = now - g_stampSaveAsked < std::chrono::seconds(2);
        g_stampWanted = !g_stampOff && !saving && stampWanted();
        static const bool cycle = std::getenv("TOA_AUTOSAVE_TEST_STAMP_CYCLE") != nullptr; // tests: make it every 2 s in any scene
        static uint32_t frames = 0u;
        if (cycle && !g_stampOff && !saving && frames++ % 120u == 0u)
            g_stampWanted = true;
        if (g_stampWanted)
            g_stampSeen = now;
        const uint32_t sp = (GPR_U32((&at), 29) & ~0xFu) - 0x400u;
        if (g_stampWanted && g_stamp == 0u) [[unlikely]]
        {
            if (!makeStamp(rdram, at, runtime, sp))
            {
                g_stampOff = true;
                g_stampWanted = false;
                std::fprintf(stderr, "[autosave-card] the AUTO stamp's picture could not be made: no stamp this run\n");
                return;
            }
            g_stampLoads = loads;
            g_stampDrawTick = g_stampTicks;
        }
        // Once the stamp is no longer wanted (for a second, or at once for a state save) the raster goes back to the
        // game's heap; the next frame that wants it makes it again. Three frames without a draw first: no GS packet
        // still being sent reads it.
        else if (g_stamp != 0u && !g_stampWanted && g_stampTicks - g_stampDrawTick >= 3u &&
                 (saving || now - g_stampSeen > std::chrono::seconds(1))) [[unlikely]]
        {
            if (stampRasterLives() && guestCall(rdram, at, runtime, kRasterDestroy, {g_stamp}, sp) == 0u)
            {
                g_stampOff = true;
                std::fprintf(stderr, "[autosave-card] the AUTO stamp's raster could not be freed: no stamp this run\n");
            }
            g_stamp = 0u;
            std::fprintf(stderr, "[autosave-card] the AUTO stamp is no longer drawn: its raster is freed (scene %08X)\n", rd32(kMenu));
        }
    }

    // A state save waits while the stamp's raster lives: stampTick frees it (it is made again after the save).
    const char *stampSaveBlocked()
    {
        if (g_stamp == 0u)
            return nullptr;
        g_stampSaveAsked = std::chrono::steady_clock::now();
        return "the AUTO stamp is being taken down";
    }

    // The 2D list (0x6179A0) is drawn group by group from priority 127 down to 0 (sub_0033F630 -> sub_00363EF0, group
    // = list + priority * 0x420). The stamp goes right above the member cards: after their group, or, when that group
    // has nothing to draw this frame, before the first group below it.
    void groupHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static bool drawn = false;
        const uint32_t group = GPR_U32(ctx, 4);
        const R5900Context at = *ctx;
        const bool menu = !g_stampOff && at.pc == kGroupEntry && rd32(kMenu) == kMenuClass;
        const uint32_t card = menu ? rd32(kMember + 8u) : 0u;
        const bool cardOk = menu && rd32(kMember + 4u) != 0u && inRam(card, 400u) && rd32(card + 0x2Cu) < 128u;
        const uint32_t priority = cardOk ? rd32(card + 0x2Cu) : 0u, key = rd32(group);
        if (!cardOk || key > priority)
        {
            drawn = false;
            g_group(rdram, ctx, runtime);
            return;
        }
        // Once per pass, before the first group drawn below the panel's (the group handler may return before its last
        // sprite, so nothing is drawn after it).
        if (key < priority && !drawn && g_stampWanted)
            stampAt(rdram, at, runtime);
        drawn = true;
        g_group(rdram, ctx, runtime);
    }

    void textHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t text = GPR_U32(ctx, 5);
        if (ctx->pc == kTextEntry && GPR_U32(ctx, 31) == kRowTextRa && textIs(text, "50") && !g_folder.empty() &&
            ps2x::toasave::autosave::autosaveOwns(g_folder)) [[unlikely]]
            std::memcpy(g_rdram + (text & kRamMask), kRowMark, sizeof kRowMark); // the row's own 32-byte buffer
        g_text(rdram, ctx, runtime);
    }

    void digitsHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t object = GPR_U32(ctx, 4);
        if (ctx->pc != kDigitsEntry || GPR_U32(ctx, 31) != kRowDigitsRa || !textIs(GPR_U32(ctx, 5), kRowMark)) [[likely]]
            return g_digits(rdram, ctx, runtime);
        // The glyphs are a list in text order: the call ends after "50", the rest is put back afterwards.
        const uint32_t first = rd32(object + kTextFirstGlyph);
        const uint32_t second = inRam(first, kGlyphChar + 1u) ? rd32(first + kGlyphNext) : 0u;
        if (!inRam(second, kGlyphChar + 1u) || !glyphIs(first, '5') || !glyphIs(second, '0'))
            return g_digits(rdram, ctx, runtime);
        struct PutBack
        {
            uint32_t at, value;
            ~PutBack() { wr32(at, value); }
        } putBack{second + kGlyphNext, rd32(second + kGlyphNext)};
        wr32(second + kGlyphNext, 0u);
        g_digits(rdram, ctx, runtime);
    }

#if defined(TOA_REGION_JP) && TOA_REGION_JP
    // The row's call right after its glyphs got their size (that function hands over to the scheduler half way, so nothing
    // can be added at its end). Only "50 Auto" has glyphs after the number 50: any other row ends there.
    void placeHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t object = GPR_U32(ctx, 5);
        if (ctx->pc == kPlaceEntry && GPR_U32(ctx, 31) == kRowPlaceRa && inRam(object, kTextFirstGlyph + 4u)) [[unlikely]]
        {
            const uint32_t first = rd32(object + kTextFirstGlyph);
            const uint32_t second = inRam(first, kGlyphChar + 2u) ? rd32(first + kGlyphNext) : 0u;
            if (inRam(second, kGlyphChar + 2u) && glyphIs(first, '5') && glyphIs(second, '0'))
            {
                uint32_t glyph = rd32(second + kGlyphNext);
                for (size_t n = 0; n < sizeof kRowMark && inRam(glyph, kGlyphChar + 2u); ++n, glyph = rd32(glyph + kGlyphNext))
                {
                    wr32(glyph + kGlyphHeight, std::bit_cast<uint32_t>(kRowWordHeight));
                    wr32(glyph + kGlyphY, std::bit_cast<uint32_t>(rdf(glyph + kGlyphY) - (kRowHeight - kRowWordHeight) / 2.0f));
                }
            }
        }
        g_place(rdram, ctx, runtime);
    }
#endif
}

void install(PS2Runtime &runtime, const std::filesystem::path &memcards)
{
    g_rdram = runtime.memory().getRDRAM();
    if (ps2x::toasave::enabled())
        g_folder = ps2x::toasave::folderFor(memcards);
    if (!g_folder.empty())
        if (const Note note = readNote(); note.pending)
        {
            std::fprintf(stderr, "[autosave-card] the last run ended during an autosave: slot %u keeps its last complete save\n", kSlot);
            settleNote(note);
        }
    struct Bind
    {
        uint32_t address;
        Handler function;
        Handler *before;
    };
    const Bind binds[] = {{kTickEntry, &managerTickHandler, &g_tick}, {kOpenEntry, &openHandler, &g_open},
                          {kCloseEntry, &closeHandler, &g_close}, {kRescanEntry, &rescanHandler, &g_rescan},
                          {kListUpdateEntry, &listUpdateHandler, &g_list}, {kBuildEntry, &buildHandler, &g_build},
                          {kLockEntry, &lockHandler, &g_lock}};
    bool bound = !runtime.hasFunction(kResume);
    for (const Bind &b : binds)
        bound = bound && runtime.hasFunction(b.address) && (*b.before = runtime.lookupFunction(b.address)) != nullptr;
    bound = bound && runtime.replaceFunction(kResume, &resumeHandler);
    for (const Bind &b : binds)
        bound = bound && runtime.replaceFunction(b.address, b.function);
    if (!bound) // without them a list opened during the write could cut it off: no autosave
    {
        std::fprintf(stderr, "[autosave-card] the card manager's hooks are not bound: no autosaves\n");
        return;
    }
    if (g_folder.empty())
    {
        // One card file for all saves: no per-slot file to compare, and a process that ends during the write could leave
        // the card's own tables half written.
        std::fprintf(stderr, "[autosave-card] SaveFormat=card keeps all saves in one memory card file: no autosaves, because closing the game "
                             "during one could damage the saves in it\n");
        return;
    }
    if (!toa::save_commit::active())
    {
        std::fprintf(stderr, "[autosave-card] saves are not written in one step: no autosaves, because closing the game during one "
                             "could damage the saves\n");
        return;
    }
    if ((g_text = runtime.lookupFunction(kTextEntry)) != nullptr && (g_digits = runtime.lookupFunction(kDigitsEntry)) != nullptr &&
        runtime.replaceFunction(kTextEntry, &textHandler) && runtime.replaceFunction(kDigitsEntry, &digitsHandler))
        std::fprintf(stderr, "[autosave-card] the Save and Load lists show No. 50 as \"50 Auto\" while it holds the autosave\n");
#if defined(TOA_REGION_JP) && TOA_REGION_JP
    if ((g_place = runtime.lookupFunction(kPlaceEntry)) != nullptr)
        runtime.replaceFunction(kPlaceEntry, &placeHandler);
#endif
    if ((g_group = runtime.lookupFunction(kGroupEntry)) != nullptr && runtime.replaceFunction(kGroupEntry, &groupHandler))
        std::fprintf(stderr, "[autosave-card] the Load list marks No. 50 with an AUTO stamp while it holds the autosave\n");
    toa::save_commit::setBackground(&handOver);
    ps2x::savestate::setSaveBlocker(&stateBlocked);
    // The copies' memory is taken and touched here, once: the first copy in play would otherwise stall the game thread.
    for (Copy *copy : {&g_before, &g_use, &g_live})
    {
        copy->game.assign(kGameSize, 0u);
        copy->block.assign(kBlockSize, 0u);
    }
    g_available = true;
    toa::autosave::setWriter({&requestForAutosave, &writing});
}

toa::autosave::Result requestForAutosave()
{
    const toa::autosave::Result result = requestSession();
    if (result == toa::autosave::Result::Started)
        g_eventSave = false;
    return result;
}

namespace
{
toa::autosave::Result requestSession()
{
    using R = toa::autosave::Result;
    if (g_rdram == nullptr || !g_available || g_cardFailed || rd32(kCurMap) == 0u || !toa::autosave::enabled())
        return R::Off; // map 0: see autosave.cpp realMap
    // Open already: a save / load screen is up.
    if (sessionRuns() || rd32(kManager + kCardPresent) != 0u || rd32(kMenuOpen) != 0u || rd32(kGamePtr) == 0u)
        return R::Busy;
    if (g_check.load(std::memory_order_acquire) == Check::Runs || card::cardSaveBusy())
        return R::Busy;
    g_worstUs = 0;
    Timed timed;
    checkSlotOnWorker(); // the answer is read when the scan has ended: a save of the player's there stops the session
    wr8(kManager + kMark, kOpen);
    return R::Started;
}
}

bool available() { return g_available; }

bool writing()
{
    return g_rdram != nullptr && phase() == kWrite;
}

bool slotHoldsOtherSave(const std::filesystem::path &memcards)
{
    g_folder = ps2x::toasave::folderFor(memcards); // as install() sets it
    if (!slotFileThere())
        return false;
    if (fileIsOurs(readNote()))
        return false;
    std::fprintf(stderr, "[autosave-card] slot %u holds a save that is not the autosave: no autosaves while it is there, it is never written over\n", kSlot);
    return true;
}

bool hasAutosave()
{
    // Only the file counts: the title can be there before the card scan has filled the slot table.
    // Not without the hooks: nothing would run the load (Continue would wait for ever).
    if (g_rdram == nullptr || !g_available || g_folder.empty() || !slotFileThere())
        return false;
    return ownsSlot();
}

bool startLoad()
{
    if (g_rdram == nullptr || sessionRuns() || rd32(kManager + kCardPresent) != 0u)
        return false;
    g_load = Load::Running;
    g_loadWaits = true;
    g_loadSince = std::chrono::steady_clock::now();
    wr8(kManager + kMark, kOpen | kMarkForLoad);
    return true;
}

Load loadState()
{
    // Running until the manager is closed again: the title leaves to the field with the card screen's memory freed.
    if (sessionRuns())
        return Load::Running;
    g_loadWaits = false; // the caller takes this end
    return g_load;
}

bool cancelLoad()
{
    if (g_rdram == nullptr)
        return false;
    if (phase() == kLoad && pastCap(g_loadSince)) // a load that never ends: the session ends without it
    {
        std::fprintf(stderr, "[autosave-card] Continue's load still runs %lld s later: the session ends without it\n",
                     static_cast<long long>(std::chrono::duration_cast<std::chrono::seconds>(hangCap()).count()));
        g_drain = true; // the manager's next step closes it, once no card RPC of the load is in flight
        g_load = Load::Failed;
        g_loadWaits = false;
        return true;
    }
    if (phase() != kOpen)
        return false;
    wr8(kManager + kMark, 0u);
    g_load = Load::Failed;
    g_loadWaits = false;
    return true;
}
}
