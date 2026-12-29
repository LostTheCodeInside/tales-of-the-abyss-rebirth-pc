#include "sound_menu.h"

#include "extras_page.h"

#include "../launcher/config.h"
#include "ps2_error_stop.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "ps2x/iop/audio_volume.h"
#include "runtime/ps2_save_state.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

void sub_0037FDE0_0x37fde0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // the Sound window: open
void sub_003801B0_0x3801b0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // its rows, drawn again
void sub_0037F9A0_0x37f9a0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // left / right in a row
void sub_0037FC30_0x37fc30(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // the cursor to a row
void sub_00380130_0x380130(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // the window slides out
void sub_0037B0A0_0x37b0a0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // the pad while it is open
void sub_0037E770_0x37e770(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // the page's help lines
void sub_00328440_0x328440(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // the page's "Default", confirmed

// How it hangs together (SLUS-21386 addresses).
//
// The window (config page + 0x420) is made from a table of 47 pictures and one of 9 texts. We open it with longer tables: the
// game's own, the lower edge 30 units further down, and behind them the pieces of one more row, copies of the last one. The
// game's functions know four rows (Output, BGM, SE, Voices) and go on by the old numbers; ours is drawn after them. The
// window's counts say whether it has our row, so a save state made with the window open goes on also where the row is
// switched off, and one made without it stays as it was.
//
// The game's functions are called from a small coroutine, as in extras_menu.cpp: its frame is on the guest stack, and its
// return address kResume is a code address without a function table entry of its own.
namespace toa::sound_menu
{
using namespace extras_menu::page;
namespace
{
    namespace vol = ps2x::audio_volume;

    constexpr uint32_t kOpen = TOA_A(0x37FDE0u), kDraw = TOA_A(0x3801B0u), kChange = TOA_A(0x37F9A0u), kCursorRow = TOA_A(0x37FC30u);
    constexpr uint32_t kSlideOut = TOA_A(0x380130u), kPad = TOA_A(0x37B0A0u), kHelp = TOA_A(0x37E770u), kDefault = TOA_A(0x328440u);
    constexpr uint32_t kResume = kOpen + 4u;
    constexpr uint32_t kPlaceSprite = TOA_A(0x346650u), kSpriteBox = TOA_A(0x368580u), kSpriteArea = TOA_A(0x368530u), kTextShade = TOA_A(0x33CF60u);
    constexpr uint32_t kSpriteTable = TOA_A(0x551D80u), kTextTable = TOA_A(0x552380u), kWindowInk = TOA_A(0x5D6998u);
    constexpr uint32_t kGame = TOA_A(0x5D7808u), kTitleSettings = TOA_A(0x615C68u); // the settings: of the game, of the title menu

    // the config page and the window
    constexpr uint32_t kWindowAt = 0x420u, kRowAt = 0x69Cu, kSoundItem = 4u;
    constexpr uint32_t kWCount = 4u, kWTextCount = 0xCu, kWFrom = 0xA8u, kWSettings = 0xACu;
    constexpr uint32_t kGameSprites = 47u, kGameTexts = 9u, kLineSprites = 3u, kBarSprites = 6u;
    constexpr uint32_t kLine0 = kGameSprites, kBar0 = kLine0 + kLineSprites, kOurSprites = kBar0 + kBarSprites;
    constexpr uint32_t kLabel = kGameTexts, kNumber = kGameTexts + 1u, kOurTexts = kGameTexts + 2u;
    constexpr uint32_t kLastRow = 3u, kOurRow = 4u; // Output, BGM, SE, Voices, Movies
    constexpr float kPitch = 30.0f, kBarWidth = 144.0f;
#ifdef TOA_REGION_JP
    constexpr float kTextY = 5.0f + kOurRow * kPitch;
    constexpr uint32_t kHelpFont = 0x14u;
#else
    constexpr float kTextY = 2.0f + kOurRow * kPitch;
    constexpr uint32_t kHelpFont = 0x12u;
#endif
    constexpr float kBarY = 13.0f + kOurRow * kPitch;
    constexpr int kFull = 127; // the game's scale

#ifdef TOA_REGION_JP
    constexpr const char *kMovies = "\x83\x80\x81\x5B\x83\x72\x81\x5B";
    // Set into the first line, behind its three kinds of sound: the text has three lines, all the box holds.
    constexpr const char *kHelpBegins = "\x82\x61\x82\x66\x82\x6C\x82\xE2\x82\x72\x82\x64\x81\x41\x83\x7B\x83\x43\x83\x58", *kHelpMore = "\x81\x41\x83\x80\x81\x5B\x83\x72\x81\x5B";
#else
    constexpr const char *kMovies = "Movies", *kHelpLine = "\nMovies sets the sound of the animated cutscenes.";
#endif
    constexpr uint32_t kHelpString = TOA_A(0x5BAC00u), kHelpMost = 0xE0u;

    // The coroutine's frame; behind it, for the opening, the tables.
    constexpr uint32_t kFrameMagic = 0x564D4E53u, kFrameSize = 0x1A0u;
    enum FrameField : uint32_t
    {
        kFMagic = 0u, kFKind = 4u, kFStep = 8u, kFRa = 0xCu, kFSerial = 0x10u, kFArg = 0x14u, kFParam = 0x18u, kFResult = 0x1Cu, kFSp = 0x20u,
        kFTexts = 0x24u, kFShown = 0x28u, kFFrom = 0x30u /* two corners, 8 bytes each */, kFNumber = 0x40u, kFString = 0x60u,
    };
    enum Kind : uint32_t { kRunOpen = 1u, kRunDraw, kRunPad, kRunHelp };
    static_assert(kFString + kHelpMost <= kFrameSize);

    bool g_enabled = true;
    std::filesystem::path g_ini;
    // EE thread only
    int g_value = -1;          // the row's number while its percent is the one in force (0-127 does not fit in 0-100)
    int g_drawn = -1;          // the number on the screen
    uint32_t g_loads = 0u;     // save states loaded when it was drawn
    bool g_moved = false;      // by this row, not yet in toa.ini
    int32_t g_row = -1;        // the cursor's row before the pad was read

    int percentOf(int value) { return (value * 100 + kFull / 2) / kFull; }
    int valueNow()
    {
        const int percent = vol::g_percent[vol::Movie].load(std::memory_order_relaxed);
        if (g_value < 0 || percentOf(g_value) != percent)
            g_value = (percent * kFull + 50) / 100; // percentOf() of it is the same percent again, for every percent
        return g_value;
    }
    void setValue(int value)
    {
        g_value = value;
        vol::setPercent(vol::Movie, percentOf(value));
        g_moved = true;
    }
    void store()
    {
        if (!g_moved)
            return;
        g_moved = false;
        const int percent = vol::g_percent[vol::Movie].load(std::memory_order_relaxed);
        std::string error;
        if (config::save(g_ini, {{"Audio", "MovieVolume", std::to_string(percent)}}, error))
            std::fprintf(stderr, "[sound-menu] Movies volume %d %% saved\n", percent);
        else
            std::fprintf(stderr, "[sound-menu] Movies volume %d %%, toa.ini not saved: %s\n", percent, error.c_str());
    }

    bool hasRow(uint32_t w) { return rd(w + kWCount) == kOurSprites && rd(w + kWTextCount) == kOurTexts; }

    // --- the tables: the game's, with a row more --------------------------------------------------------------------
    constexpr uint32_t kSpriteEntry = 0x20u, kTextEntry = 0x18u;
    bool tablesKnown()
    {
        uint32_t sprites = 0u, texts = 0u;
        while (sprites <= kGameSprites && static_cast<int16_t>(rd(kSpriteTable + sprites * kSpriteEntry)) != -1000)
            ++sprites;
        while (texts <= kGameTexts && rd(kTextTable + texts * kTextEntry) != 0u)
            ++texts;
        return sprites == kGameSprites && texts == kGameTexts;
    }
    float asFloat(uint32_t v) { float f; std::memcpy(&f, &v, 4u); return f; }
    uint32_t asWord(float f) { uint32_t v; std::memcpy(&v, &f, 4u); return v; }
    void addTo(uint32_t a, float d) { wr(a, asWord(asFloat(rd(a)) + d)); }
    void copyEntry(uint32_t to, uint32_t from, uint32_t size) { std::memmove(g_ram + (to & kRamMask), g_ram + (from & kRamMask), size); }
    uint32_t makeTables(uint32_t at) // returns where the texts begin
    {
        constexpr uint32_t kW = 8u /* s16 width, s16 height */, kY = 0x10u;
        const auto entry = [at](uint32_t i) { return at + i * kSpriteEntry; };
        const auto longer = [&](uint32_t i, bool height) {
            const uint32_t size = rd(entry(i) + kW), d = static_cast<uint32_t>(kPitch);
            wr(entry(i) + kW, height ? size + (d << 16) : (size & 0xFFFF0000u) | ((size + d) & 0xFFFFu));
        };
        copyEntry(at, kSpriteTable, kGameSprites * kSpriteEntry);
        for (const uint32_t i : {1u /* shadow below */, 4u, 5u, 7u /* lower corners and edge */, 24u /* end of the upright line */})
            addTo(entry(i) + kY, kPitch);
        longer(0u, true); // shadow at the side
        longer(10u, true); // the middle
        for (const uint32_t i : {8u, 9u, 25u}) // turned pictures: the length is their width
            longer(i, false);
        constexpr uint32_t kFourthLine[kLineSprites] = {14u, 18u, 22u}, kVoicesBar = kGameSprites - kBarSprites;
        for (uint32_t i = 0u; i < kLineSprites; ++i)
            copyEntry(entry(kLine0 + i), kSpriteTable + kFourthLine[i] * kSpriteEntry, kSpriteEntry), addTo(entry(kLine0 + i) + kY, kPitch);
        for (uint32_t i = 0u; i < kBarSprites; ++i)
            copyEntry(entry(kBar0 + i), kSpriteTable + (kVoicesBar + i) * kSpriteEntry, kSpriteEntry), addTo(entry(kBar0 + i) + kY, kPitch);
        copyEntry(entry(kOurSprites), kSpriteTable + kGameSprites * kSpriteEntry, kSpriteEntry); // the end mark

        const uint32_t texts = entry(kOurSprites + 1u);
        copyEntry(texts, kTextTable, kGameTexts * kTextEntry);
        constexpr uint32_t kVoicesLabel = 6u, kVoicesNumber = 2u, kTextY0 = 0xCu;
        copyEntry(texts + kLabel * kTextEntry, kTextTable + kVoicesLabel * kTextEntry, kTextEntry);
        copyEntry(texts + kNumber * kTextEntry, kTextTable + kVoicesNumber * kTextEntry, kTextEntry);
        addTo(texts + kLabel * kTextEntry + kTextY0, kPitch);
        addTo(texts + kNumber * kTextEntry + kTextY0, kPitch);
        std::memset(g_ram + ((texts + kOurTexts * kTextEntry) & kRamMask), 0, kTextEntry);
        return texts;
    }
    static_assert((kOurSprites + 1u) * kSpriteEntry + (kOurTexts + 1u) * kTextEntry <= kTables);

    // --- runs -------------------------------------------------------------------------------------------------------
    void putString(uint32_t a, std::string_view s, uint32_t most)
    {
        const uint32_t n = std::min<uint32_t>(static_cast<uint32_t>(s.size()), most - 1u);
        std::memset(g_ram + (a & kRamMask), 0, most);
        std::memcpy(g_ram + (a & kRamMask), s.data(), n);
    }

    void openRun(Run &run)
    {
        const uint32_t f = run.frame, w = rd(f + kFArg), tables = f + kFrameSize;
        run.steps.push_back([=] { return call(kWindowOpen, {w, rd(f + kFParam)}); });
        run.steps.push_back([=] {
            const uint32_t from = rd(rd(rd(f + kFParam) + 0x10u)); // 1: the title menu
            wr(w + kWFrom, from);
            wr(w + kWSettings, from == 1u ? kTitleSettings : rd(kGame));
            wr(f + kFTexts, makeTables(tables));
            return call(kSprites, {w, tables});
        });
        run.steps.push_back([=] { return call(kTexts, {w, rd(f + kFTexts)}); });
        for (uint32_t i = 0u; i < kOurTexts; ++i)
            run.steps.push_back([=] { return call(kTextColour, {text(w, i), kWindowInk}); });
    }

    // The game's rows, then ours the way the game draws Voices.
    void drawSteps(Run &run, uint32_t w)
    {
        const uint32_t f = run.frame;
        run.steps.push_back([=] { return call(kDraw, {w}); });
        run.steps.push_back([=] {
            const int value = valueNow();
            char number[8];
            std::snprintf(number, sizeof number, "%3d", value);
            putString(f + kFString, kMovies, 0x20u);
            putString(f + kFNumber, number, 0x10u);
            wr(f + kFShown, static_cast<uint32_t>(value));
            g_drawn = value;
            g_loads = ps2x::savestate::loadCount();
            return Call{};
        });
        const auto addOurs = [&](uint32_t i, uint32_t string, uint32_t width, float x) {
            run.steps.push_back([=] { return call(kSetText, {text(w, i), string, width, 0x17u, 0u, 1u}); });
            run.steps.push_back([=] { return call(kTextShade, {text(w, i), 0x80u, 0x80u, 0x80u, 0xFFu}); });
            run.steps.push_back([=] { return call(kPlaceText, {w, text(w, i)}, {x, kTextY}); });
        };
        addOurs(kLabel, f + kFString, 0x15u, 8.0f);
        addOurs(kNumber, f + kFNumber, 0x10u, 284.0f);
        for (uint32_t i = kLine0; i < kOurSprites; ++i)
            run.steps.push_back([=] { return virtualCall(sprite(w, i), 0x18u); });
        struct Part { uint32_t i; float x, h; }; // h: a bar as long as the value; the order is the game's
        constexpr Part kParts[] = {{0u, 136.0f, 0.0f}, {2u, 136.0f, 0.0f}, {3u, 144.0f, 0.0f}, {4u, 272.0f, 0.0f}, {1u, 136.0f, 8.0f}, {5u, 136.0f, 10.0f}};
        for (const Part &p : kParts)
        {
            if (p.h != 0.0f)
            {
                run.steps.push_back([=] { return call(kSpriteBox, {sprite(w, kBar0 + p.i)}, {static_cast<float>(rd(f + kFShown)) / kFull * kBarWidth, p.h}); });
                run.steps.push_back([=] {
                    const auto width = static_cast<uint32_t>(static_cast<float>(rd(f + kFShown)) / kFull * kBarWidth), height = static_cast<uint32_t>(p.h);
                    wr(f + kFFrom, 0u), wr(f + kFFrom + 4u, width | width << 16);
                    wr(f + kFFrom + 8u, height << 16), wr(f + kFFrom + 12u, height << 16);
                    return call(kSpriteArea, {sprite(w, kBar0 + p.i), f + kFFrom, f + kFFrom + 8u});
                });
            }
            run.steps.push_back([=] { return call(kPlaceSprite, {w, sprite(w, kBar0 + p.i)}, {p.x, kBarY}); });
        }
    }

    std::string helpText()
    {
        const char *old = reinterpret_cast<const char *>(g_ram + (kHelpString & kRamMask));
        const std::string_view now(old, strnlen(old, kHelpMost));
#ifdef TOA_REGION_JP
        const std::string_view begins(kHelpBegins);
        return now.starts_with(begins) && now.size() + std::strlen(kHelpMore) < kHelpMost ? std::string(begins) + kHelpMore + std::string(now.substr(begins.size())) : std::string();
#else
        // two lines and room for ours; another image may have put more there
        return std::count(now.begin(), now.end(), '\n') == 1 && now.size() + std::strlen(kHelpLine) < kHelpMost ? std::string(now) + kHelpLine : std::string();
#endif
    }
    void helpRun(Run &run)
    {
        const uint32_t f = run.frame, help = rd(f + kFArg);
        run.steps.push_back([=] { return call(kHelp, {help, kSoundItem}); });
        run.steps.push_back([=] {
            const std::string s = helpText();
            if (s.empty())
                return Call{};
            putString(f + kFString, s, kHelpMost);
            return call(kSetText, {text(help, 1u), f + kFString, kHelpFont, kHelpFont, 0u, 1u});
        });
        run.steps.push_back([=] { return rd8(f + kFString) == 0u ? Call{} : call(kPlaceText, {help, text(help, 1u)}, {45.0f, 6.0f}); });
    }

    // --- the coroutine ----------------------------------------------------------------------------------------------
    Run g_run; // the steps of the frame at g_run.frame; made again when another frame (a loaded save state) comes back
    uint32_t g_serial = 0u;

    void make(uint32_t f)
    {
        Run run{f, rd(f + kFSerial), {}};
        switch (rd(f + kFKind))
        {
        case kRunOpen: openRun(run); break;
        case kRunDraw: drawSteps(run, rd(f + kFArg)); break;
        case kRunPad:
            drawSteps(run, rd(f + kFArg) + kWindowAt);
            run.steps.push_back([f] { return call(kPad, {rd(f + kFArg)}); });
            break;
        case kRunHelp: helpRun(run); break;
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
                make(f); // a call ran another of ours (the pad: a row drawn again)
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
        SET_GPR_U32(ctx, 2, rd(f + kFResult));
        SET_GPR_U32(ctx, 31, ra);
        SET_GPR_U32(ctx, 29, rd(f + kFSp));
        g_run = {};
        ctx->pc = ra;
    }
    void start(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, Kind kind, uint32_t arg, uint32_t param = 0u, uint32_t result = 0u)
    {
        const uint32_t sp = GPR_U32(ctx, 29), f = (sp - kFrameSize - (kind == kRunOpen ? kTables : 0u)) & ~15u;
        std::memset(g_ram + (f & kRamMask), 0, kFrameSize);
        wr(f + kFKind, kind);
        wr(f + kFRa, GPR_U32(ctx, 31));
        wr(f + kFSerial, ++g_serial);
        wr(f + kFArg, arg);
        wr(f + kFParam, param);
        wr(f + kFResult, result);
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
            std::fprintf(stderr, "[sound-menu] resume without a frame (sp 0x%08X): the game cannot go on\n", f);
            ps2x::stopOnError(*runtime);
            return;
        }
        go(rdram, ctx, runtime);
    }

    // --- the wrappers -----------------------------------------------------------------------------------------------
    // A step of ours calls the game's own code: straight to it.
    bool entered(const R5900Context *ctx, uint32_t entry) { return ctx->pc == entry && GPR_U32(ctx, 31) != kResume; }

    void openHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (g_enabled && entered(ctx, kOpen) && tablesKnown())
            start(rdram, ctx, runtime, kRunOpen, GPR_U32(ctx, 4), GPR_U32(ctx, 5));
        else
            sub_0037FDE0_0x37fde0(rdram, ctx, runtime);
    }
    void drawHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (entered(ctx, kDraw) && hasRow(GPR_U32(ctx, 4)))
            start(rdram, ctx, runtime, kRunDraw, GPR_U32(ctx, 4));
        else
            sub_003801B0_0x3801b0(rdram, ctx, runtime);
    }
    void changeHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t w = GPR_U32(ctx, 4);
        if (!entered(ctx, kChange) || GPR_U32(ctx, 6) != kOurRow || !hasRow(w))
        {
            sub_0037F9A0_0x37f9a0(rdram, ctx, runtime);
            return;
        }
        const int old = valueNow(), value = std::clamp(old + static_cast<int32_t>(GPR_U32(ctx, 7)), 0, kFull);
        if (value != old)
            setValue(value);
        start(rdram, ctx, runtime, kRunDraw, w, 0u, value != old ? 1u : 0u); // 1: the game plays its sound
    }
    // The game counts four rows round: the step over an end goes by our row.
    void cursorHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t w = GPR_U32(ctx, 4), row = GPR_U32(ctx, 6);
        if (entered(ctx, kCursorRow) && g_row >= 0 && hasRow(w))
        {
            const auto before = static_cast<uint32_t>(g_row);
            const uint32_t to = before == kLastRow && row == 0u    ? kOurRow // down from Voices
                                : before == 0u && row == kLastRow  ? kOurRow // up from Output
                                : row > kOurRow                    ? 0u      // down from Movies
                                                                   : row;
            if (to != row)
            {
                wr(w - kWindowAt + kRowAt, to);
                SET_GPR_U32(ctx, 6, to);
            }
        }
        sub_0037FC30_0x37fc30(rdram, ctx, runtime);
    }
    void padHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t page = GPR_U32(ctx, 4), ra = GPR_U32(ctx, 31);
        const bool here = ctx->pc == kPad && hasRow(page + kWindowAt);
        if (here && ra != kResume && (valueNow() != g_drawn || g_loads != ps2x::savestate::loadCount())) // moved in the F1 panel, or a state was loaded
        {
            start(rdram, ctx, runtime, kRunPad, page);
            return;
        }
        if (here)
            g_row = static_cast<int32_t>(rd(page + kRowAt));
        sub_0037B0A0_0x37b0a0(rdram, ctx, runtime);
        if (ctx->pc == ra)
            g_row = -1;
    }
    void slideOutHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kSlideOut)
            store();
        sub_00380130_0x380130(rdram, ctx, runtime);
    }
    void helpHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (g_enabled && entered(ctx, kHelp) && GPR_U32(ctx, 5) == kSoundItem)
            start(rdram, ctx, runtime, kRunHelp, GPR_U32(ctx, 4));
        else
            sub_0037E770_0x37e770(rdram, ctx, runtime);
    }
    void defaultHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (g_enabled && ctx->pc == kDefault && vol::g_percent[vol::Movie].load(std::memory_order_relaxed) != 100)
        {
            setValue(kFull);
            store();
        }
        sub_00328440_0x328440(rdram, ctx, runtime);
    }
}

void install(PS2Runtime &runtime, const std::filesystem::path &ini)
{
    const char *setting = std::getenv("TOA_SOUND_MENU");
    g_enabled = !(setting && std::strcmp(setting, "0") == 0);
    g_ini = ini;
    // Bound also when off: a save state made with the window open still goes on. Off adds no row.
    struct Bind
    {
        uint32_t address;
        PS2Runtime::RecompiledFunction function;
    };
    constexpr Bind kBinds[] = {{kOpen, &openHandler}, {kDraw, &drawHandler}, {kChange, &changeHandler}, {kCursorRow, &cursorHandler},
                               {kPad, &padHandler}, {kSlideOut, &slideOutHandler}, {kHelp, &helpHandler}, {kDefault, &defaultHandler}};
    bool ok = !runtime.hasFunction(kResume);
    for (const Bind &b : kBinds)
        ok = ok && runtime.hasFunction(b.address);
    if (!ok || !runtime.replaceFunction(kResume, &resumeHandler))
    {
        std::fprintf(stderr, "[sound-menu] the game code is not the expected one: no Movies row in Config > Sound\n");
        return;
    }
    g_ram = runtime.memory().getRDRAM();
    for (const Bind &b : kBinds)
        ok = runtime.replaceFunction(b.address, b.function) && ok;
    std::fprintf(stderr, "[sound-menu] %s%s\n", g_enabled ? "on" : "off (TOA_SOUND_MENU=0)", ok ? "" : " (NOT fully bound)");
}
}
