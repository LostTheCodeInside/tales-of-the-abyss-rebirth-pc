#pragma once
// "Chaos", a fifth battle difficulty above the game's Unknown.
//
// The game keeps its own byte at 3 (Unknown) and a story flag no script uses says "Chaos". Both are saved with the game, so
// the original and an older version of this port read such a save as plain Unknown. What it does stands at the top of the .cpp. The flag counts only while the byte is 3.
// The choice stands in the game's Config, offered where Unknown is. TOA_CHAOS=0: not offered, and never in force (for tests).
class PS2Runtime;

namespace toa::battle_difficulty
{
    enum Level : int { Normal = 0, Hard = 1, VeryHard = 2, Unknown = 3, Chaos = 4 };

    // Of the game being played. EE thread.
    [[nodiscard]] int level();

    // After title_menu::install (both draw the Config page).
    void install(PS2Runtime &runtime);
}
