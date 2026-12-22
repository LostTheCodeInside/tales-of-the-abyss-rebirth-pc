#pragma once
#include <atomic>
#include <string_view>

namespace ps2_widescreen
{
    // Written by the main camera on the EE thread. The GS never reads guest memory.
    inline std::atomic<bool> roomEdges{false};

    // Keep the camera, 2D correction and both presenters on exactly the same ratio.
    // 21:9 is the original 2560x1080 preset. 3440x1440 is slightly wider.
    constexpr float aspect(std::string_view mode)
    {
        if (mode == "16:9")
            return 16.0f / 9.0f;
        if (mode == "21:9")
            return 64.0f / 27.0f;
        if (mode == "43:18")
            return 43.0f / 18.0f;
        if (mode == "32:9")
            return 32.0f / 9.0f;
        return 0.0f;
    }
}
