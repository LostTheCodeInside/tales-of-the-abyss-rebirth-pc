#include "load_tips.h"

#include "load_tips_rules.h"

#include "achievements.h"
#include "autosave.h"
#include "autosave_card.h"
#include "l2_switch.h"
#include "side_quests.h"
#include "sq_map_marks.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "ps2x/iop/toasave.h"
#include "runtime/ps2_save_state.h"

#include <array>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <future>
#include <random>
#include <string_view>
#include <system_error>
#include <vector>

namespace toa::load_tips
{
namespace
{
    enum Id : int
    {
        kFofChanges, kRingColors, kLightDark, kCombos, kMagicGuard, kFreeRun, kOverLimit, kChambers, kCores,
        kSurprise, kRing, kAilments, kStandby, kCooking, kGrade,
        kSideQuests, kMapMarks, kLog, kSkipping, kFastForward, kAutosave, kQuickSwitch, kExtras, kChaos,
        kCount
    };
    static_assert(kCount == kTipCount);

    constexpr std::array<Tip, kCount> kTips{{
        {"FOF Changes", "Stand in a colored ring and use an arte of the same element. Some artes turn into a stronger one!"},
        {"Ring Colors", "Red is fire, blue is water, green is wind, yellow is earth, gold is light and purple is darkness."},
        {"Light and Darkness", "A light ring also works for fire and wind. A darkness ring also works for water and earth."},
        {"Combos", "Go from regular attacks into a base arte, then into an arcane arte."},
        {"Magic Guard", "A normal guard does not stop magic. Learn the AD Skill Magic Guard, then hold down while you guard."},
        {"Free Run", "With the AD Skill Free Run you can run anywhere on the battlefield."},
        {"Over Limit", "The gauge fills as you deal and take damage. Use it when it is full: it also opens the way to Mystic Artes."},
        {"FS Chambers", "Set a chamber on an arte and keep using that arte. Its effect grows with use."},
        {"Capacity Cores", "The core you wear decides which stats grow when you level up, and stats unlock AD Skills."},
        {"Surprise Encounters", "Do not let an enemy touch you from behind, or the battle starts in a bad formation."},
        {"Sorcerer's Ring", "Shoot an enemy with it and it freezes for a moment. Some just get angry!"},
        {"Ailments", "Poison and paralysis stay after battle. A Panacea Bottle or a night at the inn cures them."},
        {"Standby Members", "Party members on standby earn experience too, but not while they are KO'd."},
        {"Cooking", "Cook often. Everyone gets better with practice."},
        {"Grade", "Good fights earn Grade. Spend it in the Grade Shop when you start a New Game+."},
        {"Side Quests", "Open the panel (F1, or hold SELECT + START) to see which side quests are open and in which town."},
        {"World Map Marks", "A gold pin is an open side quest. The star shows where the story goes next."},
        {"Dialogue Log", "Missed a line? Press SELECT during a message or a skit."},
        {"Skipping", "Hold Triangle (Y on an Xbox gamepad) for two seconds to skip a cutscene or a movie."},
        {"Fast-Forward", "In the launcher you can put it on any key, a gamepad button or two buttons together."},
        {"Autosave", "The game saves by itself in new areas and when a story scene starts. Continue picks it up."},
        {"Quick Switch", "With the Moon Selector, L2 and a direction can change characters in battle. Turn it on in the settings."},
        {"Extras", "Replay skits, listen to the music and check your achievements in the camp menu's Library."},
        {"Chaos", "Unknown is too easy? After your first clear, or in a New Game+, try Chaos, one step above it."},
    }};

#ifndef TOA_REGION_JP
    constexpr uint32_t kGame = 0x5D7808u, kTitle = 0x5D7C64u, kSys = 0x5D802Cu, kField = 0x5D7AE4u;
    constexpr uint32_t kListState = 0x647614u, kTick = 0x5D65BCu;
    constexpr uint32_t kModeAt = 0x3ACu, kSceneAt = 0xF8u; // g_Sys + 0xF8: a camera draws a map in this frame

    const uint8_t *g_ram = nullptr; // null: not installed, or off
    std::filesystem::path g_file;
    Timing g_timing;
    int g_last = -1, g_tip = -1;
    std::future<void> g_writing;
    std::minstd_rand g_random;

    uint32_t word(uint32_t a)
    {
        uint32_t v = 0u;
        std::memcpy(&v, g_ram + (a & PS2_RAM_MASK & ~3u), 4u);
        return v;
    }

    bool off(const char *name) // a test switch
    {
        const char *value = std::getenv(name);
        const std::string_view v = value ? value : "";
        return v == "0" || v == "off";
    }

    bool usable(int id) // true for this run: a feature that is switched off has no tip
    {
        switch (id)
        {
        case kSideQuests: return side_quests::mode() != side_quests::Mode::Off && !off("PS2X_PORT_PANEL");
        case kMapMarks: return side_quests::mode() != side_quests::Mode::Off && sq_map_marks::available() && sq_map_marks::story();
        case kSkipping: return !off("TOA_CUTSCENE_SKIP");
        case kAutosave: return autosave::enabled() && autosave_card::available();
        case kQuickSwitch: return l2_switch::available();
        case kExtras: return !off("TOA_EXTRAS_MENU") && achievements::enabled();
        case kChaos: return !off("TOA_CHAOS");
        default: return true;
        }
    }

    // On a thread of its own: the write waits for the disk.
    void remember(int id)
    {
        g_last = id;
        if (g_file.empty() || (g_writing.valid() && g_writing.wait_for(std::chrono::seconds(0)) != std::future_status::ready))
            return;
        const std::string text = std::to_string(id + 1) + "\n";
        try
        {
            g_writing = std::async(std::launch::async, [path = g_file, bytes = std::vector<uint8_t>(text.begin(), text.end())] {
                std::error_code ec;
                std::filesystem::create_directories(path.parent_path(), ec);
                std::string why;
                (void)ps2x::toasave::writeAtomic(path, bytes, why); // not written: the next start may show the same tip
            });
        }
        catch (const std::system_error &)
        {
        }
    }

    Seen look()
    {
        Seen s;
        const uint32_t game = word(kGame), sys = word(kSys);
        s.mode = game != 0u ? word(game + kModeAt) & 0xFFFFu : 0u;
        s.list = word(kListState);
        s.field = word(kField);
        s.tick = word(kTick);
        s.loads = ps2x::savestate::loadCount();
        s.title = word(kTitle) != 0u;
        s.scene = sys != 0u && (word(sys + kSceneAt) & 0xFFu) != 0u;
        return s;
    }
#endif
}

const Tip &tip(int index) { return kTips.at(static_cast<size_t>(index)); }

void install([[maybe_unused]] PS2Runtime &runtime, [[maybe_unused]] const std::filesystem::path &dataDir)
{
#ifndef TOA_REGION_JP
    if (off("PS2X_LOAD_TIPS"))
    {
        std::fprintf(stderr, "[tips] off\n");
        return;
    }
    g_file = dataDir / "load-tip.txt";
    if (std::ifstream in(g_file, std::ios::binary); in)
    {
        std::array<char, 8> text{};
        in.read(text.data(), text.size());
        int n = 0;
        if (std::from_chars(text.data(), text.data() + in.gcount(), n).ec == std::errc{} && n >= 1 && n <= kTipCount)
            g_last = n - 1;
    }
    g_random.seed(static_cast<uint32_t>(std::chrono::system_clock::now().time_since_epoch().count() / 1000));
    g_ram = runtime.memory().getRDRAM();
#endif
}

Ui frame([[maybe_unused]] bool ready)
{
    Ui ui;
#ifndef TOA_REGION_JP
    if (g_ram == nullptr)
        return ui;
    using Clock = std::chrono::steady_clock;
    static uint32_t tick = 0u;
    static Clock::time_point moved = Clock::now();
    static double shownAt = 0.0; // seconds after the load began
    const Clock::time_point now = Clock::now();
    const Seen s = look();
    if (s.tick != tick)
    {
        tick = s.tick;
        moved = now;
    }
    const auto kind = g_timing.kind();
    const double begun = g_timing.begun(), seconds = std::chrono::duration<double>(now.time_since_epoch()).count();
    const float opacity = g_timing.step(s, seconds, ready);
    ui.loading = g_timing.kind() != Timing::Kind::None;
    ui.still = now - moved > std::chrono::milliseconds(50);
    if (!ui.loading || !g_timing.shown())
    {
        if (g_tip >= 0)
            std::fprintf(stderr, "[tips] %s: tip %d up from %.2f to %.2f s of the load (%.2f s)\n",
                         kind == Timing::Kind::List ? "Load Game" : "Continue", g_tip + 1, shownAt, seconds - begun, seconds - begun - shownAt);
        g_tip = -1;
        return ui;
    }
    if (g_tip < 0)
    {
        g_tip = pick(kTipCount, g_last, static_cast<uint32_t>(g_random()), &usable);
        if (g_tip < 0)
            return ui;
        shownAt = seconds - g_timing.begun();
        remember(g_tip);
    }
    ui.tip = g_tip;
    ui.opacity = opacity;
#endif
    return ui;
}
}
