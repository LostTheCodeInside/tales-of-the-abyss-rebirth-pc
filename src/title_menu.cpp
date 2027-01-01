#include "title_menu.h"

#include "autosave_card.h"
#include "extras_page.h"
#include "ng_plus.h"
#include "title_labels.h"

#include "ps2_error_stop.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"

#include <atomic>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

void sub_002B1CA0_0x2b1ca0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // title: one frame
void sub_002B2A10_0x2b2a10(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // title: release everything
void sub_002B12B0_0x2b12b0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // mode 2 (Load list): start
void sub_002B1240_0x2b1240(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // mode 2: one frame
void sub_002B13D0_0x2b13d0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // mode 3 (Config): start
void sub_002B1380_0x2b1380(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // mode 3: one frame
void sub_003A90F0_0x3a90f0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // Grade Shop: one frame
void sub_0037D090_0x37d090(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // Config menu: draw

// The retail title code runs unchanged; these are wrappers around it (SLUS-21386 addresses).
//
// Title object T = *0x5D7C64: +8 cursor (0 New Game, 1 Continue, 2 Config, 3 and 4 the two records), +0xC menu revealed,
// +0x14 alpha, +0x18 / +0x1C never used by the game; sprites of 0x180 bytes at 0x4A0 + entry * 0x180. The retail frame
// moves the cursor, draws the entry it names as selected and confirms it. The wrapper keeps its own row over more
// entries and, before the retail frame runs, presets T+8 so that the retail step ends on the retail entry of that row,
// or on a value that names none (the row is one of the new entries, drawn with our own sprites).
//
// Our block (guest heap, at T+0x18) holds our three sprites, page and row, so save states carry it. It is released when the
// game releases the title.
//
// What a confirmed row does:
//   Extras: switch pages here and consume the press, as for Cancel on that page.
//   New Game, Config, records: retail. Load Game: the retail Continue (mode 2, the Load list).
//   Continue: mode 2 with bit 0x4000: the wrapper starts the game's load of the autosave slot instead of the list, and
//     then does what sub_00341500 does after a load from the list. A failed load opens the list.
//   New Game+: the whole retail New Game path first (fresh game, party, start map); then, instead of mode 6, mode 3 with
//     bit 0x4000: the Grade Shop. When it closes: mode 6, the retail start. Cancel in its list: back to the title.
// Bits 0x2000 / 0x4000 of the mode word (g_Game + 0x3AC) are free: the game masks the word with 0xFFF, uses 0x8000 for
// "started", and every mode write clears them.
//
// Guest functions are called from a small coroutine: its frame is on the guest stack, its return address kResume is a
// code address without a function table entry of its own. A call that has to give way to the scheduler comes back there.
namespace toa::title_menu
{
namespace
{
    constexpr uint32_t kRamMask = PS2_RAM_SIZE - 1u;
    constexpr uint32_t kGamePtr = TOA_A(0x5D7808u), kTitlePtr = TOA_A(0x5D7C64u), kPadPtr = TOA_A(0x5D8078u);
    constexpr uint32_t kRecordsShown = TOA_A(0x615670u); // != 0: Sound Test and Game Record are in the menu
    constexpr uint32_t kResources = TOA_A(0x5E5400u), kMenuPlayer = TOA_A(0x638A00u);
    constexpr uint32_t kTick = TOA_A(0x2B1CA0u), kCleanup = TOA_A(0x2B2A10u), kResume = TOA_A(0x2B3424u);
    constexpr uint32_t kLoadedFromMenu = TOA_A(0x64A2C4u);
    constexpr uint32_t kLoadInit = TOA_A(0x2B12B0u), kLoadTick = TOA_A(0x2B1240u);
    constexpr uint32_t kConfigInit = TOA_A(0x2B13D0u), kConfigTick = TOA_A(0x2B1380u), kShopTick = TOA_A(0x3A90F0u);
    constexpr uint32_t kAlloc = TOA_A(0x334F10u), kFree = TOA_A(0x334EB0u);
    constexpr uint32_t kCreate = TOA_A(0x294390u), kGet = TOA_A(0x293630u), kRelease = TOA_A(0x293820u);
    constexpr uint32_t kSpriteCtor = TOA_A(0x2B0450u), kSpritePicture = TOA_A(0x3685A0u), kSpriteAlpha = TOA_A(0x33E930u);
    constexpr uint32_t kSpriteLayer = TOA_A(0x367E80u);
    constexpr uint32_t kEnterLoaded = TOA_A(0x2C8240u), kApplySound = TOA_A(0x328010u);

    constexpr uint32_t kMode = 0x3ACu, kModePrev = 0x3AEu, kFlags = 0x58u, kItemCap = 0x3DEu, kBought = 0x3D0C0u;
    constexpr uint16_t kModeMask = 0x0FFFu, kOurs = 0x4000u, kStep2 = 0x2000u, kStarted = 0x8000u;
    constexpr uint32_t kFlagOnlyNewGame = 0x7DBu, kFlagShopDone = 0x7DDu;
    constexpr uint32_t kMenuDraw = TOA_A(0x37D090u);
    // A story flag set by our New Game+ (when the shop is left): it opens Very Hard /
    // Unknown in that game's Config menu. Saved with the game like every flag.
    constexpr uint32_t kFlagOurNgPlus = ng_plus::kOurGameFlag;
    constexpr uint32_t kClears = 0x2154u; // the save's clear count (the retail gate of Very Hard / Unknown)
    constexpr uint32_t kCfgContext = 0xA8u, kCfgTarget = 0xACu, kCfgFour = 0xCu; // menu object; 1 = from the title
    constexpr uint32_t kUp = 0x801000u, kDown = 0x404000u;
#ifdef TOA_REGION_JP
    constexpr uint32_t kAccept = 0x20u, kCancel = 0x40u;
#else
    constexpr uint32_t kAccept = 0x40u, kCancel = 0x20u;
#endif
    constexpr uint32_t kConfirm = 0x800u | kAccept;

    constexpr uint32_t kSpriteSize = 0x180u, kRetailSprites = 0x4A0u;
    constexpr float kX = 320.0f, kLastY = 412.0f, kHiddenY = -200.0f;

    // Our block.
    constexpr uint32_t kOldMagic = 0x554E4D54u, kBlockMagic = 0x324E4D54u, kNone = 0x454E4F4Eu; // TMNU, TMN2, NONE
    constexpr uint32_t kSpriteCount = title_labels::kPictureCount / 2u;
    constexpr uint32_t kBTitle = 4u, kBHandle = 8u, kBTex = 0xCu, kBRow = 0x10u, kBContinue = 0x14u, kBDrawn = 0x18u,
                       kBChoice = 0x1Cu, kBRecords = 0x20u, kBExtras = 0x24u, kBSprites = 0x40u,
                       kBlockSize = kBSprites + kSpriteCount * kSpriteSize;
    enum Choice : uint32_t { kRetail = 0u, kContinueAutosave = 1u, kNewGamePlus = 2u };

    // The coroutine's frame.
    constexpr uint32_t kFrameMagic = 0x4F524F43u, kFrameSize = 0x80u;
    constexpr uint32_t kFKind = 4u, kFStep = 8u, kFRa = 0xCu, kFBlock = 0x10u, kFBuffer = 0x14u, kFHandle = 0x18u,
                       kFChoice = 0x1Cu, kFSource = 0x20u; // kFSource: the {data, size, 0, name} of the create call
    constexpr uint32_t kFSound = kFChoice; // draw only, survives a suspended sprite update
    // Keep the first four values for states taken inside a guest call.
    enum Kind : uint32_t { kOldBuild = 1u, kOldDraw, kOldClean, kLoaded, kBuild, kDraw, kClean, kReplace };

    bool g_enabled = true;                // in force (EE thread)
    std::atomic<bool> g_want{true};       // the panel's switch (sq-markers-070): taken at the start of a title screen
    uint32_t g_tickTitle = 0u;            // the title object of the last title tick (EE thread); 0 after its cleanup
    std::filesystem::path g_disc;
    uint32_t g_loadWait = 0u;

    uint32_t rd32(const uint8_t *rdram, uint32_t a)
    {
        uint32_t v = 0u;
        std::memcpy(&v, rdram + (a & kRamMask & ~3u), 4u);
        return v;
    }
    void wr32(uint8_t *rdram, uint32_t a, uint32_t v) { std::memcpy(rdram + (a & kRamMask & ~3u), &v, 4u); }
    uint16_t rd16(const uint8_t *rdram, uint32_t a)
    {
        uint16_t v = 0u;
        std::memcpy(&v, rdram + (a & kRamMask & ~1u), 2u);
        return v;
    }
    void wr16(uint8_t *rdram, uint32_t a, uint16_t v) { std::memcpy(rdram + (a & kRamMask & ~1u), &v, 2u); }
    void wr8(uint8_t *rdram, uint32_t a, uint8_t v) { rdram[a & kRamMask] = v; }
    float rdF(const uint8_t *rdram, uint32_t a)
    {
        const uint32_t v = rd32(rdram, a);
        float f = 0.0f;
        std::memcpy(&f, &v, 4u);
        return f;
    }
    void wrF(uint8_t *rdram, uint32_t a, float f)
    {
        uint32_t v = 0u;
        std::memcpy(&v, &f, 4u);
        wr32(rdram, a, v);
    }

    bool gameFlag(const uint8_t *rdram, uint32_t flag)
    {
        const uint32_t game = rd32(rdram, kGamePtr);
        return game != 0u && ((rdram[(game + kFlags + (flag >> 3)) & kRamMask] >> (flag & 7u)) & 1u) != 0u;
    }

    // The pictures of our labels, made once per run.
    const std::vector<uint8_t> &labels()
    {
        static const std::vector<uint8_t> tim2 = [] {
            std::string why;
            const std::vector<uint8_t> logo = title_labels::readLogo(g_disc, why);
            title_labels::Built built;
            if (!logo.empty())
                built = title_labels::build(logo.data(), logo.size()), why = built.why;
            if (built.tim2.empty())
            {
                std::fprintf(stderr, "[title-menu] New Game+, Load Game and Extras use the port's own font: %s\n", why.c_str());
                built = title_labels::buildPlain();
            }
            return built.tim2;
        }();
        return tim2;
    }

    // --- the rows ---------------------------------------------------------------------------------------------------
    enum class Entry { Continue, NewGame, NewGamePlus, LoadGame, Config, Extras, RecordA, RecordB };
    constexpr Entry kOwn[kSpriteCount] = {Entry::NewGamePlus, Entry::LoadGame, Entry::Extras};
    struct Rows
    {
        std::array<Entry, 5> at{};
        uint32_t count = 0u;
        bool extras = false;
    };
    Rows rowsOf(bool hasContinue, bool records, bool extras)
    {
        if (extras)
            return {{Entry::NewGamePlus, Entry::RecordA, Entry::RecordB}, records ? 3u : 1u, true};
        Rows r;
        if (hasContinue)
            r.at[r.count++] = Entry::Continue;
        r.at[r.count++] = Entry::NewGame;
        r.at[r.count++] = Entry::LoadGame;
        r.at[r.count++] = Entry::Config;
        r.at[r.count++] = Entry::Extras;
        return r;
    }
    Rows currentRows(const uint8_t *rdram, uint32_t block)
    {
        return rowsOf(rd32(rdram, block + kBContinue) != 0u, rd32(rdram, block + kBRecords) != 0u,
                      rd32(rdram, block + kBExtras) != 0u);
    }
    uint32_t rowOf(const Rows &r, Entry e)
    {
        for (uint32_t i = 0; i < r.count; ++i)
            if (r.at[i] == e)
                return i;
        return r.count;
    }
    float yOf(const Rows &r, Entry e)
    {
        const uint32_t row = rowOf(r, e);
        if (row == r.count)
            return kHiddenY;
        return r.extras ? 328.0f + 28.0f * static_cast<float>(row) : kLastY - 28.0f * static_cast<float>(r.count - 1u - row);
    }
    int retailEntry(Entry e) // the retail entry drawn for a row; -1: ours
    {
        switch (e)
        {
        case Entry::NewGame: return 0;
        case Entry::Continue: return 1;
        case Entry::Config: return 2;
        case Entry::RecordA: return 3;
        case Entry::RecordB: return 4;
        default: return -1;
        }
    }

    uint32_t titleOf(const uint8_t *rdram) { return rd32(rdram, kTitlePtr); }
    uint32_t blockOf(const uint8_t *rdram, uint32_t title, uint32_t magic = kBlockMagic)
    {
        const uint32_t block = rd32(rdram, title + 0x18u);
        const uint32_t bytes = magic == kOldMagic ? kBSprites + 2u * kSpriteSize : kBlockSize;
        if (block == 0u || (block & 3u) != 0u || block > PS2_RAM_SIZE - bytes)
            return 0u;
        return rd32(rdram, block) == magic && rd32(rdram, block + kBTitle) == title ? block : 0u;
    }
    uint32_t spriteAt(uint32_t block, uint32_t k) { return block + kBSprites + k * kSpriteSize; }
    void place(uint8_t *rdram, uint32_t sprite, float y) // sub_00368080
    {
        wrF(rdram, sprite + 0xCu, kX);
        wrF(rdram, sprite + 0x10u, y);
        wr8(rdram, sprite + 4u, 1u);
    }
    uint32_t alphaOf(const uint8_t *rdram, uint32_t title)
    {
        const float a = rdF(rdram, title + 0x14u);
        return a >= 255.0f ? 255u : a > 0.0f ? static_cast<uint32_t>(a) : 0u;
    }
    void layout(uint8_t *rdram, uint32_t title, uint32_t block, const Rows &rows)
    {
        for (Entry e : {Entry::NewGame, Entry::Continue, Entry::Config, Entry::RecordA, Entry::RecordB})
        {
            const auto index = static_cast<uint32_t>(retailEntry(e));
            if (index < 3u || rd32(rdram, block + kBRecords) != 0u)
                place(rdram, title + kRetailSprites + index * kSpriteSize, yOf(rows, e));
        }
        for (uint32_t k = 0; k < kSpriteCount; ++k)
            place(rdram, spriteAt(block, k), yOf(rows, kOwn[k]));
    }

    // Low bits select pictures. Include the page even when no custom sprite is selected.
    uint32_t drawWanted(const uint8_t *rdram, uint32_t title, uint32_t block)
    {
        const Rows rows = currentRows(rdram, block);
        const uint32_t row = rd32(rdram, block + kBRow);
        const Entry e = rows.at[row < rows.count ? row : 0u];
        uint32_t wanted = (alphaOf(rdram, title) << 8) | (rows.extras ? 0x80u : 0u);
        for (uint32_t k = 0; k < kSpriteCount; ++k)
            if (e == kOwn[k])
                wanted |= 1u << k;
        return wanted;
    }

    // --- the coroutine ----------------------------------------------------------------------------------------------
    enum class Next { Call, Skip, End };

    void arg(R5900Context *ctx, int n, uint32_t v) { SET_GPR_U32(ctx, 4 + n, v); }
    Next callVirtual(uint8_t *rdram, R5900Context *ctx, uint32_t object, uint32_t slot, uint32_t &target)
    {
        arg(ctx, 0, object);
        target = rd32(rdram, rd32(rdram, object) + slot);
        return Next::Call;
    }

    // Picture, size and alpha of sprite k, then its update: 3 calls, n = 0..2.
    Next spriteShow(uint8_t *rdram, R5900Context *ctx, uint32_t block, uint32_t k, uint32_t n, uint32_t wanted, uint32_t &target)
    {
        const uint32_t sprite = spriteAt(block, k);
        if (n == 0u)
        {
            const uint32_t picture = k * 2u + (((wanted >> k) & 1u) != 0u ? 0u : 1u);
            const uint32_t args[8] = {sprite, rd32(rdram, block + kBTex), picture, 0u, 0u, 0u, 256u, 32u};
            for (int i = 0; i < 8; ++i)
                arg(ctx, i, args[i]);
            target = kSpritePicture;
            return Next::Call;
        }
        if (n == 1u)
        {
            wrF(rdram, sprite + 0x150u, 256.0f); // sub_00368580
            wrF(rdram, sprite + 0x154u, 32.0f);
            wr8(rdram, sprite + 4u, 1u);
            arg(ctx, 0, sprite);
            arg(ctx, 1, wanted >> 8);
            target = kSpriteAlpha;
            return Next::Call;
        }
        return callVirtual(rdram, ctx, sprite, 0x10u, target);
    }

    Next buildStep(uint8_t *rdram, R5900Context *ctx, uint32_t f, uint32_t step, uint32_t &target)
    {
        constexpr uint32_t kFail = 40u;
        const uint32_t v0 = GPR_U32(ctx, 2), title = titleOf(rdram);
        uint32_t block = rd32(rdram, f + kFBlock);
        const auto fail = [&](const char *what) {
            std::fprintf(stderr, "[title-menu] %s: the retail menu stays\n", what);
            wr32(rdram, f + kFStep, kFail);
            return Next::Skip;
        };
        // A pre-TMN2 build suspended in a guest call owns smaller allocations. Unwind it
        // through the original failure steps, then retry with fresh sizes.
        if (rd32(rdram, f + kFKind) == kOldBuild && step < kFail)
        {
            wr32(rdram, f + kFStep, kFail);
            if (step == 1u)
                wr32(rdram, f + kFBlock, v0);
            if (step == 3u)
                wr32(rdram, f + kFHandle, v0);
            if (step == 2u || step == 3u)
            {
                const uint32_t buffer = step == 2u ? v0 : rd32(rdram, f + kFBuffer);
                if (!buffer)
                    return Next::Skip;
                arg(ctx, 0, buffer);
                target = kFree;
                return Next::Call;
            }
            // The first constructor returned at 6, the second at 7. Unlink both if present.
            if (step >= 7u && step <= 17u)
            {
                wr32(rdram, f + kFStep, 18u);
                return callVirtual(rdram, ctx, spriteAt(block, 1u), 0xCu, target);
            }
            if (step == 6u || step == 18u)
                return callVirtual(rdram, ctx, spriteAt(block, 0u), 0xCu, target);
            return Next::Skip;
        }
        switch (step)
        {
        case 0u:
            arg(ctx, 0, kBlockSize);
            target = kAlloc;
            return Next::Call;
        case 1u:
            if (v0 == 0u || (v0 & kRamMask) >= PS2_RAM_SIZE - kBlockSize)
                return fail("no guest memory");
            wr32(rdram, f + kFBlock, v0);
            std::memset(rdram + (v0 & kRamMask), 0, kBlockSize);
            arg(ctx, 0, static_cast<uint32_t>(labels().size()) + 64u);
            target = kAlloc;
            return Next::Call;
        case 2u:
        {
            const auto size = static_cast<uint32_t>(labels().size());
            if (v0 == 0u || (v0 & kRamMask) >= PS2_RAM_SIZE - size - 64u)
                return fail("no guest memory for the labels");
            const uint32_t data = (v0 + 63u) & ~63u;
            std::memcpy(rdram + (data & kRamMask), labels().data(), size);
            wr32(rdram, f + kFBuffer, v0);
            wr32(rdram, f + kFSource, data);
            wr32(rdram, f + kFSource + 4u, size);
            wr32(rdram, f + kFSource + 8u, 0u);
            wr32(rdram, f + kFSource + 12u, 0u);
            arg(ctx, 0, kResources);
            arg(ctx, 1, 9u); // a TIM2
            arg(ctx, 2, f + kFSource);
            arg(ctx, 3, 2u);
            target = kCreate;
            return Next::Call;
        }
        case 3u: // the resource holds its own copy now
            wr32(rdram, f + kFHandle, v0);
            arg(ctx, 0, rd32(rdram, f + kFBuffer));
            target = kFree;
            return Next::Call;
        case 4u:
            arg(ctx, 0, kResources);
            arg(ctx, 1, rd32(rdram, f + kFHandle));
            arg(ctx, 2, 0u);
            target = kGet;
            return Next::Call;
        case 5u:
        {
            const uint32_t count = v0 != 0u ? rd32(rdram, v0 + 8u) : 0u;         // sub_0011A760(object + 4, 0)
            const uint32_t tex = count != 0u ? rd32(rdram, rd32(rdram, v0 + 12u) + 4u) : 0u;
            if (tex == 0u || rd32(rdram, tex + 4u) < title_labels::kPictureCount)
                return fail("the label pictures were not taken");
            wr32(rdram, block + kBHandle, rd32(rdram, f + kFHandle));
            wr32(rdram, block + kBTex, tex);
            return Next::Skip;
        }
        default:
            break;
        }
        constexpr uint32_t firstShow = 6u + kSpriteCount, finish = firstShow + 5u * kSpriteCount;
        if (step >= 6u && step < firstShow)
        {
            arg(ctx, 0, spriteAt(block, step - 6u));
            target = kSpriteCtor;
            return Next::Call;
        }
        if (step == firstShow)
        {
            const bool records = rd32(rdram, kRecordsShown) != 0u;
            const bool autosave = autosave_card::hasAutosave();
            const Rows rows = rowsOf(autosave, records, false);
            wr32(rdram, block + kBTitle, title);
            wr32(rdram, block + kBContinue, autosave ? 1u : 0u);
            wr32(rdram, block + kBRecords, records ? 1u : 0u);
            wr32(rdram, block + kBRow,
                 rowOf(rows, autosave ? Entry::Continue : rd32(rdram, title + 8u) == 1u ? Entry::LoadGame : Entry::NewGame));
            layout(rdram, title, block, rows);
        }
        // Each sprite: layer, picture, alpha, update, attach.
        if (step >= firstShow && step < finish)
        {
            const uint32_t k = (step - firstShow) / 5u, n = (step - firstShow) % 5u, sprite = spriteAt(block, k);
            if (n == 0u)
            {
                arg(ctx, 0, sprite);
                arg(ctx, 1, 0u);
                target = kSpriteLayer;
                return Next::Call;
            }
            if (n == 4u)
                return callVirtual(rdram, ctx, sprite, 0x18u, target);
            return spriteShow(rdram, ctx, block, k, n - 1u, drawWanted(rdram, title, block), target);
        }
        if (step == finish)
        {
            const Rows rows = currentRows(rdram, block);
            const int shown = retailEntry(rows.at[rd32(rdram, block + kBRow)]);
            wr32(rdram, title + 8u, shown >= 0 ? static_cast<uint32_t>(shown) : 7u);
            wr32(rdram, block + kBDrawn, drawWanted(rdram, title, block));
            wr32(rdram, block, kBlockMagic);
            wr32(rdram, title + 0x18u, block);
            std::fprintf(stderr, "[title-menu] %u entries%s\n", rows.count,
                         rd32(rdram, block + kBContinue) ? " (Continue: the autosave)" : "");
            return Next::End;
        }
        if (step == kFail)
        {
            wr32(rdram, title + 0x18u, 0u);
            wr32(rdram, title + 0x1Cu, kNone);
            if (const uint32_t handle = rd32(rdram, f + kFHandle))
            {
                arg(ctx, 0, kResources);
                arg(ctx, 1, handle);
                target = kRelease;
                return Next::Call;
            }
            return Next::Skip;
        }
        if (step == kFail + 1u && block != 0u)
        {
            arg(ctx, 0, block);
            target = kFree;
            return Next::Call;
        }
        return Next::End;
    }

    Next drawStep(uint8_t *rdram, R5900Context *ctx, uint32_t f, uint32_t step, uint32_t &target)
    {
        const uint32_t block = rd32(rdram, f + kFBlock), wanted = rd32(rdram, block + kBDrawn);
        const uint32_t calls = 3u * (rd32(rdram, f + kFKind) == kOldDraw ? 2u : kSpriteCount);
        if (step < calls)
            return spriteShow(rdram, ctx, block, step / 3u, step % 3u, wanted, target);
        const uint32_t sound = rd32(rdram, f + kFSound);
        if (step == calls && sound != 0u)
        {
            arg(ctx, 0, extras_menu::page::kPage);
            arg(ctx, 1, sound);
            target = extras_menu::page::kSound;
            return Next::Call;
        }
        return Next::End;
    }

    Next cleanStep(uint8_t *rdram, R5900Context *ctx, uint32_t f, uint32_t step, uint32_t &target)
    {
        const uint32_t block = rd32(rdram, f + kFBlock), kind = rd32(rdram, f + kFKind);
        const uint32_t count = kind == kClean ? kSpriteCount : 2u;
        if (step < count)
            return callVirtual(rdram, ctx, spriteAt(block, step), 0xCu, target);
        if (step == count)
        {
            arg(ctx, 0, kResources);
            arg(ctx, 1, rd32(rdram, block + kBHandle));
            target = kRelease;
            return Next::Call;
        }
        if (step == count + 1u)
        {
            wr32(rdram, block, 0u);
            arg(ctx, 0, block);
            target = kFree;
            return Next::Call;
        }
        if (kind == kReplace)
            return Next::End;
        // The retail confirm has set the mode by now; the two new entries go another way from here.
        const uint32_t game = rd32(rdram, kGamePtr), choice = rd32(rdram, f + kFChoice);
        const uint16_t mode = rd16(rdram, game + kMode) & kModeMask;
        if (choice == kNewGamePlus && mode == 6u)
        {
            ng_plus::prepareFreshGame(rdram);
            wr16(rdram, game + kMode, 3u | kOurs);
        }
        else if (choice == kRetail && mode == 6u)
            ng_plus::clearBought(rdram); // New Game
        else if (choice == kContinueAutosave && mode == 2u)
        {
            g_loadWait = 0u;
            wr16(rdram, game + kMode, 2u | kOurs);
        }
        return Next::End;
    }

    // After a load from the list the game does this in sub_00341500, right before the mode's frame function.
    Next loadedStep(uint8_t *rdram, R5900Context *ctx, uint32_t step, uint32_t &target)
    {
        if (step == 0u)
        {
            arg(ctx, 0, 6u);
            target = kEnterLoaded;
            return Next::Call;
        }
        if (step == 1u)
        {
            wr32(rdram, kLoadedFromMenu, 0u);
            arg(ctx, 0, rd32(rdram, kGamePtr));
            target = kApplySound;
            return Next::Call;
        }
        return Next::End;
    }

    void start(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, Kind kind, uint32_t block, uint32_t choice = kRetail);

    void runFrame(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t f = GPR_U32(ctx, 29);
        const uint32_t kind = rd32(rdram, f + kFKind);
        for (;;)
        {
            const uint32_t step = rd32(rdram, f + kFStep);
            wr32(rdram, f + kFStep, step + 1u);
            uint32_t target = 0u;
            Next next = Next::End;
            switch (kind)
            {
            case kOldBuild:
            case kBuild: next = buildStep(rdram, ctx, f, step, target); break;
            case kOldDraw:
            case kDraw: next = drawStep(rdram, ctx, f, step, target); break;
            case kReplace:
            case kOldClean:
            case kClean: next = cleanStep(rdram, ctx, f, step, target); break;
            case kLoaded: next = loadedStep(rdram, ctx, step, target); break;
            default: break;
            }
            if (next == Next::Skip)
                continue;
            if (next == Next::End)
                break;
            SET_GPR_U32(ctx, 31, kResume);
            if (!runtime->dispatchGuestBranch(rdram, ctx, target, kResume - 8u, kResume, PS2Runtime::GuestBranchKind::DirectCall, "JAL"))
                return; // the scheduler goes on; the call comes back to kResume
        }
        const uint32_t ra = rd32(rdram, f + kFRa);
        wr32(rdram, f, 0u);
        SET_GPR_U32(ctx, 31, ra);
        SET_GPR_U32(ctx, 29, f + kFrameSize);
        switch (kind) // what the wrapped function was going to do
        {
        case kOldBuild:
        case kReplace:
            wr32(rdram, titleOf(rdram) + 0x1Cu, 0u);
            start(rdram, ctx, runtime, kBuild, 0u);
            return;
        case kOldDraw:
        case kBuild:
        case kDraw:
            ctx->pc = kTick;
            sub_002B1CA0_0x2b1ca0(rdram, ctx, runtime);
            return;
        case kOldClean:
        case kClean:
            ctx->pc = kCleanup;
            sub_002B2A10_0x2b2a10(rdram, ctx, runtime);
            return;
        default:
            ctx->pc = ra;
            return;
        }
    }

    void start(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, Kind kind, uint32_t block, uint32_t choice)
    {
        const uint32_t f = GPR_U32(ctx, 29) - kFrameSize;
        std::memset(rdram + (f & kRamMask), 0, kFrameSize);
        wr32(rdram, f, kFrameMagic);
        wr32(rdram, f + kFKind, kind);
        wr32(rdram, f + kFRa, GPR_U32(ctx, 31));
        wr32(rdram, f + kFBlock, block);
        wr32(rdram, f + kFChoice, choice);
        SET_GPR_U32(ctx, 29, f);
        runFrame(rdram, ctx, runtime);
    }

    void resumeHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (rd32(rdram, GPR_U32(ctx, 29)) != kFrameMagic)
        {
            std::fprintf(stderr, "[title-menu] resume without a frame (sp 0x%08X): the game cannot go on\n", GPR_U32(ctx, 29));
            ps2x::stopOnError(*runtime);
            return;
        }
        runFrame(rdram, ctx, runtime);
    }

    // --- the wrappers -----------------------------------------------------------------------------------------------
    // Moves our row by the pad, as the retail frame will (it only moves once the menu is revealed), and presets the retail
    // cursor so that its own step ends where the row wants it.
    uint32_t steer(uint8_t *rdram, uint32_t title, uint32_t block)
    {
        const Rows rows = currentRows(rdram, block);
        const uint32_t pad = rd32(rdram, kPadPtr);
        uint32_t repeat = rd32(rdram, pad + 0x48u);
        const uint32_t trigger = rd32(rdram, pad + 0x40u);
        if ((repeat & kUp) != 0u && (repeat & kDown) != 0u)
            wr32(rdram, pad + 0x48u, repeat &= ~kDown);
        const bool up = (repeat & kUp) != 0u, down = (repeat & kDown) != 0u;
        const bool moves = (up || down) && rd32(rdram, title + 0xCu) == 1u;
        uint32_t row = rd32(rdram, block + kBRow);
        if (row >= rows.count)
            row = 0u;
        if (moves)
            row = up ? (row + rows.count - 1u) % rows.count : (row + 1u) % rows.count;
        wr32(rdram, block + kBRow, row);

        const Entry entry = rows.at[row];
        int cursor = retailEntry(entry);
        wr32(rdram, block + kBChoice, kRetail);
        const bool confirm = (trigger & kConfirm) != 0u && (rdF(rdram, title + 0x14u) > 64.0f || up || down);
        const bool goBack = rows.extras && (trigger & kCancel) != 0u;
        if (goBack || (entry == Entry::Extras && (trigger & kConfirm) != 0u))
        {
            // Consume Start too, including simultaneous cancel + accept. Neither page
            // transition selects a retail row. Suppress a second move on the new page.
            wr32(rdram, pad + 0x40u, trigger & ~(kConfirm | kCancel));
            wr32(rdram, pad + 0x48u, repeat & ~(kConfirm | kCancel | kUp | kDown));
            wr32(rdram, title + 8u, 7u);
            if (!goBack && !confirm)
                return 0u;
            wr32(rdram, block + kBExtras, goBack ? 0u : 1u);
            const Rows next = currentRows(rdram, block);
            wr32(rdram, block + kBRow, goBack ? rowOf(next, Entry::Extras) : 0u);
            layout(rdram, title, block, next);
            return goBack ? extras_menu::page::kSoundCancel : extras_menu::page::kSoundOk;
        }
        if (confirm)
        {
            if (entry == Entry::Continue)
                wr32(rdram, block + kBChoice, kContinueAutosave);
            else if (entry == Entry::NewGamePlus)
                wr32(rdram, block + kBChoice, kNewGamePlus), cursor = 0;
            else if (entry == Entry::LoadGame)
                cursor = 1;
        }
        // Retail: up = -1, below 0 -> 4 (then 3, 4 -> 2 without the records); down = +1, above 4 -> 0 (without the
        // records 3, 4 -> 5 -> 0). 7 and -8 name no entry and survive that step from 8 and -9.
        int preset = cursor >= 0 ? cursor : 7;
        if (moves && cursor >= 0)
            preset = up ? cursor + 1 : cursor == 0 ? 4 : cursor - 1;
        else if (moves)
            preset = up ? 8 : -9;
        wr32(rdram, title + 8u, static_cast<uint32_t>(preset));
        return 0u;
    }

    void tickHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t title = ctx->pc == kTick ? titleOf(rdram) : 0u;
        // The panel's switch is taken on the first tick of a title screen (a title object this wrapper has not ticked
        // yet: the title tick runs only while a title is up, so "no title" is never seen here), never during one.
        const bool fresh = ctx->pc == kTick && (title == 0u || title != g_tickTitle);
        if (ctx->pc == kTick)
            g_tickTitle = title;
        if (fresh)
            if (const bool want = g_want.load(std::memory_order_acquire); want != g_enabled)
            {
                g_enabled = want;
                std::fprintf(stderr, "[title-menu] %s from the next title screen\n", want ? "on" : "off (the retail title)");
            }
        if (title != 0u && !gameFlag(rdram, kFlagOnlyNewGame))
        {
            if (const uint32_t block = blockOf(rdram, title))
            {
                const uint32_t sound = steer(rdram, title, block);
                if (const uint32_t wanted = drawWanted(rdram, title, block); wanted != rd32(rdram, block + kBDrawn))
                {
                    wr32(rdram, block + kBDrawn, wanted);
                    start(rdram, ctx, runtime, kDraw, block, sound);
                    return;
                }
            }
            else if (const uint32_t old = blockOf(rdram, title, kOldMagic))
            {
                wr32(rdram, title + 0x18u, 0u);
                start(rdram, ctx, runtime, kReplace, old);
                return;
            }
            else if (g_enabled && rd32(rdram, title + 0x1Cu) != kNone)
            {
                start(rdram, ctx, runtime, kBuild, 0u);
                return;
            }
        }
        sub_002B1CA0_0x2b1ca0(rdram, ctx, runtime);
    }

    void cleanupHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (const uint32_t title = ctx->pc == kCleanup ? titleOf(rdram) : 0u; title != 0u)
        {
            g_tickTitle = 0u; // the title ends: the next one (even at the same address) takes the panel's switch
            std::fprintf(stderr, "[title-menu] title closed\n");
            const uint32_t old = blockOf(rdram, title, kOldMagic);
            const uint32_t block = old ? old : blockOf(rdram, title);
            if (block != 0u || rd32(rdram, title + 0x1Cu) == kNone)
            {
                wr32(rdram, title + 0x18u, 0u);
                wr32(rdram, title + 0x1Cu, 0u);
            }
            if (block != 0u)
            {
                start(rdram, ctx, runtime, old ? kOldClean : kClean, block, rd32(rdram, block + kBChoice));
                return;
            }
        }
        sub_002B2A10_0x2b2a10(rdram, ctx, runtime);
    }

    // Our own kind of mode `mode` runs (bit 0x4000): the address of g_Game, else 0.
    uint32_t ours(const uint8_t *rdram, uint16_t mode)
    {
        const uint32_t game = rd32(rdram, kGamePtr);
        const uint16_t word = game != 0u ? rd16(rdram, game + kMode) : uint16_t{0};
        return (word & kModeMask) == mode && (word & kOurs) != 0u ? game : 0u;
    }
    void back(R5900Context *ctx) { ctx->pc = GPR_U32(ctx, 31); }

    void loadInitHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kLoadInit && ours(rdram, 2u) != 0u)
        {
            back(ctx); // no list: the frame function below loads the autosave
            return;
        }
        sub_002B12B0_0x2b12b0(rdram, ctx, runtime);
    }

    void loadTickHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t game = ctx->pc == kLoadTick ? ours(rdram, 2u) : 0u;
        if (game == 0u)
        {
            sub_002B1240_0x2b1240(rdram, ctx, runtime);
            return;
        }
        constexpr uint32_t kMaxWait = 600u; // frames for a busy card (an autosave that still runs, a scan)
        const uint16_t mode = rd16(rdram, game + kMode);
        bool failed = false;
        if ((mode & kStep2) == 0u)
        {
            if (autosave_card::startLoad())
            {
                g_loadWait = 0u;
                wr16(rdram, game + kMode, mode | kStep2);
            }
            else
                failed = ++g_loadWait > kMaxWait;
        }
        else
        {
            switch (autosave_card::loadState())
            {
            case autosave_card::Load::Done:
                start(rdram, ctx, runtime, kLoaded, 0u);
                return;
            case autosave_card::Load::Failed: failed = true; break;
            case autosave_card::Load::Running:
                // the card manager has not taken the load up after this long: it never will
                failed = ++g_loadWait > kMaxWait && autosave_card::cancelLoad();
                break;
            }
        }
        if (failed)
        {
            std::fprintf(stderr, "[title-menu] the autosave could not be loaded: the Load list opens\n");
            wr16(rdram, game + kMode, 2u | kStarted);
            ctx->pc = kLoadInit;
            sub_002B12B0_0x2b12b0(rdram, ctx, runtime);
            return;
        }
        back(ctx);
    }

    void configInitHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kConfigInit && ours(rdram, 3u) != 0u)
        {
            ng_plus::openShop(rdram, ctx, runtime);
            return;
        }
        sub_002B13D0_0x2b13d0(rdram, ctx, runtime);
    }

    void configTickHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t game = ctx->pc == kConfigTick ? ours(rdram, 3u) : 0u;
        if (game == 0u || (!ng_plus::menuOpen(rdram) && (rd16(rdram, game + kMode) & kStep2) != 0u))
        {
            sub_002B1380_0x2b1380(rdram, ctx, runtime); // Config; or the shop left with Cancel: back to the title
            return;
        }
        if (!ng_plus::menuOpen(rdram))
        {
            // What the game's script does after the shop (sub_00248DD0, command 0x2E), then the new game starts.
            if ((rd32(rdram, game + kBought) & 4u) != 0u)
                wr8(rdram, game + kItemCap, 0x14u);
            rdram[(game + kFlags + (kFlagShopDone >> 3)) & kRamMask] |= static_cast<uint8_t>(1u << (kFlagShopDone & 7u));
            rdram[(game + kFlags + (kFlagOurNgPlus >> 3)) & kRamMask] |= static_cast<uint8_t>(1u << (kFlagOurNgPlus & 7u));
            wr16(rdram, game + kModePrev, 1u | kStarted);
            wr16(rdram, game + kMode, 6u);
        }
        back(ctx);
    }

    // Very Hard / Unknown in the Config menu of a game from our New Game+ that has no clear yet (count 0): the retail
    // menu shows them when the save's clear count is not 0. In game the menu's target is g_Game.
    uint32_t ourMenu(const uint8_t *rdram, uint32_t menu)
    {
        const uint32_t game = rd32(rdram, kGamePtr);
        if (game == 0u || menu == 0u || rd32(rdram, menu + kCfgContext) == 1u || rd32(rdram, menu + kCfgTarget) != game)
            return 0u;
        return rd32(rdram, game + kClears) == 0u && gameFlag(rdram, kFlagOurNgPlus) ? game : 0u;
    }
    // Draw: entries 2 and 3 are drawn when the clear count is not 0, so it reads 1 for this call only; the input offers
    // four choices when target + 0xC is set (the menu's start sets it from the count once; set here on every draw, so a
    // start cut off at an EE checkpoint does not undo it). A draw cut off at a checkpoint returns here early and draws
    // the rest with count 0: entries 2 and 3 miss one frame, the count never stays 1.
    void menuDrawHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        struct CountOne
        {
            uint8_t *rdram;
            uint32_t game;
            ~CountOne()
            {
                if (game != 0u)
                    wr32(rdram, game + kClears, 0u);
            }
        };
        const CountOne guard{rdram, ctx->pc == kMenuDraw ? ourMenu(rdram, GPR_U32(ctx, 4) & kRamMask) : 0u};
        if (guard.game != 0u)
        {
            wr8(rdram, guard.game + kCfgFour, 1u);
            wr32(rdram, guard.game + kClears, 1u);
        }
        sub_0037D090_0x37d090(rdram, ctx, runtime);
    }

    // Cancel in the shop's list leaves it. Retail has no way back there: its state 2 ("confirm") closes without buying.
    void shopTickHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (const uint32_t game = ctx->pc == kShopTick ? ours(rdram, 3u) : 0u; game != 0u)
        {
            const uint32_t shop = GPR_U32(ctx, 4);
            const uint32_t trigger = rd32(rdram, kPadPtr) + rd32(rdram, kMenuPlayer) * 0x7Cu + 0x40u;
            const uint16_t mode = rd16(rdram, game + kMode);
            const uint32_t state = rd32(rdram, shop + 0xA0u);
            if ((mode & kStep2) == 0u && state == 0u && (rd32(rdram, shop + 0x38u) & 1u) != 0u &&
                rdF(rdram, shop + 0x548u) <= 0.0f && (rd32(rdram, trigger) & kCancel) != 0u)
            {
                wr16(rdram, game + kMode, mode | kStep2);
                wr32(rdram, shop + 0xA0u, 2u);
                wr32(rdram, trigger, rd32(rdram, trigger) | kAccept);
            }
            else if ((mode & kStep2) != 0u && state == 2u)
                wr32(rdram, trigger, rd32(rdram, trigger) | kAccept); // a transition was on: the press is still due
        }
        sub_003A90F0_0x3a90f0(rdram, ctx, runtime);
    }
}

void install(PS2Runtime &runtime, const std::filesystem::path &discImage)
{
    const char *setting = std::getenv("TOA_TITLE_MENU");
    const std::string_view text = setting ? setting : "";
    g_enabled = text != "0" && text != "off";
    g_want.store(g_enabled, std::memory_order_release);
    g_disc = discImage;
    // Bound also when off: a save state made with the menu on still leaves the title cleanly. Off builds nothing.
    struct Bind
    {
        uint32_t address;
        PS2Runtime::RecompiledFunction function;
    };
    constexpr Bind kBinds[] = {{kTick, &tickHandler}, {kCleanup, &cleanupHandler},
                               {kLoadInit, &loadInitHandler},
                               {kLoadTick, &loadTickHandler},
                               {kConfigInit, &configInitHandler},
                               {kConfigTick, &configTickHandler}, {kShopTick, &shopTickHandler},
                               {kMenuDraw, &menuDrawHandler}};
    bool ok = !runtime.hasFunction(kResume);
    for (const Bind &b : kBinds)
        ok = ok && runtime.hasFunction(b.address);
    if (!ok)
    {
        std::fprintf(stderr, "[title-menu] the game code is not the expected one: the retail title stays\n");
        return;
    }
    // The resume address last-but-first: no wrapper may run without it.
    if (!runtime.replaceFunction(kResume, &resumeHandler))
    {
        std::fprintf(stderr, "[title-menu] no resume address: the retail title stays\n");
        return;
    }
    for (const Bind &b : kBinds)
        ok = runtime.replaceFunction(b.address, b.function) && ok;
    std::fprintf(stderr, "[title-menu] %s%s\n", g_enabled ? "on" : "off (the retail title)", ok ? "" : " (NOT fully bound)");
}

void setLive(bool on)
{
    g_want.store(on, std::memory_order_release);
    std::fprintf(stderr, "[title-menu] live: %s (from the next title screen)\n", on ? "on" : "off");
}
}
