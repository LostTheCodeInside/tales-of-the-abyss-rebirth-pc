#include "mult_cheats.h"
#include "cheats_list.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>

void sub_002301B0_0x2301b0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void sub_00289C40_0x289c40(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void sub_002BB140_0x2bb140(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);

// How a battle win pays out (battle overlay, sub_00694390). The result struct in $s4 is filled from the defeated enemies,
// then the Grade Shop's items change it in place (1/2, 2x and 10x EXP, 2x Gald), then three things read it:
//   0x6951A0  sub_002301B0(game, +0x50)   adds the Grade
//   0x6951AC  sub_00230980(game, +0x44)   adds the gald (no upper limit: an s32 overflow ends at 0)
//   0x695EC0  per member: (+0x48) + (+0x54), the member's own EXP bonuses, added to the record and shown on the result
// The Grade add is the one call between "all the game's own multipliers are in" and "somebody reads the numbers", so its
// replacement scales +0x44 / +0x48 / +0x54 there. The result screen, the bonuses and the level-ups then follow by
// themselves; the Grade is not touched.
//
// Arte usage: sub_00289C40(record, arte, n) adds n to the arte's use count and stops at 999; the battle (0x65A76C) calls
// it once per use with n = 1. Every reader compares with "<", so a count that jumps over a limit still unlocks.
//
// Both act only on that one call: $ra is the call's return address and the call's own word is in RAM (the overlays share
// one address range). Every other caller (Grade Shop, scripts, a loaded state's resume points) runs unchanged.
//
// No encounters: sub_002BB140(symbol) is the contact test of an enemy walking in a town or dungeon (called once per field
// from 0x2BC9A4, result unused). On contact it starts the map script event in symbol +0x86C. The ordinary ones all name
// event 2499, the same battle script in every map; an enemy of the story has 2498 or 2497, an event of its own map (disc
// scan 2026-12-15, 635 scripts; on the Japanese disc in the same maps). Only 2499 is left out, the way the game skips
// the test during the grace time after a battle. Battles that scripts start themselves never come through here.
namespace toa::cheats
{
namespace
{
    constexpr uint32_t kGradeAdd = TOA_A(0x2301B0u), kGradeAddCall = TOA_A(0x6951A0u);
    constexpr uint32_t kGradeAddWord = 0x0C000000u | (kGradeAdd >> 2);
    constexpr uint32_t kArteAdd = TOA_A(0x289C40u), kArteAddCall = TOA_A(0x65A76Cu);
    constexpr uint32_t kArteAddWord = 0x0C000000u | (kArteAdd >> 2);

    // The battle result struct ($s4) and the game data ($a0 of the Grade add).
    constexpr uint32_t kWinGald = 0x44u, kWinExp = 0x48u, kWinBonusExp = 0x54u, kWinSize = 0x58u;
    constexpr uint32_t kGameGald = 0x3B0u;
    constexpr uint32_t kRecords = 0x690u, kRecordSize = 0x350u, kRecordCount = 7u, kRecordExp = 0x18u;

    // The multiplied part stops here; the game's own number is never lowered. EXP: far from 2^31 after the members'
    // bonuses. Gald: what the Max Gald cheat sets.
    constexpr int64_t kMaxWinExp = 9999999, kMaxGald = 9999999;
    // A record's EXP has no limit in the game and is a signed word. Level 105 needs about 3,000,000.
    constexpr int32_t kMaxRecordExp = 1000000000;
    constexpr uint32_t kMaxWinLines = 64u;

    constexpr uint32_t kSymbolContact = TOA_A(0x2BB140u), kSymbolSize = 0x898u, kSymbolEvent = 0x86Cu;
    constexpr int32_t kOrdinaryEvent = 2499;

    int g_exp = 1, g_gald = 1, g_arte = 1;
    uint32_t g_winLines = 0u;

    bool inRam(uint32_t address, uint32_t size)
    {
        return address != 0u && (address & 3u) == 0u && address < PS2_RAM_SIZE && size <= PS2_RAM_SIZE - address;
    }

    int32_t rd(const uint8_t *rdram, uint32_t address)
    {
        int32_t value = 0;
        std::memcpy(&value, rdram + address, sizeof(value));
        return value;
    }

    void wr(uint8_t *rdram, uint32_t address, int64_t value)
    {
        const int32_t word = static_cast<int32_t>(value);
        std::memcpy(rdram + address, &word, sizeof(word));
    }

    // The call at `call` (its word still there) is the one running now.
    bool calledFrom(const uint8_t *rdram, R5900Context *ctx, uint32_t call, uint32_t word)
    {
        return GPR_U32(ctx, 31) == call + 8u && static_cast<uint32_t>(rd(rdram, call)) == word;
    }

    // gain * factor, at most `limit`, never below the game's own gain (a loss or 0 stays as it is).
    int64_t scaled(int32_t gain, int factor, int64_t limit)
    {
        return gain <= 0 ? gain : std::max<int64_t>(gain, std::min<int64_t>(int64_t{gain} * factor, limit));
    }

    void scaleWin(uint8_t *rdram, R5900Context *ctx)
    {
        const uint32_t game = GPR_U32(ctx, 4) & 0x1FFFFFFFu;
        const uint32_t win = GPR_U32(ctx, 20) & 0x1FFFFFFFu;
        if (!inRam(win, kWinSize) || !inRam(game, kRecords + kRecordCount * kRecordSize))
            return;
        const int32_t exp = rd(rdram, win + kWinExp), bonus = rd(rdram, win + kWinBonusExp), gald = rd(rdram, win + kWinGald);
        const int64_t newExp = scaled(exp, g_exp, kMaxWinExp), newBonus = scaled(bonus, g_exp, kMaxWinExp);
        const int64_t newGald = scaled(gald, g_gald, kMaxGald - rd(rdram, game + kGameGald));
        if (g_exp > 1)
        {
            wr(rdram, win + kWinExp, newExp);
            wr(rdram, win + kWinBonusExp, newBonus);
            for (uint32_t i = 0u; i < kRecordCount; ++i)
            {
                const uint32_t record = game + kRecords + i * kRecordSize + kRecordExp;
                if (rd(rdram, record) > kMaxRecordExp)
                    wr(rdram, record, kMaxRecordExp);
            }
        }
        if (g_gald > 1)
            wr(rdram, win + kWinGald, newGald);
        if (g_winLines < kMaxWinLines)
        {
            ++g_winLines;
            std::fprintf(stderr, "[cheats] battle won: exp %d+%d -> %lld+%lld, gald %d -> %lld\n", exp, bonus,
                         static_cast<long long>(newExp), static_cast<long long>(newBonus), gald, static_cast<long long>(newGald));
        }
    }

    void gradeAdd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kGradeAdd && calledFrom(rdram, ctx, kGradeAddCall, kGradeAddWord))
            scaleWin(rdram, ctx);
        sub_002301B0_0x2301b0(rdram, ctx, runtime);
    }

    void arteAdd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kArteAdd && calledFrom(rdram, ctx, kArteAddCall, kArteAddWord))
            SET_GPR_S32(ctx, 6, static_cast<int32_t>(GPR_U32(ctx, 6) * static_cast<uint32_t>(g_arte)));
        sub_00289C40_0x289c40(rdram, ctx, runtime);
    }

    void symbolContact(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t symbol = GPR_U32(ctx, 4) & 0x1FFFFFFFu;
        if (ctx->pc == kSymbolContact && inRam(symbol, kSymbolSize) && rd(rdram, symbol + kSymbolEvent) == kOrdinaryEvent)
        {
            SET_GPR_U32(ctx, 2, 0u); // "no contact"
            ctx->pc = GPR_U32(ctx, 31);
            return;
        }
        sub_002BB140_0x2bb140(rdram, ctx, runtime);
    }

    int factor(const std::map<std::string, std::string> &section, const char *key)
    {
        const auto it = section.find(key);
        if (it == section.end() || it->second.empty())
            return 1;
        if (validMultiplier(it->second))
            return std::stoi(it->second);
        std::fprintf(stderr, "[cheats] toa.ini [Cheats] %s is not 1, 2, 4, 8 or 16: 1 used\n", key);
        return 1;
    }
}

bool installMultipliers(PS2Runtime &runtime, const std::map<std::string, std::string> &section)
{
    g_exp = factor(section, TOA_S("ExpMultiplier"));
    g_gald = factor(section, TOA_S("GaldMultiplier"));
    g_arte = factor(section, TOA_S("ArteUsageMultiplier"));
    if (g_exp == 1 && g_gald == 1 && g_arte == 1)
        return false;
    const bool win = (g_exp == 1 && g_gald == 1) || runtime.replaceFunction(kGradeAdd, &gradeAdd);
    const bool arte = g_arte == 1 || runtime.replaceFunction(kArteAdd, &arteAdd);
    std::fprintf(stderr, "[cheats] multipliers: exp x%d, gald x%d, arte usage x%d%s\n", g_exp, g_gald, g_arte,
                 win && arte ? "" : " (could not bind every one: the game's own numbers stay there)");
    return true;
}

bool installNoEncounters(PS2Runtime &runtime, const std::map<std::string, std::string> &section)
{
    const char *key = TOA_S("NoEncounters");
    const auto it = section.find(key);
    if (it == section.end() || it->second.empty() || it->second == "0")
        return false;
    if (it->second != "1")
    {
        std::fprintf(stderr, "[cheats] toa.ini [Cheats] %s is not 0 or 1: 0 used\n", key);
        return false;
    }
    const bool bound = runtime.replaceFunction(kSymbolContact, &symbolContact);
    std::fprintf(stderr, "[cheats] no encounters in towns and dungeons%s\n", bound ? "" : " (could not bind it: off)");
    return bound;
}
}
