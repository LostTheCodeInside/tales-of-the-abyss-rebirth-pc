// nft-warp-1 show thread (PS2X_FRAME_RATE_WARP_SHOWTHREAD=1): the two values the frame-rate wrapper and the Vulkan device pass each
// other without a change of the device interface (function-local statics of inline functions: one object per process). Test link only;
// a merge into main turns them into PresentMerge / Device members.
//   active: the device's presenter thread runs (set by the device, read by the wrapper: no WarpHold on the GS thread then).
//   target: msNow() time (steady_clock ms) the next show should be presented at, or < 0 (none: simulated clock, non-warp presents).
#pragma once

#include <atomic>
#include <vector>

namespace toa::render
{
    inline std::atomic<bool> &warpShowThreadActive()
    {
        static std::atomic<bool> value{false};
        return value;
    }

    inline std::atomic<double> &warpShowTarget()
    {
        static std::atomic<double> value{-1.0};
        return value;
    }
    // F2 (PS2X_FRAME_RATE_WARP_LATESKIP=1): the targets of the in-betweens the wrapper did not show (they could not be on screen before the real
    // flight finished on the GPU), handed to the device, which writes them to the stamp file as 'L' rows. GS thread only (both sides run on it).
    inline std::vector<double> &warpShowLateSkips()
    {
        static std::vector<double> value;
        return value;
    }
} // namespace toa::render
