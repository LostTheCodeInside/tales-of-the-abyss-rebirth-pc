#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

// the title labels "NEW GAME +", "LOAD GAME" and "EXTRAS" in the retail label style, built at
// run time from the player's own S_ToA_logo.tm2 (pictures 3-12: the retail NEW GAME / CONTINUE / CONFIG / SOUND TEST
// / GAME RECORD labels, selected and unselected, one shared 16-colour CLUT). Nothing of the art is in the source or
// the exe: only which glyph rectangles to take, where to put them and how to draw L, + and X.
namespace toa::title_labels
{
    // Selected then unselected for each of NEW GAME +, LOAD GAME and EXTRAS, in that order.
    inline constexpr uint32_t kPictureCount = 6u;

    // A TIM2 with 256x32 4-bit pictures, each with picture 3's header and CLUT.
    // Returns empty + `why` when the source is not the expected file
    // (for example, a patched logo). The caller then uses buildPlain().
    struct Built
    {
        std::vector<uint8_t> tim2;
        std::string why;
    };
    Built build(const uint8_t *logoTm2, size_t size);
    // The same pictures without any disc data: the port's own bitmap font (ps2_fps_bar.h), white / grey with a dark
    // outline. The fallback for a logo file that is not the expected one; it cannot fail.
    Built buildPlain();
    // S_TOA_LOGO.TM2 read from TO7ROOT.CVM of the player's disc image; empty + `why` on failure.
    std::vector<uint8_t> readLogo(const std::filesystem::path &discImage, std::string &why);

    // The composed pictures as one byte per pixel (256x32 each, CLUT indices), for tests.
    // Empty when the source does not match.
    std::vector<std::vector<uint8_t>> composeIndices(const uint8_t *logoTm2, size_t size, std::string &why);
}
