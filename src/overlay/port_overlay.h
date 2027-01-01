#pragma once
// The in-game "Port settings" panel (overlay-1212): F1, or SELECT + START held for a second, over the paused game on the
// native renderer. The game is held while it is up (runtime/ps2_hold.h); toa.ini is written with the launcher's
// allowlist (launcher/config.cpp) when it closes. Main thread only.
#include <cstdint>
#include <filesystem>
#include <string>

namespace toa::overlay
{
    struct Start
    {
        std::filesystem::path ini;  // the toa.ini toa reads
        std::string renderer;       // PS2X_GS_RENDERER as resolved at start (native-vk, native-dx12, pcsx2, nativo, ...)
        uint32_t frameRate = 60;    // the resolved in-between rate (60 = the game's own, no wrapper)
        uint32_t autoFrameRate = 0; // what FrameRate=auto gives on this monitor (0: no monitor information)
        bool sharp = true;          // PS2X_NATIVE_PRESENT_SHARP as resolved
        std::string theme;          // toa.ini [Launcher] Theme: abyss / score give the panel that look, anything else the plain one
        std::string texUpscale;     // PS2X_NATIVE_TEX_UPSCALE as resolved (off, xbrz2, hybrid2, esrgan)
        // Show the autosave notice at boot (every start while Autosave is on; TOA_AUTOSAVE_NOTICE=0 never, 1 always).
        bool autosaveNotice = false;
        // The notice says instead why there are no autosaves: slot 50 holds another save.
        bool autosaveSlotTaken = false;
        // [Game] AutosaveIcon: off = the notice does not speak of an icon.
        bool autosaveIcon = true;
        // Before toa.ini defaults. Forced rows are read-only. Keep both backends until fallback is resolved.
        bool envFrameRate = false, envTexUpscale = false, envSharp = false, envFps = false, envRenderer = false;
        std::string envScale, envWidescreen, envAspect, envField60, envVsync, envFxaa, envFilter, envHdText;
        std::string envNativeAniso, envPcsxAniso, envNativePack, envPcsxPack;
        bool envPad = false; // PS2X_PAD1...: player 1's bindings are not toa.ini's, the Controls tab changes nothing
    };
    // Registers the panel with the runtime; nothing else happens until it is opened. PS2X_PORT_PANEL=0 leaves it out.
    void install(const Start &start);
    // The boot's autosave notice is not shown (autosaves are not available in this run). Any thread.
    void dropAutosaveNotice();
}
