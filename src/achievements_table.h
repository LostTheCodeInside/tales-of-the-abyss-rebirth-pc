#pragma once
// The achievements (achievements-1224): one table for the game (src/achievements.cpp) and the launcher's page. Names and
// texts are the port's own; nothing here comes from the disc. An id is what achievements.json holds: never change or reuse
// one. The order is the page's order.
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <string_view>

namespace toa::achievements
{
    // How many titles "What's in a Name" asks for: the only place that holds it.
#define TOA_ACH_TITLES 50

    // The limits of the fights against the clock, in minutes: the only place that holds them. The rules and the texts of the
    // page take them from here (the names "Scrap in Two Minutes" and "Two Minutes, One Blade" say theirs themselves).
#define TOA_ACH_DIST_MIN 2
#define TOA_ACH_VAN_MIN 3
#define TOA_ACH_SWORD_MIN 2
#define TOA_ACH_NEBILIM_MIN 5
#define TOA_ACH_FINAL_MIN 3
#define TOA_ACH_TEXT_(n) #n
#define TOA_ACH_TEXT(n) TOA_ACH_TEXT_(n)

    enum class Hidden : uint8_t
    {
        Never,
        UntilEarned, // counted only, until it is earned
        UntilMet,    // counted only, until the player has begun the fight with `boss` once
    };

    struct Group
    {
        const char *id, *name, *text;
    };

    struct Row
    {
        const char *id, *name, *text;
        uint8_t group;
        Hidden hidden;
        bool old;        // an earlier save can have earned it; false: only from now on
        bool plain;      // a step of the story or a quest: counts also in a save made with cheats on (played on without them)
        uint32_t target; // the number to reach; 1: done or not
        uint16_t boss;   // UntilMet: the game's monster number
    };

    // clang-format off
    inline constexpr Group kGroups[] = {
        {"story", "Story", "The road from the first valley to the last page."},
        {"bosses", "Bosses", "The big ones, on the road and off it."},
        {"battle", "Battle", "What your party can do in a fight."},
        {"party", "Party", "How far everyone has come."},
        {"world", "World", "People to help and places off the road."},
        {"collection", "Collection", "Things found, met and heard."},
        {"all", "All", ""},
    };

    inline constexpr Row kRows[] = {
        // Story
        {"valley", "Out of the Valley", "Find the way out of the first valley.", 0, Hidden::Never, true, true, 1u, 0u},
        {"ground", "The Ground Gives Way", "Reach the end of the first part.", 0, Hidden::UntilEarned, true, true, 1u, 0u},
        {"oneworld", "One World", "Bring the two maps together.", 0, Hidden::UntilEarned, true, true, 1u, 0u},
        {"tower", "Light over the Tower", "Climb the tower and come back down.", 0, Hidden::UntilEarned, true, true, 1u, 0u},
        {"finish", "The Last Page", "Win the last battle of the story.", 0, Hidden::Never, true, false, 1u, 0u},
        {"hard", "Uphill All the Way", "Win the last battle on Hard or above.", 0, Hidden::Never, false, false, 1u, 0u},
        {"veryhard", "No Easy Road", "Win the last battle on Very Hard or above.", 0, Hidden::Never, false, false, 1u, 0u},
        {"unknown", "Off the Map", "Win the last battle on Unknown.", 0, Hidden::Never, false, false, 1u, 0u},
        {"again", "From the Top", "Finish the story twice.", 0, Hidden::Never, true, false, 2u, 0u},
        // Bosses
        {"queen", "Queen of the Woods", "Defeat the Liger Queen.", 1, Hidden::UntilEarned, true, false, 1u, 0u},
        {"asch", "Face to Face", "Win the duel with Asch.", 1, Hidden::UntilEarned, true, false, 1u, 0u},
        {"generals", "The Last of the Six", "Defeat the last of the God-Generals.", 1, Hidden::UntilEarned, true, false, 1u, 0u},
        {"sword", "Third Time's the Charm", "Win every duel against the wandering swordsman.", 1, Hidden::UntilMet, true, false, 3u, 305u},
        {"nebilim", "A Lesson Long Overdue", "Defeat Nebilim on Very Hard or above.", 1, Hidden::UntilMet, false, false, 1u, 304u},
        {"guests", "Friends from Elsewhere", "Defeat the four guests of the arena.", 1, Hidden::UntilMet, true, false, 4u, 301u},
        {"copies", "Old Faces", "Defeat the four copies in the hidden dungeon.", 1, Hidden::UntilMet, true, false, 4u, 311u},
        {"lab", "Below Everything", "Defeat what waits at the bottom of the hidden dungeon.", 1, Hidden::UntilMet, true, false, 1u, 300u},
        {"t_dist", "Scrap in Two Minutes", "Defeat Kaiser Dist RX in under " TOA_ACH_TEXT(TOA_ACH_DIST_MIN) " minutes.", 1, Hidden::UntilMet, false, false, 1u, 297u},
        {"t_van", "The Pupil Is Quicker", "Defeat Van at the Absorption Gate in under " TOA_ACH_TEXT(TOA_ACH_VAN_MIN) " minutes.", 1, Hidden::UntilMet, false, false, 1u, 281u},
        {"t_sword", "Two Minutes, One Blade", "Win the last duel against the wandering swordsman in under " TOA_ACH_TEXT(TOA_ACH_SWORD_MIN) " minutes.", 1, Hidden::UntilMet, false, false, 1u, 307u},
        {"t_nebilim", "Class Dismissed", "Defeat Nebilim in under " TOA_ACH_TEXT(TOA_ACH_NEBILIM_MIN) " minutes.", 1, Hidden::UntilMet, false, false, 1u, 304u},
        {"t_final", "Presto", "Win the last battle of the story in under " TOA_ACH_TEXT(TOA_ACH_FINAL_MIN) " minutes.", 1, Hidden::Never, false, false, 1u, 0u},
        // Battle
        {"fights50", "Warmed Up", "Fight 50 battles.", 2, Hidden::Never, true, false, 50u, 0u},
        {"fights500", "Road-Worn", "Fight 500 battles.", 2, Hidden::Never, true, false, 500u, 0u},
        {"hits30", "Thirty in a Row", "Land 30 hits in one combo.", 2, Hidden::Never, true, false, 30u, 0u},
        {"hits100", "A Hundred and Counting", "Land 100 hits in one combo.", 2, Hidden::Never, true, false, 100u, 0u},
        {"combo10k", "One Big Answer", "Deal 10,000 damage in one combo.", 2, Hidden::Never, true, false, 10000u, 0u},
        {"hard100", "The Hard Way", "Win 100 battles on Hard or above.", 2, Hidden::Never, true, false, 100u, 0u},
        {"mystic1", "All or Nothing", "Use a Mystic Arte.", 2, Hidden::Never, false, false, 1u, 0u},
        {"mystic6", "Six Signatures", "Use a Mystic Arte with each of the six.", 2, Hidden::Never, false, false, 6u, 0u},
        // Party
        {"lv25", "Coming Along", "Bring one member to level 25.", 3, Hidden::Never, true, false, 25u, 0u},
        {"lv50", "Seasoned", "Bring one member to level 50.", 3, Hidden::Never, true, false, 50u, 0u},
        {"lv100", "Beyond the Hundred", "Bring one member to level 100.", 3, Hidden::Never, true, false, 100u, 0u},
        {"all50", "Everyone Gets a Turn", "Take each of the six into 50 battles.", 3, Hidden::Never, true, false, 50u, 0u},
        {"artes100", "Walking Library", "Learn 100 artes across the party.", 3, Hidden::Never, true, false, 100u, 0u},
        {"titles50", "What's in a Name", "Collect " TOA_ACH_TEXT(TOA_ACH_TITLES) " titles.", 3, Hidden::Never, true, false, TOA_ACH_TITLES, 0u},
        // World
        {"side1", "Happy to Help", "Finish a side quest.", 4, Hidden::Never, true, true, 1u, 0u},
        {"side20", "Always Time for a Detour", "Finish 20 side quests.", 4, Hidden::Never, true, true, 20u, 0u},
        {"side50", "Nobody Left Waiting", "Finish 50 side quests.", 4, Hidden::Never, true, true, 50u, 0u},
        {"chef", "Head Chef", "Finish the cook's quest in the snow town.", 4, Hidden::Never, true, true, 1u, 0u},
        {"arena", "Crowd Pleaser", "Win at the arena.", 4, Hidden::Never, true, true, 1u, 0u},
        {"arcade", "High Score", "Earn the prize of the arcade game.", 4, Hidden::Never, true, true, 1u, 0u},
        {"blades", "Old Iron, New Edge", "Gather all six old weapons.", 4, Hidden::Never, true, true, 6u, 0u},
        // Collection
        {"gald100k", "Heavy Purse", "Hold 100,000 Gald at once.", 5, Hidden::Never, true, false, 100000u, 0u},
        {"gald1m", "Rich Enough to Stop", "Hold 1,000,000 Gald at once.", 5, Hidden::Never, true, false, 1000000u, 0u},
        {"items300", "Packrat", "Find 300 different items.", 5, Hidden::Never, true, false, 300u, 0u},
        {"itemsall", "One of Everything", "Find every item the collector asks for.", 5, Hidden::Never, true, false, 614u, 0u},
        {"kinds100", "Know Your Enemy", "Defeat 100 different monsters.", 5, Hidden::Never, true, false, 100u, 0u},
        {"book", "The Whole Menagerie", "Hand in the finished monster book.", 5, Hidden::Never, true, false, 1u, 0u},
        {"skits50", "Small Talk", "Watch 50 skits.", 5, Hidden::Never, true, false, 50u, 0u},
        {"skits250", "Never a Quiet Moment", "Watch 250 skits.", 5, Hidden::Never, true, false, 250u, 0u},
        // All
        {"all", "The Whole Score", "Earn all the others.", 6, Hidden::Never, false, false, 51u, 0u},
    };
    // clang-format on

    enum Id : uint8_t // the rows by name, in their order
    {
        kValley, kGround, kOneworld, kTower, kFinish, kHard, kVeryhard, kUnknown, kAgain, kQueen, kAsch, kGenerals, kSword, kNebilim, kGuests, kCopies, kLab, kTDist, kTVan, kTSword, kTNebilim, kTFinal, kFights50, kFights500, kHits30, kHits100, kCombo10k, kHard100, kMystic1, kMystic6, kLv25, kLv50, kLv100, kAll50, kArtes100, kTitles30, kSide1, kSide20, kSide50, kChef, kArena, kArcade, kBlades, kGald100k, kGald1m, kItems300, kItemsall, kKinds100, kBook, kSkits50, kSkits250, kAll,
        kCount
    };
    static_assert(std::size(kRows) == kCount);

    constexpr size_t find(std::string_view id)
    {
        for (size_t i = 0u; i < kCount; ++i)
            if (id == kRows[i].id)
                return i;
        return kCount;
    }
    static_assert(
        []
        {
            for (size_t i = 0u; i < kCount; ++i)
                if (find(kRows[i].id) != i || kRows[i].target == 0u || kRows[i].group >= std::size(kGroups) ||
                    (kRows[i].hidden == Hidden::UntilMet) != (kRows[i].boss != 0u))
                    return false;
            return kRows[kAll].target == kCount - 1u;
        }(),
        "achievements: a double id, a row without a target or a group, or the last row's number");
}
