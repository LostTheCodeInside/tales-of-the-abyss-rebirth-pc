#pragma once
// Marks on the game's 2D world map (GitHub issue 11), on the corner map and on the large map: one beside the game's own
// town / dungeon dot of each place with an open side quest (they follow the side-quest markers' switch, side_quests.h), and a
// star where the main quest goes on. toa.ini [Game] StoryMarker = on (default) | off; PS2X_STORY_MARKER wins. The Port
// panel (F1) has the star's switch in its Side quests tab.
class PS2Runtime;

namespace toa::sq_map_marks
{
    void install(PS2Runtime &runtime); // main.cpp, before the game starts
    bool available();                  // the marks can be drawn in this run
    bool story();                      // the star's switch
    void setStory(bool on);            // from the panel; the map follows with the game's next tick
}
