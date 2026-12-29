#pragma once
// The achievements on screen (ach-extras-1227): the fourth tab of the camp menu's Extras (extras_menu.cpp). A stamp for each
// group as on the game's Items page, eight rows and a box with the text of the chosen one. Only shows what achievements.cpp
// hands out; nothing is earned, changed or written here. PS2X_ACHIEVEMENTS=0: the tab is not there.
#include "extras_page.h"

namespace toa::ach_page
{
    constexpr uint32_t kRowsShown = 8u;
    constexpr float kX = 258.0f, kY = 70.0f; // the list's window

    [[nodiscard]] bool available();
    // Our two windows are open with the page (the block says so: a save state of an older build has none).
    [[nodiscard]] inline bool open() { return extras_menu::page::get(extras_menu::page::kBAch) != 0u; }

    void readRows(); // when the page opens, and after a loaded save state
    [[nodiscard]] uint32_t rowCount(); // of the open group
    [[nodiscard]] uint32_t earned();
    [[nodiscard]] uint32_t total();
    void turn(bool back); // to the group before or after

    void addReset(extras_menu::page::Run &run, R5900Context *ctx); // before the windows open
    void listTables(extras_menu::page::Table &table, uint32_t &texts);
    void stampTables(extras_menu::page::Table &table, uint32_t &texts);
    void addIcons(extras_menu::page::Run &run); // once they are open
    [[nodiscard]] extras_menu::page::Place listPlace();
    [[nodiscard]] extras_menu::page::Place stampPlace();
    void addClose(extras_menu::page::Run &run);
    void giveBack(); // the windows' own classes, for the Sound Test

    void addTitle(extras_menu::page::Run &run);  // the stamps and the band
    void addRows(extras_menu::page::Run &run);
    void addDetail(extras_menu::page::Run &run); // the box under the list
    void addNotice(extras_menu::page::Run &run); // in the left panel: cheats are on
}
