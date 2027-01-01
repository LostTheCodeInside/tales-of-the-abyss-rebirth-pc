#pragma once
// Internal, for the pages of the camp menu's "Extras" (extras_menu.cpp, log_page.cpp, ach_page.cpp): the game's menu windows, our state in
// guest memory, and the steps a page is drawn with. How it hangs together: see extras_menu.cpp.
//
// A Run is made again from guest memory when a call gives way to the scheduler or a save state is loaded: decide what to
// draw from the block (get / set) only, never from host variables a step has changed.
#include "ps2_runtime.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <vector>

namespace toa::extras_menu::page
{
    constexpr uint32_t kRamMask = PS2_RAM_SIZE - 1u;
    constexpr uint32_t kTables = 0xA00u; // room for the sprite and text tables of one window (0x20 a sprite, 0x18 a text, ends included)
    // the game's menu windows
    constexpr uint32_t kWindowOpen = TOA_A(0x349100u), kWindowClose = TOA_A(0x349180u), kWindowFrame = TOA_A(0x348F40u);
    constexpr uint32_t kSprites = TOA_A(0x3481C0u), kTexts = TOA_A(0x347E50u), kStains = TOA_A(0x3440B0u);
    constexpr uint32_t kOpenChild = TOA_A(0x347020u), kAttach = TOA_A(0x3472B0u), kSettle = TOA_A(0x3470A0u);
    constexpr uint32_t kCentreAt = TOA_A(0x348820u), kMoveTo = TOA_A(0x3487F0u), kSlideIn = TOA_A(0x346FA0u);
    constexpr uint32_t kSetFlag = TOA_A(0x348BF0u), kHelpBar = TOA_A(0x343DB0u);
    constexpr uint32_t kSetText = TOA_A(0x350ED0u), kPlaceText = TOA_A(0x346560u), kCentreText = TOA_A(0x346470u);
    constexpr uint32_t kTextColour = TOA_A(0x350CE0u), kHideText = TOA_A(0x33D4B0u);
    constexpr uint32_t kCursorRows = TOA_A(0x361D30u), kCursorTo = TOA_A(0x361A30u), kCursorLayer = TOA_A(0x361280u);
    constexpr uint32_t kScrollBar = TOA_A(0x344450u), kArrows = TOA_A(0x3442E0u);
    constexpr uint32_t kSound = TOA_A(0x3A3F20u), kLeave = TOA_A(0x342E90u);
    // pictures
    constexpr uint32_t kResources = TOA_A(0x5E5400u), kAlloc = TOA_A(0x334F10u), kFree = TOA_A(0x334EB0u);
    constexpr uint32_t kCreate = TOA_A(0x294390u), kGet = TOA_A(0x293630u), kRelease = TOA_A(0x293820u);
    constexpr uint32_t kSpritePicture = TOA_A(0x3685A0u);
    // data
    constexpr uint32_t kManager = TOA_A(0x638A00u), kMain = kManager + 0x10u, kPage = kManager + 0x109B0u;
    constexpr uint32_t kPadPtr = TOA_A(0x5D8078u);
    constexpr uint32_t kPlainClass = TOA_A(0x5D4F60u), kPanelClass = TOA_A(0x5D4FC0u), kListClass = TOA_A(0x5D51A0u), kLogClass = TOA_A(0x5D5020u);
    constexpr uint32_t kAchListClass = TOA_A(0x5D5080u), kAchStampsClass = TOA_A(0x5D50E0u), kPlainReset = TOA_A(0x349260u);
    constexpr uint32_t kSpriteTo = TOA_A(0x349840u), kSpriteBig = TOA_A(0x368580u), kSpriteAt = TOA_A(0x33F300u), kSpriteTurn = TOA_A(0x33F170u);

    // Fields of a window. Virtual functions: +8 reset, +0xC close, +0x18 / +0x1C show / hide (a sprite), +0x24 show.
    constexpr uint32_t kWSprites = 8u, kWTexts = 0x10u, kWHasParent = 0x1Cu, kWParent = 0x20u, kWFlags = 0x38u;
    constexpr uint32_t kWLayer = 0x30u, kWFront = 0x34u, kWId = 0x3Cu, kWParentId = 0x3Du;
    constexpr uint32_t kSpriteSize = 400u, kTextSize = 0x70u, kTextLayer = 0x10u, kTextWidth = 0x44u;
    // The page's windows; from the closed one on they sit 0x60 lower in the Japanese release.
#ifdef TOA_REGION_JP
    constexpr uint32_t kShift = 0x60u;
#else
    constexpr uint32_t kShift = 0u;
#endif
    constexpr uint32_t kSheet = kPage + 0xD0u, kPanel = kPage + 0x170u, kUnused = kPage + 0x4E0u - kShift;
    constexpr uint32_t kList = kPage + 0x8B0u - kShift, kCursor = kPage + 0xA50u - kShift;
    constexpr uint32_t kLogWindow = kPage + 0x230u; // the log's (log_page.cpp): one of the Sound Test's windows the page leaves closed
    constexpr uint32_t kAchList = kPage + 0x2F0u, kAchStamps = kPage + 0x3B0u; // the achievements' (ach_page.cpp): two more of them
    constexpr uint32_t kSheetFlagLeave = 8u;

    // The camp menu's own fields.
    constexpr uint32_t kMainColumn = 0x140u, kMainIds = 0xB10u, kMainChoice = 0xA9Cu;
    constexpr uint32_t kColumnRow0 = 0x4970u; // the label sprites of the open entry in the column's sprites: 0 = its first line
    constexpr uint32_t kSynopsis = 7u, kExtras = 6u, kLibraryRow = 6u, kMaxRows = 4u, kNone = 0xFFFFFFFFu;

    // Pad bits.
    constexpr uint32_t kUp = 0x801000u, kDown = 0x404000u, kLeft = 0x8000u, kRight = 0x2000u;
    constexpr uint32_t kPageUp = 0x8000001u | 4u, kPageDown = 0x4000002u | 8u; // L2 / R2 like the game's lists, and L1 / R1
#ifdef TOA_REGION_JP
    constexpr uint32_t kAccept = 0x20u, kCancel = 0x40u;
#else
    constexpr uint32_t kAccept = 0x40u, kCancel = 0x20u;
#endif
    enum SoundId : uint32_t { kSoundOk = 1u, kSoundCancel = 2u /* also: refused */, kSoundMove = 5u };

    // Our state, in the closed window's fields (816 bytes there are free).
    constexpr uint32_t kBlock = kUnused + 0xA0u, kBlockSize = 0x330u;
    constexpr uint32_t kMagic = 0x41525458u, kArmed = 0x4D525841u; // "XTRA": our page is open; "AXRM": the row was chosen
    constexpr uint32_t kNoList = 0xFFFFFFFFu; // else the word is the game's: the Sound Test's playlist, -1 while none is shown (0x3BE690)
    enum BlockField : uint32_t
    {
        kBState = 0x00u, kBFocus = 0x04u, kBTab = 0x08u, kBSel = 0x0Cu /* one per tab */, kBTop = 0x1Cu /* one per tab */,
        kBMessage = 0x2Cu, kBPhase = 0x30u, kBPlaying = 0x34u, kBSecond = 0x38u, kBSlot = 0x3Cu, kBLabel = 0x40u, kBLabelTex = 0x44u,
        kBParams = 0x50u, kBColours = 0x80u, kBHelp = 0xA0u, kBLine = 0xD0u, kBWords = 0x110u,
        kBMoviesWord = 0xF0u /* the fifth tab's name */, kBMoviesSel = 0x100u, kBMoviesTop = 0x104u, kBMoviesText = 0x108u /* its strings, on the game's heap */,
        kBTalk = 0x310u /* the log alone, opened over a talk */, kBLogText = 0x314u /* its strings, on the game's heap */,
        kBPlaces = 0x31Cu /* bits: the world map's place windows it took off the screen; the word before stays 0, an empty string */,
        kBEmpty = 0x318u, kBAch = 0x320u /* 1: the achievements' windows are open too */, kBAchText = 0x324u /* their strings, on the game's heap */,
        kBAchGroup = 0x328u, kBMovies = 0x32Cu /* 1: the page has the movies' tab; 0 in a page of an older save state */,
    };
    constexpr uint32_t kLineBytes = 0x20u, kWordBytes = 0x18u;
    // The label (+0x40, +0x44) lives from the first open Library to the camp menu's close, the rest while the page is open.

    enum Focus : uint32_t { kTabs = 0u, kEntries = 1u };
    enum Tab : uint32_t { kSkits = 0u, kMusic = 1u, kLog = 2u, kAch = 3u, kMovies = 4u, kTabCount = 5u }; // kAch only with kBAch, kMovies only with kBMovies (shown after the music)
    enum Colour : uint32_t { kCream = 0u, kRed = 1u, kInk = 2u, kSoft = 3u, kDeep = 4u, kColourCount = 5u };
    constexpr uint8_t kColours[kColourCount][4] = {{0x74, 0x6E, 0x5A, 0xFF}, {0x47, 0x15, 0x0E, 0xFF}, {0x2A, 0x1E, 0x14, 0xFF}, {0x40, 0x32, 0x24, 0xFF}, {0x4E, 0x28, 0x09, 0xFF}};

    enum Word : uint32_t { kWExtras, kWSkits, kWMusic, kWWatch, kWPlay, kWStop, kWReturn, kWPage, kIAccept, kICancel, kIPage, kWBlank, kWHidden, kWLog, kWScroll, kIScroll, kWAch, kWCategory, kWCheats1, kWCheats2, kWCheats3, kWordCount };
    constexpr const char *kWords[kWordCount] = {
#ifdef TOA_REGION_JP
        "\x83\x41\x83\x93\x83\x52\x81\x5B\x83\x8B", "\x83\x58\x83\x4C\x83\x62\x83\x67", "\x89\xB9\x8A\x79", "\x8C\xA9\x82\xE9", "\x8D\xC4\x90\xB6", "\x92\xE2\x8E\x7E",
        "\x96\xDF\x82\xE9", "\x83\x79\x81\x5B\x83\x57", "\x0B\x0A", "\x0B\x08",
#else
        "Extras", "Skits", "Music", "Watch", "Play", "Stop", "Return", "Page", "\x0B\x08", "\x0B\x0A",
#endif
        "\x0B\x0B\x0B\x0E", " ",
#ifdef TOA_REGION_JP
        "\x81\x48\x81\x48\x81\x48", "\x83\x8D\x83\x4F", "\x83\x58\x83\x4E\x83\x8D\x81\x5B\x83\x8B",
#else
        "???", "Log", "Scroll",
#endif
        "\x0B\x01", "Achievements", "Category", "Nothing is earned", "while a cheat or a",
#ifdef TOA_REGION_JP
        "multiplier is on\x81\x44"
#else
        "multiplier is on."
#endif
    };
    static_assert(kBWords + kWordCount * kWordBytes <= kBTalk && kBLogText + 8u <= kBPlaces && kBPlaces + 4u <= kBAch && kBMovies + 4u <= kBlockSize && kBLine + kLineBytes <= kBMoviesWord && kBMoviesText + 4u <= kBWords && kBColours + sizeof kColours <= kBHelp);

    // The page in the menu's 640 x 480 units (the approved drawing).
    constexpr float kPanelX = 24.0f, kPanelY = 40.0f, kListX = 258.0f, kListY = 40.0f;
    constexpr int16_t kPanelW = 214, kPanelH = 350, kListW = 358, kListH = 384, kBand = 26;
    constexpr int16_t kTabX = 12, kTabY = 48, kTabW = 190, kTabH = 36, kTabStep = 44;
    constexpr uint32_t kVisible = 12u;
    constexpr int16_t kRow0 = 27, kRowH = 29;
    constexpr float kRowTextX = 20.0f, kRowTextMax = 314.0f;
    // The panel's texts: the title, the first three tabs, the line, and with the achievements their tab and the notice. Their parts come
    // last, so that a page in an older save state still fits.
    constexpr uint32_t kTabText = 1u, kLineText = 4u, kPanelTexts = 5u, kAchTabText = kPanelTexts, kNoticeText = kAchTabText + 1u, kNoticeTexts = 3u;
    constexpr uint32_t kTabLights = 0u, kAchTabLight = 15u; // its sprites: lights, tabs, the box; then the fourth tab's
    constexpr uint32_t kBandText = kVisible, kListTexts = kVisible + 1u, kLengthText = kListTexts /* the movies' lengths, one per row */, kHelpTexts = 8u;
    constexpr uint32_t kMessageFrames = 150u;

    // --- guest memory -----------------------------------------------------------------------------------------------
    inline uint8_t *g_ram = nullptr;
    inline uint32_t rd(uint32_t a)
    {
        uint32_t v = 0u;
        std::memcpy(&v, g_ram + (a & kRamMask & ~3u), 4u);
        return v;
    }
    inline void wr(uint32_t a, uint32_t v) { std::memcpy(g_ram + (a & kRamMask & ~3u), &v, 4u); }
    inline uint8_t rd8(uint32_t a) { return g_ram[a & kRamMask]; }
    inline void wr8(uint32_t a, uint8_t v) { g_ram[a & kRamMask] = v; }
    inline float rdF(uint32_t a)
    {
        const uint32_t v = rd(a);
        float f = 0.0f;
        std::memcpy(&f, &v, 4u);
        return f;
    }
    inline uint32_t at(BlockField f, uint32_t i = 0u) { return kBlock + f + i * 4u; }
    inline uint32_t get(BlockField f, uint32_t i = 0u) { return rd(at(f, i)); }
    inline void set(BlockField f, uint32_t v, uint32_t i = 0u) { wr(at(f, i), v); }
    inline uint32_t word(Word w) { return kBlock + kBWords + w * kWordBytes; }
    inline uint32_t colour(Colour c) { return at(kBColours, c); }
    inline uint32_t sprite(uint32_t window, uint32_t i) { return rd(window + kWSprites) + i * kSpriteSize; }
    inline uint32_t text(uint32_t window, uint32_t i) { return rd(window + kWTexts) + i * kTextSize; }
    // The movies' tab came later than the others: its row and top have places of their own, and its parts are the panel's last.
    inline uint32_t rowAt(uint32_t t) { return t == kMovies ? at(kBMoviesSel) : at(kBSel, t); }
    inline uint32_t topAt(uint32_t t) { return t == kMovies ? at(kBMoviesTop) : at(kBTop, t); }
    inline uint32_t tabText(uint32_t t) { return t == kMovies ? (get(kBAch) != 0u ? kNoticeText + kNoticeTexts : kPanelTexts) : t == kAch ? kAchTabText : kTabText + t; }
    inline uint32_t tabLight(uint32_t t) { return t == kMovies ? kAchTabLight + (get(kBAch) != 0u ? 2u : 0u) : t == kAch ? kAchTabLight : kTabLights + t; }
    inline bool ours() { return get(kBState) == kMagic; }

    // --- steps ------------------------------------------------------------------------------------------------------
    struct Call
    {
        uint32_t target = 0u; // 0: nothing to call
        std::array<uint32_t, 8> a{};
        std::array<float, 4> f{};
    };
    using Step = std::function<Call()>;
    struct Run
    {
        uint32_t frame = 0u, serial = 0u;
        std::vector<Step> steps;
    };

    inline Call call(uint32_t target, std::initializer_list<uint32_t> a = {}, std::initializer_list<float> f = {})
    {
        Call c;
        c.target = target;
        std::copy(a.begin(), a.end(), c.a.begin());
        std::copy(f.begin(), f.end(), c.f.begin());
        return c;
    }
    inline Call virtualCall(uint32_t object, uint32_t slot, std::initializer_list<uint32_t> more = {}, std::initializer_list<float> f = {})
    {
        Call c = call(rd(rd(object) + slot), {}, f);
        c.a[0] = object;
        std::copy(more.begin(), more.end(), c.a.begin() + 1);
        return c;
    }

    struct Font { uint32_t w, h; };
    struct Place { uint32_t window; float x, y; };
    // Text i of a window at x, y (a corner, or the middle), made narrower when it is wider than `most`.
    inline void addText(Run &run, uint32_t window, uint32_t i, uint32_t string, float x, float y, Font font, Colour ink, bool centred, float most)
    {
        run.steps.push_back([=] {
            if (rd8(string) == 0u)
                return call(kHideText, {text(window, i)});
            return call(kSetText, {text(window, i), string, font.w, font.h, 1u, 1u}, {x, y});
        });
        run.steps.push_back([=] {
            const float width = rdF(text(window, i) + kTextWidth);
            if (rd8(string) == 0u || !(width > most))
                return Call{};
            const auto w = static_cast<uint32_t>(static_cast<float>(font.w) * most / width);
            return call(kSetText, {text(window, i), string, std::max(w, 1u), font.h, 1u, 1u}, {x, y});
        });
        run.steps.push_back([=] {
            return rd8(string) == 0u ? Call{} : call(centred ? kCentreText : kPlaceText, {window, text(window, i)}, {x, y});
        });
        run.steps.push_back([=] { return rd8(string) == 0u ? Call{} : call(kTextColour, {text(window, i), colour(ink)}); });
    }

    // addText for a string whose place is known only once the steps run (the heap gives it in the same run).
    inline void addTextAt(Run &run, uint32_t window, uint32_t i, std::function<uint32_t()> string, float x, float y, Font font, Colour ink, float most)
    {
        constexpr size_t kSteps = 4u; // of one addText
        for (size_t k = 0u; k < kSteps; ++k)
            run.steps.push_back([=] {
                Run one;
                addText(one, window, i, string(), x, y, font, ink, false, most);
                return one.steps.at(k)();
            });
    }
    // Sprite i of a window at x, y in this size; width 0: not shown. Always the same number of steps: a run may be made again after a
    // loaded save state, and what is shown may be gone then.
    inline void addSprite(Run &run, uint32_t window, uint32_t i, float x, float y, float w, float h)
    {
        const bool on = w > 0.0f;
        run.steps.push_back([=] { return on ? call(kSpriteBig, {sprite(window, i)}, {w, h}) : Call{}; });
        run.steps.push_back([=] {
            const float left = rdF(window + 0x48u) - rdF(window + 0x40u) / 2.0f, top = rdF(window + 0x4Cu) - rdF(window + 0x44u) / 2.0f;
            return on ? call(kSpriteTo, {sprite(window, i)}, {left + x, top + y}) : Call{};
        });
        run.steps.push_back([=] {
            const uint32_t s = sprite(window, i);
            return on ? call(kSpriteAt, {s}, {rdF(s + 0x0Cu) - rdF(window + 0x48u), rdF(s + 0x10u) - rdF(window + 0x4Cu)}) : Call{};
        });
        run.steps.push_back([=] { return on ? call(kSpriteTurn, {sprite(window, i)}, {0.0f}) : Call{}; });
        run.steps.push_back([=] { return virtualCall(sprite(window, i), on ? 0x18u : 0x1Cu); });
    }

    // --- the tables of a window's opening -----------------------------------------------------------------------------
    struct Table
    {
        uint32_t at;
        void sprite(int16_t picture, int16_t u, int16_t v, int16_t w, int16_t h, float x, float y, int16_t layer, uint8_t flip,
                    std::array<uint8_t, 4> rgba = {0x80, 0x80, 0x80, 0xFF}, bool middle = false, int16_t colours = 0 /* which of the picture's */)
        {
            uint8_t b[0x20] = {};
            const int16_t head[6] = {picture, static_cast<int16_t>(colours * 16), u, v, w, h};
            std::memcpy(b, head, 12u);
            std::memcpy(b + 0x0C, &x, 4u);
            std::memcpy(b + 0x10, &y, 4u);
            std::memcpy(b + 0x14, &layer, 2u);
            b[0x16] = middle ? 1u : 0u;
            b[0x17] = flip;
            std::memcpy(b + 0x18, rgba.data(), 4u);
            put(b, sizeof b);
        }
        void text(int16_t w, int16_t h, int16_t layer)
        {
            uint8_t b[0x18] = {};
            const uint32_t blank = word(kWBlank);
            std::memcpy(b, &blank, 4u);
            std::memcpy(b + 4, &w, 2u);
            std::memcpy(b + 6, &h, 2u);
            std::memcpy(b + 0x10, &layer, 2u);
            put(b, sizeof b);
        }
        void endSprites()
        {
            uint8_t b[0x20] = {};
            constexpr int16_t kEnd = -1000;
            std::memcpy(b, &kEnd, 2u);
            put(b, sizeof b);
        }
        void endTexts()
        {
            constexpr uint8_t b[0x18] = {};
            put(b, sizeof b);
        }
        // Corners, edges and middle of a box from three 32 x 32 pictures (corner, edge, middle).
        void box(int16_t corner, float x, float y, int16_t w, int16_t h, int16_t layer, std::array<uint8_t, 4> rgba)
        {
            const auto iw = static_cast<int16_t>(w - 64), ih = static_cast<int16_t>(h - 64);
            const float r = x + w - 32.0f, b = y + h - 32.0f;
            const auto edge = static_cast<int16_t>(corner + 1), middle = static_cast<int16_t>(corner + 2);
            sprite(corner, 0, 0, 32, 32, x, y, layer, 0u, rgba);
            sprite(corner, 0, 0, 32, 32, r, y, layer, 1u, rgba);
            sprite(corner, 0, 0, 32, 32, x, b, layer, 2u, rgba);
            sprite(corner, 0, 0, 32, 32, r, b, layer, 3u, rgba);
            // One unit under the corners, as in the menu's own sheets: at higher scales the paper shone through the joints.
            const auto jw = static_cast<int16_t>(iw + 2), jh = static_cast<int16_t>(ih + 2);
            sprite(edge, 0, 0, jw, 32, x + 31.0f, y, layer, 0u, rgba);
            sprite(edge, 0, 0, jw, 32, x + 31.0f, b, layer, 2u, rgba);
            sprite(edge, 0, 0, jh, 32, x, y + 31.0f, layer, 4u, rgba);
            sprite(edge, 0, 0, jh, 32, r, y + 31.0f, layer, 5u, rgba);
            sprite(middle, 0, 0, jw, jh, x + 31.0f, y + 31.0f, layer, 0u, rgba);
        }

    private:
        void put(const uint8_t *b, size_t n)
        {
            std::memcpy(g_ram + (at & kRamMask), b, n);
            at += static_cast<uint32_t>(n);
        }
    };
    constexpr std::array<uint8_t, 4> kWhite{0x80, 0x80, 0x80, 0xFF};
}
