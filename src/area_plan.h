#pragma once
// The plan of a town or dungeon map for the small map (area_map.h): the floor the player can reach, from the game's own collision
// model as it lies in memory while the map is up. Pure: bytes in, plan and picture out; no guest, no clock; tested alone.
//
// The model ("CB7 "): +8 number of parts, from +0x10 one record of 24 bytes a part: type, flag, u16 points, u16 normals, u16 triangles, then
// the offsets of the points (3 floats, y up), the normals and the triangles (12 bytes; the first three u16 are its points).
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace toa::area_map
{
    struct Point
    {
        float x = 0, y = 0, z = 0;
    };

    // The walkable floor on a grid. A cell may have several floors above each other.
    struct Plan
    {
        uint32_t width = 0, height = 0; // cells; along x and along z
        float x0 = 0, z0 = 0, cell = 1; // the corner of cell (0, 0) and a cell's side, in the game's units
        std::vector<uint32_t> first;    // width * height + 1: a cell's floors in `floors`
        std::vector<float> floors;      // their heights, rising within a cell
        std::vector<float> edge;        // per cell: units to the plan's edge, negative inside; smoothed
        float reach = 0;                // the longer side of what can be reached
        [[nodiscard]] bool empty() const { return floors.empty(); }
        // Is there a floor near this height within `around` units?
        [[nodiscard]] bool holds(const Point &at, float around) const;
    };

    // `from`: points the player gets to (their own place, the doors). Only floor connected with one of them is in the plan.
    // Empty when the bytes are not a model, it has no such floor, or `stop` was set.
    [[nodiscard]] Plan makePlan(std::span<const uint8_t> model, std::span<const Point> from, const std::atomic<bool> *stop = nullptr);

    // Heights of a whole model size: 0 when the header is not a model's.
    [[nodiscard]] uint32_t modelSize(std::span<const uint8_t> header);

    // The plan as a picture, RGBA with straight alpha and an empty border: one texel is `texel` units.
    // `height`: floors above it are lighter, floors under it darker; of several floors the nearest is taken.
    struct PlanPicture
    {
        uint32_t width = 0, height = 0;
        float x0 = 0, z0 = 0, texel = 1;
        std::vector<uint8_t> rgba;
    };
    [[nodiscard]] PlanPicture paintPlan(const Plan &plan, float height, float texel, float line);
}
