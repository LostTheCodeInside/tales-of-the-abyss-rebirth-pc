// wsroom-1227 (GitHub issue 44): rooms with scenery outside. A few rooms have the view behind their windows as part of
// the room's own model (a garden, a lawn), much larger than the room. The 4:3 picture never went past the room's front
// edge; the wide view does, and shows that scenery beside the room.
//
// Here the space beside such a room is closed with black walls, drawn first into the room's picture and into its depth:
// from the two corners of the room that are outermost for the camera, away from the room, upright, close to the camera.
// What lies behind them (the scenery) fails the depth test; the room, everybody in it and the view through its windows do not.
//
// A room's outline is the convex outline, seen from above, of everything its own model holds (the scenery left out), made
// from the disc's data and rounded outwards. So from every place outside it the whole room lies between the two walls: a
// wall can never cover a part of the room, wherever the camera stands. (wideroom299-1227: guessed rectangles smaller than
// the room hid a part of room 299, whose camera stands beside the room and not in front of it.)
// The outline is a little wider than what the room shows at a given height, which would leave a strip of scenery at its edge.
// So each wall goes on behind the room: from the same corner a stretch ("reach") along the outline's far side. All of the
// room lies in front of that side; the stretch is short, so it stays clear of the view through the windows.
//
// Rooms: a table. All 257 room maps were searched for models that reach outside the room, and those 35 looked at up to 32:9.
// Real outdoor maps have their sky as an object of its own and are not in the table. Rooms that show their scenery only in
// pictures wider than 16:9 get walls only there ("from").
//
// Hook: sub_001BCE98, which RwCameraBeginUpdate's sky part (sub_001A75B8) calls right after it put the camera's
// registers (frame, scissor, tests) into the open packet; the walls' triangles go behind them. Off while a scene has a
// camera of its own (the field's camera object says so, or a cut under the event lock), in battles, in menus and with the
// wide view off. PS2X_WIDE_ROOMS=0 leaves it out.
//
// doorwall-1231: when the player takes a door, the game puts the next map's number into kCurMap at once and shows the old room
// for some more pictures while it fades out. So the room is the one the shown field was loaded for (shownMap), not kCurMap.
#pragma once

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_save_state.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

void sub_001BCE98_0x1bce98(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime); // the camera's projection constants

namespace toa::wide_rooms
{
struct Corner
{
    float x, z;
};
constexpr uint32_t kMaxCorners = 14u;
struct Outline
{
    uint32_t n;
    Corner c[kMaxCorners]; // convex, in turning order
};
struct Room
{
    uint32_t map;
    float from; // the picture's width against 4:3 from which on the room needs walls
    float reach; // how far the walls go on along the room's far side
    Outline room;
};
constexpr uint32_t kHalfSize = 8u * 1024u; // half of the scratchpad
inline constexpr float kFar = 30000.0f, kWide = 1.0f, kWider = 1.4f; // from: every wide view; only wider than 16:9 (1.333)
inline constexpr Outline kCorridor = {12u, {{-257, -1531}, {-215, -1596}, {-102, -1698}, {101, -1698}, {213, -1596}, {254, -1531}, {293, -1383}, {293, 1382}, {260, 1509}, {-262, 1509}, {-295, 1381}, {-295, -1383}}};
inline constexpr Room kRooms[] = {
    {100u, kWide, 200.0f, kCorridor}, // cap_i06_02, corridor
    {101u, kWide, 200.0f, kCorridor}, // cap_i06_03, corridor
    {103u, kWide, 60.0f, {10u, {{-312, -500}, {-210, -648}, {-97, -702}, {95, -702}, {235, -584}, {277, -505}, {300, -388}, {329, 47}, {-3, 93}, {-314, 47}}}}, // cap_i06_05, bedroom
    {296u, kWider, 60.0f, {10u, {{-542, 332}, {-373, -1022}, {-86, -1042}, {86, -1042}, {373, -1022}, {542, 332}, {542, 348}, {97, 431}, {-97, 431}, {-542, 348}}}}, // for_i02, lodge
    {298u, kWider, 60.0f, {10u, {{-351, -1531}, {-329, -1558}, {-93, -1668}, {92, -1668}, {329, -1558}, {351, -1531}, {530, 191}, {93, 297}, {-94, 297}, {-530, 191}}}}, // fpo_i00, lodge
    {299u, kWider, 200.0f, {14u, {{-783, -423}, {-760, -708}, {-373, -1124}, {0, -1331}, {372, -1331}, {762, -708}, {786, -423}, {786, -250}, {762, 35}, {372, 597}, {0, 597}, {-373, 384}, {-760, 35}, {-783, -250}}}}, // fpo_i01, meeting room
    {486u, kWide, 120.0f, {12u, {{-616, -444}, {-586, -1140}, {-571, -1328}, {-105, -1445}, {1, -1421}, {216, -1347}, {218, -637}, {216, 98}, {91, 190}, {-91, 190}, {-571, 83}, {-613, 27}}}}, // sco_i01, house
};
inline const Room *find(uint32_t map)
{
    for (const Room &r : kRooms)
        if (r.map == map)
            return &r;
    return nullptr;
}

struct Point
{
    double x, y, z; // x, y: 0..z across the picture, z: the distance along the camera's axis
};
constexpr uint32_t kMaxPoints = 10u; // four corners, each of the five planes adds at most one
struct Shape
{
    uint32_t n = 0;
    Point p[kMaxPoints];
};

// Cuts a convex shape at a*x + b*y + c*z + d >= 0.
inline void clip(Shape &s, double a, double b, double c, double d)
{
    Shape o;
    for (uint32_t i = 0; i < s.n; ++i)
    {
        const Point &p = s.p[i], &q = s.p[(i + 1u) % s.n];
        const double e = a * p.x + b * p.y + c * p.z + d, f = a * q.x + b * q.y + c * q.z + d;
        if (e >= 0.0 && o.n < kMaxPoints)
            o.p[o.n++] = p;
        if ((e >= 0.0) != (f >= 0.0) && o.n < kMaxPoints)
        {
            const double t = e / (e - f);
            o.p[o.n++] = {p.x + (q.x - p.x) * t, p.y + (q.y - p.y) * t, p.z + (q.z - p.z) * t};
        }
    }
    s = o;
}

// Is the place in the outline, or less than one unit from it?
inline bool inside(const Outline &o, double x, double z)
{
    for (uint32_t i = 0; i < o.n; ++i)
    {
        const Corner &a = o.c[i], &b = o.c[(i + 1u) % o.n];
        const double dx = double(b.x) - a.x, dz = double(b.z) - a.z;
        if (dx * (z - a.z) - dz * (x - a.x) < -std::sqrt(dx * dx + dz * dz))
            return false;
    }
    return true;
}

// An upright quad from a to b as the camera sees it, cut to the picture. view: the RwCamera's viewMatrix (rows right, up, at, pos).
inline void quad(const double a[2], const double b[2], const float view[16], float nearPlane, Shape &s)
{
    const double at[4][3] = {{a[0], -kFar, a[1]}, {a[0], kFar, a[1]}, {b[0], kFar, b[1]}, {b[0], -kFar, b[1]}};
    s.n = 4;
    for (int i = 0; i < 4; ++i)
    {
        const double x = at[i][0], y = at[i][1], z = at[i][2];
        s.p[i] = {x * view[0] + y * view[4] + z * view[8] + view[12], x * view[1] + y * view[5] + z * view[9] + view[13], x * view[2] + y * view[6] + z * view[10] + view[14]};
    }
    clip(s, 0, 0, 1, -double(nearPlane) * 1.01);
    // A little past the picture's edges (the scissor cuts there), so that no edge pixel is left out.
    clip(s, 1, 0, 0.01, 0);
    clip(s, -1, 0, 1.01, 0);
    clip(s, 0, 1, 0.01, 0);
    clip(s, 0, -1, 1.01, 0);
}

// The opening's shot of Luke from outside his window (room 103, a scene's camera that draws back from the window): right of the
// house's corner post the ground ends. The post goes on to the right in its own dark colour (issue 44).
constexpr uint32_t kPostColour = 0x80151513u; // A B G R; the picture shows it about twice as bright
inline bool outsideWindow(uint32_t map, const float eye[3])
{
    return map == 103u && eye[0] < -230.0f && eye[0] > -1300.0f && eye[2] < -540.0f && eye[2] > -1800.0f;
}
inline void postWall(const float view[16], float nearPlane, Shape &s)
{
    const double a[2] = {-353.0, -420.0}, b[2] = {a[0] - 0.72 * kFar, a[1] + 0.69 * kFar};
    quad(a, b, view, nearPlane, s);
}

// All walls of a room; eye: the camera's place, wide: the picture's width against 4:3.
constexpr uint32_t kStretches = 3u, kWalls = 2u * (1u + kStretches);
inline void shapes(const Room &r, const float view[16], const float eye[3], float nearPlane, float wide, Shape s[kWalls])
{
    for (uint32_t i = 0; i < kWalls; ++i)
        s[i].n = 0;
    if (wide < r.from || inside(r.room, eye[0], eye[2]))
        return;
    const Outline &o = r.room;
    double mx = 0.0, mz = 0.0;
    for (uint32_t i = 0; i < o.n; ++i)
        mx += (double(o.c[i].x) - eye[0]) / o.n, mz += (double(o.c[i].z) - eye[2]) / o.n;
    // Seen from outside a convex room lies within half a turn, its middle inside: the angle from the middle orders the corners.
    uint32_t corner[2] = {};
    double least = 0.0, most = 0.0;
    for (uint32_t i = 0; i < o.n; ++i)
    {
        const double x = double(o.c[i].x) - eye[0], z = double(o.c[i].z) - eye[2], angle = std::atan2(mx * z - mz * x, mx * x + mz * z);
        if (angle < least)
            least = angle, corner[0] = i;
        if (angle > most)
            most = angle, corner[1] = i;
    }
    for (uint32_t side = 0; side < 2u; ++side)
    {
        // Beside the room: from the line eye - corner away from the room, along the picture and just behind the near plane, so
        // that nothing beside the room is nearer. (1.2: a ray's level part is at most that much longer than its depth.) A
        // corner beside the camera has no such place: then at a right angle to the line, at the corner.
        const double cx = double(o.c[corner[side]].x) - eye[0], cz = double(o.c[corner[side]].z) - eye[2], turn = side ? kFar : -kFar;
        const double level = std::sqrt(double(view[2]) * view[2] + double(view[10]) * view[10]), ax = view[2] / level, az = view[10] / level, away = ax * cx + az * cz;
        const bool front = away > nearPlane * 1.2;
        const double share = front ? nearPlane * 1.2 / away : 1.0, len = std::sqrt(cx * cx + cz * cz), dx = front ? ax : cx / len, dz = front ? az : cz / len;
        const double a[2] = {eye[0] + cx * share, eye[2] + cz * share}, b[2] = {a[0] - dz * turn, a[1] + dx * turn};
        quad(a, b, view, nearPlane, *s++);
        // Behind the room: along the outline's far side. The corners turn from the least angle to the most on the far side.
        double left = r.reach;
        uint32_t i = corner[side];
        for (uint32_t k = 0; k < kStretches && left > 0.0; ++k)
        {
            const uint32_t n = side ? (i + o.n - 1u) % o.n : (i + 1u) % o.n;
            const double dx = double(o.c[n].x) - o.c[i].x, dz = double(o.c[n].z) - o.c[i].z, l = std::sqrt(dx * dx + dz * dz), t = l > left ? left / l : 1.0;
            const double back = k ? 0.0 : 5.0 / l; // starts a little before the corner: no gap between the two walls
            const double p[2] = {o.c[i].x - dx * back, o.c[i].z - dz * back}, q[2] = {o.c[i].x + dx * t, o.c[i].z + dz * t};
            quad(p, q, view, nearPlane, *s++);
            left -= l;
            i = n;
        }
    }
}

namespace detail
{
    constexpr uint32_t kConstants = TOA_A(0x1BCE98u), kFromBegin = TOA_A(0x1A78FCu);
    constexpr uint32_t kSysPtr = TOA_A(0x5D802Cu), kGamePtr = TOA_A(0x5D7808u), kFieldPtr = TOA_A(0x5D7AE4u), kCurMap = TOA_A(0x5D7AE0u), kMenuOpen = TOA_A(0x638A04u);
    constexpr uint32_t kPacket = TOA_A(0x5D7990u), kHalf = TOA_A(0x5D79ACu), kRam = TOA_A(0x5D79B0u), kRamEnd = TOA_A(0x5D79E0u), kRamNext = TOA_A(0x5D79E4u), kOpen = TOA_A(0x5D79FCu);
    constexpr uint32_t kTests = TOA_A(0x5D6570u); // the TEST_1 value sub_001A75B8 just wrote
    using Observer = void (*)(uint8_t *, R5900Context *, PS2Runtime *, uint32_t);
    inline Observer g_observer = nullptr;
    inline bool g_rooms = true;
    inline bool g_open = true; // this frame's first picture of the main camera has not begun yet (frameEnd sets it)
    inline uint32_t g_loggedMap = ~0u;
    inline bool g_moved = false; // an event holds the field and has cut to a camera of its own
    inline float g_cam[3] = {};
    inline uint32_t g_noRoom = 0u;
    inline float g_wide = 1.0f; // the wide view's width against 4:3 (install)

    // The map the field on the screen was loaded for; 0 while there is none. Looked up at the main camera's first picture and at
    // the frame's end, not in between: no field's end is missed and no half-written change is read. After a state load what was
    // known before does not count: kCurMap again. g_shown: the last answer (wide_hide.h).
    inline uint32_t g_shown = 0u;
    inline uint32_t shownMap(const uint8_t *rdram)
    {
        static uint32_t loads = 0u;
        uint32_t &map = g_shown;
        const auto word = [&](uint32_t at)
        {
            uint32_t v;
            std::memcpy(&v, rdram + (at & PS2_RAM_MASK), 4);
            return v;
        };
        const uint32_t field = word(kFieldPtr), now = ps2x::savestate::loadCount();
        if (!field || (word(field + 4u) & 0xFFu) == 0u)
            return map = 0u;
        if (!map || loads != now || word(field + 0x264u) == 0u) // a door holds the field (lock) from the tick it changes kCurMap in
            map = word(kCurMap);
        loads = now;
        return map;
    }

    inline float fl(uint32_t v)
    {
        float f;
        std::memcpy(&f, &v, 4);
        return f;
    }

    inline void draw(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t cam)
    {
        const uint32_t map = shownMap(rdram);
        const Room *room = find(map);
        if (!room)
            return;
        const uint32_t game = READ32(kGamePtr), field = READ32(kFieldPtr);
        if (!game || !field || READ32(kMenuOpen) != 0u || (READ32(ADD32(game, 0x3ACu)) & 0xFFFu) != 6u || (READ32(ADD32(field, 4u)) & 0xFFu) == 0u)
            return;
        const uint32_t ltm = READ32(ADD32(cam, 4u));
        const float at[3] = {fl(READ32(ADD32(ltm, 0x80u))), fl(READ32(ADD32(ltm, 0x84u))), fl(READ32(ADD32(ltm, 0x88u)))};
        const bool held = (READ32(ADD32(field, 0x264u)) & 2u) != 0u;
        if (!held)
            g_moved = false;
        else if (std::fabs(at[0] - g_cam[0]) + std::fabs(at[1] - g_cam[1]) + std::fabs(at[2] - g_cam[2]) > 60.0f)
            g_moved = true; // a cut to the event's own camera (a door or a talk only lets it glide on: no change in view)
        std::memcpy(g_cam, at, sizeof(at));
        // The field's camera object: it plays a scene's camera instead of the room's own while one of these is set.
        const uint32_t camera = READ32(ADD32(field, 0xC4u));
        bool post = false;
        if (!camera || (READ32(ADD32(camera, 0xCu)) & 0xFFu) != 0u || (READ32(ADD32(camera, 0x1B4u)) & 0xFFu) != 0u || READ32(ADD32(camera, 0x1C4u)) != 0u)
        {
            g_moved = held;
            if (!camera || !outsideWindow(map, at))
                return;
            post = true;
        }
        if (g_moved && !post)
            return;
        float view[16];
        for (uint32_t i = 0; i < 16u; ++i)
            view[i] = fl(READ32(ADD32(cam, 0x20u + 4u * i)));
        Shape s[kWalls];
        if (post)
            postWall(view, fl(READ32(ADD32(cam, 0x80u))), s[0]);
        else
            shapes(*room, view, at, fl(READ32(ADD32(cam, 0x80u))), g_wide, s);
        uint32_t regs = 3u, n = 0u; // TEST on, colour, TEST back
        for (const Shape &w : s)
            regs += w.n >= 3u ? 1u + w.n : 0u, n += w.n >= 3u;
        if (regs == 3u)
            return;
        // The packet sub_001A75B8 opened (GS data, built in a half of the scratchpad): the walls must fit behind it.
        uint32_t p = READ32(kPacket);
        const uint32_t half = READ32(kHalf), used = p - half, bytes = (regs + 1u) * 16u;
        if ((READ32(kOpen) & 0x80000000u) == 0u || (p & 0xFFFFC000u) != 0x70000000u || used + bytes + 0x80u > kHalfSize ||
            READ32(kRam) + used + bytes + 0x80u >= READ32(kRamEnd))
        {
            if (g_noRoom++ == 0u)
                std::fprintf(stderr, "[wide-rooms] no space in the camera's packet (%u bytes used): not drawn\n", used);
            return;
        }
        const uint32_t start = p;
        auto put = [&](uint32_t a, uint32_t b, uint32_t c, uint32_t d)
        {
            WRITE32(p, a);
            WRITE32(ADD32(p, 4u), b);
            WRITE32(ADD32(p, 8u), c);
            WRITE32(ADD32(p, 12u), d);
            p += 16u;
        };
        const uint32_t raster = READ32(ADD32(cam, 0x60u)), parent = READ32(raster);
        const double w = int32_t(READ32(ADD32(raster, 0xCu))), h = int32_t(READ32(ADD32(raster, 0x10u)));
        const uint32_t off = READ32(ADD32(raster, 0x1Cu));
        const double ox = int16_t(off & 0xFFFFu) - int32_t(READ32(ADD32(parent, 0xCu))) / 2 + 2048, oy = int16_t(off >> 16) - int32_t(READ32(ADD32(parent, 0x10u))) / 2 + 2048;
        const double zScale = fl(READ32(ADD32(cam, 0x8Cu))), zShift = fl(READ32(ADD32(cam, 0x90u)));
        put(0x8000u | regs, 0x10000000u, 0xEu, 0u);
        put(0x50000u, 0u, 0x47u, 0u); // depth test: nearer or equal, no alpha test
        put(post ? kPostColour : 0x80000000u, 0x3F800000u, 0x01u, 0u);
        for (const Shape &wall : s)
        {
            if (wall.n < 3u)
                continue;
            put(5u, 0u, 0x00u, 0u); // a triangle fan, one colour
            for (uint32_t i = 0; i < wall.n; ++i)
            {
                const Point &q = wall.p[i];
                const uint32_t x = uint32_t((ox + w * q.x / q.z) * 16.0 + 0.5), y = uint32_t((oy + h * q.y / q.z) * 16.0 + 0.5);
                const double z = zShift + zScale / q.z;
                put((x & 0xFFFFu) | y << 16, z <= 0.0 ? 0u : z >= 16777215.0 ? 16777215u : uint32_t(z), 0x05u, 0u);
            }
        }
        put(READ32(kTests), READ32(kTests + 4u), 0x47u, 0u);
        WRITE32(kPacket, p);
        WRITE32(kRamNext, READ32(kRamNext) + (p - start));
        if (g_loggedMap != map)
        {
            g_loggedMap = map;
            std::fprintf(stderr, "[wide-rooms] map %u: the space beside the room is closed (camera %.0f %.0f %.0f, %u walls)\n", map, at[0], at[1], at[2],
                         n);
        }
    }

    inline void constants(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t cam = GPR_U32(ctx, 4);
        if (ctx->pc == kConstants && GPR_U32(ctx, 31) == kFromBegin && cam && g_open)
        {
            const uint32_t sys = READ32(kSysPtr);
            if (sys && READ32(ADD32(sys, 0x74u)) == cam)
            {
                g_open = false; // the frame's first picture of the main camera: the field's
                if (g_observer)
                    g_observer(rdram, ctx, runtime, cam);
                if (g_rooms)
                    draw(rdram, ctx, runtime, cam);
            }
        }
        sub_001BCE98_0x1bce98(rdram, ctx, runtime);
    }
}

inline void frameEnd(const uint8_t *rdram)
{
    detail::shownMap(rdram);
    detail::g_open = true;
}
inline bool install(PS2Runtime &runtime, float wide, detail::Observer observer = nullptr)
{
    detail::g_wide = wide;
    detail::g_observer = observer;
    detail::g_rooms = true;
    const char *v = std::getenv("PS2X_WIDE_ROOMS");
    if (v && (!std::strcmp(v, "0") || !std::strcmp(v, "off")))
    {
        std::fprintf(stderr, "[wide-rooms] off (PS2X_WIDE_ROOMS=%s)\n", v);
        detail::g_rooms = false;
        if (!observer)
            return true;
    }
    return runtime.replaceFunction(detail::kConstants, &detail::constants);
}
} // namespace toa::wide_rooms
