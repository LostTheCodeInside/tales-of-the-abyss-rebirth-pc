#include "autosave.h"
#include "l2_switch.h"
#include "battle_subs.h"
#include "render/warp_show_link.h"

#include "runtime/ps2_save_state.h"
#include "ps2_runtime_macros.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>

// The game state read (SLUS-21386 addresses; TOA_A gives the other releases'):
//   0x5D7AE0  current map id (set once a map load returned; 8000 world map, 648 title, 649 scripted battles)
//   0x5D7AE4  pointer to the current field / world map object F. The game's own "may the player act" test,
//             sub_002165E0(F), is F+0x264 == 0 and (F+8 & 1) == 0: F+0x264 is a set of lock bits that event commands
//             set and clear (bit 1 by the event interpreter 0x269730 and the commands at 0x2B1CA0..0x2B3390, bit 2
//             cleared by 0x251CC0, bits 3 / 4 by 0x2152A0 / 0x215290); the leader's update (0x21BC30) idles the leader
//             while it fails.
//   0x5D7808  pointer to the game object G: mode word G+0x3AC (low 12 bits: 6 field, 9 world map, 8 battle), play
//             time in vblanks G+0x3B8
//   0x5D65BC  the game's frame counter (stands still while a map loads)
namespace toa::autosave
{
namespace
{
    constexpr uint32_t kRamMask = 0x01FFFFFFu;
    constexpr uint32_t kCurMap = TOA_A(0x5D7AE0u);
    constexpr uint32_t kFieldPtr = TOA_A(0x5D7AE4u);
    constexpr uint32_t kGamePtr = TOA_A(0x5D7808u);
    constexpr uint32_t kFrameCounter = TOA_A(0x5D65BCu);
    constexpr uint32_t kWorldMap = 8000u, kFieldMaps = 640u;
    constexpr uint32_t kTitleMap = 648u;
    constexpr uint32_t kSettleVblanks = 180u;         // play time of free control before it saves (3 s at any frame rate)
    constexpr uint32_t kMinGapVblanks = 120u * 60u;   // 2 minutes of play time between autosaves

    enum class Mode
    {
        Off,
        On,
        Log,
        Pending, // off; a live "on" from the panel waits for the next map change
    };

    // The mode in force (read by autosave_card on its own thread too). One atomic for the live switch as well, so a
    // panel "off" and the EE taking a pending "on" can never cross (compare-exchange): autosave never starts in the
    // middle of a map (sq-markers-070 Game tab).
    std::atomic<Mode> g_mode{Mode::Off};
    std::atomic<bool> g_iconShown{true}; // setIcon(); the presents ask on their own thread
    bool active(Mode m) { return m == Mode::On || m == Mode::Log; }

    struct State
    {
        uint32_t lastMap = 0xFFFFFFFFu; // last real map or the title
        bool armed = false;             // a map change waits for its settle
        uint32_t settle = 0u;           // play time of free control so far, in vblanks
        uint32_t lastPlay = 0u;         // play time at the last field
        uint32_t lastFrame = 0u;        // game frame counter at the last field
        bool haveFrame = false;
        uint32_t lastSaveVblank = 0u;   // play time of the last autosave (or of the last state load)
        bool haveSave = false;
        uint32_t loadSeen = 0u;         // ps2x::savestate::loadCount() last seen
        bool saidNoWriter = false;
    };
    State g;
    Writer g_writer;

    uint32_t load32(const uint8_t *rdram, uint32_t address)
    {
        uint32_t v = 0u;
        std::memcpy(&v, rdram + (address & kRamMask & ~3u), sizeof v);
        return v;
    }

    // 0 is no place of the game: what the id is while a loaded game comes up, and a test map that no way leads to.
    bool realMap(uint32_t id) { return (id != 0u && id < kFieldMaps) || id == kWorldMap; }

    void fire(uint32_t map, uint32_t playVblank, uint64_t field)
    {
        const Writer writer = g_writer;
        if (!writer.request)
        {
            if (!g.saidNoWriter)
                std::fprintf(stderr, "[autosave] map %u: no card writer registered: nothing saved\n", map);
            g.saidNoWriter = true;
            g.armed = false;
            return;
        }
        const Result result = writer.request();
        if (result == Result::Busy)
            return; // asked again on the next field (the settle stays met)
        g.armed = false;
        g.settle = 0u;
        if (result == Result::Started)
        {
            g.lastSaveVblank = playVblank;
            g.haveSave = true;
        }
        static const char *const kNames[] = {"started", "busy", "no card", "slot taken by a save of yours", "off"};
        std::fprintf(stderr, "[autosave] map %u (field %llu): %s\n", map, static_cast<unsigned long long>(field),
                     kNames[static_cast<int>(result)]);
    }

    void tick(uint64_t field, const uint8_t *rdram)
    {
        toa::l2_switch::fieldTick(rdram); // the runtime has one field hook: the L2 switch's battle-start latch rides here
        toa::battle_subs::fieldTick(rdram);
        const uint32_t game = load32(rdram, kGamePtr);
        const uint32_t play = game != 0u ? load32(rdram, game + 0x3B8u) : 0u;
        // blk60-1220: battle (mode 8) for the frame-rate wrapper's battle lock (no in-betweens in battle)
        toa::render::gameInBattle().store(game != 0u && (load32(rdram, game + 0x3ACu) & 0xFFFu) == 8u, std::memory_order_relaxed);
        // A state load moves play time and the map: start over (no autosave right after the player loaded one).
        const uint32_t loads = ps2x::savestate::loadCount();
        if (loads != g.loadSeen)
        {
            g.loadSeen = loads;
            g.lastMap = load32(rdram, kCurMap);
            g.armed = false;
            g.settle = 0u;
            g.haveFrame = false;
            g.lastSaveVblank = play;
            g.haveSave = true;
            return;
        }

        const uint32_t map = load32(rdram, kCurMap);
        Mode mode = g_mode.load(std::memory_order_acquire);
        if (!active(mode))
        {
            // Off: only follow the map. A live "on" takes effect at a change from one real map to another, and that
            // change arms the first save as any map change does.
            Mode pending = Mode::Pending;
            if (mode == Mode::Pending && realMap(map) && map != g.lastMap && realMap(g.lastMap) &&
                g_mode.compare_exchange_strong(pending, Mode::On, std::memory_order_acq_rel))
            {
                mode = Mode::On;
                std::fprintf(stderr, "[autosave] live: on from this map change (map %u -> %u)\n", g.lastMap, map);
            }
            else
            {
                if (map == kTitleMap || realMap(map))
                    g.lastMap = map;
                g.armed = false;
                g.settle = 0u;
                return;
            }
        }
        if (map == kTitleMap)
        {
            g.armed = false; // another game starts from here
            g.lastMap = map;
        }
        else if (realMap(map) && map != g.lastMap)
        {
            // From one real map to another. The ids in between (0xFFFFFF while the world map and a field map change over,
            // 649 for a scripted battle) are no maps: the next real one is compared with the one before them.
            const bool real = realMap(g.lastMap);
            if (mode == Mode::Log)
                std::fprintf(stderr, "[autosave] map %u -> %u%s\n", g.lastMap, map, real ? " (armed)" : "");
            g.armed = g.armed || real;
            g.lastMap = map;
            g.settle = 0u;
        }
        const uint32_t frame = load32(rdram, kFrameCounter);
        const bool frameRan = g.haveFrame && frame != g.lastFrame;
        g.lastFrame = frame;
        g.haveFrame = true;
        const uint32_t passed = std::min(play - g.lastPlay, 4u); // a load moves play time: at most a few vblanks count
        g.lastPlay = play;
        if (!g.armed)
            return;
        if (!realMap(map) || !playerHasControl(rdram))
        {
            g.settle = 0u;
            return;
        }
        if (frameRan)
            g.settle += passed;
        if (g.settle < kSettleVblanks)
            return;
        if (g.haveSave && play - g.lastSaveVblank < kMinGapVblanks)
            return; // too soon after the last one: it stays armed and saves once the gap is over and the player is free
        fire(map, play, field);
    }

}

// The game's own test (sub_002165E0 on the current field object) plus the mode: field or world map.
bool playerHasControl(const uint8_t *rdram)
{
    const uint32_t game = load32(rdram, kGamePtr), field = load32(rdram, kFieldPtr);
    if (game == 0u || field == 0u)
        return false;
    const uint32_t mode = load32(rdram, game + 0x3ACu) & 0xFFFu;
    if (mode != 6u && mode != 9u)
        return false;
    return load32(rdram, field + 0x264u) == 0u && (load32(rdram, field + 8u) & 1u) == 0u;
}

void eventSaved()
{
    g.armed = false;
    g.settle = 0u;
}

void askAgain()
{
    if (!active(g_mode.load(std::memory_order_acquire)))
        return;
    g.armed = true;
    g.settle = 0u;
    g.lastSaveVblank -= kMinGapVblanks; // the request took the gap; it was not used
}

void install(const std::string &setting)
{
    Mode mode = Mode::On;
    if (setting == "0" || setting == "off")
        mode = Mode::Off;
    else if (setting == "log")
        mode = Mode::Log;
    else if (!setting.empty() && setting != "1" && setting != "on")
        std::fprintf(stderr, "[autosave] Autosave=%s is not on or off: on\n", setting.c_str());
    g_mode.store(mode, std::memory_order_release);
    // Bound also when off: the panel can turn it on for the next map change (the tick only follows the map while off).
    ps2x::savestate::registerFieldHook(&tick);
    // the save icon while the card write runs (the runtime's icon also covers its own state writes, F5)
    ps2x::savestate::setIconSource([] { return g_iconShown.load(std::memory_order_relaxed) && writing(); });
    if (mode == Mode::Off)
    {
        std::fprintf(stderr, "[autosave] off\n");
        return;
    }
    std::fprintf(stderr, "[autosave] on: after a map change and %u s of free control (at most one per %u s of play), and at the start of an event\n",
                 kSettleVblanks / 60u, kMinGapVblanks / 60u);
}

bool enabled()
{
    return active(g_mode.load(std::memory_order_acquire));
}

void setLive(bool on)
{
    if (!on)
    {
        // off at once: nothing new starts (a card write already running finishes, as at a close of the game list)
        const Mode was = g_mode.exchange(Mode::Off, std::memory_order_acq_rel);
        std::fprintf(stderr, "[autosave] live: off%s\n", active(was) ? "" : was == Mode::Pending ? " (the waiting on is dropped)" : " (was off)");
        return;
    }
    Mode off = Mode::Off;
    if (!g_mode.compare_exchange_strong(off, Mode::Pending, std::memory_order_acq_rel))
    {
        std::fprintf(stderr, "[autosave] live: on (%s)\n", off == Mode::Pending ? "already waiting for the next map change" : "was on");
        return;
    }
    std::fprintf(stderr, "[autosave] live: on from the next map change\n");
}

bool livePending() { return g_mode.load(std::memory_order_acquire) == Mode::Pending; }

void setWriter(const Writer &writer)
{
    g_writer = writer;
}

void setIcon(bool shown)
{
    if (g_iconShown.exchange(shown, std::memory_order_relaxed) != shown)
        std::fprintf(stderr, "[autosave] save icon %s\n", shown ? "on" : "off");
}

bool writing()
{
    const Writer writer = g_writer;
    return writer.writing && writer.writing();
}

}
