#pragma once

class PS2Runtime;

namespace toa::se_bank_ready
{
    // Makes the game's "is this sound slot ready" test (sub_002D07A0) also check that the slot has no bank waiting
    // to be loaded (finding 022: the world map's loader re-registers a slot that still reports the previous map's bank
    // as ready, sees "ready" before the sound thread's next step, frees the file buffer and the upload reads freed
    // memory; the world map's own sound effects, the Albiore's take-off and landing among them, stay silent). On by
    // default; TOA_SE_BANK_READY=0 keeps the game's own test. Call after loadELF, with the other function bindings.
    void install(PS2Runtime &runtime);
}
