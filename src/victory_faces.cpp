#include "victory_faces.h"
#include "game_lzss.h"

#include <algorithm>
#include <cstring>
#include <utility>

namespace toa::victory_faces
{
    namespace
    {
        using lzss::le32;

        constexpr uint32_t kOwnerFile = 0x200ECu, kOwnerNumber = 0x200F0u; // 0x22FC80: 0 while the game loads another file
        constexpr uint32_t kFiles = 3u, kMaxPacked = 128u << 10;

        // Unpacked: the number of offsets, the offsets of six TIM2 files, the end. Four pictures each, one per expression.
        constexpr uint32_t kUnpacked = 0x22660u, kOffsets = 7u, kGroups = 6u, kPictures = 4u;
        constexpr uint32_t kFileHeader = 16u, kPictureHeader = 48u, kClut = 1024u;
        constexpr uint32_t kWidth = 64u, kHeight = 64u; // the face; a wider picture (Anise) has it on its right
        constexpr uint32_t kLeft = 8u, kTop = 4u;

        uint32_t le16(const uint8_t *p) { return uint32_t(p[0]) | (uint32_t(p[1]) << 8); }

        bool word(const uint8_t *ram, size_t size, uint32_t address, uint32_t &value)
        {
            if (size < 4u || address > size - 4u)
                return false;
            value = le32(ram + address);
            return true;
        }

        Face face(const std::vector<uint8_t> &file, uint32_t group, uint32_t expression)
        {
            size_t at = le32(file.data() + 4u + 4u * group);
            const size_t end = le32(file.data() + 8u + 4u * group);
            if (end > file.size() || at > end || end - at < kFileHeader)
                return {};
            const uint8_t *head = file.data() + at;
            if (std::memcmp(head, "TIM2", 4u) != 0 || head[4] != 4u || head[5] != 0u || le16(head + 6u) != kPictures)
                return {};
            at += kFileHeader;
            for (uint32_t k = 0u;; ++k)
            {
                if (end - at < kPictureHeader)
                    return {};
                const uint8_t *p = file.data() + at;
                const uint32_t total = le32(p), clut = le32(p + 4u), image = le32(p + 8u), width = le16(p + 20u), height = le16(p + 22u);
                // 8 bits, one palette of 256 RGBA32 colours in the GS's swizzled order (clut type 3)
                if ((width != kWidth && width != 2u * kWidth) || height != kHeight || image != width * height || clut != kClut ||
                    le16(p + 12u) != kPictureHeader || le16(p + 14u) != 256u || p[18] != 3u || p[19] != 5u ||
                    total != kPictureHeader + image + clut || total > end - at)
                    return {};
                if (k < expression)
                {
                    at += total;
                    continue;
                }
                const uint8_t *texels = p + kPictureHeader, *colours = texels + image;
                auto out = std::make_shared<std::vector<uint8_t>>(size_t(kSide) * kSide * 4u);
                uint8_t *to = out->data();
                // Opaque is 0x80, or 0xFF in a palette that goes above it (Tear); the game halves those (gs_tex_disc.cpp, decodeTim2).
                bool halved = false;
                for (uint32_t i = 3u; i < kClut; i += 4u)
                    halved = halved || colours[i] > 0x80u;
                for (uint32_t y = 0u; y < kSide; ++y)
                    for (uint32_t x = 0u; x < kSide; ++x, to += 4)
                    {
                        const uint32_t i = texels[(kTop + y) * width + width - kWidth + kLeft + x];
                        const uint8_t *c = colours + 4u * ((i & 0xE7u) | ((i & 8u) << 1) | ((i & 16u) >> 1));
                        std::copy_n(c, 3, to);
                        const uint32_t alpha = !halved ? c[3] : c[3] == 0xFFu ? 0x80u : c[3] / 2u;
                        to[3] = uint8_t(alpha * 255u / 0x80u);
                    }
                return out;
            }
        }
    }

    std::shared_ptr<const Block> take(const uint8_t *ram, size_t ramSize, uint32_t holder, const std::shared_ptr<const Block> &last)
    {
        uint32_t owner = 0u, at = 0u, number = 0u, packed = 0u, unpacked = 0u;
        if (!word(ram, ramSize, holder, owner) || (owner &= 0x1FFFFFFFu) == 0u || !word(ram, ramSize, owner + kOwnerFile, at) ||
            (at &= 0x1FFFFFFFu) == 0u || !word(ram, ramSize, owner + kOwnerNumber, number) || number >= kFiles || at >= ramSize ||
            !lzss::header(ram, ramSize, at, packed, unpacked) || ram[at] != 3u || packed > kMaxPacked || unpacked != kUnpacked ||
            ramSize - at < 9u + size_t(packed))
            return {};
        const uint8_t *from = ram + at;
        const size_t size = 9u + size_t(packed);
        if (last && last->file == number && last->packed.size() == size && std::memcmp(last->packed.data(), from, size) == 0)
            return last;
        auto block = std::make_shared<Block>();
        block->packed.assign(from, from + size);
        block->file = number;
        return block;
    }

    std::array<Face, kCharacters> decode(const Block &block, int expression)
    {
        std::array<Face, kCharacters> faces{};
        std::vector<uint8_t> file;
        uint32_t packed = 0u, unpacked = 0u;
        if (block.file >= kFiles || expression < 0 || uint32_t(expression) >= kPictures ||
            !lzss::header(block.packed.data(), block.packed.size(), 0u, packed, unpacked) || unpacked != kUnpacked ||
            !lzss::unpack(block.packed.data(), block.packed.size(), 0u, file) || file.size() != kUnpacked || le32(file.data()) != kOffsets)
            return faces;
        std::array<Face, kGroups> groups{};
        for (uint32_t g = 0u; g < kGroups; ++g)
            if (!(groups[g] = face(file, g, uint32_t(expression))))
                return faces; // one damaged picture: none of them is trusted
        std::copy(groups.begin(), groups.end(), faces.begin());
        if (block.file == 2u)
            faces[6] = std::exchange(faces[0], Face{}); // Asch in Luke's place
        return faces;
    }
}
