#pragma once
// The side-quest table of src/side_quests.cpp (USA SLUS-21386; #if: the parts where the Japanese disc's scripts differ).
// Numbers only: story flag numbers (bit n of the story array at G+0x58), windows of the scenario progress counter P
// (script variable 0x88), map ids and references into the disc's own name tables, which are read at run time. The quests
// the disc has no name for carry a plain English one.
//
// A quest is a list of parts, in the order the game gives them. A part's flags are the ones the event script sets beside
// its reward or at the end of its scene; its window is the script's own P range (the NPC / event placement), so a part is
// never called lost while its giver is still there. warnFrom = P of the last story point inside the window (or, where the
// player cannot get back later inside it, the story point before): from there the toast says "closes at the next story
// event". Scenes that follow each other without the player are one part.
#include <array>
#include <cstddef>
#include <cstdint>

namespace toa::side_quests::table
{
    enum class NameKind : uint8_t
    {
        Item,  // TO7ROOT.CVM _I_.DAT record = the AddItem id
        Arte,  // TO7ROOT.CVM _SP_.DAT record = the LearnArte id
        Title, // the game's per-character title table in RAM (character 0 Luke .. 6 Asch, title id from 1)
        Text,  // no name on the disc: `text`
    };

    struct Name
    {
        NameKind kind;
        uint16_t id = 0u;
        uint8_t character = 0u; // Title only
        const char *text = nullptr;
    };

    constexpr uint32_t kNever = 0xFFFFFFFFu;

    // A part done by owning a title instead of a story flag. New Game+ can carry titles over, so it counts only once the
    // part is open.
    constexpr uint16_t titleFlag(uint32_t character, uint32_t title) { return uint16_t(0x8000u | character << 8 | title); }

    struct Quest
    {
        uint16_t number;      // for logs only
        uint8_t parts;        // this many of kParts, in the quests' order
        Name name;
        bool cleared = false; // the game places it only on a save from a cleared game
    };

    struct Part
    {
        uint16_t place;     // map id whose display name (up to its first comma) is the town
        uint16_t done[6];   // any of these set: done (0: unused)
        uint16_t needs[6];  // all of these must be set first (0: none)
        uint32_t from, to;  // open while P is in here, inclusive (kNever: stays open)
        uint32_t warnFrom;  // last chance from this P (kNever: none)
    };

    // clang-format off
    inline constexpr Quest kQuests[] = {
        {1, 7, {NameKind::Title, 14, 3}}, // Grand Master Chef
        {2, 3, {NameKind::Text, 0, 0, "Spaghetti recipe"}},
        {3, 4, {NameKind::Item, 565}}, // Collector's Book
        {4, 1, {NameKind::Item, 6}}, // Miracle Gel
        {5, 1, {NameKind::Text, 0, 0, "The Soil Tree"}},
        {6, 3, {NameKind::Item, 619}}, // Fanzine
        {7, 1, {NameKind::Arte, 33}}, // Sonic Thrust
        {8, 3, {NameKind::Text, 0, 0, "The Sword Dancer"}},
        {9, 3, {NameKind::Item, 504}}, // Tear's Pendant
        {10, 6, {NameKind::Text, 0, 0, "Ant Lion Man"}},
        {11, 1, {NameKind::Text, 0, 0, "A merchant's gift"}},
        {12, 2, {NameKind::Text, 0, 0, "Pere's visitor"}},
        {13, 9, {NameKind::Text, 0, 0, "Sword lessons for Guy"}},
        {14, 12, {NameKind::Item, 627}}, // Arcana Albertis
        {15, 4, {NameKind::Text, 0, 0, "The contamination effect"}},
        {16, 3, {NameKind::Item, 232}}, // Jewel of Gardios
        {17, 2, {NameKind::Title, 5, 4}}, // Sigmund Tactician
        {18, 3, {NameKind::Title, 5, 5}}, // Curious Princess
        {19, 3, {NameKind::Text, 0, 0, "Errands in Yulia City"}},
        {20, 3, {NameKind::Arte, 197}}, // Gallant Barrage
        {21, 1, {NameKind::Item, 567}}, // Character Disc
        {22, 3, {NameKind::Text, 0, 0, "Tear's hymns"}},
        {23, 7, {NameKind::Title, 9, 1}}, // Servant of Melodies
        {24, 4, {NameKind::Title, 8, 1}}, // Big Sister
        {25, 4, {NameKind::Title, 6, 3}}, // Push & Pull Girl
        {26, 1, {NameKind::Title, 5, 3}}, // Grown-up Child
        {27, 4, {NameKind::Title, 7, 5}}, // Labyrinth Princess
        {28, 1, {NameKind::Title, 7, 1}}, // Easygoing Waitress
        {29, 1, {NameKind::Text, 0, 0, "Jade's old home"}},
        {31, 6, {NameKind::Arte, 100}}, // Meteor Storm
        {32, 3, {NameKind::Text, 0, 0, "The Sheridan smith"}},
        {33, 5, {NameKind::Item, 607}}, // King's Portrait
        {34, 15, {NameKind::Title, 16, 4}}, // Dashing Gent
        {35, 2, {NameKind::Text, 0, 0, "A walk at night"}},
        {36, 1, {NameKind::Item, 584}}, // Dark Wings Badge
        {37, 1, {NameKind::Text, 0, 0, "The flower meadow"}},
        {38, 2, {NameKind::Text, 0, 0, "Mieu's new trick"}},
        {39, 1, {NameKind::Title, 14, 1}}, // Proud Maid
        {40, 1, {NameKind::Text, 0, 0, "Natalia's people"}},
        {41, 1, {NameKind::Text, 0, 0, "Baticul Coliseum"}},
        {42, 11, {NameKind::Text, 0, 0, "Catalyst weapons"}},
        {43, 1, {NameKind::Item, 603}}, // Key of Darkness
        {44, 1, {NameKind::Text, 0, 0, "The palace waterfall"}},
        {45, 1, {NameKind::Title, 8, 0}}, // Barrel Breaker
        {46, 1, {NameKind::Title, 17, 1}, true}, // Monster Collector
        {47, 1, {NameKind::Title, 9, 2}}, // Lawman
        {48, 3, {NameKind::Title, 2, 6}}, // Loving Son
        {49, 2, {NameKind::Text, 0, 0, "Flightstones"}},
        {50, 2, {NameKind::Text, 0, 0, "Old history books"}},
        {51, 1, {NameKind::Title, 19, 0}}, // Berserker
        {52, 1, {NameKind::Text, 0, 0, "Monsters near Engeve"}},
        {53, 2, {NameKind::Title, 5, 2}}, // Soft Meanie
        {54, 6, {NameKind::Item, 608}}, // Spa Membership
#if defined(TOA_REGION_JP) && TOA_REGION_JP
        {55, 1, {NameKind::Title, 18, 0}}, // Abyss Red
#else
        {55, 1, {NameKind::Title, 18, 0}, true}, // Abyss Red
#endif
        {56, 3, {NameKind::Title, 11, 4}}, // Good Spirits
        {57, 1, {NameKind::Text, 0, 0, "The lab in Belkend"}},
        {58, 1, {NameKind::Text, 0, 0, "The rocket in Sheridan"}},
        {59, 1, {NameKind::Title, 14, 5}}, // Adventurous Princess
        {60, 1, {NameKind::Title, 10, 0}}, // Noble Rogue
        {62, 6, {NameKind::Title, 6, 5}}, // Star of Malkuth
        {63, 1, {NameKind::Title, 11, 3}}, // Cat Cat Kitty Cat
        {64, 1, {NameKind::Title, 16, 0}}, // Dragon Buster
        {65, 7, {NameKind::Text, 0, 0, "Cheagles in danger"}},
        {66, 4, {NameKind::Title, 6, 4}}, // Hard Worker
        {67, 1, {NameKind::Text, 0, 0, "The stone monuments"}},
        {68, 3, {NameKind::Title, 9, 0}}, // Financial Investor
        {69, 7, {NameKind::Text, 0, 0, "Astor's titles"}},
        {70, 1, {NameKind::Title, 14, 0}}, // Viscount
        {71, 4, {NameKind::Text, 0, 0, "Natalia in the castle"}},
        {72, 1, {NameKind::Title, 12, 2}}, // Doctor Mambo
        {73, 1, {NameKind::Text, 0, 0, "The Selenia garden"}},
        {74, 1, {NameKind::Title, 12, 3}}, // Little Devil
        {75, 1, {NameKind::Title, 12, 4}}, // Hopeless Dreamer
        {76, 1, {NameKind::Title, 6, 1}}, // Locrian Colonel
        {77, 1, {NameKind::Title, 12, 0}}, // Wild Saber
        {78, 1, {NameKind::Title, 20, 0}}, // Tactical Leader
        {79, 7, {NameKind::Text, 0, 0, "The replica lab"}, true},
    };

    inline constexpr Part kParts[] = {
        // 1 Grand Master Chef
        {531, {1347}, {}, 2018030, kNever, kNever},
        {531, {1343}, {}, 2018030, kNever, kNever},
        {531, {1344}, {}, 2018030, kNever, kNever},
        {531, {1345}, {}, 2018030, kNever, kNever},
        {531, {1346}, {}, 2018030, kNever, kNever},
        {531, {1348}, {}, 2018030, kNever, kNever},
        {608, {1733}, {1347}, 4039061, kNever, kNever},
        // 2 Spaghetti recipe
        {65, {1526}, {}, 1001000, 1012999, 1011100},
        {64, {1527}, {1526}, 1001000, 1012999, 1011100},
        {65, {1528}, {1527}, 1001000, 2013999, 1012999},
        // 3 Collector's Book
        {59, {1541}, {}, 1003070, 1012999, 1011100},
        {149, {1662}, {1541}, 4035999, kNever, kNever},
        {139, {1663}, {1662}, 0, kNever, kNever},
        {149, {1664}, {1663}, 0, kNever, kNever},
        // 4 Miracle Gel
        {472, {1442}, {}, 1005050, 1012999, 1011100},
        // 5 The Soil Tree
        {466, {1500}, {}, 1005050, 2013999, 1011100},
        // 6 Fanzine
#if defined(TOA_REGION_JP) && TOA_REGION_JP
        {466, {1530}, {}, 1005100, 1006998, 1006120},
#else
        {466, {1530}, {}, 1005050, 1012998, 1011100},
#endif
#if defined(TOA_REGION_JP) && TOA_REGION_JP
        {215, {1725}, {1530}, 1007050, 1011999, 1011030},
#else
        {215, {1725}, {1530}, 1007050, 1012999, 1011030},
#endif
        {466, {1726}, {1724}, 1011080, 2022999, 2020010},
        // 7 Sonic Thrust
#if defined(TOA_REGION_JP) && TOA_REGION_JP
        {294, {1279, 1280, 1281, 1282}, {}, 1005130, 1012999, 1011100},
#else
        {467, {1279, 1280, 1281, 1282}, {}, 1005050, 2018999, 1011100},
#endif
        // 8 The Sword Dancer
        {107, {37}, {}, 1006120, 1012998, 1011100},
        {66, {38}, {37}, 2013000, 3033999, 3033000},
        {35, {39}, {38}, 4036240, kNever, kNever},
        // 9 Tear's Pendant
        {215, {1021}, {}, 1007050, 1007999, 1007070},
        {215, {1584}, {1021}, 3025100, kNever, kNever},
        {588, {1585, 1587}, {1584}, 3025100, kNever, kNever},
        // 10 Ant Lion Man
        {212, {1463}, {}, 1007050, 1010999, 1007070},
        {212, {1464}, {1559}, 1011000, 1011999, 1011030},
        {212, {1561}, {1559}, 3024000, 3025999, 3025050},
        {212, {1562}, {1559}, 3030000, kNever, kNever},
        {212, {1563}, {1562}, 3033000, kNever, kNever},
        {234, {1469}, {1468}, 0, kNever, kNever},
        // 11 A merchant's gift
        {212, {1531}, {}, 1007050, 1012999, 1011030},
        // 12 Pere's visitor
        {73, {1010}, {}, 1008060, 1008069, 1008060},
        {73, {1011}, {1010}, 1008060, 1008999, 1008080},
        // 13 Sword lessons for Guy
        {73, {1414}, {}, 1008060, kNever, kNever},
        {440, {1415}, {1414}, 0, kNever, kNever},
        {292, {1416}, {1415}, 0, kNever, kNever},
        {140, {1417}, {1416}, 0, kNever, kNever},
        {592, {1418}, {1417}, 0, kNever, kNever},
        {443, {1419}, {1418}, 0, kNever, kNever},
        {542, {1420}, {1419}, 0, kNever, kNever},
        {485, {1421}, {1420}, 0, kNever, kNever},
        {580, {1422}, {1421}, 0, kNever, kNever},
        // 14 Arcana Albertis
        {98, {1789}, {}, 1008050, kNever, kNever},
        {70, {1790}, {1789}, 0, kNever, kNever},
        {612, {1791}, {1790}, 0, kNever, kNever},
        {104, {1792}, {1791}, 2023000, kNever, kNever},
        {612, {1793}, {1792}, 0, kNever, kNever},
        {529, {1794}, {1793}, 0, kNever, kNever},
        {104, {1795}, {1794}, 0, kNever, kNever},
        {99, {1796}, {1795}, 3031000, kNever, kNever},
        {529, {1797}, {1796}, 0, kNever, kNever},
        {150, {1798}, {1797}, 0, kNever, kNever},
        {104, {1799}, {1798}, 0, kNever, kNever},
        {150, {1401}, {1799}, 0, kNever, kNever},
        // 15 The contamination effect
        {70, {1745}, {}, 1009999, 1010000, 1009999},
        {380, {1747}, {1746}, 4034001, kNever, kNever},
        {450, {1749}, {1747}, 4038999, 4039179, 4039090},
        {583, {1752}, {1643, 1749}, 4039180, kNever, kNever},
        // 16 Jewel of Gardios
        {98, {1604}, {1414, 1789}, 1008060, 3030160, 3030130},
        {98, {1605}, {1604}, 4034000, kNever, kNever},
        {98, {1606}, {1605}, 4037170, kNever, kNever},
        // 17 Sigmund Tactician
        {80, {1207}, {}, 1009999, kNever, kNever},
        {80, {titleFlag(5, 5)}, {1207}, 1009999, kNever, kNever},
        // 18 Curious Princess
        {243, {1495}, {}, 1007050, kNever, kNever},
        {243, {1261}, {1495}, 0, kNever, kNever},
        {243, {1341}, {1261}, 0, kNever, kNever},
        // 19 Errands in Yulia City
        {612, {1443}, {}, 2014000, 2015999, 2014000},
        {612, {1444}, {}, 2016000, 2022999, 2021100},
        {612, {1445}, {}, 2023000, 3033999, 3033000},
        // 20 Gallant Barrage
        {396, {1250}, {}, 2014000, 2014999, 2014030},
        {206, {1251}, {1250}, 2014030, 2014999, 2014030},
        {206, {1253}, {1251}, 4035999, kNever, kNever},
        // 21 Character Disc
        {620, {1753}, {}, 2016000, kNever, kNever},
        // 22 Tear's hymns
        {615, {1600}, {1599}, 2016000, kNever, kNever},
        {616, {1601}, {1600}, 0, kNever, kNever},
#if defined(TOA_REGION_JP) && TOA_REGION_JP
        {147, {1603}, {1634, 1601}, 4037999, kNever, kNever},
#else
        {147, {1603}, {1634, 1601}, 4037999, 4039140, 4038310},
#endif
        // 23 Servant of Melodies
        {139, {1548}, {}, 2017000, kNever, kNever},
        {391, {1549}, {1548}, 0, kNever, kNever},
        {588, {1550}, {1548}, 0, kNever, kNever},
        {115, {1551}, {1548}, 0, kNever, kNever},
        {432, {1552}, {1549}, 0, kNever, kNever},
        {215, {1553}, {1550, 1551, 1552}, 4039050, kNever, kNever},
        {391, {1554}, {1553}, 0, kNever, kNever},
        // 24 Big Sister
        {139, {1230}, {}, 2016999, 2019999, 2017999},
        {374, {1234}, {1230}, 2020999, 2022999, 2021100},
        {139, {1238}, {1234}, 3026000, 3028070, 3028000},
        {374, {1242}, {1238}, 3029070, 3033999, 3033000},
        // 25 Push & Pull Girl
        {548, {423}, {}, 2018020, kNever, kNever},
        {591, {421}, {}, 2019000, kNever, kNever},
        {460, {424}, {}, 2013000, kNever, kNever},
        {396, {422}, {}, 2013000, kNever, kNever},
        // 26 Grown-up Child
        {519, {1260, titleFlag(4, 5)}, {}, 2018030, kNever, kNever},
        // 27 Labyrinth Princess
        {514, {1608}, {}, 2018030, kNever, kNever},
        {514, {1609}, {1608}, 0, kNever, kNever},
        {514, {1610}, {1609}, 0, kNever, kNever},
        {527, {478}, {1610}, 0, kNever, kNever},
        // 28 Easygoing Waitress
        {532, {501}, {}, 2018030, kNever, kNever},
        // 29 Jade's old home
        {541, {1617}, {}, 2018030, kNever, kNever},
        // 31 Meteor Storm
        {608, {1474}, {}, 2019001, kNever, kNever},
        {485, {1754}, {1474}, 2021050, kNever, kNever},
        {238, {1766}, {1754}, 0, kNever, kNever},
        {436, {1767}, {1754}, 4038310, kNever, kNever},
        {147, {1768}, {1754}, 4038999, kNever, kNever},
        {238, {1769}, {1766, 1767, 1768}, 0, kNever, kNever},
        // 32 The Sheridan smith
        {379, {1556}, {}, 2021000, kNever, kNever},
        {379, {1557}, {1556}, 3028080, kNever, kNever},
        {379, {1558}, {1557}, 4034000, kNever, kNever},
        // 33 King's Portrait
        {66, {1332}, {}, 3025090, kNever, kNever},
        {571, {1620}, {1332}, 3025090, kNever, kNever},
        {571, {1621}, {1620}, 0, kNever, kNever},
        {107, {1278}, {1621}, 3025090, kNever, kNever},
        {107, {1452}, {1278}, 0, kNever, kNever},
        // 34 Dashing Gent
#if defined(TOA_REGION_JP) && TOA_REGION_JP
        {59, {1666}, {}, 3025000, 3030150, 3030130},
#else
        {59, {1666}, {}, 3025000, 3030160, 3030130},
#endif
        {63, {1668}, {1666}, 3025000, 3030150, 3030130},
        {296, {1669}, {1668}, 3025000, 3030150, 3030130},
        {292, {1671}, {1783}, 3025000, 3030150, 3030130},
        {299, {1672}, {1671}, 3025000, 3030150, 3030130},
#if defined(TOA_REGION_JP) && TOA_REGION_JP
        {61, {1673}, {1672}, 3025000, 3030150, 3030130},
#else
        {61, {1673}, {1672}, 3025000, 3030160, 3030130},
#endif
        {299, {1674}, {1673}, 3025000, 3030150, 3030130},
        {230, {1784}, {1674}, 3025000, 3030150, 3030130},
        {232, {1675}, {1784}, 3025000, 3030150, 3030130},
        {292, {1676}, {1675}, 3025000, 3030150, 3030130},
        {299, {1677}, {1676}, 3025000, 3030150, 3030130},
        {299, {1678}, {1677}, 3030170, 4034210, 4034000},
        {70, {1679}, {1678}, 4034000, 4034210, 4034000},
        {70, {1680}, {1679}, 4034220, kNever, kNever},
        {322, {1682}, {1680}, 4038030, kNever, kNever},
        // 35 A walk at night
        {443, {1483}, {}, 3027100, 3027100, 3027100},
        {445, {1484, 1787}, {1483}, 3027100, 3030160, 3030130},
        // 36 Dark Wings Badge
#if defined(TOA_REGION_JP) && TOA_REGION_JP
        {579, {1050}, {}, 3027999, 3027999, 3027999},
#else
        {580, {1050}, {}, 3027999, 3027999, 3027999},
#endif
        // 37 The flower meadow
        {300, {1657}, {}, 3029040, kNever, kNever},
        // 38 Mieu's new trick
        {304, {1503}, {}, 3029000, kNever, kNever},
        {515, {1210}, {}, 4035999, kNever, kNever},
        // 39 Proud Maid
        {92, {1701}, {}, 3030040, kNever, kNever},
        // 40 Natalia's people
        {69, {1515}, {}, 3030040, kNever, kNever},
        // 41 Baticul Coliseum
        {75, {1254, 1255, 1256, 1257, 1258, 1259}, {}, 3030000, kNever, kNever},
        // 42 Catalyst weapons
        {142, {1623}, {}, 3030060, kNever, kNever},
        {544, {1624}, {1623}, 0, kNever, kNever},
        {596, {1625}, {1624}, 0, kNever, kNever},
        {607, {1626}, {1625}, 0, kNever, kNever},
        {486, {1630}, {1625}, 0, kNever, kNever},
        {255, {1632}, {1625}, 0, kNever, kNever},
        {142, {1635}, {1625}, 4038230, kNever, kNever},
        {367, {1631}, {1625}, 4039160, kNever, kNever},
        {435, {1637}, {1625}, 4038230, kNever, kNever},
        {596, {1640}, {1637}, 0, kNever, kNever},
        {142, {1643}, {1640}, 0, kNever, kNever},
        // 43 Key of Darkness
        {581, {1439}, {}, 3030170, 3033999, 3033000},
        // 44 The palace waterfall
        {597, {1520}, {}, 3030170, kNever, kNever},
        // 45 Barrel Breaker
        {374, {titleFlag(1, 8)}, {}, 4034000, kNever, kNever},
        // 46 Monster Collector
        {536, {1494}, {}, 4034000, kNever, kNever},
        // 47 Lawman
        {243, {1208}, {521}, 4034000, kNever, kNever},
        // 48 Loving Son
        {72, {1213}, {}, 4034000, 4038999, 4038310},
        {349, {1223}, {1213}, 4034000, 4038999, 4038310},
        {104, {1226}, {1223}, 4034000, 4038999, 4038310},
        // 49 Flightstones
        {346, {1893, 1864}, {1213}, 4034000, kNever, kNever},
        {332, {1903, 1874}, {1210}, 4034000, kNever, kNever},
        // 50 Old history books
        {102, {1523}, {}, 4034000, 4038220, 4038110},
        {620, {1524}, {}, 4034000, 4038220, 4038140},
        // 51 Berserker
        {79, {1267}, {}, 4034000, kNever, kNever},
        // 52 Monsters near Engeve
        {61, {1519}, {}, 4034000, kNever, kNever},
        // 53 Soft Meanie
        {580, {1318}, {}, 4034000, kNever, kNever},
        {581, {1729}, {1318}, 4036081, kNever, kNever},
        // 54 Spa Membership
        {595, {1684}, {}, 4034000, kNever, kNever},
        {596, {1685}, {1684}, 0, kNever, kNever},
        {598, {1691}, {1685}, 0, kNever, kNever},
        {596, {1692}, {1691}, 0, kNever, kNever},
        {540, {1693}, {1692}, 0, kNever, kNever},
        {540, {1694}, {1693}, 0, kNever, kNever},
        // 55 Abyss Red
#if defined(TOA_REGION_JP) && TOA_REGION_JP
        {595, {titleFlag(1, 18)}, {2013}, 4034000, 4039170, 4039090},
#else
        {595, {1352}, {}, 4034000, 4039170, 4039090},
#endif
        // 56 Good Spirits
        {580, {1427}, {}, 4034000, kNever, kNever},
        {548, {1428}, {1693, 1427}, 4034001, kNever, kNever},
        {229, {1429}, {1428}, 4034000, kNever, kNever},
        // 57 The lab in Belkend
        {457, {1546}, {}, 4034000, kNever, kNever},
        // 58 The rocket in Sheridan
        {375, {1545}, {}, 4034000, kNever, kNever},
        // 59 Adventurous Princess
        {243, {1342}, {1341}, 4034000, kNever, kNever},
        // 60 Noble Rogue
        {433, {1582}, {1439, 1580}, 4034000, kNever, kNever},
        // 62 Star of Malkuth
        {430, {1430}, {}, 4034001, kNever, kNever},
        {616, {1431}, {1430}, 0, kNever, kNever},
        {70, {1432}, {1431}, 0, kNever, kNever},
        {59, {1433}, {1432}, 0, kNever, kNever},
        {422, {1435}, {1433}, 0, kNever, kNever},
        {70, {1437}, {1435}, 0, kNever, kNever},
        // 63 Cat Cat Kitty Cat
        {430, {1243}, {1580}, 4034000, kNever, kNever},
        // 64 Dragon Buster
        {430, {1613}, {1580}, 4034000, kNever, kNever},
        // 65 Cheagles in danger
        {406, {405}, {1903}, 4034000, kNever, kNever},
        {406, {406}, {1903}, 4034000, kNever, kNever},
        {406, {407}, {1903}, 4034000, kNever, kNever},
        {406, {408}, {1903}, 4034000, kNever, kNever},
        {406, {409}, {1903}, 4034000, kNever, kNever},
        {406, {410}, {1903}, 4034000, kNever, kNever},
        {426, {530}, {405, 406, 407, 408, 409, 410}, 4034000, kNever, kNever},
        // 66 Hard Worker
        {60, {1298}, {}, 4036220, kNever, kNever},
        {62, {1473}, {1298}, 0, kNever, kNever},
        {62, {1568}, {1473}, 0, kNever, kNever},
        {60, {1569}, {1568}, 0, kNever, kNever},
        // 67 The stone monuments
        {140, {1708, 1714, 1498}, {}, 3030170, kNever, kNever},
        // 68 Financial Investor
        {380, {505}, {}, 4036220, kNever, kNever},
        {380, {506}, {505}, 0, kNever, kNever},
        {380, {1570}, {506}, 0, kNever, kNever},
        // 69 Astor's titles
        {234, {1571}, {1519, 1534, 1563, 1570, 1569}, 4034000, kNever, kNever},
        {104, {1572}, {1571}, 0, kNever, kNever},
        {614, {1573}, {1571}, 0, kNever, kNever},
        {544, {1574}, {1571}, 0, kNever, kNever},
        {375, {1575}, {1571}, 0, kNever, kNever},
        {138, {1576}, {1571}, 0, kNever, kNever},
        {69, {1577}, {1571}, 0, kNever, kNever},
        // 70 Viscount
        {98, {1705}, {}, 4038100, kNever, kNever},
        // 71 Natalia in the castle
        {94, {1402}, {}, 4038110, 4038170, 4038140},
        {232, {1403}, {1402}, 4038110, kNever, kNever},
        {551, {1404}, {1403}, 4038170, kNever, kNever},
        {565, {1589}, {}, 4038150, 4038150, 4038150},
        // 72 Doctor Mambo
        {454, {1696}, {}, 4038110, 4038999, 4038310},
        // 73 The Selenia garden
        {622, {1472}, {}, 4038030, kNever, kNever},
        // 74 Little Devil
        {141, {1471}, {}, 4038260, kNever, kNever},
        // 75 Hopeless Dreamer
        {374, {1339}, {}, 4039060, kNever, kNever},
        // 76 Locrian Colonel
        {622, {1650}, {1242}, 4039200, kNever, kNever},
        // 77 Wild Saber
        {597, {1697}, {}, 4039060, kNever, kNever},
        // 78 Tactical Leader
        {102, {1340}, {1643, 1351}, 4038230, kNever, kNever},
        // 79 The replica lab
        {376, {1455}, {}, 4039190, kNever, kNever},
        {254, {1456}, {1455}, 4039190, kNever, kNever},
        {254, {1457}, {1456}, 0, kNever, kNever},
        {252, {1313}, {1457}, 0, kNever, kNever},
        {252, {1458}, {1313}, 0, kNever, kNever},
        {254, {1461}, {1458}, 0, kNever, kNever},
        {252, {1460}, {1461}, 0, kNever, kNever},
    };
    // clang-format on

    constexpr size_t kQuestCount = std::size(kQuests), kPartCount = std::size(kParts);

    // Where each quest's parts start in kParts.
    constexpr std::array<uint16_t, kQuestCount + 1u> kFirst = []
    {
        std::array<uint16_t, kQuestCount + 1u> at{};
        for (size_t q = 0u; q < kQuestCount; ++q)
            at[q + 1u] = uint16_t(at[q] + kQuests[q].parts);
        return at;
    }();
    static_assert(kFirst[kQuestCount] == kPartCount);

    constexpr uint32_t kStoryBytes = 0x200u; // the story array: 4096 flags
    constexpr uint32_t kCharacters = 7u;

    // What the table is held against, out of the running game.
    struct Facts
    {
        std::array<uint8_t, kStoryBytes> story{};
        std::array<uint32_t, kCharacters> titles{}; // owned titles, bit = title id (0 Luke .. 6 Asch)
        uint32_t p = 0u;
        bool cleared = false;
        bool operator==(const Facts &) const = default;
    };

    enum class Status : uint8_t
    {
        NotYet, // before its window, or something it needs is not done
        Open,
        LastChance,
        Waiting, // quests only: some parts are done, the next one is not open yet
        Done,    // quests: every part, or the rest is lost
        Missed,  // past its window, or a part it needs was missed
    };

    struct QuestState
    {
        Status status = Status::NotYet;
        uint8_t done = 0u;     // parts done
        bool missable = false; // a part still to do closes later (Done: had one)
        bool operator==(const QuestState &) const = default;
    };

    struct Result
    {
        std::array<Status, kPartCount> part{};
        std::array<QuestState, kQuestCount> quest{};
    };

    inline bool has(const Facts &f, uint32_t n)
    {
        if ((n & 0x8000u) != 0u)
        {
            const uint32_t character = (n >> 8 & 0x7Fu) - 1u;
            return character < kCharacters && (f.titles[character] >> (n & 0x1Fu) & 1u) != 0u;
        }
        return n != 0u && n < kStoryBytes * 8u && ((f.story[n >> 3] >> (n & 7u)) & 1u) != 0u;
    }

    // The whole table. Pure: the unit test runs it on flags and P of its own.
    inline Result evaluate(const Facts &f)
    {
        Result r;
        if (f.p == 0u)
            return r; // title screen, boot, the New Game+ re-init
        static const auto setter = []
        {
            std::array<uint16_t, kStoryBytes * 8u> of{}; // part number + 1 that sets a flag
            for (size_t i = 0u; i < kPartCount; ++i)
                for (const uint16_t d : kParts[i].done)
                    if (d != 0u && d < of.size())
                        of[d] = uint16_t(i + 1u);
            return of;
        }();
        const auto met = [&f](const Part &p)
        {
            for (const uint16_t n : p.needs)
                if (n != 0u && !has(f, n))
                    return false;
            return true;
        };
        for (size_t q = 0u; q < kQuestCount; ++q)
            for (size_t i = kFirst[q]; i < kFirst[q + 1u] && (!kQuests[q].cleared || f.cleared); ++i)
            {
                const Part &p = kParts[i];
                const bool reached = f.p >= p.from && met(p);
                for (const uint16_t d : p.done)
                    if (has(f, d) && ((d & 0x8000u) == 0u || reached))
                        r.part[i] = Status::Done;
                if (r.part[i] == Status::Done || f.p < p.from)
                    continue;
                r.part[i] = f.p > p.to         ? Status::Missed
                            : !reached         ? Status::NotYet
                            : f.p >= p.warnFrom ? Status::LastChance
                                               : Status::Open;
            }
        // a part whose flag can no longer come takes the ones that need it along
        for (bool again = true; again;)
        {
            again = false;
            for (size_t i = 0u; i < kPartCount; ++i)
                if (r.part[i] == Status::NotYet)
                    for (const uint16_t n : kParts[i].needs)
                        if (n != 0u && n < setter.size() && setter[n] != 0u && r.part[setter[n] - 1u] == Status::Missed && !has(f, n))
                        {
                            r.part[i] = Status::Missed;
                            again = true;
                            break;
                        }
        }
        for (size_t q = 0u; q < kQuestCount; ++q)
        {
            QuestState &s = r.quest[q];
            if (kQuests[q].cleared && !f.cleared)
                continue;
            bool last = false, open = false, later = false, had = false;
            for (size_t i = kFirst[q]; i < kFirst[q + 1u]; ++i)
            {
                const Status p = r.part[i];
                const bool ends = kParts[i].to != kNever;
                s.done = uint8_t(s.done + (p == Status::Done ? 1u : 0u));
                last = last || p == Status::LastChance;
                open = open || p == Status::Open;
                later = later || p == Status::NotYet;
                had = had || ends;
                s.missable = s.missable || (ends && p != Status::Done && p != Status::Missed);
            }
            s.status = last                      ? Status::LastChance
                       : open                    ? Status::Open
                       : later && s.done != 0u   ? Status::Waiting
                       : later                   ? Status::NotYet
                       : s.done != 0u            ? Status::Done
                                                 : Status::Missed;
            if (s.status == Status::Done)
                s.missable = had;
        }
        return r;
    }
}
