// #58. EE thread only. Observe whole NPCs, never skip pose updates or individual atomics.
#pragma once

#include "wide_hide_rules.h"
#include "wide_rooms.h"
#include "runtime/ps2_save_state.h"

namespace toa::wide_hide
{
// kDraw is slot 3 of oCNpc's table: void, a0 = the character. It draws the round blot and then the body
// (0x212A10), nothing else, and leaves both out by itself when the character is off (+0x78 bit 7).
constexpr uint32_t kDraw = TOA_A(0x290060u), kModelUpdate = TOA_A(0x20B2A0u);
constexpr uint32_t kNpc = TOA_A(0x5D0BD0u), kCurrentCamera = TOA_A(0x5E8C28u);
constexpr uint32_t kModel = 0x118u; // model - 0x114 = actor + 4 (vtable, field60)
inline Scene scene;
inline uint32_t pending[128], queued, generation, field, mainCam;
inline bool logging, hiding, ready;
inline double width = 1;
inline PS2Runtime::RecompiledFunction updateOrig, drawOrig;

inline bool ram(uint32_t a, uint32_t n)
{
    return a && !(a & 3u) && a < PS2_RAM_SIZE && n <= PS2_RAM_SIZE - a;
}
inline uint32_t word(const uint8_t *r, uint32_t a)
{
    uint32_t v;
    std::memcpy(&v, r + a, 4);
    return v;
}
inline Vec point(const uint8_t *r, uint32_t a)
{
    float v[3];
    std::memcpy(v, r + a, sizeof(v));
    return {v[0], v[1], v[2]};
}

inline bool parts(const uint8_t *r, uint32_t model, View &view)
{
    const uint32_t clump = word(r, model + 0x58);
    if (!ram(clump, 12) || !word(r, model + 0x54))
        return false;
    const uint32_t head = clump + 8;
    uint32_t link = word(r, head);
    if (link == head)
        return false;
    for (unsigned i = 0; link != head; ++i)
    {
        if (i == 24 || link <= 0x40 || !ram(link - 0x40, 0x44))
            return false;
        const uint32_t atom = link - 0x40, frame = word(r, atom + 4);
        if (!ram(frame, 0x8C))
            return false;
        // Frame world transform, local bounding sphere and largest axis scale (NPC probe).
        const Vec local = point(r, atom + 0x1C);
        Vec c = point(r, frame + 0x80);
        double scale = 0;
        const double coeff[] = {local.x, local.y, local.z};
        for (unsigned j = 0; j < 3; ++j)
        {
            const Vec axis = point(r, frame + 0x50 + j * 16);
            const double len2 = axis.dot(axis);
            if (!axis.valid() || !(len2 > 0))
                return false;
            if (len2 > scale)
                scale = len2;
            c.x += coeff[j] * axis.x;
            c.y += coeff[j] * axis.y;
            c.z += coeff[j] * axis.z;
        }
        const double radius = wide_rooms::detail::fl(word(r, atom + 0x28)) * std::sqrt(scale);
        if (!c.valid() || !std::isfinite(radius) || radius <= 0)
            return false;
        view.add({c, radius}, scene.cam, scene.previous.id ? &scene.previous : nullptr);
        link = word(r, link);
    }
    return true;
}

inline bool npc(const uint8_t *r, uint32_t obj)
{
    return ram(obj, 0x6D0) && word(r, obj + 4) == kNpc;
}
inline Decision sample(const uint8_t *r, uint32_t obj)
{
    if (!npc(r, obj) || word(r, obj) != field)
        return {};
    const uint32_t player = word(r, field + 0x104); // autosave_card
    const bool leader = obj == player || (word(r, obj + 0x10) & 0x20);
    const bool walking = r[obj + 0x6CE] == 1 && r[obj + 0x6CD] != 0; // npc_unstick
    const Vec pos = point(r, obj + 0x18);
    View view;
    const bool valid = parts(r, obj + kModel, view);
    const Decision d = scene.observe(obj, pos, leader, walking, view, valid && ram(player, 4));
    if (logging && d.slide != 0)
        std::fprintf(stderr, "[wide-hide] slide %+.4f\n", d.slide);
    if (logging && d.changed)
        std::fprintf(stderr, "[wide-hide] map=%u scene=%u cut=%u obj=%08x pos=%.3f,%.3f,%.3f leader=%d moved=%d in43=%d wide=%d bounds=%d would=%s\n",
                     scene.map, scene.serial, scene.cut, obj, pos.x, pos.y, pos.z, leader, d.moved, view.original, view.wide, valid, d.hide ? "hide" : "show");
    return d;
}

// The main camera's matrix for one character: x + by * depth is the same body further to the side on the screen.
inline uint32_t shifted, keptX[4];
inline void unshift(uint8_t *r)
{
    for (uint32_t i = 0; shifted && i < 4; ++i)
        std::memcpy(r + shifted + 0x20 + i * 0x10, &keptX[i], 4);
    shifted = 0;
}
inline void shift(uint8_t *r, uint32_t cam, double by)
{
    if (!ram(cam, 0x84))
        return;
    for (uint32_t i = 0; i < 4; ++i)
    {
        const uint32_t at = cam + 0x20 + i * 0x10;
        keptX[i] = word(r, at);
        const float x = static_cast<float>(wide_rooms::detail::fl(keptX[i]) + by * wide_rooms::detail::fl(word(r, at + 8)));
        std::memcpy(r + at, &x, 4);
    }
    shifted = cam;
}

inline void syncLoad()
{
    const uint32_t now = ps2x::savestate::loadCount();
    if (now != generation)
    {
        generation = now;
        queued = field = mainCam = shifted = 0; // the RAM is another one: nothing to put back
        scene.end();
    }
}
inline void update(uint8_t *r, R5900Context *ctx, PS2Runtime *rt)
{
    if (ready && ctx->pc == kModelUpdate && listed(wide_rooms::detail::g_shown))
    {
        syncLoad();
        const uint32_t model = GPR_U32(ctx, 4);
        if (model > kModel && npc(r, model - kModel))
        {
            unsigned i = 0;
            while (i < queued && pending[i] != model - kModel)
                ++i;
            if (i == queued && queued < sizeof(pending) / sizeof(*pending))
                pending[queued++] = model - kModel;
        }
    }
    updateOrig(r, ctx, rt);
}

inline bool locked(const uint8_t *r)
{
    using namespace wide_rooms::detail;
    const uint32_t game = word(r, kGamePtr);
    if (!ram(field, 0x268) || !ram(game, 0x3B0) || word(r, kMenuOpen) || (word(r, game + 0x3AC) & 0xFFF) != 6 ||
        !r[field + 4] || !(word(r, field + 0x264) & 2))
        return false;
    const uint32_t camera = word(r, field + 0xC4);
    return ram(camera, 0x1C8) && (r[camera + 0xC] || r[camera + 0x1B4] || word(r, camera + 0x1C4));
}

inline void frameEnd(uint8_t *r)
{
    if (!ready)
        return;
    syncLoad();
    unshift(r);
    if (scene.map && (wide_rooms::detail::shownMap(r) != scene.map ||
                      word(r, wide_rooms::detail::kFieldPtr) != field || !locked(r)))
        scene.end();
    mainCam = 0;
}

// Called at the first main projection only. col43 is the checked, unwidened x column.
inline void picture(uint8_t *r, uint32_t cam, float wide, const uint32_t *col43)
{
    using namespace wide_rooms::detail;
    syncLoad();
    mainCam = 0;
    const unsigned n = queued;
    queued = 0;
    const uint32_t map = shownMap(r), nextField = word(r, kFieldPtr);
    if (field != nextField || scene.map != map)
        scene.end();
    field = nextField;
    if (!listed(map) || !locked(r))
        return scene.end();
    // A missing or stale projection disables this picture. Keep the scene's
    // seen set through a temporary loss of the 4:3 replica.
    if (!col43 || !ram(cam, 0x84) || word(r, cam + 0x14) != 1)
        return;
    const uint32_t frame = word(r, cam + 4);
    if (!ram(frame, 0x8C))
        return;
    Camera c{};
    c.id = word(r, field + 0xC4);
    c.eye = point(r, frame + 0x80);
    c.x = {{fl(col43[0]), fl(col43[1]), fl(col43[2])}, fl(col43[3])};
    c.depth = {{fl(word(r, cam + 0x28)), fl(word(r, cam + 0x38)), fl(word(r, cam + 0x48))}, fl(word(r, cam + 0x58))};
    // The edges of the picture from its own matrix. The game's culling planes are far outside it, so somebody
    // below the picture would count as seen.
    const Plane y = {{fl(word(r, cam + 0x24)), fl(word(r, cam + 0x34)), fl(word(r, cam + 0x44))}, fl(word(r, cam + 0x54))};
    width = wide;
    c.edges(y, width);
    const unsigned serial = scene.serial, cut = scene.cut;
    if (!c.valid() || !scene.begin(map, generation, width, true, true, c))
        return;
    mainCam = cam;
    if (logging && (scene.serial != serial || scene.cut != cut))
        std::fprintf(stderr, "[wide-hide] map=%u scene=%u cut=%u eye=%.1f,%.1f,%.1f\n", map, scene.serial, scene.cut, c.eye.x, c.eye.y, c.eye.z);
    for (unsigned i = 0; i < n; ++i)
        sample(r, pending[i]);
}

inline void draw(uint8_t *r, R5900Context *ctx, PS2Runtime *rt)
{
    syncLoad();
    static double slide; // of the call that runs; it may stop half way and go on in a later call
    static uint32_t back;
    if (ctx->pc == kDraw)
    {
        unshift(r);
        slide = 0;
        back = GPR_U32(ctx, 31);
        if (ready && hiding &&
            mainCam && word(r, kCurrentCamera) == mainCam && wide_rooms::detail::g_shown == scene.map &&
            word(r, wide_rooms::detail::kFieldPtr) == field && locked(r))
        {
            const Decision d = sample(r, GPR_U32(ctx, 4));
            if (d.hide)
            {
                ctx->pc = back;
                return;
            }
            slide = d.slide / width;
        }
    }
    if (slide == 0)
        return drawOrig(r, ctx, rt);
    if (!shifted)
        shift(r, mainCam, slide);
    drawOrig(r, ctx, rt);
    if (ctx->pc == back)
        unshift(r); // otherwise it stopped half way: the rest is drawn later, and the next draw or the end of the picture puts it back
}

inline bool install(PS2Runtime &rt)
{
    const char *mode = std::getenv("PS2X_WIDE_HIDE");
    if (mode && !std::strcmp(mode, "0"))
        return false;
    hiding = !(mode && !std::strcmp(mode, "log")); // log = only say what would be hidden
    logging = !hiding || (mode && !std::strcmp(mode, "2"));
    if (rt.hasFunction(kModelUpdate) && rt.hasFunction(kDraw))
    {
        updateOrig = rt.lookupFunction(kModelUpdate);
        drawOrig = rt.lookupFunction(kDraw);
        ready = rt.replaceFunction(kModelUpdate, &update) && rt.replaceFunction(kDraw, &draw);
        if (ready)
            return true;
    }
    std::fprintf(stderr, "[wide-hide] off: missing hook\n");
    return false;
}
} // namespace toa::wide_hide
