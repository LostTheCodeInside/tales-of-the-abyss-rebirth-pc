#pragma once

#include <cstdint>
#include <string>
#include <vector>

// Host gamepads behind the "SDL-<n>/<element>" bindings of controls.ini (PCSX2's syntax). With SDL3 (the default)
// the numbers follow PCSX2: an Xbox controller keeps its XInput number, the others take the lowest free one, and the
// motors work. PS2X_SDL_INPUT=0 (controls.ini [InputSources] SDL = false) reads GLFW's gamepads instead (the raylib
// input of older versions: GLFW joystick n is SDL-<n>, no vibration). Everything here runs on the window thread.
union SDL_Event;

namespace ps2_host_gamepads
{
    constexpr int kMaxDevices = 16;

    // SDL3's SDL_GamepadButton / SDL_GamepadAxis numbering.
    enum Button
    {
        South,
        East,
        West,
        North,
        Back,
        Guide,
        Start,
        LeftStick,
        RightStick,
        LeftShoulder,
        RightShoulder,
        DPadUp,
        DPadDown,
        DPadLeft,
        DPadRight,
        Misc1,
        RightPaddle1,
        LeftPaddle1,
        RightPaddle2,
        LeftPaddle2,
        Touchpad,
        ButtonCount
    };

    enum Axis
    {
        LeftX,
        LeftY,
        RightX,
        RightY,
        LeftTrigger,
        RightTrigger,
        AxisCount
    };

    // Opens SDL on the first call, then handles controllers being plugged in and out.
    void update();

    // The SDL3 host window (n3 S2) owns the one SDL_PollEvent loop: setExternalPump(true) stops update() from draining
    // SDL's events itself (it still opens SDL and drives the vibration), and the window's pump hands every controller
    // event to handleSdlEvent. Main thread only, like update(). handleSdlEvent exists only in builds with SDL3.
    void setExternalPump(bool external);
    void handleSdlEvent(const SDL_Event &event);
    [[nodiscard]] bool connected(int device);
    // Zero when absent. SDL can replace a controller in the same slot between samples.
    [[nodiscard]] uint32_t connectionId(int device);
    [[nodiscard]] bool button(int device, Button button);
    // Sticks -1..1 (down and right positive), triggers 0..1.
    [[nodiscard]] float axis(int device, Axis axis);
    // An Xbox controller (SDL's xbox360 / xboxone type): button icons follow it (btn-icons-1123). Any thread.
    [[nodiscard]] bool isXbox(int device);
    // 0..1 each (large = low frequency motor); sent when it changes and refreshed while it runs.
    void setRumble(int device, float large, float small);

    struct DeviceInfo
    {
        int device = -1;
        std::string name;
    };
    [[nodiscard]] std::vector<DeviceInfo> devices();
}
