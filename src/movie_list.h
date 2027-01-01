#pragma once
// The movies of the camp menu's Extras, in the story's order: the anime ones and the painted ones. The short travel clips made
// of game graphics are left out. The game has no names for them: these are the port's.
#include "skit_player.h"

namespace toa::skit_player
{
    constexpr uint32_t kAlways = 0xFFFFFFFEu, kAfterTheEnd = 0xFFFFFFFFu;
#ifdef TOA_REGION_JP
    constexpr uint16_t kEnding = 442u; // four seconds longer on this disc; the others are the same
#else
    constexpr uint16_t kEnding = 438u;
#endif
    constexpr Movie kMovies[] = {
        {1u, 148u, kAlways, "Opening"},
        {2u, 78u, 0u, "Prologue"},
        {3u, 41u, 1010030u, "Duel in the Rain"},
        {11u, 46u, 1012999u, "The Fall of Akzeriuth"},
        {12u, 33u, 2014010u, "Tartarus Rises"},
        {4u, 45u, 2016000u, "A Fresh Start"},
        {13u, 61u, 2021999u, "The Land Sinks"},
        {5u, 98u, 2023040u, "War on the Plains"},
        {14u, 22u, 3025050u, "Lowering the Desert"},
        {15u, 40u, 3030260u, "Dive to the Core"},
        {6u, 169u, 3033050u, "Showdown at the Gate"},
        {16u, 39u, 4036210u, "An Island in the Sky"},
        {17u, 40u, 4038000u, "Light over the Tower"}, // between the two scenes at the Tower of Rem at 4037999 and 4038000
        {18u, 27u, 4039060u, "Flight to Eldrant"},
        {19u, 14u, 4039070u, "Crash Landing"},
        {7u, 98u, 4039170u, "Asch's Stand"},
        {8u, 172u, kAfterTheEnd, "The Last Song"},
        {9u, kEnding, kAfterTheEnd, "Ending"},
    };
}
