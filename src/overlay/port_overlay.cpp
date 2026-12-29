#include "port_overlay.h"

#include "panel_binds.h"
#include "panel_live.h"
#include "panel_raster.h"
#include "ps2_save_icon.h"

#include "../../launcher/config.h"
#include "../autosave.h"
#include "../autosave_card.h"
#include "../battle_subs.h"
#include "../cutscene_skip.h"
#include "../l2_switch.h"
#include "../title_menu.h"
#include "../achievements_card.h"
#include "../recomp_launcher.h"
#include "../side_quests.h"
#include "../sq_map_marks.h"
#include "../render/live_knobs.h"
#include "../render/native_present.h"
#include "../render/render_device.h"
#include "runtime/gs/gs_backend.h"
#include "runtime/gs/gs_live_backend.h"
#include "runtime/gs/gs_pcsx2_backend.h"
#include "runtime/gs/gs_threaded_backend.h"
#include "runtime/ps2_button_icons.h"
#include "runtime/ps2_hold.h"
#include "runtime/ps2_input_options.h"
#include "ps2x/iop/audio_volume.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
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
        constexpr uint64_t kSkipId = (uint64_t(1) << 63) | 0x50414E03u;   // the cutscene skip's pill
        constexpr uint64_t kQuestId = (uint64_t(1) << 63) | 0x50414E04u;  // the side-quest card (sq-markers-070)
        constexpr uint32_t kCoverColor = 0xFF000000u; // the screen while a cutscene skip runs: black (alpha top byte)
        constexpr uint32_t kDimColor = 0x73000000u; // black at 45 % (alpha in the top byte)
        constexpr auto kBindWait = std::chrono::seconds(8);          // the Controls tab: an awaited press that does not come

        enum Row : int
        {
            RowFrameRate,
            RowTexUpscale,
            RowSharp,
            RowFps,
            RowScale,
            RowWidescreen,
            RowRenderer,
            RowCount
        };

        enum Tab
        {
            TabDisplay = 0,
            TabAudio,
            TabGame,
            TabQuests, // only with g.questTab
            TabControls
        };

        struct Choice
        {
            std::string label, value; // what the pill says, what toa.ini gets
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
            // the ini's values as the panel shows them (loaded at open), and what the file had then
            config::Sections ini;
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
            // the side-quest card (toast / area note), shown while the panel is closed and no skip pill is up
            struct Quest
            {
                bool on = false;     // native: panelSet(true) by the card
                uint32_t serial = 0; // the message drawn (0: none)
                uint32_t w = 0, h = 0;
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

            const std::string autoLabel = g.start.autoFrameRate > 60u ? "Auto " + std::to_string(g.start.autoFrameRate) : "Auto";
            g.choices[RowFrameRate] = {{autoLabel, "auto"}, {"60", "60"}, {"120", "120"}};
            g.value[RowFrameRate] = pick(g.choices[RowFrameRate], valueOr(g.ini, "Display", "FrameRate", "auto"), "auto");

            g.choices[RowTexUpscale] = {{"Off", "off"}, {"xBRZ", "xbrz2"}, {"Hybrid", "hybrid2"}};
#if !defined(__APPLE__)
            g.choices[RowTexUpscale].push_back({"AI", "esrgan"}); // the launcher's rule: not on macOS
#endif
            const int texIni = indexOf(g.choices[RowTexUpscale], valueOr(g.ini, "Display", "NativeTexUpscale", "off"));
            g.value[RowTexUpscale] = texIni < 0 ? 0 : texIni;
            if (g.texApplied < 0)
            {
                const int running = indexOf(g.choices[RowTexUpscale], g.start.texUpscale.empty() ? "off" : g.start.texUpscale);
                g.texApplied = running < 0 ? 0 : running;
            }

            g.choices[RowSharp] = {{"Off", "0"}, {"On", "1"}};
            g.value[RowSharp] = std::strcmp(valueOr(g.ini, "Display", "NativePresentSharp", "1"), "0") == 0 ? 0 : 1;
            if (const int live = render::live::presentSharp.load(std::memory_order_relaxed); live >= 0)
                g.value[RowSharp] = live; // the panel's own switch this run

            g.choices[RowFps] = {{"Off", "0"}, {"On", "1"}};
            g.value[RowFps] = g.fps ? 1 : 0;

            g.choices[RowScale] = {{"Auto", "auto"}, {"1\xC3\x97", "1"}, {"2\xC3\x97", "2"}, {"3\xC3\x97", "3"}, {"4\xC3\x97", "4"}};
            const std::string scale = valueOr(g.ini, "Display", "Scale", "auto");
            g.value[RowScale] = pick(g.choices[RowScale], scale, scale + "\xC3\x97");

            const std::string ws = valueOr(g.ini, "Display", "Widescreen", "off");
            g.choices[RowWidescreen] = {{"Off", "off"}, {"16:9", "16:9"}, {"21:9", "21:9"}, {"3440x1440", "43:18"}, {"32:9", "32:9"}};
#if defined(TOA_REGION_JP) && TOA_REGION_JP
            g.value[RowWidescreen] = std::max(0, indexOf(g.choices[RowWidescreen], ws));
#else
            g.value[RowWidescreen] = pick(g.choices[RowWidescreen], ws, ws);
#endif

#if defined(__APPLE__)
            g.choices[RowRenderer] = {{"Native Vulkan", "native-vk"}};
#else
            g.choices[RowRenderer] = {{"Native Vulkan", "native-vk"}, {"PCSX2 GS", "pcsx2"}};
#endif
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

            std::copy(std::begin(g.value), std::end(g.value), std::begin(g.loaded));
        }

        bool show(const PanelImage &image, uint32_t areaW, uint32_t areaH);

        PanelModel settingsModel();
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
            std::vector<std::string> t = {"Display", "Audio", "Game"};
            if (g.questTab)
                t.push_back("Side quests");
            t.push_back("Controls");
            return t;
        }
        int tabCount() { return g.questTab ? 5 : 4; }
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

        // Enter / A, left and right on the Controls tab's rows (0 = Undo and Reset to default, then the actions).
        bool bindsStep(const PanelInput &in, int delta, Clock::time_point now)
        {
            auto &b = g.binds;
            const bool accept = (in.pressed & hb::kAccept) != 0u;
            int &at = g.selected == 0 ? b.chip : b.cell;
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
            if (g.selected > 0)
                startWait(static_cast<size_t>(g.selected - 1), now);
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
            PanelRow head;
            head.look = PanelRow::Look::BindHead;
            head.options = {"Undo", "Reset to default"};
            head.value = b.chip;
            head.unset = g.start.envPad ? 3 : b.undo.empty() ? 1 : 0;
            m.rows.push_back(head);
            m.info = g.start.envPad ? "Set by the environment for this run."
                                    : "Enter or A, then press the new button. A change counts at once and shows in the launcher too.";
            const int total = static_cast<int>(pb::kActions.size());
            const int shown = std::clamp(panelListRowsFit(m, bottom), 3, total);
            const int sel = std::clamp(g.selected, -1, total), entry = sel - 1;
            if (entry >= 0)
                g.binds.scroll = std::clamp(b.scroll, entry + 1 - shown, entry);
            else
                g.binds.scroll = 0;
            g.binds.scroll = std::clamp(b.scroll, 0, total - shown);
            m.list.listFirst = 1;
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
                                         : std::string("Press the ") + (b.cell == pb::Pad ? "gamepad button" : "key") + " for " +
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
            PanelModel settings = settingsModel(), audio = audioModel(), game = gameModel();
            float bottom = std::max({panelRowsBottom(settings), panelRowsBottom(audio), panelRowsBottom(game)});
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
                                                               : settings;
            m.minRowsBottom = bottom;
            m.look = g.start.theme == "abyss" ? PanelLook::Abyss : g.start.theme == "score" ? PanelLook::Score : PanelLook::Plain;
            return std::move(m);
        }

        PanelModel settingsModel()
        {
            PanelModel m;
            m.tabs = tabNames();
            m.tab = TabDisplay;
            m.rows.resize(RowCount);
            const auto fill = [&](int r, const char *label, const char *hint, bool toggle)
            {
                PanelRow &row = m.rows[static_cast<size_t>(r)];
                row.label = label;
                row.hint = hint;
                row.toggle = toggle;
                row.value = g.value[r];
                if (!toggle)
                    for (const Choice &c : g.choices[r])
                        row.options.push_back(c.label);
            };
            fill(RowFrameRate, "Frame rate", "In-between frames on a fast monitor", false);
            fill(RowTexUpscale, "Texture upscaling", "Sharper textures, applied on close", false);
            fill(RowSharp, "Sharp scaling", "", true);
            fill(RowFps, "Frame rate counter", "", true);
            fill(RowScale, "Internal resolution", "", false);
            fill(RowWidescreen, "Widescreen", "Wider view to the sides", false);
            fill(RowRenderer, "Renderer", "", false);
            // Frame rate: live above 60; across 60 <-> above 60 the start-time group changes, so it waits for the next start.
            const uint32_t picked = rateOf(g.choices[RowFrameRate][static_cast<size_t>(g.value[RowFrameRate])].value);
            m.rows[RowFrameRate].nextStart = g.pcsx2 ? picked != g.start.frameRate : (picked > 60u) != (g.start.frameRate > 60u);
            m.rows[RowTexUpscale].nextStart = g.value[RowTexUpscale] != g.texApplied && !texLive(g.value[RowTexUpscale]);
            m.rows[RowScale].nextStart = true;
            m.rows[RowWidescreen].nextStart = true;
            m.rows[RowRenderer].nextStart = true;
            if (g.pcsx2)
            {
                // PCSX2 GS: its own texture filtering and present pass (the launcher's PCSX2 options)
                m.rows[RowTexUpscale].disabled = true;
                m.rows[RowTexUpscale].note = "Native renderer only";
                m.rows[RowSharp].disabled = true;
                m.rows[RowSharp].note = "Native renderer only";
            }
            if (g.start.renderer == "native-dx12")
            {
                m.rows[RowTexUpscale].disabled = true;
                m.rows[RowTexUpscale].note = "Vulkan only";
                m.rows[RowSharp].disabled = true;
                m.rows[RowSharp].note = "Vulkan only";
            }
            const auto envNote = [&](int r, bool env)
            {
                if (env && m.rows[static_cast<size_t>(r)].note.empty())
                    m.rows[static_cast<size_t>(r)].note = "Set by the environment for this run";
            };
            envNote(RowFrameRate, g.start.envFrameRate);
            envNote(RowTexUpscale, g.start.envTexUpscale);
            envNote(RowSharp, g.start.envSharp);
            envNote(RowFps, g.start.envFps);
            envNote(RowScale, g.start.envScale);
            envNote(RowWidescreen, g.start.envWidescreen);
            envNote(RowRenderer, g.start.envRenderer);
            m.dividerBefore = RowScale;
            m.selected = g.selected;
            m.status = g.status;
            return m;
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
            if (g.notice)
            {
                NoticeModel m;
                if (g.start.autosaveSlotTaken)
                    m.title = "Autosave is off";
                m.body = g.start.autosaveSlotTaken ? kTakenBody : g.start.autosaveIcon ? kNoticeBody : kNoIconBody;
                m.icon = !g.start.autosaveSlotTaken && g.start.autosaveIcon;
                const double seconds = std::chrono::duration<double>(Clock::now() - g.iconClock).count();
                if (areaW != g.cardW || areaH != g.cardH)
                {
                    g.noticeCard = renderNotice(m, areaW, areaH, g.noticeIcon);
                    g.cardW = areaW;
                    g.cardH = areaH;
                }
                return show(drawNoticeIcon(g.noticeCard, g.noticeIcon, seconds), areaW, areaH);
            }
            return show(renderPanel(model(), areaW, areaH), areaW, areaH);
        }

        bool show(const PanelImage &image, uint32_t areaW, uint32_t areaH)
        {
            if (g.pcsx2)
            {
                if (image.width && image.rgba)
                    GSPcsx2Backend::PanelShow(image.rgba->data(), image.width, image.height, static_cast<int32_t>(image.x),
                                              static_cast<int32_t>(image.y), kDimColor);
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
            list->textures.push_back({kPanelId, ++g.version, image.width, image.height, image.rgba});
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
            quad(kWhiteId, 0.0f, 0.0f, static_cast<float>(areaW), static_cast<float>(areaH), 0.5f, 0.5f, 0.5f, 0.5f, kDimColor);
            const float x = static_cast<float>(image.x), y = static_cast<float>(image.y);
            quad(kPanelId, x, y, x + static_cast<float>(image.width), y + static_cast<float>(image.height), 0.0f, 0.0f, 1.0f, 1.0f,
                 0xFFFFFFFFu);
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
                break; // texture upscaling at close; scale, widescreen and renderer at the next start
            }
        }

        void openNotice()
        {
            g.open = true;
            g.notice = true;
            g.dirty = true;
            g.skip = {}; // the notice takes the overlay; the skip pill is drawn again after it closes
            questHide();
            ps2_save_icon::setNativeClear(0, 0, 0, 0);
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
            g.skip = {}; // the panel takes the overlay; the pill is drawn again after it closes
            ps2_save_icon::setNativeClear(0, 0, 0, 0);
            questHide();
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
            // texture upscaling: on the GS thread while the EE is still held (nothing of the game's runs meanwhile)
            // Texture upscaling: on the GS thread in front of the game's next GS work (the EE may not be parked yet when
            // the panel closes during "Pausing...", so nothing here waits for the GS thread).
            const int tex = g.value[RowTexUpscale];
            if (tex != g.loaded[RowTexUpscale] && tex != g.texApplied && texLive(tex)) // changed here, and live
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
            static const char *const kKeys[RowCount] = {"FrameRate", "NativeTexUpscale", "NativePresentSharp", "FpsCounter", "Scale",
                                                        "Widescreen", "Renderer"};
            std::vector<config::Update> updates;
            for (int r = 0; r < RowCount; ++r)
                if (g.value[r] != g.loaded[r])
                    updates.push_back({"Display", kKeys[r], g.choices[r][static_cast<size_t>(g.value[r])].value});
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
            ps2_save_icon::setNativeClear(0, 0, 0, 0);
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
            const PanelImage image = renderSkipRing(static_cast<float>(step) / 100.0f, cover, w, h, glyph);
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
            // the save icon moves above the plate while both are up (ps2_save_icon.h; PCSX2 GS does this on its side)
            if (image.width && image.rgba)
                ps2_save_icon::setNativeClear(image.y, image.x + image.width, w, h);
            else
                ps2_save_icon::setNativeClear(0, 0, 0, 0);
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
            if (!g.quest.on && g.quest.serial == 0u)
                return;
            if (g.pcsx2)
                GSPcsx2Backend::PanelShow(nullptr, 0u, 0u, 0, 0, 0u);
            else if (g.quest.on)
            {
                render::panelSubmit(nullptr);
                render::panelSet(false);
            }
            g.quest = {};
        }

        // The side-quest card, or the one of an achievement (main thread, panel closed, no skip pill): drawn again only when
        // the message or the area changes; it shows only while the player walks freely, never in battle, cutscene or menu.
        void questFrame()
        {
            const bool quests = g.questTab && side_quests::mode() != side_quests::Mode::Off;
            if (quests)
                side_quests::frame();
            if (g.skip.show != cutscene_skip::Show::None || g.skip.on)
            {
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
                g.earned.step(side_quests::walking(), msg.serial != 0u, seconds);
                if (achievements::Cards::Card card = g.earned.card(); card.serial != 0u)
                {
                    msg.title = std::move(card.title);
                    msg.body = std::move(card.body);
                    msg.serial = card.serial | 0x80000000u; // apart from the side quests' own
                    seal = true;
                }
            }
            if (msg.serial == 0u)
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
            if (msg.serial == g.quest.serial && w == g.quest.w && h == g.quest.h)
                return;
            if (seal && msg.serial != g.quest.serial)
                std::fprintf(stderr, "[achievements] card: %s - %s\n", msg.title.c_str(), msg.body.c_str());
            g.quest.serial = msg.serial;
            g.quest.w = w;
            g.quest.h = h;
            const PanelImage image = renderQuestCard(seal ? QuestCard::Achievement : msg.note ? QuestCard::Note : msg.lastChance ? QuestCard::LastChance : QuestCard::Available,
                                                     msg.title, msg.body, w, h);
            if (g.pcsx2)
            {
                if (image.width && image.rgba)
                    GSPcsx2Backend::PanelShow(image.rgba->data(), image.width, image.height, static_cast<int32_t>(image.x),
                                              static_cast<int32_t>(image.y), 0u);
                else
                    GSPcsx2Backend::PanelShow(nullptr, 0u, 0u, 0, 0, 0u);
                return;
            }
            if (!image.width || !image.rgba)
            {
                render::panelSubmit(nullptr);
                return;
            }
            auto list = std::make_shared<render::OverlayList>();
            list->displayWidth = static_cast<float>(w);
            list->displayHeight = static_cast<float>(h);
            list->textures.push_back({kQuestId, ++g.version, image.width, image.height, image.rgba});
            render::OverlayCommand command{};
            command.clip[2] = static_cast<float>(w);
            command.clip[3] = static_cast<float>(h);
            command.texture = kQuestId;
            command.indexCount = 6u;
            const float x0 = static_cast<float>(image.x), y0 = static_cast<float>(image.y);
            const float x1 = x0 + static_cast<float>(image.width), y1 = y0 + static_cast<float>(image.height);
            list->vertices.push_back({x0, y0, 0.0f, 0.0f, 0xFFFFFFFFu});
            list->vertices.push_back({x1, y0, 1.0f, 0.0f, 0xFFFFFFFFu});
            list->vertices.push_back({x1, y1, 1.0f, 1.0f, 0xFFFFFFFFu});
            list->vertices.push_back({x0, y1, 0.0f, 1.0f, 0xFFFFFFFFu});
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

        // Panel closed: the skip pill first, then the side-quest or achievement card.
        void closedFrame()
        {
            achievements::frame();
            const bool pillBefore = g.skip.show != cutscene_skip::Show::None || g.skip.on;
            if (!pillBefore && cutscene_skip::ui().show != cutscene_skip::Show::None)
                questHide(); // the pill takes the overlay
            skipFrame();
            if (g.questTab || achievements::enabled())
                questFrame();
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
            g.fps = fpsVisible;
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
                                 : g.tab == TabControls ? 1 + static_cast<int>(panel_binds::kActions.size())
                                                      : RowCount;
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
                if (g.selected < 0 || g.tab != TabDisplay)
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
                const int r = g.selected;
                const bool rowDisabled = (g.pcsx2 || g.start.renderer == "native-dx12") && (r == RowTexUpscale || r == RowSharp);
                const int count = static_cast<int>(g.choices[r].size());
                if ((in.pressed & hb::kAccept) && !delta && count > 0)
                    delta = r == RowSharp || r == RowFps ? 1 : 0; // x toggles a switch
                if (delta && !rowDisabled && count > 0)
                {
                    const bool toggle = r == RowSharp || r == RowFps;
                    const int next = toggle ? (g.value[r] + 1) % 2 : std::clamp(g.value[r] + delta, 0, count - 1);
                    if (next != g.value[r])
                    {
                        g.value[r] = next;
                        applyLive(r, result);
                        changed = true;
                    }
                }
                if (r == RowFps || changed)
                    g.value[RowFps] = g.fps ? 1 : 0;
                if (result.fps >= 0)
                    g.value[RowFps] = result.fps;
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
