#pragma once

#include <cstdint>

class PS2Runtime;

// l2-switch-1215: in battle, free run button (L2) held + D-pad = play as another character, through the game's own Moon
// Selector routine. Knob PS2X_L2_SWITCH: 1 = left / right for the previous / next one, 2 (l2-direct-1224) = up, right, down,
// left for the first to the fourth member of the party (default off: nothing read or written).
namespace toa::l2_switch
{
    void install(PS2Runtime &runtime);
    // The panel's switch (sq-markers-070): takes effect at the start of the next battle, never during one.
    void setLive(int mode); // 0 off, 1 previous / next, 2 one direction per character
    [[nodiscard]] bool available(); // bound at start (false on a disc / build without it)
    // Once per video field on the EE thread (called from autosave's field hook): notes a frame outside battle, so the
    // next battle frame takes the panel's switch.
    void fieldTick(const uint8_t *rdram);
}
