#pragma once

#include <filesystem>

class PS2Runtime;

namespace toa::skip_intro
{
    // toa.ini [Game] SkipIntro=1 (PS2X_SKIP_INTRO=1): presses START for the player through the game's own skips -
    // the publisher logos at boot, and the opening movie when the card in slot 1 (card) holds a save of the game.
    // Off by default: nothing is installed and the game runs as before. Call after loadELF.
    void install(PS2Runtime &runtime, const std::filesystem::path &card);
}
