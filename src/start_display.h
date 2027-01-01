#pragma once

#include "runtime/ps2_display_options.h"
#include <cstdlib>
#include <string_view>

namespace toa::display
{
    // Steam, Big Picture, SteamDeck and Proton can all be present on a normal desktop.
    // Look for the compositor in the child's own environment, including Wine's CRT.
    inline bool gamescope()
    {
        const auto value = [](const char *name) -> std::string_view
        {
            const char *s = std::getenv(name);
            return s ? s : "";
        };
        if (!value("GAMESCOPE_WAYLAND_DISPLAY").empty() || value("WAYLAND_DISPLAY").starts_with("gamescope-"))
            return true;
        for (const char *key : {"XDG_CURRENT_DESKTOP", "XDG_SESSION_DESKTOP", "DESKTOP_SESSION"})
        {
            auto list = value(key);
            while (!list.empty())
            {
                const auto end = list.find(':');
                const auto token = list.substr(0, end);
                if (token == "gamescope" || token == "Gamescope" || token == "gamescope-session")
                    return true;
                if (end == list.npos)
                    break;
                list.remove_prefix(end + 1);
            }
        }
        return false;
    }

    struct StartMode
    {
        ps2_host_display::ScreenMode mode;
        bool automatic = false;
    };

    // Check before applySettings supplies PS2X_HOST_WINDOW=sdl3 itself.
    inline StartMode startMode(std::string_view mode, bool legacyFullscreen)
    {
        using ps2_host_display::ScreenMode;
        if (mode == "exclusive")
            return {ScreenMode::Exclusive};
        if (mode == "borderless" || (mode.empty() && legacyFullscreen))
            return {ScreenMode::Borderless};
        if (!mode.empty() && mode != "windowed")
            return {ScreenMode::Windowed};
        if (const char *mtvu = std::getenv("PS2X_MTVU"); mtvu && std::string_view(mtvu) == "0")
            return {ScreenMode::Windowed}; // deterministic test runs
        for (const char *key : {"PS2X_HOST_WINDOW", "PS2X_HOST_PRESENT", "PS2X_PANEL_INI",
                                "PS2X_SCREENSHOT_DIR", "PS2X_SCREENSHOT_FIELDS", "PS2X_HEADLESS", "PS2X_GS_RECORD"})
            if (const char *s = std::getenv(key); s && *s)
                return {ScreenMode::Windowed};
        if (gamescope())
            return {ScreenMode::Borderless, true};
        return {ScreenMode::Windowed};
    }
}
