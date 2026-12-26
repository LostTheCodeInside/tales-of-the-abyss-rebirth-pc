#pragma once

// arte-bugs-1223 (GitHub issue 11): a Mystic Arte extension leaves the load place of the Mystic Artes marked as in use, and
// Innocent Shine / Mystic Cage wait for it for the rest of the fight. Knob PS2X_MYSTIC_PLACE=0: as the disc.
namespace toa::mystic_place
{
    void install();
}
