#pragma once

class PS2Runtime;

namespace toa::se_bank_guard
{
    // Holds the game's decompressor (sub_00335100) while a sound bank that is still being uploaded lives in the
    // buffer it is about to overwrite (finding 020: the battle loader registers each enemy's SE bank from the shared
    // decompression buffer and relies on the next file's CD read to give the upload time), and makes the battle
    // loader's registration (sub_00118530 called from BTL 0x68DA60) wait until the slot is ready, as the field's loader
    // does, so no later write of that buffer (a plain CD read in the boss fight of 2026-11-10) reaches the bank. On by
    // default; TOA_SE_BANK_GUARD=0 leaves the game's own timing. Call after loadELF, with the other function bindings.
    void install(PS2Runtime &runtime);
}
