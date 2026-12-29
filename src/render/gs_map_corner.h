// The world map's compass, ring, arrow, view cone, dots and height gauge in high resolution (PS2X_NATIVE_MAP_CORNER, default on, =0 off).
//
// They are small drawings with few colours, shown at about 3 screen pixels a texel at Scale 3. Each is known by the content of its whole texture and is drawn
// again from shapes measured on it (circles, bars, polygons), at the game's places and in the game's colours and see-through. The renderer asks for it as
// for the title's pictures (GSRenderer::knownBind), because flat pictures keep the game's texels otherwise (PS2X_NATIVE_HD_TEXT); a texture that is not known, or a texture pack's,
// is not touched. The land of the maps is the network's (gs_tex_title.h).
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <vector>

namespace toa::render
{
    enum class MapCorner : uint8_t
    {
        None,
        Plate,  // the compass: its plate,
        Needle, // the hub with four arms,
        North,  // and the letters
        East,
        South,
        West,
        Ring,  // the small map: its frame,
        Cone,  // where the camera looks,
        Arrow, // the leader
        Dot,   // a place (the draw colours it)
        Gauge, // the airship's height: the tube
        Dial,  // and the piece on it
    };

    // Texels of the picture per texel of the game's: 4, and 3 for the small map's sheet (256 x 256 with one drawing of it used per palette); less at a small play scale.
    constexpr uint32_t mapCornerScale(uint32_t width, uint32_t height, uint32_t playScale) { return std::min(width >= 256u && height >= 256u ? 3u : 4u, playScale + 1u); }
    // Worth a look at the content: the formats and sizes of the list and of the maps' land.
    constexpr bool mapCornerSize(bool t4, bool t8, uint32_t width, uint32_t height)
    {
        return t4 ? (width == height && (width == 256u || width == 128u || width == 32u || width == 8u)) || (width == 32u && height == 512u) : t8 && width == 128u && height == 128u;
    }

    inline bool mapCornerOn()
    {
        static const bool on = [] {
            const char *v = std::getenv("PS2X_NATIVE_MAP_CORNER");
            return !v || *v != '0';
        }();
        return on;
    }

    // `contentHash`: texContentHash of its texels.
    MapCorner mapCorner(uint64_t contentHash, uint32_t width, uint32_t height);
    // width x height RGBA8 `texels` to `scale` times that; what is not drawn stays the texels'.
    void mapCornerPaint(MapCorner what, const uint32_t *texels, uint32_t width, uint32_t height, uint32_t scale, std::vector<uint32_t> &out);
}
