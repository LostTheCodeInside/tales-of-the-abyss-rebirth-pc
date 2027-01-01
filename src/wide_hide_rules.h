// #58. One sample per field picture, before the GS can make in-between pictures.
#pragma once

#include <cmath>
#include <cstdint>

namespace toa::wide_hide
{
inline bool listed(uint32_t map)
{
    constexpr uint32_t maps[] = {255, 256, 257, 258, 259};
    for (uint32_t m : maps)
        if (m == map)
            return true;
    return false;
}

struct Vec
{
    double x, y, z;
    bool valid() const { return std::isfinite(x) && std::isfinite(y) && std::isfinite(z); }
    double dot(Vec b) const { return x * b.x + y * b.y + z * b.z; }
    Vec operator-(Vec b) const { return {x - b.x, y - b.y, z - b.z}; }
};
struct Sphere { Vec center; double radius; };
struct Plane
{
    Vec n;
    double d;
    double at(Vec p) const { return n.dot(p) + d; }
    bool valid() const { return n.valid() && std::isfinite(d) && n.dot(n) > 0; }
};
struct Camera
{
    uint32_t id;
    Vec eye;
    Plane x, depth; // original 4:3 x column and shared z column. Picture spans 0..z.
    Plane wide[5];  // left, right, top, bottom of the wide picture and the eye's own plane, outward facing
    double more = 0; // what the wide picture shows on each side, in original picture widths

    static Plane mix(double a, const Plane &p, double b, const Plane &q)
    {
        return {{a * p.n.x + b * q.n.x, a * p.n.y + b * q.n.y, a * p.n.z + b * q.n.z}, a * p.d + b * q.d};
    }
    void edges(const Plane &y, double width)
    {
        more = (width - 1) / 2;
        wide[0] = mix(-1, x, -more, depth);
        wide[1] = mix(1, x, -1 - more, depth);
        wide[2] = mix(-1, y, 0, depth);
        wide[3] = mix(1, y, -1, depth);
        wide[4] = mix(-1, depth, 0, depth);
    }

    bool valid() const
    {
        if (!id || !eye.valid() || !x.valid() || !depth.valid())
            return false;
        for (const Plane &p : wide)
            if (!p.valid())
                return false;
        return true;
    }
    bool cutFrom(const Camera &old) const
    {
        const Vec v = eye - old.eye;
        // Same distance test as wide_rooms. Also catch a reverse shot from the same place.
        return id != old.id || std::fabs(v.x) + std::fabs(v.y) + std::fabs(v.z) > 60 ||
               depth.n.dot(old.depth.n) < 0.94 * std::sqrt(depth.n.dot(depth.n) * old.depth.n.dot(old.depth.n));
    }
    // Positive clearance from the closest side, in fractions of the original picture.
    // Transform the planes, not just the centre: a sphere can touch an oblique plane.
    // A part's sphere spans its height; a standing body is about half as wide, so the sphere alone would touch the
    // original picture while the character is well outside it.
    static constexpr double kBody = 0.55;
    double gap(Sphere s) const
    {
        s.radius *= kBody;
        const double z = depth.at(s.center), u = x.at(s.center);
        if (z <= 0)
            return -1;
        const Vec n = x.n - depth.n;
        const double left = -u - s.radius * std::sqrt(x.n.dot(x.n));
        const double right = u - z - s.radius * std::sqrt(n.dot(n));
        return (left > right ? left : right) / z;
    }
    // How far the body has come in past the wide picture's left (right) edge, in original picture widths.
    double inside(Sphere s, bool right) const
    {
        s.radius *= kBody;
        const double z = depth.at(s.center), u = x.at(s.center);
        if (z <= 0)
            return -1;
        const Vec n = x.n - depth.n;
        return more + (right ? 1 - (u - s.radius * std::sqrt(n.dot(n))) / z : (u + s.radius * std::sqrt(x.n.dot(x.n))) / z);
    }
};
struct View
{
    bool wide = false, original = false, reveal = false;
    double inside[2] = {-1, -1}; // the whole body, from the left and from the right edge
    void add(Sphere s, const Camera &cam, const Camera *prev)
    {
        for (int i = 0; i < 2; ++i)
            if (const double in = cam.inside(s, i != 0); in > inside[i])
                inside[i] = in;
        for (const Plane &p : cam.wide)
            if (p.at(s.center) > s.radius * std::sqrt(p.n.dot(p.n)))
                return;
        wide = true;
        const double gap = cam.gap(s);
        original |= gap <= 0;
        // Show again early, not in the middle of the screen: when this pan brings the SAME sphere into the original
        // picture within kSoon pictures. A camera that only tilts changes the gap by almost nothing (#58).
        constexpr double kSoon = 90;
        reveal |= gap <= 0.01 || (prev && (prev->gap(s) - gap) * kSoon > gap);
    }
};

struct Decision { bool moved, hide, changed; double slide; }; // slide: to the right, in original picture widths
struct Scene
{
    struct Actor
    {
        uint32_t object;
        Vec start;
        unsigned cut;
        bool seen, moved, released, original, wide, hide, right;
        double from; // shown again by a pan: how far inside the picture that was, 0 = no slide
    };
    Actor actors[128]{};
    unsigned count = 0, cut = 0, serial = 0;
    uint32_t map = 0, loads = 0;
    Camera cam{}, previous{};

    void end()
    {
        map = count = cut = 0;
        cam = previous = {};
    }
    bool begin(uint32_t current, uint32_t generation, double width, bool locked, bool ownCamera, const Camera &next)
    {
        if (!listed(current) || !locked || !ownCamera || !(width > 1) || !next.valid())
        {
            end();
            return false;
        }
        if (map != current || loads != generation)
        {
            end();
            ++serial;
            map = current;
            loads = generation;
        }
        const bool fresh = !cut || next.cutFrom(cam);
        if (fresh)
            ++cut;
        previous = fresh ? Camera{} : cam;
        cam = next;
        return true;
    }

    Decision observe(uint32_t object, Vec pos, bool leader, bool walking, View view, bool valid)
    {
        if (!map || !object)
            return {};
        unsigned i = 0;
        while (i < count && actors[i].object != object)
            ++i;
        if (i == count)
        {
            if (count == sizeof(actors) / sizeof(*actors))
                return {}; // never evict a seen actor
            actors[count] = {};
            actors[count++].object = object;
        }
        Actor &a = actors[i];
        const bool first = a.cut != cut;
        if (first)
        {
            a.cut = cut;
            a.start = pos;
            a.moved = a.released = false;
            a.from = 0;
        }
        const bool moved = a.moved || walking || pos.x != a.start.x || pos.y != a.start.y || pos.z != a.start.z;
        a.seen |= leader || view.original || !valid || !pos.valid();
        a.released |= moved || view.reveal;
        const bool hide = view.wide && !a.seen && !a.released;
        // A pan shows somebody who already stands inside the wide picture: not there at once, but drawn outside its edge
        // and in with the pan, as the original picture has it. Only what the camera does moves it: no clock.
        if (!first && a.hide && !hide && !moved)
        {
            a.right = view.inside[1] < view.inside[0];
            a.from = view.inside[a.right] > 0 ? view.inside[a.right] + 0.01 : 0;
        }
        double slide = 0;
        if (a.from > 0)
        {
            const double way = a.from > 0.05 ? 2 * a.from : 0.1, t = std::fmin(std::fmax((view.inside[a.right] - a.from + 0.01) / way, 0), 1);
            slide = a.from * (1 - t * t * (3 - 2 * t)) * (a.right ? 1 : -1);
        }
        const bool changed = first || a.moved != moved || a.original != view.original || a.wide != view.wide || a.hide != hide;
        a.moved = moved;
        a.original = view.original;
        a.wide = view.wide;
        a.hide = hide;
        return {moved, hide, changed, slide};
    }
};
} // namespace toa::wide_hide
