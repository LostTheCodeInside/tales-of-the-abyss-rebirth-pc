#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

// The party's faces for the victory strip. The game keeps one packed file of them (BTL_FACE00 to 02.SLZ) in its memory: 00 with the
// long-haired Luke, 01 with the short-haired one, 02 with Asch in his place. The game's thread copies the packed bytes when a victory
// line starts, the overlay's thread unpacks them.
namespace toa::victory_faces
{
    inline constexpr int kExpression = 3;      // 0 normal, 1 shouting, 2 hurt, 3 smiling
    inline constexpr uint32_t kSide = 52u;     // a face: a square without the slanted right edge of the game's picture
    inline constexpr size_t kCharacters = 7u;

    struct Block
    {
        std::vector<uint8_t> packed;
        uint32_t file = 0u;
    };

    // The file the game holds now (`holder` = address of the pointer to its owner), or null when there is none or it does not fit.
    // The same bytes as in `last` give `last` back.
    std::shared_ptr<const Block> take(const uint8_t *ram, size_t ramSize, uint32_t holder, const std::shared_ptr<const Block> &last);

    // Straight RGBA8, kSide x kSide, by character number - 1; null for a character the file does not have. All null when it is damaged.
    using Face = std::shared_ptr<const std::vector<uint8_t>>;
    std::array<Face, kCharacters> decode(const Block &block, int expression = kExpression);
}
