#pragma once
// The game's own Config > Sound window gets a fifth row, "Movies": the volume of the animated movies, which the console
// version cannot set (GitHub issue 11). The row works on ps2x::audio_volume's Movie class, the same value as the F1 panel's
// slider and the launcher's, and is written to toa.ini [Audio] MovieVolume when the window closes, only when it was moved.
// No setting of the game and no save is touched. TOA_SOUND_MENU=0: no row (for tests).
#include <filesystem>

class PS2Runtime;

namespace toa::sound_menu
{
    void install(PS2Runtime &runtime, const std::filesystem::path &ini);
}
