// blink-1222: what a held early flip (gs_flip_hold.h) shows when the in-betweens are on.
#pragma once

namespace toa::render
{
    // True: the shows repeat the in-between ring's newest picture. `have`: the ring has one; `onScreen`: the last present came from the ring, so that picture is
    // the one on the screen. While a map runs at 60 ticks the presents do not go through the ring: it keeps the last picture of the stretch at 30 before, the
    // black fade of a map exit for example, and a flip held at the start of the next stretch showed that for one picture. False: nothing is kept, and the
    // ordinary present shows the picture on the screen again (GSBackend::Present, the same hold). `anyRing` (PS2X_FLIP_HOLD_KEEP=0): as before.
    inline bool heldFlipShowsRing(bool held, bool have, bool onScreen, bool anyRing) { return held && have && (onScreen || anyRing); }

    // True: a held flip merges the last presented buffer again. `drawsNow`, `drawsAtShow`: the draw calls into it so far, and when it was presented. Not equal (fewer: its
    // target was made again): the next picture is being drawn there, and merged it was black right after the clear or half bright. `before`
    // (PS2X_FLIP_HOLD_KEEP=0): merged all the same.
    inline bool heldFlipShowsLast(unsigned long long drawsNow, unsigned long long drawsAtShow, bool before) { return drawsNow == drawsAtShow || before; }
}
