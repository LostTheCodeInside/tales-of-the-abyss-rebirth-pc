#include "log_page.h"

#include "cutscene_skip.h"
#include "extras_menu.h"
#include "log_rows.h"
#include "text_log.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_hold.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

// The world map's code is an overlay: its functions are in a table of their own (src/overlays.cpp).
extern const uint32_t g_ps2RecompiledFunctionTableBase_field;
extern const uint32_t g_ps2RecompiledFunctionTableEnd_field;
extern PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable_field[];

// How the scene is held (SLUS-21386 addresses).
//
// Field: the game's own scripts open menu pages in the middle of an event. While one is open (menu manager +4) the field's
// update and draw do nothing, so scripts, actors, camera and message windows stand still; the opener moves the message
// windows to another layer and the manager's frame brings them back when the page is gone.
// Skit: its update and its two draws know nothing of menu pages, so they are left out here while one is open, and the
// manager brings back layer 0 where a skit's windows are on layer 3.
//
// World map: the draws stop for a menu page, the update does not (it has a state of its own for the camp menu), so it is
// left out while our page is open.
//
// A page is opened and closed by jumping from the scene's update to the game's function: that one returns to the frame
// function in the update's place, so no frame of ours is on the guest stack and a save state holds nothing of ours.
namespace toa::log_page
{
namespace
{
    constexpr uint32_t kRamMask = PS2_RAM_SIZE - 1u;
    constexpr uint32_t kFieldTick = TOA_A(0x215A30u), kSkitTick = TOA_A(0x2CE0A0u);
    constexpr uint32_t kSkitDraw = TOA_A(0x2CE020u), kSkitDraw2 = TOA_A(0x2CDF00u);
    constexpr uint32_t kWorldTick = TOA_A(0x652AD0u); // field overlay
    constexpr uint32_t kSetLayer = TOA_A(0x2A69C0u);
    constexpr uint32_t kDropCopy = TOA_A(0x2D87E0u); // the menu's opener gives the copy of the screen away, a skit's background
    constexpr uint32_t kManager = TOA_A(0x638A00u), kMenuOpen = kManager + 4u;
    constexpr uint32_t kWindows = TOA_A(0x5E55F0u), kLayerAt = 8u, kLayerList = 0x10u, kLayerFirst = 0x18u;
    constexpr uint32_t kGame = TOA_A(0x5D7808u), kModeAt = 0x3ACu, kFieldMap = TOA_A(0x5D7AE4u);
    constexpr uint32_t kTitleTick = TOA_A(0x2B1CA0u);
    constexpr uint32_t kPad = TOA_A(0x5D8078u), kHeld = 0x38u, kPressed = 0x40u, kReleased = 0x44u, kSelect = 0x100u;
    constexpr uint32_t kField = 6u, kWorld = 9u, kSkit = 0xBu, kReady = 0x8000u, kSkitLayer = 3u;
    // A skit's three lines of text (0x317530): the text object at +4, its string at +8, whether it is meant to be seen at +0xC. The object
    // has two bits at +0x50: made, shown.
    constexpr uint32_t kSkitTexts = TOA_A(0x5E5AF0u) + 0x680u, kSkitTextSize = 0xA0u, kTextBits = 0x50u, kTextMade = 4u, kTextShown = 8u;
    constexpr uint32_t kHideLine = TOA_A(0x33D4B0u), kShowLine = TOA_A(0x33D550u);
    // Bit 1: the end of the frame doubles the picture's brightness (0x32DEF0), as all 2D pictures but a skit's are made for. The skit mode
    // clears it, the field and the world map set it (0x118A00).
    constexpr uint32_t kScreen = TOA_A(0x5D802Cu), kBrightAt = 0xF9u;
    constexpr uint8_t kBright = 2u;
    PS2Runtime::RecompiledFunction g_fieldTick = nullptr, g_skitTick = nullptr, g_skitDraw = nullptr, g_skitDraw2 = nullptr, g_worldTick = nullptr, g_titleTick = nullptr, g_dropCopy = nullptr;
    bool g_selectAlone = false;  // SELECT went down with nothing else held
    uint32_t g_keySeen = 0u;     // F6 presses taken


    uint32_t load(const uint8_t *ram, uint32_t a)
    {
        uint32_t v = 0u;
        std::memcpy(&v, ram + (a & kRamMask & ~3u), 4u);
        return v;
    }
    uint32_t mode(const uint8_t *ram)
    {
        const uint32_t game = load(ram, kGame);
        return game != 0u ? load(ram, game + kModeAt) & 0xFFFFu : 0u;
    }
    uint32_t layer(const uint8_t *ram) { return ram[(kWindows + kLayerAt) & kRamMask]; }
    bool menuOpen(const uint8_t *ram) { return load(ram, kMenuOpen) != 0u; }
    bool windowShown(const uint8_t *ram)
    {
        const uint32_t list = kWindows + layer(ram) * 0x10u;
        const uint32_t first = load(ram, list + kLayerFirst);
        return first != 0u && first != list + kLayerList;
    }
    // A talk, an event or a skit is on screen and can be held.
    bool sceneToHold(const uint8_t *ram)
    {
        const uint32_t m = mode(ram);
        if (menuOpen(ram) || (m & kReady) == 0u || cutscene_skip::skipping())
            return false;
        const uint32_t which = m & 0xFFFu;
        return which == kSkit || (which == kField && load(ram, kFieldMap) != 0u && windowShown(ram)) || (which == kWorld && windowShown(ram));
    }
    bool jump(R5900Context *ctx, uint32_t target, uint32_t a0, uint32_t a1)
    {
        SET_GPR_U32(ctx, 4, a0);
        SET_GPR_U32(ctx, 5, a1);
        ctx->pc = target;
        return true;
    }

    // True: this frame's call is the page's opening.
    bool opens(const uint8_t *ram, R5900Context *ctx)
    {
        return !extras_menu::logOpen() && asked(ram) && sceneToHold(ram) && extras_menu::openLog(ctx);
    }

    void fieldTick(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kFieldTick)
        {
            text_log::walked(rdram);
            if (opens(rdram, ctx))
                return;
        }
        g_fieldTick(rdram, ctx, runtime);
    }
    // Takes one line of the skit off the screen, or brings one back: they would stand in front of the page. false: none is left to do.
    bool skitLine(const uint8_t *ram, R5900Context *ctx, bool show)
    {
        for (uint32_t i = 0u; i < 3u; ++i)
        {
            const uint32_t line = kSkitTexts + i * kSkitTextSize, object = load(ram, line + 4u);
            if (object == 0u || load(ram, line + 8u) == 0u || load(ram, object + 4u) == 0u) // without a letter (control codes only) showing sets no bit
                continue;
            const uint32_t bits = load(ram, object + kTextBits) & (kTextMade | kTextShown);
            if (show ? bits == kTextMade && ram[(line + 0xCu) & kRamMask] != 0u : bits == (kTextMade | kTextShown))
                return jump(ctx, show ? kShowLine : kHideLine, object, 0u);
        }
        return false;
    }
    void titleTick(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // the title menu: another game starts here
    {
        if (ctx->pc == kTitleTick)
            text_log::clear();
        g_titleTick(rdram, ctx, runtime);
    }
    void skitTick(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kSkitTick)
        {
            if (opens(rdram, ctx))
                return;
            uint8_t &screen = rdram[(load(rdram, kScreen) + kBrightAt) & kRamMask];
            if (menuOpen(rdram))
            {
                screen |= kBright;
                if (!skitLine(rdram, ctx, false))
                    ctx->pc = GPR_U32(ctx, 31);
                return;
            }
            if (layer(rdram) != kSkitLayer && (mode(rdram) & (kReady | 0xFFFu)) == (kReady | kSkit)) // a page was open: a few frames for the way back
            {
                screen &= static_cast<uint8_t>(~kBright);
                if (!skitLine(rdram, ctx, true))
                    jump(ctx, kSetLayer, kWindows, kSkitLayer);
                return;
            }
        }
        g_skitTick(rdram, ctx, runtime);
    }
    void dropCopy(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) // a skit has no way to get its background again
    {
        if (ctx->pc == kDropCopy && extras_menu::logComing() && (mode(rdram) & 0xFFFu) == kSkit)
        {
            ctx->pc = GPR_U32(ctx, 31);
            return;
        }
        g_dropCopy(rdram, ctx, runtime);
    }
    void worldTick(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kWorldTick)
        {
            if (opens(rdram, ctx))
                return;
            if (extras_menu::logOpen())
            {
                ctx->pc = GPR_U32(ctx, 31);
                return;
            }
        }
        g_worldTick(rdram, ctx, runtime);
    }
    template <uint32_t Address, PS2Runtime::RecompiledFunction &Game>
    void unlessHeld(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == Address && menuOpen(rdram))
        {
            ctx->pc = GPR_U32(ctx, 31);
            return;
        }
        Game(rdram, ctx, runtime);
    }
}

// SELECT + START is the port's settings panel, so SELECT counts when it is let go again alone.
bool asked(const uint8_t *ram)
{
    const uint32_t keys = ps2x::hold::logKeyPresses.load(std::memory_order_relaxed);
    const bool key = keys != g_keySeen;
    g_keySeen = keys;
    const uint32_t pad = load(ram, kPad);
    if (pad == 0u)
        return key;
    const uint32_t held = load(ram, pad + kHeld);
    if ((load(ram, pad + kPressed) & kSelect) != 0u)
        g_selectAlone = (held & ~kSelect) == 0u && (extras_menu::logOpen() || sceneToHold(ram)); // not the press that starts a skit
    else if ((held & ~kSelect) != 0u)
        g_selectAlone = false;
    const bool tap = g_selectAlone && (load(ram, pad + kReleased) & kSelect) != 0u;
    if (tap || (held & kSelect) == 0u)
        g_selectAlone = false;
    return key || tap;
}

// --- the list ---------------------------------------------------------------------------------------------------------
using namespace extras_menu::page;
namespace
{
    struct Look
    {
        float x, y;
        int16_t w, h, pitch, nameW;
        uint32_t rows;
        Font font;
    };
    constexpr Look kCamp{kListX, kListY, kListW, kListH, 22, 82, 16u, {13u, 17u}}, kTalk{24.0f, 32.0f, 592, 396, 26, 104, 14u, {16u, 19u}};
    constexpr uint32_t kMostRows = 16u;
    static_assert(kCamp.rows <= kMostRows && kTalk.rows <= kMostRows);
    constexpr int16_t kFirstRow = kBand + 3, kLeftEdge = 14, kRightEdge = 24;
    constexpr const char *kGap = "    "; // between two answers
#ifdef TOA_REGION_JP
    constexpr const char *kNothing = "\x82\xDC\x82\xBE\x82\xA0\x82\xE8\x82\xDC\x82\xB9\x82\xF1";
#else
    constexpr const char *kNothing = "No lines yet";
#endif
    // Sprites of the window: the scroll line and its handle, the arrows, then one line and one light a row. Texts: the band, names, texts.
    constexpr uint32_t kLines = 4u, kLights = kLines + kMostRows, kNames = 1u, kTexts0 = kNames + kMostRows;
    // Our strings on the game's heap.
    constexpr uint32_t kNameBytes = 0x20u, kTextBytes = 0x70u, kRowBytes = kNameBytes + kTextBytes;
    constexpr uint32_t kSpriteTo = TOA_A(0x349840u), kSpriteBig = TOA_A(0x368580u), kSpriteAt = TOA_A(0x33F300u), kSpriteTurn = TOA_A(0x33F170u);
    constexpr uint32_t kPlainReset = TOA_A(0x349260u);
#ifdef TOA_REGION_JP
    constexpr bool kSjis = true;
#else
    constexpr bool kSjis = false;
#endif

    const Look &look() { return get(kBTalk) != 0u ? kTalk : kCamp; }
    float textRoom(const Look &l) { return static_cast<float>(l.w - kLeftEdge - l.nameW - kRightEdge); }
    std::vector<Row> g_rows; // made when the page opens

    // The width of a letter, for a font 23 units wide, as the game measures its texts.
    float letterWidth(uint8_t c, uint8_t second)
    {
        constexpr float kFull = 23.0f, kWider = 1.25f;
        if (c == 0x0Bu) // a button; SELECT and START take two places
            return second == 0x11u || second == 0x12u ? 2.0f * kFull : kFull;
#ifdef TOA_REGION_JP
        constexpr uint32_t kWidths = 0x5504A0u; // three tables, for the letters 0x8140.., 0x8240.. and 0x8340..
        if (c < 0x80u) // shown as the wide letter
        {
            const bool upper = c >= 'A' && c <= 'Z', lower = c >= 'a' && c <= 'z', digit = c >= '0' && c <= '9';
            second = upper || digit ? static_cast<uint8_t>(c + 0x1Fu) : lower ? static_cast<uint8_t>(c + 0x20u) : uint8_t{0x40u};
            c = upper || lower || digit ? 0x82u : 0x81u;
        }
        return c >= 0x81u && c <= 0x83u && second >= 0x40u ? kWider * rdF(rd(kWidths + (c - 0x81u) * 4u) + (second - 0x40u) * 4u) : kFull;
#else
        constexpr uint32_t kDigits = 0x5BAFA0u, kUpper = 0x5BAF8Cu, kLower = 0x5BAF7Cu, kOthers = 0x5BB170u;
        if (c == ' ')
            return kWider * 8.0f;
        if (const uint32_t table = c >= '0' && c <= '9' ? kDigits : c >= 'A' && c <= 'Z' ? kUpper : c >= 'a' && c <= 'z' ? kLower : 0u; table != 0u)
            return kWider * rdF(table + c * 4u);
        for (uint32_t row = kOthers; rd8(row) != 0u; row += 8u)
            if (rd8(row) == c)
                return kWider * rdF(row + 4u);
        return kFull;
#endif
    }
    float width(const std::string &s, uint32_t fontWidth)
    {
        float w = 0.0f;
        for (size_t i = 0u; i < s.size(); i += letterSize(s, i, kSjis))
            w += letterWidth(static_cast<uint8_t>(s[i]), i + 1u < s.size() ? static_cast<uint8_t>(s[i + 1u]) : uint8_t{0u}) *
                 static_cast<float>(fontWidth) / 23.0f + (kSjis ? 1.0f : 0.0f);
        return w;
    }

    uint32_t stringAt(uint32_t row, bool name) // an empty string when the game's heap had no room
    {
        const uint32_t base = get(kBLogText);
        return base == 0u ? kBlock + kBLogText + 4u : base + row * kRowBytes + (name ? 0u : kNameBytes);
    }
    void writeString(uint32_t to, const std::string &s, uint32_t bytes)
    {
        if (get(kBLogText) == 0u)
            return;
        size_t n = 0u;
        while (n < s.size() && n + letterSize(s, n, kSjis) < bytes)
            n += letterSize(s, n, kSjis);
        std::memset(g_ram + (to & kRamMask), 0, bytes);
        std::memcpy(g_ram + (to & kRamMask), s.data(), n);
    }


    // What a row of the screen shows, in the window's own units.
    struct Shown
    {
        std::string name, text;
        Colour nameInk = kRed, textInk = kInk;
        float nameX = kLeftEdge, textX = 0.0f, nameMost = 0.0f, textMost = 0.0f;
        float lineX = 0.0f, lineW = 0.0f, lightX = 0.0f, lightW = 0.0f; // width 0: none
    };
    Shown show(uint32_t r)
    {
        const Look &l = look();
        Shown s;
        s.textX = static_cast<float>(kLeftEdge + l.nameW);
        s.nameMost = static_cast<float>(l.nameW) - 6.0f;
        s.textMost = textRoom(l) + 6.0f;
        const uint32_t i = get(kBTop, kLog) + r;
        if (g_rows.empty() && r == 0u)
        {
            s.text = kNothing;
            s.textX = kLeftEdge;
            s.textInk = kSoft;
        }
        if (r >= l.rows || i >= g_rows.size())
            return s;
        const Row &row = g_rows[i];
        s.text = row.text;
        switch (row.type)
        {
        case Row::Type::Heading:
            s.textX = kLeftEdge;
            s.textMost = static_cast<float>(l.w - kLeftEdge - kRightEdge);
            s.textInk = kSoft;
            s.lineX = s.textX + (s.text.empty() ? 0.0f : std::min(width(s.text, l.font.w), s.textMost) + 10.0f);
            s.lineW = std::max(static_cast<float>(l.w - kRightEdge) - s.lineX, 0.0f);
            s.lineW = s.lineW < 16.0f ? 0.0f : s.lineW;
            break;
        case Row::Type::Text:
            s.name = row.name;
            s.textInk = row.system ? kDeep : kInk;
            break;
        case Row::Type::Choice: // all answers, and the one taken once more on a light over them
            s.textInk = kSoft;
            for (size_t o = 0u; o < row.options.size(); ++o)
            {
                if (static_cast<int>(o) == row.picked)
                {
                    s.name = row.options[o];
                    s.nameInk = kInk;
                    s.nameX = s.textX + width(s.text, l.font.w);
                    s.nameMost = s.textMost;
                    s.lightX = s.nameX - 6.0f;
                    s.lightW = width(s.name, l.font.w) + 12.0f;
                }
                s.text += row.options[o] + (o + 1u < row.options.size() ? kGap : "");
            }
            break;
        }
        return s;
    }
    // Always the same number of steps: a run may be made again after a loaded save state, and the log is empty then.
    void addSprite(Run &run, uint32_t i, float x, float y, float w, float h)
    {
        const bool on = w > 0.0f;
        run.steps.push_back([=] { return on ? call(kSpriteBig, {sprite(kLogWindow, i)}, {w, h}) : Call{}; });
        run.steps.push_back([=] {
            const float left = rdF(kLogWindow + 0x48u) - rdF(kLogWindow + 0x40u) / 2.0f, top = rdF(kLogWindow + 0x4Cu) - rdF(kLogWindow + 0x44u) / 2.0f;
            return on ? call(kSpriteTo, {sprite(kLogWindow, i)}, {left + x, top + y}) : Call{};
        });
        run.steps.push_back([=] {
            const uint32_t s = sprite(kLogWindow, i);
            return on ? call(kSpriteAt, {s}, {rdF(s + 0x0Cu) - rdF(kLogWindow + 0x48u), rdF(s + 0x10u) - rdF(kLogWindow + 0x4Cu)}) : Call{};
        });
        run.steps.push_back([=] { return on ? call(kSpriteTurn, {sprite(kLogWindow, i)}, {0.0f}) : Call{}; });
        run.steps.push_back([=] { return virtualCall(sprite(kLogWindow, i), on ? 0x18u : 0x1Cu); });
    }
}

void readRows()
{
    const Look &l = look();
    const uint32_t font = l.font.w;
#ifdef TOA_REGION_JP
    static const Words words{"\x83\x58\x83\x4C\x83\x62\x83\x67\x81\x46", "\x81\x41\x83\x58\x83\x4C\x83\x62\x83\x76", "\x90\xED\x93\xAC",
                             "\x83\x8F\x81\x5B\x83\x8B\x83\x68\x83\x7D\x83\x62\x83\x76", "\x83\x58\x83\x4C\x83\x62\x83\x76"};
#else
    static const Words words{"Skit: ", ", skipped", "Battle", "World Map", "Skipped"};
#endif
    const Width measure = [font](const std::string &s) { return width(s, font); };
    g_rows = makeRows(text_log::lines(), textRoom(l), static_cast<float>(l.w - kLeftEdge - kRightEdge), measure(kGap), measure, words, kSjis);
}
uint32_t rowCount() { return static_cast<uint32_t>(g_rows.size()); }
uint32_t visibleRows() { return look().rows; }
void clampTop() { set(kBTop, std::min(get(kBTop, kLog), rowCount() - std::min(rowCount(), visibleRows())), kLog); }
bool scroll(uint32_t repeat)
{
    const uint32_t was = get(kBTop, kLog), page = visibleRows() - 1u;
    const uint32_t up = (repeat & kPageUp) != 0u ? page : (repeat & kUp) != 0u ? 1u : 0u;
    const uint32_t down = up != 0u ? 0u : (repeat & kPageDown) != 0u ? page : (repeat & kDown) != 0u ? 1u : 0u;
    set(kBTop, was - std::min(was, up) + down, kLog);
    clampTop();
    return get(kBTop, kLog) != was;
}
Place place() { return {kLogWindow, look().x, look().y}; }

// --- a question behind the page ---------------------------------------------------------------------------------------
// The message manager takes a talk's windows off the screen when the page opens (its layer changes), but two things of a question's window do
// not come and go with it:
// - The hand with its light. The window shows them itself when its flag says they are not up, so they are taken off the way the window does it
//   at its end (0x29E130, 0x29D710): the hand's own hide, and the flag to 0.
// - The answers. They are drawn while the question's own text counts as shown, and showing it again sets that bit only when it has a letter
//   (0x33D550); above bare answers it is empty lines. The bit is put back, as the text had it when it was made (0x33D600).
namespace
{
    struct Question { uint32_t window, hand, flag; }; // the class, the hand's window object, "the hand is up"
    constexpr Question kQuestions[] = {{TOA_A(0x5D16D0u), 0x8D0u, 0x9F0u}, {TOA_A(0x5D1720u), 0x31E0u, 0x3300u}, {TOA_A(0x5D1680u), 0x31E0u, 0x3300u}};
    constexpr uint32_t kWindowClass = 0x5E4u, kWindowTexts = 0x150u, kWindowTextCount = 0x15Cu, kMostWindows = 12u;

    // The windows of the talk's layer, in the game's own order (a map by number: left, right, parent, number, window; 0x296C90).
    std::array<uint32_t, kMostWindows> windowsOf(const uint8_t *ram)
    {
        std::array<uint32_t, kMostWindows> out{};
        const uint32_t end = kWindows + kLayerList;
        uint32_t node = load(ram, kWindows + kLayerFirst);
        for (uint32_t i = 0u; i < kMostWindows && node != 0u && node != end; ++i)
        {
            out[i] = load(ram, node + 0x10u);
            uint32_t next = load(ram, node + 4u);
            if (next != 0u)
                for (uint32_t left = load(ram, next), n = 0u; left != 0u && n < 32u; left = load(ram, next), ++n)
                    next = left;
            else
            {
                uint32_t up = load(ram, node + 8u) & ~1u;
                for (uint32_t n = 0u; n < 32u && node != load(ram, up) ; ++n)
                    node = up, up = load(ram, node + 8u) & ~1u;
                next = up;
            }
            node = next;
        }
        return out;
    }
}
// --- windows of their own in front of the page --------------------------------------------------------------------------
// The name of a place on the world map with "Enter" under it, the name of a map in the field and the offer of a skit are not the message
// manager's. The game takes them off where it opens a menu (0x2FF8C0 field, 0x656F40 world map), but the world map's two stay up during a skit.
// The field and the world map show theirs again in their next update. A skit has no such update, so what was up is shown again when the page closes.
namespace
{
    constexpr uint32_t kWorldWork = TOA_A(0x5D9008u), kHidePlace = TOA_A(0x2B7B20u), kHideMapName = TOA_A(0x2B4500u), kMapNameAt = 0x260u;
    constexpr uint32_t kOffer = TOA_A(0x5E5AF0u), kOfferBits = 0x4E0u, kHideOffer = TOA_A(0x31BAE0u);
    constexpr uint32_t kShowPart = TOA_A(0x2AC3C0u), kShowName = TOA_A(0x2ABB00u);     // sets its flag, when there is something to see
    constexpr uint32_t kSettlePart = TOA_A(0x2AC2D0u), kSettleName = TOA_A(0x2AB9F0u); // (it, 0): on or off the screen, as its flag says
#ifdef TOA_REGION_JP
    constexpr uint32_t kPlaceAt = 0x84D84u;
#else
    constexpr uint32_t kPlaceAt = 0x84D94u;
#endif
    // A place's window: six pictures and two texts, each with a flag "shown".
    constexpr uint32_t kPlaces = 2u, kParts = 6u, kPartAt = 0x50u, kPartSize = 0x90u, kPartShown = 0x61u;
    constexpr uint32_t kNamesOfPlace = 2u, kNameAt = 0x3B0u, kNameSize = 0xA0u, kNameShown = 0xCu;

    uint32_t placeWindow(uint32_t i) // 0: no world map here
    {
        const uint32_t game = rd(kGame), modes = game != 0u ? rd(game + kModeAt) : 0u; // now, and in the upper half the one before
        const uint32_t now = modes & 0xFFFu, before = modes >> 16 & 0xFFFu;
        const uint32_t work = now == kWorld || (now == kSkit && before == kWorld) ? rd(kWorldWork) : 0u;
        return work != 0u ? rd(work + kPlaceAt + i * 4u) : 0u;
    }
    bool placeShown(uint32_t window)
    {
        bool shown = false;
        for (uint32_t p = 0u; p < kParts; ++p)
            shown |= rd8(window + kPartAt + p * kPartSize + kPartShown) != 0u;
        for (uint32_t n = 0u; n < kNamesOfPlace; ++n)
            shown |= rd8(window + kNameAt + n * kNameSize + kNameShown) != 0u;
        return shown;
    }
}
static void addHideOthers(Run &run)
{
    run.steps.push_back([] { set(kBPlaces, 0u); return Call{}; });
    for (uint32_t i = 0u; i < kPlaces; ++i)
        run.steps.push_back([i] {
            const uint32_t window = placeWindow(i);
            if (window == 0u || !placeShown(window))
                return Call{};
            set(kBPlaces, get(kBPlaces) | 1u << i);
            return call(kHidePlace, {window});
        });
    run.steps.push_back([] {
        const uint32_t field = (mode(g_ram) & 0xFFFu) == kField ? rd(kFieldMap) : 0u, names = field != 0u ? rd(field + kMapNameAt) : 0u;
        return names != 0u ? call(kHideMapName, {names}) : Call{};
    });
    run.steps.push_back([] { return (rd(kOffer + kOfferBits) & kTextShown) != 0u ? call(kHideOffer, {kOffer}) : Call{}; });
}
static void addShowOthers(Run &run)
{
    for (uint32_t i = 0u; i < kPlaces; ++i)
    {
        const auto each = [&run, i](uint32_t offset, uint32_t target) {
            run.steps.push_back([=] {
                const uint32_t window = (get(kBPlaces) >> i & 1u) != 0u ? placeWindow(i) : 0u;
                return window != 0u ? call(target, {window + offset, 0u}) : Call{};
            });
        };
        for (uint32_t p = 0u; p < kParts; ++p)
            each(kPartAt + p * kPartSize, kShowPart), each(kPartAt + p * kPartSize, kSettlePart);
        for (uint32_t n = 0u; n < kNamesOfPlace; ++n)
            each(kNameAt + n * kNameSize, kShowName), each(kNameAt + n * kNameSize, kSettleName);
    }
}

void addHold(Run &run)
{
    addHideOthers(run);
    for (uint32_t i = 0u; i < 2u; ++i) // one question at a time; two, to be sure
        run.steps.push_back([] {
            for (const uint32_t window : windowsOf(g_ram))
                for (const Question &q : kQuestions)
                    if (window != 0u && rd(window + kWindowClass) == q.window && rd8(window + q.flag) != 0u)
                    {
                        wr8(window + q.flag, 0u);
                        return virtualCall(window + q.hand, 0x28u);
                    }
            return Call{};
        });
}
void addRelease(Run &run)
{
    addShowOthers(run);
    run.steps.push_back([] {
        for (const uint32_t window : windowsOf(g_ram))
            for (uint32_t i = 0u; window != 0u && i < std::min(rd(window + kWindowTextCount), 3u); ++i)
            {
                const uint32_t text = rd(window + kWindowTexts + i * 4u), object = text != 0u ? rd(text + 4u) : 0u;
                if (object != 0u && rd(text + 8u) != 0u && rd(object + 4u) == 0u && (rd(object + kTextBits) & (kTextMade | kTextShown)) == kTextMade)
                    wr(object + kTextBits, rd(object + kTextBits) | kTextShown);
            }
        return Call{};
    });
}

void addReset(Run &run, R5900Context *ctx)
{
    run.steps.push_back([] { return call(kAlloc, {kMostRows * kRowBytes}); });
    run.steps.push_back([=] {
        const uint32_t strings = GPR_U32(ctx, 2);
        if (strings != 0u && (strings & kRamMask) + kMostRows * kRowBytes <= PS2_RAM_SIZE)
        {
            std::memset(g_ram + (strings & kRamMask), 0, kMostRows * kRowBytes);
            set(kBLogText, strings);
        }
        wr(kLogWindow, kPlainClass);
        return call(kPlainReset, {kLogWindow});
    });
}
void tables(Table &t, uint32_t &texts)
{
    const Look &l = look();
    const float barX = l.w - 16.0f, barY = kFirstRow + 4.0f, w = l.w, h = l.h;
    const auto barH = static_cast<int16_t>(l.pitch * static_cast<int>(l.rows) - 12);
    t.sprite(35, 0, 0, 8, barH, barX, barY, -3, 0u);
    t.sprite(36, 0, 0, 8, barH, barX, barY, -4, 0u);
    t.sprite(37, 0, 0, 24, 24, w - 24.0f, kBand / 2.0f, -3, 2u, kWhite, true);
    t.sprite(37, 0, 0, 24, 24, w / 2.0f - 7.0f, h + 7.0f, -3, 0u, kWhite, true);
    for (uint32_t r = 0u; r < kMostRows; ++r)
        t.sprite(4, 0, 0, 200, 8, 0.0f, 0.0f, -2, 0u);
    for (uint32_t r = 0u; r < kMostRows; ++r)
        t.sprite(32, 0, 0, 32, 20, 0.0f, 0.0f, -4, 0u, {0x80, 0x79, 0xE0, 0xFF});
    t.sprite(3, 0, 0, l.w, kBand, 0.0f, 0.0f, -1, 0u);
    t.box(20, 0.0f, 0.0f, l.w, l.h, 0, kWhite);
    t.endSprites();
    texts = t.at;
    t.text(18, 20, -4);
    for (uint32_t r = 0u; r < kMostRows; ++r)
        t.text(static_cast<int16_t>(l.font.w), static_cast<int16_t>(l.font.h), -5); // over the light
    for (uint32_t r = 0u; r < kMostRows; ++r)
        t.text(static_cast<int16_t>(l.font.w), static_cast<int16_t>(l.font.h), -3); // under it
    t.endTexts();
}
void addTitle(Run &run) { addText(run, kLogWindow, 0u, word(kWLog), 14.0f, 3.0f, {0x12u, 0x14u}, kCream, false, 200.0f); }
// addText for a string of ours: its place is known only once the steps run (the heap gives it in the same run).
static void addRowText(Run &run, uint32_t i, uint32_t row, bool name, float x, float y, Font font, Colour ink, float most)
{
    constexpr size_t kSteps = 4u; // of one addText
    for (size_t k = 0u; k < kSteps; ++k)
        run.steps.push_back([=] {
            Run one;
            addText(one, kLogWindow, i, stringAt(row, name), x, y, font, ink, false, most);
            return one.steps.at(k)();
        });
}
void addRows(Run &run)
{
    const Look &l = look();
    for (uint32_t r = 0u; r < kMostRows; ++r)
    {
        const Shown s = show(r);
        const float row = static_cast<float>(kFirstRow + static_cast<int>(r) * l.pitch), y = row + static_cast<float>(l.pitch - static_cast<int>(l.font.h)) / 2.0f;
        run.steps.push_back([=] {
            writeString(stringAt(r, true), s.name, kNameBytes);
            writeString(stringAt(r, false), s.text, kTextBytes);
            return Call{};
        });
        addRowText(run, kNames + r, r, true, s.nameX, y, l.font, s.nameInk, s.nameMost);
        addRowText(run, kTexts0 + r, r, false, s.textX, y, l.font, s.textInk, s.textMost);
        addSprite(run, kLines + r, s.lineX, row + static_cast<float>(l.pitch) / 2.0f - 3.0f, s.lineW, 8.0f);
        addSprite(run, kLights + r, s.lightX, row + 1.0f, s.lightW, static_cast<float>(l.pitch) - 2.0f);
    }
    run.steps.push_back([] {
        const Look &now = look();
        return call(kScrollBar, {kLogWindow, sprite(kLogWindow, 0u), static_cast<uint32_t>(now.w - 16), static_cast<uint32_t>(kFirstRow + 4),
                                 static_cast<uint32_t>(now.pitch) * now.rows - 12u, rowCount(), now.rows}, {static_cast<float>(get(kBTop, kLog))});
    });
}

void install(PS2Runtime &runtime)
{
    struct Binding
    {
        uint32_t address;
        PS2Runtime::RecompiledFunction *game;
        PS2Runtime::RecompiledFunction ours;
    };
    const Binding bindings[] = {
        {kFieldTick, &g_fieldTick, &fieldTick},
        {kTitleTick, &g_titleTick, &titleTick}, // over title_menu's
        {kSkitTick, &g_skitTick, &skitTick},
        {kDropCopy, &g_dropCopy, &dropCopy},
        {kSkitDraw, &g_skitDraw, &unlessHeld<kSkitDraw, g_skitDraw>},
        {kSkitDraw2, &g_skitDraw2, &unlessHeld<kSkitDraw2, g_skitDraw2>},
    };
    for (const Binding &b : bindings)
    {
        *b.game = runtime.lookupFunction(b.address);
        if (*b.game == nullptr || *b.game == b.ours)
        {
            std::fprintf(stderr, "[log-page] off: 0x%X is missing from the table\n", b.address);
            return;
        }
    }
    PS2Runtime::RecompiledFunction *world = nullptr;
    if (kWorldTick >= g_ps2RecompiledFunctionTableBase_field && kWorldTick < g_ps2RecompiledFunctionTableEnd_field)
        world = &g_ps2RecompiledFunctionTable_field[(kWorldTick - g_ps2RecompiledFunctionTableBase_field) >> 2];
    if (world == nullptr || *world == nullptr)
    {
        std::fprintf(stderr, "[log-page] off: 0x%X is missing from the table\n", kWorldTick);
        return;
    }
    for (const Binding &b : bindings)
        if (!runtime.replaceFunction(b.address, b.ours))
        {
            for (const Binding &c : bindings)
                runtime.replaceFunction(c.address, *c.game);
            std::fprintf(stderr, "[log-page] off: 0x%X could not be replaced\n", b.address);
            return;
        }
    g_worldTick = *world;
    *world = &worldTick;
    std::fprintf(stderr, "[log-page] on\n");
}
}
