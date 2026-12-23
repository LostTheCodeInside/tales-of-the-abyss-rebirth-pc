#include "text_log.h"
#include "text_log_decode.h"
#include "cutscene_skip.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_save_state.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <deque>

namespace toa::text_log
{
namespace
{
    constexpr uint32_t kOpen = TOA_A(0x2A53F0u); // (manager, slot, actor, flags, name, text)
    constexpr uint32_t kGame = TOA_A(0x5D7808u);
    constexpr uint32_t kModeAt = 0x3ACu, kNamesAt = 0x690u, kNameStep = 0x350u;
    constexpr uint32_t kLimit = 1024u; // the game's own text buffer

    constexpr uint32_t kSkitText = TOA_A(0x317530u); // (skit work, text): the skits' three lines; no name comes with it
    // A question: its options are set right after its window opened, and the script waits until the window is gone.
    constexpr uint32_t kOptions = TOA_A(0x2A4C80u); // (manager, slot, options, first one marked, ...)
    constexpr uint32_t kOptions2 = TOA_A(0x2A4D20u); // the other kind of question, one argument less
    constexpr uint32_t kGone = TOA_A(0x2A65D0u);    // (manager, slot) -> 1 when the slot has no window any more
    constexpr uint32_t kHowClosed = 0xECu, kPicked = 0xF0u; // manager: how the last window closed (0 = confirmed), its option
    // Where: the map list (name pointer), the skit list (title pointer).
    constexpr uint32_t kCurMap = TOA_A(0x5D7AE0u), kMapTable = TOA_A(0x5D7B10u), kMapStep = 20u, kMapCount = 648u;
    constexpr uint32_t kSkitNumber = TOA_A(0x5E60D4u), kSkitTable = TOA_A(0x53A390u), kSkitStep = 0x1Cu, kSkitCount = 538u;

    PS2Runtime::RecompiledFunction g_open = nullptr, g_skit = nullptr, g_options = nullptr, g_options2 = nullptr, g_gone = nullptr;
    std::deque<Line> g_lines;
    uint64_t g_serial = 0u;
    struct Question
    {
        bool open = false;
        uint32_t manager = 0u, slot = 0u;
        uint64_t serial = 0u;
    } g_question;
    uint32_t g_loads = 0u;

    bool inRam(uint32_t at, uint32_t size) { return at >= 0x100000u && at < 0x2000000u - size; }
    uint32_t word(const uint8_t *rdram, uint32_t at)
    {
        uint32_t v = 0u;
        if (inRam(at & 0x1FFFFFFFu, 4u))
            std::memcpy(&v, rdram + (at & 0x1FFFFFFFu), 4u);
        return v;
    }
    std::function<uint8_t(uint32_t)> reader(const uint8_t *rdram, uint32_t base)
    {
        base &= 0x1FFFFFFFu;
        return [rdram, base](uint32_t i) -> uint8_t { return base != 0u && inRam(base + i, 1u) ? rdram[base + i] : 0u; };
    }
    std::string text(const uint8_t *rdram, uint32_t base)
    {
        const uint32_t game = word(rdram, kGame);
        return decode(reader(rdram, base), kLimit, [&](uint8_t id) -> std::string {
            std::string name;
            const auto at = reader(rdram, id != 0u && game != 0u ? game + (id - 1u) * kNameStep + kNamesAt : 0u);
            for (uint32_t i = 0u; i < 24u && at(i) != 0u; ++i)
                name += static_cast<char>(at(i) >= 0x20u ? at(i) : '?');
            return name;
        });
    }

    std::string plain(const uint8_t *rdram, uint32_t base)
    {
        std::string out = text(rdram, base);
        for (char &c : out)
            if (c == '\n')
                c = ' ';
        return out;
    }
    // The game's table names every map, but the scenes' own maps by the group they belong to: the coach near Engeve is one of the Tartarus. So a
    // map has its name here once the player has walked on it, for kWalked updates in a row without a talk or an event.
    constexpr uint32_t kFieldMap = TOA_A(0x5D7AE4u), kEventLock = 0x264u, kTalk = 8u, kNowhere = 0xFFFFFFFFu, kWalked = 30u;
    uint32_t g_walked = kNowhere, g_walking = kNowhere, g_updates = 0u;

    std::string placeOf(const uint8_t *rdram, uint32_t mode, bool skit, bool &here)
    {
        if (skit)
        {
            const uint32_t number = word(rdram, kSkitNumber);
            return number < kSkitCount ? plain(rdram, word(rdram, kSkitTable + number * kSkitStep + 0x14u)) : std::string();
        }
        const uint32_t map = word(rdram, kCurMap), table = word(rdram, kMapTable);
        here = mode != 6u || (map == g_walked && map < kMapCount && table != 0u);
        return mode == 6u && here && map < kMapCount && table != 0u ? plain(rdram, word(rdram, table + map * kMapStep + 4u)) : std::string();
    }
    // A loaded state is another place and time.
    void dropAfterLoad()
    {
        if (const uint32_t loads = ps2x::savestate::loadCount(); loads != g_loads)
        {
            g_loads = loads;
            clear();
        }
    }
    Line *lineOf(uint64_t serial)
    {
        for (auto it = g_lines.rbegin(); it != g_lines.rend(); ++it)
            if (it->serial == serial)
                return &*it;
        return nullptr;
    }

    // Which of the game's functions opened the window. Everything else (shops, menus, balloons without text) is no line.
    struct Caller
    {
        uint32_t from, to;
        Kind kind;
    };
    constexpr Caller kCallers[] = {
        {TOA_A(0x24AB30u), TOA_A(0x24B180u), Kind::Choice}, // script: a question with options (0x24AB30, 0x24AE80)
        {TOA_A(0x250CC0u), TOA_A(0x2514F0u), Kind::Talk},   // script: a message with a name (0x250CC0, 0x250FA0)
        {TOA_A(0x2E4950u), TOA_A(0x2E4B80u), Kind::System}, // a treasure chest
        {TOA_A(0x2FF310u), TOA_A(0x2FF8C0u), Kind::System}, // an item used in the field
    };
    bool kindOf(uint32_t back, uint32_t mode, uint32_t window, bool system, Kind &kind)
    {
        for (const Caller &c : kCallers)
            if (back >= c.from && back < c.to)
            {
                kind = c.kind != Kind::Talk ? c.kind : mode == 0xBu ? Kind::Skit : system ? Kind::System : Kind::Talk;
                return true;
            }
        // The overlays' code, from 0x650000 on: the world map's messages and the battle scripts' captions. Our own battle subtitles
        // (battle_subs.cpp) are no lines of the game's text: they have the windows 10 and 11, which the game never uses. Those at a set
        // place come with a return address below the overlays anyway (0x64C7A4, Japan 0x64EF44), those next to the speaker do not.
        constexpr uint32_t kOurWindows = 10u;
        kind = mode == 8u ? Kind::Battle : Kind::System;
        return back >= 0x650000u && back < 0x700000u && (mode == 9u || (mode == 8u && window < kOurWindows));
    }

    void note(const uint8_t *rdram, const R5900Context *ctx, bool skit)
    {
        const uint32_t name = skit ? 0u : GPR_U32(ctx, 8), body = skit ? GPR_U32(ctx, 5) : GPR_U32(ctx, 9), flags = GPR_U32(ctx, 7), back = GPR_U32(ctx, 31);
        const uint32_t mode = word(rdram, word(rdram, kGame) + kModeAt) & 0xFFFu;
        dropAfterLoad();
        Line line;
        line.name = text(rdram, name);
        line.text = text(rdram, body);
        const bool wanted = skit || kindOf(back, mode, GPR_U32(ctx, 5), line.name.empty() && (flags & 0xFu) == 3u, line.kind);
        if (skit)
            line.kind = Kind::Skit, splitSpeaker(line.name, line.text);
        line.skipped = cutscene_skip::skipping();
        line.place = placeOf(rdram, mode, line.kind == Kind::Skit, line.here);
        if (!wanted || line.text.empty())
            return;
        line.serial = g_serial++;
        if (line.kind == Kind::Choice)
            g_question = {true, GPR_U32(ctx, 4), GPR_U32(ctx, 5), line.serial};
        g_lines.push_back(std::move(line));
        if (g_lines.size() > kMaxLines)
            g_lines.pop_front();
    }

    void open(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kOpen)
            note(rdram, ctx, false);
        g_open(rdram, ctx, runtime);
    }
    void skitText(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kSkitText)
            note(rdram, ctx, true);
        g_skit(rdram, ctx, runtime);
    }
    bool isQuestion(const R5900Context *ctx) { return g_question.open && GPR_U32(ctx, 4) == g_question.manager && GPR_U32(ctx, 5) == g_question.slot; }
    template <uint32_t Address, PS2Runtime::RecompiledFunction &Game>
    void options(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == Address && isQuestion(ctx))
            if (Line *line = lineOf(g_question.serial))
            {
                const int rows = 1 + static_cast<int>(std::count(line->text.begin(), line->text.end(), '\n'));
                const int wanted = static_cast<int32_t>(GPR_U32(ctx, 6));
                line->options = wanted <= 0 || wanted > rows ? rows : wanted; // as the window reads it (0x29DE70, 0x29DF10)
            }
        Game(rdram, ctx, runtime);
    }
    void gone(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t manager = GPR_U32(ctx, 4), back = GPR_U32(ctx, 31);
        const bool asked = ctx->pc == kGone && isQuestion(ctx);
        g_gone(rdram, ctx, runtime);
        if (!asked || ctx->pc != back || GPR_U32(ctx, 2) == 0u)
            return;
        g_question.open = false;
        const uint32_t how = word(rdram, manager + kHowClosed), picked = word(rdram, manager + kPicked);
        Line *line = lineOf(g_question.serial);
        if (line != nullptr && how == 0u && picked < static_cast<uint32_t>(line->options))
            line->picked = static_cast<int>(picked);
    }
}

void install(PS2Runtime &runtime)
{
    struct Binding
    {
        uint32_t address;
        PS2Runtime::RecompiledFunction *game;
        PS2Runtime::RecompiledFunction ours;
    };
    const Binding bindings[] = {{kOpen, &g_open, &open}, {kSkitText, &g_skit, &skitText}, {kOptions, &g_options, &options<kOptions, g_options>}, {kOptions2, &g_options2, &options<kOptions2, g_options2>}, {kGone, &g_gone, &gone}};
    for (const Binding &b : bindings)
    {
        *b.game = runtime.lookupFunction(b.address);
        if (*b.game == nullptr || *b.game == b.ours)
        {
            std::fprintf(stderr, "[text-log] off: 0x%X is missing from the table\n", b.address);
            return;
        }
    }
    for (const Binding &b : bindings)
        if (!runtime.replaceFunction(b.address, b.ours))
        {
            for (const Binding &c : bindings)
                runtime.replaceFunction(c.address, *c.game);
            std::fprintf(stderr, "[text-log] off: 0x%X could not be replaced\n", b.address);
            return;
        }
    std::fprintf(stderr, "[text-log] on\n");
}

uint64_t count() { return g_serial; }

void clear()
{
    g_lines.clear();
    g_question = {};
    g_walked = g_walking = kNowhere;
}

void walked(const uint8_t *rdram)
{
    dropAfterLoad();
    const uint32_t map = word(rdram, kCurMap);
    if (map == g_walked)
        return;
    const uint32_t field = word(rdram, kFieldMap), mode = word(rdram, word(rdram, kGame) + kModeAt) & 0x8FFFu;
    const bool free = mode == 0x8006u && field != 0u && word(rdram, field + kEventLock) == 0u && (word(rdram, field + kTalk) & 1u) == 0u;
    g_updates = free && map == g_walking ? g_updates + 1u : 0u;
    g_walking = map;
    if (g_updates >= kWalked)
        g_walked = map;
}

std::vector<Line> lines()
{
    dropAfterLoad();
    return {g_lines.begin(), g_lines.end()};
}
}
