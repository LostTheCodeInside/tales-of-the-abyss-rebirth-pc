#include "extras_label.h"

#include "fmv/disc.h"
#include "ps2_fps_bar.h"

#include <array>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>

namespace toa::extras_label
{
namespace
{
    constexpr uint32_t kTexW = 128u, kTexH = 32u, kPicture = 53u, kPicW = 256u, kPicH = 512u;
    constexpr const char *kText = "Extras";

    // Rows of the picture, one after another, to the label.
    struct Part { uint8_t to, from, width, count, top; uint16_t row; int8_t step; };
    // USA, "Extras": E = the top of an F on the foot of an L; x = half of a v and its mirror; t, r, a and s as they are.
    constexpr Part kUsa[] = {
        {32, 148, 7, 10, 2, 247, 1}, {32, 36, 7, 2, 12, 236, 1},
        {41, 53, 8, 4, 5, 210, 2},   {41, 53, 8, 1, 9, 217, 0}, {41, 53, 8, 4, 10, 216, -2},
        {50, 32, 5, 11, 3, 189, 1},  {56, 39, 5, 9, 5, 191, 1}, {62, 46, 7, 9, 5, 191, 1}, {68, 75, 8, 9, 5, 268, 1},
    };
    // Japan, the word for "encore": a, n, ko, the long mark and ru, whole letters of other labels.
    constexpr Part kJapan[] = {
        {17, 70, 13, 17, 1, 149, 1}, {32, 33, 12, 17, 1, 243, 1}, {46, 54, 12, 17, 1, 149, 1},
        {60, 46, 13, 16, 2, 225, 1}, {75, 75, 15, 17, 1, 167, 1},
    };
    struct Layout
    {
        const Part *begin, *end;
        uint8_t paper;        // the picture's clear colour
        uint64_t fingerprint; // FNV-1a over the pixels the parts read, in this order
    };
    constexpr Layout kLayouts[] = {{std::begin(kUsa), std::end(kUsa), 1u, 0x2617c379eebb574bu}, {std::begin(kJapan), std::end(kJapan), 0u, 0x8659a073ca8b8493u}};

    uint32_t u32(const uint8_t *p)
    {
        uint32_t v = 0u;
        std::memcpy(&v, p, 4u);
        return v;
    }
    uint16_t u16(const uint8_t *p)
    {
        uint16_t v = 0u;
        std::memcpy(&v, p, 2u);
        return v;
    }

    // One 4-bit picture with a 16-colour RGBA32 palette and no GS registers, as the console's tools write it.
    std::vector<uint8_t> wrap(const std::array<uint8_t, kTexW * kTexH> &px, const std::array<uint8_t, 64> &clut)
    {
        constexpr uint8_t kFile[16] = {'T', 'I', 'M', '2', 4, 0, 1, 0};
        constexpr uint8_t kHeader[0x30] = {0x70, 0x08, 0, 0, 0x40, 0, 0, 0, 0x00, 0x08, 0, 0, 0x30, 0, 0x10, 0,
                                           0x00, 0x01, 0x03, 0x04, kTexW, 0, kTexH, 0};
        std::vector<uint8_t> t(std::begin(kFile), std::end(kFile));
        t.insert(t.end(), std::begin(kHeader), std::end(kHeader));
        for (size_t i = 0u; i < px.size(); i += 2u)
            t.push_back(static_cast<uint8_t>((px[i] & 15u) | (px[i + 1u] << 4)));
        t.insert(t.end(), clut.begin(), clut.end());
        return t;
    }
}

Built build(const uint8_t *file, size_t size)
{
    Built built;
    built.why = "the menu file is not the expected one";
    if (size < 16u || std::memcmp(file, "TIM2", 4u) != 0 || u16(file + 6u) <= kPicture)
        return built;
    size_t at = file[5] == 0u ? 16u : 128u;
    for (uint32_t i = 0u; i < kPicture; ++i)
    {
        if (at + 24u > size || u32(file + at) < 24u)
            return built;
        at += u32(file + at);
    }
    if (at + 24u > size)
        return built;
    const uint8_t *p = file + at;
    const uint32_t clutBytes = u32(p + 4u), imageBytes = u32(p + 8u), header = u16(p + 12u);
    if (imageBytes != kPicW * kPicH / 2u || clutBytes < 64u || (p[18] & 0x3Fu) != 3u || p[19] != 4u || u16(p + 20u) != kPicW ||
        u16(p + 22u) != kPicH || at + size_t{header} + imageBytes + clutBytes > size)
        return built;
    const uint8_t *image = p + header;
    std::string hashes;
    for (const Layout &layout : kLayouts)
    {
        std::array<uint8_t, kTexW * kTexH> px;
        px.fill(layout.paper);
        uint64_t hash = 0xCBF29CE484222325u;
        for (const Part *part = layout.begin; part != layout.end; ++part)
            for (uint32_t r = 0u; r < part->count; ++r)
                for (uint32_t c = 0u; c < part->width; ++c)
                {
                    const uint32_t n = static_cast<uint32_t>(part->row + part->step * static_cast<int>(r)) * kPicW + part->from + c;
                    const uint8_t v = image[n >> 1] >> (4u * (n & 1u)) & 15u;
                    hash = (hash ^ v) * 0x100000001B3u;
                    if (v != layout.paper)
                        px[(part->top + r) * kTexW + part->to + c] = v;
                }
        if (hash == layout.fingerprint)
        {
            std::array<uint8_t, 64> clut;
            std::memcpy(clut.data(), image + imageBytes, clut.size());
            built.tim2 = wrap(px, clut);
            built.why.clear();
            return built;
        }
        char text[24];
        std::snprintf(text, sizeof text, " %016llx", static_cast<unsigned long long>(hash));
        hashes += text;
    }
    built.why = "the menu's letters are different:" + hashes;
    return built;
}

Built buildPlain()
{
    constexpr uint32_t kGlyphW = 7u, kGlyphH = 10u, kAdvance = kGlyphW + 1u;
    std::array<uint8_t, kTexW * kTexH> px;
    px.fill(uint8_t{0u}); // clear
    const uint32_t left = (kWidth - static_cast<uint32_t>(std::strlen(kText)) * kAdvance) / 2u, top = (kHeight - kGlyphH) / 2u;
    for (uint32_t c = 0u; kText[c] != '\0'; ++c)
    {
        const uint8_t *glyph = ps2_fps_bar::kBig[static_cast<uint8_t>(kText[c]) - 32u];
        for (uint32_t y = 0u; y < kGlyphH; ++y)
            for (uint32_t x = 0u; x < kGlyphW; ++x)
                if ((glyph[y] >> (kGlyphW - 1u - x) & 1u) != 0u)
                    px[(top + y) * kTexW + left + c * kAdvance + x] = 2u;
    }
    std::array<uint8_t, 64> clut{}; // RGBA; 0x80 is opaque
    constexpr uint8_t kInk[4] = {0x4A, 0x36, 0x1E, 0x80};
    std::memcpy(clut.data() + 2u * 4u, kInk, 4u);
    Built built;
    built.tim2 = wrap(px, clut);
    return built;
}

std::vector<uint8_t> readMenu(const std::filesystem::path &discImage, std::string &why)
{
    constexpr uint64_t kMaxBytes = 8u << 20;
    toa::fmv::DiscFile file;
    if (!toa::fmv::findCvmFile(discImage, "TO7ROOT.CVM", "_S_MENU.TM2", file, why))
        return {};
    std::vector<uint8_t> data;
    if (file.size != 0u && file.size <= kMaxBytes)
    {
        data.resize(static_cast<size_t>(file.size));
        std::ifstream in(discImage, std::ios::binary);
        in.seekg(static_cast<std::streamoff>(file.offset));
        in.read(reinterpret_cast<char *>(data.data()), static_cast<std::streamsize>(data.size()));
        if (in)
            return data;
    }
    why = "_S_MENU.TM2 could not be read from the disc image";
    return {};
}
}
