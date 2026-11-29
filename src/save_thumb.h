#pragma once

class PS2Runtime;

namespace toa::save_thumb
{
    // The picture of a save (sf-thumb). When the game opens its menu (sub_00341180 with the menu manager 0x638A00, the first
    // scene: its scene pointer at +0x118B0 is still 0) the screen still shows the field or the world map: one frame of it is
    // taken (GS::captureDisplayRgba), reduced to 320x224 RGB and kept for the saves of that menu session
    // (toasave.h, namespace picture). A save that follows without such a frame (a state loaded while the menu was open)
    // takes the frame on screen at its commit and the json says "menu". On by default; PS2X_SAVE_THUMB=0 turns it off
    // (nothing is hooked). Only used with PS2X_SAVE_FORMAT=toasave. Call after loadELF, with the other function bindings.
    void install(PS2Runtime &runtime);
}
