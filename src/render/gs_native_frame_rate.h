#pragma once

// h1 (finding 021 on the native renderer): PS2X_FRAME_RATE=120|144|240|unlocked with the native back end. The wrapper
// takes the raw GIF stream (as PCSX2's GS does), holds each game frame in src/render/interp until the vsync that
// shows it, and sends the in-between passes and the real one through a GS front end of its own into the native back
// end; each pass is presented on the host window (M3 clock-driven t, D1 match budget, D2 adaptive bypass). Default
// off: PS2X_FRAME_RATE unset or 60 makes no wrapper.

#include "runtime/gs/gs_backend.h"

#include <cstdint>
#include <memory>

namespace toa::render
{
    // The native back end's side of the in-between images: their present, and the real fields they hide.
    class NativeFrameSink
    {
    public:
        virtual ~NativeFrameSink() = default;
        virtual void PresentBetween(const GSPresentationRequest &request) = 0;
        // False while PresentBetween shows nothing (no window, or the renderer failed): no in-between passes then.
        virtual bool BetweenShown() const = 0;
        // A real field whose image the window does not get (the in-between images after it show its time): the
        // field's own bookkeeping as its present's, without the window present.
        virtual void FieldHidden(const GSPresentationRequest &request) = 0;
        // nft-warp (PS2X_FRAME_RATE_WARP=1): the in-between built from the last two real pictures instead of drawn.
        // WarpSupported: the device can (Vulkan, GPU merge, no CPU compare / dump). WarpKeep: the real field merged into the
        // device's ring (no window present, the field's bookkeeping as a real present's); false = not done, present it as usual.
        // WarpShow: the image at t (0..1, 1 = the newest real picture) into the window; between = t < 1.
        virtual bool WarpSupported() const { return false; }
        virtual bool WarpKeep(const GSPresentationRequest & /*request*/) { return false; }
        virtual void WarpShow(const GSPresentationRequest & /*request*/, float /*t*/) {}
    };

    // PS2X_FRAME_RATE: 60, 120, 144, 240, unlocked (1000); any other value is 60 with a log line.
    uint32_t nativeFrameRate();
    // True while the wrapper makes its own GS object (makeGsBackend then gives frameRatePlaceholder()).
    bool frameRateNested();
    // The no-op back end makeGsBackend returns while frameRateNested().
    std::unique_ptr<GSRasterBackend> frameRatePlaceholder();
    // The wrapper around a native back end; sink is that back end's in-between present.
    std::unique_ptr<GSRasterBackend> wrapFrameRate(std::unique_ptr<GSRasterBackend> native, NativeFrameSink &sink);
}
