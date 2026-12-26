#pragma once

class PS2Runtime;

namespace toa::skit_fix
{
    // GitHub issue 34: the skit "Poor Thing" (273) is due at one story value only, 3031110, and that value lasts from the
    // win over the Repair Fonbot to the end of the scene right after it (map 315's entry script sets 3031120). The player
    // never walks in between, so the 20 seconds an idle skit waits for never pass - a retail bug, on both discs. The fix
    // moves the end of its window in the game's skit table (RAM) to 3031130: due from the end of that scene until the story
    // moves on from the world map. Nothing else changes: no story value, no save format, and the game itself offers the
    // skit and marks it as seen. On by default; TOA_SKIT_FIX=0 turns it off.
    void install(PS2Runtime &runtime);
}
