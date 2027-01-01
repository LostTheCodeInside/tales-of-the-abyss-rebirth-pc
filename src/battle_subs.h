#pragma once

#include "victory_faces.h"

#include <cstdint>
#include <memory>
#include <string>

class PS2Runtime;

// Subtitles for battle voices that the game has no text for (GitHub issues 11 and 15): victory talks and Mystic Arte
// lines, and every other battle voice when asked for, in the results overlay or a battle window. PS2X_BATTLE_SUBS (toa.ini
// [Game] BattleSubs, GitHub issue 35): 0 off, 1 Mystic Artes and victory (default), 2 all. Without a text nothing is bound.
namespace toa::battle_subs
{
    struct VictoryStrip
    {
        const std::string *text = nullptr; // immutable cue table, alive for the run
        uint8_t character = 0;              // party character 1-7, or unknown
        uint8_t opacity = 0;
        std::shared_ptr<const victory_faces::Block> faces; // the game's packed faces, or null
    };
    void fieldTick(const uint8_t *rdram); // EE, also after battle window updates stop
    VictoryStrip victoryStrip();          // overlay thread, never reads guest memory

    void install(PS2Runtime &runtime);
    // The panel's choice (0, 1, 2 as above), any thread: a line on screen that is no longer wanted fades out, others begin
    // with the next voice.
    void setLive(int mode);
    [[nodiscard]] bool available(); // false in a build without the text
}
