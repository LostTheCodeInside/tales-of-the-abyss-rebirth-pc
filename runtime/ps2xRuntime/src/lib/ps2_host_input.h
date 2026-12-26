#pragma once

#include "ps2x/iop/iop_pad.h"

#include <atomic>
#include <cstdint>

namespace ps2_host_input
{
    constexpr uint32_t kPadPorts = 2u;
    // Two controller ports, each with a multitap (PS2X_MULTITAP): up to 8 players.
    constexpr uint32_t kMaxPlayers = 8u;

    void setFieldCounter(const std::atomic<uint64_t> *counter);
    void sample();
    void releaseMouse();
    // The pad at a controller port and multitap slot (0 = A, the pad plugged straight in).
    [[nodiscard]] ps2x::iop::PadInputState padState(uint32_t port, uint32_t slot = 0u);
    // The motors the game set on that pad (any thread); played on the controllers of its LargeMotor/SmallMotor bindings.
    void setVibration(uint32_t port, uint32_t slot, uint8_t smallMotor, uint8_t largeMotor);
    // While blocked (the in-game menu is open) every pad stays plugged in but idle, so the game keeps running.
    void setBlocked(bool blocked);
    // The buttons PS2X_PAD_SCRIPT presses for player 1 now (0 without a script; the pad fifo left out):
    // the settings panel's SELECT + START hold sees a scripted play as a real pad.
    [[nodiscard]] uint16_t scriptedButtons();
    // Player 1's buttons at the last sample() as the bindings give them, also while blocked; no script. Window thread.
    [[nodiscard]] uint16_t hostButtons();
    // The settings panel closed: after a change of player 1's bindings the keys and mouse buttons of the bindings that are
    // down now are remembered; closeKeysHeld: one of them has not been let go yet. Window thread.
    void panelClosed();
    [[nodiscard]] bool closeKeysHeld();
}
