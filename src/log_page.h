#pragma once
// The dialogue log on screen (GitHub issue 11): the third tab of the camp menu's Extras (extras_menu.cpp), and the same list
// alone over a talk, a cutscene or a skit, with SELECT or F6. log_page.cpp opens it there and holds the scene behind it.
#include "extras_page.h"

#include <string>

class PS2Runtime;

namespace toa::log_page
{
    void install(PS2Runtime &runtime);
    [[nodiscard]] bool asked(const uint8_t *ram); // once a frame: SELECT let go with nothing else held, or F6

    // The list, for extras_menu's runs. Its first row on screen is kBTop of the tab.
    void readRows();
    [[nodiscard]] uint32_t rowCount();
    [[nodiscard]] uint32_t visibleRows();
    void clampTop();
    bool scroll(uint32_t repeat); // the pad's repeating buttons; false: nothing moved
    void addReset(extras_menu::page::Run &run, R5900Context *ctx); // before the window opens
    void tables(extras_menu::page::Table &table, uint32_t &texts);
    [[nodiscard]] extras_menu::page::Place place();
    // How wide the game draws a text in this font, and the bytes of the letter at `i`.
    [[nodiscard]] float width(const std::string &s, uint32_t fontWidth);
    [[nodiscard]] size_t letterBytes(const std::string &s, size_t i);
    void addTitle(extras_menu::page::Run &run);
    void addHold(extras_menu::page::Run &run);    // over a talk, once the page opens: a question's hand and the windows of the map go
    void addRelease(extras_menu::page::Run &run); // when it closes: they can show again
    void addRows(extras_menu::page::Run &run);
}
