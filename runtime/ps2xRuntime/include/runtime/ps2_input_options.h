#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace ps2_host_input
{
    constexpr uint32_t kInvertRightX = 1u;
    constexpr uint32_t kInvertRightY = 2u;

    struct MouseCameraInput
    {
        float x = 0.0f;
        float y = 0.0f;
        bool active = false;
    };

    void setRightStickInvertDefault(uint32_t axes);
    void setMouseCameraEnabled(bool enabled);
    void setMouseStickEnabled(bool enabled);
    [[nodiscard]] MouseCameraInput consumeMouseCameraInput();

    // Controller pad (0-based) settings when controls.ini has no [Pad<pad+1>] section: PCSX2's [PadN] keys in file
    // order, a key repeated once per binding. urban.exe writes controls.ini with them.
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> defaultPadSettings(uint32_t pad);

    // A game module's own presses on player 1's pad (the game's SkipIntro): called on every poll of that pad, from
    // the IOP's thread, with the field counter; returns PadButton bits to add (0: none). Not called while the in-game
    // menu has the input.
    using ButtonSource = uint16_t (*)(uint64_t fieldTick);
    void setButtonSource(ButtonSource source);

    // Player 1's buttons as the game will get them (cutscene-skip-1214): called on every poll of that pad, from the IOP's
    // thread, after every other source, with the PadButton bits the player presses now (keyboard, pads, the pad script,
    // the ButtonSource); returns the bits the game gets. Called while the in-game menu has the input too (with what the
    // game gets then), so a filter sees every poll. nullptr = none.
    using ButtonFilter = uint16_t (*)(uint16_t buttons);
    void setButtonFilter(ButtonFilter filter);

    // The settings panel's Controls page (controls-panel-1226). All of it on the window thread, between two sample()s.
    // Player 1's whole [Pad1] section from now on, as at a start with that section in the file (a missing key = not set).
    void setPlayerOneSettings(const std::vector<std::pair<std::string, std::string>> &settings);
    // The keys that are down (or were tapped since the last frame), by the names of the bindings ("Return", "K").
    [[nodiscard]] std::vector<std::string> heldKeys();
    // What is held on a controller, by the names of the bindings ("FaceSouth", "-LeftY", "+LeftTrigger").
    [[nodiscard]] std::vector<std::string> heldPadElements(int device);
    struct ConnectedPad
    {
        int device = 0; // SDL-<device>
        std::string name;
    };
    [[nodiscard]] std::vector<ConnectedPad> connectedPads();
    [[nodiscard]] bool windowFocused();
    // The fast-forward key's name as set; a binding that takes the key turns fast-forward's key off.
    [[nodiscard]] std::string fastForwardKeyName();
}
