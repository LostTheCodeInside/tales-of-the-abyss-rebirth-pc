// SDL3 backend of the host seam (n3 S2, PS2X_HOST_WINDOW=sdl3): an SDL3 window as the parent of PCSX2's GS child
// window or the native renderer's present surface, with keyboard and mouse from SDL's events. Empty without SDL3
// (PS2X_HAS_SDL3); hostBackendSelect picks it only when PCSX2's GS or the native renderer presents, so this window
// draws nothing itself: its hostLegacy* frame is the game's ImGui layer when one is registered and armed
// (ps2_host_ui.h, drawn by the native renderer's overlay pass), else a stub.
//
// - One SDL_PollEvent loop (windowPollEvents, main thread) drains every event; the controller ones go on to
//   ps2_host_gamepads::handleSdlEvent (its own loop is off: setExternalPump).
// - Keys are SDL scancodes (the physical key, as raylib's GLFW keys); a key repeat is not a press.
// - Key and button state is atomic: Pad.cpp reads hostKeyDown on the EE thread.
// - No OpenGL, no audio: SDL_Init(VIDEO | EVENTS); the controllers' SDL_INIT_GAMEPAD stays ps2_host_gamepads'.
#include "ps2_host_backend_ops.h"

#if defined(PS2X_HAS_SDL3) && !defined(PLATFORM_VITA)

#include "ps2_host_gamepads.h"
#include "ps2_host_ui.h"
#include "runtime/ps2_fast_forward.h"

#include <SDL3/SDL.h>

#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <iostream>

namespace
{
    constexpr std::array<SDL_Scancode, static_cast<size_t>(HostKey::Count)> kSdlKeys = {
        SDL_SCANCODE_UNKNOWN,
        SDL_SCANCODE_A, SDL_SCANCODE_B, SDL_SCANCODE_C, SDL_SCANCODE_D, SDL_SCANCODE_E, SDL_SCANCODE_F, SDL_SCANCODE_G,
        SDL_SCANCODE_H, SDL_SCANCODE_I, SDL_SCANCODE_J, SDL_SCANCODE_K, SDL_SCANCODE_L, SDL_SCANCODE_M, SDL_SCANCODE_N,
        SDL_SCANCODE_O, SDL_SCANCODE_P, SDL_SCANCODE_Q, SDL_SCANCODE_R, SDL_SCANCODE_S, SDL_SCANCODE_T, SDL_SCANCODE_U,
        SDL_SCANCODE_V, SDL_SCANCODE_W, SDL_SCANCODE_X, SDL_SCANCODE_Y, SDL_SCANCODE_Z,
        SDL_SCANCODE_0, SDL_SCANCODE_1, SDL_SCANCODE_2, SDL_SCANCODE_3, SDL_SCANCODE_4, SDL_SCANCODE_5, SDL_SCANCODE_6,
        SDL_SCANCODE_7, SDL_SCANCODE_8, SDL_SCANCODE_9,
        SDL_SCANCODE_F1, SDL_SCANCODE_F2, SDL_SCANCODE_F3, SDL_SCANCODE_F4, SDL_SCANCODE_F5, SDL_SCANCODE_F6,
        SDL_SCANCODE_F7, SDL_SCANCODE_F8, SDL_SCANCODE_F9, SDL_SCANCODE_F10, SDL_SCANCODE_F11, SDL_SCANCODE_F12,
        SDL_SCANCODE_KP_0, SDL_SCANCODE_KP_1, SDL_SCANCODE_KP_2, SDL_SCANCODE_KP_3, SDL_SCANCODE_KP_4,
        SDL_SCANCODE_KP_5, SDL_SCANCODE_KP_6, SDL_SCANCODE_KP_7, SDL_SCANCODE_KP_8, SDL_SCANCODE_KP_9,
        SDL_SCANCODE_ESCAPE, SDL_SCANCODE_TAB, SDL_SCANCODE_BACKSPACE, SDL_SCANCODE_RETURN, SDL_SCANCODE_KP_ENTER,
        SDL_SCANCODE_INSERT, SDL_SCANCODE_DELETE, SDL_SCANCODE_PAUSE, SDL_SCANCODE_HOME, SDL_SCANCODE_END,
        SDL_SCANCODE_LEFT, SDL_SCANCODE_UP, SDL_SCANCODE_RIGHT, SDL_SCANCODE_DOWN, SDL_SCANCODE_PAGEUP,
        SDL_SCANCODE_PAGEDOWN, SDL_SCANCODE_CAPSLOCK, SDL_SCANCODE_SPACE,
        SDL_SCANCODE_COMMA, SDL_SCANCODE_MINUS, SDL_SCANCODE_PERIOD, SDL_SCANCODE_SLASH, SDL_SCANCODE_SEMICOLON,
        SDL_SCANCODE_EQUALS, SDL_SCANCODE_LEFTBRACKET, SDL_SCANCODE_BACKSLASH, SDL_SCANCODE_RIGHTBRACKET,
        SDL_SCANCODE_APOSTROPHE, SDL_SCANCODE_GRAVE,
        SDL_SCANCODE_LSHIFT, SDL_SCANCODE_RSHIFT, SDL_SCANCODE_LCTRL, SDL_SCANCODE_RCTRL, SDL_SCANCODE_LALT,
        SDL_SCANCODE_RALT,
        SDL_SCANCODE_NUMLOCKCLEAR, SDL_SCANCODE_SCROLLLOCK, SDL_SCANCODE_PRINTSCREEN, SDL_SCANCODE_APPLICATION,
    };
    static_assert(kSdlKeys[static_cast<size_t>(HostKey::Menu)] == SDL_SCANCODE_APPLICATION, "HostKey table out of step");
    static_assert(kSdlKeys[static_cast<size_t>(HostKey::Z)] == SDL_SCANCODE_Z, "HostKey table out of step");
    static_assert(kSdlKeys[static_cast<size_t>(HostKey::Zero)] == SDL_SCANCODE_0, "HostKey table out of step");
    static_assert(kSdlKeys[static_cast<size_t>(HostKey::F12)] == SDL_SCANCODE_F12, "HostKey table out of step");
    static_assert(kSdlKeys[static_cast<size_t>(HostKey::Kp9)] == SDL_SCANCODE_KP_9, "HostKey table out of step");
    static_assert(kSdlKeys[static_cast<size_t>(HostKey::Grave)] == SDL_SCANCODE_GRAVE, "HostKey table out of step");

    // SDL scancode -> HostKey, built once from kSdlKeys.
    const std::array<HostKey, SDL_SCANCODE_COUNT> kHostKeys = []
    {
        std::array<HostKey, SDL_SCANCODE_COUNT> keys{};
        keys.fill(HostKey::Unknown);
        for (size_t i = 1; i < kSdlKeys.size(); ++i)
            keys[static_cast<size_t>(kSdlKeys[i])] = static_cast<HostKey>(i);
        return keys;
    }();

    constexpr size_t kKeyCount = static_cast<size_t>(HostKey::Count);
    constexpr size_t kButtonCount = 3u;

    SDL_Window *g_window = nullptr;
#if defined(__APPLE__)
    // macOS: the window's Metal view (SDL_Metal_CreateView), made on the main thread at the first sdlWindowNative; its
    // CAMetalLayer is what a Vulkan renderer presents on (VK_EXT_metal_surface through MoltenVK).
    SDL_MetalView g_metalView = nullptr;
#endif
    // The window's pixel size and minimized flag for other threads (the native renderer's present on the GS thread,
    // n3 S4): stored by the pump on the main thread, which owns the SDL window.
    std::atomic<uint64_t> g_areaPixels{0}; // publish both dimensions together across a dock change
    std::atomic<bool> g_areaMinimized{false};
    std::atomic<float> g_areaRefresh{0.0f}; // the window's display, Hz (0 = unknown); hostDisplayRefreshHz
    uint64_t g_refreshAt = 0u;              // SDL_GetTicksNS of the last display query (0 = none; main thread)

    void storePresentArea()
    {
        int width = 0;
        int height = 0;
        bool minimized = false;
        float refresh = 0.0f;
        if (!g_window)
            g_refreshAt = 0u;
        if (g_window)
        {
            SDL_GetWindowSizeInPixels(g_window, &width, &height);
            minimized = (SDL_GetWindowFlags(g_window) & SDL_WINDOW_MINIMIZED) != 0u;
            // The mode in use on the window's display, asked once a second (the pump runs every field): it follows the
            // window to another monitor and a mode change within that second.
            const uint64_t now = SDL_GetTicksNS();
            refresh = g_areaRefresh.load(std::memory_order_relaxed);
            if (g_refreshAt == 0u || now - g_refreshAt >= 1000000000ull)
            {
                g_refreshAt = now != 0u ? now : 1u;
                const SDL_DisplayMode *mode = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(g_window));
                refresh = mode ? mode->refresh_rate : 0.0f;
            }
        }
        g_areaRefresh.store(refresh, std::memory_order_relaxed);
        g_areaPixels.store((uint64_t(width) << 32) | uint32_t(height), std::memory_order_relaxed);
        g_areaMinimized.store(minimized, std::memory_order_release);
    }
    std::atomic<bool> g_ready{false};
    bool g_shouldClose = false;

    // Written by the pump (main thread); keyDown is also read on the EE thread. Relaxed: single values, no ordering.
    std::array<std::atomic<uint8_t>, kKeyCount> g_keyDown{};
    std::array<std::atomic<uint8_t>, kKeyCount> g_keyPressed{};
    std::array<std::atomic<uint8_t>, kButtonCount> g_mouseDown{};
    std::array<std::atomic<uint8_t>, kButtonCount> g_mousePressed{};
    HostVec2 g_mousePosition{};
    HostVec2 g_mouseDelta{};
    HostVec2 g_wheel{};
    bool g_mouseActive = false; // a movement or a mouse button since the last sdlCursorFacts
    uint64_t g_lastPump = 0u; // SDL_GetTicksNS of the last pump
    float g_frameTime = 0.0f;

    void logOnce(std::atomic<bool> &flag, const char *text)
    {
        if (!flag.exchange(true, std::memory_order_relaxed))
            std::cerr << "[host-window] sdl3: " << text << std::endl;
    }

    size_t keyIndex(HostKey key)
    {
        const size_t index = static_cast<size_t>(key);
        return index < kKeyCount ? index : 0u;
    }

    int buttonIndex(uint8_t sdlButton)
    {
        switch (sdlButton)
        {
        case SDL_BUTTON_LEFT:
            return static_cast<int>(HostMouseButton::Left);
        case SDL_BUTTON_RIGHT:
            return static_cast<int>(HostMouseButton::Right);
        case SDL_BUTTON_MIDDLE:
            return static_cast<int>(HostMouseButton::Middle);
        default:
            return -1;
        }
    }

    void clearInput()
    {
        for (auto &key : g_keyDown)
            key.store(0u, std::memory_order_relaxed);
        for (auto &key : g_keyPressed)
            key.store(0u, std::memory_order_relaxed);
        for (auto &button : g_mouseDown)
            button.store(0u, std::memory_order_relaxed);
        for (auto &button : g_mousePressed)
            button.store(0u, std::memory_order_relaxed);
        g_mousePosition = g_mouseDelta = g_wheel = {};
        g_mouseActive = false;
    }

    bool sdlWindowOpen(const HostWindowConfig &config)
    {
        if (g_window)
            return true;
        // Set before SDL_Init: X11 on Linux (raylib's GLFW was X11 too; PCSX2's GS child is an X11 window), the posted
        // WM_KEYDOWN of the test tools must still reach us (no raw keyboard), no SIGINT/SIGTERM takeover, the screensaver
        // left to ps2xHostKeepDisplayAwake, and no compositor bypass (GLFW sets none; the child is composited on top).
#if defined(__linux__)
        SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "x11");
        SDL_SetHint(SDL_HINT_VIDEO_X11_NET_WM_BYPASS_COMPOSITOR, "0");
#endif
        SDL_SetHint(SDL_HINT_WINDOWS_RAW_KEYBOARD, "0");
        SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
        SDL_SetHint(SDL_HINT_VIDEO_ALLOW_SCREENSAVER, "1");
        // The window must not stop the controllers when it loses the focus (ps2_host_gamepads sets it too).
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
        if (!SDL_InitSubSystem(SDL_INIT_VIDEO | SDL_INIT_EVENTS))
        {
            std::cerr << "[host-window] sdl3: SDL video did not start: " << SDL_GetError()
                      << " (Linux needs an X11 display; PS2X_HOST_WINDOW=raylib avoids SDL's window)" << std::endl;
            return false;
        }
        SDL_WindowFlags flags = 0u;
        if (config.startBorderless)
            flags |= SDL_WINDOW_FULLSCREEN | SDL_WINDOW_HIGH_PIXEL_DENSITY;
        if (config.resizable)
            flags |= SDL_WINDOW_RESIZABLE;
#if defined(__APPLE__)
        flags |= SDL_WINDOW_METAL; // a Metal view (CAMetalLayer) for the native renderer, no OpenGL
#endif
        g_window = SDL_CreateWindow(config.title, config.width, config.height, flags);
        if (!g_window)
        {
            std::cerr << "[host-window] sdl3: SDL_CreateWindow failed: " << SDL_GetError() << std::endl;
            SDL_QuitSubSystem(SDL_INIT_VIDEO | SDL_INIT_EVENTS);
            return false;
        }
        // config.alwaysRun: nothing pauses this pump while minimized. config.vsync: PCSX2's child owns its swap chain.
        clearInput();
        g_shouldClose = false;
        if (config.startBorderless)
            SDL_SyncWindow(g_window); // finish the X11 transition before the first swapchain
        g_lastPump = SDL_GetTicksNS();
        g_frameTime = 0.0f;
        ps2_host_gamepads::setExternalPump(true);
        storePresentArea();
        g_ready.store(true, std::memory_order_release);
        return true;
    }

    void sdlWindowClose()
    {
        if (!g_window)
            return;
        g_ready.store(false, std::memory_order_release);
        ps2_host_gamepads::setExternalPump(false);
        SDL_SetWindowRelativeMouseMode(g_window, false);
        hostUiArm(false);
        if (const HostUiHooks *ui = hostUiRegisteredHooks())
            ui->windowClosing();
#if defined(__APPLE__)
        if (g_metalView)
        {
            SDL_Metal_DestroyView(g_metalView); // the renderer dropped its surface before (DetachPresentWindow)
            g_metalView = nullptr;
        }
#endif
        SDL_DestroyWindow(g_window);
        g_window = nullptr;
        storePresentArea();
        // No SDL_Quit: ps2_host_gamepads' SDL_INIT_GAMEPAD stays open (SDL counts each subsystem's users).
        SDL_QuitSubSystem(SDL_INIT_VIDEO | SDL_INIT_EVENTS);
        clearInput();
    }

    bool sdlWindowReady() { return g_ready.load(std::memory_order_acquire); }
    bool sdlWindowShouldClose() { return g_shouldClose; }

    // SDL reports the mouse in window coordinates; the window size (sdlWindowWidth) and the menu are in pixels.
    HostVec2 toPixels(float x, float y)
    {
        const float density = g_window ? SDL_GetWindowPixelDensity(g_window) : 1.0f;
        return density > 0.0f ? HostVec2{x * density, y * density} : HostVec2{x, y};
    }

    void sdlWindowPollEvents()
    {
        if (!g_window)
            return;
        const uint64_t now = SDL_GetTicksNS();
        g_frameTime = static_cast<float>(static_cast<double>(now - g_lastPump) * 1e-9);
        g_lastPump = now;
        for (auto &key : g_keyPressed)
            key.store(0u, std::memory_order_relaxed);
        for (auto &button : g_mousePressed)
            button.store(0u, std::memory_order_relaxed);
        g_mouseDelta = {};
        g_wheel = {};

        // n3 S5b: while the ImGui layer (ps2_host_ui.h) wants the keyboard or the mouse, the game gets no press and no
        // motion of it; the F-keys and every release still reach it (no stuck key once the layer lets go).
        const HostUiHooks *ui = hostUiHooks();
        const bool uiKeyboard = ui && ui->wantKeyboard();
        const bool uiMouse = ui && ui->wantMouse();
        SDL_Event event;
        while (SDL_PollEvent(&event))
        {
            if (ui)
                ui->event(&event);
            switch (event.type)
            {
            case SDL_EVENT_KEY_DOWN:
            case SDL_EVENT_KEY_UP:
            {
                if (event.key.scancode <= SDL_SCANCODE_UNKNOWN || event.key.scancode >= SDL_SCANCODE_COUNT)
                    break;
                const HostKey key = kHostKeys[static_cast<size_t>(event.key.scancode)];
                if (key == HostKey::Unknown)
                    break;
                const size_t index = static_cast<size_t>(key);
                const bool functionKey = key >= HostKey::F1 && key <= HostKey::F12;
                if (event.type == SDL_EVENT_KEY_DOWN && uiKeyboard && !functionKey)
                    break;
                if (event.type == SDL_EVENT_KEY_DOWN)
                {
                    if (!event.key.repeat && !g_keyDown[index].load(std::memory_order_relaxed))
                        g_keyPressed[index].store(1u, std::memory_order_relaxed);
                    g_keyDown[index].store(1u, std::memory_order_relaxed);
                }
                else
                    g_keyDown[index].store(0u, std::memory_order_relaxed);
                break;
            }
            case SDL_EVENT_MOUSE_MOTION:
                g_mousePosition = toPixels(event.motion.x, event.motion.y);
                if (event.motion.xrel != 0.0f || event.motion.yrel != 0.0f)
                    g_mouseActive = true;
                if (uiMouse)
                    break;
                g_mouseDelta.x += event.motion.xrel;
                g_mouseDelta.y += event.motion.yrel;
                break;
            case SDL_EVENT_MOUSE_BUTTON_DOWN:
            case SDL_EVENT_MOUSE_BUTTON_UP:
            {
                g_mouseActive = true;
                const int index = buttonIndex(event.button.button);
                if (index < 0)
                    break;
                const bool down = event.type == SDL_EVENT_MOUSE_BUTTON_DOWN;
                if (down && uiMouse)
                    break;
                if (down && !g_mouseDown[static_cast<size_t>(index)].load(std::memory_order_relaxed))
                    g_mousePressed[static_cast<size_t>(index)].store(1u, std::memory_order_relaxed);
                g_mouseDown[static_cast<size_t>(index)].store(down ? 1u : 0u, std::memory_order_relaxed);
                g_mousePosition = toPixels(event.button.x, event.button.y);
                break;
            }
            case SDL_EVENT_MOUSE_WHEEL:
            {
                if (uiMouse)
                    break;
                const float sign = event.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -1.0f : 1.0f;
                g_wheel.x += sign * event.wheel.x;
                g_wheel.y += sign * event.wheel.y;
                break;
            }
            case SDL_EVENT_DISPLAY_DESKTOP_MODE_CHANGED:
                // The same display can change size in place when docking. Refresh the desktop
                // target, then let storePresentArea follow the drawable, including late resizes.
                if (event.display.displayID == SDL_GetDisplayForWindow(g_window) &&
                    (SDL_GetWindowFlags(g_window) & SDL_WINDOW_FULLSCREEN) && !SDL_GetWindowFullscreenMode(g_window))
                    SDL_SetWindowFullscreenMode(g_window, nullptr);
                break;
            case SDL_EVENT_WINDOW_FOCUS_LOST:
                // As GLFW: every held key and button is released once (no stuck key after Alt+Tab). Keys posted to
                // the unfocused window later (the test tools' F-keys) still arrive; fast-forward checks the focus.
                ps2x::ff::cancelToggle();
                for (auto &key : g_keyDown)
                    key.store(0u, std::memory_order_relaxed);
                for (auto &button : g_mouseDown)
                    button.store(0u, std::memory_order_relaxed);
                break;
            case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
            case SDL_EVENT_QUIT:
                g_shouldClose = true;
                break;
            case SDL_EVENT_GAMEPAD_ADDED:
            case SDL_EVENT_GAMEPAD_REMOVED:
            case SDL_EVENT_GAMEPAD_REMAPPED:
            case SDL_EVENT_JOYSTICK_ADDED:
                ps2_host_gamepads::handleSdlEvent(event);
                break;
            default:
                break;
            }
        }
        storePresentArea();
    }

    bool hasFlag(SDL_WindowFlags flag) { return g_window && (SDL_GetWindowFlags(g_window) & flag) != 0u; }
    bool sdlWindowMinimized() { return hasFlag(SDL_WINDOW_MINIMIZED); }
    bool sdlWindowMaximized() { return hasFlag(SDL_WINDOW_MAXIMIZED); }
    bool sdlWindowFocused() { return hasFlag(SDL_WINDOW_INPUT_FOCUS); }

    void sdlWindowMaximize()
    {
        if (g_window)
            SDL_MaximizeWindow(g_window);
    }

    bool sdlWindowBorderless() { return hasFlag(SDL_WINDOW_FULLSCREEN); }

    void sdlWindowToggleBorderless()
    {
        if (!g_window)
            return;
        const bool on = !sdlWindowBorderless();
        // NULL mode: desktop full screen (borderless, the desktop's resolution) on the window's display.
        if (on && !SDL_SetWindowFullscreenMode(g_window, nullptr))
            std::cerr << "[host-window] sdl3: SDL_SetWindowFullscreenMode failed: " << SDL_GetError() << std::endl;
        if (!SDL_SetWindowFullscreen(g_window, on))
        {
            std::cerr << "[host-window] sdl3: SDL_SetWindowFullscreen(" << on << ") failed: " << SDL_GetError()
                      << std::endl;
            return;
        }
        SDL_SyncWindow(g_window);
        storePresentArea();
    }

    int sdlWindowWidth()
    {
        int width = 0;
        int height = 0;
        if (g_window)
            SDL_GetWindowSizeInPixels(g_window, &width, &height);
        return width;
    }

    int sdlWindowHeight()
    {
        int width = 0;
        int height = 0;
        if (g_window)
            SDL_GetWindowSizeInPixels(g_window, &width, &height);
        return height;
    }

    // SDL 3.4 keeps one image (it converts the surface and drops alternates), and scales it for the title bar, the taskbar
    // and Alt+Tab (on Windows it sends it as both WM_SETICON icons): the smallest image of at least 64 px, else the largest.
    bool sdlSetWindowIcon(const HostIconImage *images, int count)
    {
        constexpr int kWanted = 64;
        const HostIconImage *pick = nullptr;
        for (int i = 0; g_window && images && i < count; ++i)
        {
            const HostIconImage &image = images[i];
            if (image.size < 1 || !image.rgba)
                continue;
            const bool better = !pick || (image.size >= kWanted ? (pick->size < kWanted || image.size < pick->size)
                                                                 : (pick->size < kWanted && image.size > pick->size));
            if (better)
                pick = &image;
        }
        if (!pick)
            return false;
        SDL_Surface *surface = SDL_CreateSurfaceFrom(pick->size, pick->size, SDL_PIXELFORMAT_RGBA32,
                                                     const_cast<uint8_t *>(pick->rgba), pick->size * 4);
        const bool set = surface && SDL_SetWindowIcon(g_window, surface);
        if (!set)
            std::cerr << "[host-window] sdl3: the window icon was not set: " << SDL_GetError() << std::endl;
        SDL_DestroySurface(surface);
        return set;
    }

    HostNativeWindow sdlWindowNative()
    {
        HostNativeWindow native{};
        if (!g_window)
            return native;
        const SDL_PropertiesID props = SDL_GetWindowProperties(g_window);
#if defined(_WIN32)
        if (void *hwnd = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr))
        {
            native.kind = HostNativeWindow::Kind::Win32;
            native.window = reinterpret_cast<uintptr_t>(hwnd);
        }
#elif defined(__APPLE__)
        if (void *window = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, nullptr))
        {
            native.kind = HostNativeWindow::Kind::Cocoa;
            native.window = reinterpret_cast<uintptr_t>(window);
            // The Metal layer, made once on this (the main) thread; no layer leaves display 0 (no Vulkan present).
            if (!g_metalView)
            {
                g_metalView = SDL_Metal_CreateView(g_window);
                if (!g_metalView)
                    std::cerr << "[host-window] sdl3: SDL_Metal_CreateView failed: " << SDL_GetError() << std::endl;
            }
            if (g_metalView)
                native.display = reinterpret_cast<uintptr_t>(SDL_Metal_GetLayer(g_metalView));
        }
#elif defined(__linux__)
        const Sint64 window = SDL_GetNumberProperty(props, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0);
        void *display = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr);
        if (window != 0 && display)
        {
            native.kind = HostNativeWindow::Kind::X11;
            native.window = static_cast<uint64_t>(window);
            native.display = reinterpret_cast<uintptr_t>(display);
        }
#endif
        if (native.kind == HostNativeWindow::Kind::Unknown)
        {
            static std::atomic<bool> logged{false};
            logOnce(logged, "the window has no native handle PCSX2's GS can use (SDL video driver: not X11/Win32?); "
                            "no image. PS2X_HOST_WINDOW=raylib shows the game");
        }
        return native;
    }

    void sdlSetTargetFps(int) {} // raylib's limiter only ran in EndDrawing, which PCSX2's GS path never calls
    void sdlWaitSeconds(double seconds)
    {
        if (seconds > 0.0)
            SDL_DelayPrecise(static_cast<Uint64>(seconds * 1e9));
    }
    float sdlFrameTime() { return g_frameTime; }

    bool sdlKeyDown(HostKey key) { return g_keyDown[keyIndex(key)].load(std::memory_order_relaxed) != 0u; }
    bool sdlKeyPressed(HostKey key) { return g_keyPressed[keyIndex(key)].load(std::memory_order_relaxed) != 0u; }

    bool sdlMouseDown(HostMouseButton button)
    {
        const size_t index = static_cast<size_t>(button);
        return index < kButtonCount && g_mouseDown[index].load(std::memory_order_relaxed) != 0u;
    }

    bool sdlMousePressed(HostMouseButton button)
    {
        const size_t index = static_cast<size_t>(button);
        return index < kButtonCount && g_mousePressed[index].load(std::memory_order_relaxed) != 0u;
    }

    HostVec2 sdlMouseDelta() { return g_mouseDelta; }
    HostVec2 sdlMousePosition() { return g_mousePosition; }
    // As raylib's GetMouseWheelMove: the larger of the two axes.
    float sdlMouseWheel() { return std::fabs(g_wheel.x) > std::fabs(g_wheel.y) ? g_wheel.x : g_wheel.y; }

    void sdlCursorEnable()
    {
        if (g_window)
            SDL_SetWindowRelativeMouseMode(g_window, false);
    }

    void sdlCursorDisable()
    {
        if (g_window)
            SDL_SetWindowRelativeMouseMode(g_window, true);
    }

    HostCursorFacts sdlCursorFacts()
    {
        HostCursorFacts facts;
        facts.active = g_mouseActive;
        g_mouseActive = false;
        facts.over = g_window && SDL_GetMouseFocus() == g_window;
        facts.captured = g_window && SDL_GetWindowRelativeMouseMode(g_window);
        return facts;
    }

    void sdlCursorShow(bool shown)
    {
        if (shown)
            SDL_ShowCursor();
        else
            SDL_HideCursor();
    }

    // The legacy present needs raylib's OpenGL window. Under SDL3 the frame, the rectangles and the texts are the ImGui
    // layer's when the game registered one (ps2_host_ui.h; the native renderer draws them on its present). Otherwise,
    // and for the read-back image, it draws nothing and says so once; the end of the frame still pumps the events, as
    // raylib's EndDrawing did.
    std::atomic<bool> g_legacyLogged{false};
    void legacyNote()
    {
        logOnce(g_legacyLogged, "this window cannot draw the read-back image or the overlays (PCSX2's GS child is not "
                                "open); PS2X_HOST_WINDOW=raylib shows them");
    }

    void sdlLegacyUploadFrame(HostLegacyTexture &, const uint8_t *, uint32_t, uint32_t) { legacyNote(); }
    void sdlLegacyUnloadTexture(HostLegacyTexture &tex) { tex = {}; }
    void sdlLegacyBeginFrame()
    {
        if (const HostUiHooks *ui = hostUiHooks())
            ui->beginFrame();
        else
            legacyNote();
    }
    void sdlLegacyEndFrame()
    {
        if (const HostUiHooks *ui = hostUiHooks())
            ui->endFrame();
        else
            legacyNote();
        sdlWindowPollEvents();
    }
    void sdlLegacyDrawTexture(const HostLegacyTexture &, float, float, float, float, float, float) { legacyNote(); }
    int sdlLegacyMeasureText(const char *text, int fontSize)
    {
        const HostUiHooks *ui = hostUiHooks();
        return ui ? ui->measureText(text, fontSize) : 0;
    }
    void sdlLegacyDrawRect(int x, int y, int width, int height, HostColor color, float alpha)
    {
        if (const HostUiHooks *ui = hostUiHooks())
            ui->drawRect(x, y, width, height, color, alpha);
        else
            legacyNote();
    }
    void sdlLegacyDrawText(const char *text, int x, int y, int fontSize, HostColor color, float alpha)
    {
        if (const HostUiHooks *ui = hostUiHooks())
            ui->drawText(text, x, y, fontSize, color, alpha);
        else
            legacyNote();
    }
    void sdlLegacySaveScreenshot(const char *)
    {
        static std::atomic<bool> logged{false};
        logOnce(logged, "no screenshot (no read-back image under this window)");
    }
} // namespace

void *sdl3HostWindow() { return g_window; }

const HostBackendOps kHostSdl3 = {
    "sdl3",
    sdlWindowOpen,
    sdlWindowClose,
    sdlWindowReady,
    sdlWindowShouldClose,
    sdlWindowPollEvents,
    sdlWindowMinimized,
    sdlWindowMaximized,
    sdlWindowFocused,
    sdlWindowMaximize,
    sdlWindowBorderless,
    sdlWindowToggleBorderless,
    sdlWindowWidth,
    sdlWindowHeight,
    sdlWindowNative,
    sdlSetWindowIcon,
    sdlSetTargetFps,
    sdlWaitSeconds,
    sdlFrameTime,
    sdlKeyDown,
    sdlKeyPressed,
    sdlMouseDown,
    sdlMousePressed,
    sdlMouseDelta,
    sdlMousePosition,
    sdlMouseWheel,
    sdlCursorEnable,
    sdlCursorDisable,
    sdlCursorFacts,
    sdlCursorShow,
    sdlLegacyUploadFrame,
    sdlLegacyUnloadTexture,
    sdlLegacyBeginFrame,
    sdlLegacyEndFrame,
    sdlLegacyDrawTexture,
    sdlLegacyMeasureText,
    sdlLegacyDrawRect,
    sdlLegacyDrawText,
    sdlLegacySaveScreenshot,
};

HostPresentArea hostWindowPresentArea()
{
    HostPresentArea area;
    area.minimized = g_areaMinimized.load(std::memory_order_acquire);
    const uint64_t pixels = g_areaPixels.load(std::memory_order_relaxed);
    area.width = int(pixels >> 32);
    area.height = int(uint32_t(pixels));
    return area;
}

float hostDisplayRefreshHz()
{
    return g_areaRefresh.load(std::memory_order_relaxed);
}

#endif
