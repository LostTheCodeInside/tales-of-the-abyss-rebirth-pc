#pragma once
// The marks inside a town or a dungeon: which character, floor trigger or door of the present map takes the story, or an open side
// quest, on (area_goals_table.h, out of the event scripts). A goal in another map: the doors that lead there, by the scripts' own doors;
// in a dungeon only if the goal is right behind the one door. No rule fits: no mark. Pure; the unit test runs it on the whole table.
#include "area_goals_table.h"

#include <algorithm>
#include <cstdint>
#include <span>
#include <vector>

namespace toa::area_goals
{
    constexpr uint32_t kFarthestDoor = 4u; // doors between the player and a goal in a town
    constexpr size_t kMostMarks = 4u;      // of one step; more of them is a riddle, not a place to go to

    struct Part // an open part of a side quest that is shown
    {
        uint8_t part = 0u;
        bool lastChance = false;
        uint8_t quest = 0u; // whose part it is
        bool operator==(const Part &) const = default;
    };
    struct Goal
    {
        enum class Target : uint8_t
        {
            Character,
            Trigger, // on the floor; doors too
        } target = Target::Trigger;
        uint16_t id = 0u;
        bool story = false, lastChance = false;
        uint8_t of = 0u;    // the quest, or kStory: spots of one goal that stand together get one mark
        uint32_t step = 0u; // how far that is: the progress counter, or which of the quest's parts are open
        bool operator==(const Goal &) const = default;
    };

    [[nodiscard]] inline bool holds(const Spot &s, uint32_t progress, std::span<const uint8_t> flags)
    {
        return progress >= s.from && progress <= s.to && std::all_of(s.flags.begin(), s.flags.end(), [&](int16_t f) {
            const uint32_t n = uint32_t(f < 0 ? -f : f);
            return n == 0u || (n / 8u < flags.size() && ((flags[n / 8u] >> (n & 7u) & 1u) != 0u) == (f > 0));
        });
    }
    [[nodiscard]] inline bool dungeon(uint32_t map) { return std::binary_search(std::begin(kDungeons), std::end(kDungeons), uint16_t(map)); }
    [[nodiscard]] inline std::span<const Door> doorsOf(uint32_t map)
    {
        const auto [a, b] = std::equal_range(std::begin(kDoors), std::end(kDoors), Door{uint16_t(map), 0u, 0u},
                                             [](const Door &x, const Door &y) { return x.map < y.map; });
        return {a, b};
    }

    // How many doors from one map to another (kFarthestDoor + 1: too far, or no way).
    struct Way
    {
        uint16_t map;
        uint32_t doors;
    };
    [[nodiscard]] inline std::vector<Way> waysFrom(uint32_t map)
    {
        std::vector<Way> ways{{uint16_t(map), 0u}};
        for (size_t i = 0u; i < ways.size(); ++i)
        {
            const Way w = ways[i];
            if (w.doors == kFarthestDoor || (w.doors != 0u && dungeon(w.map)))
                continue;
            for (const Door &d : doorsOf(w.map))
                if (std::none_of(ways.begin(), ways.end(), [&](const Way &x) { return x.map == d.to; }) &&
                    (w.doors == 0u || (!dungeon(map) && !dungeon(d.to))))
                    ways.push_back({d.to, w.doors + 1u});
        }
        return ways;
    }
    [[nodiscard]] inline uint32_t doorsTo(std::span<const Way> ways, uint32_t map)
    {
        const auto w = std::find_if(ways.begin(), ways.end(), [&](const Way &x) { return x.map == map; });
        return w == ways.end() ? kFarthestDoor + 1u : w->doors;
    }

    // Everything to mark in `map`, the most important last. `story`: the star is wanted.
    [[nodiscard]] inline std::vector<Goal> goalsIn(uint32_t map, uint32_t progress, std::span<const uint8_t> flags, std::span<const Part> parts, bool story)
    {
        std::vector<Goal> goals;
        const std::vector<Way> ways = waysFrom(map);
        const auto mark = [&](uint8_t part, bool lastChance, uint8_t of, uint32_t step)
        {
            uint32_t nearest = kFarthestDoor + 1u;
            for (const Spot &s : kSpots)
                if (s.part == part && holds(s, progress, flags))
                    nearest = std::min(nearest, doorsTo(ways, s.map));
            if (nearest > kFarthestDoor)
                return;
            std::vector<Goal> found;
            const auto add = [&](Goal::Target target, uint16_t id)
            {
                const Goal g{target, id, part == kStory, lastChance, of, step};
                if (std::find(found.begin(), found.end(), g) == found.end())
                    found.push_back(g);
            };
            for (const Spot &s : kSpots)
            {
                if (s.part != part || !holds(s, progress, flags) || doorsTo(ways, s.map) != nearest)
                    continue;
                if (nearest == 0u)
                {
                    if (s.kind != Arrive)
                        add(s.kind == Talk ? Goal::Target::Character : Goal::Target::Trigger, s.id);
                    continue;
                }
                for (const Door &d : doorsOf(map))
                    if (d.to == s.map || (nearest > 1u && !dungeon(d.to) && doorsTo(waysFrom(d.to), s.map) == nearest - 1u))
                        add(Goal::Target::Trigger, d.id);
            }
            if (found.size() > (nearest != 0u && dungeon(map) ? 1u : kMostMarks))
                return;
            for (const Goal &f : found)
                if (std::find(goals.begin(), goals.end(), f) == goals.end())
                    goals.push_back(f);
        };
        const auto stepOf = [&](uint8_t quest)
        {
            uint32_t step = 0u;
            for (const Part &p : parts)
                if (p.quest == quest)
                    step = step * 229u + p.part + 1u;
            return step;
        };
        for (const bool last : {false, true})
            for (const Part &p : parts)
                if (p.lastChance == last)
                    mark(p.part, last, p.quest, stepOf(p.quest));
        if (story)
            mark(kStory, false, kStory, progress);
        return goals;
    }
}
