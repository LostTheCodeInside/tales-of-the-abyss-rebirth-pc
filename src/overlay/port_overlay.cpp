#include "port_overlay.h"

#include "panel_binds.h"
#include "panel_live.h"
#include "panel_raster.h"
#include "ps2_save_icon.h"

#include "../../launcher/config.h"
#include "../autosave.h"
#include "../autosave_card.h"
#include "../battle_retry.h"
#include "../battle_subs.h"
#include "../cutscene_skip.h"
#include "../l2_switch.h"
#include "../load_tips.h"
#include "../title_menu.h"
#include "../achievements_card.h"
#include "../recomp_launcher.h"
#include "../area_map.h"
#include "../option_rows.h"
#include "../side_quests.h"
#include "../sq_map_marks.h"
#include "area_ring.h"
#include "../render/live_knobs.h"
#include "../render/native_present.h"
#include "../render/render_device.h"
#include "runtime/gs/gs_backend.h"
#include "runtime/gs/gs_live_backend.h"
#include "runtime/gs/gs_pcsx2_backend.h"
#include "runtime/gs/gs_threaded_backend.h"
#include "runtime/ps2_button_icons.h"
#include "runtime/ps2_hold.h"
#include "runtime/ps2_display_options.h"
#include "runtime/ps2_widescreen.h"
#include "runtime/ps2_input_options.h"
#include "ps2x/iop/audio_volume.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace toa::overlay
{
    namespace
    {
        using Clock = std::chrono::steady_clock;
        using ps2x::hold::PanelInput;
        using ps2x::hold::PanelResult;
        namespace hb = ps2x::hold;

        constexpr auto kRepeatDelay = std::chrono::milliseconds(400);
        constexpr auto kRepeatEvery = std::chrono::milliseconds(80);
        constexpr auto kNoticeIconEvery = std::chrono::milliseconds(10); // the notice's save icon: on every host frame (60 a second), as in the game
        constexpr auto kRepresentEvery = std::chrono::milliseconds(33); // while held: the last picture again, ~30 Hz
        constexpr auto kNoPresentGiveUp = std::chrono::milliseconds(1500);
        // the notice's OK counts only for a press that starts this long after the card's first non-empty picture (a submit
        // shows on a later present; the held game re-presents every kRepresentEvery), so a mashed or held button cannot
        // close a card nobody saw; a card with no picture this long after it opened closes and comes back (closeNotice)
        constexpr auto kNoticeSeen = std::chrono::milliseconds(150);
        // the autosave-on card closes by itself this long after its first picture (the slot-taken card waits for OK)
        constexpr auto kNoticeAutoClose = std::chrono::seconds(2);
        constexpr auto kNoticeUnseenGiveUp = std::chrono::seconds(10);
        constexpr uint64_t kWhiteId = (uint64_t(1) << 63) | 0x50414E01u; // far above the host's ids, not the FPS line's
        constexpr uint64_t kPanelId = (uint64_t(1) << 63) | 0x50414E02u;
        constexpr uint64_t kNoticeIconId = (uint64_t(1) << 63) | 0x50414E05u;
        constexpr uint64_t kSkipId = (uint64_t(1) << 63) | 0x50414E03u;   // the cutscene skip's pill
        constexpr uint64_t kQuestId = (uint64_t(1) << 63) | 0x50414E04u;  // the side-quest card (sq-markers-070)
        constexpr uint64_t kTipId = (uint64_t(1) << 63) | 0x50414E06u;    // the card while a save loads (load_tips.h)
        constexpr uint64_t kPlanId = (uint64_t(1) << 63) | 0x50414E07u;   // the small map's plan and signs (area_ring.h)
        constexpr uint64_t kSignsId = (uint64_t(1) << 63) | 0x50414E08u;
        constexpr uint32_t kCoverColor = 0xFF000000u; // the screen while a cutscene skip runs: black (alpha top byte)
        constexpr uint32_t kDimColor = 0x73000000u; // black at 45 % (alpha in the top byte)
        constexpr auto kBindWait = std::chrono::seconds(8);          // the Controls tab: an awaited press that does not come

        enum Row : int
        {
            RowFrameRate,
            RowFps,
            RowMode,
            RowSharp,
            RowWidescreen,
            RowAspect,
            RowField60,
            RowVsync,
            RowTexUpscale,
            RowFilter,
            RowHdText,
            RowFxaa,
            RowAniso,
            RowPack,
            RowScale,
            RowRenderer,
            RowCount
        };

        enum Tab
        {
            TabScreen = 0,
            TabGraphics,
            TabAudio,
            TabGame,
            TabQuests, // only with g.questTab
            TabControls
        };

        struct Choice
        {
            std::string label, value; // what the pill says, what toa.ini gets
        };

        struct Setting
        {
            Row id;
            const char *key, *label, *hint;
            bool toggle, forced;
            const char *section() const { return id == RowField60 ? "Game" : "Display"; }
        };

        struct State
        {
            Start start;
            bool native = false; // the native renderer presents the panel
            bool pcsx2 = false;  // PCSX2 GS presents it (pcsx2gs_set_panel; the library is checked at open)
            bool open = false;
            int selected = 0; // -1: the tab strip
            int tab = 0;      // a Tab (TabQuests with the Side quests tab only)
            // the Audio tab: in force (ps2x::audio_volume) and as at open; the Game tab: as shown and as at open
            int audio[panel_live::kAudioCount] = {100, 100, 100, 100}, audioLoaded[panel_live::kAudioCount] = {100, 100, 100, 100};
            int game[panel_live::kGameCount] = {}, gameLoaded[panel_live::kGameCount] = {}; // the chosen option of each row
            bool gameKnown = false; // the live switches' values were read (at the first open; the panel's own after)
            bool questTab = false; // the Side quests tab is there (side_quests installed)
            int questMode = 1, questLoaded = 1; // Off / Missable only / All, as shown and as at open
            bool storyOn = true, storyLoaded = true; // the Story row: the main quest's star on the world map
            int questView = 0; // the List row: Open / Waiting / Done, Open each time the panel opens
            int questScroll = 0; // the Side quests tab: the first list entry shown (selected questHead().. = the list's entries)
            // The Controls tab's first two rows: the mouse on the world map, live, saved on close (as at open: loaded).
            std::pair<bool, int> mouse{true, ps2_host_input::kMouseSpeedDefault}, mouseLoaded = mouse;
            // The Controls tab (controls-panel-1226): player 1's bindings, live and in toa.ini at each change.
            struct Binds
            {
                bool known = false;             // `now` is what the game runs with
                panel_binds::Bindings now;
                panel_binds::Settings settings; // the pad's other [Pad1] keys
                std::optional<panel_binds::Settings> file; // [Pad1] as last read or written (empty = it could not be read)
                int route = -1; // the gamepad that plays the bindings of one that is not there; toa.ini keeps the numbers
                std::vector<panel_binds::Bindings> undo;
                int cell = panel_binds::Pad, chip = 0, scroll = 0;
                std::string text; // the line under the list after a change ("" = the usual one)
                bool saved = false, confirmReset = false, noPad = false;
                bool sony = false;
                // the awaited press
                bool waiting = false, focused = false;
                size_t action = 0;
                std::vector<int> devices;                  // the pads listened to
                std::vector<std::string> keysBefore, padBefore; // down since before the waiting began
                std::string modifier;                           // Shift, Ctrl or Alt, down: taken when it is let go
                Clock::time_point until{};
                int seconds = 0;
            } binds;
            // The rows for the running renderer, their pending edits and the values at open.
            config::Sections ini;
            std::vector<Setting> screen, graphics;
            bool borderless = false; // actual host state, including unsaved F11 changes
            int modeRequest = -1;    // only a confirmed panel request changes value[RowMode]
            std::vector<Choice> choices[RowCount];
            int value[RowCount] = {};
            int loaded[RowCount] = {};
            bool fps = false;
            int texApplied = -1; // the texture mode the renderer runs (index into choices[RowTexUpscale])
            std::string status;
            bool saveFailed = false;
            // input
            uint32_t repeatBit = 0u;
            Clock::time_point repeatAt{};
            // drawing
            bool dirty = true;
            uint32_t drawnW = 0, drawnH = 0;
            Clock::time_point noticeDrawnAt{}; // the first non-empty picture of the notice or the panel ({} = none yet, or the last one empty)
            // play-hang-1221 (native): render::panelShownCount() at the card's first non-empty submit (~0: none yet);
            // the card counts as seen once a Shown present carried the panel after it, not at the submit itself.
            uint64_t noticeShownBase = ~uint64_t(0);
            bool noticeGaveUp = false; // play-hang-1221: an unseen card gave up this start: no more holds for it
            uint64_t version = 0;
            std::shared_ptr<const std::vector<uint8_t>> white;
            Clock::time_point openedAt{}, representAt{};
            bool sawArea = false;
            // The boot notice (a mode of the panel: same hold, same drawing path)
            bool notice = false;          // the open panel is the notice
            bool noticePending = false;   // still to show at this boot
            int noticeTries = 0;
            Clock::time_point noticeAt{}; // not before (first: a few seconds after start, so the game presents)
            Clock::time_point iconAt{};
            Clock::time_point iconClock{};
            PanelImage noticeCard; // drawn once per area; only the icon moves
            NoticeIcon noticeIcon{};
            NoticeFrame noticeFrame;
            NoticeGlyph noticeGlyph{};
            uint64_t noticeVersion = 0;
            uint32_t cardW = 0, cardH = 0;
            bool panelOff = false; // PS2X_PORT_PANEL=0: only the cutscene skip's pill
            // the cutscene skip's pill (cutscene-skip-1214), shown while the panel is closed
            struct Skip
            {
                bool on = false; // native: panelSet(true) by the pill
                cutscene_skip::Show show = cutscene_skip::Show::None;
                uint32_t step = ~0u; // progress in 1/100 as drawn
                uint32_t w = 0, h = 0;
                SkipGlyph glyph{}; // the button drawn in the ring
            } skip;
            // Shared slot for quest, achievement and victory cards, behind the panel and skip pill.
            struct Tip
            {
                bool on = false; // the overlay is the card's while a save loads
                int tip = -1;    // drawn in `plate`
                uint8_t opacity = 0;
                uint32_t w = 0, h = 0;
                PanelImage plate;
                uint64_t plateVersion = 0;
                NoticeIcon icon; // the stone that turns on it
                Clock::time_point turnedAt{};
            } tip;
            struct SmallMap
            {
                bool on = false, shown = false;
                uint32_t w = 0, h = 0;
                SignSheet sheet;
                uint64_t sheetVersion = 0;
            } small;
            struct Lost
            {
                bool on = false; // the overlay is the lost fight's card's
                int selected = -1;
                uint32_t w = 0, h = 0;
            } lost;
            struct Quest
            {
                bool on = false;     // native: panelSet(true) by the card
                uint32_t serial = 0; // the message drawn (0: none)
                uint32_t w = 0, h = 0;
                battle_subs::VictoryStrip strip;
                PanelImage plate; // full opacity, reused for the short fades
            } quest;
            achievements::Cards earned; // what was earned, waiting for its card
            Clock::time_point earnedAt{};
        };
        State g;
        void questHide();
        std::atomic<bool> g_noticeDropped{false}; // dropAutosaveNotice(): set on the game thread, read by the tick

        const char *valueOr(const config::Sections &ini, const char *section, const char *key, const char *fallback)
        {
            const auto s = ini.find(section);
            if (s == ini.end())
                return fallback;
            const auto k = s->second.find(key);
            return k == s->second.end() ? fallback : k->second.c_str();
        }

        int indexOf(const std::vector<Choice> &choices, const std::string &value)
        {
            for (size_t i = 0; i < choices.size(); ++i)
                if (choices[i].value == value)
                    return static_cast<int>(i);
            return -1;
        }

        // The pill for value, added when the list does not have it (a hand-written 6, an environment-only renderer).
        int pick(std::vector<Choice> &choices, const std::string &value, const std::string &label)
        {
            int i = indexOf(choices, value);
            if (i < 0)
            {
                choices.push_back({label, value});
                i = static_cast<int>(choices.size()) - 1;
            }
            return i;
        }

        // Texture upscaling switches live between off, xBRZ and Hybrid. AI (esrgan) needs its start-time set-up (the
        // network's weights and disk cache, the item picture's guest ticks): a run that did not start with it, or one
        // that did, changes at the next start.
        bool texLive(int value)
        {
            const std::string &v = g.choices[RowTexUpscale][static_cast<size_t>(value)].value;
            return v != "esrgan" && g.start.texUpscale != "esrgan";
        }

        uint32_t rateOf(const std::string &value)
        {
            if (value == "auto")
                return g.start.autoFrameRate ? g.start.autoFrameRate : 60u;
            return value == "120" ? 120u : 60u;
        }

        void loadIni()
        {
            const config::Loaded loaded = config::load(g.start.ini);
            g.ini = loaded.values;
            if (!loaded.error.empty())
                std::fprintf(stderr, "[panel] toa.ini: %s\n", loaded.error.c_str());
            for (auto &c : g.choices)
                c.clear();

            g.screen.clear();
            g.graphics.clear();
            g.modeRequest = -1;
            const Start &start = g.start;
            const auto add = [&](std::vector<Setting> &page, Row id, const char *key, const char *label, const char *hint,
                                 std::vector<Choice> choices, const char *fallback, const std::string &forced = "")
            {
                const bool toggle = choices.empty();
                page.push_back({id, key, label, hint, toggle, !forced.empty()});
                if (toggle)
                    choices = {{"Off", "0"}, {"On", "1"}};
                g.choices[id] = std::move(choices);
                const std::string value = forced.empty() ? valueOr(g.ini, page.back().section(), key, fallback) : forced;
                if (id == RowScale && value.size() == 1 && value[0] >= '5' && value[0] <= '8')
                    g.value[id] = pick(g.choices[id], value, value + "×");
                else if (id == RowMode && value == "exclusive")
                    g.value[id] = 1;
                else
                    g.value[id] = std::max(0, indexOf(g.choices[id], value));
            };

            const std::string autoLabel = start.autoFrameRate > 60u ? "Auto " + std::to_string(start.autoFrameRate) : "Auto";
            add(g.screen, RowFrameRate, "FrameRate", "Frame rate", "In-between frames on a fast monitor",
                {{autoLabel, "auto"}, {"60", "60"}, {"120", "120"}}, "auto");
            if (start.envFrameRate)
            {
                g.screen.back().forced = true;
                const std::string rate = std::to_string(start.frameRate);
                g.value[RowFrameRate] = pick(g.choices[RowFrameRate], rate, rate);
            }
            add(g.screen, RowFps, "FpsCounter", "Frame rate counter", "", {}, "0");
            g.screen.back().forced = start.envFps;
            g.value[RowFps] = g.fps ? 1 : 0;
            add(g.screen, RowMode, "Mode", "Display mode", "F11 toggles full screen",
                {{"Windowed", "windowed"}, {"Borderless", "borderless"}},
                std::strcmp(valueOr(g.ini, "Display", "Fullscreen", "0"), "1") == 0 ? "borderless" : "windowed");
            if (!g.pcsx2)
            {
                add(g.screen, RowSharp, "NativePresentSharp", "Sharp scaling", "", {}, "1",
                    start.envSharp ? (start.sharp ? "1" : "0") : "");
                if (const int live = render::live::presentSharp.load(std::memory_order_relaxed); live >= 0 && !start.envSharp)
                    g.value[RowSharp] = live;
            }
            add(g.screen, RowWidescreen, "Widescreen", "Widescreen", "Wider view to the sides",
                {{"Off", "off"}, {"16:10", "16:10"}, {"16:9", "16:9"}, {"21:9", "21:9"}, {"3440x1440", "43:18"}, {"32:9", "32:9"}},
                "off", start.envWidescreen);
            add(g.screen, RowAspect, "Aspect", "Aspect ratio", "16:9 and Fill window stretch the picture",
                {{"4:3", "4:3"}, {"16:9", "16:9"}, {"Fill window", "stretch"}}, "4:3", start.envAspect);
            add(g.screen, RowField60, "Field60", "60 FPS in towns and dungeons", "", {}, "1",
                start.envField60 == "2" ? "1" : start.envField60);
            if (g.pcsx2)
            {
#if defined(_WIN32) || defined(__APPLE__)
                constexpr const char *defaultSync = "2";
#else
                constexpr const char *defaultSync = "0";
#endif
                add(g.screen, RowVsync, "Vsync", "Vertical sync", "", {{"Off", "0"}, {"On", "1"}, {"Fast", "2"}},
                    defaultSync, start.envVsync);
                add(g.graphics, RowFxaa, "FXAA", "Anti-aliasing (FXAA)", "Softens jagged edges", {}, "1", start.envFxaa);
            }
            else
            {
                std::vector<Choice> textures = {{"Off", "off"}, {"xBRZ", "xbrz2"}, {"Hybrid", "hybrid2"}};
#if !defined(__APPLE__)
                textures.push_back({"AI", "esrgan"});
#endif
                add(g.graphics, RowTexUpscale, "NativeTexUpscale", "Texture upscaling", "Applies on close. AI needs a restart.",
                    std::move(textures), "off", start.envTexUpscale ? start.texUpscale : "");
                g.graphics.back().forced = start.envTexUpscale;
                if (g.texApplied < 0)
                    g.texApplied = std::max(0, indexOf(g.choices[RowTexUpscale], start.texUpscale));
                add(g.graphics, RowFilter, "NativeTexFilter", "Close-up textures", "",
                    {{"Smooth", "off"}, {"Sharp", "cubic"}}, "off", start.envFilter);
                add(g.graphics, RowHdText, "NativeHdText", "Sharp text", "", {}, "0", start.envHdText);
            }
            add(g.graphics, RowAniso, g.pcsx2 ? "Anisotropy" : "NativeAnisotropy", "Anisotropic filtering",
                "Keeps distant surfaces sharp", {{"Off", "0"}, {"2×", "2"}, {"4×", "4"}, {"8×", "8"}, {"16×", "16"}},
                "0", g.pcsx2 ? start.envPcsxAniso : start.envNativeAniso);
            add(g.graphics, RowPack, "TexturePack", "Use the texture pack", "Install packs in the launcher", {}, "1",
                g.pcsx2 ? start.envPcsxPack : start.envNativePack);
            add(g.graphics, RowScale, "Scale", "Internal resolution", "",
                {{"Auto", "auto"}, {"1×", "1"}, {"2×", "2"}, {"3×", "3"}, {"4×", "4"}}, "auto", start.envScale);

#if !defined(__APPLE__)
            add(g.graphics, RowRenderer, "Renderer", "Renderer", "", {{"Native Vulkan", "native-vk"}, {"PCSX2 GS", "pcsx2"}}, "native-vk");
            g.graphics.back().forced = start.envRenderer;
            // The renderer this run uses, not toa.ini's key: the environment (PS2X_GS_RENDERER) or a fall-back can differ
            // from it. A new pick still goes to toa.ini for the next start.
            std::string active = g.start.renderer == "nativo" ? "builtin" : g.start.renderer;
            if (active == "pcsx2" && !GSPcsx2Backend::Active())
                active = "builtin"; // pcsx2gs.dll / libpcsx2gs.so did not load: the built-in GS runs
            const char *activeLabel = active == "builtin" ? "Software" : active == "native-dx12" ? "Native DX12" : active.c_str();
            g.value[RowRenderer] = pick(g.choices[RowRenderer], active, activeLabel);
            static bool told = false;
            if (!told)
            {
                std::fprintf(stderr, "[panel] renderer row: %s (this run: %s; toa.ini: %s)\n",
                             g.choices[RowRenderer][static_cast<size_t>(g.value[RowRenderer])].label.c_str(), active.c_str(),
                             valueOr(g.ini, "Display", "Renderer", "none"));
                told = true;
            }
#endif
            std::copy(std::begin(g.value), std::end(g.value), std::begin(g.loaded));
        }

        bool show(const PanelImage &image, uint32_t areaW, uint32_t areaH, uint64_t version = 0, const PanelImage &tile = {});

        PanelModel settingsModel(Tab tab);
        std::vector<std::string> tabNames();

        // The Side quests tab (the approved mockup): the Markers switch, the main quest's star on the world map (a switch of its
        // own, also with the markers off) and which quests to list, then the list, which scrolls
        // in the panel's fixed size ("[ ]" / "[x]", quest, town and part under it, status on the right), the spoiler line at
        // the bottom. Nothing to list: a plain line. bottom = where the rows end (the Settings tab's).
        int storyRows() { return sq_map_marks::available() ? 1 : 0; } // Story: not where the map marks are missing
        int questHead() { return 2 + storyRows(); }                    // Show, (Story), List
        side_quests::View questView() { return static_cast<side_quests::View>(g.questView); }
        bool questList() { return g.questMode != 0 && side_quests::inGame(); } // off or no game: no List row
        PanelModel questModel(float bottom)
        {
            using View = side_quests::View;
            PanelModel m;
            m.tabs = tabNames();
            m.tab = TabQuests;
            PanelRow mode; // the mockup's "Show:" line
            mode.look = PanelRow::Look::Show;
            mode.label = "Show:";
            mode.options = {"Off", "Missable only", "All"};
            mode.value = g.questMode;
            m.rows.push_back(mode);
            if (storyRows() != 0)
            {
                PanelRow story;
                story.look = PanelRow::Look::Show;
                story.label = "Story:";
                story.options = {"Off", "Star on the map"};
                story.value = g.storyOn ? 1 : 0;
                m.rows.push_back(story);
            }
            if (questList())
            {
                PanelRow view;
                view.look = PanelRow::Look::Show;
                view.label = "List:";
                view.options = {"Open", "Waiting", "Closed"}; // Closed = done or missed
                view.value = g.questView;
                m.rows.push_back(view);
            }
            if (g.questMode != 0) // off: there is no list to explain
                m.info = "Last chance first, then this town. No spoilers for quests you have not found.";
            m.status = g.status;
            const std::vector<side_quests::Entry> list = questList() ? side_quests::list(questView()) : std::vector<side_quests::Entry>{};
            const char *empty = g.questMode == 0               ? "Side-quest markers are off"
                                : !side_quests::inGame()       ? "Load a save to see side quests"
                                : !list.empty()                ? nullptr
                                : questView() == View::Open    ? "No side quest open right now"
                                : questView() == View::Waiting ? "No side quest waits for a later part"
                                                               : "No side quest done yet";
            if (empty != nullptr)
            {
                PanelRow row;
                row.look = PanelRow::Look::Chips; // a plain line in the mockup's type
                row.label = empty;
                m.rows.push_back(row);
                m.selected = std::clamp(g.selected, -1, static_cast<int>(m.rows.size()) - 2);
                return m;
            }
            const int total = static_cast<int>(list.size());
            const int fit = std::max(3, panelListRowsFit(m, bottom));
            const int shown = std::min(total, fit);
            const int sel = std::clamp(g.selected, -1, questHead() + total - 1);
            const int entry = sel - questHead();
            if (entry >= 0) // keep the selected entry in the window
                g.questScroll = std::clamp(g.questScroll, entry + 1 - shown, entry);
            else
                g.questScroll = 0; // on the rows above the list: from its top
            g.questScroll = std::clamp(g.questScroll, 0, total - shown);
            m.list.listFirst = questHead();
            m.list.offset = g.questScroll;
            m.list.total = total;
            for (int i = 0; i < shown; ++i)
            {
                const int at = g.questScroll + i;
                const side_quests::Entry &e = list[static_cast<size_t>(at)];
                PanelRow row;
                row.quest = true;
                row.stripe = (at & 1) != 0;
                using Is = side_quests::Entry::Status;
                row.done = e.status == Is::Done;
                row.label = e.name;
                row.hint = e.place;
                if (e.parts > 1 && e.status != Is::Done)
                {
                    const std::string of = " of " + std::to_string(e.parts);
                    row.hint += e.status == Is::Waiting || e.status == Is::Over ? " \xC2\xB7 " + std::to_string(e.done) + of + " parts done"
                                                                                : " \xC2\xB7 part " + std::to_string(e.done + 1) + of;
                }
                switch (e.status)
                {
                case Is::LastChance:
                    row.status = "Last chance: closes at the next story event";
                    row.statusColor = 0xf0aa5au;
                    break;
                case Is::Missable:
                    row.status = "Missable: closes later in the story";
                    row.statusColor = 0xdcc878u;
                    break;
                case Is::Here:
                case Is::Open:
                    row.status = e.status == Is::Here ? "Open, in this town" : "Open";
                    row.statusColor = 0xaac8aau;
                    break;
                case Is::Waiting:
                case Is::Done:
                case Is::Over:
                    row.status = e.status == Is::Waiting ? "Goes on later in the story" : e.status == Is::Done ? "Done" : "Over: a part was missed";
                    row.statusColor = 0x8c8c8cu;
                    break;
                }
                m.rows.push_back(std::move(row));
            }
            m.selected = entry < 0 ? sel : sel - g.questScroll;
            return m;
        }

        // The Side quests tab's rows, the list's entries among them.
        int questRows() { return questList() ? questHead() + static_cast<int>(side_quests::list(questView()).size()) : 1 + storyRows(); }

        std::vector<std::string> tabNames()
        {
            std::vector<std::string> t = {"Screen", "Graphics", "Audio", "Game"};
            if (g.questTab)
                t.push_back("Side quests");
            t.push_back("Controls");
            return t;
        }
        int tabCount() { return TabControls + (g.questTab ? 1 : 0); }
        int tabIndex(int tab) { return tab == TabControls ? tabCount() - 1 : tab; } // its place on the strip
        int tabAt(int index) { return index == tabCount() - 1 ? static_cast<int>(TabControls) : index; }

        namespace input = ps2_host_input;

        // Pads: PlayStation shapes or letters by the pad the bindings are for (the first one there).
        void bindsPads()
        {
            bool sony = false;
            const std::vector<input::ConnectedPad> pads = input::connectedPads();
            if (!pads.empty())
            {
                const input::ConnectedPad *pad = &pads.front();
                for (const input::ConnectedPad &p : pads)
                    if (std::any_of(g.binds.now.begin(), g.binds.now.end(),
                                    [&](const panel_binds::Binding &b) { return !b.pad.empty() && b.device == p.device; }))
                    {
                        pad = &p;
                        break;
                    }
                sony = panel_binds::sonyPad(pad->name);
            }
            if (sony != g.binds.sony)
            {
                g.binds.sony = sony;
                g.dirty = true;
            }
        }

        bool isPadButton(const std::string &key)
        { return std::find(config::padButtons().begin(), config::padButtons().end(), key) != config::padButtons().end(); }

        // The whole [Pad1] section as the launcher writes it: the buttons in their order, then the pad's other keys.
        std::vector<std::pair<std::string, std::string>> bindsSection()
        {
            std::vector<std::pair<std::string, std::string>> out;
            for (const std::string &key : config::padButtons())
                for (size_t i = 0; i < panel_binds::kActions.size(); ++i)
                    if (key == panel_binds::kActions[i].key)
                        out.emplace_back(key, panel_binds::format(g.binds.now[i]));
            for (const auto &[key, fallback] : config::padDefaults())
                if (std::none_of(out.begin(), out.end(), [&](const auto &have) { return have.first == key; }))
                {
                    const auto own = g.binds.settings.find(key);
                    out.emplace_back(key, own != g.binds.settings.end() ? own->second : fallback);
                }
            return out;
        }

        panel_binds::Bindings bindsDefault()
        {
            const auto &all = config::padDefaults();
            return panel_binds::load(panel_binds::Settings(all.begin(), all.end()));
        }

        // The parts of a binding the game knows: one bad part of a hand-written line does not take the good ones with it.
        std::string validParts(const std::string &value)
        {
            std::string out;
            for (size_t at = 0; at <= value.size();)
            {
                const size_t end = std::min(value.find(';', at), value.size());
                const std::string part = value.substr(at, end - at);
                at = end + 1u;
                if (!part.empty() && config::validBinding(part))
                    out += (out.empty() ? "" : ";") + part;
            }
            return out;
        }

        // [Pad1] of toa.ini, empty without the section; nullopt: the file could not be read.
        std::optional<panel_binds::Settings> readPad()
        {
            const config::Loaded loaded = config::load(g.start.ini);
            if (!loaded.error.empty())
                return std::nullopt;
            panel_binds::Settings file;
            if (const auto section = loaded.values.find("Pad1"); section != loaded.values.end())
                file = section->second;
            for (const std::string &line : loaded.rejected)
                if (const size_t eq = line.find('='); line.rfind("Pad1.", 0) == 0 && eq != std::string::npos)
                {
                    const std::string key = line.substr(5, eq - 5);
                    file[key] = isPadButton(key) ? validParts(line.substr(eq + 1)) : line.substr(eq + 1);
                }
            return file;
        }

        void takeOthers(const panel_binds::Settings &from)
        {
            g.binds.settings.clear();
            for (const auto &[key, value] : from)
                if (!isPadButton(key))
                    g.binds.settings[key] = value;
        }

        // What this run started with: main.cpp put the section into the environment.
        void knowBinds()
        {
            auto &b = g.binds;
            if (b.known)
                return;
            b.known = true;
            b.now = bindsDefault();
            const char *own = std::getenv("PS2X_PAD1");
            if (own && *own)
            {
                panel_binds::Settings started;
                for (const auto &[key, fallback] : config::padDefaults())
                {
                    std::string name = "PS2X_PAD1_" + key;
                    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
                    const char *value = std::getenv(name.c_str());
                    if (isPadButton(key))
                        started[key] = value ? validParts(value) : std::string();
                    else if (value || key == "LargeMotor" || key == "SmallMotor") // empty = no rumble, main.cpp passes no empty value on
                        started[key] = value ? value : "";
                }
                b.now = panel_binds::load(started);
                takeOthers(started);
            }
            if (b.file)
                takeOthers(*b.file);
        }

        // One of the gamepads the bindings name is there.
        bool boundPadThere()
        {
            const std::vector<input::ConnectedPad> pads = input::connectedPads();
            return std::any_of(pads.begin(), pads.end(), [&](const input::ConnectedPad &pad) {
                return std::any_of(g.binds.now.begin(), g.binds.now.end(),
                                   [&](const panel_binds::Binding &x) { return !x.pad.empty() && x.device == pad.device; });
            });
        }

        // The gamepad that had every button of player 1, if it is there; else -1. (One button on another player's pad does not count.)
        int onlyPad(const panel_binds::Bindings &bindings)
        {
            int device = -1;
            for (const panel_binds::Binding &x : bindings)
                if (!x.pad.empty())
                {
                    if (device >= 0 && x.device != device)
                        return -1;
                    device = x.device;
                }
            for (const input::ConnectedPad &pad : input::connectedPads())
                if (pad.device == device)
                    return device;
            return -1;
        }

        // The game gets the bindings as they are now.
        void playBinds()
        {
            auto section = bindsSection();
            if (g.binds.route >= 0)
                for (auto &[key, value] : section)
                    value = panel_binds::onPad(value, g.binds.route);
            input::setPlayerOneSettings(section);
        }

        // Every tick while a stand-in plays (cheap: nothing to do without one): it ends when a gamepad of the bindings is back.
        // Unplugged itself it stays the stand-in; no other gamepad takes over, that one may be another player's.
        void followPads()
        {
            auto &b = g.binds;
            if (b.route < 0 || !boundPadThere())
                return;
            b.route = -1;
            playBinds();
        }

        // toa.ini when it was changed from outside (the launcher, by hand) since it was last read or written: the game follows.
        void followFile()
        {
            auto &b = g.binds;
            if (g.start.envPad)
                return; // shown as they are, never changed
            const std::optional<panel_binds::Settings> file = readPad();
            if (!file || (b.file && *file == *b.file))
                return;
            const bool changed = b.file.has_value(); // not read before: only remembered
            b.file = file;
            takeOthers(*file);
            if (!changed)
                return;
            const panel_binds::Bindings now = file->empty() ? bindsDefault() : panel_binds::load(*file);
            if (now != b.now)
                b.undo.clear();
            b.now = now;
            playBinds();
            g.dirty = true;
            std::fprintf(stderr, "[panel] controls: taken from toa.ini again\n");
        }

        void loadBinds() // at open
        {
            auto &b = g.binds;
            b.waiting = b.confirmReset = b.noPad = b.saved = false;
            b.text.clear();
            b.cell = panel_binds::Pad;
            b.chip = b.scroll = 0;
            knowBinds();
            followFile();
        }

        // A change: the game has it at once, toa.ini too. `pad` = a gamepad player 1 has just used (-1: none):
        // it stands in while none that the bindings name is there. Never just any that is there.
        void applyBinds(const std::string &text, int pad = -1)
        {
            auto &b = g.binds;
            if (boundPadThere())
                b.route = -1;
            else if (pad >= 0)
                b.route = pad;
            playBinds();
            std::vector<config::Update> updates;
            for (const auto &[key, value] : bindsSection())
                if (isPadButton(key) || config::validSetting("Pad1", key, value)) // a line of the player's own that only the game takes stays
                    updates.push_back({"Pad1", key, value});
            std::string error;
            b.saved = config::save(g.start.ini, updates, error);
            if (b.saved)
                b.file = readPad();
            b.text = b.saved ? text : "toa.ini could not be written: this change ends with the game.";
            std::fprintf(stderr, "[panel] controls changed, %s%s\n", b.saved ? "saved to toa.ini" : "not saved: ", error.c_str());
            b.confirmReset = b.noPad = false;
            g.dirty = true;
        }
        void changeBinds(const panel_binds::Bindings &next, const std::string &text, int pad = -1)
        {
            auto &b = g.binds;
            if (b.undo.size() >= 100u)
                b.undo.erase(b.undo.begin());
            b.undo.push_back(b.now);
            if (pad < 0)
                pad = onlyPad(b.now); // Reset may name another one
            b.now = next;
            applyBinds(text, pad);
        }

        std::vector<std::string> bindsPadHeld()
        {
            std::vector<std::string> held;
            for (const int device : g.binds.devices)
                for (const std::string &element : input::heldPadElements(device))
                    held.push_back(std::to_string(device) + "/" + element);
            return held;
        }

        void startWait(size_t action, Clock::time_point now)
        {
            auto &b = g.binds;
            b.text.clear();
            b.noPad = b.confirmReset = false;
            g.dirty = true;
            b.devices.clear();
            if (b.cell == panel_binds::Pad)
            {
                std::vector<int> all;
                for (const input::ConnectedPad &pad : input::connectedPads())
                {
                    all.push_back(pad.device);
                    if (std::any_of(b.now.begin(), b.now.end(),
                                    [&](const panel_binds::Binding &x) { return !x.pad.empty() && x.device == pad.device; }))
                        b.devices.push_back(pad.device);
                }
                if (b.devices.empty())
                    b.devices = all;
                if (b.devices.empty())
                {
                    b.noPad = true;
                    return;
                }
            }
            b.waiting = true;
            b.action = action;
            b.focused = input::windowFocused();
            b.keysBefore = input::heldKeys();
            b.modifier.clear();
            b.padBefore = bindsPadHeld();
            b.until = now + kBindWait;
            b.seconds = 8;
        }

        void endWait(const std::string &text = {})
        {
            auto &b = g.binds;
            b.waiting = false;
            b.text = text;
            g.repeatBit = 0u;
            g.dirty = true;
        }

        // One tick while a press is awaited; true: the panel closes too.
        bool waitTick(const PanelInput &in, Clock::time_point now)
        {
            namespace pb = panel_binds;
            auto &b = g.binds;
            const bool pad = b.cell == pb::Pad;
            const std::vector<std::string> keys = input::heldKeys();
            const std::string key = pad ? pb::fresh(keys, b.keysBefore) : pb::chosenKey(keys, b.keysBefore, b.modifier);
            if (key == "Escape" || (!pad && (in.pressed & hb::kBack)) || (b.focused && !input::windowFocused()))
            {
                endWait();
                return false;
            }
            if (in.combo || (pad && (in.pressed & hb::kKey)))
            {
                endWait();
                return true;
            }
            if (pad)
            {
                const std::vector<input::ConnectedPad> pads = input::connectedPads();
                for (const int device : b.devices)
                    if (std::none_of(pads.begin(), pads.end(), [&](const input::ConnectedPad &p) { return p.device == device; }))
                    {
                        endWait("The gamepad was disconnected. Nothing has changed.");
                        return false;
                    }
                if (const std::string got = pb::fresh(bindsPadHeld(), b.padBefore); !got.empty())
                {
                    const size_t slash = got.find('/');
                    const std::string element = got.substr(slash + 1);
                    const int from = std::atoi(got.c_str());
                    // Only another gamepad is there: the row gets the number the others have (the next start may count anew).
                    int device = from;
                    if (!boundPadThere())
                        for (const pb::Binding &x : b.now)
                            if (!x.pad.empty())
                            {
                                device = x.device;
                                break;
                            }
                    pb::Bindings next = b.now;
                    const std::vector<size_t> moved = pb::assign(next, b.action, pb::Pad, element, device);
                    endWait();
                    changeBinds(next, pb::changeText(next, b.action, pb::Pad, pb::padLabel(element, b.sony), moved, false), from);
                    return false;
                }
            }
            else if (!key.empty())
            {
                if (const char *why = pb::reserved(key); *why)
                {
                    b.text = std::string(why) + "; choose another key.";
                    b.keysBefore = input::heldKeys();
                    b.until = now + kBindWait;
                    g.dirty = true;
                }
                else
                {
                    pb::Bindings next = b.now;
                    const std::vector<size_t> moved = pb::assign(next, b.action, pb::Keyboard, key, 0);
                    endWait();
                    changeBinds(next, pb::changeText(next, b.action, pb::Keyboard, pb::keyLabel(key), moved,
                                                     pb::same(key, input::fastForwardKeyName())));
                    return false;
                }
            }
            if (now >= b.until)
            {
                endWait();
                return false;
            }
            const int left = static_cast<int>(std::chrono::ceil<std::chrono::seconds>(b.until - now).count());
            if (left != b.seconds)
            {
                b.seconds = left;
                g.dirty = true;
            }
            return false;
        }

        // The Controls tab's rows: the mouse camera, its speed, Undo and Reset to default, then the actions.
        enum BindsRow : int
        {
            BindsMouse,
            BindsSpeed,
            BindsHead,
            BindsFirst
        };
        // Enter / A, left and right there.
        bool bindsStep(const PanelInput &in, int delta, Clock::time_point now)
        {
            auto &b = g.binds;
            const bool accept = (in.pressed & hb::kAccept) != 0u;
            if (g.selected < BindsHead)
            {
                std::pair<bool, int> next = g.mouse;
                if (g.selected == BindsMouse)
                    next.first = delta ? delta > 0 : next.first != accept;
                else if (delta)
                    next.second = std::max(panel_live::volumeStep(next.second, delta), input::kMouseSpeedLeast);
                if (next == g.mouse)
                    return false;
                g.mouse = next;
                input::setMouseCamera(next.first, next.second);
                return true;
            }
            int &at = g.selected == BindsHead ? b.chip : b.cell;
            const int before = at;
            at = std::clamp(at + delta, 0, 1);
            bool changed = at != before;
            if (changed)
            {
                b.text.clear();
                b.confirmReset = b.noPad = b.saved = false;
            }
            if (!accept || g.start.envPad)
                return changed;
            followFile(); // changed in the launcher while the panel is open: not written over
            if (g.selected >= BindsFirst)
                startWait(static_cast<size_t>(g.selected - BindsFirst), now);
            else if (b.chip == 0)
            {
                if (b.undo.empty())
                    return changed;
                const int pad = onlyPad(b.now);
                b.now = b.undo.back();
                b.undo.pop_back();
                applyBinds("The last change is undone.", pad);
            }
            else if (!b.confirmReset)
            {
                b.confirmReset = true;
                b.saved = false;
                b.text = "All 24 buttons back to the default? Press again to do it.";
            }
            else
                changeBinds(bindsDefault(), "All buttons are back to the default. Undo takes it back.");
            return true;
        }

        PanelModel bindsModel(float bottom)
        {
            namespace pb = panel_binds;
            const auto &b = g.binds;
            PanelModel m;
            m.tabs = tabNames();
            m.tab = tabIndex(TabControls);
            PanelRow mouse;
            mouse.look = PanelRow::Look::Chips;
            mouse.label = "Mouse camera on the world map";
            mouse.hint = "Click on the world map, Esc lets go";
            mouse.options = {"Off", "On"};
            mouse.value = g.mouse.first;
            m.rows.push_back(mouse);
            PanelRow speed;
            speed.look = PanelRow::Look::Slider;
            speed.label = "Mouse speed";
            speed.hint = "How fast the camera turns";
            speed.value = g.mouse.second;
            speed.stripe = true;
            m.rows.push_back(speed);
            PanelRow head;
            head.look = PanelRow::Look::BindHead;
            head.options = {"Undo", "Reset to default"};
            head.value = b.chip;
            head.unset = g.start.envPad ? 3 : b.undo.empty() ? 1 : 0;
            m.rows.push_back(head);
            const auto buttons = input::fastForwardPadNames();
            if (g.start.envPad)
                m.info = "Set by the environment for this run.";
            else
                m.info = buttons.empty() ? "Enter or A, then press the new button. A change counts at once and shows in the launcher too."
                                         : "Enter or A to change a control.";
            if (!buttons.empty())
            {
                m.info += "   Fast-forward: " + pb::padLabel(buttons.front(), b.sony);
                if (buttons.size() == 2)
                    m.info += " + " + pb::padLabel(buttons.back(), b.sony);
            }
            const int total = static_cast<int>(pb::kActions.size());
            const int shown = std::clamp(panelListRowsFit(m, bottom), 3, total);
            const int sel = std::clamp(g.selected, -1, BindsFirst + total - 1), entry = sel - BindsFirst;
            if (entry >= 0)
                g.binds.scroll = std::clamp(b.scroll, entry + 1 - shown, entry);
            else
                g.binds.scroll = 0;
            g.binds.scroll = std::clamp(b.scroll, 0, total - shown);
            m.list.listFirst = BindsFirst;
            m.list.offset = b.scroll;
            m.list.total = total;
            static const pb::Bindings standard = bindsDefault();
            for (int i = 0; i < shown; ++i)
            {
                const size_t at = static_cast<size_t>(b.scroll + i);
                PanelRow row;
                row.look = PanelRow::Look::Bind;
                row.label = pb::kActions[at].label;
                row.stripe = (at & 1u) != 0u;
                row.value = b.cell;
                row.dim = g.start.envPad || (b.waiting && at != b.action);
                row.options = {pb::cellText(b.now[at], pb::Pad, b.sony), pb::cellText(b.now[at], pb::Keyboard, b.sony)};
                for (const pb::Cell cell : {pb::Pad, pb::Keyboard})
                    if (pb::cellEmpty(b.now[at], cell))
                        row.unset |= 1 << (pb::cellEmpty(standard[at], cell) ? cell + 4 : cell);
                if (b.waiting && at == b.action)
                {
                    row.waiting = true;
                    row.options[static_cast<size_t>(b.cell)] =
                        std::string(b.cell == pb::Pad ? "Press a button" : "Press a key") + "   " + std::to_string(b.seconds);
                }
                else if (b.noPad && static_cast<int>(at) == entry)
                {
                    row.options[pb::Pad] = "No gamepad";
                    row.unset |= 1;
                }
                m.rows.push_back(std::move(row));
            }
            if (b.waiting)
            {
                m.noKeys = true;
                m.alert = true;
                m.info = !b.text.empty() ? b.text
                                         : std::string("Press the ") + (b.cell == pb::Pad ? "gamepad button" : "key or mouse button") + " for " +
                                               pb::kActions[b.action].name + ". Esc or waiting changes nothing.";
            }
            else if (!b.text.empty())
            {
                m.alert = true;
                m.info = b.text;
            }
            m.selected = entry < 0 ? sel : sel - b.scroll;
            m.status = b.waiting ? std::string() : g.status;
            return m;
        }

        // Why a Game row cannot change in this run ("" = it can).
        const char *gameBlocked(int item)
        {
            using namespace panel_live;
            if (item == Autosave && !autosave_card::available())
                return "Not available in this run";
            if (item == L2Switch && !l2_switch::available())
                return "Not available in this run";
            if (item == BattleSubs && !battle_subs::available())
                return "Not available in this build";
            return "";
        }

        // The Audio tab (sq-markers-070 mockup A): four sliders, live (ps2x::audio_volume), saved on close.
        PanelModel audioModel()
        {
            PanelModel m;
            m.tabs = tabNames();
            m.tab = TabAudio;
            for (int i = 0; i < panel_live::kAudioCount; ++i)
            {
                PanelRow row;
                row.look = PanelRow::Look::Slider;
                row.label = panel_live::kAudioLabels[i];
                row.hint = panel_live::kAudioHints[i];
                row.value = g.audio[i];
                row.stripe = (i & 1) != 0;
                m.rows.push_back(std::move(row));
            }
            m.rowsTopGap = 7; // the Audio mockup: its first row a little lower than the Game one
            m.info = "Changes are heard at once. 0 = silent, 100 = the game's own volume.";
            m.selected = g.selected;
            m.status = g.status;
            return m;
        }

        // The Game tab (mockup B): Off / On rows (panel_live::kGameShown, Autosave hidden 12-19); the last two at the next
        // start.
        PanelModel gameModel()
        {
            PanelModel m;
            m.tabs = tabNames();
            m.tab = TabGame;
            for (int r = 0; r < panel_live::kGameShownCount; ++r)
            {
                const int i = panel_live::gameItemOfRow(r);
                const panel_live::GameItem &item = panel_live::kGame[i];
                PanelRow row;
                row.look = PanelRow::Look::Chips;
                row.label = item.label;
                row.hint = panel_live::gameHint(i, g.game[i]);
                for (int choice = 0; choice < panel_live::gameChoices(i); ++choice)
                    row.options.push_back(panel_live::gameChoiceLabel(i, choice));
                row.value = g.game[i];
                row.stripe = (r & 1) != 0;
                if (const char *why = gameBlocked(i); *why)
                {
                    row.disabled = true;
                    row.note = why;
                    row.value = 0; // not available here: shown Off, whatever toa.ini holds
                }
                if (!item.live)
                    row.extra = panel_live::kNextStart;
                m.rows.push_back(std::move(row));
            }
            m.info = "Quick character switch acts from the next battle.";
            m.selected = g.selected;
            m.status = g.status;
            return m;
        }

        PanelModel model()
        {
            // every tab at the tallest one's size, so switching tabs never moves the panel
            PanelModel screen = settingsModel(TabScreen), graphics = settingsModel(TabGraphics);
            PanelModel audio = audioModel(), game = gameModel();
            float bottom = std::max({panelRowsBottom(screen), panelRowsBottom(graphics), panelRowsBottom(audio), panelRowsBottom(game)});
            PanelModel quests;
            if (g.questTab)
            {
                quests = questModel(bottom);
                bottom = std::max(bottom, panelRowsBottom(quests));
            }
            PanelModel binds = bindsModel(bottom);
            bottom = std::max(bottom, panelRowsBottom(binds));
            PanelModel &m = g.tab == TabAudio                  ? audio
                            : g.tab == TabGame                 ? game
                            : g.tab == TabQuests && g.questTab ? quests
                            : g.tab == TabControls             ? binds
                            : g.tab == TabGraphics             ? graphics
                                                               : screen;
            m.minRowsBottom = bottom;
            m.look = g.start.theme == "abyss" ? PanelLook::Abyss : g.start.theme == "score" ? PanelLook::Score : PanelLook::Plain;
            return std::move(m);
        }

        const std::vector<Setting> &settingsRows(int tab)
        {
            return tab == TabGraphics ? g.graphics : g.screen;
        }

        // F3 and F11 change the running state independently of the edits to save.
        int displayedValue(Row id)
        {
            if (id == RowMode)
                return g.borderless;
            if (id == RowFps)
                return g.fps;
            return g.value[id];
        }

        const char *disabledNote(const Setting &setting)
        {
            if (setting.forced)
                return "Set by the environment for this run";
            if (setting.id == RowAspect && g.value[RowWidescreen] != 0)
                return "Set by Widescreen";
            if (g.start.renderer == "native-dx12" && (setting.id == RowSharp || setting.id == RowTexUpscale))
                return "Vulkan only";
            return "";
        }

        PanelModel settingsModel(Tab tab)
        {
            PanelModel m;
            m.tabs = tabNames();
            m.tab = tab;
            for (const Setting &setting : settingsRows(tab))
            {
                const Row id = setting.id;
                if (id == RowWidescreen || id == RowScale)
                    m.dividerBefore = static_cast<int>(m.rows.size());
                PanelRow &row = m.rows.emplace_back();
                row.label = setting.label;
                row.hint = setting.hint;
                row.toggle = setting.toggle;
                row.value = displayedValue(id);
                row.note = disabledNote(setting);
                row.disabled = !row.note.empty();
                if (!row.toggle)
                    for (const Choice &c : g.choices[id])
                        row.options.push_back(c.label);
                if (id == RowFrameRate)
                {
                    const uint32_t picked = rateOf(g.choices[id][static_cast<size_t>(row.value)].value);
                    row.nextStart = !setting.forced && (g.pcsx2 ? picked != g.start.frameRate : (picked > 60u) != (g.start.frameRate > 60u));
                }
                else if (id == RowTexUpscale)
                    row.nextStart = row.value != g.texApplied && !texLive(row.value);
                else
                    row.nextStart = id != RowMode && id != RowFps && id != RowSharp;
            }
            m.selected = g.selected;
            m.status = g.status;
            return m;
        }

        float pictureAspect()
        {
            const char *value = std::getenv("PS2X_ASPECT");
            const std::string_view mode = value ? value : "";
            const float ratio = ps2_widescreen::ratio(mode);
            return mode == "stretch" ? 0.f : ratio > 0.f ? ratio : ps2_host_display::aspect();
        }

        float cappedPictureAspect()
        {
            const float aspect = pictureAspect(), cap = ps2_host_display::aspectCap();
            return cap > 0 && aspect > cap ? cap : aspect;
        }

        // PanelPad maps South to kAccept on both discs. The panel keyboard
        // shortcuts are fixed, even if the game's Cross binding changes.
        NoticeGlyph closeGlyph()
        {
            namespace bi = ps2x::btnicons;
            const auto set = bi::wantedSet();
            if (set == bi::Xbox)
                return {NoticeGlyph::XboxA};
            if (set == bi::Keyboard)
            {
                const auto key = bi::g_labelsReady.load(std::memory_order_acquire)
                                     ? bi::g_keyLabels[bi::Cross].load(std::memory_order_relaxed) : 0u;
                return {NoticeGlyph::Key, key ? key : uint32_t('E' | 'N' << 8 | 'T' << 16)};
            }
            return {};
        }

        constexpr const char *kNoticeBody =
            "This game uses an autosave function. Please do not close the game while the save icon is displayed.";
        constexpr const char *kNoIconBody =
            "This game uses an autosave function. The autosave icon is turned off, so nothing on the screen shows when it saves.";
        constexpr const char *kTakenBody =
            "Save No. 50 is one of your own saves, and autosave never overwrites it. To use autosave, load that save, save it to "
            "another slot, then delete save-049.toasave in the savedata folder.";

        // true: a picture with pixels went to the renderer (false: an area too small for the card / panel, or an overlay
        // over a limit: nothing shown)
        bool submit(uint32_t areaW, uint32_t areaH)
        {
            if (!g.notice)
                return show(renderPanel(model(), areaW, areaH), areaW, areaH);
            try
            {
                // Native quads scale from displayWidth/Height. Keep even a 32:9 strip in one texture.
                if (!g.pcsx2 && areaW > render::kOverlayMaxTextureSide)
                {
                    areaH = uint32_t(std::lround(double(areaH) * render::kOverlayMaxTextureSide / areaW));
                    areaW = render::kOverlayMaxTextureSide;
                }
                const auto glyph = closeGlyph();
                if (areaW != g.cardW || areaH != g.cardH || glyph != g.noticeGlyph)
                {
                    NoticeModel m;
                    if (g.start.autosaveSlotTaken)
                        m.title = "Autosave is off";
                    m.body = g.start.autosaveSlotTaken ? kTakenBody : g.start.autosaveIcon ? kNoticeBody : kNoIconBody;
                    m.icon = !g.start.autosaveSlotTaken && g.start.autosaveIcon;
                    m.glyph = glyph;
                    g.noticeFrame = {};
                    g.noticeCard = renderNotice(m, areaW, areaH, g.noticeIcon); // the whole window, whatever the game's picture is
                    g.cardW = areaW;
                    g.cardH = areaH;
                    g.noticeGlyph = glyph;
                    g.noticeVersion = ++g.version;
                }
                const double seconds = std::chrono::duration<double>(Clock::now() - g.iconClock).count();
                if (g.pcsx2)
                    return show(drawNoticeIcon(g.noticeCard, g.noticeIcon, seconds, &g.noticeFrame), areaW, areaH);
                return show(g.noticeCard, areaW, areaH, g.noticeVersion, noticeIconTile(g.noticeCard, g.noticeIcon, seconds));
            }
            catch (...)
            {
                return show({}, areaW, areaH);
            }
        }

        bool show(const PanelImage &image, uint32_t areaW, uint32_t areaH, uint64_t version, const PanelImage &tile)
        {
            // Plain black behind the notice: the boot logo's box would show its edges beside it.
            const uint32_t behind = g.notice ? 0xFF000000u : kDimColor;
            if (g.pcsx2)
            {
                if (image.width && image.rgba)
                    GSPcsx2Backend::PanelShow(image.rgba->data(), image.width, image.height, static_cast<int32_t>(image.x),
                                              static_cast<int32_t>(image.y), behind);
                else
                    GSPcsx2Backend::PanelShow(nullptr, 0u, 0u, 0, 0, 0u);
                return image.width && image.rgba;
            }
            if (!image.width || !image.rgba)
            {
                render::panelSubmit(nullptr);
                return false;
            }
            auto list = std::make_shared<render::OverlayList>();
            list->displayWidth = static_cast<float>(areaW);
            list->displayHeight = static_cast<float>(areaH);
            if (!g.white)
                g.white = std::make_shared<const std::vector<uint8_t>>(16u, uint8_t(255));
            list->textures.push_back({kWhiteId, 1u, 2u, 2u, g.white});
            list->textures.push_back({kPanelId, version ? version : ++g.version, image.width, image.height, image.rgba});
            const auto quad = [&](uint64_t texture, float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1,
                                  uint32_t color)
            {
                render::OverlayCommand command{};
                command.clip[0] = 0.0f;
                command.clip[1] = 0.0f;
                command.clip[2] = static_cast<float>(areaW);
                command.clip[3] = static_cast<float>(areaH);
                command.texture = texture;
                command.indexOffset = static_cast<uint32_t>(list->indices.size());
                command.vertexOffset = static_cast<uint32_t>(list->vertices.size());
                command.indexCount = 6u;
                list->vertices.push_back({x0, y0, u0, v0, color});
                list->vertices.push_back({x1, y0, u1, v0, color});
                list->vertices.push_back({x1, y1, u1, v1, color});
                list->vertices.push_back({x0, y1, u0, v1, color});
                for (const uint16_t i : {0, 1, 2, 0, 2, 3})
                    list->indices.push_back(i);
                list->commands.push_back(command);
            };
            quad(kWhiteId, 0.0f, 0.0f, static_cast<float>(areaW), static_cast<float>(areaH), 0.5f, 0.5f, 0.5f, 0.5f, behind);
            const float x = static_cast<float>(image.x), y = static_cast<float>(image.y);
            quad(kPanelId, x, y, x + static_cast<float>(image.width), y + static_cast<float>(image.height), 0.0f, 0.0f, 1.0f, 1.0f,
                 0xFFFFFFFFu);
            if (tile.rgba)
            {
                list->textures.push_back({kNoticeIconId, ++g.version, tile.width, tile.height, tile.rgba});
                quad(kNoticeIconId, float(tile.x), float(tile.y), float(tile.x + tile.width), float(tile.y + tile.height),
                     0.0f, 0.0f, 1.0f, 1.0f, 0xFFFFFFFFu);
            }
            if (!render::overlayValid(*list))
            {
                std::fprintf(stderr, "[panel] the panel's overlay is over a limit (%ux%u): not shown\n", image.width, image.height);
                render::panelSubmit(nullptr);
                return false;
            }
            render::panelSubmit(std::move(list));
            return true;
        }

        // play-hang-1221: posted, never waited for: this thread owns the window and keeps pumping its messages while the game is held.
        void represent(Clock::time_point now)
        {
            static Clock::time_point posted{};
            static bool told = false;
            const auto again = [](GSRasterBackend &backend)
            {
                if (auto *live = dynamic_cast<GSLiveBackend *>(&backend))
                    (void)live->RepresentLast();
            };
            if (g.pcsx2) // PCSX2 GS: as before
                GSThreadedBackend::RunOnActiveWorker(again);
            else if (GSThreadedBackend::PostToActiveWorker(again))
                posted = now;
            else if (!told && posted != Clock::time_point{} && now - posted > std::chrono::seconds(2))
            {
                told = true;
                std::fprintf(stderr, "[panel] the GS thread has not finished a held present for 2 s\n");
            }
        }

        // A change that takes effect now (the rows that are live).
        void applyLive(int row, PanelResult &result)
        {
            const std::string &v = g.choices[row][static_cast<size_t>(g.value[row])].value;
            switch (row)
            {
            case RowFps:
                g.fps = v == "1";
                result.fps = g.fps ? 1 : 0;
                break;
            case RowSharp:
                render::live::presentSharp.store(v == "1" ? 1 : 0, std::memory_order_relaxed);
                break;
            case RowFrameRate:
            {
                const uint32_t rate = rateOf(v);
                if (!g.pcsx2 && g.start.frameRate > 60u && rate > 60u) // PCSX2 GS: its rate is read once at start
                    render::live::frameRate.store(rate, std::memory_order_relaxed);
                break;
            }
            default:
                break; // texture upscaling at close, the rest at the next start
            }
        }

        void smallMapHide();
        void openNotice()
        {
            g.open = true;
            g.lost = {};
            g.notice = true;
            g.dirty = true;
            g.tip = {};
            g.skip = {}; // the notice takes the overlay; the skip pill is drawn again after it closes
            questHide();
            smallMapHide();
            g.drawnW = g.drawnH = 0;
            g.noticeDrawnAt = {};
            g.noticeShownBase = ~uint64_t(0);
            g.sawArea = false;
            g.openedAt = Clock::now();
            g.iconClock = g.openedAt;
            g.iconAt = {};
            g.cardW = g.cardH = 0;
            g.representAt = {};
            if (!g.pcsx2)
                render::panelSet(true);
            hb::request(true);
            ++g.noticeTries;
            std::fprintf(stderr, "[autosave] notice shown\n");
        }

        // confirmed: closed for this start (it shows again at the next start; nothing is written to toa.ini); else it comes
        // back later
        void closeNotice(bool confirmed, bool byItself = false)
        {
            if (confirmed && byItself)
            {
                std::fprintf(stderr, "[autosave] notice closed by itself after 2 s\n");
                g.noticePending = false;
            }
            else if (confirmed)
            {
                const Clock::time_point now = Clock::now();
                const auto secs = [&](Clock::time_point t) { return std::chrono::duration<double>(now - t).count(); };
                std::fprintf(stderr, "[autosave] notice confirmed (%s), %.2f s after it opened, %.2f s after its first picture\n",
                             g.start.autosaveSlotTaken ? "slot taken" : "autosave on", secs(g.openedAt),
                             g.noticeDrawnAt != Clock::time_point{} ? secs(g.noticeDrawnAt) : -1.0);
                g.noticePending = false;
            }
            else if (g.noticeTries >= 5)
            {
                g.noticePending = false;
                std::fprintf(stderr, "[autosave] notice could not be shown (no present): left for the next start\n");
            }
            else
                g.noticeAt = Clock::now() + std::chrono::seconds(5);
            if (g.pcsx2)
                GSPcsx2Backend::PanelShow(nullptr, 0u, 0u, 0, 0, 0u);
            else
                render::panelSet(false);
            hb::request(false);
            g.open = false;
            g.notice = false;
            g.noticeCard = {};
            g.noticeFrame = {};
            g.cardW = g.cardH = 0;
        }

        // At open: the volumes in force; the live Game switches as this run runs them (the environment main.cpp filled
        // from toa.ini, then the panel's own picks), the next-start ones as toa.ini has them.
        void loadAudioGame()
        {
            namespace pl = panel_live;
            for (int i = 0; i < pl::kAudioCount; ++i)
                g.audio[i] = g.audioLoaded[i] =
                    ps2x::audio_volume::g_percent[i].load(std::memory_order_relaxed); // as audio_volume.h Class
            for (int i = 0; i < pl::kGameCount; ++i)
            {
                if (pl::kGame[i].live && g.gameKnown)
                    continue; // the panel's own value this run
                g.game[i] = pl::kGame[i].live ? pl::gameChoice(i, std::getenv(pl::kGame[i].env))
                                              : pl::gameChoice(i, valueOr(g.ini, "Game", pl::kGame[i].key, ""));
            }
            g.gameKnown = true;
            g.mouse = g.mouseLoaded = input::mouseCameraSetting();
            std::copy(std::begin(g.game), std::end(g.game), std::begin(g.gameLoaded));
        }

        void applyAudio(int i)
        {
            ps2x::audio_volume::setPercent(static_cast<ps2x::audio_volume::Class>(i), g.audio[i]);
            std::fprintf(stderr, "[panel] %s volume %d %%\n", panel_live::kAudioLabels[i], g.audio[i]);
        }

        void applyGame(int i)
        {
            namespace pl = panel_live;
            const bool on = g.game[i] != 0;
            switch (i)
            {
            case pl::Autosave:
                autosave::setLive(on);
                break;
            case pl::L2Switch:
                l2_switch::setLive(g.game[i]);
                break;
            case pl::TitleMenu:
                title_menu::setLive(on);
                break;
            case pl::BattleSubs:
                battle_subs::setLive(g.game[i]);
                break;
            case pl::AutosaveIcon:
                autosave::setIcon(on);
                g.start.autosaveIcon = on; // the notice's text, should it still come
                break;
            default:
                std::fprintf(stderr, "[panel] %s %s: applies on next start\n", pl::kGame[i].key, on ? "on" : "off");
                break;
            }
        }

        void openPanel(const char *by)
        {
            g.tip = {};
            g.skip = {}; // the panel takes the overlay; the pill is drawn again after it closes
            smallMapHide();
            questHide();
            g.lost = {}; // drawn again after the panel closes
            g.open = true;
            g.selected = 0;
            g.tab = 0;
            g.questScroll = g.questView = 0;
            if (g.questTab)
            {
                g.questMode = g.questLoaded = static_cast<int>(side_quests::mode());
                g.storyOn = g.storyLoaded = sq_map_marks::story();
            }
            g.status.clear();
            g.saveFailed = false;
            loadIni();
            loadAudioGame();
            loadBinds();
            g.dirty = true;
            g.drawnW = g.drawnH = 0;
            g.noticeDrawnAt = {};
            g.noticeShownBase = ~uint64_t(0);
            g.sawArea = false;
            g.openedAt = Clock::now();
            g.representAt = {};
            if (!g.pcsx2)
                render::panelSet(true);
            hb::request(true);
            std::fprintf(stderr, "[panel] opened (%s)\n", by);
        }

        void closePanel()
        {
            g.binds.waiting = false;
            // Texture upscaling: on the GS thread in front of the game's next GS work (the EE may not be parked yet when
            // the panel closes during "Pausing...", so nothing here waits for the GS thread).
            const int tex = g.value[RowTexUpscale];
            if (!g.pcsx2 && !g.start.envTexUpscale && tex != g.loaded[RowTexUpscale] && tex != g.texApplied && texLive(tex)) // changed here, and live
            {
                const std::string mode = g.choices[RowTexUpscale][static_cast<size_t>(tex)].value;
                const int code = mode == "xbrz2" ? 1 : mode == "hybrid2" ? 2 : 0;
                const bool queued = GSThreadedBackend::EnqueueInOrderOnActive([mode, code](GSRasterBackend &backend)
                {
                    auto *live = dynamic_cast<GSLiveBackend *>(&backend);
                    const bool taken = live && live->LiveSetting("texUpscale", code);
                    std::fprintf(stderr, "[panel] texture upscaling %s%s\n", mode.c_str(), taken ? "" : ": not taken by this renderer");
                });
                if (queued)
                    g.texApplied = tex;
            }
            // toa.ini: only the keys the panel changed (the rest of the file, hand-written lines included, stays)
            std::vector<config::Update> updates;
            for (const auto *page : {&g.screen, &g.graphics})
                for (const Setting &setting : *page)
                {
                    const Row r = setting.id;
                    if (!setting.forced && g.value[r] != g.loaded[r])
                        updates.push_back({setting.section(), setting.key, g.choices[r][static_cast<size_t>(g.value[r])].value});
                }
            if (g.questTab && g.questMode != g.questLoaded)
                updates.push_back({"Game", "SideQuestMarkers", side_quests::modeValue(static_cast<side_quests::Mode>(g.questMode))});
            if (g.questTab && storyRows() != 0 && g.storyOn != g.storyLoaded)
                updates.push_back({"Game", "StoryMarker", g.storyOn ? "on" : "off"});
            for (int i = 0; i < panel_live::kAudioCount; ++i)
                if (g.audio[i] != g.audioLoaded[i])
                    updates.push_back({"Audio", panel_live::kAudioKeys[i], panel_live::volumeValue(g.audio[i])});
            for (int i = 0; i < panel_live::kGameCount; ++i)
                if (g.game[i] != g.gameLoaded[i])
                    updates.push_back({"Game", panel_live::kGame[i].key, panel_live::gameValue(i, g.game[i])});
            if (g.mouse.first != g.mouseLoaded.first)
                updates.push_back({"Input", "MouseCamera", g.mouse.first ? "1" : "0"});
            if (g.mouse.second != g.mouseLoaded.second)
                updates.push_back({"Input", "MouseSpeed", std::to_string(g.mouse.second)});
            if (!updates.empty())
            {
                std::string error;
                if (config::save(g.start.ini, updates, error))
                    std::fprintf(stderr, "[panel] toa.ini: %zu setting(s) saved\n", updates.size());
                else
                    std::fprintf(stderr, "[panel] toa.ini not saved: %s\n", error.c_str());
            }
            if (g.pcsx2)
                GSPcsx2Backend::PanelShow(nullptr, 0u, 0u, 0, 0, 0u);
            else
                render::panelSet(false);
            hb::request(false);
            g.open = false;
            std::fprintf(stderr, "[panel] closed\n");
        }

        // A direction with the key-repeat rule; true on the press and on each repeat.
        bool step(const PanelInput &in, uint32_t bit, Clock::time_point now)
        {
            if (in.pressed & bit)
            {
                g.repeatBit = bit;
                g.repeatAt = now + kRepeatDelay;
                return true;
            }
            if ((in.down & bit) && g.repeatBit == bit && now >= g.repeatAt)
            {
                g.repeatAt = now + kRepeatEvery;
                return true;
            }
            if (!(in.down & bit) && g.repeatBit == bit)
                g.repeatBit = 0u;
            return false;
        }

        // The skip ring's button, from the icon set in use (the device used last in Auto); a keyboard with no single
        // key on Triangle keeps the PlayStation glyph, as the game's own icons do.
        SkipGlyph skipGlyph()
        {
            namespace bi = ps2x::btnicons;
            SkipGlyph glyph{};
            const bi::Set set = bi::wantedSet();
            if (set == bi::Xbox)
                glyph.kind = SkipGlyph::XboxY;
            else if (set == bi::Keyboard && bi::g_labelsReady.load(std::memory_order_acquire))
            {
                glyph.keyLabel = bi::g_keyLabels[bi::Triangle].load(std::memory_order_relaxed);
                if (glyph.keyLabel != 0u)
                    glyph.kind = SkipGlyph::Key;
            }
            return glyph;
        }

        // The rest of a tick while the panel (or the notice) is open: footer, area, drawing.
        PanelResult finishTick(PanelResult result, Clock::time_point now)
        {
            // what the footer says
            const std::string status = !hb::held()                             ? std::string("Pausing\xE2\x80\xA6")
                                       : g.tab != TabControls || g.notice     ? std::string("saved to toa.ini on close")
                                       : g.binds.saved && !g.binds.text.empty() ? std::string("saved to toa.ini")
                                                                              : std::string();
            if (status != g.status)
            {
                g.status = status;
                g.dirty = true;
            }
            uint32_t w = 0, h = 0;
            if (g.pcsx2 ? GSPcsx2Backend::PanelArea(w, h) : render::panelArea(w, h))
                g.sawArea = true;
            else if (!g.sawArea && now - g.openedAt > kNoPresentGiveUp && hb::held())
            {
                // held, and still no present reports an area: nothing can show the panel (a failed native renderer)
                std::fprintf(stderr, "[panel] no native present while held: closed\n");
                if (g.notice)
                    closeNotice(false);
                else
                    closePanel();
                return result;
            }
            if (g.notice && closeGlyph() != g.noticeGlyph)
                g.dirty = true;
            if (w && h && (g.dirty || w != g.drawnW || h != g.drawnH))
            {
                const bool any = submit(w, h);
                g.drawnW = w;
                g.drawnH = h;
                g.dirty = false;
                g.representAt = {};
                if (!any)
                {
                    g.noticeDrawnAt = {};
                    g.noticeShownBase = ~uint64_t(0);
                }
                else if (g.noticeDrawnAt == Clock::time_point{})
                {
                    if (g.pcsx2)
                        g.noticeDrawnAt = g.notice || hb::held() ? now : Clock::time_point{}; // PCSX2 GS: its panel has no present count
                    else if (g.noticeShownBase == ~uint64_t(0))
                        g.noticeShownBase = render::panelShownCount();
                }
            }
            // play-hang-1221 (native): seen = a present that carried the panel came back Shown after the first submit. A card whose
            // presents never show (at 60 with the texture network, the game held) stays unseen, so the 10 s give-up below can fire.
            if (!g.pcsx2 && g.noticeDrawnAt == Clock::time_point{} && g.noticeShownBase != ~uint64_t(0) &&
                render::panelShownCount() > g.noticeShownBase)
                g.noticeDrawnAt = now;
            if (hb::held() && now >= g.representAt)
            {
                represent(now);
                g.representAt = now + kRepresentEvery;
            }
            result.open = true;
            result.moves = (g.notice && g.noticeIcon.size > 0.0f) || g.binds.waiting; // an awaited press: a short tap counts too
            return result;
        }

        void skipHide()
        {
            if (g.pcsx2)
                GSPcsx2Backend::PanelShow(nullptr, 0u, 0u, 0, 0, 0u);
            else if (g.skip.on)
            {
                render::panelSubmit(nullptr);
                render::panelSet(false);
            }
            g.skip = {};
        }

        // The cutscene skip's pill and cover (main thread, panel closed). Drawn again only when its state, its step
        // (1/100) or the area changes.
        void skipFrame()
        {
            using cutscene_skip::Show;
            const cutscene_skip::Ui ui = cutscene_skip::ui();
            if (ui.show == Show::None)
            {
                if (g.skip.show != Show::None || g.skip.on)
                    skipHide();
                return;
            }
            if (!g.native && !(g.pcsx2 && GSPcsx2Backend::PanelSupported()))
                return;
            if (!g.pcsx2 && !g.skip.on)
            {
                render::panelSet(true); // the presents report the area from now on
                g.skip.on = true;
            }
            uint32_t w = 0, h = 0;
            if (!(g.pcsx2 ? GSPcsx2Backend::PanelArea(w, h) : render::panelArea(w, h)) || !w || !h)
                return; // native: the next present reports it
            const uint32_t step = static_cast<uint32_t>(ui.progress * 100.0f + 0.5f);
            const SkipGlyph glyph = skipGlyph();
            if (ui.show == g.skip.show && step == g.skip.step && w == g.skip.w && h == g.skip.h && glyph.kind == g.skip.glyph.kind &&
                glyph.keyLabel == g.skip.glyph.keyLabel)
                return;
            g.skip.glyph = glyph;
            g.skip.show = ui.show;
            g.skip.step = step;
            g.skip.w = w;
            g.skip.h = h;
            const bool cover = ui.show == Show::Skipping;
            const PanelImage image = renderSkipRing(static_cast<float>(step) / 100.0f, cover, w, h, glyph, cappedPictureAspect());
            if (g.pcsx2)
            {
                static const uint8_t kClear[4] = {0, 0, 0, 0}; // no pill (area too small): the cover alone
                if (image.width && image.rgba)
                    GSPcsx2Backend::PanelShow(image.rgba->data(), image.width, image.height, static_cast<int32_t>(image.x),
                                              static_cast<int32_t>(image.y), cover ? kCoverColor : 0u);
                else if (cover)
                    GSPcsx2Backend::PanelShow(kClear, 1u, 1u, 0, 0, kCoverColor);
                else
                    GSPcsx2Backend::PanelShow(nullptr, 0u, 0u, 0, 0, 0u);
                return;
            }
            auto list = std::make_shared<render::OverlayList>();
            list->displayWidth = static_cast<float>(w);
            list->displayHeight = static_cast<float>(h);
            if (!g.white)
                g.white = std::make_shared<const std::vector<uint8_t>>(16u, uint8_t(255));
            list->textures.push_back({kWhiteId, 1u, 2u, 2u, g.white});
            if (image.width && image.rgba)
                list->textures.push_back({kSkipId, ++g.version, image.width, image.height, image.rgba});
            const auto quad = [&](uint64_t texture, float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1,
                                  uint32_t color)
            {
                render::OverlayCommand command{};
                command.clip[2] = static_cast<float>(w);
                command.clip[3] = static_cast<float>(h);
                command.texture = texture;
                command.indexOffset = static_cast<uint32_t>(list->indices.size());
                command.vertexOffset = static_cast<uint32_t>(list->vertices.size());
                command.indexCount = 6u;
                list->vertices.push_back({x0, y0, u0, v0, color});
                list->vertices.push_back({x1, y0, u1, v0, color});
                list->vertices.push_back({x1, y1, u1, v1, color});
                list->vertices.push_back({x0, y1, u0, v1, color});
                for (const uint16_t i : {0, 1, 2, 0, 2, 3})
                    list->indices.push_back(i);
                list->commands.push_back(command);
            };
            if (cover)
                quad(kWhiteId, 0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h), 0.5f, 0.5f, 0.5f, 0.5f, kCoverColor);
            if (image.width && image.rgba)
            {
                const float x = static_cast<float>(image.x), y = static_cast<float>(image.y);
                quad(kSkipId, x, y, x + static_cast<float>(image.width), y + static_cast<float>(image.height), 0.0f, 0.0f, 1.0f,
                     1.0f, 0xFFFFFFFFu);
            }
            if (list->commands.empty() || !render::overlayValid(*list))
            {
                render::panelSubmit(nullptr);
                return;
            }
            render::panelSubmit(std::move(list));
        }

        void questHide()
        {
            if (!g.quest.on && g.quest.serial == 0u && !g.quest.strip.text)
                return;
            if (g.pcsx2)
                GSPcsx2Backend::PanelShow(nullptr, 0u, 0u, 0, 0, 0u);
            else if (g.quest.on)
            {
                render::panelSubmit(nullptr);
                render::panelSet(false);
            }
            ps2_save_icon::setNativeClear(0, 0, 0, 0);
            g.quest = {};
        }

        // The speaker's face, keyed by character number (1-7), never by party slot; {} when the game's picture isn't there.
        PanelImage victoryPortraitForCharacter(uint8_t character, const std::shared_ptr<const victory_faces::Block> &block)
        {
            static std::shared_ptr<const victory_faces::Block> from;
            static std::array<victory_faces::Face, victory_faces::kCharacters> faces;
            if (!block || character < 1 || character > faces.size())
                return {};
            if (block != from)
            {
                faces = victory_faces::decode(*block);
                from = block;
            }
            PanelImage image;
            image.rgba = faces[character - 1u];
            image.width = image.height = image.rgba ? victory_faces::kSide : 0u;
            return image;
        }

        // The card with the tile put into an empty place of it (PCSX2 GS shows one image).
        PanelImage withTile(PanelImage card, const PanelImage &tile)
        {
            if (!card.rgba || !tile.rgba)
                return card;
            auto pixels = std::make_shared<std::vector<uint8_t>>(*card.rgba);
            for (uint32_t y = 0; y < tile.height; ++y)
                std::copy_n(tile.rgba->data() + size_t(y) * tile.width * 4u, size_t(tile.width) * 4u,
                            pixels->data() + ((size_t(tile.y - card.y) + y) * card.width + (tile.x - card.x)) * 4u);
            card.rgba = std::move(pixels);
            return card;
        }

        PanelImage fadedPlate(PanelImage image, uint8_t opacity)
        {
            if (!image.rgba || opacity == 255)
                return image;
            auto pixels = std::make_shared<std::vector<uint8_t>>(*image.rgba);
            for (size_t i = 3; i < pixels->size(); i += 4)
                (*pixels)[i] = uint8_t(((*pixels)[i] * opacity + 127) / 255);
            image.rgba = std::move(pixels);
            return image;
        }

        void questFrame(const battle_subs::VictoryStrip &strip)
        {
            const bool quests = g.questTab && side_quests::mode() != side_quests::Mode::Off;
            if (quests)
                side_quests::frame();
            if (g.skip.show != cutscene_skip::Show::None || g.skip.on)
            {
                ps2_save_icon::setNativeClear(0, 0, 0, 0);
                g.quest = {}; // the pill owns the overlay (it was cleared when the pill came up)
                return;
            }
            side_quests::Message msg = quests ? side_quests::message() : side_quests::Message{};
            const Clock::time_point now = Clock::now();
            const double seconds = std::min(0.25, std::chrono::duration<double>(now - std::exchange(g.earnedAt, now)).count());
            g.earned.add(achievements::takeNews(), recomp::quiet());
            bool seal = false;
            if (g.earned.waiting())
            {
                g.earned.step(side_quests::walking(), strip.text || msg.serial != 0u, seconds);
                if (achievements::Cards::Card card = g.earned.card(); card.serial != 0u)
                {
                    msg.title = std::move(card.title);
                    msg.body = std::move(card.body);
                    msg.serial = card.serial | 0x80000000u; // apart from the side quests' own
                    seal = true;
                }
            }
            if (!strip.text && msg.serial == 0u)
            {
                questHide();
                return;
            }
            if (!g.native && !(g.pcsx2 && GSPcsx2Backend::PanelSupported()))
                return;
            if (!g.pcsx2 && !g.quest.on)
            {
                render::panelSet(true); // the presents report the area from now on
                g.quest.on = true;
            }
            uint32_t w = 0, h = 0;
            if (!(g.pcsx2 ? GSPcsx2Backend::PanelArea(w, h) : render::panelArea(w, h)) || !w || !h)
                return;
            const bool samePlate = strip.text == g.quest.strip.text && strip.character == g.quest.strip.character &&
                                   strip.faces == g.quest.strip.faces &&
                                   w == g.quest.w && h == g.quest.h;
            if (samePlate && (strip.text ? strip.opacity == g.quest.strip.opacity : msg.serial == g.quest.serial))
                return;
            PanelImage image;
            if (strip.text)
            {
                if (!samePlate)
                {
                    const PanelImage face = victoryPortraitForCharacter(strip.character, strip.faces);
                    g.quest.plate = renderVictoryStrip(*strip.text, face, w, h, pictureAspect());
                }
                // Native uses vertex alpha, so only PCSX2 needs a faded copy.
                image = g.pcsx2 ? fadedPlate(g.quest.plate, strip.opacity) : g.quest.plate;
            }
            else
            {
                if (seal && msg.serial != g.quest.serial)
                    std::fprintf(stderr, "[achievements] card: %s - %s\n", msg.title.c_str(), msg.body.c_str());
                g.quest.plate = {};
                image = renderQuestCard(seal ? QuestCard::Achievement : msg.note ? QuestCard::Note : msg.lastChance ? QuestCard::LastChance : QuestCard::Available,
                                        msg.title, msg.body, w, h, cappedPictureAspect());
            }
            g.quest.serial = strip.text ? 0u : msg.serial;
            g.quest.strip = strip;
            g.quest.w = w;
            g.quest.h = h;
            if (g.pcsx2)
            {
                if (image.width && image.rgba)
                    GSPcsx2Backend::PanelShow(image.rgba->data(), image.width, image.height, static_cast<int32_t>(image.x),
                                              static_cast<int32_t>(image.y), 0u);
                else
                    GSPcsx2Backend::PanelShow(nullptr, 0u, 0u, 0, 0, 0u);
                return;
            }
            // the save icon moves under a card while both are up (ps2_save_icon.h; PCSX2 GS does this on its side)
            const bool card = !strip.text && image.width && image.rgba;
            ps2_save_icon::setNativeClear(card ? image.y + image.height : 0u, image.x, w, h);
            if (!image.width || !image.rgba)
            {
                render::panelSubmit(nullptr);
                return;
            }
            auto list = std::make_shared<render::OverlayList>();
            list->displayWidth = static_cast<float>(w);
            list->displayHeight = static_cast<float>(h);
            if (!strip.text || !samePlate)
                ++g.version;
            const uint32_t tint = strip.text ? 0xFFFFFFFFu - (uint32_t(255 - strip.opacity) << 24) : 0xFFFFFFFFu;
            list->textures.push_back({kQuestId, g.version, image.width, image.height, image.rgba});
            render::OverlayCommand command{};
            command.clip[2] = static_cast<float>(w);
            command.clip[3] = static_cast<float>(h);
            command.texture = kQuestId;
            command.indexCount = 6u;
            const float x0 = static_cast<float>(image.x), y0 = static_cast<float>(image.y);
            const float x1 = x0 + static_cast<float>(image.width), y1 = y0 + static_cast<float>(image.height);
            list->vertices.push_back({x0, y0, 0.0f, 0.0f, tint});
            list->vertices.push_back({x1, y0, 1.0f, 0.0f, tint});
            list->vertices.push_back({x1, y1, 1.0f, 1.0f, tint});
            list->vertices.push_back({x0, y1, 0.0f, 1.0f, tint});
            for (const uint16_t i : {0, 1, 2, 0, 2, 3})
                list->indices.push_back(i);
            list->commands.push_back(command);
            if (!render::overlayValid(*list))
            {
                render::panelSubmit(nullptr);
                return;
            }
            render::panelSubmit(std::move(list));
        }

        void tipHide()
        {
            if (!g.tip.on)
                return;
            if (g.pcsx2)
                GSPcsx2Backend::PanelShow(nullptr, 0u, 0u, 0, 0, 0u);
            else
            {
                render::panelSubmit(nullptr);
                render::panelSet(false);
            }
            g.tip = {};
        }

        // The tip card while a save loads. True: the overlay is the card's.
        bool tipFrame()
        {
            uint32_t w = 0, h = 0;
            const bool ready = g.tip.on && (g.pcsx2 ? GSPcsx2Backend::PanelArea(w, h) : render::panelArea(w, h)) && w && h;
            const load_tips::Ui ui = load_tips::frame(ready);
            if (!ui.loading || g.skip.show != cutscene_skip::Show::None || g.skip.on || !(g.native || (g.pcsx2 && GSPcsx2Backend::PanelSupported())))
            {
                tipHide();
                return false;
            }
            if (!g.tip.on)
            {
                questHide();
                if (!g.pcsx2)
                    render::panelSet(true); // the presents report the area from now on
                g.tip.on = true;
            }
            if (!ready)
            {
                static Clock::time_point asked{};
                if (const Clock::time_point now = Clock::now(); ui.still && now - asked > kRepresentEvery)
                {
                    asked = now;
                    represent(now); // a present tells the size, and the game makes none now
                }
                return true;
            }
            const uint8_t opacity = ui.tip < 0 ? uint8_t(0) : static_cast<uint8_t>(std::lround(std::clamp(ui.opacity, 0.0f, 1.0f) * 255.0f));
            const bool same = ui.tip == g.tip.tip && w == g.tip.w && h == g.tip.h;
            const Clock::time_point now = Clock::now();
            const bool turn = opacity && now - g.tip.turnedAt >= (ui.still ? kRepresentEvery : kNoticeIconEvery);
            if (same && opacity == g.tip.opacity && !turn)
                return true;
            if (!same)
            {
                const auto *tip = ui.tip >= 0 ? &load_tips::tip(ui.tip) : nullptr;
                g.tip.icon = {};
                g.tip.plate = tip ? renderTip(tip->title, tip->body, w, h, g.tip.icon, cappedPictureAspect()) : PanelImage{};
                g.tip.tip = ui.tip;
                g.tip.w = w;
                g.tip.h = h;
                g.tip.plateVersion = ++g.version;
            }
            g.tip.opacity = opacity;
            g.tip.turnedAt = now;
            const PanelImage &plate = g.tip.plate;
            const PanelImage tile = opacity ? noticeIconTile(plate, g.tip.icon, std::chrono::duration<double>(now - g.iconClock).count(), false)
                                            : PanelImage{};
            std::shared_ptr<render::OverlayList> list;
            if (g.pcsx2)
            {
                const PanelImage image = opacity ? fadedPlate(withTile(plate, tile), opacity) : PanelImage{};
                if (image.rgba)
                    GSPcsx2Backend::PanelShow(image.rgba->data(), image.width, image.height, static_cast<int32_t>(image.x),
                                              static_cast<int32_t>(image.y), 0u);
                else
                    GSPcsx2Backend::PanelShow(nullptr, 0u, 0u, 0, 0, 0u);
            }
            else if (opacity && plate.rgba)
            {
                list = std::make_shared<render::OverlayList>();
                list->displayWidth = static_cast<float>(w);
                list->displayHeight = static_cast<float>(h);
                const uint32_t tint = 0x00FFFFFFu | uint32_t(opacity) << 24;
                const auto quad = [&](uint64_t id, uint64_t version, const PanelImage &image)
                {
                    list->textures.push_back({id, version, image.width, image.height, image.rgba});
                    render::OverlayCommand command{};
                    command.clip[2] = static_cast<float>(w);
                    command.clip[3] = static_cast<float>(h);
                    command.texture = id;
                    command.indexOffset = static_cast<uint32_t>(list->indices.size());
                    command.vertexOffset = static_cast<uint32_t>(list->vertices.size());
                    command.indexCount = 6u;
                    const float x0 = static_cast<float>(image.x), y0 = static_cast<float>(image.y);
                    const float x1 = x0 + static_cast<float>(image.width), y1 = y0 + static_cast<float>(image.height);
                    list->vertices.push_back({x0, y0, 0.0f, 0.0f, tint});
                    list->vertices.push_back({x1, y0, 1.0f, 0.0f, tint});
                    list->vertices.push_back({x1, y1, 1.0f, 1.0f, tint});
                    list->vertices.push_back({x0, y1, 0.0f, 1.0f, tint});
                    for (const uint16_t i : {0, 1, 2, 0, 2, 3})
                        list->indices.push_back(i);
                    list->commands.push_back(command);
                };
                quad(kTipId, g.tip.plateVersion, plate);
                if (tile.rgba)
                    quad(kNoticeIconId, ++g.version, tile);
                if (!render::overlayValid(*list))
                    list.reset();
            }
            if (!g.pcsx2)
                render::panelSubmit(std::move(list));
            if (ui.still)
                represent(now); // the map is read and the game draws nothing: its last picture again, with the card
            return true;
        }

        void lostHide()
        {
            if (!g.lost.on)
                return;
            g.lost = {};
            if (g.pcsx2)
                GSPcsx2Backend::PanelShow(nullptr, 0u, 0u, 0, 0, 0u);
            else
            {
                render::panelSubmit(nullptr);
                render::panelSet(false);
            }
        }

        // "Battle lost" over the scene of the lost fight. True: the overlay is the card's.
        bool lostFrame()
        {
            const battle_retry::Ui ui = battle_retry::frame(g.native || (g.pcsx2 && GSPcsx2Backend::PanelSupported()));
            if (!ui.open)
            {
                lostHide();
                return false;
            }
            if (!g.lost.on)
            {
                if (g.skip.show != cutscene_skip::Show::None || g.skip.on)
                    skipHide();
                tipHide();
                questHide();
                if (!g.pcsx2)
                    render::panelSet(true); // the presents report the area from now on
                g.lost.on = true;
            }
            uint32_t w = 0, h = 0;
            if (!(g.pcsx2 ? GSPcsx2Backend::PanelArea(w, h) : render::panelArea(w, h)) || !w || !h)
                return true;
            if (ui.selected == g.lost.selected && w == g.lost.w && h == g.lost.h)
                return true;
            g.lost.selected = ui.selected;
            g.lost.w = w;
            g.lost.h = h;
            show(renderChoice({"Battle lost", {"Retry", "Load Game", "Title Screen"}, ui.selected}, w, h), w, h);
            return true;
        }

        void smallMapHide()
        {
            if (!g.small.on)
                return;
            render::mapSet(false);
            g.small.on = g.small.shown = false;
        }

        // The small map in the corner of towns and dungeons, under the cards. Native renderer only: PCSX2's GS takes one picture
        // made on the CPU, too slow for a map that turns with the camera.
        void smallMapFrame()
        {
            if (const bool on = options::on(options::SmallMap); g.native && on != area_map::on())
                area_map::setLive(on); // the row in the game's Config
            if (!g.native || !area_map::on())
            {
                smallMapHide();
                return;
            }
            if (!g.small.on)
            {
                render::mapSet(true); // the presents report the area from now on
                g.small.on = true;
            }
            uint32_t w = 0, h = 0;
            const bool sized = render::mapArea(w, h);
            const RingPlace place = sized ? ringPlace(w, h, cappedPictureAspect()) : RingPlace{};
            const bool free = !place.empty() && !g.lost.on && !g.tip.on && !g.skip.on && g.skip.show == cutscene_skip::Show::None;
            const area_map::View &view = area_map::frame(free, place.radius);
            if (view.opacity <= 0.0f)
            {
                if (g.small.shown)
                {
                    render::mapSubmit(nullptr);
                    g.small.shown = false;
                }
                return;
            }
            if (g.small.sheet.unit != place.unit)
            {
                g.small.sheet = makeSignSheet(place.unit);
                ++g.small.sheetVersion;
            }
            if (!g.white)
                g.white = std::make_shared<const std::vector<uint8_t>>(16u, uint8_t(255));
            render::mapSubmit(ringList(view, place, g.small.sheet, {kPlanId, kSignsId, kWhiteId, g.small.sheetVersion, g.white}, w, h));
            g.small.shown = true;
        }

        // Panel closed: the card of a lost fight, the skip pill, then the card of a save that loads, then a victory, side-quest or achievement card.
        void cardFrame()
        {
            achievements::frame();
            if (lostFrame())
                return;
            const bool pillBefore = g.skip.show != cutscene_skip::Show::None || g.skip.on;
            if (!pillBefore && cutscene_skip::ui().show != cutscene_skip::Show::None)
                questHide(); // the pill takes the overlay
            skipFrame();
            if (tipFrame())
                return;
            const auto strip = battle_subs::victoryStrip();
            if (strip.text || g.quest.strip.text || g.questTab || achievements::enabled())
                questFrame(strip);
        }
        void closedFrame()
        {
            cardFrame();
            const auto start = std::chrono::steady_clock::now();
            smallMapFrame();
            area_map::took(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count());
        }

        PanelResult tick(const PanelInput &in, bool fpsVisible)
        {
            if (g.panelOff)
            {
                g.questTab = side_quests::available();
                closedFrame();
                return PanelResult{};
            }
            PanelResult result;
            const Clock::time_point now = Clock::now();
            if (g.fps != fpsVisible)
            {
                g.fps = fpsVisible;
                g.dirty = true;
            }
            // Read back the host transition before processing even a close. F11 alone never edits the file.
            if (g.modeRequest >= 0)
            {
                if (g.modeRequest == int(in.borderless))
                    g.value[RowMode] = g.modeRequest;
                g.modeRequest = -1;
            }
            if (g.borderless != in.borderless)
            {
                g.borderless = in.borderless;
                g.dirty = true;
            }
            followPads();
            if (!g.open)
                g.questTab = side_quests::available(); // installed after the panel
            if (g.noticePending && g_noticeDropped.load(std::memory_order_acquire))
                g.noticePending = false;
            if (!g.open && g.noticePending && now >= g.noticeAt)
            {
                if (g.native || (g.pcsx2 && GSPcsx2Backend::PanelSupported()))
                    openNotice();
                else if (now - g.noticeAt > std::chrono::seconds(30))
                {
                    g.noticePending = false;
                    std::fprintf(stderr, "[autosave] notice needs the native renderer or PCSX2 GS with the panel: not shown\n");
                }
            }
            if (g.open && g.notice)
            {
                const bool seen = g.noticeDrawnAt != Clock::time_point{};
                if (!seen && now - g.openedAt > kNoticeUnseenGiveUp)
                {
                    std::fprintf(stderr, "[autosave] notice had no picture for %lld s: closed\n",
                                 static_cast<long long>(std::chrono::duration_cast<std::chrono::seconds>(kNoticeUnseenGiveUp).count()));
                    closeNotice(false);
                    // play-hang-1221: no retry this start (each try holds the game 10 s for nothing); still pending at the next
                    // start (nothing is written: the notice is per start).
                    if (!g.noticeGaveUp)
                        std::fprintf(stderr, "[autosave] notice not shown this start: shown next start\n");
                    g.noticeGaveUp = true;
                    g.noticePending = false;
                    return result;
                }
                // OK: any confirm (Cross / Enter); nothing else closes it. Only a press that starts kNoticeSeen after the
                // card's first picture counts (pressed = went down since the last tick), so a button mashed through the boot
                // or held as the card opens never closes it unseen: release, press again.
                if (seen && now - g.noticeDrawnAt >= kNoticeSeen && (in.pressed & hb::kAccept) != 0u)
                {
                    closeNotice(true);
                    return result;
                }
                if (seen && !g.start.autosaveSlotTaken && now - g.noticeDrawnAt >= kNoticeAutoClose)
                {
                    closeNotice(true, true);
                    return result;
                }
                if (now >= g.iconAt && g.cardW != 0u && g.noticeIcon.size > 0.0f)
                {
                    g.dirty = true; // the save icon moves
                    g.iconAt = now + kNoticeIconEvery;
                }
            }
            else if (!g.open)
            {
                if (!(in.pressed & hb::kKey) && !in.combo)
                {
                    closedFrame();
                    return result;
                }
                if (!g.native && !(g.pcsx2 && GSPcsx2Backend::PanelSupported()))
                {
                    static bool said = false;
                    if (!said)
                        std::fprintf(stderr, "[panel] the settings panel needs the native renderer or a PCSX2 GS library with the panel "
                                             "(renderer %s)\n", g.start.renderer.c_str());
                    said = true;
                    return result;
                }
                openPanel(in.pressed & hb::kKey ? "F1" : "SELECT + START");
            }
            else if (g.binds.waiting)
            {
                if (waitTick(in, now)) // the panel's own keys do nothing here
                {
                    closePanel();
                    return result;
                }
            }
            else
            {
                if (g.tab == TabControls)
                    bindsPads();
                if ((in.pressed & (hb::kBack | hb::kKey)) != 0u)
                {
                    closePanel();
                    return result; // closed: the runtime keeps the pads blocked until every key is let go
                }
                // Issue 49: no picture of the panel has reached the screen yet (a frozen game never brings one). The player cannot see
                // the rows, so a press changes nothing (right on the first row used to save FrameRate=120).
                if (g.noticeDrawnAt == Clock::time_point{})
                    return finishTick(result, now);
                bool changed = false;
                // the focus runs -1 (the tab strip) .. the tab's last row; the Side quests tab: the Show, Story and List rows and
                // the list's entries (the list scrolls with the focus)
                const int rows = g.tab == TabAudio  ? panel_live::kAudioCount
                                 : g.tab == TabGame ? panel_live::kGameShownCount
                                 : g.tab == TabQuests ? questRows()
                                 : g.tab == TabControls ? BindsFirst + static_cast<int>(panel_binds::kActions.size())
                                                      : static_cast<int>(settingsRows(g.tab).size());
                const int first = -1, span = rows - first;
                if (step(in, hb::kUp, now))
                {
                    g.selected = (g.selected - first + span - 1) % span + first;
                    changed = true;
                }
                if (step(in, hb::kDown, now))
                {
                    g.selected = (g.selected - first + 1) % span + first;
                    changed = true;
                }
                if (changed && g.tab == TabControls)
                {
                    g.binds.text.clear();
                    g.binds.confirmReset = g.binds.noPad = g.binds.saved = false;
                }
                int delta = 0;
                if (step(in, hb::kLeft, now))
                    delta = -1;
                if (step(in, hb::kRight, now))
                    delta = 1;
                if (g.selected < 0 || (g.tab != TabScreen && g.tab != TabGraphics))
                {
                    if (g.selected < 0)
                    {
                        const int next = tabAt(std::clamp(tabIndex(g.tab) + delta, 0, tabCount() - 1));
                        if (next != g.tab)
                        {
                            g.tab = next;
                            g.questScroll = 0;
                            changed = true;
                        }
                    }
                    else if (g.tab == TabControls)
                        changed = bindsStep(in, delta, now) || changed;
                    else if (g.tab == TabAudio)
                    {
                        const int i = g.selected;
                        const int next = panel_live::volumeStep(g.audio[i], delta);
                        if (delta && next != g.audio[i])
                        {
                            g.audio[i] = next;
                            applyAudio(i); // live; saved on close
                            changed = true;
                        }
                    }
                    else if (g.tab == TabGame && panel_live::gameItemOfRow(g.selected) >= 0)
                    {
                        const int i = panel_live::gameItemOfRow(g.selected);
                        const int count = panel_live::gameChoices(i);
                        const int next = delta ? std::clamp(g.game[i] + delta, 0, count - 1)
                                         : (in.pressed & hb::kAccept) ? (g.game[i] + 1) % count
                                                                      : g.game[i];
                        if (next != g.game[i] && !*gameBlocked(i))
                        {
                            g.game[i] = next;
                            applyGame(i); // live or next start; saved on close
                            changed = true;
                        }
                    }
                    else if (g.selected == 0 && g.tab == TabQuests)
                    {
                        const int next = delta ? std::clamp(g.questMode + delta, 0, 2)
                                         : (in.pressed & hb::kAccept) ? (g.questMode + 1) % 3 // x steps through, round
                                                                      : g.questMode;
                        if (next != g.questMode)
                        {
                            g.questMode = next;
                            side_quests::setMode(static_cast<side_quests::Mode>(g.questMode)); // live; saved on close
                            changed = true;
                        }
                    }
                    else if (g.selected == 1 && g.tab == TabQuests && storyRows() != 0)
                    {
                        const bool next = delta ? delta > 0 : (in.pressed & hb::kAccept) ? !g.storyOn : g.storyOn;
                        if (next != g.storyOn)
                        {
                            g.storyOn = next;
                            sq_map_marks::setStory(next); // live; saved on close
                            changed = true;
                        }
                    }
                    else if (g.selected == questHead() - 1 && g.tab == TabQuests && questList())
                    {
                        const int next = delta ? std::clamp(g.questView + delta, 0, 2)
                                         : (in.pressed & hb::kAccept) ? (g.questView + 1) % 3
                                                                      : g.questView;
                        changed = changed || next != g.questView;
                        g.questView = next;
                    }
                    g.dirty = g.dirty || changed;
                    return finishTick(result, now);
                }
                const Setting &setting = settingsRows(g.tab)[static_cast<size_t>(g.selected)];
                const Row r = setting.id;
                const int count = static_cast<int>(g.choices[r].size());
                if ((in.pressed & hb::kAccept) && !delta && setting.toggle)
                    delta = 1;
                if (delta && !*disabledNote(setting))
                {
                    const int current = displayedValue(r);
                    const int next = setting.toggle ? 1 - current : std::clamp(current + delta, 0, count - 1);
                    if (next != current)
                    {
                        if (r == RowMode)
                            result.borderless = g.modeRequest = next;
                        else
                        {
                            g.value[r] = next;
                            applyLive(r, result);
                        }
                        changed = true;
                    }
                }
                g.dirty = g.dirty || changed;
            }

            return finishTick(result, now);
        }
    }

    void dropAutosaveNotice()
    {
        if (!g_noticeDropped.exchange(true, std::memory_order_acq_rel))
            std::fprintf(stderr, "[autosave] autosaves are not available in this run: no notice\n");
    }

    void install(const Start &start)
    {
        const char *off = std::getenv("PS2X_PORT_PANEL");
        g.start = start;
        g.native = start.renderer == "native-vk" || start.renderer == "native-dx12";
        g.pcsx2 = start.renderer == "pcsx2";
        g.noticePending = start.autosaveNotice;
        g.noticeAt = Clock::now() + std::chrono::seconds(3);
        hb::setPanelTick(&tick);
        if (off && *off == '0')
        {
            g.panelOff = true; // the tick still draws the cutscene skip's pill
            return;
        }
        if (!start.envPad)
            g.binds.file = readPad(); // what this run started with
        std::fprintf(stderr, "[panel] ready (F1 / SELECT + START held 1 s): renderer %s, frame rate %u (auto %u), sharp %s, "
                             "texture upscaling %s, look %s\n",
                     start.renderer.c_str(), start.frameRate, start.autoFrameRate, start.sharp ? "on" : "off",
                     start.texUpscale.empty() ? "off" : start.texUpscale.c_str(),
                     start.theme == "abyss" || start.theme == "score" ? start.theme.c_str() : "plain");
    }
}
