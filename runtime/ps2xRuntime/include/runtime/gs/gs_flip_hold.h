#pragma once

#include <cstdint>

// map-off-1223: off where DISPFB1 travels in band (PS2X_GS_FLIP_INBAND bit 2, set for the native renderer on Windows, Linux and macOS). The rule below
// takes finished pictures for early ones: the game queues its flips, so frame N+1 can wait, finished, for its vblank while the EE is still in frame N+2,
// and two flips then come without a finished frame in between. It happens where a tick takes about the length of its vblanks (the world map: one picture in
// four was never shown). In band a flip reaches the GS side behind every draw of its picture, so there is nothing to hold.
// cutgone-1220: the flip hold (PS2X_FLIP_HOLD: =1 on, =0 off; default see above). A game that flips in its vblank handler can flip a
// second time while its next frame is still being drawn (a frame that takes more than a field, e.g. at a battle camera
// cut): DISPFB1 then names the buffer the EE draws into, with the 3D in and the 2D (captions, counters) not yet. A
// renderer that reads the display registers and VRAM at the present's own time shows that half-drawn buffer. The game
// tells the runtime when it finishes a frame (noteFrameShown, from its show-raster call); the first flip after a finished
// frame shows a whole picture, and a later flip to the other buffer before the next frame finishes (within 2 s of the
// last frame: a menu or movie with no frames is left alone) is an early flip. The request of such a picture carries
// kHeldBit in DISPFB1 (bit 63, padding on the GS: every reader masks the fields), and the native renderer shows the last
// picture again instead. The hold ends once the flip back to the whole picture has reached the GS side, or 2 s after the
// last finished frame.
// Without noteFrameShown calls nothing is marked.
namespace ps2x::fliphold
{
    constexpr uint64_t kHeldBit = 1ull << 63;
    // The default and the switch, apart from the environment (unit test).
    inline bool wanted(const char *knob, bool flipsInBand) noexcept { return knob && *knob ? *knob != '0' : !flipsInBand; }
    bool enabled() noexcept;                    // PS2X_FLIP_HOLD (logged once)
    void noteFrameShown() noexcept;             // EE thread: the game finished a frame
    void noteDispfb1(uint32_t value) noexcept;  // EE thread: DISPFB1 changed (its low word), before the copy or the queue has it
    void noteRefreshed() noexcept;              // EE thread: after the copy's refresh (a flip back ends the hold from here)
    uint64_t mark(uint64_t dispfb1) noexcept;   // request builders: dispfb1, with kHeldBit while it is an early flip's
    inline bool held(uint64_t dispfb1) noexcept { return (dispfb1 & kHeldBit) != 0u; }
}
