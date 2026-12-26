// The title screen through the esrgan network (title-esrgan-1224; PS2X_NATIVE_TITLE_ESRGAN: on by default with esrgan on Windows, =0 off): the logo with its lettering
// (S_TOA_LOGO.TM2) and the library behind it (TITLE.PKB).
//
// The usual rules miss them: the logo is taken for text, three of the library's textures are loaded again for every picture, two of the largest are judged from far away in the
// dark. So they are known by their content, as the world map's ground is, get their copy at any place and size (GSRenderer::knownBind), and the network's colours are put back
// (worldMapFinish). The library's paintings are soft, so they get the ground's stronger detail as well; on the logo it puts spots into the white letters. While the library is
// drawn with its copies, the soft half-size picture the game lays over it by distance is left out (GSRenderer::titleBlur; the player's choice of three looks, 12-24).
#pragma once

#include "gs_tex_world.h"

#include <algorithm>
#include <iterator>

namespace toa::render
{
    inline bool titleTexOn()
    {
#if defined(_WIN32)
        constexpr bool kDefault = true;
#else
        constexpr bool kDefault = false; // the AI textures are offered on Windows only
#endif
        const char *v = std::getenv("PS2X_NATIVE_TITLE_ESRGAN");
        return v && *v ? *v != '0' : kDefault;
    }

    // texContentHash, width, height. First the logos: a disc has one of them.
    inline constexpr size_t kTitleLogos = 2u;
    inline constexpr WorldMapTexture kTitleTextures[] = {
        {0xad55bdef92b0e76full, 512, 512}, // the logo, USA
        {0x55c70da2e223e984ull, 512, 512}, // the logo, Japan
        // The library, the same on both discs. Not in it: the stars, the clouds' light (soft alpha) and a plain white one.
        {0x92c8815b97ab39e7ull, 512, 512}, {0x7e2630649beeedeaull, 512, 512}, {0x4405dc141c3b6f49ull, 512, 512}, {0x347e85cc7e2c6637ull, 512, 512},
        {0x8d3a110d3f850f67ull, 512, 512}, {0xa1095755a23588a5ull, 512, 512}, {0xea736c427329e190ull, 512, 512}, {0xb017f34077a5af72ull, 512, 512},
        {0x430fd7b2dd6ee8dcull, 512, 512}, {0x6b2a8751e86476d1ull, 128, 256}, {0x6b23267a84709606ull, 64, 64},
    };
    // Where the disc has them: "CVM/FILE" (forEachDiscTexture), the logo first.
    inline constexpr const char *kTitleFiles[] = {"TO7ROOT.CVM/S_TOA_LOGO.TM2", "TO7MAP.CVM/TITLE.PKB"};

    inline bool titleLogo(uint64_t contentHash)
    {
        return std::any_of(std::begin(kTitleTextures), std::begin(kTitleTextures) + kTitleLogos, [&](const WorldMapTexture &t) { return t.hash == contentHash; });
    }
    inline bool titleTexture(uint64_t contentHash, uint32_t width, uint32_t height)
    {
        for (const WorldMapTexture &t : kTitleTextures)
            if (t.hash == contentHash)
                return t.width == width && t.height == height;
        return false;
    }
    inline bool titleSize(uint32_t width, uint32_t height) { return (width == 512u && height == 512u) || (width == 128u && height == 256u) || (width == 64u && height == 64u); }

    // What was made of the network's picture: a change of it takes a new number, so that no old copy is found.
    constexpr uint64_t kTitleLogoRecipe = 0x54u, kTitleLibraryRecipe = 0x55u;
    inline uint64_t titleKey(uint64_t contentHash, uint8_t wrap)
    {
        const uint64_t recipe = titleLogo(contentHash) ? kTitleLogoRecipe : kTitleLibraryRecipe;
        return contentHash ^ (0x9E3779B97F4A7C15ull * (recipe * 4u + (wrap & 3u) + 1u));
    }
}
