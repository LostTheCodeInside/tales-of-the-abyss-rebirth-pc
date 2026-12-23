#pragma once
// The word "Extras" (Japanese disc: the word for "encore") for the camp menu's Library rows (extras_menu), put together at run time from letters of the player's
// own menu file (_S_MENU.TM2, picture 53: the small labels of those rows). Nothing of the art is in the source: only
// which rectangles to take and where to put them.
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace toa::extras_label
{
    constexpr uint32_t kWidth = 108u, kHeight = 18u; // the size of a row's label

    struct Built
    {
        std::vector<uint8_t> tim2; // one picture of 128 x 32, 4 bit, the label at its top left
        std::string why;           // why it is empty
    };
    // From the bytes of _S_MENU.TM2; empty when the letters are not the ones this was written for.
    Built build(const uint8_t *menuTm2, size_t size);
    // The same picture with the port's own font: always works.
    Built buildPlain();
    // _S_MENU.TM2 read from TO7ROOT.CVM of the player's disc image; empty + why on failure.
    std::vector<uint8_t> readMenu(const std::filesystem::path &discImage, std::string &why);
}
