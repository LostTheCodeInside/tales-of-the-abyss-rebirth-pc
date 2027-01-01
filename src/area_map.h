#pragma once
// The small map of towns and dungeons (toa.ini [Game] SmallMap, PS2X_SMALL_MAP; default on): what it shows. The plan comes from the
// collision model of the present map and is made on a thread of its own; the player's place, the camera, the doors, the people and the save point are read live.
// Reads the game's memory only. Main thread. The picture: overlay/area_ring.h.
#include "area_plan.h"

#include <cstdint>
#include <memory>
#include <vector>

class PS2Runtime;

namespace toa::area_map
{
    enum class Sign : uint8_t // a later one is drawn over an earlier one
    {
        Person, // somebody to talk to
        Door,
        WorldExit,
        Bed,
        Shop,
        SavePoint,
        SideQuest, // from here on: marks, they never leave the ring
        LastChance,
        Story,
    };
    constexpr int kSigns = int(Sign::Story) + 1;
    struct Dot
    {
        float x = 0, z = 0;
        Sign sign = Sign::Door;
    };
    struct View
    {
        float opacity = 0;      // 0: no map now
        float x = 0, z = 0;     // the player, the ring's middle
        float heading = 0;      // where the camera looks (up on the map), radians
        float face = 0;         // where the player looks, seen from up, clockwise
        float radius = 0;       // units from the middle to the rim
        std::vector<Dot> dots;  // in the order of their signs
        std::shared_ptr<const PlanPicture> picture;
        std::shared_ptr<const std::vector<uint8_t>> pixels; // the picture's
        uint64_t version = 0;   // of the picture
    };

    void install(PS2Runtime &runtime);
    void setLive(bool on); // the row in the game's Config, by way of port_overlay.cpp
    [[nodiscard]] bool on();
    void took(double microseconds); // PS2X_SMALL_MAP_LOG=1: what the host frames spent on it, a line now and then

    // Once a host frame. `allowed`: nothing else covers the picture (panel, cards, a cutscene's pill).
    // `ringPixels`: the ring's radius in pixels, for the picture's sharpness.
    [[nodiscard]] const View &frame(bool allowed, float ringPixels);
}
