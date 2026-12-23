#pragma once
// The camp menu's Library gets a fourth row, "Extras": a page with the skits the player has seen, to watch again
// (skit_player), and the game's music (bgm_player). The page is made of the game's own menu windows, paper, font and sounds.
// Nothing runs until the Library opens. TOA_EXTRAS_MENU=0: no row (for tests).
#include <filesystem>

class PS2Runtime;
struct R5900Context;

namespace toa::extras_menu
{
    // dataFolder: where the list of heard music is kept (heard_tracks).
    void install(PS2Runtime &runtime, const std::filesystem::path &discImage, const std::filesystem::path &dataFolder);

    // The page over a talk, with the log alone (log_page.cpp). openLog: the caller's function goes on at ctx->pc, the game's
    // opener, instead of its own body; false: not now. logOpen: from then until the page is gone.
    bool openLog(R5900Context *ctx);
    [[nodiscard]] bool logOpen();
    [[nodiscard]] bool logComing(); // while the game's opener runs for it
}
