// The world map's own ground textures through the esrgan network (world-plus-1223; PS2X_NATIVE_WORLD_ESRGAN: on by default with esrgan on Windows, =0 off;
// elsewhere off, =1 on).
//
// The class rules (esrganRule, the renderer's magnification) keep most of the world map's ground on xBRZ: grass, sand, sea and
// shore have 16 colours, and the magnification is judged once, at the first sight, which may be from the air. These textures are
// known by their content instead (gs_tex_world_list.inc) and always get a network copy made for ground (worldMapCopy):
//  - A texture that repeats is given its other side as a border (EsrganBorder), so the copy repeats without a seam.
//  - The network returns ground paler (about 5 of 255) and without its fine speckle. worldMapFinish compares the copy with
//    the game's texels: the colour is put back in full, the lost detail by half (all of it would bring the texel grid back).
//  - worldMapStrong then adds the texture's own fine detail once more, so the ground looks crisp (the player's choice of three looks, 12-23).
// It takes the place of the texture's xBRZ copy and of a class copy. Its key in the caches is its own (worldMapKey), so a copy made another way is never read
// for one, and a class copy of an older version on disk is shown until the new one is made.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iterator>
#include <vector>

#include "gs_tex_world_soft.h"

namespace toa::render
{
    inline bool worldMapOn()
    {
#if defined(_WIN32)
        constexpr bool kDefault = true;
#else
        constexpr bool kDefault = false; // the AI textures are offered on Windows only
#endif
        const char *v = std::getenv("PS2X_NATIVE_WORLD_ESRGAN");
        return v && *v ? *v != '0' : kDefault;
    }

    struct WorldMapTexture
    {
        uint64_t hash; // texContentHash of its texels
        uint16_t width, height;
    };
    inline constexpr WorldMapTexture kWorldMapTextures[] = {
#include "gs_tex_world_list.inc"
    };
    constexpr const char *kWorldMapCvm = "TO7FIELD.CVM"; // where the disc has them all

    inline bool worldMapTexture(uint64_t contentHash, uint32_t width, uint32_t height)
    {
        const auto it = std::lower_bound(std::begin(kWorldMapTextures), std::end(kWorldMapTextures), contentHash,
                                         [](const WorldMapTexture &t, uint64_t hash) { return t.hash < hash; });
        return (it != std::end(kWorldMapTextures) && it->hash == contentHash && it->width == width && it->height == height) || worldSoftTexture(contentHash, width, height);
    }

    // `wrap`: the kTexUpscaleWrapU / V bits the copy was made for. kWorldMapRecipe: another number is another copy.
    constexpr uint64_t kWorldMapRecipe = 2u;
    inline uint64_t worldMapKey(uint64_t contentHash, uint8_t wrap)
    {
        return contentHash ^ (0x9E3779B97F4A7C15ull * (kWorldMapRecipe * 4u + (wrap & 3u) + 1u));
    }
    constexpr uint8_t kWorldMapDiscWrap = 3u; // every one of them repeats both ways on the disc: what the copies made ahead of play are for

    // From the network's 4x picture (made with a border for `wrap`) to the copy at `scale`: box-filtered down, then the two steps below.
    void worldMapCopy(const uint32_t *x4, const uint32_t *texels, uint32_t width, uint32_t height, uint8_t wrap, uint32_t scale, std::vector<uint32_t> &copy, bool strong = true);

    // `copy`: scale width x scale height RGBA8 made from `texels` (width x height). See above; its alpha stays.
    void worldMapFinish(const uint32_t *texels, uint32_t width, uint32_t height, uint8_t wrap, uint32_t scale, std::vector<uint32_t> &copy);

    // The texture's own fine detail (each texel's brightness against the mean of the 5 x 5 around it), added kWorldStrong times. A difference over
    // kWorldStrongLimit (of 255) is an edge, not detail, and gets less and less, so no edge grows a halo.
    constexpr float kWorldStrong = 2.0f, kWorldStrongLimit = 12.0f;
    void worldMapStrong(const uint32_t *texels, uint32_t width, uint32_t height, uint8_t wrap, uint32_t scale, std::vector<uint32_t> &copy);
}
