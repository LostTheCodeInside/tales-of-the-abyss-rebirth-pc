#pragma once
// A small tip card while a save loads from the memory card: Continue (from the title screen's end) and the Load list
// (from the button that closes its "loaded" notice; the game waits for that button, and nothing may cover the notice).
// It goes when the map's first picture comes and never holds the load. Not on map changes, save states or New Game.
//
// Guest memory is only read, and only on the main thread: no game function is bound, the load runs as without it.
// PS2X_LOAD_TIPS=0 leaves it out. The Japanese build has no tips yet: nothing runs there.
#include <cstdint>
#include <filesystem>
#include <string>

class PS2Runtime;

namespace toa::load_tips
{
    struct Tip
    {
        const char *title, *body;
    };
    inline constexpr int kTipCount = 24;
    [[nodiscard]] const Tip &tip(int index);

    // main.cpp, before the game starts. `dataDir` keeps the number of the last tip (load-tip.txt).
    void install(PS2Runtime &runtime, const std::filesystem::path &dataDir);

    struct Ui
    {
        bool loading = false; // a save loads: the overlay may get ready
        int tip = -1;         // >= 0: this card, at this opacity
        float opacity = 0.0f;
        bool still = false; // the game has made no frame for a while: the last picture has to be shown again
    };
    [[nodiscard]] Ui frame(bool ready); // main thread, once per host frame; `ready`: the overlay knows the picture's size
}
