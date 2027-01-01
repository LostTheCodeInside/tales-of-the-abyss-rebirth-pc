#pragma once
// Three switches of the port in the game's own Config page, among the game's rows: "Text Auto-Advance" (auto_text.h),
// "Encounters" (encounters.h) and "Mini Map" (area_map.h; port_overlay.cpp follows it). All are on unless toa.ini says otherwise, are written to toa.ini [Game] when they are changed
// there and hold for every save; nothing of the game's settings changes. The page's "Default" turns them on.
// TOA_OPTION_ROWS=0: no rows (for tests).
#include <filesystem>
#include <map>
#include <string>

class PS2Runtime;

namespace toa::options
{
    enum Option : int { AutoText = 0, Encounters = 1, SmallMap = 2, kOptions = 3 };

    [[nodiscard]] bool on(Option option) noexcept;
    void set(Option option, bool value) noexcept; // for this run
    void store(Option option);                    // into toa.ini

    // The values of this run (TOA_AUTO_TEXT, TOA_ENCOUNTERS, PS2X_SMALL_MAP: main.cpp fills them from toa.ini). `cheats`: toa.ini [Cheats];
    // the switch "No encounters" that was there is taken over once.
    void load(const std::filesystem::path &ini, const std::map<std::string, std::string> *cheats);
    void install(PS2Runtime &runtime); // the rows; after battle_difficulty, title_menu and sound_menu
}
