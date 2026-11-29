#pragma once
// The SDL3 host window's ImGui layer (n3 S5b). The game registers it when it is built with the debug UI
// (PS2X_ENABLE_DEBUG_UI, toa's host_ui.cpp); the runtime never includes ImGui.
//
// With PS2X_HOST_WINDOW=sdl3 and the native renderer presenting on that window:
// - the window's legacy frame (hostLegacyBeginFrame / hostLegacyEndFrame) is an ImGui frame; it presents nothing
//   itself, the renderer draws the overlay on its own present;
// - the legacy draw calls (the save-state text, the FPS overlay) go to ImGui's foreground draw list, in window pixels
//   as with raylib;
// - each SDL event of the window's pump is passed on, and while ImGui wants the keyboard or the mouse the game gets
//   none of it (the F-keys and every release still reach it).
// The ImGui frame starts at the first draw of a legacy frame, so a frame that draws nothing costs nothing and hands
// the renderer no overlay. Main thread only.
#include "ps2_host_backend.h"

struct HostUiHooks
{
    void (*event)(const void *sdlEvent); // an SDL_Event of the SDL3 window
    void (*beginFrame)();
    void (*endFrame)();
    bool (*needFrame)(); // starts the ImGui frame of this legacy frame if it has not started; false: no ImGui layer
    int (*measureText)(const char *text, int fontSize);
    void (*drawRect)(int x, int y, int width, int height, HostColor color, float alpha);
    void (*drawText)(const char *text, int x, int y, int fontSize, HostColor color, float alpha);
    bool (*wantKeyboard)();
    bool (*wantMouse)();
    void (*windowClosing)(); // the SDL3 window is about to be destroyed
};

// nullptr: no ImGui layer (the SDL3 window's legacy frame stays a stub).
void hostUiSetHooks(const HostUiHooks *hooks);
// The registered hooks, armed or not (the window's close always reaches them).
const HostUiHooks *hostUiRegisteredHooks();
// The runtime arms the layer for each present-loop frame in which the native renderer presents on the SDL3 window;
// otherwise nothing would show the ImGui frame, so the layer must neither draw nor take the game's input.
void hostUiArm(bool armed);
// The hooks while registered and armed, else nullptr.
const HostUiHooks *hostUiHooks();
// The SDL3 host window (SDL_Window *), or nullptr while it is not open or the window is raylib's.
void *hostSdlWindow();
