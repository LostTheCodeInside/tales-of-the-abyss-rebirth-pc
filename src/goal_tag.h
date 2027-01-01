#pragma once
// A small paper tag on the camp menu's first page: "Goal" and the place where the story goes on, by the name the game has for it.
// The same place as the main quest's star on the world map, and the same switch (sq_map_marks::story(); the Port panel's Story
// row). No place on the map (side_quests::kNoPlace): no tag. All of it is made of the game's own pieces: the page's paper, gold and
// label letters, the name from the place tables of the player's disc.
#include <cstdint>

class PS2Runtime;

namespace toa::goal_tag
{
    // Guest address of the name of this row of the place tables (towns 0..20, dungeons 100 + row), 0 = none. The Japanese names have a
    // title before some towns ("the royal city of light, ..."): from behind it.
    [[nodiscard]] uint32_t nameOf(const uint8_t *ram, uint8_t row);
    void install(PS2Runtime &runtime); // after sq_map_marks
}
