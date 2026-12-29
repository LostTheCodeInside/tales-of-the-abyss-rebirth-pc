#include "ps2_host_gamepads.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>

#if defined(PS2X_HAS_SDL3)
#include <SDL3/SDL.h>
#endif

namespace ps2_host_gamepads
{
    namespace
    {
        extern "C"
        {
            struct GlfwGamepadState
            {
                unsigned char buttons[15];
                float axes[6];
            };
            int glfwJoystickIsGamepad(int jid);
            int glfwGetGamepadState(int jid, GlfwGamepadState *state);
            const char *glfwGetGamepadName(int jid);
        }

        bool sdlRequested()
        {
            static const bool requested = []
            {
                const char *v = std::getenv("PS2X_SDL_INPUT");
                return !(v && (std::strcmp(v, "0") == 0 || std::strcmp(v, "false") == 0));
            }();
            return requested;
        }

        struct Motors
        {
            uint16_t large = 0u;
            uint16_t small = 0u;
            bool operator==(const Motors &) const = default;
        };

        struct Device
        {
#if defined(PS2X_HAS_SDL3)
            SDL_Gamepad *gamepad = nullptr;
            SDL_JoystickID id = 0;
#endif
            std::string name;
            Motors wanted;
            Motors sent;
            std::chrono::steady_clock::time_point sentAt;
        };

        std::array<Device, kMaxDevices> g_devices;
        bool g_sdl = false; // SDL is open and owns the devices; false = GLFW's gamepads
        [[maybe_unused]] bool g_externalPump = false; // the SDL3 window drains the events, passes controller ones on
        std::array<std::atomic<bool>, kMaxDevices> g_xbox{}; // SDL type xbox360 / xboxone, per slot

        // The GLFW gamepad button for each Button (-1: GLFW has no such button).
        constexpr std::array<int, ButtonCount> kGlfwButtons{0, 1, 2, 3, 6, 8, 7, 9, 10, 4, 5, 11, 13, 14, 12, -1, -1, -1, -1, -1, -1};

#if defined(PS2X_HAS_SDL3)
        static_assert(SDL_GAMEPAD_BUTTON_SOUTH == South && SDL_GAMEPAD_BUTTON_DPAD_RIGHT == DPadRight &&
                      SDL_GAMEPAD_BUTTON_TOUCHPAD == Touchpad && SDL_GAMEPAD_AXIS_RIGHT_TRIGGER == RightTrigger);

        // Like PCSX2's SDLInputSource: the player index SDL gives the controller (an Xbox controller's XInput number)
        // when it is free, else the lowest free number.
        void addGamepad(SDL_JoystickID id)
        {
            for (const Device &device : g_devices)
                if (device.gamepad && device.id == id)
                    return;
            SDL_Gamepad *gamepad = SDL_OpenGamepad(id);
            if (!gamepad)
            {
                std::cerr << "[input] could not open controller " << id << ": " << SDL_GetError() << std::endl;
                return;
            }
            int slot = SDL_GetGamepadPlayerIndex(gamepad);
            if (slot < 0 || slot >= kMaxDevices || g_devices[static_cast<size_t>(slot)].gamepad)
            {
                slot = -1;
                for (int i = 0; i < kMaxDevices && slot < 0; ++i)
                    if (!g_devices[static_cast<size_t>(i)].gamepad)
                        slot = i;
            }
            if (slot < 0)
            {
                SDL_CloseGamepad(gamepad);
                return;
            }
            Device &device = g_devices[static_cast<size_t>(slot)];
            device = Device{};
            device.gamepad = gamepad;
            device.id = id;
            const char *name = SDL_GetGamepadName(gamepad);
            device.name = name ? name : "Controller";
            // type, link and rumble once per connect: which pad SDL sees (xboxone, ps4, ...) and whether rumble can work
            const SDL_GamepadType padType = SDL_GetGamepadType(gamepad);
            g_xbox[static_cast<size_t>(slot)].store(padType == SDL_GAMEPAD_TYPE_XBOX360 || padType == SDL_GAMEPAD_TYPE_XBOXONE,
                                                    std::memory_order_relaxed);
            const char *type = SDL_GetGamepadStringForType(padType);
            const SDL_JoystickConnectionState link = SDL_GetGamepadConnectionState(gamepad);
            const SDL_PropertiesID props = SDL_GetGamepadProperties(gamepad);
            const bool rumble = props && SDL_GetBooleanProperty(props, SDL_PROP_GAMEPAD_CAP_RUMBLE_BOOLEAN, false);
            std::cerr << "[input] SDL-" << slot << ": " << device.name << " (type " << (type ? type : "unknown")
                      << ", " << (link == SDL_JOYSTICK_CONNECTION_WIRED ? "wired"
                                  : link == SDL_JOYSTICK_CONNECTION_WIRELESS ? "wireless" : "link unknown")
                      << ", rumble " << (rumble ? "yes" : "no") << ")" << std::endl;
        }

        void removeGamepad(SDL_JoystickID id)
        {
            for (size_t i = 0; i < g_devices.size(); ++i)
            {
                Device &device = g_devices[i];
                if (device.gamepad && device.id == id)
                {
                    std::cerr << "[input] SDL-" << i << " disconnected: " << device.name << std::endl;
                    SDL_CloseGamepad(device.gamepad);
                    device = Device{};
                    g_xbox[i].store(false, std::memory_order_relaxed);
                }
            }
        }

        // A controller SDL has no button layout for never becomes a gamepad and does nothing in the game: one line, so a report can say
        // which one it is. Wheels, flight sticks and the like are not opened for it (opening one resets its force feedback).
        void noteUnmapped(SDL_JoystickID id)
        {
            static int lines = 0; // a loose cable must not fill the log
            if (SDL_IsGamepad(id) || lines >= kMaxDevices)
                return;
            ++lines;
            const char *name = SDL_GetJoystickNameForID(id);
            const SDL_JoystickType type = SDL_GetJoystickTypeForID(id);
            char usb[16];
            std::snprintf(usb, sizeof(usb), "%04x:%04x", SDL_GetJoystickVendorForID(id), SDL_GetJoystickProductForID(id));
            std::string parts = "not a gamepad";
            if (type == SDL_JOYSTICK_TYPE_UNKNOWN || type == SDL_JOYSTICK_TYPE_GAMEPAD)
            {
                if (SDL_Joystick *joystick = SDL_OpenJoystick(id))
                {
                    parts = std::to_string(SDL_GetNumJoystickButtons(joystick)) + " buttons, " + std::to_string(SDL_GetNumJoystickAxes(joystick)) +
                            " axes, " + std::to_string(SDL_GetNumJoystickHats(joystick)) + " d-pads";
                    SDL_CloseJoystick(joystick);
                }
                else
                    parts = std::string("could not be opened: ") + SDL_GetError();
            }
            std::cerr << "[input] controller without a known button layout, not used: " << (name ? name : "no name") << " (USB " << usb << ", "
                      << parts << ")" << std::endl;
        }

        bool openSdl()
        {
            // SDL has no window of its own here (the window is raylib's), so it must read controllers in the
            // background; it must not take over Ctrl+C in the console either.
            SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
            SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
            if (!SDL_Init(SDL_INIT_GAMEPAD))
            {
                std::cerr << "[input] SDL could not start (" << SDL_GetError() << "); using GLFW's gamepads" << std::endl;
                return false;
            }
            std::cerr << "[input] controllers through SDL " << SDL_MAJOR_VERSION << "." << SDL_MINOR_VERSION << "."
                      << SDL_MICRO_VERSION << std::endl;
            return true;
        }

        void updateRumble()
        {
            constexpr auto kRefresh = std::chrono::milliseconds(500);
            constexpr uint32_t kDurationMs = 1000u; // stops by itself if the game stops sending
            const auto now = std::chrono::steady_clock::now();
            for (Device &device : g_devices)
            {
                if (!device.gamepad)
                    continue;
                const bool running = device.wanted.large != 0u || device.wanted.small != 0u;
                if (device.wanted == device.sent && !(running && now - device.sentAt >= kRefresh))
                    continue;
                SDL_RumbleGamepad(device.gamepad, device.wanted.large, device.wanted.small, running ? kDurationMs : 0u);
                device.sent = device.wanted;
                device.sentAt = now;
            }
        }
#endif

        void updateGlfwNames()
        {
            for (int i = 0; i < kMaxDevices; ++i)
            {
                Device &device = g_devices[static_cast<size_t>(i)];
                const bool present = glfwJoystickIsGamepad(i) != 0;
                if (present && device.name.empty())
                {
                    const char *name = glfwGetGamepadName(i);
                    device.name = name ? name : "Controller";
                    std::cerr << "[input] SDL-" << i << " (GLFW gamepad " << i << "): " << device.name << std::endl;
                }
                else if (!present && !device.name.empty())
                {
                    std::cerr << "[input] SDL-" << i << " disconnected: " << device.name << std::endl;
                    device.name.clear();
                }
            }
        }
    }

    namespace
    {
        void start()
        {
            static const bool started = []
            {
#if defined(PS2X_HAS_SDL3)
                // Under the SDL3 window there is no GLFW, so its gamepads would read nothing.
                if (!sdlRequested() && g_externalPump)
                    std::cerr << "[input] PS2X_SDL_INPUT=0 ignored: the SDL3 window has no GLFW gamepads" << std::endl;
                if (sdlRequested() || g_externalPump)
                    g_sdl = openSdl();
#else
                if (sdlRequested())
                    std::cerr << "[input] built without SDL3; using GLFW's gamepads" << std::endl;
#endif
                if (!g_sdl)
                    std::cerr << "[input] controllers through GLFW (no vibration)" << std::endl;
                return true;
            }();
            (void)started;
        }
    }

    void setExternalPump(bool external) { g_externalPump = external; }

#if defined(PS2X_HAS_SDL3)
    void handleSdlEvent(const SDL_Event &event)
    {
        start();
        if (!g_sdl)
            return;
        if (event.type == SDL_EVENT_GAMEPAD_ADDED)
            addGamepad(event.gdevice.which);
        else if (event.type == SDL_EVENT_GAMEPAD_REMOVED)
            removeGamepad(event.gdevice.which);
        else if (event.type == SDL_EVENT_JOYSTICK_ADDED)
            noteUnmapped(event.jdevice.which);
    }
#endif

    void update()
    {
        start();
#if defined(PS2X_HAS_SDL3)
        if (g_sdl)
        {
            if (!g_externalPump)
            {
                SDL_Event event;
                while (SDL_PollEvent(&event))
                    handleSdlEvent(event);
            }
            updateRumble();
            return;
        }
#endif
        static auto lastScan = std::chrono::steady_clock::time_point{};
        const auto now = std::chrono::steady_clock::now();
        if (now - lastScan >= std::chrono::seconds(1))
        {
            lastScan = now;
            updateGlfwNames();
        }
    }

    bool connected(int device)
    {
        if (device < 0 || device >= kMaxDevices)
            return false;
#if defined(PS2X_HAS_SDL3)
        if (g_sdl)
            return g_devices[static_cast<size_t>(device)].gamepad != nullptr;
#endif
        return glfwJoystickIsGamepad(device) != 0;
    }

    uint32_t connectionId(int device)
    {
        if (!connected(device))
            return 0;
#if defined(PS2X_HAS_SDL3)
        if (g_sdl)
            return g_devices[static_cast<size_t>(device)].id;
#endif
        return 1; // GLFW exposes only presence at the slot.
    }

    bool button(int device, Button button)
    {
        if (device < 0 || device >= kMaxDevices || button < 0 || button >= ButtonCount)
            return false;
#if defined(PS2X_HAS_SDL3)
        if (g_sdl)
        {
            SDL_Gamepad *gamepad = g_devices[static_cast<size_t>(device)].gamepad;
            return gamepad && SDL_GetGamepadButton(gamepad, static_cast<SDL_GamepadButton>(button));
        }
#endif
        const int glfw = kGlfwButtons[static_cast<size_t>(button)];
        GlfwGamepadState state{};
        return glfw >= 0 && glfwGetGamepadState(device, &state) && state.buttons[glfw] != 0u;
    }

    float axis(int device, Axis axis)
    {
        if (device < 0 || device >= kMaxDevices || axis < 0 || axis >= AxisCount)
            return 0.0f;
        const bool trigger = axis == LeftTrigger || axis == RightTrigger;
#if defined(PS2X_HAS_SDL3)
        if (g_sdl)
        {
            SDL_Gamepad *gamepad = g_devices[static_cast<size_t>(device)].gamepad;
            if (!gamepad)
                return 0.0f;
            const float value = static_cast<float>(SDL_GetGamepadAxis(gamepad, static_cast<SDL_GamepadAxis>(axis))) / 32767.0f;
            return std::clamp(value, trigger ? 0.0f : -1.0f, 1.0f);
        }
#endif
        GlfwGamepadState state{};
        if (!glfwGetGamepadState(device, &state))
            return 0.0f;
        const float value = state.axes[axis];
        return trigger ? std::clamp((value + 1.0f) * 0.5f, 0.0f, 1.0f) : std::clamp(value, -1.0f, 1.0f);
    }

    bool isXbox(int device)
    {
        return device >= 0 && device < kMaxDevices && g_xbox[static_cast<size_t>(device)].load(std::memory_order_relaxed);
    }

    void setRumble(int device, float large, float small)
    {
        if (device < 0 || device >= kMaxDevices)
            return;
        auto motor = [](float value)
        { return static_cast<uint16_t>(std::clamp(value, 0.0f, 1.0f) * 65535.0f + 0.5f); };
        g_devices[static_cast<size_t>(device)].wanted = {motor(large), motor(small)};
    }

    std::vector<DeviceInfo> devices()
    {
        std::vector<DeviceInfo> list;
        for (int i = 0; i < kMaxDevices; ++i)
            if (connected(i))
                list.push_back({i, g_devices[static_cast<size_t>(i)].name});
        return list;
    }
}
