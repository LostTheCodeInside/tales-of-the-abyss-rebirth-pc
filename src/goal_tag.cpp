#include "goal_tag.h"

#include "guest_run.h"
#include "side_quests.h"
#include "sq_map_marks.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_save_state.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>

// How it hangs together (SLUS-21386 addresses).
//
// The page's lower panel (place, Gald, time, encounters, hits; main scene + 0x940) is made from a table of 10 pictures and one of 6
// texts when the page opens (0x37AB10), and gets its values when it is shown (0x37AAE0). A window's pieces are only offsets from its
// middle, nothing clips them, and pieces with a negative place do not change its size: so the tag is ten pictures and one text more of
// that panel, far above it. It comes and goes with the page. The panel's counts say whether it has the tag, so a save state made with the
// page open goes on, with and without.
namespace toa::goal_tag
{
using namespace extras_menu::page;
namespace gr = guest_run;
namespace
{
    constexpr uint32_t kOpen = TOA_A(0x37AB10u), kShow = TOA_A(0x37AAE0u), kFrame = TOA_A(0x37AAA0u), kResume = kOpen + 4u;
    constexpr uint32_t kPlaceSprite = TOA_A(0x346650u), kSpriteBox = TOA_A(0x368580u), kSpriteArea = TOA_A(0x368530u);
    constexpr uint32_t kSpriteTable = TOA_A(0x550350u), kTextTable = TOA_A(0x5504B0u);
    constexpr uint32_t kTowns = TOA_A(0x55AF20u), kDungeons = TOA_A(0x55C090u), kPlaceSize = 0xD4u, kPlaceName = 0x18u;
    constexpr uint32_t kTownRows = 21u, kDungeonRows = 19u, kFirstDungeon = 100u, kStBinah = 2u, kFallenStBinah = 20u;

    constexpr uint32_t kWCount = 4u, kWTextCount = 0xCu, kGameSprites = 10u, kGameTexts = 6u;
    constexpr uint32_t kSpriteEntry = 0x20u, kTextEntry = 0x18u;
    enum Piece : uint32_t { kShadow, kPaper, kSide, kTop, kBottom, kEnd, kLetters, kPieces = kLetters + 4u };
    constexpr uint32_t kSprites2 = kGameSprites + kPieces, kTexts2 = kGameTexts + 1u, kName = kGameTexts;

    // The tag, seen from the panel's upper left corner (24, 376) of the page's 640 x 480: on the sheet's edge, above the first card.
    constexpr float kX = 125.0f, kY = -375.0f;
    constexpr int16_t kH = 23, kSideW = 10, kLineH = 7 /* of the picture; the line is two high */, kEndW = 2;
    constexpr float kNameX = 53.0f, kNameY = 1.0f, kAfter = 8.0f, kShadowBy = 2.0f;
#ifdef TOA_REGION_JP
    constexpr uint32_t kFontW = 0x12u, kFontH = 0x14u;
#else
    constexpr uint32_t kFontW = 0xCu, kFontH = 0x11u;
#endif
    // The four letters out of the page's labels (picture 10): "Gald" and the o of "Encounters"; the Japanese disc has them small.
    struct Letter { int16_t u, v, w; float x; };
#ifdef TOA_REGION_JP
    constexpr Letter kGoal[4] = {{0, 64, 10, 11.0f}, {92, 48, 10, 20.0f}, {10, 64, 8, 30.0f}, {19, 64, 3, 39.0f}};
#else
    constexpr Letter kGoal[4] = {{0, 64, 10, 11.0f}, {68, 48, 10, 20.0f}, {10, 64, 8, 30.0f}, {19, 64, 3, 39.0f}};
#endif

    // the coroutine's frame; behind its fields the tables
    constexpr uint32_t kFArea = gr::kOwn /* corners: 4 u, 4 v (16 bit each) */, kFTables = gr::kOwn + 0x10u;
    constexpr uint32_t kFrameSize = (kFTables + (kSprites2 + 1u) * kSpriteEntry + (kTexts2 + 1u) * kTextEntry + 15u) & ~15u;
    enum Kind : uint32_t { kRunOpen = 1u, kRunShow, kRunFrame };

    // EE thread only
    PS2Runtime::RecompiledFunction g_open = nullptr, g_show = nullptr, g_frame = nullptr;
    bool g_drawn = false;    // the tag as it is on the screen
    uint32_t g_loads = 0u;   // save states loaded when it was drawn

    bool hasTag(uint32_t w) { return rd(w + kWCount) == kSprites2 && rd(w + kWTextCount) == kTexts2; }
    uint32_t goalName() { return nameOf(g_ram, side_quests::mainQuestPlace().row); }
    uint32_t wanted() { return sq_map_marks::story() ? goalName() : 0u; }

    bool tablesKnown()
    {
        uint32_t sprites = 0u, texts = 0u;
        while (sprites <= kGameSprites && static_cast<int16_t>(rd(kSpriteTable + sprites * kSpriteEntry)) != -1000)
            ++sprites;
        while (texts <= kGameTexts && rd(kTextTable + texts * kTextEntry) != 0u)
            ++texts;
        return sprites == kGameSprites && texts == kGameTexts;
    }
    void copy(uint32_t to, uint32_t from, uint32_t size) { std::memmove(g_ram + (to & kRamMask), g_ram + (from & kRamMask), size); }
    uint32_t makeTables(uint32_t at) // returns where the texts begin
    {
        constexpr int16_t kPaperPicture = 2, kSidePicture = 3, kLinePicture = 4, kLabels = 10;
        copy(at, kSpriteTable, kGameSprites * kSpriteEntry);
        Table t{at + kGameSprites * kSpriteEntry};
        // behind the tag, the tag, its marks; the widths come with the name
        t.sprite(kPaperPicture, 0, 0, 32, kH, kX + kShadowBy, kY + kShadowBy, 1, 0u, {0x00, 0x00, 0x00, 0x50});
        t.sprite(kPaperPicture, 0, 0, 32, kH, kX, kY, 0, 0u);
        t.sprite(kSidePicture, 0, 0, kSideW, kH, kX, kY, -1, 0u);
        t.sprite(kLinePicture, 0, 1, 32, kLineH, kX + kSideW, kY, -1, 0u);
        t.sprite(kLinePicture, 0, 1, 32, kLineH, kX + kSideW, kY + kH - kLineH, -1, 2u);
        t.sprite(kSidePicture, 0, 0, kEndW, kH, kX, kY, -1, 0u);
        for (const Letter &l : kGoal)
            t.sprite(kLabels, l.u, l.v, l.w, 16, kX + l.x, kY, -1, 0u);
        t.endSprites();
        const uint32_t texts = t.at;
        copy(texts, kTextTable, kGameTexts * kTextEntry);
        const uint32_t ours = texts + kName * kTextEntry;
        copy(ours, kTextTable, kTextEntry); // like the place's, in front of the paper
        constexpr uint32_t kTextLayerAt = 0x10u; // s16, the byte behind it: how it is placed
        wr(ours + kTextLayerAt, (rd(ours + kTextLayerAt) & 0xFFFF0000u) | 0xFFFFu);
        t.at = texts + kTexts2 * kTextEntry;
        t.endTexts();
        return texts;
    }

    // --- steps --------------------------------------------------------------------------------------------------------
    // The tag with this name, or 0: not to be seen.
    void drawSteps(Run &run, uint32_t w, uint32_t name)
    {
        const uint32_t f = run.frame, t = text(w, kName);
        const auto piece = [w](uint32_t p) { return sprite(w, kGameSprites + p); };
        run.steps.push_back([=] { return name ? call(kSetText, {t, name, kFontW, kFontH, 0u, 1u}, {0.0f, 0.0f}) : call(kHideText, {t}); });
        run.steps.push_back([=] { return name ? call(kPlaceText, {w, t}, {kX + kNameX, kY + kNameY}) : Call{}; });
        const auto width = [=] { return static_cast<uint32_t>(kNameX + rdF(t + kTextWidth) + kAfter); };
        const auto stretch = [&](Piece p, float x, float y, uint32_t less, uint32_t v, uint32_t h, bool upsideDown) {
            const uint32_t s = piece(p);
            run.steps.push_back([=] { return name ? call(kSpriteBox, {s}, {static_cast<float>(width() - less), static_cast<float>(h)}) : Call{}; });
            run.steps.push_back([=] {
                if (!name)
                    return Call{};
                const uint32_t right = width() - less, a = upsideDown ? v + h : v, b = upsideDown ? v : v + h;
                wr(f + kFArea, 0u), wr(f + kFArea + 4u, right | right << 16);
                wr(f + kFArea + 8u, a | b << 16), wr(f + kFArea + 12u, a | b << 16);
                return call(kSpriteArea, {s, f + kFArea, f + kFArea + 8u});
            });
            run.steps.push_back([=] { return name ? call(kPlaceSprite, {w, s}, {kX + x, kY + y}) : Call{}; });
        };
        stretch(kShadow, kShadowBy, kShadowBy, 0u, 0u, kH, false);
        stretch(kPaper, 0.0f, 0.0f, 0u, 0u, kH, false);
        stretch(kTop, kSideW, 0.0f, kSideW, 1u, kLineH, false);
        stretch(kBottom, kSideW, kH - kLineH, kSideW, 1u, kLineH, true);
        run.steps.push_back([=] { return name ? call(kPlaceSprite, {w, piece(kEnd)}, {kX + static_cast<float>(width() - kEndW), kY}) : Call{}; });
        for (uint32_t p = 0u; p < kPieces; ++p)
            run.steps.push_back([=] { return virtualCall(piece(p), name ? 0x18u : 0x1Cu); });
        run.steps.push_back([=] {
            g_drawn = name != 0u;
            g_loads = ps2x::savestate::loadCount();
            return Call{};
        });
    }
    void build(Run &run)
    {
        const uint32_t f = run.frame, w = rd(f + gr::kArg), b = rd(f + gr::kArg + 4u);
        switch (rd(f + gr::kKind))
        {
        case kRunOpen: // b: the opening's parameters
            run.steps.push_back([=] { return call(kWindowOpen, {w, b}); });
            run.steps.push_back([=] {
                wr(f + gr::kArg + 8u, makeTables(f + kFTables));
                return call(kSprites, {w, f + kFTables});
            });
            run.steps.push_back([=] { return call(kTexts, {w, rd(f + gr::kArg + 8u)}); });
            break;
        case kRunShow: // b: the name
            run.steps.push_back([=] { return call(kShow, {w}); });
            drawSteps(run, w, b);
            break;
        case kRunFrame: // the switch was moved in the panel, or the page came with a save state
            drawSteps(run, w, b);
            run.steps.push_back([=] { return call(kFrame, {w}); });
            run.steps.push_back([=] {
                wr(f + gr::kResult, rd(f + gr::kValue));
                return Call{};
            });
            break;
        default: break;
        }
    }
    gr::Runner g_run{kResume, 0x4C414F47u /* "GOAL" */, kFrameSize, &build, "goal-tag"};

    // --- the wrappers -------------------------------------------------------------------------------------------------
    void resumeHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) { g_run.resumed(rdram, ctx, runtime); }

    void openHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        // With the switch off too: it can be moved while the page is open.
        if (g_run.entered(ctx, kOpen) && goalName() != 0u && tablesKnown())
            g_run.start(rdram, ctx, runtime, kRunOpen, {GPR_U32(ctx, 4), GPR_U32(ctx, 5)});
        else
            g_open(rdram, ctx, runtime);
    }
    void showHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (const uint32_t w = GPR_U32(ctx, 4); g_run.entered(ctx, kShow) && hasTag(w))
            g_run.start(rdram, ctx, runtime, kRunShow, {w, wanted()});
        else
            g_show(rdram, ctx, runtime);
    }
    void frameHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (const uint32_t w = GPR_U32(ctx, 4); g_run.entered(ctx, kFrame) && hasTag(w) && (rd(w + kWFlags) & 1u) != 0u &&
                                                (g_drawn != (wanted() != 0u) || g_loads != ps2x::savestate::loadCount()))
            g_run.start(rdram, ctx, runtime, kRunFrame, {w, wanted()});
        else
            g_frame(rdram, ctx, runtime);
    }
}

uint32_t nameOf(const uint8_t *ram, uint8_t row)
{
    const auto word = [ram](uint32_t a) {
        uint32_t v = 0u;
        std::memcpy(&v, ram + (a & kRamMask & ~3u), 4u);
        return v;
    };
    const uint32_t town = row == kFallenStBinah ? kStBinah : row; // the town's own name is enough
    uint32_t entry = 0u;
    if (town < kTownRows)
        entry = kTowns + town * kPlaceSize;
    else if (row >= kFirstDungeon && row - kFirstDungeon < kDungeonRows)
        entry = kDungeons + (row - kFirstDungeon) * kPlaceSize;
    else
        return 0u;
    const uint32_t name = word(entry + kPlaceName);
    constexpr uint32_t kMost = 64u;
    if ((name & kRamMask) < 0x1000u || name >= PS2_RAM_SIZE - kMost)
        return 0u;
    const char *s = reinterpret_cast<const char *>(ram + name);
    const size_t length = strnlen(s, kMost);
    if (length == 0u || length == kMost)
        return 0u;
#ifdef TOA_REGION_JP
    uint32_t from = 0u;
    for (uint32_t i = 0u; i < length;)
    {
        const auto c = static_cast<uint8_t>(s[i]);
        const uint32_t size = (c >= 0x81u && c <= 0x9Fu) || (c >= 0xE0u && c <= 0xFCu) ? 2u : 1u;
        const bool space = c == 0x20u || (c == 0x81u && static_cast<uint8_t>(s[i + 1u]) == 0x40u);
        i += size;
        if (space && i < length)
            from = i;
    }
    return name + from;
#else
    return name;
#endif
}

void install(PS2Runtime &runtime)
{
    struct Bind
    {
        uint32_t address;
        PS2Runtime::RecompiledFunction function, *before;
    };
    const Bind binds[] = {{kOpen, &openHandler, &g_open}, {kShow, &showHandler, &g_show}, {kFrame, &frameHandler, &g_frame}};
    bool ok = !runtime.hasFunction(kResume);
    for (const Bind &b : binds)
        ok = ok && runtime.hasFunction(b.address);
    if (!ok || !runtime.replaceFunction(kResume, &resumeHandler))
    {
        std::fprintf(stderr, "[goal-tag] the game code is not the expected one: no goal in the camp menu\n");
        return;
    }
    g_ram = runtime.memory().getRDRAM();
    for (const Bind &b : binds)
    {
        *b.before = runtime.lookupFunction(b.address);
        ok = runtime.replaceFunction(b.address, b.function) && ok;
    }
    std::fprintf(stderr, "[goal-tag] the story's next place in the camp menu: %s%s\n", sq_map_marks::story() ? "on" : "off", ok ? "" : " (NOT fully bound)");
}
}
