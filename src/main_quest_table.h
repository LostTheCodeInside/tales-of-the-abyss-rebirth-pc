#pragma once
// Where the story goes next (side_quests.h, mainQuestPlace()), the same for both discs: from this value of the progress counter
// (script variable 0x88) on, the place whose event waits for it. place: a row of the game's place tables (towns 0..20,
// dungeons 100 + row), 255 = none (the way there is no place on the map, or the story is over). maps: 1 = the upper world's
// map, 2 = the lower world's, 3 = one world again; from the place tables' own columns for the part of the story.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>

namespace toa::side_quests::table
{
    struct Goal
    {
        uint32_t from;
        uint8_t place, maps;
    };
    constexpr Goal kGoals[] = {
        {1001000u, 0u, 1u}, // Baticul
        {1001999u, 100u, 1u}, // Tataroo Valley
        {1002070u, 1u, 1u}, // Engeve
        {1003070u, 101u, 1u}, // Cheagle Woods
        {1003999u, 2u, 1u}, // St. Binah
        {1005100u, 102u, 1u}, // Fubras River
        {1005120u, 3u, 1u}, // Kaitzur
        {1005999u, 4u, 1u}, // Kaitzur Naval Port
        {1006020u, 103u, 1u}, // Choral Castle
        {1006120u, 4u, 1u}, // Kaitzur Naval Port
        {1007000u, 5u, 1u}, // Chesedonia
        {1007100u, 0u, 1u}, // Baticul
        {1010040u, 6u, 1u}, // Desert Oasis
        {1010050u, 104u, 1u}, // Zao Ruins
        {1010999u, 5u, 1u}, // Chesedonia
        {1011070u, 4u, 1u}, // Kaitzur Naval Port
        {1011100u, 105u, 1u}, // Deo Pass
        {1011999u, 7u, 1u}, // Akzeriuth
        {2013000u, 255u, 0u}, // none
        {2013010u, 8u, 2u}, // Yulia City, lower world
        {2014010u, 17u, 1u}, // Port Belkend
        {2014040u, 16u, 1u}, // Belkend
        {2014999u, 106u, 1u}, // Ortion Cavern
        {2015999u, 8u, 2u}, // Yulia City, lower world
        {2016050u, 107u, 1u}, // Aramis Spring
        {2016999u, 9u, 1u}, // Daath
        {2017999u, 10u, 1u}, // Daath Bay
        {2018000u, 15u, 1u}, // Keterburg Bay
        {2018020u, 14u, 1u}, // Keterburg
        {2018070u, 108u, 1u}, // Theor Forest
        {2018999u, 11u, 1u}, // Grand Chokmah
        {2019999u, 2u, 1u}, // St. Binah
        {2020000u, 20u, 1u}, // Fallen St. Binah
        {2020999u, 12u, 1u}, // Sheridan
        {2021010u, 109u, 1u}, // Meggiora Highlands
        {2021050u, 12u, 1u}, // Sheridan
        {2021080u, 20u, 1u}, // Fallen St. Binah
        {2022000u, 8u, 2u}, // Yulia City, lower world
        {2023010u, 110u, 2u}, // Shurrey Hill, lower world
        {2023040u, 255u, 0u}, // none
        {3024010u, 1u, 1u}, // Engeve
        {3024040u, 5u, 1u}, // Chesedonia
        {3024060u, 3u, 1u}, // Kaitzur
        {3024070u, 5u, 1u}, // Chesedonia
        {3025020u, 6u, 1u}, // Desert Oasis
        {3025030u, 104u, 1u}, // Zao Ruins
        {3025070u, 104u, 2u}, // Zao Ruins, lower world
        {3025090u, 5u, 2u}, // Chesedonia, lower world
        {3025100u, 255u, 0u}, // none
        {3025999u, 9u, 1u}, // Daath
        {3026070u, 0u, 1u}, // Baticul
        {3026999u, 111u, 1u}, // Inista Marsh
        {3027050u, 16u, 1u}, // Belkend
        {3027999u, 9u, 1u}, // Daath
        {3028070u, 12u, 1u}, // Sheridan
        {3028999u, 100u, 1u}, // Tataroo Valley
        {3029070u, 12u, 1u}, // Sheridan
        {3029999u, 0u, 1u}, // Baticul
        {3030040u, 11u, 1u}, // Grand Chokmah
        {3030050u, 9u, 1u}, // Daath
        {3030120u, 5u, 2u}, // Chesedonia, lower world
        {3030160u, 8u, 2u}, // Yulia City, lower world
        {3030180u, 12u, 1u}, // Sheridan
        {3030230u, 13u, 1u}, // Port Sheridan
        {3030240u, 16u, 1u}, // Belkend
        {3031040u, 109u, 1u}, // Meggiora Highlands
        {3031130u, 16u, 1u}, // Belkend
        {3031190u, 9u, 1u}, // Daath
        {3031250u, 16u, 1u}, // Belkend
        {3031270u, 106u, 1u}, // Ortion Cavern
        {3031290u, 12u, 1u}, // Sheridan
        {3032000u, 14u, 1u}, // Keterburg
        {3032030u, 112u, 1u}, // Mt. Roneal
        {3032100u, 14u, 1u}, // Keterburg
        {3032999u, 113u, 1u}, // Absorption Gate
        {3033999u, 0u, 1u}, // Baticul
        {4034000u, 0u, 3u}, // Baticul
        {4034060u, 12u, 3u}, // Sheridan
        {4034080u, 8u, 3u}, // Yulia City
        {4034120u, 9u, 3u}, // Daath
        {4034160u, 2u, 3u}, // St. Binah
        {4034170u, 110u, 3u}, // Shurrey Hill
        {4034200u, 2u, 3u}, // St. Binah
        {4034210u, 11u, 3u}, // Grand Chokmah
        {4034260u, 0u, 3u}, // Baticul
        {4034280u, 9u, 3u}, // Daath
        {4035090u, 114u, 3u}, // Mt. Zaleho
        {4035150u, 9u, 3u}, // Daath
        {4035999u, 16u, 3u}, // Belkend
        {4036020u, 112u, 3u}, // Mt. Roneal
        {4036050u, 0u, 3u}, // Baticul
        {4036140u, 5u, 3u}, // Chesedonia
        {4036170u, 8u, 3u}, // Yulia City
        {4036180u, 255u, 0u}, // none
        {4036190u, 115u, 3u}, // Feres Island
        {4036240u, 118u, 3u}, // Eldrant
        {4036260u, 11u, 3u}, // Grand Chokmah
        {4036370u, 101u, 3u}, // Cheagle Woods
        {4036999u, 8u, 3u}, // Yulia City
        {4037010u, 0u, 3u}, // Baticul
        {4037180u, 116u, 3u}, // Tower of Rem
        {4037260u, 9u, 3u}, // Daath
        {4037999u, 116u, 3u}, // Tower of Rem
        {4038010u, 16u, 3u}, // Belkend
        {4038030u, 0u, 3u}, // Baticul
        {4038110u, 8u, 3u}, // Yulia City
        {4038140u, 113u, 3u}, // Absorption Gate
        {4038220u, 9u, 3u}, // Daath
        {4038230u, 117u, 3u}, // Radiation Gate
        {4038300u, 11u, 3u}, // Grand Chokmah
        {4038999u, 5u, 3u}, // Chesedonia
        {4039060u, 118u, 3u}, // Eldrant
        {4039999u, 255u, 0u}, // none
    };

    constexpr Goal goalAt(uint32_t progress)
    {
        const Goal *next = std::upper_bound(std::begin(kGoals), std::end(kGoals), progress, [](uint32_t p, const Goal &g) { return p < g.from; });
        return next == std::begin(kGoals) ? Goal{0u, 255u, 0u} : next[-1];
    }
}
