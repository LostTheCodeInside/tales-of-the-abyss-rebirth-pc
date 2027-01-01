#pragma once

#include <array>
#include <cctype>
#include <optional>
#include <string_view>

// Shared by the launcher allowlist and host input. PCSX2 names in SDL button order.
namespace ps2x::ff
{
    inline constexpr std::array<std::string_view, 21> kSdlButtonNames{
        "FaceSouth", "FaceEast", "FaceWest", "FaceNorth", "Back", "Guide", "Start", "LeftStick", "RightStick",
        "LeftShoulder", "RightShoulder", "DPadUp", "DPadDown", "DPadLeft", "DPadRight", "Misc1", "Paddle1",
        "Paddle2", "Paddle3", "Paddle4", "Touchpad"};

    struct PadBinding
    {
        int device;
        int first;
        int second = -1;
    };

    // SDL-N/Button or SDL-N/Button+Button. One prefix keeps both buttons on the same controller.
    inline std::optional<PadBinding> parsePad(std::string_view text)
    {
        const auto same = [](std::string_view a, std::string_view b)
        {
            if (a.size() != b.size())
                return false;
            for (size_t i = 0; i < a.size(); ++i)
                if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i])))
                    return false;
            return true;
        };
        constexpr size_t longest = std::string_view("RightShoulder").size();
        if (text.size() < 7 || text.size() > 6 + 2 * longest + 1 || !same(text.substr(0, 4), "SDL-") ||
            text[4] < '0' || text[4] > '7' || text[5] != '/')
            return std::nullopt;
        const auto code = [&](std::string_view name)
        {
            for (size_t i = 0; i < kSdlButtonNames.size(); ++i)
                if (same(name, kSdlButtonNames[i]))
                    return static_cast<int>(i);
            return -1;
        };
        const auto buttons = text.substr(6);
        const auto plus = buttons.find('+');
        PadBinding pad{text[4] - '0', code(buttons.substr(0, plus))};
        if (pad.first < 0)
            return std::nullopt;
        if (plus != std::string_view::npos)
        {
            pad.second = code(buttons.substr(plus + 1));
            if (pad.second < 0 || pad.first == pad.second)
                return std::nullopt;
            const auto a = kSdlButtonNames[pad.first], b = kSdlButtonNames[pad.second];
            if ((a == "Back" && b == "Start") || (a == "Start" && b == "Back"))
                return std::nullopt; // F1 panel
        }
        return pad;
    }
}
