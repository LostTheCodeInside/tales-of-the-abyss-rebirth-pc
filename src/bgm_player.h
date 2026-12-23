#pragma once
// The music part of the camp menu's Extras page (GitHub issue 11): the tracks of the game's own Sound Test, played through
// the game's own music request. Every function belongs to the EE thread and returns at once.
#include <cstdint>
#include <vector>
class PS2Runtime;
namespace toa::bgm_player
{
    void install(PS2Runtime &runtime);
    struct Track
    {
        int id;
        uint32_t name;    // guest address of the game's own text
        uint32_t seconds; // the game's own number: one round of a looping track, or the whole track
        int category;     // place in the game's category list
    };
    const std::vector<Track> &tracks(); // in the game's order; empty: not available
    bool play(int id);                  // false: not a track of the list, or not available
    void stop();
    struct Now
    {
        int id = -1;
        bool playing = false; // false at the end of a track that plays once, and after a failure
        bool failed = false;
        uint32_t second = 0u;
    };
    Now now();
    void leave(); // the page is closed: the map's own music comes back. Harmless without a play(), or twice.
}
