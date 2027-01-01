#include "extras_menu.h"

#include "ach_page.h"
#include "bgm_player.h"
#include "extras_label.h"
#include "extras_page.h"
#include "heard_tracks.h"
#include "log_page.h"
#include "skit_player.h"

#include "ps2_error_stop.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_save_state.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

void sub_00369790_0x369790(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // the rows of an open menu entry
void sub_0034C040_0x34c040(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // the pad in those rows
void sub_0034CF50_0x34cf50(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // camp menu: close
void sub_00340910_0x340910(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // open Synopsis
void sub_00340CE0_0x340ce0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // open Sound Test
void sub_003BA4A0_0x3ba4a0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // Sound Test: open
void sub_003BA1F0_0x3ba1f0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // Sound Test: one frame
void sub_003BA890_0x3ba890(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // Sound Test: close

// How it hangs together (SLUS-21386 addresses).
//
// The row: the retail row list knows an entry 6 that no page uses. The game gives it a label (an empty place of its
// picture 53) and ignores its confirm. The Library's list gets that entry at its end, its label becomes our own small
// picture, and its confirm goes the way of Synopsis (entry 7) up to the call that opens the page.
//
// The page: the object of the Sound Test page (manager + 0x109B0), which the game opens from the title screen only. While
// our marker is in it, its open, frame and close are ours; the game's Sound Test is untouched. Three of its windows are
// used as plain windows (sheet, left panel, list) and its cursor as it is. Our own state sits in the fields of a window
// that stays closed (+0x4E0), so a save state carries it.
//
// The game's functions are called from a small coroutine (as in title_menu.cpp): its frame is on the guest stack and its
// return address kResume is a code address without a function table entry of its own, so a call that gives way to the
// scheduler comes back there. A run is a list of steps that is made again from the guest's memory when needed.
namespace toa::extras_menu
{
using namespace page;
namespace
{
    // code we stand in for
    constexpr uint32_t kRows = TOA_A(0x369790u), kRowsPad = TOA_A(0x34C040u), kMainClose = TOA_A(0x34CF50u);
    constexpr uint32_t kOpenSynopsis = TOA_A(0x340910u), kOpenSoundTest = TOA_A(0x340CE0u);
    constexpr uint32_t kOpen = TOA_A(0x3BA4A0u), kFrame = TOA_A(0x3BA1F0u), kClose = TOA_A(0x3BA890u);
    constexpr uint32_t kResume = kFrame + 4u;
    // The coroutine's frame; the large one holds the sprite and text tables of the page's opening.
    constexpr uint32_t kFrameMagic = 0x55525458u, kFrameSize = 0x60u;
    enum FrameField : uint32_t
    {
        kFMagic = 0u, kFKind = 4u, kFStep = 8u, kFRa = 0xCu, kFSerial = 0x10u, kFArg = 0x14u, kFDirty = 0x18u, kFBuffer = 0x1Cu,
        kFSource = 0x20u, kFSound = 0x30u, kFParam = 0x34u, kFResult = 0x38u, kFSkit = 0x3Cu, kFSp = 0x40u,
    };
    enum Kind : uint32_t { kRunRows = 1u, kRunMainClose, kRunOpen, kRunFrame, kRunClose };
    enum Dirty : uint32_t
    {
        kKnown = 1u, kRowsNew = 2u, kLineNew = 4u, kHelpNew = 8u, kTabNew = 0x10u, kCursorMoves = 0x20u, kCursorNew = 0x40u, kLeaves = 0x80u, kOnlySettles = 0x100u,
        kWindowNew = 0x200u, kDetailNew = 0x400u, // the box under the achievements
    };

    constexpr char kMoviesWord[] =
#ifdef TOA_REGION_JP
        "\x83\x80\x81\x5B\x83\x72\x81\x5B";
#else
        "Movies";
#endif
    static_assert(sizeof kMoviesWord <= kBMoviesSel - kBMoviesWord);

    bool g_enabled = true, g_bound = false;
    std::filesystem::path g_disc;
    struct Last { uint32_t tab = kSkits, focus = kTabs; std::array<uint32_t, kTabCount> sel{}, top{}; uint32_t group = 0u; } g_last; // EE thread

    // --- what the lists show ------------------------------------------------------------------------------------------
    struct Entries
    {
        std::vector<uint16_t> skits;
        uint32_t skitTotal = 0u;
        std::vector<bgm_player::Track> music;
        std::vector<const skit_player::Movie *> movies;
        uint32_t movieTotal = 0u;
        uint32_t count(uint32_t tab) const { return tab == kLog ? log_page::rowCount() : tab == kAch ? ach_page::rowCount() : static_cast<uint32_t>(tab == kSkits ? skits.size() : tab == kMovies ? movies.size() : music.size()); }
    } g_entries; // made when the page opens, and after a loaded save state
    void readEntries()
    {
        g_entries.skits = skit_player::seenIds(g_entries.skitTotal);
        g_entries.music = bgm_player::tracks();
        g_entries.movies = skit_player::seenMovies(g_entries.movieTotal);
        log_page::readRows();
        ach_page::readRows();
    }
    bool hasMovies() { return get(kBMovies) != 0u; }
    uint32_t tabCount() { return 3u + (ach_page::open() ? 1u : 0u) + (hasMovies() ? 1u : 0u); }
    uint32_t tabAt(uint32_t place) // from the top: skits, music, movies, log, achievements
    {
        return !hasMovies() || place < 2u ? place : place == 2u ? static_cast<uint32_t>(kMovies) : place - 1u;
    }
    uint32_t placeOf(uint32_t t) { return t == kMovies ? 2u : t + (hasMovies() && t >= kLog ? 1u : 0u); }
    int16_t tabY(uint32_t t) { return static_cast<int16_t>(kTabY + static_cast<int>(placeOf(t)) * kTabStep); }
    uint32_t tab()
    {
        const uint32_t t = get(kBTab);
        return t == kMovies ? (hasMovies() ? t : static_cast<uint32_t>(kMusic)) : std::min(t, ach_page::open() ? static_cast<uint32_t>(kAch) : static_cast<uint32_t>(kLog));
    }
    uint32_t tabName(uint32_t t)
    {
        constexpr Word kNames[] = {kWSkits, kWMusic, kWLog, kWAch};
        return t == kMovies ? at(kBMoviesWord) : word(kNames[t]);
    }
    uint32_t count() { return g_entries.count(tab()); }
    uint32_t selected() { return rd(rowAt(tab())); }
    uint32_t top() { return rd(topAt(tab())); }
    uint32_t visible(uint32_t t) { return t == kLog ? log_page::visibleRows() : t == kAch ? ach_page::kRowsShown : kVisible; }
    uint32_t windowOf(uint32_t t) { return t == kLog ? kLogWindow : t == kAch ? kAchList : kList; }
    // Names of music not heard yet would give away the story (heard_tracks).
    bool entryOpen(uint32_t i) { return tab() == kSkits || heard_tracks::open(g_entries.music[i].id); }
    uint32_t entryText(uint32_t i)
    {
        if (!entryOpen(i))
            return word(kWHidden);
        return tab() == kSkits ? skit_player::titleAddress(g_entries.skits[i]) : g_entries.music[i].name;
    }
    bool entryPlays(uint32_t i) { return tab() == kMusic && static_cast<uint32_t>(g_entries.music[i].id) == get(kBPlaying); }

    // The movies' names and lengths, one block: a name each kNameBytes, its length behind it.
    constexpr uint32_t kNameBytes = 0x18u, kMovieBytes = 0x20u;
    uint32_t movieText(uint32_t r, uint32_t part) // the r-th row on the screen; an empty string: no movie there
    {
        const uint32_t i = top() + r;
        return tab() == kMovies && i < g_entries.movies.size() && get(kBMoviesText) != 0u ? get(kBMoviesText) + i * kMovieBytes + part : kBlock + kBEmpty;
    }
    void addMovieTexts(Run &run, R5900Context *ctx)
    {
        run.steps.push_back([] { return call(kAlloc, {g_entries.movieTotal * kMovieBytes}); });
        run.steps.push_back([ctx] {
            const uint32_t strings = GPR_U32(ctx, 2), bytes = g_entries.movieTotal * kMovieBytes;
            if (strings == 0u || (strings & kRamMask) + bytes > PS2_RAM_SIZE)
                return Call{};
            std::memset(g_ram + (strings & kRamMask), 0, bytes);
            char *to = reinterpret_cast<char *>(g_ram + (strings & kRamMask));
            for (const skit_player::Movie *m : g_entries.movies)
            {
                std::snprintf(to, kNameBytes, "%s", m->name);
                std::snprintf(to + kNameBytes, kMovieBytes - kNameBytes, "%u:%02u", m->seconds / 60u % 100u, m->seconds % 60u);
                to += kMovieBytes;
            }
            set(kBMoviesText, strings);
            return Call{};
        });
    }
    void addMovieRow(Run &run, uint32_t r) // the same steps with a movie and without
    {
        constexpr float kRight = kListW - 42.0f;
        const float y = static_cast<float>(kRow0 + 7 + static_cast<int>(r) * kRowH);
        addTextAt(run, kList, r, [r] { return movieText(r, 0u); }, kRowTextX, y, {0x11u, 0x14u}, kInk, 250.0f);
        const auto length = [r] { return movieText(r, kNameBytes); };
        const uint32_t i = kLengthText + r;
        run.steps.push_back([=] { return rd8(length()) == 0u ? call(kHideText, {text(kList, i)}) : call(kSetText, {text(kList, i), length(), 0x11u, 0x14u, 1u, 1u}, {kRight, y}); });
        run.steps.push_back([=] { return rd8(length()) == 0u ? Call{} : call(kPlaceText, {kList, text(kList, i)}, {kRight - rdF(text(kList, i) + kTextWidth), y}); });
        run.steps.push_back([=] { return rd8(length()) == 0u ? Call{} : call(kTextColour, {text(kList, i), colour(kSoft)}); });
    }

    void clampList(uint32_t t)
    {
        if (t == kLog)
        {
            log_page::clampTop();
            return;
        }
        const uint32_t n = g_entries.count(t), last = n != 0u ? n - 1u : 0u, rows = visible(t);
        const uint32_t sel = std::min(rd(rowAt(t)), last);
        uint32_t first = std::min(rd(topAt(t)), n > rows ? n - rows : 0u);
        first = sel < first ? sel : sel >= first + rows ? sel - rows + 1u : first;
        wr(rowAt(t), sel);
        wr(topAt(t), first);
    }

    // The line under the panel.
    void writeLine()
    {
        char line[kLineBytes] = "";
        if (tab() == kSkits || tab() == kMovies)
        {
            const bool movies = tab() == kMovies;
            const size_t seen = movies ? g_entries.movies.size() : g_entries.skits.size();
            const uint32_t total = movies ? g_entries.movieTotal : g_entries.skitTotal;
            if (get(kBMessage) != 0u)
                std::snprintf(line, sizeof line, "%s",
#ifdef TOA_REGION_JP
                              "\x82\xB1\x82\xB1\x82\xC5\x82\xCD\x8C\xA9\x82\xE7\x82\xEA\x82\xDC\x82\xB9\x82\xF1"
#else
                              "Not possible here"
#endif
                );
            else
#ifdef TOA_REGION_JP
                std::snprintf(line, sizeof line, "%zu / %u", seen, total);
#else
                std::snprintf(line, sizeof line, "Seen %zu of %u", seen, total);
#endif
        }
        else if (tab() == kAch)
            std::snprintf(line, sizeof line, "Earned %u of %u", ach_page::earned(), ach_page::total());
        else if (tab() == kLog)
            std::snprintf(line, sizeof line, "%s",
#ifdef TOA_REGION_JP
                          "\x89\xEF\x98\x62\x92\x86\x81\x46SELECT"
#else
                          "During a talk: SELECT"
#endif
            );
        else if (const uint32_t id = get(kBPlaying); id != kNone)
        {
            uint32_t length = 0u;
            for (const auto &t : g_entries.music)
                if (static_cast<uint32_t>(t.id) == id)
                    length = t.seconds;
            const uint32_t s = get(kBSecond);
            std::snprintf(line, sizeof line, "%u:%02u / %u:%02u", s / 60u, s % 60u, length / 60u, length % 60u);
        }
        std::memset(g_ram + ((kBlock + kBLine) & kRamMask), 0, kLineBytes);
        std::memcpy(g_ram + ((kBlock + kBLine) & kRamMask), line, std::strlen(line));
    }

    // --- steps ------------------------------------------------------------------------------------------------------
    void addRows(Run &run)
    {
        if (tab() == kLog)
        {
            log_page::addRows(run);
            return;
        }
        if (tab() == kAch)
        {
            ach_page::addRows(run);
            return;
        }
        for (uint32_t r = 0u; r < kVisible; ++r)
        {
            if (tab() == kMovies)
            {
                addMovieRow(run, r);
                continue;
            }
            const uint32_t i = top() + r;
            if (i >= count())
                run.steps.push_back([r] { return call(kHideText, {text(kList, r)}); });
            else
                addText(run, kList, r, entryText(i), kRowTextX, static_cast<float>(kRow0 + 7 + static_cast<int>(r) * kRowH), {0x11u, 0x14u},
                        entryPlays(i) ? kRed : kInk, false, kRowTextMax);
        }
        run.steps.push_back([] {
            return call(kScrollBar, {kList, sprite(kList, 0u), static_cast<uint32_t>(kListW - 16), static_cast<uint32_t>(kRow0 + 6),
                                     static_cast<uint32_t>(kRowH) * kVisible - 12u, count(), kVisible}, {static_cast<float>(top())});
        });
    }
    void addLine(Run &run)
    {
        run.steps.push_back([] { writeLine(); return Call{}; });
        addText(run, kPanel, kLineText, kBlock + kBLine, 16.0f, 359.0f, {0x11u, 0x13u}, kInk, false, 200.0f);
    }
    void addHelp(Run &run)
    {
        run.steps.push_back([] {
            const bool stops = tab() == kMusic && get(kBFocus) == kEntries && count() != 0u && entryPlays(selected());
            const Word verb = tab() == kSkits || tab() == kMovies ? kWWatch : stops ? kWStop : kWPlay;
            const bool log = tab() == kLog, ach = tab() == kAch;
            const std::array<uint32_t, 8> table{word(log || ach ? kIScroll : kIAccept), word(log || ach ? kWScroll : verb), word(kICancel), word(kWReturn), word(kIPage), word(ach ? kWCategory : kWPage), 0u, 0u};
            for (uint32_t i = 0u; i < table.size(); ++i)
                set(kBHelp, table[i], i);
            return call(kHelpBar, {kSheet, at(kBHelp)}, {0.0f});
        });
    }
    void addWindow(Run &run) // the list's window, the log's or the achievements'
    {
        const uint32_t on = windowOf(tab());
        const auto show = [&run](uint32_t w, bool shown) { run.steps.push_back([=] { return virtualCall(w, shown ? 0x24u : 0x28u); }); };
        for (const uint32_t w : {kList, kLogWindow})
            if (w != on)
                show(w, false);
        if (ach_page::open())
        {
            for (const uint32_t w : {kAchList, kAchStamps})
                show(w, on == kAchList);
            ach_page::addNotice(run);
        }
        if (on != kAchList)
            show(on, true);
        if (hasMovies() && tab() != kMovies)
            for (uint32_t r = 0u; r < kVisible; ++r)
                run.steps.push_back([r] { return call(kHideText, {text(kList, kLengthText + r)}); });
    }
    void addTab(Run &run) // the band over the list and the tab that is open while the cursor is in the list
    {
        if (tab() == kLog)
            log_page::addTitle(run);
        else if (tab() == kAch)
            ach_page::addTitle(run);
        else
            addText(run, kList, kBandText, tabName(tab()), 14.0f, 3.0f, {0x12u, 0x14u}, kCream, false, 200.0f);
        for (uint32_t place = 0u; place < tabCount(); ++place)
            run.steps.push_back([t = tabAt(place)] { return virtualCall(sprite(kPanel, tabLight(t)), get(kBFocus) == kEntries && tab() == t ? 0x18u : 0x1Cu); });
    }
    void addCursor(Run &run, bool moved, bool atOnce) // moved: from one column to the other
    {
        if (tab() == kLog && get(kBFocus) == kEntries) // the log scrolls, it has no row to choose
        {
            run.steps.push_back([] { return virtualCall(kCursor, 0x28u); });
            return;
        }
        const bool list = get(kBFocus) == kEntries;
        const float listY = tab() == kAch ? ach_page::kY : kListY;
        if (moved)
        {
            run.steps.push_back([list, listY] {
                const float w = list ? kListW - 26.0f : static_cast<float>(kTabW), h = list ? static_cast<float>(kRowH) : static_cast<float>(kTabH);
                const float x = (list ? kListX + 6.0f : kPanelX + kTabX) + w / 2.0f, y = (list ? listY + kRow0 : kPanelY + kTabY) + h / 2.0f;
                return call(kCursorRows, {kCursor, list ? std::min(count(), visible(tab())) : tabCount(), 0u},
                            {x, y, 0.0f, static_cast<float>(list ? kRowH : kTabStep)});
            });
            run.steps.push_back([list] {
                return virtualCall(kCursor, 0x2Cu, {}, {list ? kListW - 26.0f : static_cast<float>(kTabW), static_cast<float>(list ? kRowH : kTabH)});
            });
        }
        run.steps.push_back([=] { return call(kCursorTo, {kCursor, list ? selected() - top() : placeOf(tab()), moved ? 1u : 0u, atOnce ? 1u : 0u}); });
        if (moved)
        {
            run.steps.push_back([list] { return call(kCursorLayer, {kCursor, rd(text(list ? windowOf(tab()) : kPanel, list ? 0u : kTabText) + kTextLayer) + 1u}); });
            run.steps.push_back([] { return virtualCall(kCursor, 0x24u); });
        }
    }

    // --- the tables of the page's opening: the game's own pictures, in our layout -----------------------------------------
    void sheetTables(Table &t, uint32_t &texts)
    {
        for (int i = 0; i < 2; ++i)
            t.sprite(57, 0, 0, 64, 64, 320.0f, 240.0f, -3, 0u, {0x80, 0x80, 0x80, 0x80}, true); // stains, placed by the game
        t.sprite(0, 0, 0, 32, 32, 8.0f, 16.0f, -1, 0u);
        t.sprite(0, 0, 0, 32, 32, 600.0f, 16.0f, 0, 1u);
        t.sprite(0, 0, 0, 32, 32, 8.0f, 432.0f, 0, 2u);
        t.sprite(0, 0, 0, 32, 32, 600.0f, 432.0f, 0, 3u);
        t.sprite(1, 0, 0, 562, 33, 39.0f, 16.0f, -1, 0u);
        t.sprite(1, 0, 0, 562, 33, 39.0f, 431.0f, -1, 2u);
        t.sprite(1, 0, 0, 384, 32, 8.0f, 48.0f, -1, 4u);
        t.sprite(1, 0, 0, 384, 32, 600.0f, 48.0f, -1, 5u);
        t.sprite(2, 0, 0, 562, 386, 39.0f, 47.0f, -2, 0u);
        t.sprite(8, 0, 0, 16, 24, 16.0f, 432.0f, -3, 0u); // the help line
        t.sprite(8, 0, 0, 16, 24, 608.0f, 432.0f, -3, 1u);
        t.sprite(9, 0, 0, 576, 24, 32.0f, 432.0f, -3, 1u);
        t.endSprites();
        texts = t.at;
        for (uint32_t i = 0u; i < kHelpTexts; ++i)
            t.text(23, 23, -4);
        t.endTexts();
    }
    void panelTables(Table &t, uint32_t &texts)
    {
        constexpr std::array<uint8_t, 4> kDark{0x36, 0x26, 0x1C, 0xFF}, kGlow{0x80, 0x80, 0x80, 0x40};
        for (int16_t i = 0; i < static_cast<int16_t>(kAch); ++i) // 0..: the open tab's light
            t.sprite(32, 0, 0, kTabW, kTabH, kTabX, static_cast<float>(tabY(static_cast<uint32_t>(i))), -2, 0u, kGlow);
        for (int16_t i = 0; i < static_cast<int16_t>(kAch); ++i)
            t.sprite(22, 0, 0, kTabW, kTabH, kTabX, static_cast<float>(tabY(static_cast<uint32_t>(i))), -1, 0u);
        t.box(44, 0.0f, 0.0f, kPanelW, kPanelH, 0, kDark);
        const bool ach = ach_page::open();
        for (const uint32_t last : {static_cast<uint32_t>(kAch), static_cast<uint32_t>(kMovies)})
            if (last == kAch ? ach : hasMovies())
            {
                const float y = tabY(last);
                t.sprite(32, 0, 0, kTabW, kTabH, kTabX, y, -2, 0u, kGlow);
                t.sprite(22, 0, 0, kTabW, kTabH, kTabX, y, -1, 0u);
            }
        t.endSprites();
        texts = t.at;
        for (uint32_t i = 0u; i < (ach ? kNoticeText + kNoticeTexts : kPanelTexts) + (hasMovies() ? 1u : 0u); ++i)
            t.text(18, 20, -4);
        t.endTexts();
    }
    void listTables(Table &t, uint32_t &texts)
    {
        constexpr float kBarX = kListW - 16.0f, kBarY = kRow0 + 6.0f;
        constexpr int16_t kBarH = static_cast<int16_t>(kRowH * static_cast<int>(kVisible) - 12);
        t.sprite(35, 0, 0, 8, kBarH, kBarX, kBarY, -3, 0u); // 0 and 1: the scroll line and its handle; 2 and 3: the arrows
        t.sprite(36, 0, 0, 8, kBarH, kBarX, kBarY, -4, 0u);
        t.sprite(37, 0, 0, 24, 24, kListW - 24.0f, kBand / 2.0f, -3, 2u, kWhite, true);
        t.sprite(37, 0, 0, 24, 24, kListW / 2.0f - 7.0f, kListH + 2.0f, -3, 0u, kWhite, true);
        t.sprite(3, 0, 0, kListW, kBand, 0.0f, 0.0f, -1, 0u);
        t.box(20, 0.0f, 0.0f, kListW, kListH, 0, kWhite);
        for (uint32_t r = 1u; r <= kVisible; ++r)
        {
            const float y = static_cast<float>(kRow0 + static_cast<int>(r) * kRowH - 1);
            t.sprite(4, 0, 0, kListW - 88, 8, 36.0f, y, -2, 0u);
            t.sprite(4, 0, 8, 32, 8, 4.0f, y, -2, 0u);
            t.sprite(4, 0, 8, 32, 8, kListW - 52.0f, y, -2, 1u);
        }
        t.endSprites();
        texts = t.at;
        for (uint32_t i = 0u; i < kListTexts + (hasMovies() ? kVisible : 0u); ++i)
            t.text(17, 20, -4);
        t.endTexts();
    }

    // --- runs -------------------------------------------------------------------------------------------------------
    const std::vector<uint8_t> &labelPicture()
    {
        static const std::vector<uint8_t> tim2 = [] {
            std::string why;
            extras_label::Built built;
            if (const std::vector<uint8_t> menu = extras_label::readMenu(g_disc, why); !menu.empty())
                built = extras_label::build(menu.data(), menu.size()), why = built.why;
            if (built.tim2.empty())
            {
                std::fprintf(stderr, "[extras] the row's label uses the port's own font: %s\n", why.c_str());
                built = extras_label::buildPlain();
            }
            return built.tim2;
        }();
        return tim2;
    }

    // The rows of an open entry; kFArg = the column, kFParam = its id list. Ours is there when the list has entry 6.
    void rowsRun(Run &run, R5900Context *ctx)
    {
        const uint32_t f = run.frame;
        const auto has = [] { return get(kBLabelTex) != 0u; };
        run.steps.push_back([=] { return has() ? Call{} : call(kAlloc, {static_cast<uint32_t>(labelPicture().size()) + 64u}); });
        run.steps.push_back([=] {
            const uint32_t buffer = has() ? 0u : GPR_U32(ctx, 2), size = static_cast<uint32_t>(labelPicture().size());
            wr(f + kFBuffer, buffer);
            if (buffer == 0u || (buffer & kRamMask) + size + 64u > PS2_RAM_SIZE)
                return Call{};
            const uint32_t data = (buffer + 63u) & ~63u;
            std::memcpy(g_ram + (data & kRamMask), labelPicture().data(), size);
            wr(f + kFSource, data);
            wr(f + kFSource + 4u, size);
            wr(f + kFSource + 8u, 0u);
            wr(f + kFSource + 12u, 0u);
            return call(kCreate, {kResources, 9u, f + kFSource, 2u}); // 9: a TIM2
        });
        run.steps.push_back([=] {
            if (rd(f + kFBuffer) == 0u)
                return Call{};
            set(kBLabel, GPR_U32(ctx, 2));
            return call(kFree, {rd(f + kFBuffer)});
        });
        run.steps.push_back([=] { return rd(f + kFBuffer) == 0u || get(kBLabel) == 0u ? Call{} : call(kGet, {kResources, get(kBLabel), 0u}); });
        run.steps.push_back([=] {
            if (rd(f + kFBuffer) != 0u && get(kBLabel) != 0u)
            {
                const uint32_t object = GPR_U32(ctx, 2), n = object != 0u ? rd(object + 8u) : 0u;
                set(kBLabelTex, n != 0u ? rd(rd(object + 12u) + 4u) : 0u);
            }
            return call(kRows, {rd(f + kFArg), rd(f + kFParam)});
        });
        run.steps.push_back([=] {
            uint32_t row = 0u;
            while (row < kMaxRows && rd(rd(f + kFParam) + row * 4u) != kExtras)
                ++row;
            if (!has() || row == kMaxRows)
                return Call{};
            const uint32_t label = sprite(rd(f + kFArg), 0u) + kColumnRow0 + (row + 1u) * kSpriteSize;
            return call(kSpritePicture, {label, get(kBLabelTex), 0u, 0u, 0u, 0u, extras_label::kWidth, extras_label::kHeight});
        });
    }

    void mainCloseRun(Run &run)
    {
        const uint32_t f = run.frame;
        run.steps.push_back([=] { return call(kMainClose, {rd(f + kFArg)}); }); // passes our wrapper: the handle is taken out
        run.steps.push_back([=] { return call(kRelease, {kResources, rd(f + kFParam)}); });
    }

    void addColumns(Run &run)
    {
        constexpr float kMiddle = kPanelW / 2.0f;
        addText(run, kPanel, 0u, word(kWExtras), kMiddle, 24.0f, {0x18u, 0x1Au}, kCream, true, 180.0f);
        for (uint32_t place = 0u; place < tabCount(); ++place)
        {
            const uint32_t t = tabAt(place);
            addText(run, kPanel, tabText(t), tabName(t), kTabX + kTabW / 2.0f, static_cast<float>(tabY(t)) + kTabH / 2.0f, {0x16u, 0x18u}, kRed, true, 170.0f);
        }
        addWindow(run);
        addTab(run);
        addRows(run);
        if (tab() == kAch)
            ach_page::addDetail(run);
        addLine(run);
        addHelp(run);
        addCursor(run, true, true);
    }

    void openRun(Run &run, R5900Context *ctx)
    {
        const uint32_t f = run.frame, tables = f + kFrameSize;
        const bool talk = get(kBTalk) != 0u;
        run.steps.push_back([=] { return call(kWindowOpen, {kPage, rd(f + kFParam)}); });
        run.steps.push_back([=] {
            if (!talk)
            {
                wr(kPage + kWParent, kMain);
                wr(kPage + kWHasParent, 1u);
                wr8(kPage + kWParentId, rd8(kMain + kWId));
            }
            wr(kPanel, kPlainClass); // plain windows: their own classes write the Sound Test's lists
            wr(kList, kPlainClass);
            wr(at(kBParams) + 0x18u, rd(rd(f + kFParam))); // the next window's layer
            return Call{};
        });
        const auto window = [&](uint32_t w, void (*fill)(Table &, uint32_t &)) {
            run.steps.push_back([=] {
                const uint32_t params = at(kBParams);
                wr(params, rd(params + 0x18u));
                for (uint32_t i = 4u; i < 0x14u; i += 4u)
                    wr(params + i, 0u);
                return call(kWindowOpen, {w, params});
            });
            run.steps.push_back([=] {
                Table t{tables};
                uint32_t texts = 0u;
                fill(t, texts);
                wr(f + kFBuffer, texts);
                return call(kSprites, {w, tables});
            });
            run.steps.push_back([=] { return call(kTexts, {w, rd(f + kFBuffer)}); });
            run.steps.push_back([=] {
                const uint32_t next = at(kBParams) + 0x18u;
                wr(next, std::min(rd(next), rd(w + kWFront)) - 1u);
                return Call{};
            });
        };
        window(kSheet, &sheetTables);
        run.steps.push_back([] { return call(kStains, {kSheet, sprite(kSheet, 0u), 2u, 1u}); });
        if (!talk)
        {
            window(kPanel, &panelTables);
            window(kList, &listTables);
        }
        if (hasMovies())
            addMovieTexts(run, ctx);
        log_page::addReset(run, ctx);
        window(kLogWindow, &log_page::tables);
        const bool ach = ach_page::open();
        if (ach)
        {
            ach_page::addReset(run, ctx);
            window(kAchList, &ach_page::listTables);
            window(kAchStamps, &ach_page::stampTables);
            ach_page::addIcons(run);
        }
        run.steps.push_back([] { const uint32_t next = at(kBParams) + 0x18u; return call(kOpenChild, {kPage, rd(next), kCursor, next, 0u}); });
        std::vector<Place> places{{kSheet, 0.0f, 0.0f}};
        if (!talk)
            places.insert(places.end(), {{kPanel, kPanelX, kPanelY}, {kList, kListX, kListY}});
        places.push_back(log_page::place());
        if (ach)
            places.insert(places.end(), {ach_page::listPlace(), ach_page::stampPlace()});
        for (const Place &p : places)
            run.steps.push_back([p] { return call(kAttach, {kPage, p.window}); });
        run.steps.push_back([] { return call(kAttach, {kPage, kCursor}); });
        run.steps.push_back([] { return call(kSettle, {kPage}); });
        run.steps.push_back([] { return call(kCentreAt, {kPage}, {320.0f, 240.0f}); });
        for (const Place &p : places)
        {
            run.steps.push_back([p] { return call(kMoveTo, {p.window}, {p.x, p.y}); });
            run.steps.push_back([p] { return virtualCall(p.window, 0x24u); });
        }
        if (talk)
        {
            log_page::addHold(run);
            log_page::addTitle(run);
            log_page::addRows(run);
            addHelp(run);
        }
        else
            addColumns(run);
        run.steps.push_back([] { return call(kSlideIn, {kPage, 1u}); });
        run.steps.push_back([] { return call(kSetFlag, {kPage, 4u}); });
        run.steps.push_back([] { return call(kSetFlag, {kPage, 1u}); });
        run.steps.push_back([] { wr(kPage + kWFront, rd(kCursor + kWFront)); return Call{}; });
    }

    // The pad: changes our state and says what has to be drawn again.
    uint32_t input(uint32_t f)
    {
        const uint32_t pad = rd(kPadPtr) + rd(kManager) * 0x7Cu, trigger = rd(pad + 0x40u), repeat = rd(pad + 0x48u);
        const auto sound = [f](SoundId s) { wr(f + kFSound, s); };
        const auto leave = [&](uint32_t row, uint32_t skit) {
            wr(f + kFParam, row);
            wr(f + kFSkit, skit);
            return kLeaves;
        };
        const uint32_t t = tab(), n = count();
        const bool entries = get(kBFocus) == kEntries;
        const bool talk = t == kLog && get(kBTalk) != 0u; // the log alone: no tabs and no other list are there to go to
        if (talk && ((trigger & kCancel) != 0u || log_page::asked(g_ram)))
            return leave(kNone, kNone);
        if (talk || (t == kLog && (entries ? (trigger & (kCancel | kLeft)) == 0u : (repeat & (kPageUp | kPageDown)) != 0u)))
        {
            if (!log_page::scroll(repeat))
                return 0u;
            sound(kSoundMove);
            return kRowsNew;
        }
        if (t == kAch && (repeat & (kPageUp | kPageDown)) != 0u && (trigger & (kCancel | kAccept)) == 0u)
        {
            ach_page::turn((repeat & kPageUp) != 0u);
            sound(kSoundMove);
            return kRowsNew | kTabNew | kDetailNew | (entries ? kCursorNew : 0u);
        }
        if (!entries)
        {
            if ((trigger & kCancel) != 0u)
                return leave(kLibraryRow, kNone);
            if ((trigger & (kAccept | kRight)) != 0u)
            {
                if (n == 0u)
                {
                    sound(kSoundCancel);
                    return 0u;
                }
                set(kBFocus, kEntries);
                sound(kSoundOk);
                return kCursorNew | kTabNew | kHelpNew;
            }
            if ((repeat & (kUp | kDown)) == 0u)
                return 0u;
            set(kBTab, tabAt((placeOf(t) + ((repeat & kUp) != 0u ? tabCount() - 1u : 1u)) % tabCount()));
            set(kBMessage, 0u);
            sound(kSoundMove);
            return kRowsNew | kTabNew | kWindowNew | kLineNew | kHelpNew | kCursorMoves | (tab() == kAch ? kDetailNew : 0u);
        }
        if ((trigger & (kCancel | kLeft)) != 0u)
        {
            set(kBFocus, kTabs);
            sound(kSoundCancel);
            return kCursorNew | kTabNew | kHelpNew;
        }
        if ((trigger & kAccept) != 0u)
        {
            if (t == kAch) // only to be read
                return 0u;
            if (t == kSkits || t == kMovies)
            {
                const uint32_t id = t == kSkits ? g_entries.skits[selected()] : g_entries.movies[selected()]->id | skit_player::kMovieBit;
                if (skit_player::blocked(t == kMovies) == skit_player::Block::None && !skit_player::running())
                    return leave(kNone, id);
                set(kBMessage, kMessageFrames);
                sound(kSoundCancel);
                return kLineNew;
            }
            if (!entryOpen(selected()))
            {
                sound(kSoundCancel);
                return 0u;
            }
            const int id = g_entries.music[selected()].id;
            if (entryPlays(selected()))
                bgm_player::stop();
            else if (!bgm_player::play(id))
            {
                sound(kSoundCancel);
                return 0u;
            }
            sound(kSoundOk);
            return 0u; // follow() sees the change
        }
        const uint32_t sel = selected(), first = top();
        uint32_t next = sel;
        if ((repeat & kPageUp) != 0u)
            next = sel >= kVisible ? sel - kVisible : 0u;
        else if ((repeat & kPageDown) != 0u)
            next = std::min(sel + kVisible, n - 1u);
        else if ((repeat & kUp) != 0u)
            next = sel != 0u ? sel - 1u : (trigger & kUp) != 0u ? n - 1u : 0u; // round the end only with a new press
        else if ((repeat & kDown) != 0u)
            next = sel + 1u < n ? sel + 1u : (trigger & kDown) != 0u ? 0u : sel;
        if (next == sel)
            return 0u;
        if ((repeat & (kPageUp | kPageDown)) != 0u) // the page moves under the cursor
            wr(topAt(t), next > sel ? first + (next - sel) : first - std::min(first, sel - next));
        wr(rowAt(t), next);
        clampList(t);
        sound(kSoundMove);
        return (top() != first ? kRowsNew : 0u) | (t == kMusic ? kHelpNew : t == kAch ? kDetailNew : 0u) | kCursorMoves;
    }
    uint32_t follow() // what changes without the pad
    {
        uint32_t dirty = 0u;
        if (const uint32_t left = get(kBMessage); left != 0u)
        {
            set(kBMessage, left - 1u);
            dirty |= left == 1u ? kLineNew : 0u;
        }
        const bgm_player::Now now = bgm_player::now();
        const uint32_t id = now.playing ? static_cast<uint32_t>(now.id) : kNone;
        if (id != get(kBPlaying))
        {
            set(kBPlaying, id);
            dirty |= kRowsNew | kHelpNew | kLineNew;
        }
        if (now.second != get(kBSecond))
        {
            set(kBSecond, now.second);
            dirty |= kLineNew;
        }
        return dirty;
    }

    void frameSteps(Run &run, uint32_t dirty)
    {
        const uint32_t f = run.frame;
        if ((dirty & kOnlySettles) != 0u)
        {
            run.steps.push_back([] { return call(kSettle, {kPage}); });
            return;
        }
        run.steps.push_back([=] { return rd(f + kFSound) == 0u ? Call{} : call(kSound, {kPage, rd(f + kFSound)}); });
        if ((dirty & kLeaves) != 0u)
        {
            run.steps.push_back([] { return virtualCall(kCursor, 0xCu); });
            run.steps.push_back([=] { return call(kLeave, {kPage, rd(f + kFParam)}); });
            run.steps.push_back([=] {
                bgm_player::leave();
                if (const uint32_t skit = rd(f + kFSkit); skit != kNone && !skit_player::request(static_cast<uint16_t>(skit)))
                    std::fprintf(stderr, "[extras] replay %u was not taken\n", skit);
                return Call{};
            });
        }
        else
        {
            if ((dirty & kWindowNew) != 0u)
                addWindow(run);
            if ((dirty & kTabNew) != 0u)
                addTab(run);
            if ((dirty & kRowsNew) != 0u)
                addRows(run);
            if ((dirty & kDetailNew) != 0u)
                ach_page::addDetail(run);
            if ((dirty & kLineNew) != 0u)
                addLine(run);
            if ((dirty & kHelpNew) != 0u)
                addHelp(run);
            if ((dirty & (kCursorNew | kCursorMoves)) != 0u)
                addCursor(run, (dirty & kCursorNew) != 0u, false);
            run.steps.push_back([] {
                const uint32_t w = windowOf(tab()), rows = visible(tab());
                return call(kArrows, {w, sprite(w, 2u), at(kBPhase), top(), count() > rows ? count() - rows : 0u, 1u});
            });
        }
        run.steps.push_back([] { return call(kSettle, {kPage}); });
    }
    void frameRun(Run &run, R5900Context *ctx, Run *live)
    {
        const uint32_t f = run.frame;
        run.steps.push_back([] { return call(kWindowFrame, {kPage}); });
        run.steps.push_back([=] {
            uint32_t dirty = kKnown;
            // The page slides in or out; at the end of the way out that call has closed it, and its sprites are gone.
            if (GPR_U32(ctx, 2) != 0u || !ours())
                dirty |= kOnlySettles;
            else if ((rd(kPage + kWFlags) & kSheetFlagLeave) == 0u)
            {
                dirty |= get(kBTalk) != 0u ? 0u : follow();
                dirty |= input(f);
            }
            wr(f + kFDirty, dirty);
            frameSteps(*live, dirty);
            return Call{};
        });
        if (const uint32_t dirty = rd(f + kFDirty); dirty != 0u) // made again in the middle of a run
            frameSteps(run, dirty);
    }

    void closeRun(Run &run)
    {
        const uint32_t f = run.frame;
        const bool talk = get(kBTalk) != 0u;
        std::vector<uint32_t> windows{kPage, kSheet, kLogWindow};
        if (!talk)
            windows.insert(windows.end(), {kPanel, kList});
        for (const uint32_t w : windows)
            run.steps.push_back([w] { return call(kWindowClose, {w}); });
        ach_page::addClose(run);
        run.steps.push_back([] { return get(kBMoviesText) != 0u ? call(kFree, {get(kBMoviesText)}) : Call{}; });
        run.steps.push_back([] { return get(kBLogText) != 0u ? call(kFree, {get(kBLogText)}) : Call{}; });
        run.steps.push_back([] { return virtualCall(kCursor, 0xCu); });
        if (talk)
            log_page::addRelease(run);
        run.steps.push_back([=] {
            if (!talk)
            {
                g_last.tab = tab(), g_last.focus = get(kBFocus);
                for (uint32_t t = 0u; t < kTabCount; ++t)
                    g_last.sel[t] = rd(rowAt(t)), g_last.top[t] = rd(topAt(t));
                g_last.group = get(kBAchGroup);
            }
            wr(kPanel, kPanelClass);
            wr(kList, kListClass);
            wr(kLogWindow, kLogClass);
            if (ach_page::open())
                ach_page::giveBack();
            wr(f + kFSource, get(kBLabel)), wr(f + kFSource + 4u, get(kBLabelTex)); // the camp menu may be open again already
            std::memset(g_ram + (kBlock & kRamMask), 0, kBlockSize);
            bgm_player::leave();
            return virtualCall(kPage, 8u); // the game's reset writes over the fields of our block
        });
        run.steps.push_back([=] {
            set(kBState, kNoList);
            set(kBLabel, rd(f + kFSource)), set(kBLabelTex, rd(f + kFSource + 4u));
            return Call{};
        });
    }

    // --- the coroutine ----------------------------------------------------------------------------------------------
    Run g_run; // the steps of the frame at g_run.frame; made again when another frame (a loaded save state) comes back

    void make(uint32_t f, R5900Context *ctx)
    {
        g_run.frame = f;
        g_run.serial = rd(f + kFSerial);
        g_run.steps.clear();
        Run run{f, 0u, {}};
        switch (rd(f + kFKind))
        {
        case kRunRows: rowsRun(run, ctx); break;
        case kRunMainClose: mainCloseRun(run); break;
        case kRunOpen: openRun(run, ctx); break;
        case kRunFrame: frameRun(run, ctx, &g_run); break;
        case kRunClose: closeRun(run); break;
        default: break;
        }
        g_run.steps = std::move(run.steps);
    }

    uint32_t g_serial = 0u;
    bool made(uint32_t f) { return g_run.frame == f && g_run.serial == rd(f + kFSerial); }
    void go(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t f = GPR_U32(ctx, 29);
        for (;;)
        {
            if (!made(f))
                make(f, ctx); // a call opened another window of ours (the camp menu's rows)
            const uint32_t step = rd(f + kFStep);
            if (step >= g_run.steps.size())
                break;
            wr(f + kFStep, step + 1u);
            const Step now = g_run.steps[step]; // a copy: a step may add steps
            const Call c = now();
            if (c.target == 0u)
                continue;
            for (int i = 0; i < 8; ++i)
                SET_GPR_U32(ctx, 4 + i, c.a[static_cast<size_t>(i)]);
            for (size_t i = 0u; i < c.f.size(); ++i)
                ctx->f[12u + i] = c.f[i];
            SET_GPR_U32(ctx, 31, kResume);
            if (!runtime->dispatchGuestBranch(rdram, ctx, c.target, kResume - 8u, kResume, PS2Runtime::GuestBranchKind::DirectCall, "JAL"))
                return; // the scheduler goes on; the call comes back to kResume
        }
        const uint32_t ra = rd(f + kFRa);
        wr(f, 0u);
        SET_GPR_U32(ctx, 2, rd(f + kFResult));
        SET_GPR_U32(ctx, 31, ra);
        SET_GPR_U32(ctx, 29, rd(f + kFSp));
        g_run.steps.clear();
        g_run.frame = 0u;
        ctx->pc = ra;
    }

    void start(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, Kind kind, uint32_t arg, uint32_t param, uint32_t result = 0u)
    {
        const uint32_t sp = GPR_U32(ctx, 29), size = kFrameSize + (kind == kRunOpen ? kTables : 0u), f = (sp - size) & ~15u;
        std::memset(g_ram + (f & kRamMask), 0, kFrameSize);
        wr(f + kFKind, kind);
        wr(f + kFRa, GPR_U32(ctx, 31));
        wr(f + kFSp, sp);
        wr(f + kFArg, arg);
        wr(f + kFParam, param);
        wr(f + kFSkit, kNone);
        wr(f + kFResult, result);
        wr(f + kFSerial, ++g_serial);
        wr(f, kFrameMagic);
        SET_GPR_U32(ctx, 29, f);
        make(f, ctx);
        go(rdram, ctx, runtime);
    }

    void resumeHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t f = GPR_U32(ctx, 29);
        if (rd(f) != kFrameMagic)
        {
            std::fprintf(stderr, "[extras] resume without a frame (sp 0x%08X): the game cannot go on\n", f);
            ps2x::stopOnError(*runtime);
            return;
        }
        if (!made(f))
            readEntries(); // a loaded save state
        go(rdram, ctx, runtime);
    }

    // --- the wrappers -----------------------------------------------------------------------------------------------
    bool fromUs(const R5900Context *ctx) { return GPR_U32(ctx, 31) == kResume; } // a step of ours calls the game's own code

    void rowsHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t ids = GPR_U32(ctx, 5);
        if (ctx->pc == kRows && g_enabled && !fromUs(ctx) && ids == kMain + kMainIds && rd(ids) == kSynopsis)
        {
            uint32_t n = 0u;
            while (n < kMaxRows && static_cast<int32_t>(rd(ids + n * 4u)) >= 0 && rd(ids + n * 4u) != kExtras)
                ++n;
            if (n < kMaxRows)
            {
                wr(ids + n * 4u, kExtras);
                wr(ids + n * 4u + 4u, kNone);
                start(rdram, ctx, runtime, kRunRows, GPR_U32(ctx, 4), ids);
                return;
            }
        }
        sub_00369790_0x369790(rdram, ctx, runtime);
    }

    void disarm()
    {
        if (get(kBState) != kArmed)
            return;
        wr(get(kBSlot), kExtras);
        set(kBState, kNoList);
    }
    // The confirm on our row takes Synopsis' way; openHandler below puts the row's number back.
    void rowsPadHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kRowsPad && GPR_U32(ctx, 4) == kMain)
        {
            disarm();
            const uint32_t slot = kMain + kMainIds + (rd(kMain + kMainChoice) & 7u) * 4u, pad = rd(kPadPtr) + rd(kManager) * 0x7Cu;
            if (rd(slot) == kExtras && (rd(pad + 0x40u) & (kAccept | kCancel)) == kAccept)
            {
                set(kBSlot, slot);
                set(kBState, kArmed);
                wr(slot, kSynopsis);
            }
        }
        const uint32_t ra = GPR_U32(ctx, 31);
        sub_0034C040_0x34c040(rdram, ctx, runtime);
        if (ctx->pc == ra)
            disarm(); // the menu did not take the press
    }
    void openSynopsisHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kOpenSynopsis && get(kBState) == kArmed)
        {
            wr(get(kBSlot), kExtras);
            ctx->pc = kOpenSoundTest;
            sub_00340CE0_0x340ce0(rdram, ctx, runtime);
            return;
        }
        sub_00340910_0x340910(rdram, ctx, runtime);
    }

    uint32_t g_loads = 0u;
    void openHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kOpen && GPR_U32(ctx, 4) == kPage)
        {
            if (get(kBState) == kArmed)
            {
                const uint32_t handle = get(kBLabel), tex = get(kBLabelTex), talk = get(kBTalk);
                std::memset(g_ram + (kBlock & kRamMask), 0, kBlockSize);
                set(kBLabel, handle), set(kBLabelTex, tex), set(kBTalk, talk);
                std::memcpy(g_ram + (at(kBColours) & kRamMask), kColours, sizeof kColours);
                for (uint32_t w = 0u; w < kWordCount; ++w)
                    std::memcpy(g_ram + (word(static_cast<Word>(w)) & kRamMask), kWords[w], std::strlen(kWords[w]));
                heard_tracks::noteCurrent();
                readEntries();
                g_loads = ps2x::savestate::loadCount();
                set(kBAch, talk == 0u && ach_page::available() ? 1u : 0u);
                set(kBAchGroup, g_last.group);
                set(kBMovies, talk == 0u ? 1u : 0u);
                std::memcpy(g_ram + (at(kBMoviesWord) & kRamMask), kMoviesWord, sizeof kMoviesWord);
                set(kBTab, talk != 0u ? static_cast<uint32_t>(kLog) : g_last.tab);
                set(kBFocus, talk != 0u ? static_cast<uint32_t>(kEntries) : g_last.focus);
                set(kBPlaying, kNone);
                for (uint32_t t = 0u; t < kTabCount; ++t)
                {
                    wr(rowAt(t), g_last.sel[t]), wr(topAt(t), t == kLog ? kNone : g_last.top[t]); // the log opens at its end
                    clampList(t);
                }
                if (count() == 0u && talk == 0u)
                    set(kBFocus, kTabs);
                set(kBState, kMagic);
                std::fprintf(stderr, "[extras] page open: %zu of %u skits, %zu tracks, %zu movies\n", g_entries.skits.size(), g_entries.skitTotal,
                             g_entries.music.size(), g_entries.movies.size());
                start(rdram, ctx, runtime, kRunOpen, 0u, GPR_U32(ctx, 5));
                return;
            }
            if (rd(kPanel) == kPlainClass) // never closed by us (a loaded save state): the Sound Test needs its own again
                wr(kPanel, kPanelClass), wr(kList, kListClass), wr(kLogWindow, kLogClass), ach_page::giveBack();
            if (ours())
                set(kBState, kNoList);
        }
        sub_003BA4A0_0x3ba4a0(rdram, ctx, runtime);
    }
    void frameHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc != kFrame || GPR_U32(ctx, 4) != kPage || !ours())
        {
            sub_003BA1F0_0x3ba1f0(rdram, ctx, runtime);
            return;
        }
        if ((rd(kPage + kWFlags) & 1u) == 0u)
        {
            SET_GPR_U32(ctx, 2, 1u);
            ctx->pc = GPR_U32(ctx, 31);
            return;
        }
        if (g_loads != ps2x::savestate::loadCount() || g_entries.skitTotal == 0u)
        {
            g_loads = ps2x::savestate::loadCount();
            readEntries();
            for (uint32_t t = 0u; t < kTabCount; ++t)
                clampList(t);
            if (count() == 0u && get(kBTalk) == 0u)
                set(kBFocus, kTabs);
        }
        start(rdram, ctx, runtime, kRunFrame, 0u, 0u, 1u);
    }
    void closeHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kClose && GPR_U32(ctx, 4) == kPage && ours())
            start(rdram, ctx, runtime, kRunClose, 0u, 0u);
        else
            sub_003BA890_0x3ba890(rdram, ctx, runtime);
    }
    void mainCloseHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kMainClose && !fromUs(ctx) && get(kBLabel) != 0u)
        {
            const uint32_t handle = get(kBLabel);
            set(kBLabel, 0u);
            set(kBLabelTex, 0u);
            start(rdram, ctx, runtime, kRunMainClose, GPR_U32(ctx, 4), handle);
            return;
        }
        sub_0034CF50_0x34cf50(rdram, ctx, runtime);
    }
}

bool openLog(R5900Context *ctx)
{
    // The block is the game's until its menu was open once (0xFFFFFFFF in its first word), so only our own marks count.
    if (!g_bound || ours() || get(kBState) == kArmed || rd(kPage + kWFlags) != 0u)
        return false;
    set(kBLabel, 0u), set(kBLabelTex, 0u);
    set(kBTalk, 1u);
    set(kBSlot, at(kBMessage)); // no row of the camp menu to put back
    set(kBState, kArmed);
    SET_GPR_U32(ctx, 4, kManager);
    SET_GPR_U32(ctx, 5, 0x7Fu); // in front of everything
    ctx->pc = kOpenSoundTest;
    return true;
}
bool logComing() { return g_bound && get(kBState) == kArmed && get(kBTalk) != 0u; }
bool logOpen() { return g_bound && ours() && get(kBTalk) != 0u; }

void install(PS2Runtime &runtime, const std::filesystem::path &discImage, const std::filesystem::path &dataFolder)
{
    const char *setting = std::getenv("TOA_EXTRAS_MENU");
    const std::string_view text = setting ? setting : "";
    g_enabled = text != "0" && text != "off";
    g_disc = discImage;
    // Bound also when off: a save state made on the page still closes it. Off adds no row.
    struct Bind
    {
        uint32_t address;
        PS2Runtime::RecompiledFunction function;
    };
    constexpr Bind kBinds[] = {{kRows, &rowsHandler}, {kRowsPad, &rowsPadHandler}, {kOpenSynopsis, &openSynopsisHandler}, {kOpen, &openHandler},
                               {kFrame, &frameHandler}, {kClose, &closeHandler}, {kMainClose, &mainCloseHandler}};
    bool ok = !runtime.hasFunction(kResume) && runtime.hasFunction(kOpenSoundTest);
    for (const Bind &b : kBinds)
        ok = ok && runtime.hasFunction(b.address);
    if (!ok || !runtime.replaceFunction(kResume, &resumeHandler))
    {
        std::fprintf(stderr, "[extras] the game code is not the expected one: no Extras in the camp menu\n");
        return;
    }
    g_ram = runtime.memory().getRDRAM();
    for (const Bind &b : kBinds)
        ok = runtime.replaceFunction(b.address, b.function) && ok;
    g_bound = ok;
    if (g_enabled && !heard_tracks::install(runtime, dataFolder, &ours))
        std::fprintf(stderr, "[extras] the music's start is not the expected one: all tracks have their names\n");
    std::fprintf(stderr, "[extras] %s%s\n", g_enabled ? "on" : "off", ok ? "" : " (NOT fully bound)");
}
}
