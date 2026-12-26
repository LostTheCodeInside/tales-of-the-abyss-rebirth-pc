#include "sq_map_marks.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "ps2_host_backend.h"
#include "runtime/ps2_widescreen.h"
#include "runtime/ps2_display_options.h"
#include "side_quests.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

extern const uint32_t g_ps2RecompiledFunctionTableBase;
extern const uint32_t g_ps2RecompiledFunctionTableEnd;
extern PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable[];
extern const uint32_t g_ps2RecompiledFunctionTableBase_field;
extern const uint32_t g_ps2RecompiledFunctionTableEnd_field;
extern PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable_field[];

// How the game draws its map dots (FIELD overlay, USA addresses; M = *0x5D9008): a list of 150 2D entries at M+0x6D11C, 0xA8 bytes
// each. Entry types 0x23.. are the towns (red), 0x4B.. the dungeons (blue), one after the other from the first type of
// their range; M+0x8E272 / +0x8E273 hold how many of each are drawn. sub_0066ACF0 runs once per tick and sets the
// position, scale and alpha of every entry of types 0x23..0x86 from its map position (+0x84 / +0x88) and its size
// divisor (+0x8C), for the corner map or the large map; sub_00670DC0 draws them by type. A dot exists only when its
// place was found. The game clears all entries of these types by itself when it builds the dots again.
//
// A mark is one more entry of these types with the dot's own map position: the game then moves, scales, fades and wraps
// it like the dot. It is added before sub_0066ACF0 runs, from the end of the list, and only while
//   - the types and the two counters are exactly what the game's own dots explain (else nothing is added);
//   - kKeepFree entries stay free for the game (its own code takes the first free entry); marks are given back when
//     its effects need more.
// That is room for more marks than there are dots. A mark that does not fit is left out and counted in the log, the least
// important first. Our entries carry a tag in three bytes of the entry the game never uses, so they are found again after a
// save state was loaded, also when the marks are off by then.
//
// The entry is the square round the mark. sub_00673A20 turns an entry into four corner points on its stack and hands them
// to the 2D triangle function (RwIm2DRenderPrimitive) as a triangle strip. For our entries that one call gets a longer
// strip instead, the mark's shape inside those four corners, built on the free part of the same stack: the function
// copies the points before it returns. So the shape goes exactly where the game puts the entry, at any picture size.
// The game draws the map and its dots half see-through. A mark must stay readable over any land, so its points get twice
// the entry's alpha (solid while the map is fully shown, fading with it).
//
// A side-quest mark is a pin: its tail ends on the dot. The star and the mark of one place are a fixed pair: the star close to
// the dot as when it is alone, the pin beside it. Marks keep clear of other dots, of the plates and of the player's arrow, which
// the game draws over them.
// The game's own 4:3 picture may be shown wider (Aspect 16:9 or stretch with the wide view off). The marks are made narrower
// by as much, so they stay round, and stand on whole render pixels, so the "!" looks the same at every place.
//
// The star of the main quest is one more mark. Its place comes from side_quests::mainQuestPlace(), its point from the game's
// place table: the story often goes on at a place that was not found yet and has no dot. It stands above the dot like a mark, or
// on the point itself. The island that moves has no point in the table that holds: its star follows its dot, or before it was
// found the live position the game keeps.
// Off: the 150 entries are looked through once per tick, nothing is written.
//
// The Japanese disc has the same functions, tables and entries; its work area is 0x10 bytes shorter in front of the list
// (all 5769 words of sub_0066ACF0 compared: every offset from there on is 0x10 less).
namespace toa::sq_map_marks
{
namespace
{
    constexpr uint32_t kTick = TOA_A(0x66ACF0u); // sub_0066ACF0: the per-tick update of the 2D entries
    constexpr uint32_t kDraw = TOA_A(0x673A20u); // sub_00673A20: draws one 2D entry (a0)
    constexpr uint32_t kShape = TOA_A(0x1BD2A8u); // sub_001BD2A8: 2D triangles, a0 kind (4: strip), a1 points, a2 how many
    constexpr uint32_t kShapeBack = TOA_A(0x674488u); // sub_00673A20's call of it returns here
    constexpr uint32_t kMgr = TOA_A(0x5D9008u);  // pointer to the world map work area M
    constexpr uint32_t kGame = TOA_A(0x5D780Cu); // pointer to the game's data; +0x60: 0 the upper world, 1 the lower one, others: small maps
    constexpr uint32_t kGameWorld = 0x60u;
    constexpr uint32_t kTownTable = TOA_A(0x55E430u), kDungeonTable = TOA_A(0x55E434u); // pointers to the place tables
    constexpr uint32_t kRowSize = 0xD4u, kRowPoints = 0x54u, kPointSize = 0x10u; // points: kind (-2: end), x, y
    constexpr uint32_t kTownRows = 20u + 1u, kDungeonRows = 22u, kMaxPoints = 4u;

    // work area
#if defined(TOA_REGION_JP) && TOA_REGION_JP
    constexpr uint32_t kLess = 0x10u;
#else
    constexpr uint32_t kLess = 0u;
#endif
    constexpr uint32_t kList = 0x6D11Cu - kLess, kEntrySize = 0xA8u, kEntries = 150u;
    constexpr uint32_t kTownCount = 0x8E272u - kLess, kDungeonCount = 0x8E273u - kLess; // u8
    constexpr uint32_t kMovingDot = 0x8E290u - kLess; // entry index of the one dot that moves (-1: none)
    constexpr uint8_t kMovingRow = 115u;      // its place
    constexpr uint32_t kLiveX = 0x8E488u - kLess, kLiveY = 0x8E490u - kLess; // where that place is now, world units
    constexpr float kWorldUnits = 108800.0f;  // once round the world
    constexpr uint32_t kView = 0x8E498u - kLess;      // 0 corner map, 1 large map, 2 none
    constexpr uint32_t kWorkSize = 0x8E4A0u - kLess;
    constexpr uint32_t kLeaderX = 0x574u, kLeaderY = 0x57Cu; // the player on the map, world units from its middle
    // entry
    constexpr uint32_t kPosX = 0x10u, kPosY = 0x14u, kPosZ = 0x18u, kType = 9u, kTextured = 0xAu, kOn = 0xBu, kUsed = 0xCu; // bytes; our tag: 0xD..0xF
    constexpr uint32_t kW = 0x1Cu, kH = 0x20u, kPivotX = 0x24u, kPivotY = 0x28u, kColor = 0x38u, kColorStep = 0xCu;
    constexpr uint32_t kScaleX = 0x60u, kScaleY = 0x64u, kFlags = 0x78u, kTexture = 0x7Cu, kMapX = 0x84u, kMapY = 0x88u, kDivisor = 0x8Cu;
    constexpr uint32_t kTown = 0x23u, kDungeon = 0x4Bu, kTypeEnd = 0x87u;

    // a point of the triangle function: x, y, z, -, u, v, 1/z, -, red, green, blue, alpha (floats), -, -, -, -
    constexpr uint32_t kPointBytes = 0x40u, kPointColor = 0x20u;
    // the main thread's stack (crt0: 0x20000 bytes up to 0x1FFFFFF0; the game itself uses about 0x4000 of it)
    constexpr uint32_t kStackLow = 0x1FE0000u, kStackHigh = 0x2000000u;
    constexpr uint32_t kStackCalls = 0x2000u; // left between the caller's frame and our points for the function's own calls

    constexpr uint32_t kKeepFree = 16u; // entries left for the game
    constexpr uint32_t kLogMax = 64u;

    // Map id -> the place table row whose dot stands for it (the maps whose place name is the row's name, and the
    // castle, palace and house maps inside those towns). Rows:
    // towns 0..20, dungeons 100 + row.
    struct Link
    {
        uint16_t from, to;
        uint8_t row;
    };
    constexpr Link kLinks[] = {
        {32, 58, 115}, {59, 65, 1}, {68, 105, 0}, {106, 116, 103}, {138, 205, 9}, {206, 206, 10}, {207, 211, 108},
        {212, 250, 5}, {255, 259, 0}, {260, 270, 114}, {292, 296, 3}, {297, 299, 4}, {300, 314, 100}, {315, 320, 109},
        {321, 330, 116}, {332, 345, 112}, {346, 352, 119}, {353, 371, 118}, {374, 395, 12}, {396, 398, 13},
        {399, 400, 7}, {402, 405, 7}, {406, 412, 106}, {413, 421, 105}, {422, 428, 101}, {429, 434, 18},
        {435, 435, 120}, {436, 438, 117}, {439, 441, 6}, {443, 459, 16}, {460, 461, 17}, {462, 464, 102},
        {465, 473, 2}, {474, 482, 104}, {483, 484, 20}, {485, 486, 2}, {513, 547, 14}, {548, 550, 15},
        {551, 570, 113}, {571, 574, 107}, {579, 608, 11}, {609, 610, 111}, {611, 622, 8},
    };

    // The look, in 1/480 of the picture's height. Colours: 128 = full, as in the game's own entries (the world map is
    // drawn at half brightness and doubled at the end, with everything on the 2D map); alpha: 255 = solid.
    constexpr float kRadius[2] = {4.39f, 3.74f}; // corner map, large map
    constexpr float kStarRadius[2] = {6.5f, 5.72f};
    // From the dot's middle to a mark's, and to the tip of its tail; 1 = the mark's radius.
    constexpr float kPinReach = 2.16f, kTip = 0.42f;
    constexpr float kArrow = 9.0f; // the player's arrow, half its length
    constexpr float kMapUnit[2] = {0.5f, 0.75f}; // one map pixel
    constexpr float kWorld = 512.0f;             // map pixels round the world
    // Where the game shows a place's name over the large map, and "Enter" under its right end, in its 512 x 448 picture.
    // Nothing is put there, whether they are up or not, so nothing jumps when they come.
    struct Box
    {
        float left, top, right, bottom;
    };
    constexpr Box kPlates[2] = {{97.0f, 111.0f, 418.0f, 145.0f}, {305.0f, 148.0f, 410.0f, 182.0f}};
    struct Rgb
    {
        uint8_t r, g, b;
    };
    constexpr Rgb kInk{19, 12, 5}, kGold{128, 103, 37}, kOrange{128, 69, 15}, kWhite{128, 128, 128};

    enum Kind : uint32_t // in the entry's texture number, which a plain entry does not use
    {
        kNone,
        kOpen,
        kLast,
        kStar,
        kFollows = 0x100u, // the mark stands at the dot that moves
    };

    PS2Runtime::RecompiledFunction g_orig = nullptr, g_origDraw = nullptr, g_origShape = nullptr;
    uint32_t g_kind = kNone; // the mark sub_00673A20 is at work on
    float g_tipX = 0.0f, g_tipY = 0.0f; // the tip of its tail
    float g_wide = 1.0f;     // how much wider than the game's 4:3 the picture is shown, without the wide view
    float g_squeeze = 1.0f;  // the wide view: how much narrower it draws the 2D
    float g_scale = 1.0f;    // render pixels a pixel of the game
    std::string g_aspect;    // PS2X_ASPECT
    bool g_on = true;
    std::atomic<bool> g_story{true}; // the star, switched by the panel
    int g_testRow = -1;              // TOA_STORY_MAP_TEST: the star's place row
    std::vector<side_quests::Place> g_places; // last chance first
    std::vector<side_quests::Place> g_test;   // TOA_SIDEQUEST_MAP_TEST
    uint32_t g_serial = 0u, g_logged = 0u;
    uint64_t g_lastLog = 0u;

    template <typename T>
    T rd(const uint8_t *ram, uint32_t address)
    {
        T v;
        std::memcpy(&v, ram + address, sizeof v);
        return v;
    }
    template <typename T>
    void wr(uint8_t *ram, uint32_t address, T v)
    {
        std::memcpy(ram + address, &v, sizeof v);
    }

    struct Dot
    {
        uint32_t entry = 0u; // address
        float x = 0.0f, y = 0.0f, radius = 0.0f;
    };
    struct Scan
    {
        std::array<uint32_t, kEntries> ours{}, unused{}; // addresses
        uint32_t ourCount = 0u, freeCount = 0u, tag = 0u;
        uint32_t moving = 0u; // address of the dot that moves, 0: none
        bool sameTag = true;
        std::array<Dot, kEntries> dots{};
        uint32_t dotCount = 0u, towns = 0u, dungeons = 0u;
        bool plain = true; // the game's own types run without a gap from the start of their range
    };

    uint32_t tagOf(const uint8_t *ram, uint32_t at) { return rd<uint32_t>(ram, at + kUsed) >> 8; }

    void scan(const uint8_t *ram, uint32_t m, Scan &s)
    {
        std::array<bool, kTypeEnd> seen{};
        if (const uint32_t moving = rd<uint32_t>(ram, m + kMovingDot); moving < kEntries)
            s.moving = m + kList + moving * kEntrySize;
        for (uint32_t i = 0; i < kEntries; ++i)
        {
            const uint32_t at = m + kList + i * kEntrySize;
            if (ram[at + kUsed] == 0u)
            {
                s.unused[s.freeCount++] = at;
                continue;
            }
            const uint32_t type = ram[at + kType];
            if (type < kTown || type >= kTypeEnd)
                continue;
            if (const uint32_t tag = tagOf(ram, at))
            {
                s.sameTag = s.sameTag && (s.ourCount == 0u || tag == s.tag);
                s.tag = tag;
                s.ours[s.ourCount++] = at;
                continue;
            }
            s.plain = s.plain && !seen[type];
            seen[type] = true;
            ++(type < kDungeon ? s.towns : s.dungeons);
            if (ram[at + kOn] != 1u)
                continue;
            Dot &d = s.dots[s.dotCount++];
            d.entry = at;
            d.x = rd<float>(ram, at + kMapX);
            d.y = rd<float>(ram, at + kMapY);
            d.radius = rd<float>(ram, at + kDivisor); // the divisor; turned into a radius by layOut
        }
        for (uint32_t t = 0; t < s.towns; ++t)
            s.plain = s.plain && seen[kTown + t];
        for (uint32_t t = 0; t < s.dungeons; ++t)
            s.plain = s.plain && seen[kDungeon + t];
    }

    // The first point of a place in the game's table, 0: no such row.
    uint32_t pointsOf(const uint8_t *ram, uint32_t place)
    {
        const bool town = place < 100u;
        const uint32_t row = town ? place : place - 100u;
        const uint32_t table = rd<uint32_t>(ram, town ? kTownTable : kDungeonTable) & 0x1FFFFFFu;
        if (row >= (town ? kTownRows : kDungeonRows) || table == 0u || table >= PS2_RAM_SIZE - 0x10000u)
            return 0u;
        return table + row * kRowSize + kRowPoints;
    }

    // The game's dot of a place, -1: no such row or the place was not found yet.
    int dotOf(const uint8_t *ram, const Scan &s, uint32_t place)
    {
        if (place == kMovingRow) // the table has only the point it once stood at
        {
            for (uint32_t i = 0; i < s.dotCount && s.moving != 0u; ++i)
                if (s.dots[i].entry == s.moving)
                    return static_cast<int>(i);
            return -1;
        }
        const uint32_t points = pointsOf(ram, place);
        for (uint32_t p = 0; p < kMaxPoints && points != 0u; ++p)
        {
            const uint32_t point = points + p * kPointSize;
            if (rd<int32_t>(ram, point) == -2)
                break;
            const float x = rd<float>(ram, point + 4u), y = rd<float>(ram, point + 8u);
            for (uint32_t i = 0; i < s.dotCount; ++i)
                if (s.dots[i].x == x && s.dots[i].y == y)
                    return static_cast<int>(i);
        }
        return -1;
    }
    uint32_t placeOfMap(uint32_t map)
    {
        const Link *link = std::find_if(std::begin(kLinks), std::end(kLinks), [map](const Link &l) { return map >= l.from && map <= l.to; });
        return link == std::end(kLinks) ? 255u : link->row;
    }

    constexpr uint32_t kNoDot = ~0u;
    struct Mark
    {
        uint32_t dot = kNoDot;
        uint32_t kind = kOpen;
        float mapX = 0.0f, mapY = 0.0f; // the dot's or the place's point
        float x = 0.0f, y = 0.0f;       // centre from there, units
        bool follows = false;           // that point moves
        int side = 0;                   // which of the places round the dot
        float radius(uint32_t view) const { return kind == kStar ? kStarRadius[view] : kRadius[view]; }
    };

    float wrapped(float d, float round) { return round == 0.0f ? d : d - round * std::floor(d / round + 0.5f); } // the game thread rounds toward zero

    // How far a mark on the large map (its middle in units from the picture's middle) reaches under one of the plates.
    float underPlate(float x, float y, float radius)
    {
        float most = 0.0f;
        for (const Box &p : kPlates)
        {
            const float dx = std::max({(p.left - 256.0f) / 0.8f * g_wide - x, x - (p.right - 256.0f) / 0.8f * g_wide, 0.0f});
            const float dy = std::max({(p.top - 224.0f) / 0.93333334f - y, y - (p.bottom - 224.0f) / 0.93333334f, 0.0f});
            most = std::max(most, radius - std::sqrt(dx * dx + dy * dy));
        }
        return most;
    }

    // A dot that lies wholly under a plate: its mark cannot get clear of it, so it stays where it would be without the plate.
    bool dotUnderPlate(const Dot &dot)
    {
        const float x = 256.0f + (dot.x - 256.0f) * kMapUnit[1] * 0.8f, y = 224.0f + (dot.y - 256.0f) * kMapUnit[1] * 0.93333334f;
        return std::any_of(std::begin(kPlates), std::end(kPlates), [&](const Box &p) {
            return x > p.left + dot.radius && x < p.right - dot.radius && y > p.top + dot.radius && y < p.bottom - dot.radius;
        });
    }

    // Where each mark last stood, so that it does not go to and fro while the player's arrow passes.
    struct Kept
    {
        float mapX, mapY;
        uint32_t view;
        int side;
    };
    std::vector<Kept> g_kept;

    // Each mark goes beside its dot: above it, or the first of the eight sides where it covers no other dot or mark, is not
    // under a plate and not under the player's arrow; with no such side the one with the least of that, the star counting most.
    // The star and the mark of the same dot (the first two) go as a pair: the star above, below, right or left, the pin on one
    // of its two sides. A star without a dot stands on its place. All in units as the picture is shown.
    void layOut(Scan &s, std::vector<Mark> &marks, uint32_t view, float leaderX, float leaderY)
    {
        const float unit = kMapUnit[view], round = view == 0u ? kWorld * unit : 0.0f;
        for (uint32_t i = 0; i < s.dotCount; ++i)
            s.dots[i].radius = (view == 0u ? 8.0f : 6.0f) / std::max(0.5f, s.dots[i].radius); // 8 units x scale / divisor, halved
        constexpr float k = 0.70710678f, a = 0.96592583f, b = 0.25881905f; // 45 and 75 degrees
        constexpr float kSides[8][2] = {{0, -1}, {k, -k}, {-k, -k}, {1, 0}, {-1, 0}, {0, 1}, {k, k}, {-k, k}};
        constexpr uint8_t kBelow[8] = {5, 6, 7, 3, 4, 1, 2, 0}; // the order when a plate is above the dot
        constexpr float c = 0.54463904f, d = 0.83867057f, e = 0.66913061f, f = 0.74314483f; // 33 and 42 degrees
        constexpr float kPairs[12][4] = {{0, -1, a, -b}, {0, -1, -a, -b}, {0, 1, a, b}, {0, 1, -a, b}, // the star's side, the mark's
                                         {1, 0, b, -a}, {1, 0, b, a}, {-1, 0, -b, -a}, {-1, 0, -b, a},
                                         {-c, -d, e, -f}, {c, -d, -e, -f}, {-c, d, e, f}, {c, d, -e, f}}; // both on one side of the dot, for the edge of a plate
        std::vector<Kept> kept;
        for (size_t n = 0; n < marks.size(); ++n)
        {
            Mark &mark = marks[n];
            if (mark.dot == kNoDot)
                continue;
            const bool pair = n == 0u && marks.size() > 1u && mark.kind == kStar && marks[1].dot == mark.dot;
            const Dot &dot = s.dots[mark.dot];
            const auto awayX = [&](float mapX) { return wrapped((mapX - mark.mapX) * unit, round) * g_wide; };
            const auto awayY = [&](float mapY) { return wrapped((mapY - mark.mapY) * unit, round); };
            const float arrowX = awayX(leaderX), arrowY = awayY(leaderY);
            const float atX = (mark.mapX - 256.0f) * unit * g_wide, atY = (mark.mapY - 256.0f) * unit;
            const bool plates = view != 0u && !dotUnderPlate(dot);
            const auto hits = [&](float x, float y, float r) {
                float hit = !plates ? 0.0f : 4.0f * underPlate(atX + x, atY + y, r);
                const auto cover = [&](float ox, float oy, float size, float weight) {
                    const float dx = ox - x, dy = oy - y;
                    hit += weight * std::max(0.0f, r + size - std::sqrt(dx * dx + dy * dy));
                };
                for (uint32_t j = 0; j < s.dotCount; ++j)
                    if (j != mark.dot)
                        cover(awayX(s.dots[j].x), awayY(s.dots[j].y), s.dots[j].radius, 1.0f);
                for (size_t j = 0; j < n; ++j)
                    cover(awayX(marks[j].mapX) + marks[j].x, awayY(marks[j].mapY) + marks[j].y, marks[j].radius(view), marks[j].kind == kStar ? 8.0f : 1.0f);
                cover(arrowX, arrowY, kArrow, 2.0f);
                return hit;
            };
            const auto was = std::find_if(g_kept.begin(), g_kept.end(), [&](const Kept &q) { return q.view == view && q.mapX == mark.mapX && q.mapY == mark.mapY; });
            const bool arrowNear = arrowX * arrowX + arrowY * arrowY < 40.0f * 40.0f;
            const int last = was != g_kept.end() && arrowNear ? was->side : -1;
            const float r = mark.radius(view), reach = mark.kind == kStar ? dot.radius + 0.84f * r : kPinReach * r;
            const float r2 = pair ? marks[1].radius(view) : 0.0f, markReach = kPinReach * r2;
            const bool below = !pair && plates && underPlate(atX, atY - reach, r) > 0.0f;
            float best = 0.0f;
            for (int i = 0; i < (pair ? 12 : 8); ++i)
            {
                const int side = below ? kBelow[i] : i;
                const float *p = pair ? kPairs[side] : kSides[side];
                const float x = p[0] * reach, y = p[1] * reach;
                const float x2 = pair ? p[2] * markReach : 0.0f, y2 = pair ? p[3] * markReach : 0.0f;
                const float hit = hits(x, y, r) + (pair ? hits(x2, y2, r2) : 0.0f) - (side == last ? 3.0f : 0.0f);
                if (i != 0 && hit >= best - 0.01f)
                    continue;
                best = hit;
                mark.side = side;
                mark.x = x;
                mark.y = y;
                if (pair)
                {
                    marks[1].side = side;
                    marks[1].x = x2;
                    marks[1].y = y2;
                }
            }
            kept.push_back({mark.mapX, mark.mapY, view, mark.side});
            if (pair)
                ++n;
        }
        g_kept.swap(kept);
    }

    // The entry of a mark: a plain square round it, set up like the game's own dots. Divisor 2: the game then draws at the
    // map's own scale (corner map 1, large map 1.5 / 2). The game's update sets its position, scale and alpha in the same tick.
    void put(uint8_t *ram, uint32_t at, uint32_t type, uint32_t tag, uint32_t view, const Mark &m, bool follows)
    {
        std::memset(ram + at, 0, kEntrySize);
        const float k = 1.0f / (view == 0u ? 1.0f : 0.75f), r = m.radius(view) * k;
        const Rgb &color = m.kind == kStar ? kWhite : m.kind == kLast ? kOrange : kGold;
        wr<uint8_t>(ram, at + kType, static_cast<uint8_t>(type));
        wr<uint8_t>(ram, at + kOn, 1u);
        wr<uint32_t>(ram, at + kUsed, 1u | (tag << 8));
        wr<uint32_t>(ram, at + kTexture, m.kind | (follows ? kFollows : 0u));
        wr<uint32_t>(ram, at + kFlags, 4u); // its own depth
        wr<float>(ram, at + kPosX, 256.0f);
        wr<float>(ram, at + kPosY, 224.0f);
        wr<float>(ram, at + kPosZ, 10000.0f);
        wr<float>(ram, at + kW, 2.0f * r);
        wr<float>(ram, at + kH, 2.0f * r);
        wr<float>(ram, at + kPivotX, r - m.x * k / g_wide); // the dot's centre, from the square's corner
        wr<float>(ram, at + kPivotY, r - m.y * k);
        wr<float>(ram, at + kMapX, m.mapX);
        wr<float>(ram, at + kMapY, m.mapY);
        wr<float>(ram, at + kDivisor, 2.0f);
        for (uint32_t v = 0; v < 3u; ++v)
            wr<float>(ram, at + kScaleX + v * 4u, 1.0f);
        for (uint32_t v = 0; v < 4u; ++v) // no alpha yet
            std::memcpy(ram + at + kColor + v * kColorStep, &color, 3u);
    }

    // The "!": half its width, then the top and bottom of the stroke and of the dot; 1 = the mark's radius.
    constexpr float kStroke = 0.20f, kBang[4] = {-0.60f, 0.12f, 0.32f, 0.64f};

    // One triangle strip for a whole mark; 1 = the mark's radius. Later parts cover earlier ones.
    struct Strip
    {
        struct Point
        {
            float x, y;
            Rgb color;
        };
        std::array<Point, 96> points;
        uint32_t count = 0u;
        bool bang = false; // a "!" comes on top, see fit()

        void add(float x, float y, Rgb color)
        {
            if (count < points.size())
                points[count++] = {x, y, color};
        }
        // the first point of the next part: two triangles without an area lead to it
        void start(float x, float y, Rgb color)
        {
            if (count != 0u)
            {
                add(points[count - 1u].x, points[count - 1u].y, points[count - 1u].color);
                add(x, y, color);
            }
            add(x, y, color);
        }
        // a corner at the top, then right and left in turns
        void polygon(float radius, uint32_t corners, Rgb color)
        {
            start(0.0f, -radius, color);
            for (uint32_t i = 1u; i < corners; ++i)
            {
                const float a = 6.28318531f * static_cast<float>((i + 1u) / 2u) / static_cast<float>(corners);
                add((i % 2u != 0u ? radius : -radius) * std::sin(a), -radius * std::cos(a), color);
            }
        }
        // five points, each cut off at radius 1; tip and corner: how far from the middle the uncut points and the corners lie
        void star(float tip, float corner, Rgb color)
        {
            constexpr float kFifth = 1.25663706f;
            const float cx = corner * std::sin(kFifth / 2.0f), cy = corner * std::cos(kFifth / 2.0f);
            const float cut = std::min(tip, 1.0f), half = (tip - cut) * cx / (tip - cy); // half the width at the cut
            for (uint32_t i = 0; i < 5u; ++i)
            {
                const float c = std::cos(kFifth * static_cast<float>(i)), n = std::sin(kFifth * static_cast<float>(i));
                const auto turned = [&](float x, float up, bool first) {
                    const float px = x * c + up * n, py = x * n - up * c;
                    first ? start(px, py, color) : add(px, py, color);
                };
                turned(-cx, cy, true);
                turned(-half, cut, false);
                turned(0.0f, 0.0f, false);
                turned(half, cut, false);
                turned(cx, cy, false);
            }
        }
        // the tail of a pin: from a disc of that radius round the middle to its tip
        void tail(float tipX, float tipY, float radius, Rgb color)
        {
            const float length = std::sqrt(tipX * tipX + tipY * tipY);
            if (length <= radius)
                return;
            const float c = radius / length, n = std::sqrt(1.0f - c * c); // where the two sides touch the disc
            const float ux = tipX / length * radius, uy = tipY / length * radius;
            start(tipX, tipY, color);
            add(ux * c - uy * n, uy * c + ux * n, color);
            add(ux * c + uy * n, uy * c - ux * n, color);
        }
        // Four triangles that meet in the middle: above Scale 1 the renderer draws half a rectangle, a triangle with two sides
        // along the axes, on whole pixels of the game.
        void box(float left, float top, float right, float bottom, Rgb color)
        {
            const float x = (left + right) * 0.5f, y = (top + bottom) * 0.5f;
            start(left, bottom, color);
            add(left, top, color);
            add(x, y, color);
            add(right, top, color);
            add(right, bottom, color);
            add(right, bottom, color);
            add(x, y, color);
            add(left, bottom, color);
        }
    };

    // tipX, tipY: where the tail ends, from the mark's middle.
    Strip shapeOf(uint32_t kind, float tipX, float tipY)
    {
        Strip s;
        const float tip = std::sqrt(tipX * tipX + tipY * tipY);
        const auto tail = [&](float radius, float shorter, Rgb color) {
            if (tip > shorter)
                s.tail(tipX * (1.0f - shorter / tip), tipY * (1.0f - shorter / tip), radius, color);
        };
        if (kind == kStar)
        {
            // an edge of 0.17 all round a star of 0.77 (corners at 0.47 of the points)
            constexpr float kPoint = 0.77f, kCorner = 0.47f * kPoint, kEdge = 0.17f;
            const float sx = kCorner * 0.58778525f, sy = kCorner * 0.80901699f;
            const float side = kPoint * sx / std::sqrt(sx * sx + (kPoint - sy) * (kPoint - sy)); // from the middle to a side's line
            const float grow = (side + kEdge) / side;
            s.star(kPoint * grow, kCorner * grow, kInk);
            s.star(kPoint, kCorner, kWhite);
            return s;
        }
        if (kind == kLast)
        {
            tail(0.80f, 0.0f, kWhite);
            s.polygon(1.24f, 4u, kWhite);
            tail(0.62f, 0.36f, kOrange);
            s.polygon(1.02f, 4u, kOrange);
        }
        else
        {
            tail(1.0f, 0.0f, kInk);
            s.polygon(1.0f, 16u, kInk);
            tail(0.85f, 0.27f, kGold);
            s.polygon(0.85f, 16u, kGold);
        }
        s.bang = true;
        return s;
    }

    // Where the island that moves is, in map pixels: its dot, else the position the game keeps for it. False: not placed yet.
    bool island(const uint8_t *ram, uint32_t m, const Scan &s, float &x, float &y)
    {
        if (const int dot = dotOf(ram, s, kMovingRow); dot >= 0)
        {
            x = s.dots[dot].x;
            y = s.dots[dot].y;
            return true;
        }
        const float liveX = rd<float>(ram, m + kLiveX), liveY = rd<float>(ram, m + kLiveY);
        x = liveX / kWorldUnits * kWorld + kWorld * 0.5f; // as the game sets the dot
        y = liveY / kWorldUnits * kWorld + kWorld * 0.5f;
        return liveX != 0.0f || liveY != 0.0f;
    }

    // The main quest's place as a mark. False: no star (none in the story now, another world, a small map, not placed).
    bool star(const uint8_t *ram, uint32_t m, const Scan &s, Mark &mark)
    {
        const uint32_t game = rd<uint32_t>(ram, kGame) & 0x1FFFFFFu;
        if (!g_story.load(std::memory_order_relaxed) || game == 0u || game >= PS2_RAM_SIZE - 0x100u)
            return false;
        const uint32_t world = rd<uint32_t>(ram, game + kGameWorld);
        side_quests::MainQuest q = side_quests::mainQuestPlace();
        if (g_testRow >= 0)
            q = {static_cast<uint8_t>(g_testRow), true, true};
        if (q.row == side_quests::kNoPlace || !(world == 0u ? q.upper : world == 1u && q.lower))
            return false;
        mark.kind = kStar;
        if (const int dot = dotOf(ram, s, q.row); dot >= 0)
        {
            mark.dot = static_cast<uint32_t>(dot);
            mark.mapX = s.dots[dot].x;
            mark.mapY = s.dots[dot].y;
            mark.follows = q.row == kMovingRow;
            return true;
        }
        if (q.row == kMovingRow)
        {
            mark.follows = true;
            return island(ram, m, s, mark.mapX, mark.mapY);
        }
        const uint32_t point = pointsOf(ram, q.row);
        if (point == 0u || rd<int32_t>(ram, point) == -2)
            return false;
        mark.mapX = rd<float>(ram, point + 4u);
        mark.mapY = rd<float>(ram, point + 8u);
        return true;
    }

    float shownWider()
    {
        if (g_squeeze != 1.0f)
            return 1.0f; // the wide view shows the 2D in its own shape
        float ratio = ps2_widescreen::ratio(g_aspect);
        if (const HostPresentArea area = hostWindowPresentArea(); g_aspect == "stretch" && area.width > 0 && area.height > 0)
            ratio = static_cast<float>(area.width) / static_cast<float>(area.height);
        else if (ratio <= 0.0f)
            ratio = ps2_host_display::aspect();
        return std::clamp(ratio / ps2_widescreen::kGameRatio, 0.5f, 4.0f);
    }

    uint64_t mix(uint64_t h, uint32_t v) { return (h ^ v) * 0x100000001B3ull; }

    void update(uint8_t *ram)
    {
        const uint32_t m = rd<uint32_t>(ram, kMgr) & 0x1FFFFFFu;
        if (m == 0u || m >= PS2_RAM_SIZE - kWorkSize)
            return;
        Scan s;
        scan(ram, m, s);

        const std::vector<side_quests::Place> *places = &g_places;
        std::vector<Mark> marks;
        if (!g_on)
            g_places.clear();
        else if (!g_test.empty())
        {
            if (side_quests::mode() != side_quests::Mode::Off)
                places = &g_test;
        }
        else
            g_serial = side_quests::openPlaces(g_places, g_serial);
        if (Mark mark; g_on && star(ram, m, s, mark))
            marks.push_back(mark);
        if (places->empty() && marks.empty() && s.ourCount == 0u)
            return; // off, or nothing to show: nothing written

        const size_t stars = marks.size();
        uint32_t notFound = 0u;
        for (const side_quests::Place &p : *places)
        {
            const int dot = dotOf(ram, s, placeOfMap(p.map));
            if (dot < 0)
            {
                ++notFound;
                continue;
            }
            const uint32_t kind = p.lastChance ? kLast : kOpen;
            const auto same = std::find_if(marks.begin() + stars, marks.end(), [dot](const Mark &k) { return k.dot == uint32_t(dot); });
            if (same == marks.end())
                marks.push_back({uint32_t(dot), kind, s.dots[dot].x, s.dots[dot].y, 0.0f, 0.0f, s.dots[dot].entry == s.moving});
            else
                same->kind = std::max(same->kind, kind);
        }
        std::stable_partition(marks.begin() + stars, marks.end(), [](const Mark &k) { return k.kind == kLast; });
        if (stars != 0u && marks[0].dot != kNoDot) // the mark beside the star next: it has the least choice of a side
            std::stable_partition(marks.begin() + stars, marks.end(), [star = marks[0].dot](const Mark &k) { return k.dot == star; });

        // the counters are the game's own dots, plus ours when they are in the list; after a battle the list comes back
        // with ours but the counters are freshly counted
        const uint32_t townCount = ram[m + kTownCount], dungeonCount = ram[m + kDungeonCount];
        const bool counted = townCount + dungeonCount == s.towns + s.dungeons + s.ourCount && townCount >= s.towns && dungeonCount >= s.dungeons;
        const bool known = s.plain && kTown + s.towns <= kDungeon && kDungeon + s.dungeons <= kTypeEnd &&
                           (counted || (townCount == s.towns && dungeonCount == s.dungeons));
        const uint32_t free = s.freeCount + s.ourCount;
        const uint32_t roomDungeon = known ? (kTypeEnd - kDungeon - s.dungeons) : 0u; // drawn after all dots: first
        const uint32_t roomTown = known ? (kDungeon - kTown - s.towns) : 0u;
        const uint32_t room = std::min(roomDungeon + roomTown, free > kKeepFree ? free - kKeepFree : 0u);
        const uint32_t wanted = static_cast<uint32_t>(marks.size()), count = std::min(wanted, room);

        const uint32_t view = rd<uint32_t>(ram, m + kView) == 0u ? 0u : 1u;
        const auto onMap = [&](uint32_t at) { return rd<float>(ram, m + at) / kWorldUnits * kWorld + kWorld * 0.5f; };
        g_squeeze = ps2_widescreen::g_squeeze2d;
        g_wide = shownWider();
        layOut(s, marks, view, onMap(kLeaderX), onMap(kLeaderY));
        uint64_t h = mix(mix(mix(0xCBF29CE484222325ull, view), wanted), std::bit_cast<uint32_t>(g_wide));
        for (const Mark &k : marks)
        {
            const uint32_t entry = k.dot == kNoDot ? 0u : s.dots[k.dot].entry;
            h = mix(mix(mix(h, entry), k.kind), static_cast<uint32_t>(k.side));
            if (entry == 0u && !k.follows)
                h = mix(mix(h, std::bit_cast<uint32_t>(k.mapX)), std::bit_cast<uint32_t>(k.mapY));
        }
        for (uint32_t i = 0; i < s.dotCount; ++i)
            if (s.dots[i].entry != s.moving) // it moves each tick, and its marks with it
                h = mix(mix(h, rd<uint32_t>(ram, s.dots[i].entry + kMapX)), rd<uint32_t>(ram, s.dots[i].entry + kMapY));
        const uint32_t tag = static_cast<uint32_t>((h ^ (h >> 24) ^ (h >> 48)) & 0xFFFFFFu) | 1u;
        // in place. Fewer than would fit now is fine: the game's effects take and free entries all the time, and marks
        // that come back with each of them would flicker. They come back with the next change of the map.
        const uint32_t held = s.ourCount;
        if (known && counted && held <= count && (held == 0u ? count == 0u : s.sameTag && s.tag == tag))
        {
            float x = 0.0f, y = 0.0f;
            const bool placed = island(ram, m, s, x, y);
            for (uint32_t i = 0; i < s.ourCount && placed; ++i)
                if (rd<uint32_t>(ram, s.ours[i] + kTexture) & kFollows)
                {
                    wr<float>(ram, s.ours[i] + kMapX, x);
                    wr<float>(ram, s.ours[i] + kMapY, y);
                }
            return;
        }
        marks.resize(count);

        for (uint32_t i = 0; i < s.ourCount; ++i)
        {
            std::memset(ram + s.ours[i], 0, kEntrySize);
            s.unused[s.freeCount++] = s.ours[i];
        }
        if (s.ourCount != 0u && s.plain)
        {
            ram[m + kTownCount] = static_cast<uint8_t>(s.towns);
            ram[m + kDungeonCount] = static_cast<uint8_t>(s.dungeons);
        }
        std::sort(s.unused.begin(), s.unused.begin() + s.freeCount, std::greater<uint32_t>()); // the game takes the first free one
        if (count != 0u)
        {
            // the game draws the first entry with a type, free or not, and leaves the types of the dots it clears: a
            // leftover would hide a part of ours
            for (uint32_t i = 0; i < s.freeCount; ++i)
                if (const uint32_t type = ram[s.unused[i] + kType]; type >= kTown && type < kTypeEnd)
                    ram[s.unused[i] + kType] = 0u;
            // the first marks of the list (the star, last chance) on top of all dots, the first of them last: the type order is
            // the drawing order
            const uint32_t above = std::min(count, roomDungeon), below = count - above;
            for (uint32_t i = 0; i < count; ++i)
            {
                const uint32_t type = i < above ? kDungeon + s.dungeons + (above - 1u - i) : kTown + s.towns + (count - 1u - i);
                put(ram, s.unused[i], type, tag, view, marks[i], marks[i].follows);
            }
            ram[m + kTownCount] = static_cast<uint8_t>(s.towns + below);
            ram[m + kDungeonCount] = static_cast<uint8_t>(s.dungeons + above);
        }
        const uint64_t line = mix(mix(mix(mix(1u + stars, count), wanted), notFound), known);
        if ((line != g_lastLog || !g_test.empty()) && g_logged < kLogMax) // test places: every time they are put on the map
        {
            g_lastLog = line;
            ++g_logged;
            std::fprintf(stderr, "[sq-map] %u mark(s) on the world map; left out: %u without room%s, %u at places not found yet "
                                 "(%u + %u dots, %u of %u entries free)%s\n",
                         count, wanted - count, known ? "" : " (dot list not as expected)", notFound, s.towns, s.dungeons,
                         s.freeCount - count, kEntries, stars == 0u || marks.empty() ? "" : marks[0].dot == kNoDot ? ", with the star, no dot there" : ", with the star");
        }
    }

    void tick(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kTick)
            update(rdram);
        g_orig(rdram, ctx, runtime);
    }

    void drawEntry(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == kDraw)
        {
            const uint32_t at = GPR_U32(ctx, 4) & 0x1FFFFFFu;
            const uint32_t type = at < PS2_RAM_SIZE - kEntrySize ? rdram[at + kType] : 0u;
            g_kind = type >= kTown && type < kTypeEnd && tagOf(rdram, at) != 0u ? rd<uint32_t>(rdram, at + kTexture) & 0xFFu : kNone;
            if (g_kind != kNone)
            {
                const float r = rd<float>(rdram, at + kW) * 0.5f;
                const float x = (rd<float>(rdram, at + kPivotX) / r - 1.0f) * g_wide, y = rd<float>(rdram, at + kPivotY) / r - 1.0f; // the dot
                const float far = std::sqrt(x * x + y * y), part = far > kTip ? 1.0f - kTip / far : 0.0f;
                g_tipX = x * part;
                g_tipY = y * part;
            }
        }
        g_origDraw(rdram, ctx, runtime);
    }

    // Onto whole render pixels: the middle of the mark, and with it the "!", whose stroke, gap and dot get whole widths. The GS
    // takes a pixel when its middle, half a pixel of the game off the whole numbers, is inside.
    void fit(Strip &s, float (&middle)[2], float (&right)[2], float (&down)[2])
    {
        right[0] /= g_wide;
        down[0] /= g_wide;
        float half = kStroke, edge[4] = {kBang[0], kBang[1], kBang[2], kBang[3]};
        if (right[1] == 0.0f && down[0] == 0.0f && right[0] > 0.0f && down[1] > 0.0f) // not turned
        {
            const float rx = right[0] * g_scale / g_squeeze, ry = down[1] * g_scale; // render pixels a unit of the points
            const float wide = std::max(1.0f, std::floor(2.0f * kStroke * rx + 0.5f));
            const float odd = s.bang && std::fmod(wide, 2.0f) != 0.0f ? 0.5f : 0.0f;
            const float x = (256.0f + (middle[0] - 256.0f) / g_squeeze + 0.5f) * g_scale, y = (middle[1] + 0.5f) * g_scale;
            middle[0] = 256.0f + ((std::floor(x - odd + 0.5f) + odd) / g_scale - 0.5f - 256.0f) * g_squeeze;
            middle[1] = std::floor(y + 0.5f) / g_scale - 0.5f;
            half = 0.5f * wide / rx;
            for (float &e : edge)
                e = std::floor(e * ry + 0.5f);
            edge[1] = std::max(edge[1], edge[0] + 3.0f); // Scale 1: else the stroke is hardly longer than the dot
            edge[2] = std::max(edge[2], edge[1] + 1.0f);
            edge[3] = std::max(edge[3], edge[2] + 1.0f);
            for (float &e : edge)
                e /= ry;
        }
        if (s.bang)
        {
            s.box(-half, edge[0], half, edge[1], kInk);
            s.box(-half, edge[2], half, edge[3], kInk);
        }
    }

    // The four corners a1 (left top, right top, left bottom, right bottom) become the mark's shape.
    void shape(uint8_t *ram, R5900Context *ctx, uint32_t kind)
    {
        const uint32_t from = GPR_U32(ctx, 5) & 0x1FFFFFFu, sp = GPR_U32(ctx, 29) & 0x1FFFFFFu;
        if (from > kStackHigh - 4u * kPointBytes || rd<float>(ram, from + kPointColor + 12u) <= 0.0f)
            return; // too far for the corner map, or faded out: the plain square, just as unseen, is cheaper
        const auto corner = [&](uint32_t n, uint32_t axis) { return rd<float>(ram, from + n * kPointBytes + axis * 4u); };
        float middle[2], right[2], down[2];
        for (uint32_t a = 0; a < 2u; ++a)
        {
            middle[a] = (corner(0, a) + corner(3, a)) * 0.5f;
            right[a] = (corner(1, a) - corner(0, a)) * 0.5f;
            down[a] = (corner(2, a) - corner(0, a)) * 0.5f;
        }
        Strip s = shapeOf(kind, g_tipX, g_tipY);
        fit(s, middle, right, down);
        const uint32_t bytes = s.count * kPointBytes;
        if (sp < kStackLow + kStackCalls + bytes || sp >= kStackHigh || from < sp)
            return; // not the stack we know: the plain square
        const uint32_t to = (sp - kStackCalls - bytes) & ~0xFu;
        const float alpha = std::min(255.0f, 2.0f * rd<float>(ram, from + kPointColor + 12u));
        for (uint32_t i = 0; i < s.count; ++i)
        {
            const Strip::Point &p = s.points[i];
            const uint32_t at = to + i * kPointBytes;
            std::memcpy(ram + at, ram + from, kPointBytes);
            for (uint32_t a = 0; a < 2u; ++a)
                wr<float>(ram, at + a * 4u, middle[a] + p.x * right[a] + p.y * down[a]);
            const float color[4] = {float(p.color.r), float(p.color.g), float(p.color.b), alpha};
            std::memcpy(ram + at + kPointColor, color, sizeof color);
        }
        SET_GPR_U32(ctx, 5, to);
        SET_GPR_U32(ctx, 6, s.count);
    }

    void triangles(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (g_kind != kNone && ctx->pc == kShape && GPR_U32(ctx, 31) == kShapeBack && GPR_U32(ctx, 4) == 4u && GPR_U32(ctx, 6) == 4u)
        {
            shape(rdram, ctx, g_kind);
            g_kind = kNone;
        }
        g_origShape(rdram, ctx, runtime);
    }

    // "472,571!": map ids, ! = last chance
    void readTest(const char *v)
    {
        while (v && *v)
        {
            char *end = nullptr;
            const unsigned long map = std::strtoul(v, &end, 10);
            if (end == v)
                break;
            g_test.push_back({static_cast<uint16_t>(map), *end == '!'});
            v = *end == '!' ? end + 1 : end;
            v += *v == ',' ? 1 : 0;
        }
    }
}

bool available() { return g_origDraw != nullptr; }
bool story() { return g_story.load(std::memory_order_relaxed); }
void setStory(bool on)
{
    if (g_story.exchange(on, std::memory_order_relaxed) != on)
        std::fprintf(stderr, "[sq-map] main quest star %s (panel)\n", on ? "on" : "off");
}

void install(PS2Runtime &)
{
    const char *value = std::getenv("TOA_SIDEQUEST_MAP_MARKS");
    g_on = !(value && std::strcmp(value, "0") == 0);
    if (g_on)
        readTest(std::getenv("TOA_SIDEQUEST_MAP_TEST"));
    if (const char *aspect = std::getenv("PS2X_ASPECT"))
        g_aspect = aspect;
    if (const char *scale = std::getenv("PS2X_GS_SCALE"))
        g_scale = std::clamp(static_cast<float>(std::atoi(scale)), 1.0f, 8.0f);
    const char *star = std::getenv("PS2X_STORY_MARKER");
    g_story = !(star && (std::strcmp(star, "off") == 0 || std::strcmp(star, "0") == 0));
    if (const char *row = std::getenv("TOA_STORY_MAP_TEST"); row && *row)
        g_testRow = static_cast<int>(std::strtoul(row, nullptr, 10));
    using Function = PS2Runtime::RecompiledFunction;
    const auto slot = [](Function *table, uint32_t base, uint32_t end, uint32_t at) {
        Function *f = at >= base && at < end ? &table[(at - base) >> 2] : nullptr;
        return f && *f ? f : nullptr;
    };
    const auto field = [&slot](uint32_t at) {
        return slot(g_ps2RecompiledFunctionTable_field, g_ps2RecompiledFunctionTableBase_field, g_ps2RecompiledFunctionTableEnd_field, at);
    };
    Function *tickSlot = field(kTick), *drawSlot = field(kDraw);
    Function *shapeSlot = slot(g_ps2RecompiledFunctionTable, g_ps2RecompiledFunctionTableBase, g_ps2RecompiledFunctionTableEnd, kShape);
    if (!tickSlot || !drawSlot || !shapeSlot)
    {
        std::fprintf(stderr, "[sq-map] a function is missing from the table: no marks on the world map\n");
        return;
    }
    g_orig = *tickSlot;
    *tickSlot = &tick;
    if (g_on) // off: the update only takes back marks a save state brought along
    {
        g_origDraw = *drawSlot;
        *drawSlot = &drawEntry;
        g_origShape = *shapeSlot;
        *shapeSlot = &triangles;
    }
    std::fprintf(stderr, "[sq-map] side-quest marks on the world map: %s; main quest star: %s\n",
                 !g_on ? "off (TOA_SIDEQUEST_MAP_MARKS=0)" : g_test.empty() ? "on" : "test places",
                 !g_on || !story() ? "off" : g_testRow < 0 ? "on" : "test place");
}
}
