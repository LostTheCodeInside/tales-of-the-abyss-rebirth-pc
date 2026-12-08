// PS2X_NATIVE_PRESENT_SHARP_FAST (vk_device.cpp): which passes the window present's sharp filter takes, from the picture's size and
// the window rectangle's (no other input).
#pragma once
#include <cstdint>

namespace ps2x_present_sharp
{
    // A picture shrunk on one axis and magnified on the other goes through one Lanczos-3 pass along the shrunk axis into a float16
    // picture, which the linear blit then magnifies, unless the shrink is under 1.1x (source * 10 < target * 11): near 1x the float16
    // picture's rounding costs more fine detail than today's 8-bit picture between the two passes, so today's passes stay.
    // Both axes shrunk, one axis 1:1, or nothing shrunk: false (today's passes).
    inline bool halfPath(uint32_t width, uint32_t height, uint32_t targetWidth, uint32_t targetHeight)
    {
        const bool shrinkX = width > targetWidth, shrinkY = height > targetHeight;
        if (shrinkX == shrinkY)
            return false;
        if (shrinkX ? height >= targetHeight : width >= targetWidth)
            return false; // the other axis is not magnified
        const uint64_t source = shrinkX ? width : height, target = shrinkX ? targetWidth : targetHeight;
        return source * 10u >= target * 11u;
    }
}
