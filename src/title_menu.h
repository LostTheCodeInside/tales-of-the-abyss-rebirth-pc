#pragma once

#include <filesystem>

class PS2Runtime;

// The title menu offers Continue (with an autosave), New Game, Load Game, Config and Extras.
// Extras holds New Game+ (Grade Shop), plus Sound Test and Game Record when available.
// Always on: a TitleMenu = off that an older F1 panel wrote into toa.ini is not read any more.
// TOA_TITLE_MENU=0 / off (tests) = the retail title.
namespace toa::title_menu
{
    // Call once after loadELF, with the other function bindings, after autosave_card::install.
    void install(PS2Runtime &runtime, const std::filesystem::path &discImage);
    // The panel's switch (sq-markers-070): taken while no title screen is up, so the next one shows it.
    void setLive(bool on);
}
