#pragma once

#include <filesystem>

class PS2Runtime;

// The title menu with two more entries. Continue (loads the autosave; only there when
// one exists), New Game, New Game+ (the game's Grade Shop before a new game), Load Game (the game's own list), Config,
// and Sound Test / Game Record when the game shows them.
// Always on: a TitleMenu = off that an older F1 panel wrote into toa.ini is not read any more.
// TOA_TITLE_MENU=0 / off (tests) = the retail title.
namespace toa::title_menu
{
    // Call once after loadELF, with the other function bindings, after autosave_card::install.
    void install(PS2Runtime &runtime, const std::filesystem::path &discImage);
    // The panel's switch (sq-markers-070): taken while no title screen is up, so the next one shows it.
    void setLive(bool on);
}
