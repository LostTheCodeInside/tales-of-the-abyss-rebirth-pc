#pragma once

class PS2Runtime;

namespace toa::wm_tiles
{
    // The world map's ground: when a tile leaves the view the game drops its models in the same tick, although the last
    // pictures, still on their way to the GS, use them. RenderWare then sends and waits for two pictures (sub_0017D758),
    // so while the camera turns one tick stands for up to three vblanks and the next ones run in a row: 60 a second on
    // average, but not even, at 60 ticks and at 30. Here a tile is dropped a few ticks after it was last wanted: nothing
    // uses it any more and the game does not wait. On by default; TOA_WM_TILE_DROP=0 turns it off.
    void install(PS2Runtime &runtime);
}
