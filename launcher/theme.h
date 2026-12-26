// The colours around the launcher's page: what [Launcher] Theme, and for "score" the open page, mean for the title bar and for
// the window behind the page (no white flash at the start). The same surfaces as ui/css/tokens.css, abyss.css and score.css.
#pragma once

#include <cstdint>
#include <string_view>

namespace toa::look
{
    struct Colours
    {
        bool dark;
        std::uint32_t surface, onSurface; // 0xRRGGBB
    };

    inline Colours colours(std::string_view theme, std::string_view page, bool systemDark)
    {
        constexpr std::uint32_t kScoreInk = 0xEFEBDE;
        if (theme == "abyss")
            return {false, 0xD8C68D, 0x2E1B10};
        if (theme == "score") // each page has its own ground
        {
            const std::uint32_t ground = page == "settings" ? 0x301D0B : page == "controls" ? 0x0A281C : page == "saves" ? 0x06233B
                                       : page == "cheats" ? 0x391411 : page == "tools" ? 0x242216
                                       : page == "achievements" ? 0x242219 : 0x2B1837;
            return {true, ground, kScoreInk};
        }
        if (theme == "dark" || (theme != "light" && systemDark))
            return {true, 0x14121F, 0xDFE3E2};
        return {false, 0xFCF9F3, 0x181C1C};
    }
}
