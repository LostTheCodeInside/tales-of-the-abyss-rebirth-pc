#pragma once
// The host window, keyboard and mouse seam (native-done-plan n3, step S1). Only plain types and free functions: no
// raylib, Win32, X11 or GLFW type appears here, so the callers do not depend on the window library.
//
// Two backends behind one table (ps2_host_backend.cpp), picked once by hostBackendSelect from PS2X_HOST_WINDOW:
// - raylib (default, ps2_host_backend_raylib.cpp): a pure move of the raylib calls the runtime made before, with the
//   same timing (hostKeyPressed is raylib's IsKeyPressed: true once, in the first pump after the key went down);
// - sdl3 (n3 S2, ps2_host_backend_sdl3.cpp, only in builds with SDL3): an SDL3 window as the parent of PCSX2's GS
//   child. Its hostLegacy* present is a stub (no OpenGL context): it is only picked when PCSX2's GS presents.
// The audio device functions (hostAudioDevice*) are raylib's under either window.
//
// The audio device of raylib (hostAudioDevice*) is opened and closed by ps2_runtime.cpp's openHostAudio() and its
// destructor; ps2_audio.cpp includes raylib.h itself for raylib's audio stream.

#include <cstdint>

// Our own key numbers (not raylib's KEY_* values). Letters, digits, F1-F12 and the keypad digits are contiguous, so
// HostKey::A + n is the n-th letter. Only the keys the runtime and the toa.ini key names use are listed.
enum class HostKey : uint16_t
{
    Unknown = 0, // (not "None": X11's None macro)
    A, B, C, D, E, F, G, H, I, J, K, L, M, N, O, P, Q, R, S, T, U, V, W, X, Y, Z,
    Zero, One, Two, Three, Four, Five, Six, Seven, Eight, Nine,
    F1, F2, F3, F4, F5, F6, F7, F8, F9, F10, F11, F12,
    Kp0, Kp1, Kp2, Kp3, Kp4, Kp5, Kp6, Kp7, Kp8, Kp9,
    Escape, Tab, Backspace, Enter, KpEnter, Insert, Delete, Pause, Home, End,
    Left, Up, Right, Down, PageUp, PageDown, CapsLock, Space,
    Comma, Minus, Period, Slash, Semicolon, Equal, LeftBracket, Backslash, RightBracket, Apostrophe, Grave,
    LeftShift, RightShift, LeftControl, RightControl, LeftAlt, RightAlt,
    NumLock, ScrollLock, PrintScreen, Menu,
    Count
};

enum class HostMouseButton : uint8_t
{
    Left,
    Right,
    Middle
};

struct HostVec2
{
    float x = 0.0f;
    float y = 0.0f;
};

// The native window as opaque integers: Win32 = the HWND; X11 = the Window id plus the Display*; Cocoa = the NSWindow*
// plus, in display, the CAMetalLayer* of the window's Metal view (SDL3 window only; 0 = none). Kind Unknown while there
// is no window.
struct HostNativeWindow
{
    enum class Kind : uint8_t
    {
        Unknown, // (not "None": X11's None macro)
        Win32,
        X11,
        Cocoa
    };
    Kind kind = Kind::Unknown;
    uint64_t window = 0u;
    uint64_t display = 0u;
};

struct HostWindowConfig
{
    const char *title = "";
    int width = 0;
    int height = 0;
    bool resizable = false;
    bool alwaysRun = false; // keeps running while minimized or unfocused
    bool vsync = false;
    bool startBorderless = false; // SDL can create the first drawable at desktop size
    bool bare = false; // the window alone, no flags and no exit-key change (PS Vita)
};

enum class HostWindowBackend : uint8_t
{
    Raylib,
    Sdl3
};

// What hostBackendSelect needs to know about the rest of the runtime.
struct HostBackendRequest
{
    bool pcsx2Gs = false;     // PCSX2's GS presents into a child window (GSPcsx2Backend::Requested())
    bool hostPresent = false; // PS2X_HOST_PRESENT=1: this window presents every frame itself
    bool nativePresent = false; // the GS back end can present on the window itself (native renderer, n3 S4)
};

// Picks the backend once, before hostWindowOpen and before any other thread starts, and writes one [host-window]
// line. PS2X_HOST_WINDOW=sdl3 falls back to raylib (with a line saying why) in a build without SDL3, without PCSX2's
// GS or a back end that presents itself, or with PS2X_HOST_PRESENT=1; hostWindowOpen falls back too when SDL cannot open the window.
HostWindowBackend hostBackendSelect(const HostBackendRequest &request);
HostWindowBackend hostBackendActive(); // after hostWindowOpen: the backend that holds the window

// The SDL3 window's pixel size and minimized flag as of the last event pump, from any thread (the native renderer's
// present on the GS thread, n3 S4). All zero without an SDL3 window.
struct HostPresentArea
{
    int width = 0;
    int height = 0;
    bool minimized = false;
};
HostPresentArea hostWindowPresentArea();
// The refresh rate in Hz of the display the SDL3 window is on, as of the main thread's last event pump; callable from
// any thread. 0 = unknown (raylib's window, no window yet, the display gives none). h1-budget: the in-between frames'
// present spacing (interp/interp_budget.h).
float hostDisplayRefreshHz();

// Window. hostWindowOpen also turns off the library's own exit key (Escape closes nothing).
void hostWindowOpen(const HostWindowConfig &config);
void hostWindowClose();
bool hostWindowReady();
bool hostWindowShouldClose();
void hostWindowPollEvents(); // pumps the events without presenting (the present pumps them too)
bool hostWindowMinimized();
bool hostWindowMaximized();
bool hostWindowFocused();
void hostWindowMaximize();
bool hostWindowBorderless();
void hostWindowToggleBorderless(); // borderless fullscreen on the window's monitor, and back
int hostWindowWidth();             // the drawable size
int hostWindowHeight();
HostNativeWindow hostWindowNative();
// The window's icon (title bar, taskbar, Alt+Tab; the Dock icon under SDL3 on macOS): the given square sizes, the backend
// picks the one it needs. true = the icon was set; false without a window, or where the window takes no icon (raylib on
// macOS). The images are copied before the call returns.
struct HostIconImage
{
    int size = 0;                 // width = height, in pixels
    const uint8_t *rgba = nullptr; // size * size * 4 bytes, straight (not premultiplied) alpha
};
bool hostWindowSetIcon(const HostIconImage *images, int count);
void hostSetTargetFps(int fps); // 0 = no limiter
void hostWaitSeconds(double seconds);
float hostFrameTime(); // seconds of the last frame

// Keyboard and mouse, as of the last event pump.
bool hostKeyDown(HostKey key);
bool hostKeyPressed(HostKey key);
bool hostMouseDown(HostMouseButton button);
bool hostMousePressed(HostMouseButton button);
HostVec2 hostMouseDelta();
HostVec2 hostMousePosition();
float hostMouseWheel();
void hostCursorEnable();
void hostCursorDisable(); // hidden and captured (relative motion)

// raylib's audio device (when the low-latency sink is not used).
void hostAudioDeviceInit();
bool hostAudioDeviceReady();
void hostAudioDeviceClose();

// Legacy present of the window library (raylib's OpenGL window): the read-back image, the debugger and the overlays.
struct HostLegacyTexture
{
    uint32_t id = 0u; // the OpenGL texture (0 = none)
    int width = 0;
    int height = 0;
};

enum class HostColor : uint32_t
{
    Black,
    White,
    RayWhite, // (245, 245, 245)
    Maroon    // (190, 33, 55)
    // or any colour: hostRgb
};
constexpr HostColor hostRgb(uint32_t rgb) { return static_cast<HostColor>(0x1000000u | (rgb & 0xFFFFFFu)); } // 0xRRGGBB
constexpr bool hostIsRgb(HostColor color) { return (static_cast<uint32_t>(color) & 0x1000000u) != 0u; }

// (Re)creates tex at width x height (RGBA8, bilinear) when its size changes, then uploads rgba into it.
void hostLegacyUploadFrame(HostLegacyTexture &tex, const uint8_t *rgba, uint32_t width, uint32_t height);
void hostLegacyUnloadTexture(HostLegacyTexture &tex);
void hostLegacyBeginFrame(); // and clears to black
void hostLegacyEndFrame();   // presents and pumps the events
// Draws the source rectangle (0, 0, srcWidth, srcHeight) of tex into the destination rectangle, untinted.
void hostLegacyDrawTexture(const HostLegacyTexture &tex, float srcWidth, float srcHeight, float dstX, float dstY,
                           float dstWidth, float dstHeight);
int hostLegacyMeasureText(const char *text, int fontSize);
void hostLegacyDrawRect(int x, int y, int width, int height, HostColor color, float alpha);
void hostLegacyDrawText(const char *text, int x, int y, int fontSize, HostColor color, float alpha);
void hostLegacySaveScreenshot(const char *path); // the back buffer drawn so far, as a PNG
