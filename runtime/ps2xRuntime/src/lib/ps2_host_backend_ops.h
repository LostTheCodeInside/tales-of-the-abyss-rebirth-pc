#pragma once
// The backend table behind ps2_host_backend.h (n3 S2): one function pointer per seam function. Internal to the host
// backend files (ps2_host_backend.cpp, ps2_host_backend_raylib.cpp, ps2_host_backend_sdl3.cpp).
#include "ps2_host_backend.h"
#include "ps2_host_cursor.h"

struct HostBackendOps
{
    const char *name;
    bool (*windowOpen)(const HostWindowConfig &config); // false: the window could not be opened (nothing is left open)
    void (*windowClose)();
    bool (*windowReady)();
    bool (*windowShouldClose)();
    void (*windowPollEvents)();
    bool (*windowMinimized)();
    bool (*windowMaximized)();
    bool (*windowFocused)();
    void (*windowMaximize)();
    bool (*windowBorderless)();
    void (*windowToggleBorderless)();
    int (*windowWidth)();
    int (*windowHeight)();
    HostNativeWindow (*windowNative)();
    bool (*windowSetIcon)(const HostIconImage *images, int count);
    void (*setTargetFps)(int fps);
    void (*waitSeconds)(double seconds);
    float (*frameTime)();

    bool (*keyDown)(HostKey key);
    bool (*keyPressed)(HostKey key);
    bool (*mouseDown)(HostMouseButton button);
    bool (*mousePressed)(HostMouseButton button);
    HostVec2 (*mouseDelta)();
    HostVec2 (*mousePosition)();
    float (*mouseWheel)();
    void (*cursorEnable)();
    void (*cursorDisable)();
    // The hidden pointer (ps2_host_cursor.h): the facts since the last call (focused and keep are the caller's), and
    // the window's pointer shown or not.
    HostCursorFacts (*cursorFacts)();
    void (*cursorShow)(bool shown);

    void (*legacyUploadFrame)(HostLegacyTexture &tex, const uint8_t *rgba, uint32_t width, uint32_t height);
    void (*legacyUnloadTexture)(HostLegacyTexture &tex);
    void (*legacyBeginFrame)();
    void (*legacyEndFrame)();
    void (*legacyDrawTexture)(const HostLegacyTexture &tex, float srcWidth, float srcHeight, float dstX, float dstY,
                              float dstWidth, float dstHeight);
    int (*legacyMeasureText)(const char *text, int fontSize);
    void (*legacyDrawRect)(int x, int y, int width, int height, HostColor color, float alpha);
    void (*legacyDrawText)(const char *text, int x, int y, int fontSize, HostColor color, float alpha);
    void (*legacySaveScreenshot)(const char *path);
};

extern const HostBackendOps kHostRaylib;
#if defined(PS2X_HAS_SDL3) && !defined(PLATFORM_VITA)
extern const HostBackendOps kHostSdl3;
void *sdl3HostWindow(); // the SDL_Window, or nullptr (ps2_host_ui.h hostSdlWindow)
#endif
