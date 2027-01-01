#include "battle_retry.h"

#include "guest_run.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_save_state.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <vector>

extern const uint32_t g_ps2RecompiledFunctionTableBase_btl;
extern const uint32_t g_ps2RecompiledFunctionTableEnd_btl;
extern PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable_btl[];

// How it hangs together (SLUS-21386 addresses).
//
// Whoever wants a fight fills the request at *0x5D780C (flags, stage, formation, +0x4B bit 0: the script goes on after a
// defeat) and sets mode 8. The mode's start in the main loop (0x118A00) builds the fight from that request and the game
// block; the map stays in memory. 0x2C77E0, called once in that start, is where everything is copied here.
//
// Lost: the request's result (+0x28) is 1 and 0x64D340 runs every frame; from its 60th on it waits for the confirm button,
// then fades out. With +0x4B bit 0 off the main loop goes to the Game Over mode, which frees the map. So the card comes up
// in 0x64D340. A choice sets +0x4B bit 0, so that the main loop leaves by the way of a fight the script goes on after. The
// last thing on that way is 0x317840 (which skits are on offer): with a choice it sets the mode instead: 8 again, the Load
// page or the title. In mode 8's start the copy is written back.
//
// The copy is part of a save state made in a fight; older versions skip it. A state without one has the disc's Game Over.
// No state is made between a choice and its end: only this side knows the choice.
namespace toa::battle_retry
{
using namespace extras_menu::page;
namespace
{
    namespace gr = guest_run;

    constexpr uint32_t kStart = TOA_A(0x2C77E0u), kLost = TOA_A(0x64D340u), kLeft = TOA_A(0x317840u), kPlaySound = TOA_A(0x337FA0u);
    constexpr uint32_t kResume = kStart + 4u;
    constexpr uint32_t kGamePtr = TOA_A(0x5D7808u), kRequestPtr = TOA_A(0x5D780Cu), kBattlePtr = TOA_A(0x5D86E0u);
    constexpr uint32_t kVarPtr = TOA_A(0x5F4FC0u), kDisplay = TOA_A(0x5F4EB0u), kSystemPtr = TOA_A(0x5D802Cu);
    constexpr uint32_t kAllRecords = TOA_A(0x615660u); // the records of all games together, kept in the system save
    constexpr uint32_t kLostWait = 0x3Bu;
#ifdef TOA_REGION_JP
    constexpr uint32_t kLostClock = 0x2248u;
#else
    constexpr uint32_t kLostClock = 0x2250u;
#endif

    constexpr uint32_t kGameSize = 0x4E148u, kVarSize = 0x8000u, kRequestSize = 0x4Cu, kDisplaySize = 0x9Cu, kAllRecordsSize = 0x720u;
    constexpr uint32_t kMode = 0x3ACu, kModeBefore = 0x3AEu, kStory = 0x58u, kFlags = 0x3BCu, kNextMap = 0x3CCu;
    constexpr uint32_t kHandlers = 0x39Cu, kClocksEnd = 0x3BCu; // the mode's functions, the mode and the play time: not put back
    constexpr uint32_t kGameSaves = 0x2150u, kAllSaves = kAllRecords + 0xCu; // how often was saved: the autosave can write during the fight
    constexpr uint32_t kModeTitle = 1u, kModeBattle = 8u, kModeGameOver = 0xCu, kModeLoad = 0xDu;
    constexpr uint32_t kResult = 0x28u, kGoesOn = 0x4Bu;
    constexpr uint32_t kHeld = 0x38u, kPressed = 0x40u, kRepeat = 0x48u;
    constexpr uint32_t kGameOverVar = 0x88u, kGameOverFlag = 1000u;
    constexpr size_t kCopySize = kGameSize + kVarSize + kRequestSize + kDisplaySize + kAllRecordsSize;
    constexpr int kEntries = 3;

    PS2Runtime::RecompiledFunction g_start = nullptr, g_lost = nullptr, g_left = nullptr;

    // The game's thread (and the state's writer and reader, which run on it).
    std::vector<uint8_t> g_copy; // empty: no fight began in this run or state
    std::optional<std::vector<uint8_t>> g_loaded;
    uint32_t g_loads = 0u;
    bool g_open = false, g_released = false;
    uint32_t g_choice = 0u; // 1..kEntries from the button to the mode it leads to

    std::atomic<bool> g_canShow{false}, g_running{false}, g_retried{false};
    std::atomic<int> g_card{-1}; // the entry selected, -1: no card

    uint8_t rd8(uint32_t a) { return g_ram[a & kRamMask]; }
    void wr8(uint32_t a, uint32_t v) { g_ram[a & kRamMask] = static_cast<uint8_t>(v); }
    void wr16(uint32_t a, uint32_t v)
    {
        const auto half = static_cast<uint16_t>(v);
        std::memcpy(g_ram + (a & kRamMask & ~1u), &half, 2u);
    }

    struct Part
    {
        uint32_t address, size;
    };
    std::array<Part, 5> parts()
    {
        return {{{rd(kGamePtr), kGameSize}, {rd(kVarPtr), kVarSize}, {rd(kRequestPtr), kRequestSize}, {kDisplay, kDisplaySize},
                 {kAllRecords, kAllRecordsSize}}};
    }
    bool inMemory()
    {
        for (const Part &part : parts())
            if ((part.address & kRamMask) < 0x100000u || (part.address & kRamMask) > PS2_RAM_SIZE - part.size)
                return false;
        return true;
    }

    void close()
    {
        g_open = false;
        g_card.store(-1, std::memory_order_relaxed);
    }
    void sync()
    {
        const uint32_t loads = ps2x::savestate::loadCount();
        if (loads == g_loads)
            return;
        g_loads = loads;
        g_copy = g_loaded ? std::move(*g_loaded) : std::vector<uint8_t>{};
        g_loaded.reset();
        close();
        g_choice = 0u;
        g_running.store(false, std::memory_order_relaxed);
        g_retried.store(false, std::memory_order_relaxed);
    }

    void copy()
    {
        const auto t0 = std::chrono::steady_clock::now();
        g_copy.resize(kCopySize);
        uint8_t *to = g_copy.data();
        for (const Part &part : parts())
        {
            std::memcpy(to, g_ram + (part.address & kRamMask), part.size);
            to += part.size;
        }
        static int lines = 0;
        if (lines < 20)
        {
            ++lines;
            std::fprintf(stderr, "[battle-retry] a fight begins: copied in %.1f us\n",
                         std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count());
        }
    }
    void putBack()
    {
        const uint8_t *from = g_copy.data();
        const uint32_t gameSaves = rd(kGamePtr) + kGameSaves, saves = rd(gameSaves), allSaves = rd(kAllSaves);
        for (const Part &part : parts())
        {
            uint8_t *to = g_ram + (part.address & kRamMask);
            if (part.size == kGameSize)
            {
                std::memcpy(to, from, kHandlers);
                std::memcpy(to + kClocksEnd, from + kClocksEnd, kGameSize - kClocksEnd);
            }
            else
                std::memcpy(to, from, part.size);
            from += part.size;
        }
        wr(gameSaves, saves);
        wr(kAllSaves, allSaves);
    }

    // --- the wrappers -------------------------------------------------------------------------------------------------
    void startHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kStart)
        {
            sync();
            close();
            if (inMemory())
            {
                if (g_choice == 1u && g_copy.size() == kCopySize)
                {
                    putBack();
                    std::fprintf(stderr, "[battle-retry] the fight begins again\n");
                }
                else
                    copy();
            }
            g_choice = 0u;
            g_running.store(false, std::memory_order_relaxed);
        }
        g_start(rdram, ctx, runtime);
    }

    enum Kind : uint32_t { kRunSound = 1u };
    void build(Run &run)
    {
        const uint32_t f = run.frame, request = rd(f + gr::kArg), sound = rd(f + gr::kArg + 4u);
        run.steps.push_back([=] { return call(kPlaySound, {sound}); });
        run.steps.push_back([=] { return call(kLost, {request}); });
    }
    gr::Runner g_run{kResume, 0x59525452u /* "RTRY" */, 0x40u, &build, "battle-retry"};
    void resumeHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) { g_run.resumed(rdram, ctx, runtime); }

    // One frame of the card, before the game's own look at the button. The sound to play, 0: none.
    uint32_t cardFrame(uint32_t request)
    {
        const uint32_t clock = rd(kBattlePtr) + kLostClock, pad = rd(kPadPtr);
        if (static_cast<int32_t>(rd(clock)) < static_cast<int32_t>(kLostWait))
            return 0u;
        if (!g_open)
        {
            g_open = true;
            g_released = false;
            g_card.store(0, std::memory_order_relaxed);
            std::fprintf(stderr, "[battle-retry] the card is up\n");
        }
        wr(clock, kLostWait); // the game looks at the button from the next one on
        if (!g_released)
        {
            g_released = (rd(pad + kHeld) & (kAccept | kUp | kDown)) == 0u;
            return 0u;
        }
        int selected = g_card.load(std::memory_order_relaxed);
        if (rd(pad + kPressed) & kAccept)
        {
            wr8(request + kGoesOn, 1u);
            g_choice = static_cast<uint32_t>(selected + 1);
            wr(clock, kLostWait + 1u);
            close();
            if (selected == 0)
            {
                g_running.store(true, std::memory_order_relaxed);
                g_retried.store(true, std::memory_order_release);
            }
            static constexpr const char *kNames[kEntries] = {"Retry", "Load Game", "Title Screen"};
            std::fprintf(stderr, "[battle-retry] %s\n", kNames[selected]);
            return 1u;
        }
        const uint32_t repeat = rd(pad + kRepeat);
        const int step = (repeat & kDown ? 1 : 0) - (repeat & kUp ? 1 : 0);
        if (step == 0)
            return 0u;
        g_card.store((selected + step + kEntries) % kEntries, std::memory_order_relaxed);
        return 4u;
    }
    void lostHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (g_run.entered(ctx, kLost))
        {
            sync();
            const uint32_t request = GPR_U32(ctx, 4);
            if (g_canShow.load(std::memory_order_relaxed) && g_copy.size() == kCopySize && rd(request + kResult) == 1u && (rd8(request + kGoesOn) & 1u) == 0u)
            {
                if (const uint32_t sound = cardFrame(request); sound != 0u)
                {
                    g_run.start(rdram, ctx, runtime, kRunSound, {request, sound});
                    return;
                }
            }
            else if (g_open)
                close();
        }
        g_lost(rdram, ctx, runtime);
    }

    // The main loop has left the fight and set the mode it came from.
    void leftHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        sync();
        const uint32_t chosen = ctx->pc == kLeft ? g_choice : 0u;
        if (chosen == 0u)
        {
            g_left(rdram, ctx, runtime);
            return;
        }
        const uint32_t game = rd(kGamePtr);
        if (chosen == 1u && g_copy.size() == kCopySize)
        {
            uint16_t before = 0u;
            std::memcpy(&before, g_copy.data() + kModeBefore, 2u);
            wr16(game + kModeBefore, before);
            wr16(game + kMode, kModeBattle);
            g_running.store(true, std::memory_order_relaxed);
        }
        else // what the Game Over screen (0x2B1440) does for its Load Data and Quit Game
        {
            const uint32_t variable = rd(kVarPtr) + kGameOverVar * 8u;
            wr8(variable, 0u);
            wr8(variable + 1u, 2u);
            wr(variable + 4u, 1u);
            wr8(game + kStory + kGameOverFlag / 8u, rd8(game + kStory + kGameOverFlag / 8u) | 1u << kGameOverFlag % 8u);
            for (uint32_t i = 0u; i < 3u; ++i)
                wr(game + kNextMap + i * 4u, 0u);
            wr8(game + kFlags, rd8(game + kFlags) & ~0xFu);
            wr8(rd(kSystemPtr) + 0x10u, rd8(rd(kSystemPtr) + 0x10u) & ~1u);
            wr16(game + kModeBefore, kModeGameOver);
            wr16(game + kMode, chosen == 3u ? kModeTitle : kModeLoad);
        }
        if (chosen != 1u)
            g_choice = 0u;
        ctx->pc = GPR_U32(ctx, 31);
    }

    bool inFight()
    {
        return inMemory() && (rd(rd(kGamePtr) + kMode) & 0xFFFu) == kModeBattle;
    }
    void saveState(ps2x::state::Writer &out)
    {
        sync();
        if (g_copy.size() == kCopySize && inFight())
            out.raw(g_copy.data(), g_copy.size());
    }
    void loadState(ps2x::state::Reader &in)
    {
        g_loaded.reset();
        if (in.remaining() != kCopySize)
            return;
        g_loaded.emplace(kCopySize);
        in.raw(g_loaded->data(), kCopySize);
    }
}

void install(PS2Runtime &runtime)
{
    const char *value = std::getenv("PS2X_BATTLE_RETRY");
    if (value && std::strcmp(value, "0") == 0)
        return;
    const uint32_t base = g_ps2RecompiledFunctionTableBase_btl;
    PS2Runtime::RecompiledFunction *lost =
        kLost >= base && kLost < g_ps2RecompiledFunctionTableEnd_btl ? &g_ps2RecompiledFunctionTable_btl[(kLost - base) >> 2] : nullptr;
    g_start = runtime.lookupFunction(kStart);
    g_left = runtime.lookupFunction(kLeft);
    if (!lost || !*lost || !g_start || !g_left || runtime.hasFunction(kResume) || !runtime.replaceFunction(kResume, &resumeHandler) ||
        !runtime.replaceFunction(kStart, &startHandler) || !runtime.replaceFunction(kLeft, &leftHandler))
    {
        std::fprintf(stderr, "[battle-retry] off: the game code is not the expected one\n");
        return;
    }
    g_lost = *lost;
    *lost = &lostHandler;
    g_ram = runtime.memory().getRDRAM();
    ps2x::savestate::setSaveBlocker(&stateBlocked); // the autosave's, set later, asks it too
    ps2x::savestate::registerExtension("toa.battle-retry", &saveState, &loadState);
    std::fprintf(stderr, "[battle-retry] on\n");
}

Ui frame(bool canShow)
{
    g_canShow.store(canShow, std::memory_order_relaxed);
    const int selected = g_card.load(std::memory_order_relaxed);
    if (selected < 0 || g_lost == nullptr || !inFight()) // a loaded state can lie elsewhere
        return {};
    return {true, selected};
}

const char *stateBlocked() { return g_choice != 0u ? "a lost battle is being left" : nullptr; }
bool running() { return g_running.load(std::memory_order_relaxed); }
bool takeRetried() { return g_retried.exchange(false, std::memory_order_acquire); }
}
