#pragma once

class PS2Runtime;

namespace toa::fast_load
{
    // Faster field map changes and memory card checks/saves/loads (finding 009, "Fast loading"): a lower EE loop
    // charge while a field map loads, CRI's file server without its sleep between chunks, and the next card command in
    // the frame its predecessor's result came back. On by default since 2026-11-14 (PS2X_FAST_LOAD=0 or toa.ini [Game]
    // FastLoad=0 gives the game's own pace); =log adds diagnostics. Call after loadELF and installHle (it chains sceCdRead's handler).
    void install(PS2Runtime &runtime);
}
