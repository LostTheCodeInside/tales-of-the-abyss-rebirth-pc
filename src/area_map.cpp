#include "area_map.h"

#include "area_map_rules.h"
#include "side_quests.h"
#include "sq_map_marks.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <thread>

namespace toa::area_map
{
namespace
{
    using Clock = std::chrono::steady_clock;

    constexpr uint32_t kGamePtr = TOA_A(0x5D7808u), kCurMap = TOA_A(0x5D7AE0u), kField = TOA_A(0x5D7AE4u), kSys = TOA_A(0x5D802Cu);
    constexpr uint32_t kCurtain = kField + 4u, kDarkAt = 4u; // the black over the picture while a map comes and goes: a float, 255 down to 0; from 128 on all is black (measured, both discs)
    constexpr uint32_t kModeAt = 0x3ACu, kFieldMode = 6u; // game object: what runs now. 5 a movie (also one played again in the middle of a town), 8 a battle, 9 the world map, 0xB a skit
    constexpr uint32_t kModelAt = 0xB8u, kLeaderAt = 0x104u, kCameraAt = 0x74u, kViewAt = 0x20u;
    constexpr uint32_t kPlaceAt = 0x18u, kFaceAt = 0x40u; // a character: x, y, z; degrees
    constexpr uint32_t kTriggersAt = 0x25Cu; // its own object: the field, a vtable, then the list. None in a map without triggers
    // The field's characters: a chain of nodes {character or 1, -, -, next}; a character: flags, the script's number, its place.
    constexpr uint32_t kCharactersAt = 0xC0u, kFlagsAt = 0x10u, kNumberAt = 0x14u, kIsCharacter = 2u, kMostCharacters = 256u;
    constexpr uint32_t kActs = 8u, kSilent = 0x20u, kHiddenAt = 0x78u, kHidden = 0x80u; // flags, and a byte the scripts set to hide a character
    constexpr uint32_t kTalkAt = 0x78Cu; // bytes: the sign over the head (2 and 4: a talk), what the button does (1: a talk)
    // The map's script, behind the trigger list: its functions, 0x28 bytes each, with what calls them and a number.
    constexpr uint32_t kScriptAt = 0x6654u, kCountAt = 0x28u, kFunctionsAt = 0x30u, kFunction = 0x28u, kCallAt = 0x20u, kCallTalk = 1u, kMostFunctions = 8192u;

    constexpr float kFadePerSecond = 5.0f;
    constexpr float kRepaintHeight = 60.0f;                 // the player went this far up or down: shade the floors anew
    constexpr auto kLookEvery = std::chrono::milliseconds(500); // for new doors, or a part of the map not in the plan
    constexpr auto kGoalsEvery = std::chrono::milliseconds(250);
    constexpr auto kMissed = std::chrono::milliseconds(50);
    constexpr int kMorePlans = 6;                           // for one map

    // One piece of work for the thread; it owns all it touches, so it may outlive the map (and the program's end).
    struct Work
    {
        std::vector<uint8_t> model;
        std::vector<Point> from;
        std::shared_ptr<const Plan> plan; // given: only the picture
        float height = 0, ring = 1; // the player's height; the ring's radius in pixels
        float texel = 1;            // out: what the picture was asked for
        std::shared_ptr<const PlanPicture> picture;
        std::shared_ptr<const std::vector<uint8_t>> pixels;
        double ms = 0;
        std::atomic<bool> stop{false}, done{false};
    };
    void run(const std::shared_ptr<Work> &work)
    {
        const auto start = Clock::now();
        try
        {
            if (!work->plan)
                work->plan = std::make_shared<const Plan>(makePlan(work->model, work->from, &work->stop));
            if (!work->stop && kSmallest <= work->plan->reach)
            {
                work->texel = texelFor(work->ring, viewRadius(work->plan->reach));
                auto picture = std::make_shared<PlanPicture>(paintPlan(*work->plan, work->height, work->texel, kLine * work->texel));
                if (picture->width)
                    work->pixels = std::make_shared<const std::vector<uint8_t>>(std::move(picture->rgba));
                picture->rgba = {};
                work->picture = std::move(picture);
            }
        }
        catch (...) // out of memory: no map here
        {
            work->plan = std::make_shared<const Plan>();
        }
        work->ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        work->done.store(true, std::memory_order_release);
    }

    struct State
    {
        const uint8_t *ram = nullptr;
        bool on = true, log = false;
        // the present map
        uint32_t map = 0, model = 0, size = 0;
        std::shared_ptr<const Plan> plan;
        std::vector<Point> from;
        int plans = 0;
        float paintedHeight = 0, paintedTexel = 0;
        std::shared_ptr<Work> work;
        Clock::time_point lookAt{}, last{}, seen{};
        // what to mark, for these steps of the story and the side quests
        Clock::time_point goalsAt{};
        side_quests::Steps steps;
        bool story = false, haveGoals = false;
        std::vector<area_goals::Goal> goals;
        std::vector<Kept> marks; // where they stand
        std::vector<Character> characters;
        uint32_t script = 0, functions = 0;
        std::vector<uint32_t> talks; // the characters the present script has a talk for, sorted
        View view;
        uint64_t versions = 0;
        float shown = 0; // the ring's own coming in, 0..1; the view's opacity is this times the light of the picture
    };
    State g;

    constexpr uint32_t kLowest = 1u << 20; // under it: the console's kernel
    bool inRam(uint32_t address, uint32_t bytes) { return address >= kLowest && address < PS2_RAM_SIZE && bytes <= PS2_RAM_SIZE - address; }
    template <typename T>
    bool read(uint32_t address, T &out)
    {
        address &= PS2_RAM_SIZE - 1u;
        if (!inRam(address, sizeof out))
            return false;
        std::memcpy(&out, g.ram + address, sizeof out);
        return true;
    }
    uint32_t word(uint32_t address)
    {
        uint32_t v = 0;
        return read(address, v) ? v : 0u;
    }

    void forget()
    {
        if (g.work)
            g.work->stop = true;
        g.work.reset();
        g.plan.reset();
        g.from.clear();
        g.plans = 0;
        g.map = g.model = g.size = 0;
        g.goals.clear();
        g.marks.clear();
        g.haveGoals = false;
        g.script = g.functions = 0;
        g.talks.clear();
        g.view = {};
        g.shown = 0.0f;
    }

    void begin(std::shared_ptr<Work> work)
    {
        try
        {
            std::thread(run, work).detach();
            g.work = std::move(work);
        }
        catch (...) // no thread: no map
        {
            g.plans = kMorePlans;
        }
    }

    // The present map's goals, made anew when the story or a quest moved on.
    void findGoals(Clock::time_point now)
    {
        if (g.haveGoals && now < g.goalsAt)
            return;
        g.goalsAt = now + kGoalsEvery;
        side_quests::Steps steps;
        const bool story = sq_map_marks::story(), game = side_quests::steps(steps);
        if (g.haveGoals && steps == g.steps && story == g.story)
            return;
        g.haveGoals = true;
        g.story = story;
        g.goals = game ? area_goals::goalsIn(g.map, steps.progress, steps.flags, steps.parts, story) : std::vector<area_goals::Goal>{};
        g.steps = std::move(steps);
        if (g.log)
        {
            std::fprintf(stderr, "[smallmap] map %u, progress %u, %zu open parts: %zu goals", g.map, g.steps.progress, g.steps.parts.size(), g.goals.size());
            for (const area_goals::Goal &goal : g.goals)
                std::fprintf(stderr, " %s%s%u", goal.story ? "story:" : goal.lastChance ? "last:" : "side:",
                             goal.target == area_goals::Goal::Target::Character ? "character " : "trigger ", goal.id);
            std::fputc('\n', stderr);
        }
    }
    // Once a map: whom its script lets talk.
    void findTalks()
    {
        const uint32_t list = word(word(kField) + kTriggersAt), script = list ? word(list + kScriptAt) : 0u, functions = script ? word(script + kCountAt) : 0u;
        if (script == g.script && functions == g.functions)
            return;
        g.script = script;
        g.functions = functions;
        g.talks.clear();
        if (functions > kMostFunctions)
            return;
        for (uint32_t i = 0, at = script + word(script + kFunctionsAt); i < functions; ++i, at += kFunction)
            if (word(at + kCallAt) == kCallTalk)
                g.talks.push_back(word(at + kCallAt + 4u));
        std::sort(g.talks.begin(), g.talks.end());
    }
    void findCharacters()
    {
        findTalks();
        g.characters.clear();
        uint32_t node = word(word(word(word(kField) + kCharactersAt)) + 4u);
        for (uint32_t i = 0; node && i < kMostCharacters; ++i, node = word(node + 12u))
        {
            const uint32_t at = word(node);
            const uint32_t flags = at > 1u ? word(at + kFlagsAt) : 0u;
            Character c{word(at + kNumberAt), {}};
            if (!(flags & kIsCharacter) || !read(at + kPlaceAt, c.place) || !std::isfinite(c.place.x + c.place.y + c.place.z))
                continue;
            const uint32_t talk = word(at + kTalkAt) & 0xFFFFu;
            c.talks = (flags & (kActs | kSilent)) == kActs && (talk == 0x102u || talk == 0x104u) && std::binary_search(g.talks.begin(), g.talks.end(), c.id);
            c.seen = (flags & kActs) && !(word(at + kHiddenAt) & kHidden);
            g.characters.push_back(c);
        }
    }

    // PS2X_SMALL_MAP_LOG=1: how many of each sign, when that changes.
    void logSigns()
    {
        if (!g.log)
            return;
        static std::array<int, size_t(kSigns)> last{};
        static uint32_t map = 0;
        std::array<int, size_t(kSigns)> now{};
        for (const Dot &d : g.view.dots)
            ++now[size_t(d.sign)];
        if (now == last && map == g.map)
            return;
        last = now;
        map = g.map;
        std::fprintf(stderr, "[smallmap] map %u: people %d, doors %d, world map %d, beds %d, shops %d, save points %d, side quests %d + %d, story %d\n", map,
                     now[0], now[1], now[2], now[3], now[4], now[5], now[6], now[7], now[8]);
    }

    // The same for the marks: which spot each stands on, when one is chosen or goes.
    void logMarks()
    {
        if (!g.log)
            return;
        static std::vector<area_goals::Goal> last;
        std::vector<area_goals::Goal> now;
        for (const Kept &k : g.marks)
            now.push_back(k.goal);
        if (now == last)
            return;
        last = std::move(now);
        std::fprintf(stderr, "[smallmap] map %u: %zu marks", g.map, g.marks.size());
        for (const Kept &k : g.marks)
            std::fprintf(stderr, ", %s %u: %s %u at %.0f %.0f", k.goal.story ? "story" : "quest", k.goal.story ? k.goal.step : k.goal.of,
                         k.goal.target == area_goals::Goal::Target::Character ? "character" : "trigger", k.goal.id, double(k.place.x), double(k.place.z));
        std::fputc('\n', stderr);
    }

    // How much of the picture is through the game's curtain: 0 while a map comes and goes.
    float light()
    {
        float dark = 0;
        const uint32_t curtain = word(kCurtain);
        return curtain && read(curtain + kDarkAt, dark) && dark > 0.0f ? std::clamp(1.0f - dark / 128.0f, 0.0f, 1.0f) : 1.0f;
    }

    struct Live
    {
        uint32_t map = 0, model = 0, size = 0;
        Point place;
        float face = 0, view[16] = {};
        std::array<Trigger, kTriggerCount> triggers{};
    };
    bool look(Live &now)
    {
        const uint32_t game = word(kGamePtr), field = word(kField), sys = word(kSys);
        now.map = word(kCurMap);
        if (!field || !sys || !now.map || (word(game + kModeAt) & 0xFFFu) != kFieldMode)
            return false;
        now.model = word(field + kModelAt) & (PS2_RAM_SIZE - 1u);
        std::array<uint8_t, 16> header;
        if (!read(now.model, header))
            return false;
        now.size = modelSize(header);
        const uint32_t leader = word(field + kLeaderAt), camera = word(sys + kCameraAt);
        const uint32_t list = word(field + kTriggersAt);
        if (!list || word(list) != field || !read(list + kTriggerTable, now.triggers))
            for (Trigger &t : now.triggers)
                t.kind = kFree;
        return now.size && inRam(now.model, now.size) && read(leader + kPlaceAt, now.place) && read(leader + kFaceAt, now.face) &&
               read(camera + kViewAt, now.view) &&
               std::isfinite(now.place.x + now.place.y + now.place.z + now.face) && std::isfinite(now.view[2] + now.view[10]);
    }
}

void install(PS2Runtime &runtime)
{
    const char *value = std::getenv("PS2X_SMALL_MAP"), *log = std::getenv("PS2X_SMALL_MAP_LOG");
    g.on = !value || (std::string_view(value) != "0" && std::string_view(value) != "off");
    g.log = log && *log == '1';
    g.ram = runtime.memory().getRDRAM();
    std::fprintf(stderr, "[smallmap] %s\n", g.on ? "on" : "off");
}

void setLive(bool on)
{
    g.on = on;
    if (!on)
        forget();
}

bool on() { return g.on && g.ram; }

void took(double microseconds)
{
    if (!g.log)
        return;
    static std::vector<double> times;
    times.push_back(microseconds);
    if (times.size() < 600u)
        return;
    std::sort(times.begin(), times.end());
    double sum = 0;
    for (const double t : times)
        sum += t;
    std::fprintf(stderr, "[smallmap] map %u: a host frame's part, us: mean %.1f, middle %.1f, 99 of 100 under %.1f, most %.1f\n", g.map,
                 sum / double(times.size()), times[300], times[594], times.back());
    times.clear();
}

const View &frame(bool allowed, float ringPixels)
{
    const Clock::time_point now = Clock::now();
    const float passed = std::clamp(std::chrono::duration<float>(now - g.last).count(), 0.0f, 0.1f);
    g.last = now;
    Live live;
    const bool may = on() && allowed && ringPixels > 1.0f;
    if (!may || !side_quests::walking() || !look(live))
    {
        // gone at once: a scene, a talk or a menu begins. A single look between two values of the game does not count.
        if (!may || now - g.seen > kMissed)
            g.view.opacity = g.shown = 0.0f;
        return g.view;
    }
    g.seen = now;
    if (live.map != g.map || live.model != g.model || live.size != g.size)
    {
        forget();
        g.map = live.map;
        g.model = live.model;
        g.size = live.size;
        g.lookAt = {};
    }
    if (g.work && g.work->done.load(std::memory_order_acquire))
    {
        const std::shared_ptr<Work> work = std::move(g.work);
        g.work.reset();
        g.plan = work->plan;
        g.view.picture = work->picture;
        g.view.pixels = work->pixels;
        g.view.version = ++g.versions;
        g.paintedHeight = work->height;
        g.paintedTexel = work->texel;
        if (g.log)
            std::fprintf(stderr, "[smallmap] map %u: %ux%u cells of %.1f, reach %.0f, %zu starts, picture %ux%u, %.1f ms\n", g.map, g.plan->width,
                         g.plan->height, g.plan->cell, g.plan->reach, g.from.size(), work->picture ? work->picture->width : 0u,
                         work->picture ? work->picture->height : 0u, work->ms);
    }
    if (!g.work && now >= g.lookAt && g.plans < kMorePlans)
    {
        g.lookAt = now + kLookEvery;
        const size_t known = g.from.size();
        addStarts(g.from, g.plan.get(), live.place, live.triggers);
        if (!g.plan || g.from.size() != known)
        {
            auto work = std::make_shared<Work>();
            work->model.assign(g.ram + live.model, g.ram + live.model + live.size);
            work->from = g.from;
            work->height = live.place.y;
            work->ring = ringPixels;
            ++g.plans;
            begin(std::move(work));
        }
    }
    if (!g.plan || g.plan->reach < kSmallest)
        return g.view;
    g.view.radius = viewRadius(g.plan->reach);
    const float texel = texelFor(ringPixels, g.view.radius);
    if (!g.work && (std::fabs(live.place.y - g.paintedHeight) > kRepaintHeight || std::fabs(texel / g.paintedTexel - 1.0f) > 0.02f))
    {
        auto work = std::make_shared<Work>();
        work->plan = g.plan;
        work->height = live.place.y;
        work->ring = ringPixels;
        begin(std::move(work));
    }
    if (!g.view.pixels)
        return g.view;
    g.view.x = live.place.x;
    g.view.z = live.place.z;
    g.view.heading = std::atan2(live.view[2], -live.view[10]);
    g.view.face = faceOnMap(live.face, g.view.heading);
    g.view.dots.clear();
    findGoals(now);
    findCharacters();
    addDoors(g.view.dots, live.triggers, g.map);
    addCharacters(g.view.dots, g.characters, *g.plan, g.map);
    addMarks(g.view.dots, g.marks, g.goals, live.triggers, g.characters, *g.plan, live.place, passed);
    logMarks();
    std::stable_sort(g.view.dots.begin(), g.view.dots.end(), [](const Dot &a, const Dot &b) { return a.sign < b.sign; });
    logSigns();
    g.shown = std::min(1.0f, g.shown + passed * kFadePerSecond);
    g.view.opacity = g.shown * light();
    return g.view;
}
}
