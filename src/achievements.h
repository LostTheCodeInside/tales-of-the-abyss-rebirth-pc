#pragma once
// Achievements (achievements-1224): what the player has done, read from the game's own records in memory. Nothing is ever
// written into the game's memory or into a save. The list is achievements_table.h, the file achievements_store.h.
//
// When: a few words per host frame during a fight (who stands there, difficulty, clock, Mystic Artes), everything else
// twice a second and only worked out when something changed. An earlier save brings what it has already earned at its
// first load, as one message.
// Cheats: a run with cheats on earns nothing. The saves made in it are remembered by a hash of their records; played on
// without cheats, such a save still earns the steps of the story and of quests (Row::plain), no numbers.
// PS2X_ACHIEVEMENTS=0: off, nothing runs. Main thread, except where it says so.
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

class PS2Runtime;

namespace toa::achievements
{
    // After autosave_card::install (the save block builder is chained). folder: the player's data folder.
    void install(PS2Runtime &runtime, const std::filesystem::path &folder, bool cheatsOn);
    [[nodiscard]] bool enabled();

    void frame(); // once per host frame
    void close(); // the game ends: what is not written yet is written

    // Something changed the game's data by hand (a debug page): from now on as with cheats on. Any thread.
    void cheated(const char *why);

    // What was earned since the last call, for the card on the screen.
    struct News
    {
        std::vector<uint8_t> rows; // achievements_table.h
        bool earlier = false;      // came with an earlier save: one line for all
    };
    [[nodiscard]] std::vector<News> takeNews();

    // For the page in the camp menu's Extras (ach_page.cpp): a copy of what there is to show, at most half a second old. Any thread.
    struct Seen
    {
        bool earned = false, old = false; // old: came with an earlier save
        bool met = false;                 // Hidden::UntilMet: its fight has begun once
        int64_t at = 0;
        uint32_t have = 0u;               // the most seen of Row::target
    };
    struct Page
    {
        bool on = false, cheats = false; // cheats: this run earns nothing
        std::vector<Seen> rows;          // as achievements_table.h
    };
    [[nodiscard]] Page seen();

    // Reader cost (gates): frames, total and worst time.
    struct Cost
    {
        uint64_t frames = 0u, totalNs = 0u, worstNs = 0u, evals = 0u, evalNs = 0u;
    };
    [[nodiscard]] Cost cost();
}
