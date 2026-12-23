#pragma once
// The pieces of music the game has played for this player, for the camp menu's Music tab (extras_menu): their names give
// away the story, so a track not heard yet has no name there until the game was cleared. The game keeps no such list, and
// nothing of it goes into a save: it is a small text file of the port in the player's data folder, one per game version.
// A missing or damaged file is an empty list. One compare per started track, nothing per frame.
#include <bitset>
#include <filesystem>
#include <string>
#include <string_view>

class PS2Runtime;

namespace toa::heard_tracks
{
    constexpr size_t kIds = 256u; // the game's numbers go up to 135
    using Ids = std::bitset<kIds>;

    // `ignore`: true while a start must not count (the Music tab plays it). false: the game code is not the expected one,
    // and every track is open.
    bool install(PS2Runtime &runtime, const std::filesystem::path &folder, bool (*ignore)());

    // EE thread.
    [[nodiscard]] bool cleared();     // the game's own word for its Sound Test
    [[nodiscard]] bool open(int id);  // heard, or cleared
    void noteCurrent();               // what plays now (a loaded save state starts nothing)

    // The file's text; parse: empty set and false when anything in it is not as format wrote it.
    [[nodiscard]] std::string format(const Ids &ids);
    [[nodiscard]] bool parse(std::string_view text, Ids &ids);
}
