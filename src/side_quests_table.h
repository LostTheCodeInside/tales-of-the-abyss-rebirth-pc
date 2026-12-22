#pragma once
// The side-quest table of src/side_quests.cpp (USA SLUS-21386). Numbers only: story flag numbers (bit n of the story
// array at G+0x58), windows of the scenario progress counter P (script variable 0x88), map ids and references into the
// disc's own name tables. No text: names are read from the disc at run time.
//
// Windows are the event scripts' own P case ranges (the NPC / event placement), so a quest is never called lost while
// its giver is still there. warnFrom = P of the last story point inside the last window (or, where the guide's loss
// point comes earlier inside the window, the story point before it): from there the toast says "closes at the next
// story event". A row ships (ship = true) only when its done flag is set beside the
// reward in the same script function (or seen to change in a test run) and its window comes from that script tree.
// Rows kept with ship = false wait for a run.
#include <cstdint>

namespace toa::side_quests::table
{
    enum class NameKind : uint8_t
    {
        Item,  // TO7ROOT.CVM _I_.DAT record = the AddItem id
        Arte,  // TO7ROOT.CVM _SP_.DAT record = the LearnArte id
        Title, // the game's per-character title table in RAM (character 0 Luke .. 6 Asch, title id from 1)
    };

    struct Name
    {
        NameKind kind;
        uint16_t id;
        uint8_t character = 0; // Title only
    };

    constexpr uint32_t kNever = 0xFFFFFFFFu;

    struct Range
    {
        uint32_t from = 0u, to = 0u; // P, inclusive; to == 0: unused
    };

    struct Row
    {
        uint16_t quest;      // row number of the study (quests.md / mapping.md), for logs only
        bool missable;
        bool ship;
        Name name;
        uint16_t place;      // map id whose display name (up to its first comma) is the town
        uint16_t notes[3];   // maps that show the area-entry note while the quest is open (0: none)
        uint16_t unlock;     // story flag that must be set first (0: none)
        uint16_t done[4];    // any of these set: done (0: unused)
        Range range[2];      // open while P is inside one of them (and not done)
        uint32_t warnFrom;   // missable: last chance from this P inside the last range (kNever: none)
    };

    // clang-format off
    inline constexpr Row kRows[] = {
        // #3/#80 Collector's Book: apple seller (ANI_T00E f286), book + 1541 in f990; NPC window 1003070-1012999; lost at
        // Akzeriuth (W15), warn from Kaitzur Naval Port (W14 1011100)
        {80, true, true, {NameKind::Item, 565}, 59, {59, 60, 0}, 0, {1541, 0, 0, 0}, {{1003070u, 1012999u}, {}}, 1011100u},
        // #4 St. Binah medicine shop: SAI_I02 f281 1442 + Miracle Gel; first window to 1012999, second chance
        // 2013000-2020000 (f299); lost at St. Binah 2 (W23), warn from Grand Chokmah (W22 2019000)
        {4, true, true, {NameKind::Item, 6}, 472, {465, 466, 472}, 0, {1442, 0, 0, 0}, {{1005050u, 1012999u}, {2013000u, 2020000u}}, 2019000u},
        // #6 P1 Black Dream poster: SAI_T01 f339 1530 (P < 1012999). Its name is the Fanzine of P2, whose stall closes
        // after 1007060: listed only up to there; last chance from Chesedonia (W07 1007050)
        {81, true, true, {NameKind::Item, 619}, 466, {465, 466, 0}, 0, {1530, 0, 0, 0}, {{1005050u, 1007060u}, {}}, 1007050u},
        // #6 P2 Black Dream stall: DIS_T03E f2827 / f2788, Fanzine + 1725; window 1007050-1007060, needs 1530
        {82, true, true, {NameKind::Item, 619}, 215, {215, 0, 0}, 1530, {1725, 0, 0, 0}, {{1007050u, 1007060u}, {}}, 1007060u},
        // #7 Sonic Thrust: inn rest flags 1279-1282, night scene BNI_T00E f713 -> LearnArte + 1283..1286. Ships only on
        // its own run
        {7, true, false, {NameKind::Arte, 33}, 467, {467, 0, 0}, 0, {1283, 1284, 1285, 1286}, {{1005050u, 1012999u}, {}}, 1011100u},
        // #9 P1 Tear's Pendant: coachman DIS_T03E f421 1021 in window 1007050-1007999 (1584 only later, P >= 3025100 with 1021; run 12-19); last story point inside: Astor's
        // mansion (W13 1007070)
        {89, true, true, {NameKind::Item, 504}, 215, {215, 0, 0}, 0, {1021, 0, 0, 0}, {{1007050u, 1007999u}, {}}, 1007070u},
        // #10 P2 Ant Lion Man: DIS_T00E f2474, Orange Gel + 1464, needs 1559 (met), window 1011000-1011999; last story
        // point inside: Kaitzur Naval Port (W14 1011100)
        {87, true, true, {NameKind::Item, 3}, 212, {212, 217, 0}, 1559, {1464, 0, 0, 0}, {{1011000u, 1011999u}, {}}, 1011100u},
        // #10 P3 Ant Lion Man: DIS_T00E f2480, Thief's Cape + 1561, needs 1559, window 3024000-3025999; last story point
        // inside: Zao Ruins 2 (W27 3025050)
        {88, true, true, {NameKind::Item, 534}, 212, {212, 217, 0}, 1559, {1561, 0, 0, 0}, {{3024000u, 3025999u}, {}}, 3025050u},
        // #16 Jewel of Gardios P1/P2: Pere CAP_I06_00 f437 (needs 1414), 1604 in window 1008000-3030160 (1605 from 4034000 with 1604; run 12-19); jewel 232 in f438;
        // guide: lost at the peace conference (W34), warn from Reiner in Daath (W33 3030060)
        {16, true, true, {NameKind::Item, 232}, 98, {98, 0, 0}, 1414, {1604, 0, 0, 0}, {{1008000u, 3030160u}, {}}, 3030060u},
        // #20 P1 Natalia's artes: escort accepted 1250 (MEP_T00E f1048); CPO_T00E f476 LearnArte(Natalia, Gallant
        // Barrage) + 1251, window 2014030-2014999
        {20, true, true, {NameKind::Arte, 197}, 206, {206, 396, 0}, 1250, {1251, 0, 0, 0}, {{2014030u, 2014999u}, {}}, 2014030u},
        // #24 P1 Hyperresonance training: Daath inn CHU_T01E f2991 1227, window 2016999-2019999; chain ends with Tear's
        // title Big Sister (BAS_T00E f1763); the guide says leaving Daath (W19), the script keeps the inn to 2019999: last
        // story point inside: Grand Chokmah (W22 2019000)
        {92, true, true, {NameKind::Title, 8, 1}, 139, {138, 139, 0}, 0, {1227, 0, 0, 0}, {{2016999u, 2019999u}, {}}, 2019000u},
        // #36 Chasing Spinoza: WAT_T01 f1644 Dark Wings Badge + 1050, only at P 3027999
        {36, true, true, {NameKind::Item, 584}, 580, {580, 579, 0}, 0, {1050, 0, 0, 0}, {{3027999u, 3027999u}, {}}, 3027999u},
        // #43 Dark Wings Key: WAT_T02 f585 -> f553 Key of Darkness + 1439, window 3030170-3033999; last story point
        // inside: the Absorption Gate (W36 3033000)
        {43, true, true, {NameKind::Item, 603}, 581, {581, 0, 0}, 0, {1439, 0, 0, 0}, {{3030170u, 3033999u}, {}}, 3033000u},
        // #48 Mushroom Road: Susanne CAP_I06_06 f1309 1226 (Death Cap 623, KIN_D03E), setter windows 4034000-4038999;
        // lost at Eldrant (W46), warn from the strategy meeting (W45 4038310)
        {48, true, true, {NameKind::Item, 623}, 104, {104, 349, 0}, 0, {1226, 0, 0, 0}, {{4034000u, 4038999u}, {}}, 4038310u},
        // #21 Character Disc (never lost): YUR_I01_01 f490 -> f478 item 567 + 1753; from Yulia City (W18 2016000)
        {21, false, true, {NameKind::Item, 567}, 620, {620, 0, 0}, 0, {1753, 0, 0, 0}, {{2016000u, kNever}, {}}, kNever},
        // #33 King's Portrait (never lost): SPW_D00E / SPW_D01 f552 item 607 + 1452; SPW_D00E window from 3025090
        {33, false, true, {NameKind::Item, 607}, 571, {571, 572, 0}, 0, {1452, 0, 0, 0}, {{3025090u, kNever}, {}}, kNever},
    };
    // clang-format on

    constexpr uint32_t kStoryBytes = 0x200u; // the story array: 4096 flags

    enum class Status : uint8_t
    {
        NotYet, // before its window, between two windows, or its unlock flag still clear
        Open,
        LastChance,
        Done,
        Missed, // missable, past the last window, not done
    };

    inline bool flag(const uint8_t *story, uint32_t n) { return n != 0u && n < kStoryBytes * 8u && ((story[n >> 3] >> (n & 7u)) & 1u) != 0u; }

    // One row against the story flags (kStoryBytes) and P. Pure: the unit test runs it on dumped test states.
    inline Status evaluate(const Row &row, const uint8_t *story, uint32_t p)
    {
        for (const uint16_t d : row.done)
            if (flag(story, d))
                return Status::Done;
        if (p == 0u)
            return Status::NotYet; // title screen, boot, the New Game+ re-init
        int last = -1;
        for (int i = 0; i < 2; ++i)
            if (row.range[i].to != 0u)
                last = i;
        for (int i = 0; i <= last; ++i)
        {
            const Range &r = row.range[i];
            if (p < r.from || p > r.to)
                continue;
            if (row.unlock != 0u && !flag(story, row.unlock))
                return Status::NotYet;
            return row.missable && i == last && p >= row.warnFrom ? Status::LastChance : Status::Open;
        }
        if (row.missable && last >= 0 && p > row.range[last].to)
            return Status::Missed;
        return Status::NotYet;
    }
}
