// The first gamepad for the launcher's page: WebKitGTK is often built without the Gamepad API. SDL3 reads it, the library that lies next
// to the launcher for the game, loaded when it is first needed and not linked: without it the launcher runs as before, only without
// a pad. It is closed while the game runs, and SDL's own HID drivers stay off (evdev only), so the game always finds the pad free.
#pragma once

#include <dlfcn.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>

namespace toa
{
    struct PadState
    {
        bool connected = false;
        std::string id;           // as the browsers write it: "Name (STANDARD GAMEPAD Vendor: 054c Product: 09cc)"
        std::uint32_t buttons = 0; // bit n = button n of the Gamepad API's standard mapping
        int axes[4] = {};          // left x, y, right x, y in steps of 1/8 (the page asks for more than half)
        bool operator==(const PadState &) const = default;
    };

    class Pad
    {
    public:
        // One look; opens SDL and the pad when needed. Without the library or a pad: not connected.
        PadState read(const std::string &folder)
        {
            if (!start(folder))
                return {};
            f.update();
            if (pad && !f.connected(pad))
            {
                f.close(pad);
                pad = nullptr;
            }
            if (!pad)
                open();
            if (!pad)
                return {};
            PadState now;
            now.connected = true;
            now.id = id;
            // the standard mapping's order, as SDL_GamepadButton; the triggers (6, 7) are axes
            static constexpr int kButtons[17] = {0, 1, 2, 3, 9, 10, -1, -1, 4, 6, 7, 8, 11, 12, 13, 14, 5};
            for (int i = 0; i < 17; ++i)
                if (kButtons[i] >= 0 ? f.button(pad, kButtons[i]) : f.axis(pad, i - 2) > 16383) // 6 -> axis 4, 7 -> axis 5
                    now.buttons |= 1u << i;
            for (int i = 0; i < 4; ++i)
                now.axes[i] = std::clamp(f.axis(pad, i) / 4096, -8, 8);
            return now;
        }

        void stop()
        {
            if (!running)
                return;
            if (pad)
                f.close(pad);
            pad = nullptr;
            f.quit(kGamepad);
            running = false;
        }

        bool usable() const { return !failed; }

    private:
        static constexpr std::uint32_t kGamepad = 0x2000; // SDL_INIT_GAMEPAD
        struct Functions // SDL3's stable interface
        {
            bool (*hint)(const char *, const char *);
            bool (*init)(std::uint32_t);
            void (*quit)(std::uint32_t);
            void (*events)(bool);
            void (*joystickEvents)(bool);
            void (*update)();
            std::uint32_t *(*list)(int *);
            void (*free)(void *);
            void *(*open)(std::uint32_t);
            void (*close)(void *);
            bool (*connected)(void *);
            const char *(*name)(void *);
            std::uint16_t (*vendor)(void *);
            std::uint16_t (*product)(void *);
            bool (*button)(void *, int);
            std::int16_t (*axis)(void *, int);
            const char *(*error)();
        } f{};
        void *library = nullptr, *pad = nullptr;
        std::string id;
        bool running = false, failed = false;

        bool give(const std::string &why)
        {
            std::fprintf(stderr, "toa_launcher: no gamepad here: %s\n", why.c_str());
            failed = true;
            return false;
        }

        template <class T> bool find(T &target, const char *name)
        {
            target = reinterpret_cast<T>(dlsym(library, name));
            return target != nullptr;
        }

        bool start(const std::string &folder)
        {
            if (running || failed)
                return running;
            if (!library)
            {
                library = dlopen((folder + "/libSDL3.so.0").c_str(), RTLD_NOW | RTLD_LOCAL);
                if (!library)
                {
                    const char *why = dlerror();
                    return give(why ? why : "libSDL3.so.0 could not be loaded");
                }
                if (!(find(f.hint, "SDL_SetHint") && find(f.init, "SDL_InitSubSystem") && find(f.quit, "SDL_QuitSubSystem") &&
                      find(f.events, "SDL_SetGamepadEventsEnabled") && find(f.joystickEvents, "SDL_SetJoystickEventsEnabled") &&
                      find(f.update, "SDL_UpdateGamepads") && find(f.list, "SDL_GetGamepads") && find(f.free, "SDL_free") &&
                      find(f.open, "SDL_OpenGamepad") && find(f.close, "SDL_CloseGamepad") && find(f.connected, "SDL_GamepadConnected") &&
                      find(f.name, "SDL_GetGamepadName") && find(f.vendor, "SDL_GetGamepadVendor") && find(f.product, "SDL_GetGamepadProduct") &&
                      find(f.button, "SDL_GetGamepadButton") && find(f.axis, "SDL_GetGamepadAxis") && find(f.error, "SDL_GetError")))
                    return give("libSDL3.so.0 lacks a function");
                f.hint("SDL_NO_SIGNAL_HANDLERS", "1");              // SIGTERM stays the launcher's
                f.hint("SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS", "1"); // SDL has no window here; the launcher asks only while its own is in front
                f.hint("SDL_JOYSTICK_HIDAPI", "0");
            }
            if (!f.init(kGamepad))
                return give(f.error());
            f.events(false); // only read, no event queue to fill
            f.joystickEvents(false);
            return running = true;
        }

        void open()
        {
            int count = 0;
            std::uint32_t *ids = f.list(&count);
            for (int i = 0; ids && i < count && !pad; ++i)
                pad = f.open(ids[i]);
            f.free(ids);
            if (!pad)
                return;
            const char *name = f.name(pad);
            char code[64];
            std::snprintf(code, sizeof(code), " (STANDARD GAMEPAD Vendor: %04x Product: %04x)", f.vendor(pad), f.product(pad));
            id = std::string(name ? name : "Gamepad").substr(0, 120) + code;
        }
    };
}
