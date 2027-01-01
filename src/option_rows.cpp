#include "option_rows.h"

#include "guest_run.h"

#include "../launcher/config.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_save_state.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

// How it hangs together (SLUS-21386 addresses).
//
// The page (0x37B490 reads the pad) shows eight rows of a list. What stands in row r is table[r + scroll], a table of numbers
// at 0x5BA830 that the page's functions read: 0x37D090 draws, 0x37C430 moves the cursor, 0x37C0A0 takes a choice. Our order
// is a table of our own, in the coroutine's frame on the guest stack: for the length of a call the list's scroll is set so
// that table[r + scroll] falls into it, and set back after. In our rows it names the game's rows 9, 10 and 11, plain
// On / Off rows (11 is not in the USA list) that stand so far down that they are never on the screen together with ours; the row's own words and its
// value come after the game's function. No picture and no text is added, so the page of an older save state goes on as well.
// The step from row to row, the scroll bar and the help lines go by our own count.
namespace toa::options
{
using namespace extras_menu::page;
namespace
{
    namespace gr = guest_run;

    constexpr uint32_t kPad = TOA_A(0x37B490u), kKind = TOA_A(0x37C070u), kChoose = TOA_A(0x37C0A0u), kCursorRow = TOA_A(0x37C430u);
    constexpr uint32_t kDraw = TOA_A(0x37D090u), kScroll = TOA_A(0x37E260u), kHelp = TOA_A(0x37E770u), kDefault = TOA_A(0x328440u);
    constexpr uint32_t kResume = kScroll + 4u;
    constexpr uint32_t kRowKinds = TOA_A(0x5BA830u), kLabelInk = TOA_A(0x5D6920u);
    constexpr uint32_t kRightText = TOA_A(0x346380u), kPlaceSprite = TOA_A(0x346650u);

    // the page and its list
    constexpr uint32_t kPList = 0x140u, kPHelp = 0x1F0u, kPCursor = 0x570u, kPState = 0x694u, kPRow = 0x698u;
    constexpr uint32_t kLScroll = 0xA0u, kShown = 8u;

    // what stands in the rows: the game's numbers in the game's order, and ours
    constexpr uint32_t kOurs = 0x40u;
    constexpr uint32_t kOrder[] = {0u, kOurs + AutoText, 1u, kOurs + Encounters, kOurs + SmallMap, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 10u,
#ifdef TOA_REGION_JP
                                   11u,
#endif
                                   12u};
    constexpr uint32_t kRows = static_cast<uint32_t>(std::size(kOrder)), kMost = kRows - kShown;
    struct Row
    {
        uint32_t at, stands, dot; // its place in kOrder, the game's row whose pieces it has, that row's red dot
        const char *key, *env, *label, *help;
    };
#ifdef TOA_REGION_JP
    constexpr uint32_t kLabelW = 0x13u, kLabelH = 0x17u, kHelpFont = 0x14u;
    constexpr float kRowY = 4.0f, kDotX = 224.0f;
    constexpr Row kOurRows[kOptions] = {
        {1u, 9u, 45u, "AutoText", "TOA_AUTO_TEXT", "\x83\x81\x83\x62\x83\x5A\x81\x5B\x83\x57\x8E\xA9\x93\xAE\x91\x97\x82\xE8",
         "\x83\x49\x83\x93\x82\xC9\x82\xB7\x82\xE9\x82\xC6\x81\x41\x83\x81\x83\x62\x83\x5A\x81\x5B\x83\x57\x82\xF0\x8E\xA9\x93\xAE\x82\xC5\x91\x97\x82\xE8\x82\xDC\x82\xB7\x81\x42"},
        {3u, 10u, 48u, "Encounters", "TOA_ENCOUNTERS", "\x83\x47\x83\x93\x83\x4A\x83\x45\x83\x93\x83\x67",
         "\x93\x47\x82\xC6\x82\xCC\x83\x47\x83\x93\x83\x4A\x83\x45\x83\x93\x83\x67\x82\xCC\x83\x49\x83\x93\x81\x5E\x83\x49\x83\x74\x82\xF0\x90\xDD\x92\xE8\x82\xB5\x82\xDC\x82\xB7\x81\x42\n"
         "\x83\x49\x83\x74\x82\xC5\x82\xE0\x81\x41\x83\x58\x83\x67\x81\x5B\x83\x8A\x81\x5B\x8F\xE3\x82\xCC\x90\xED\x93\xAC\x82\xCD\x94\xAD\x90\xB6\x82\xB5\x82\xDC\x82\xB7\x81\x42"},
        {4u, 11u, 51u, "SmallMap", "PS2X_SMALL_MAP", "\x83\x7E\x83\x6A\x83\x7D\x83\x62\x83\x76",
         "\x92\xAC\x82\xE2\x83\x5F\x83\x93\x83\x57\x83\x87\x83\x93\x82\xC5\x83\x7E\x83\x6A\x83\x7D\x83\x62\x83\x76\x82\xF0\x95\x5C\x8E\xA6\x82\xB5\x82\xDC\x82\xB7\x81\x42"},
    };
    constexpr const char *kNoMap = "\x82\xB1\x82\xCC\x95\x60\x89\xE6\x95\xFB\x8E\xAE\x82\xC5\x82\xCD\x83\x7E\x83\x6A\x83\x7D\x83\x62\x83\x76\x82\xF0\x8E\x67\x82\xA6\x82\xDC\x82\xB9\x82\xF1\x81\x42";
#else
    constexpr uint32_t kLabelW = 0x10u, kLabelH = 0x14u, kHelpFont = 0x12u;
    constexpr float kRowY = 3.0f, kDotX = 226.0f;
    constexpr Row kOurRows[kOptions] = {
        {1u, 9u, 45u, "AutoText", "TOA_AUTO_TEXT", "Text Auto-Advance", "Turn on to advance dialogue text automatically."},
        {3u, 10u, 48u, "Encounters", "TOA_ENCOUNTERS", "Encounters", "Turn enemy encounters on or off.\nStory battles still take place."},
        {4u, 11u, 51u, "SmallMap", "PS2X_SMALL_MAP", "Mini Map", "Show a small map in the corner\nof towns and dungeons."},
    };
    constexpr const char *kNoMap = "The mini map needs the\nnative renderer.";
#endif
    constexpr float kRowPitch = 30.0f, kDotStep = 85.0f, kLabelRight = 214.0f;

    // the coroutine's frame
    constexpr uint32_t kFScroll = gr::kOwn /* of the list, while the order is ours */, kFKinds = gr::kOwn + 0x10u,
                       kFString = kFKinds + kRows * 4u + 8u, kStringBytes = 0x70u;
    constexpr uint32_t kFrameSize = 0x130u;
    static_assert(kFString + kStringBytes <= kFrameSize);
    enum Kind : uint32_t { kRunDraw = 1u, kRunDrawTrue /* and return 1 */, kRunCursor, kRunChoose, kRunHelp, kRunPad };

    std::atomic<bool> g_on[kOptions] = {true, true, true};
    std::filesystem::path g_ini;
    bool g_oldKey = false; // the old "No encounters" is still to be cleared in toa.ini
    bool g_enabled = true;
    // EE thread only
    PS2Runtime::RecompiledFunction g_pad = nullptr, g_choose = nullptr, g_cursor = nullptr, g_draw = nullptr, g_help = nullptr, g_default = nullptr;
    uint32_t g_drawn = 0u, g_loads = 0u; // the values on the screen, and the save states loaded when they were drawn

    uint32_t values() { return (on(AutoText) ? 1u : 0u) | (on(Encounters) ? 2u : 0u) | (on(SmallMap) ? 4u : 0u); }
    void choose(Option option, bool value)
    {
        if (on(option) == value)
            return;
        set(option, value);
        store(option);
    }

    uint32_t scrollOf(uint32_t list) { return std::min(rd(list + kLScroll), kMost); }
    bool lent(uint32_t list) { return rd(list + kLScroll) > kRows; } // the scroll is ours just now: a call from inside
    uint32_t kindAt(uint32_t list, uint32_t row)
    {
        const uint32_t i = scrollOf(list) + row;
        return i < kRows ? kOrder[i] : kOrder[kRows - 1u];
    }
    // The option in this row of the screen, or -1.
    int optionAt(uint32_t list, uint32_t row)
    {
        const uint32_t kind = kindAt(list, row);
        return kind >= kOurs ? static_cast<int>(kind - kOurs) : -1;
    }

    // --- steps --------------------------------------------------------------------------------------------------------
    void putString(uint32_t f, const char *s)
    {
        std::memcpy(g_ram + ((f + kFString) & kRamMask), s, std::min<size_t>(std::strlen(s) + 1u, kStringBytes));
    }
    // One of the game's functions with our order of the rows.
    void lend(Run &run, uint32_t list, std::function<Call()> inner)
    {
        const uint32_t f = run.frame;
        run.steps.push_back([=] {
            for (uint32_t i = 0u; i < kRows; ++i)
                wr(f + kFKinds + i * 4u, kOrder[i] >= kOurs ? kOurRows[kOrder[i] - kOurs].stands : kOrder[i]);
            const uint32_t scroll = scrollOf(list);
            wr(f + kFScroll, scroll);
            wr(list + kLScroll, (f + kFKinds - kRowKinds) / 4u + scroll);
            return inner();
        });
        run.steps.push_back([=] {
            wr(list + kLScroll, rd(f + kFScroll));
            return Call{};
        });
    }
    void addDraw(Run &run, uint32_t list)
    {
        const uint32_t f = run.frame;
        lend(run, list, [=] { return call(kDraw, {list}); });
        for (int o = 0; o < kOptions; ++o)
        {
            const Row &r = kOurRows[o];
            const auto row = [=, at = r.at] { return at - scrollOf(list); }; // kShown or more: scrolled away
            const auto y = [=] { return kRowY + kRowPitch * static_cast<float>(row()); };
            run.steps.push_back([=, s = r.label] {
                if (row() >= kShown)
                    return Call{};
                putString(f, s);
                return call(kSetText, {text(list, row()), f + kFString, kLabelW, kLabelH, 0u, 1u}, {0.0f, 0.0f});
            });
            run.steps.push_back([=] { return row() < kShown ? call(kTextColour, {text(list, row()), kLabelInk}) : Call{}; });
            run.steps.push_back([=] { return row() < kShown ? call(kRightText, {list, text(list, row())}, {kLabelRight, y()}) : Call{}; });
            run.steps.push_back([=, dot = r.dot] {
                return row() < kShown ? call(kPlaceSprite, {list, sprite(list, dot)}, {kDotX + (on(static_cast<Option>(o)) ? 0.0f : kDotStep), y()}) : Call{};
            });
        }
        run.steps.push_back([=] {
            return call(kScrollBar, {list, rd(list + kWSprites), 0x246u, 0u, 0xF2u, kRows, kShown}, {static_cast<float>(scrollOf(list))});
        });
        run.steps.push_back([] {
            g_drawn = values();
            g_loads = ps2x::savestate::loadCount();
            return Call{};
        });
    }
    void addCursor(Run &run, uint32_t list, uint32_t cursor, uint32_t row, uint32_t flag)
    {
        lend(run, list, [=] { return call(kCursorRow, {list, cursor, row, flag}); });
        run.steps.push_back([=] {
            const int o = optionAt(list, row);
            return o < 0 ? Call{} : call(kCursorTo, {cursor, on(static_cast<Option>(o)) ? 0u : 1u, 1u, 0u});
        });
    }
    void addHelp(Run &run, uint32_t help, std::function<uint32_t()> kind)
    {
        const uint32_t f = run.frame;
        const auto ours = [=] { return kind() >= kOurs && kind() < kOurs + kOptions; };
        run.steps.push_back([=] { return call(kHelp, {help, ours() ? kOurRows[kind() - kOurs].stands : kind()}); });
        run.steps.push_back([=] {
            if (!ours())
                return Call{};
            const char *renderer = std::getenv("PS2X_GS_RENDERER"); // PCSX2 GS draws no small map
            const bool noMap = kind() - kOurs == SmallMap && renderer && std::string_view(renderer) == "pcsx2";
            putString(f, noMap ? kNoMap : kOurRows[kind() - kOurs].help);
            return call(kSetText, {text(help, 1u), f + kFString, kHelpFont, kHelpFont, 0u, 1u}, {0.0f, 0.0f});
        });
        run.steps.push_back([=] { return ours() ? call(kPlaceText, {help, text(help, 1u)}, {45.0f, 6.0f}) : Call{}; });
    }
    void build(Run &run)
    {
        const uint32_t f = run.frame, a = rd(f + gr::kArg), b = rd(f + gr::kArg + 4u), c = rd(f + gr::kArg + 8u), d = rd(f + gr::kArg + 12u);
        switch (rd(f + gr::kKind))
        {
        case kRunDraw: addDraw(run, a); break;
        case kRunDrawTrue:
            addDraw(run, a);
            run.steps.push_back([=] {
                wr(f + gr::kResult, 1u);
                return Call{};
            });
            break;
        case kRunCursor: addCursor(run, a, b, c, d); break;
        case kRunHelp: addHelp(run, a, [=] { return b; }); break;
        case kRunChoose:
            lend(run, a, [=] { return call(kChoose, {a, b, c}); });
            run.steps.push_back([=] {
                wr(f + gr::kResult, rd(f + gr::kValue)); // the step between made no call
                return Call{};
            });
            addDraw(run, a);
            break;
        case kRunPad: // changed in the F1 panel, or the page came with a save state
            addDraw(run, a + kPList);
            addCursor(run, a + kPList, a + kPCursor, rd(a + kPRow), 0u);
            addHelp(run, a + kPHelp, [=] { return kindAt(a + kPList, rd(a + kPRow)); });
            run.steps.push_back([=] { return call(kPad, {a}); });
            break;
        default: break;
        }
    }
    gr::Runner g_run{kResume, 0x574F5254u /* "TROW" */, kFrameSize, &build, "option-rows"};

    // --- the wrappers -------------------------------------------------------------------------------------------------
    void resumeHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) { g_run.resumed(rdram, ctx, runtime); }

    void drawHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (const uint32_t list = GPR_U32(ctx, 4); g_run.entered(ctx, kDraw) && !lent(list))
            g_run.start(rdram, ctx, runtime, kRunDraw, {list});
        else
            g_draw(rdram, ctx, runtime);
    }
    void cursorHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (const uint32_t list = GPR_U32(ctx, 4); g_run.entered(ctx, kCursorRow) && !lent(list))
            g_run.start(rdram, ctx, runtime, kRunCursor, {list, GPR_U32(ctx, 5), GPR_U32(ctx, 6), GPR_U32(ctx, 7)});
        else
            g_cursor(rdram, ctx, runtime);
    }
    void chooseHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t list = GPR_U32(ctx, 4), row = GPR_U32(ctx, 5), column = GPR_U32(ctx, 6);
        if (!g_run.entered(ctx, kChoose) || lent(list))
        {
            g_choose(rdram, ctx, runtime);
            return;
        }
        if (const int o = optionAt(list, row); o >= 0)
        {
            choose(static_cast<Option>(o), column == 0u);
            g_run.start(rdram, ctx, runtime, kRunDrawTrue, {list}); // 1: taken, the game plays its sound
            return;
        }
        g_run.start(rdram, ctx, runtime, kRunChoose, {list, row, column});
    }
    void kindHandler(uint8_t *, R5900Context *ctx, PS2Runtime *)
    {
        SET_GPR_U32(ctx, 2, kindAt(GPR_U32(ctx, 4), GPR_U32(ctx, 5)));
        ctx->pc = GPR_U32(ctx, 31);
    }
    void scrollHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t list = GPR_U32(ctx, 4), now = scrollOf(list);
        const auto to = static_cast<uint32_t>(std::clamp(static_cast<int32_t>(now + GPR_U32(ctx, 5)), 0, static_cast<int32_t>(kMost)));
        if (to == now)
        {
            SET_GPR_U32(ctx, 2, 0u);
            ctx->pc = GPR_U32(ctx, 31);
            return;
        }
        wr(list + kLScroll, to);
        g_run.start(rdram, ctx, runtime, kRunDrawTrue, {list});
    }
    void helpHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (const uint32_t kind = GPR_U32(ctx, 5); ctx->pc == kHelp && kind >= kOurs && kind < kOurs + kOptions)
            g_run.start(rdram, ctx, runtime, kRunHelp, {GPR_U32(ctx, 4), kind});
        else
            g_help(rdram, ctx, runtime);
    }
    void padHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (const uint32_t page = GPR_U32(ctx, 4); g_run.entered(ctx, kPad) && rd(page + kPState) == 0u &&
                                                   (g_drawn != values() || g_loads != ps2x::savestate::loadCount()))
            g_run.start(rdram, ctx, runtime, kRunPad, {page});
        else
            g_pad(rdram, ctx, runtime);
    }
    void defaultHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kDefault)
        {
            choose(AutoText, true);
            choose(Encounters, true);
            choose(SmallMap, true);
        }
        g_default(rdram, ctx, runtime);
    }
}

bool on(Option option) noexcept { return g_on[option].load(std::memory_order_relaxed); }
void set(Option option, bool value) noexcept { g_on[option].store(value, std::memory_order_relaxed); }

void store(Option option)
{
    std::vector<config::Update> updates{{"Game", kOurRows[option].key, on(option) ? "1" : "0"}};
    if (option == Encounters && g_oldKey)
        updates.push_back({"Cheats", TOA_S("NoEncounters"), "0"});
    std::string error;
    if (!config::save(g_ini, updates, error))
    {
        std::fprintf(stderr, "[options] toa.ini not saved: %s\n", error.c_str());
        return;
    }
    if (option == Encounters)
        g_oldKey = false;
    std::fprintf(stderr, "[options] %s %s\n", kOurRows[option].key, on(option) ? "on" : "off");
}

void load(const std::filesystem::path &ini, const std::map<std::string, std::string> *cheats)
{
    g_ini = ini;
    for (int o = 0; o < kOptions; ++o)
    {
        const char *value = std::getenv(kOurRows[o].env);
        set(static_cast<Option>(o), !(value && (std::string_view(value) == "0" || std::string_view(value) == "off")));
    }
    if (!cheats)
        return;
    const auto it = cheats->find(TOA_S("NoEncounters"));
    g_oldKey = it != cheats->end() && it->second == "1";
    if (g_oldKey)
    {
        set(Encounters, false);
        store(Encounters);
    }
}

void install(PS2Runtime &runtime)
{
    const char *setting = std::getenv("TOA_OPTION_ROWS");
    g_enabled = !(setting && std::strcmp(setting, "0") == 0);
    struct Bind
    {
        uint32_t address;
        PS2Runtime::RecompiledFunction function, *before;
    };
    PS2Runtime::RecompiledFunction unused = nullptr;
    const Bind binds[] = {{kPad, &padHandler, &g_pad}, {kKind, &kindHandler, &unused}, {kChoose, &chooseHandler, &g_choose}, {kCursorRow, &cursorHandler, &g_cursor},
                          {kDraw, &drawHandler, &g_draw}, {kScroll, &scrollHandler, &unused}, {kHelp, &helpHandler, &g_help}, {kDefault, &defaultHandler, &g_default}};
    bool ok = !runtime.hasFunction(kResume);
    for (const Bind &b : binds)
        ok = ok && runtime.hasFunction(b.address);
    if (!ok || !runtime.replaceFunction(kResume, &resumeHandler))
    {
        std::fprintf(stderr, "[options] the game code is not the expected one: no rows in Config\n");
        return;
    }
    g_ram = runtime.memory().getRDRAM();
    if (!g_enabled)
    {
        std::fprintf(stderr, "[options] no rows in Config (TOA_OPTION_ROWS=0)\n");
        return;
    }
    for (const Bind &b : binds)
    {
        *b.before = runtime.lookupFunction(b.address);
        ok = runtime.replaceFunction(b.address, b.function) && ok;
    }
    std::fprintf(stderr, "[options] text auto-advance %s, encounters %s, small map %s%s\n", on(AutoText) ? "on" : "off", on(Encounters) ? "on" : "off", on(SmallMap) ? "on" : "off", ok ? "" : " (rows NOT fully bound)");
}
}
