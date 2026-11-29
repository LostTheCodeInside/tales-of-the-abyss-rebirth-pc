#pragma once
// Native playback of the game's Sofdec movies (docs/findings/010-fmv-native.md).

namespace toa::fmv
{
    // Puts wrappers on the SFD overlay's mwPly* entries (and, with TOA_FMV_DUMP, on the movie module's frame upload).
    // The movies play through the native player (default, TOA_FMV=native); TOA_FMV=ipu: through the recompiled CRI
    // code and the emulated IPU, as before. Call after the overlays are registered and before the game runs.
    void install();
}
