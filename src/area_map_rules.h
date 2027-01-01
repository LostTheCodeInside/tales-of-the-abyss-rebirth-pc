#pragma once
// The rules of the small map, without the game: the map's trigger list, its doors, how far the ring sees. Tested alone.
#include "area_goals.h"
#include "area_map.h"
#include "area_services_table.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <span>
#include <vector>

namespace toa::area_map
{
    constexpr float kSmallest = 1500.0f;                    // a room that fits the screen gets no map
    constexpr float kNearest = 900.0f, kFarthest = 2600.0f; // the ring's radius in the game's units
    constexpr float kLine = 1.9f;                           // the plan's outline, in pixels of the plan's picture

    [[nodiscard]] inline float viewRadius(float reach) { return std::clamp(reach * 0.42f, kNearest, kFarthest); }
    // Units a pixel of the plan's picture: a little finer than the screen, as it is turned.
    [[nodiscard]] inline float texelFor(float ringPixels, float radius) { return radius / std::max(1.0f, ringPixels) * 0.75f; }
    // A character's degrees -> clockwise from the camera's direction, radians.
    [[nodiscard]] inline float faceOnMap(float degrees, float heading)
    {
        const float f = degrees * 0.017453292f, right = std::sin(f) * std::cos(heading) + std::cos(f) * std::sin(heading);
        return std::atan2(right, std::sin(f) * std::sin(heading) - std::cos(f) * std::cos(heading));
    }

    // The map's list of floor triggers as the game keeps it (it adds and removes them as the story goes).
    constexpr uint32_t kTriggerTable = 8u, kTriggerCount = 0x50u;
    struct Trigger
    {
        uint32_t kind;       // kFree, kEvent, kJump
        int32_t id;
        uint32_t callback;
        uint8_t shape, pad[3]; // 0: a line, 1: three points, 2: four points, 3: a ball
        uint16_t mode;       // of a jump: kToMap, kToWorld, others belong to scenes
        uint16_t entry;
        int32_t map;         // where a jump leads
        int16_t points[14];  // x, y, z each, then the height
    };
    static_assert(sizeof(Trigger) == 0x34u);
    constexpr uint32_t kFree = 0x80808080u, kEvent = 3u, kJump = 100u;
    constexpr uint16_t kToMap = 1u, kToWorld = 3u;
    constexpr int32_t kFirstDoor = 1100, kLastDoor = 1199; // doors with a script of their own are kEvent with these numbers

    [[nodiscard]] inline Point middle(const Trigger &t)
    {
        const int n = t.shape == 3 ? 1 : t.shape == 0 ? 2 : t.shape == 1 ? 3 : 4;
        Point p;
        for (int i = 0; i < n; ++i)
        {
            p.x += float(t.points[i * 3]) / float(n);
            p.y += float(t.points[i * 3 + 1]) / float(n);
            p.z += float(t.points[i * 3 + 2]) / float(n);
        }
        return p;
    }
    [[nodiscard]] inline bool isDoor(const Trigger &t)
    {
        return t.shape <= 3 && ((t.kind == kJump && ((t.mode == kToMap && t.map > 0) || t.mode == kToWorld)) ||
                                (t.kind == kEvent && t.id >= kFirstDoor && t.id <= kLastDoor));
    }

    [[nodiscard]] inline std::span<const Keeper> keepersOf(uint32_t map)
    {
        const auto [from, to] = std::equal_range(std::begin(kKeepers), std::end(kKeepers), Keeper{uint16_t(std::min(map, 0xFFFFu)), 0, {}, false},
                                                 [](const Keeper &a, const Keeper &b) { return a.map < b.map; });
        return {from, to};
    }
    // The sign of a door into this map: a room with a bed is an inn, also if it sells something.
    [[nodiscard]] inline Sign doorSign(uint32_t to)
    {
        Sign sign = Sign::Door;
        for (const Keeper &k : keepersOf(to))
            if (k.room && sign != Sign::Bed)
                sign = k.service == Service::Bed ? Sign::Bed : Sign::Shop;
        return sign;
    }

    // One sign a door: two lines of one wide passage make one. `here`: the present map.
    inline void addDoors(std::vector<Dot> &dots, std::span<const Trigger> triggers, uint32_t here)
    {
        constexpr float kSameDoor = 120.0f;
        for (const Trigger &t : triggers)
        {
            if (!isDoor(t))
                continue;
            const Point p = middle(t);
            const Sign sign = t.kind != kJump ? Sign::Door : t.mode == kToWorld ? Sign::WorldExit : uint32_t(t.map) == here ? Sign::Door : doorSign(uint32_t(t.map));
            if (std::none_of(dots.begin(), dots.end(), [&](const Dot &d) { return d.sign == sign && std::hypot(d.x - p.x, d.z - p.z) < kSameDoor; }))
                dots.push_back({p.x, p.z, sign});
        }
    }

    // A character of the present map, as the script calls it.
    struct Character
    {
        uint32_t id = 0u;
        Point place;
        bool talks = false, seen = false; // the game would start a talk with it; it is not hidden
    };
    constexpr uint32_t kSavePoint = 90010u; // the number the game gives to the save point it puts up
    // On floor of the plan: the game parks characters under it.
    [[nodiscard]] inline bool onFloor(const Plan &plan, const Point &p) { return plan.holds(p, 0.0f) || plan.holds(p, 200.0f); }

    // People to talk to, shops and beds by who keeps them, and the save point: only what is there now.
    inline void addCharacters(std::vector<Dot> &dots, std::span<const Character> characters, const Plan &plan, uint32_t here)
    {
        constexpr float kSamePlace = 120.0f;
        const std::span<const Keeper> keepers = keepersOf(here);
        for (const Character &c : characters)
        {
            Sign sign = Sign::Person;
            if (c.id == kSavePoint)
            {
                if (!c.seen)
                    continue;
                sign = Sign::SavePoint;
            }
            else
            {
                if (!c.talks)
                    continue;
                const auto k = std::find_if(keepers.begin(), keepers.end(), [&](const Keeper &one) { return one.id == c.id; });
                if (k != keepers.end())
                    sign = k->service == Service::Bed ? Sign::Bed : Sign::Shop;
                else if (!c.seen)
                    continue; // a thing to look at
            }
            if (onFloor(plan, c.place) && (sign == Sign::Person || std::none_of(dots.begin(), dots.end(), [&](const Dot &d) {
                    return d.sign == sign && std::hypot(d.x - c.place.x, d.z - c.place.z) < kSamePlace; })))
                dots.push_back({c.place.x, c.place.z, sign});
        }
    }
    // The spot a mark stands on. It is kept: a mark must not move because the player does.
    struct Kept
    {
        area_goals::Goal goal;
        Point place;
        float gone = 0.0f; // seconds it was not there
        size_t at = 0;     // for addMarks: which of the spots it is now
        bool there = false;
    };
    constexpr float kOneGroup = 800.0f; // spots of one goal nearer than this, also from one to the next, are one group = one mark
    constexpr float kGoneFor = 0.5f;    // a look between two values of the game does not take a spot away

    // The goals as marks: only what is there now, on floor of the plan. One mark a group of spots of the same goal: the spot nearest to
    // the player when the group is first seen, until the goal's step changes or that spot goes away. Two goals never share one.
    inline void addMarks(std::vector<Dot> &dots, std::vector<Kept> &kept, std::span<const area_goals::Goal> goals, std::span<const Trigger> triggers,
                         std::span<const Character> characters, const Plan &plan, const Point &player, float passed)
    {
        using area_goals::Goal;
        struct Spot
        {
            const Goal *goal;
            Point place;
            size_t group;
        };
        const auto apart = [](const Point &a, const Point &b) { return std::hypot(a.x - b.x, a.z - b.z); };
        std::vector<Spot> spots;
        const auto add = [&](const Goal &g, const Point &p)
        {
            if (onFloor(plan, p))
                spots.push_back({&g, p, spots.size()});
        };
        for (const Goal &g : goals)
        {
            if (g.target == Goal::Target::Character)
            {
                for (const Character &c : characters)
                    if (c.id == g.id)
                        add(g, c.place);
            }
            else
                for (const Trigger &t : triggers)
                    if ((t.kind == kEvent || t.kind == kJump) && t.shape <= 3 && t.id == int32_t(g.id))
                        add(g, middle(t));
        }
        for (size_t i = 1; i < spots.size(); ++i)
            for (size_t k = 0; k < i; ++k)
                if (const size_t from = spots[i].group, to = spots[k].group;
                    from != to && spots[i].goal->of == spots[k].goal->of && apart(spots[i].place, spots[k].place) < kOneGroup)
                    for (Spot &s : spots)
                        if (s.group == from)
                            s.group = to;

        // where the kept ones are now: a trigger lies still, a character may walk
        std::erase_if(kept, [&](Kept &k)
        {
            k.there = false;
            float nearest = k.goal.target == Goal::Target::Character ? std::numeric_limits<float>::max() : 1.0f;
            for (size_t i = 0; i < spots.size(); ++i)
                if (const Goal &g = *spots[i].goal; g.of == k.goal.of && g.step == k.goal.step && g.target == k.goal.target && g.id == k.goal.id)
                    if (const float d = apart(spots[i].place, k.place); d < nearest)
                    {
                        nearest = d;
                        k.at = i;
                        k.there = true;
                    }
            if (k.there)
            {
                k.place = spots[k.at].place;
                k.gone = 0.0f;
                return false;
            }
            k.gone += passed;
            return k.gone > kGoneFor || std::any_of(goals.begin(), goals.end(), [&](const Goal &g) { return g.of == k.goal.of && g.step != k.goal.step; });
        });

        for (size_t group = 0; group < spots.size(); ++group)
        {
            const Spot *best = nullptr;
            bool lastChance = false, wait = false;
            for (const Spot &s : spots)
                if (s.group == group)
                {
                    lastChance |= s.goal->lastChance;
                    if (!best || apart(s.place, player) < apart(best->place, player))
                        best = &s;
                    wait |= std::any_of(kept.begin(), kept.end(), [&](const Kept &k) {
                        return !k.there && k.goal.of == s.goal->of && apart(k.place, s.place) < kOneGroup; });
                }
            if (!best)
                continue;
            const auto here = [&](const Kept &k) { return k.there && spots[k.at].group == group; };
            if (const auto k = std::find_if(kept.begin(), kept.end(), here); k != kept.end())
            {
                best = &spots[k->at];
                kept.erase(std::remove_if(k + 1, kept.end(), here), kept.end()); // two groups became one
            }
            else if (wait)
                continue;
            else
                kept.push_back({*best->goal, best->place, 0.0f, size_t(best - spots.data()), true});
            const Dot dot{best->place.x, best->place.z, best->goal->story ? Sign::Story : lastChance ? Sign::LastChance : Sign::SideQuest};
            if (std::none_of(dots.begin(), dots.end(), [&](const Dot &d) { return d.sign == dot.sign && d.x == dot.x && d.z == dot.z; }))
                dots.push_back(dot); // not twice for two quests of one person
        }
    }

    // Where the plan starts from: the player and every door. With a plan: only what it does not hold yet.
    inline void addStarts(std::vector<Point> &from, const Plan *plan, const Point &player, std::span<const Trigger> triggers)
    {
        constexpr float kNear = 160.0f;
        const auto add = [&](const Point &p)
        {
            if ((plan && plan->holds(p, kNear)) || std::any_of(from.begin(), from.end(), [&](const Point &q) {
                    return std::hypot(p.x - q.x, p.z - q.z) < kNear && std::fabs(p.y - q.y) < 80.0f; }))
                return;
            from.push_back(p);
        };
        if (from.size() < 64u)
            add(player);
        for (const Trigger &t : triggers)
            if (isDoor(t) && from.size() < 64u)
                add(middle(t));
    }
}
