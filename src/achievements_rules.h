#pragma once
// What the game's memory says about each achievement (achievements-1224). Pure: the reader (achievements.cpp) fills Facts
// from the running game, the unit test fills them by hand. Offsets into the records are those of the game's own record
// class (sub_00291470 .. sub_00291B98), the same in both releases.
#include "achievements_table.h"
#include "side_quests_table.h"

#include <algorithm>
#include <array>
#include <bit>
#include <bitset>
#include <cstdint>
#include <cstring>

namespace toa::achievements
{
    constexpr uint32_t kRecordBytes = 0x5CCu, kMonsters = 320u, kItems = 0x277u, kSkitRows = 538u, kMembers = 7u;

    struct Member
    {
        uint32_t level = 0u, titles = 0u, artes = 0u;
        bool operator==(const Member &) const = default;
    };

    struct Facts
    {
        side_quests::table::Facts quest;             // story flags, titles, progress counter
        std::array<uint8_t, kRecordBytes> records{}; // G+0x2144
        std::array<uint8_t, kItems> items{};         // bit 0: ever found
        std::array<uint8_t, kSkitRows / 8u + 1u> skits{};
        std::array<Member, kMembers> members{};
        uint32_t hardWins = 0u; // script variable 0x172
        bool operator==(const Facts &) const = default;
    };

    // What does not change while the game runs, out of its tables.
    struct World
    {
        std::bitset<kItems> countedItems; // the collector asks for them; none set: the table was not there
        std::bitset<kSkitRows> skits;     // real rows of the skit table
    };

    inline uint32_t record(const Facts &f, uint32_t at)
    {
        uint32_t v = 0u;
        if (at + 4u <= kRecordBytes)
            std::memcpy(&v, f.records.data() + at, 4u);
        return v;
    }
    inline uint32_t kills(const Facts &f, uint32_t monster) { return monster < kMonsters ? record(f, 0xA4u + 4u * monster) : 0u; }

    // Numbers the game itself cannot hold: this is not a game (or one that is just being set up), so nothing is earned.
    inline bool sane(const Facts &f)
    {
        for (const Member &m : f.members)
            if (m.level == 0u || m.level > 200u)
                return false;
        for (uint32_t m = 0u; m < kMonsters; ++m)
            if (kills(f, m) > 999999u)
                return false;
        return record(f, 0x0u) <= 99999999u && record(f, 0x10u) <= 9999u && record(f, 0x14u) <= 99999u && record(f, 0x24u) <= 99999u &&
               record(f, 0x28u) <= 99999u && f.quest.p >= 1001000u && f.quest.p <= 4999999u;
    }

    using Values = std::array<uint32_t, kCount>;

    // How far each one is, against its row's target. The rows that only a fight can tell (Won below) and the last one stay 0.
    inline Values values(const Facts &f, const World &world)
    {
        namespace tb = side_quests::table;
        Values v{};
        const uint32_t p = f.quest.p;
        const auto after = [&](Id id, uint32_t from) { v[id] = p >= from ? 1u : 0u; };
        after(kValley, 1002070u);
        after(kGround, 2013000u);
        after(kOneworld, 4034000u);
        after(kTower, 4037260u);
        const uint32_t clears = record(f, 0x10u);
        v[kFinish] = clears != 0u || kills(f, 283u) != 0u;
        v[kAgain] = clears;
        // Story bosses: the kill, or the story has gone on after the fight.
        v[kQueen] = p >= 1003140u || kills(f, 284u) != 0u;
        v[kAsch] = p >= 4039130u || kills(f, 268u) != 0u;
        v[kGenerals] = p >= 4039180u || kills(f, 271u) != 0u;
        const auto each = [&](std::initializer_list<uint32_t> monsters) {
            return static_cast<uint32_t>(std::count_if(monsters.begin(), monsters.end(), [&](uint32_t m) { return kills(f, m) != 0u; }));
        };
        v[kSword] = each({305u, 306u, 307u});
        v[kGuests] = each({301u, 302u, 303u, 308u});
        v[kCopies] = each({311u, 312u, 313u, 314u});
        v[kLab] = each({300u});

        v[kFights50] = v[kFights500] = record(f, 0x14u);
        v[kHits30] = v[kHits100] = record(f, 0x28u);
        v[kCombo10k] = record(f, 0x24u);
        v[kHard100] = f.hardWins;

        uint32_t level = 0u, fewest = ~0u, artes = 0u, titles = 0u;
        for (uint32_t c = 0u; c < kMembers; ++c)
        {
            const Member &m = f.members[c];
            level = std::max(level, m.level);
            if (c == 6u)
                continue; // Asch is a guest: levels only
            fewest = std::min(fewest, record(f, 0x64u + 4u * c));
            artes += static_cast<uint32_t>(std::popcount(m.artes));
            titles += static_cast<uint32_t>(std::popcount(m.titles & ~3u)); // bit 1: the one everybody starts with
        }
        v[kLv25] = v[kLv50] = v[kLv100] = level;
        v[kAll50] = fewest;
        v[kArtes100] = artes;
        v[kTitles30] = titles;

        const tb::Result quests = tb::evaluate(f.quest);
        const auto whole = [&](size_t q) { return quests.quest[q].done == tb::kQuests[q].parts; };
        const auto quest = [&](uint16_t number) {
            for (size_t q = 0u; q < tb::kQuestCount; ++q)
                if (tb::kQuests[q].number == number && whole(q))
                    return 1u;
            return 0u;
        };
        uint32_t done = 0u;
        for (size_t q = 0u; q < tb::kQuestCount; ++q)
            done += whole(q) ? 1u : 0u;
        v[kSide1] = v[kSide20] = v[kSide50] = done;
        v[kChef] = quest(1u);
        v[kArena] = quest(41u);
        v[kArcade] = quest(64u);
        v[kBook] = quest(46u);

        const auto found = [&](uint32_t item) { return item < kItems && (f.items[item] & 1u) != 0u; };
        for (const uint32_t item : {228u, 229u, 263u, 264u, 296u, 324u})
            v[kBlades] += found(item) ? 1u : 0u;
        for (uint32_t i = 1u; i < kItems; ++i)
            v[kItems300] += world.countedItems[i] && found(i) ? 1u : 0u;
        v[kItemsall] = v[kItems300];
        v[kGald100k] = v[kGald1m] = record(f, 0u);
        for (uint32_t m = 0u; m < kMonsters; ++m)
            v[kKinds100] += kills(f, m) != 0u ? 1u : 0u;
        for (uint32_t s = 0u; s < kSkitRows; ++s)
            v[kSkits50] += world.skits[s] && (f.skits[s >> 3] >> (s & 7u) & 1u) != 0u ? 1u : 0u;
        v[kSkits250] = v[kSkits50];
        return v;
    }

    // One fight that was won.
    struct Won
    {
        std::bitset<kMonsters> monsters; // everyone who stood on the other side
        uint8_t difficulty = 0u;         // the lowest of the fight: 0 Normal, 1 Hard, 2 Very Hard, 3 Unknown (also Chaos)
        uint32_t clock = 0u;             // the game's own fight clock, 60 a second
    };

    inline std::bitset<kCount> wins(const Won &w)
    {
        std::bitset<kCount> out;
        const auto under = [&](uint32_t minutes) { return w.clock != 0u && w.clock < minutes * 60u * 60u; };
        if (w.monsters[283u]) // the very last form
        {
            out[kFinish] = true;
            out[kHard] = w.difficulty >= 1u;
            out[kVeryhard] = w.difficulty >= 2u;
            out[kUnknown] = w.difficulty >= 3u;
            out[kTFinal] = under(TOA_ACH_FINAL_MIN);
        }
        if (w.monsters[304u])
        {
            out[kNebilim] = w.difficulty >= 2u;
            out[kTNebilim] = under(TOA_ACH_NEBILIM_MIN);
        }
        out[kTDist] = w.monsters[297u] && under(TOA_ACH_DIST_MIN);
        out[kTVan] = w.monsters[281u] && under(TOA_ACH_VAN_MIN);
        out[kTSword] = w.monsters[307u] && under(TOA_ACH_SWORD_MIN);
        return out;
    }

    // Which save this is: a hash of its records, which hold the play time of the save to the frame. They go into the save
    // and come out of it word for word.
    inline uint64_t recordsKey(const uint8_t *records)
    {
        uint64_t h = 0xCBF29CE484222325ull;
        for (uint32_t i = 0u; i < kRecordBytes; ++i)
            h = (h ^ records[i]) * 0x100000001B3ull; // FNV-1a
        return h;
    }
}
