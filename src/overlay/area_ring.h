#pragma once
// The small map's picture (area_map.h) as a list for the native renderer's present: the ring in the lower right corner with the plan
// turned under it. The plan and the sheet of signs are textures that seldom change; a frame is a few triangles. Own drawing, no game art.
#include "../area_map.h"
#include "../render/render_device.h"

#include <cstdint>
#include <memory>
#include <vector>

namespace toa::overlay
{
    // Where the ring goes: a circle in pixels of the present area. aspect: the picture's shape in the area (<= 0: all of it).
    struct RingPlace
    {
        float x = 0, y = 0, radius = 0, unit = 0; // unit: one of 1080 lines
        [[nodiscard]] bool empty() const { return radius <= 0; }
        [[nodiscard]] float top() const { return y - radius - 10.0f * unit; }
        [[nodiscard]] float right() const { return x + radius + 10.0f * unit; }
    };
    [[nodiscard]] RingPlace ringPlace(uint32_t areaWidth, uint32_t areaHeight, float aspect);

    // Rim, arrow and signs for one unit size, RGBA with straight alpha.
    struct SignSheet
    {
        float unit = 0;
        uint32_t width = 0, height = 0;
        std::shared_ptr<const std::vector<uint8_t>> rgba;
    };
    [[nodiscard]] SignSheet makeSignSheet(float unit);

    struct RingIds
    {
        uint64_t plan = 0, sheet = 0, white = 0; // texture ids
        uint64_t sheetVersion = 0;
        std::shared_ptr<const std::vector<uint8_t>> whitePixels; // 2 x 2
    };
    // nullptr: nothing to draw.
    [[nodiscard]] std::shared_ptr<const render::OverlayList> ringList(const area_map::View &view, const RingPlace &place, const SignSheet &sheet,
                                                                      const RingIds &ids, uint32_t areaWidth, uint32_t areaHeight);
}
