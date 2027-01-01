#pragma once

#include <string_view>

// The wide view's modes (PS2X_WIDESCREEN, toa.ini [Display] Widescreen) and the shape of the picture each one shows.
// One table for the camera, the 2D squeeze and both presenters, so they always agree. The launcher's settings page
// (launcher/ui/js/settings.js) and its toa.ini check (launcher/config.cpp) list the same modes.
namespace ps2_widescreen
{
    constexpr float kGameRatio = 4.0f / 3.0f; // the game's own picture

    struct Mode
    {
        std::string_view name;
        float ratio;
    };

    // 21:9 is the shape of 2560x1080 (64:27). 3440x1440 is a little wider: 43:18.
    constexpr Mode kModes[] = {
        {"16:10", 8.0f / 5.0f},
        {"16:9", 16.0f / 9.0f},
        {"21:9", 64.0f / 27.0f},
        {"43:18", 43.0f / 18.0f},
        {"32:9", 32.0f / 9.0f},
    };
    constexpr const char *kModeList = "off | 16:10 | 16:9 | 21:9 | 43:18 | 32:9"; // for messages

    // The mode's picture ratio; 0 for off and for anything that is not a mode.
    constexpr float ratio(std::string_view mode)
    {
        for (const Mode &m : kModes)
            if (m.name == mode)
                return m.ratio;
        return 0.0f;
    }

    // How much wider than the game's own picture the mode is; 1 for off.
    constexpr float widening(std::string_view mode)
    {
        const float r = ratio(mode);
        return r > 0.0f ? r / kGameRatio : 1.0f;
    }

    // How much narrower the last 2D call that is not as wide as the screen was drawn; 1 for as the game has it. EE thread only.
    inline float g_squeeze2d = 1.0f;
}
