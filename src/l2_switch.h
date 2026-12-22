#pragma once

#include <cstdint>

class PS2Runtime;

// l2-switch-1215: in battle, free run button (L2) held + D-pad left / right = play as the previous / next character,
// through the game's own Moon Selector routine. Knob PS2X_L2_SWITCH=1 (default off: nothing is bound, nothing read or
// written). USA only; the Japanese build has a no-op install (l2_switch_jp.cpp).
namespace toa::l2_switch
{
    void install(PS2Runtime &runtime);
    // The panel's switch (sq-markers-070): takes effect at the start of the next battle, never during one.
    void setLive(bool on);
    [[nodiscard]] bool available(); // bound at start (false on a disc / build without it)
    // Once per video field on the EE thread (called from autosave's field hook): notes a frame outside battle, so the
    // next battle frame takes the panel's switch.
    void fieldTick(const uint8_t *rdram);
}
