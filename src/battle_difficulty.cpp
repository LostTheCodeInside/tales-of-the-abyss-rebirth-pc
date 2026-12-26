#include "battle_difficulty.h"

#include "extras_page.h"
#include "ng_plus.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern const uint32_t g_ps2RecompiledFunctionTableBase_btl;
extern const uint32_t g_ps2RecompiledFunctionTableEnd_btl;
extern PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable_btl[];

void sub_0037C270_0x37c270(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // the Config page's list: open
void sub_0037C430_0x37c430(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // the cursor to a row
void sub_0037C0A0_0x37c0a0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // a choice confirmed
void sub_00328060_0x328060(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // the settings copied from one game to another

// How it hangs together (SLUS-21386 addresses).
//
// The list (config page + 0x140) is made from a table of 55 pictures and one of 41 texts. Where Unknown is offered we open it
// with one of each more, a copy of "Unknown"'s circle and text. The game draws its four choices 85 units apart; ours are drawn
// after it, five in the same width. The list's counts say whether it has our pieces, so a save state made with the page open
// goes on also where the choice is switched off. The title menu's Config stays at the game's own choices.
//
// The game's functions are called from a small coroutine, as in sound_menu.cpp: its frame is on the guest stack, and its
// return address kResume is a code address without a function table entry of its own.
// In a fight the game multiplies an enemy's numbers when it sets the enemy up (0x68D610, once per enemy, into the enemy's own
// copy). On Chaos the byte is 3, so it does all of Unknown first; right after that we take the step from Unknown to Chaos.
namespace toa::battle_difficulty
{
using namespace extras_menu::page;
namespace
{
    // --- the numbers of Chaos -----------------------------------------------------------------------------------------
    // Steps over the game's Unknown, which is 3.5 times Normal on the USA disc and 4 times on the Japanese one.
    struct Step
    {
        int num, den;
    };
    constexpr Step kHp{8, 7};             // 4 times Normal (Japanese disc: 4.57)
    constexpr Step kAttack{6, 5};         // 4.2 (4.8), physical and fonic
    constexpr Step kDefence{1, 1};        // 3.5 (4): a hit is attack - defence / 2, so more of it only makes fights endless
    constexpr Step kTp{1, 1};             // 3.5 (4)
    constexpr Step kPause{1, 2};          // the wait between two attacks
    constexpr uint32_t kChainPoints = 25; // more chance, of 100, for the second attack of those that can have one
    constexpr Step kExp{3, 2};            // the game's levels change neither this nor Gald and items
    constexpr Step kGrade{3, 2};          // 3 times Normal (Unknown: 2)

    constexpr uint32_t kOpen = TOA_A(0x37C270u), kDraw = TOA_A(0x37D090u), kCursorRow = TOA_A(0x37C430u), kChoose = TOA_A(0x37C0A0u);
    constexpr uint32_t kCopySettings = TOA_A(0x328060u), kResume = kOpen + 4u;
    constexpr uint32_t kPlaceSprite = TOA_A(0x346650u), kSpriteAt = TOA_A(0x346730u);
    constexpr uint32_t kSpriteTable = TOA_A(0x550A00u), kTextTable = TOA_A(0x551100u), kLabelInk = TOA_A(0x5D6920u);
    constexpr uint32_t kRowKinds = TOA_A(0x5BA830u); // what stands in each row of the list
    constexpr uint32_t kGame = TOA_A(0x5D7808u), kTitleSettings = TOA_A(0x615C68u);

    // the game's block
    constexpr uint32_t kFlags = 0x58u, kLevel = 0xBu, kFour = 0xCu /* the input offers four choices */, kClears = 0x2154u;
    constexpr uint32_t kFlagChaos = 0xFF4u; // 4084: no script of either disc names it
    constexpr uint8_t kLast = Unknown;

    // the list
    constexpr uint32_t kWCount = 4u, kWTextCount = 0xCu, kWScroll = 0xA0u, kWFrom = 0xA8u, kWSettings = 0xACu;
    constexpr uint32_t kGameSprites = 55u, kGameTexts = 41u, kOurSprites = kGameSprites + 1u, kOurTexts = kGameTexts + 1u;
    constexpr uint32_t kRows = 8u, kDifficultyRow = 1u, kChoices = 5u;
    constexpr uint32_t kCircle0 = 26u, kDot = 30u, kName0 = 18u; // Normal's; the next three follow
    constexpr uint32_t kSpriteEntry = 0x20u, kTextEntry = 0x18u;
    constexpr uint32_t kOurTables = (kOurSprites + 1u) * kSpriteEntry + (kOurTexts + 1u) * kTextEntry;
#ifdef TOA_REGION_JP
    constexpr float kLeft0 = 224.0f, kDotY = 4.0f, kNameY = 4.0f;
    constexpr uint32_t kBarTop = 0xDu;
    constexpr uint32_t kNameCell[kChoices] = {11u, 15u, 15u, 9u, 15u};
    constexpr const char *kChaosName = "\x83\x4A\x83\x49\x83\x58";
#else
    constexpr float kLeft0 = 226.0f, kDotY = 3.0f, kNameY = 2.0f;
    constexpr uint32_t kBarTop = 0xCu;
    constexpr uint32_t kNameCell[kChoices] = {11u, 15u, 7u, 9u, 13u};
    constexpr const char *kChaosName = "Chaos";
#endif
    constexpr float kRowPitch = 30.0f, kCircleY = 4.0f, kStep = 70.0f, kNameIn = 22.0f;
    constexpr uint32_t kNameH = 23u;

    // a fight (battle overlay)
    constexpr uint32_t kAfterSetUp = TOA_A(0x6678F0u), kAfterSetUpReturn = TOA_A(0x68BF2Cu); // the call after 0x68D610
    constexpr uint32_t kRoll = TOA_A(0x67E650u), kChainReturn = TOA_A(0x65DCD4u);            // the dice, thrown for a second attack
    constexpr uint32_t kSetStat = TOA_A(0x690530u);                                          // (enemy, which, percent of the disc's number)
    constexpr uint32_t kResultLine = TOA_A(0x3A75E0u), kUnknownLineReturn = TOA_A(0x694F58u); // the line of Unknown's Grade bonus
    constexpr uint32_t kResultLineWord = 0x0C000000u | (kResultLine >> 2);
    constexpr uint32_t kEStats = 0x2Cu, kEMore = 0x30u, kEId = 0x24Eu; // an enemy: its own copies of the disc's two blocks
    constexpr uint32_t kSHp = 4u, kSTp = 8u, kSMaxHp = 0xCu, kSMaxTp = 0x10u, kSAttack = 0x14u, kSFonicAttack = 0x18u, kSDefence = 0x1Cu,
                       kSFonicDefence = 0x20u, kSExp = 0x24u, kMWait = 0x9Au, kMWaitMore = 0x9Bu, kAChance = 0x43u;
    constexpr uint32_t kWinGrade = 0x50u; // the result ($s4)
#ifdef TOA_REGION_JP
    constexpr uint32_t kEAction = 0x2C54u; // the action just done
#else
    constexpr uint32_t kEAction = 0x2C64u;
#endif

    // The coroutine's frame; behind it, for the opening, the tables.
    constexpr uint32_t kFrameMagic = 0x534F4843u, kFrameSize = 0x50u; // "CHOS"
    enum FrameField : uint32_t
    {
        kFMagic = 0u, kFKind = 4u, kFStep = 8u, kFRa = 0xCu, kFSerial = 0x10u, kFList = 0x14u, kFArg = 0x18u /* three */, kFSp = 0x24u,
        kFTexts = 0x28u, kFName = 0x30u,
    };
    enum Kind : uint32_t { kRunOpen = 1u, kRunDraw, kRunCursor };

    bool g_enabled = true;
    PS2Runtime::RecompiledFunction g_draw = nullptr; // title_menu's

    // --- the level ----------------------------------------------------------------------------------------------------
    uint32_t flagByte(uint32_t game) { return game + kFlags + (kFlagChaos >> 3); }
    constexpr uint8_t kFlagBit = 1u << (kFlagChaos & 7u);
    bool marked(uint32_t game) { return (rd8(flagByte(game)) & kFlagBit) != 0u; }
    void mark(uint32_t game, bool on)
    {
        const uint32_t a = flagByte(game);
        wr8(a, static_cast<uint8_t>(on ? rd8(a) | kFlagBit : rd8(a) & ~kFlagBit));
    }
    int levelOf(uint32_t game)
    {
        const uint8_t v = std::min(rd8(game + kLevel), kLast);
        return v == kLast && g_enabled && marked(game) ? Chaos : v;
    }
    // Where the game offers Unknown: after a clear, and in our New Game+ (title_menu).
    bool offered(uint32_t game)
    {
        constexpr uint32_t f = ng_plus::kOurGameFlag;
        return rd(game + kClears) != 0u || (rd8(game + kFlags + (f >> 3)) >> (f & 7u) & 1u) != 0u;
    }

    // --- a fight ------------------------------------------------------------------------------------------------------
    PS2Runtime::RecompiledFunction g_afterSetUp = nullptr, g_roll = nullptr, g_setStat = nullptr, g_resultLine = nullptr;
    uint32_t g_lines = 0u;

    int32_t stepped(uint32_t v, Step s) { return static_cast<int32_t>(int64_t{static_cast<int32_t>(v)} * s.num / s.den); }
    void raise(uint32_t a, Step s) { wr(a, static_cast<uint32_t>(stepped(rd(a), s))); }
    void raiseByte(uint32_t a, Step s) // rounded up: a pause never becomes none
    {
        wr8(a, static_cast<uint8_t>(std::min((rd8(a) * s.num + s.den - 1) / s.den, 255)));
    }
    bool inRam(uint32_t a) { return a != 0u && a < PS2_RAM_SIZE - 0x300u && (a & 3u) == 0u; }

    void harder(uint32_t enemy)
    {
        const uint32_t s = rd(enemy + kEStats) & 0x1FFFFFFFu, m = rd(enemy + kEMore) & 0x1FFFFFFFu;
        if (!inRam(s) || !inRam(m))
            return;
        const uint32_t hp = rd(s + kSMaxHp), attack = rd(s + kSAttack);
        for (const uint32_t f : {kSHp, kSMaxHp})
            raise(s + f, kHp);
        for (const uint32_t f : {kSTp, kSMaxTp})
            raise(s + f, kTp);
        for (const uint32_t f : {kSAttack, kSFonicAttack})
            raise(s + f, kAttack);
        for (const uint32_t f : {kSDefence, kSFonicDefence})
            raise(s + f, kDefence);
        raise(s + kSExp, kExp);
        for (const uint32_t f : {kMWait, kMWaitMore})
            raiseByte(m + f, kPause);
        if (g_lines < 200u)
        {
            ++g_lines;
            std::fprintf(stderr, "[difficulty] Chaos: enemy %u HP %u -> %u, attack %u -> %u, pause %u + 0..%u\n", rd(enemy + (kEId & ~3u)) >> 16, hp, rd(s + kSMaxHp), attack,
                         rd(s + kSAttack), rd8(m + kMWait), rd8(m + kMWaitMore));
        }
    }
    void afterSetUpHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kAfterSetUp && GPR_U32(ctx, 31) == kAfterSetUpReturn && level() == Chaos)
            harder(GPR_U32(ctx, 4));
        g_afterSetUp(rdram, ctx, runtime);
    }
    // The game goes on to the second attack when dice % 100 < chance. The dice are thrown as ever, only the answer changes.
    void rollHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const bool chain = ctx->pc == kRoll && GPR_U32(ctx, 31) == kChainReturn;
        g_roll(rdram, ctx, runtime);
        if (chain && ctx->pc == kChainReturn && level() == Chaos)
            SET_GPR_U32(ctx, 2, GPR_U32(ctx, 2) % 100u < rd8(rd(GPR_U32(ctx, 16) + kEAction) + kAChance) + kChainPoints ? 0u : 99u);
    }
    // In the middle of a fight some set an attack to a percentage of the disc's number, times 4 on Unknown. 0: the plain number.
    void setStatHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kSetStat && level() == Chaos)
            if (const uint32_t which = GPR_U32(ctx, 5), percent = GPR_U32(ctx, 6); static_cast<int32_t>(percent) > 0)
                SET_GPR_U32(ctx, 6, static_cast<uint32_t>(std::max(stepped(percent, which == 2u || which == 3u ? kDefence : kAttack), 1)));
        g_setStat(rdram, ctx, runtime);
    }
    // The game has doubled the Grade and wrote "... x 2.0"; the text is on its stack.
    void rename(uint32_t a)
    {
        constexpr int kTenths = 20 * kGrade.num / kGrade.den;
        static_assert(kTenths < 100);
#ifdef TOA_REGION_JP
        constexpr char kOld[] = "\x82\x51\x81\x44\x82\x4F", kNew[] = {'\x82', static_cast<char>(0x4F + kTenths / 10), '\x81', '\x44', '\x82', static_cast<char>(0x4F + kTenths % 10)};
#else
        constexpr char kOld[] = "2.0", kNew[] = {'0' + kTenths / 10, '.', '0' + kTenths % 10};
#endif
        char *text = reinterpret_cast<char *>(g_ram + (a & kRamMask));
        const size_t n = strnlen(text, 64u), k = sizeof kNew;
        if (n >= k && n < 64u && std::memcmp(text + n - k, kOld, k) == 0)
            std::memcpy(text + n - k, kNew, k);
    }
    void resultLineHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kResultLine && GPR_U32(ctx, 31) == kUnknownLineReturn && rd(kUnknownLineReturn - 8u) == kResultLineWord && level() == Chaos)
        {
            const uint32_t grade = GPR_U32(ctx, 20) + kWinGrade;
            const auto before = static_cast<int32_t>(rd(grade));
            raise(grade, kGrade);
            rename(GPR_U32(ctx, 6));
            std::fprintf(stderr, "[difficulty] Chaos: won, Grade %.2f -> %.2f\n", before / 100.0, static_cast<int32_t>(rd(grade)) / 100.0);
        }
        g_resultLine(rdram, ctx, runtime);
    }

    // --- the list -----------------------------------------------------------------------------------------------------
    bool hasOurs(uint32_t w) { return rd(w + kWCount) == kOurSprites && rd(w + kWTextCount) == kOurTexts; }
    uint32_t kindOf(uint32_t w, uint32_t row) { return row < kRows ? rd(kRowKinds + (row + rd(w + kWScroll)) * 4u) : 0xFFFFFFFFu; }
    uint32_t difficultyRow(uint32_t w) // kRows: scrolled away
    {
        uint32_t row = 0u;
        while (row < kRows && kindOf(w, row) != kDifficultyRow)
            ++row;
        return row;
    }
    bool tablesKnown()
    {
        uint32_t sprites = 0u, texts = 0u;
        while (sprites <= kGameSprites && static_cast<int16_t>(rd(kSpriteTable + sprites * kSpriteEntry)) != -1000)
            ++sprites;
        while (texts <= kGameTexts && rd(kTextTable + texts * kTextEntry) != 0u)
            ++texts;
        return sprites == kGameSprites && texts == kGameTexts;
    }
    void copyEntries(uint32_t to, uint32_t from, uint32_t size) { std::memmove(g_ram + (to & kRamMask), g_ram + (from & kRamMask), size); }
    uint32_t makeTables(uint32_t at) // returns where the texts begin
    {
        copyEntries(at, kSpriteTable, kGameSprites * kSpriteEntry);
        copyEntries(at + kGameSprites * kSpriteEntry, kSpriteTable + (kCircle0 + kLast) * kSpriteEntry, kSpriteEntry);
        copyEntries(at + kOurSprites * kSpriteEntry, kSpriteTable + kGameSprites * kSpriteEntry, kSpriteEntry); // the end mark
        const uint32_t texts = at + (kOurSprites + 1u) * kSpriteEntry;
        copyEntries(texts, kTextTable, kGameTexts * kTextEntry);
        copyEntries(texts + kGameTexts * kTextEntry, kTextTable + (kName0 + kLast) * kTextEntry, kTextEntry);
        std::memset(g_ram + ((texts + kOurTexts * kTextEntry) & kRamMask), 0, kTextEntry);
        return texts;
    }

    // --- runs ---------------------------------------------------------------------------------------------------------
    // The game's opening (0x37C270) for a game being played.
    void openRun(Run &run)
    {
        const uint32_t f = run.frame, w = rd(f + kFList), tables = f + kFrameSize;
        run.steps.push_back([=] { return call(kWindowOpen, {w, rd(f + kFArg)}); });
        run.steps.push_back([=] {
            const uint32_t game = rd(kGame);
            wr(w + kWFrom, rd(rd(rd(f + kFArg) + 0x10u)));
            wr(w + kWSettings, game);
            wr8(game + kFour, 1u);
            wr(f + kFTexts, makeTables(tables));
            return call(kSprites, {w, tables});
        });
        run.steps.push_back([=] { return call(kTexts, {w, rd(f + kFTexts)}); });
        for (uint32_t i = 0u; i < kRows; ++i)
            run.steps.push_back([=] { return call(kTextColour, {text(w, i), kLabelInk}); });
        run.steps.push_back([=] { return call(kSpriteAt, {w, sprite(w, 2u)}, {288.0f, -6.0f}); });
        run.steps.push_back([=] { return call(kSpriteAt, {w, sprite(w, 3u)}, {288.0f, 250.0f}); });
        run.steps.push_back([=] {
            return call(kScrollBar, {w, rd(w + kWSprites), 0x246u, 0u, 0xF2u, kBarTop, 8u}, {static_cast<float>(static_cast<int32_t>(rd(w + kWScroll)))});
        });
    }

    // The game's rows, then the five choices in place of its four.
    void drawRun(Run &run)
    {
        const uint32_t f = run.frame, w = rd(f + kFList), row = difficultyRow(w);
        run.steps.push_back([=] { return call(kDraw, {w}); });
        if (row == kRows)
            return;
        const float y = kRowPitch * static_cast<float>(row);
        run.steps.push_back([=] {
            std::memcpy(g_ram + ((f + kFName) & kRamMask), kChaosName, std::strlen(kChaosName) + 1u);
            return Call{};
        });
        for (uint32_t i = 0u; i < kChoices; ++i)
        {
            const bool ours = i == Chaos;
            const uint32_t circle = ours ? kGameSprites : kCircle0 + i, name = ours ? kGameTexts : kName0 + i;
            const uint32_t string = ours ? f + kFName : rd(kTextTable + name * kTextEntry);
            const float x = kLeft0 + kStep * static_cast<float>(i);
            run.steps.push_back([=] { return virtualCall(sprite(w, circle), 0x18u); });
            run.steps.push_back([=] { return call(kPlaceSprite, {w, sprite(w, circle)}, {x, kCircleY + y}); });
            run.steps.push_back([=] { return call(kSetText, {text(w, name), string, kNameCell[i], kNameH, 0u, 1u}); });
            run.steps.push_back([=] { return call(kPlaceText, {w, text(w, name)}, {x + kNameIn, kNameY + y}); });
        }
        run.steps.push_back([=] {
            return call(kPlaceSprite, {w, sprite(w, kDot)}, {kLeft0 + kStep * static_cast<float>(levelOf(rd(w + kWSettings))), kDotY + y});
        });
    }

    // The cursor on the five choices: the game's steps with our count and width.
    void cursorRun(Run &run)
    {
        constexpr float kBox = kStep + 5.0f; // the game's: 90 for 85
        const uint32_t f = run.frame, w = rd(f + kFList), cursor = rd(f + kFArg), row = rd(f + kFArg + 4u);
        run.steps.push_back([=] { return call(kCursorRow, {w, cursor, row, rd(f + kFArg + 8u)}); });
        run.steps.push_back([=] {
            const float left = rdF(w + 0x48u) - rdF(w + 0x40u) / 2.0f, top = rdF(w + 0x4Cu) - rdF(w + 0x44u) / 2.0f;
            return call(kCursorRows, {cursor, kChoices, 0u}, {left + 226.0f + kBox / 2.0f, top + kRowPitch * static_cast<float>(row) + kDotY + 12.0f, kStep, 0.0f});
        });
        run.steps.push_back([=] { return virtualCall(cursor, 0x2Cu, {}, {kBox, 30.0f}); });
        run.steps.push_back([=] { return call(kCursorTo, {cursor, static_cast<uint32_t>(levelOf(rd(w + kWSettings))), 1u, 0u}); });
    }

    // --- the coroutine ------------------------------------------------------------------------------------------------
    Run g_run; // the steps of the frame at g_run.frame; made again when another frame (a loaded save state) comes back
    uint32_t g_serial = 0u;

    void make(uint32_t f)
    {
        Run run{f, rd(f + kFSerial), {}};
        switch (rd(f + kFKind))
        {
        case kRunOpen: openRun(run); break;
        case kRunDraw: drawRun(run); break;
        case kRunCursor: cursorRun(run); break;
        default: break;
        }
        g_run = std::move(run);
    }
    void go(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t f = GPR_U32(ctx, 29);
        for (;;)
        {
            if (g_run.frame != f || g_run.serial != rd(f + kFSerial))
                make(f);
            const uint32_t step = rd(f + kFStep);
            if (step >= g_run.steps.size())
                break;
            wr(f + kFStep, step + 1u);
            const Call c = g_run.steps[step]();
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
        SET_GPR_U32(ctx, 31, ra);
        SET_GPR_U32(ctx, 29, rd(f + kFSp));
        g_run = {};
        ctx->pc = ra;
    }
    void start(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, Kind kind)
    {
        const uint32_t sp = GPR_U32(ctx, 29), f = (sp - kFrameSize - (kind == kRunOpen ? kOurTables : 0u)) & ~15u;
        std::memset(g_ram + (f & kRamMask), 0, kFrameSize);
        wr(f + kFKind, kind);
        wr(f + kFRa, GPR_U32(ctx, 31));
        wr(f + kFSerial, ++g_serial);
        wr(f + kFList, GPR_U32(ctx, 4));
        for (int i = 0; i < 3; ++i)
            wr(f + kFArg + static_cast<uint32_t>(i) * 4u, GPR_U32(ctx, 5 + i));
        wr(f + kFSp, sp);
        wr(f, kFrameMagic);
        SET_GPR_U32(ctx, 29, f);
        go(rdram, ctx, runtime);
    }
    void resumeHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t f = GPR_U32(ctx, 29);
        if (rd(f) != kFrameMagic)
        {
            std::fprintf(stderr, "[difficulty] resume without a frame (sp 0x%08X): the game cannot go on\n", f);
            runtime->requestStop();
            return;
        }
        go(rdram, ctx, runtime);
    }

    // --- the wrappers -------------------------------------------------------------------------------------------------
    // A step of ours calls the game's own code: straight to it.
    bool entered(const R5900Context *ctx, uint32_t entry) { return ctx->pc == entry && GPR_U32(ctx, 31) != kResume; }

    void openHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (const uint32_t game = rd(kGame); g_enabled && entered(ctx, kOpen) && game != 0u && rd(rd(GPR_U32(ctx, 5) + 0x10u)) != 1u /* the title menu */ &&
                                             offered(game) && tablesKnown())
            start(rdram, ctx, runtime, kRunOpen);
        else
            sub_0037C270_0x37c270(rdram, ctx, runtime);
    }
    void drawHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (g_enabled && entered(ctx, kDraw) && hasOurs(GPR_U32(ctx, 4)))
            start(rdram, ctx, runtime, kRunDraw);
        else
            g_draw(rdram, ctx, runtime);
    }
    void cursorHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (const uint32_t w = GPR_U32(ctx, 4); g_enabled && entered(ctx, kCursorRow) && hasOurs(w) && kindOf(w, GPR_U32(ctx, 6)) == kDifficultyRow)
            start(rdram, ctx, runtime, kRunCursor);
        else
            sub_0037C430_0x37c430(rdram, ctx, runtime);
    }
    // The game writes the choice's number into its byte: never more than 3, and the flag says which 3 it is.
    void chooseHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (const uint32_t w = GPR_U32(ctx, 4); ctx->pc == kChoose && kindOf(w, GPR_U32(ctx, 5)) == kDifficultyRow)
        {
            const uint32_t choice = GPR_U32(ctx, 6), game = rd(kGame);
            if (game != 0u && rd(w + kWSettings) == game)
                mark(game, choice == Chaos && g_enabled);
            if (choice > kLast)
                SET_GPR_U32(ctx, 6, kLast);
        }
        sub_0037C0A0_0x37c0a0(rdram, ctx, runtime);
    }
    // A New Game+ from a clear save keeps the settings and begins with fresh flags: ours belongs to the settings. The other
    // game is a whole copy of the old one; a new game from the title takes the title menu's settings, which have no flags.
    void copyHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kCopySettings)
        {
            const uint32_t game = rd(kGame), to = GPR_U32(ctx, 4), from = GPR_U32(ctx, 5);
            if (game != 0u && to == game)
                mark(game, from != kTitleSettings && rd8(from + kLevel) == kLast && marked(from));
        }
        sub_00328060_0x328060(rdram, ctx, runtime);
    }
}

namespace
{
    PS2Runtime::RecompiledFunction *battleSlot(uint32_t address)
    {
        const uint32_t base = g_ps2RecompiledFunctionTableBase_btl;
        return address >= base && address < g_ps2RecompiledFunctionTableEnd_btl ? &g_ps2RecompiledFunctionTable_btl[(address - base) >> 2] : nullptr;
    }
    // All or none: half of the numbers would be a level nobody chose.
    bool bindFight(PS2Runtime &runtime)
    {
        PS2Runtime::RecompiledFunction *setUp = battleSlot(kAfterSetUp), *roll = battleSlot(kRoll), *stat = battleSlot(kSetStat);
        g_resultLine = runtime.lookupFunction(kResultLine);
        if (!setUp || !*setUp || !roll || !*roll || !stat || !*stat || !g_resultLine || !runtime.replaceFunction(kResultLine, &resultLineHandler))
            return false;
        g_afterSetUp = *setUp, g_roll = *roll, g_setStat = *stat;
        *setUp = &afterSetUpHandler, *roll = &rollHandler, *stat = &setStatHandler;
        return true;
    }
}

int level()
{
    const uint32_t game = g_ram ? rd(kGame) : 0u;
    return game != 0u ? levelOf(game) : Normal;
}

void install(PS2Runtime &runtime)
{
    const char *setting = std::getenv("TOA_CHAOS");
    g_enabled = !(setting && std::strcmp(setting, "0") == 0);
    // Bound also when off: a save state made with the page open still goes on. Off offers nothing.
    struct Bind
    {
        uint32_t address;
        PS2Runtime::RecompiledFunction function;
    };
    constexpr Bind kBinds[] = {{kOpen, &openHandler}, {kDraw, &drawHandler}, {kCursorRow, &cursorHandler}, {kChoose, &chooseHandler}, {kCopySettings, &copyHandler}};
    bool ok = !runtime.hasFunction(kResume);
    for (const Bind &b : kBinds)
        ok = ok && runtime.hasFunction(b.address);
    g_draw = ok ? runtime.lookupFunction(kDraw) : nullptr;
    if (!g_draw || (g_enabled && !bindFight(runtime)) || !runtime.replaceFunction(kResume, &resumeHandler))
    {
        g_enabled = false;
        std::fprintf(stderr, "[difficulty] the game code is not the expected one: no Chaos in Config\n");
        return;
    }
    g_ram = runtime.memory().getRDRAM();
    for (const Bind &b : kBinds)
        ok = runtime.replaceFunction(b.address, b.function) && ok;
    std::fprintf(stderr, "[difficulty] Chaos %s%s\n", g_enabled ? "on" : "off (TOA_CHAOS=0)", ok ? "" : " (NOT fully bound)");
}
}
