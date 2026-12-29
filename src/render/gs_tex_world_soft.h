// The ground under the towns of the world map through the esrgan network (hdworld-1227; PS2X_NATIVE_WORLD_SOFT=0 off, and off with PS2X_NATIVE_WORLD_ESRGAN).
//
// The rest of the ground (gs_tex_world.h) has one alpha everywhere. These pictures fade out at their edge into the ground around them, and the network makes a line of its own out
// of a soft edge. So it sees their colours only, carried on past the edge, and the alpha is enlarged smoothly by itself. Everything else is as for the rest of the ground.
//
// Left out, seen beside the game's: a palm leaf and a snow edge (their edge moves), haze, smoke and lightning (nothing to gain).
#pragma once

#include <cstdint>
#include <vector>

namespace toa::render
{
    struct WorldSoftTexture
    {
        uint64_t hash; // texContentHash of its texels, the same on both discs
        uint16_t width, height;
    };
    inline constexpr WorldSoftTexture kWorldSoftTextures[] = {
        {0x2b1bee96b5c6c40dull, 256, 256}, // F_sym_chu_00
        {0x72074c2eacbcf6e5ull, 128, 128}, // F_sai_02
        {0x98c0c1864ee3c6aaull, 128, 128}, // F_sno01
        {0xaaaa044e42c3834dull, 256, 256}, // F_sno01
        {0xb2201d2d3ad3e1d6ull, 256, 256}, // F_sai_02
        {0xbaccb969c6b248c8ull, 256, 256}, // F_oas_00
        {0xc35cd408e5c73a6full, 128, 128}, // F_x_orp_n02
        {0xcebcea110aaeeca2ull, 256, 256}, // F_ani02b
        {0xd8ab91b9baeb53f4ull, 128, 128}, // F_for_ground_s
        {0xf2036ac150702d86ull, 128, 128}, // F_for_ground_n
        {0xfcc0d8e39476fb23ull, 128, 128}, // F_ani_A01
    };

    bool worldSoftOn();
    bool worldSoftTexture(uint64_t contentHash, uint32_t width, uint32_t height);
    // Of these texels: `filled` has their colours, with a texel of alpha 0 taking those of its neighbours, and one alpha everywhere. False: not one of them.
    bool worldSoftFill(const uint32_t *texels, uint32_t width, uint32_t height, std::vector<uint32_t> &filled);
    // The alpha of `texels` at `scale`, into `copy` (scale width x scale height).
    void worldSoftAlpha(const uint32_t *texels, uint32_t width, uint32_t height, uint32_t scale, std::vector<uint32_t> &copy);
}
