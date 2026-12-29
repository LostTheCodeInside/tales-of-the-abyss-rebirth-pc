#pragma once
// Settings the in-game panel (overlay-1212) changes while the game runs. Each one starts at "as started" (the
// environment / toa.ini value read once at start) and is only written by the panel.
#include <atomic>
#include <cstdint>

namespace toa::render::live
{
    // PS2X_NATIVE_PRESENT_SHARP: -1 as started, 0 off, 1 on (vk_device.cpp sharpReady; the pass is made on first use).
    inline std::atomic<int> presentSharp{-1};
    // The in-between frame rate above 60: 0 as started, else 120 / 144 / 240 (gs_native_frame_rate.cpp). Only set when
    // the run started above 60 (the start-time group of the >60 path stays as it is).
    inline std::atomic<uint32_t> frameRate{0u};
    // Not a setting: the title screen is up (src/field60.cpp, from the game's mode; PS2X_NATIVE_TITLE_SMOOTH).
    inline std::atomic<bool> titleScreen{false};
}
