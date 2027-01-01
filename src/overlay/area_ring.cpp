#include "area_ring.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <span>

namespace toa::overlay
{
namespace
{
    constexpr float kRadius = 118.0f, kMargin = 49.0f; // of 1080 lines
    constexpr float kPrompt = 134.0f; // above the game's own prompt in this corner (Talk and the like, lines 968 to 1042 of 1080)
    constexpr float kRim = 10.0f;                      // the rim reaches this far out of the circle
    constexpr float kSignsWithin = 0.84f, kMarksWithin = 0.86f; // of the radius: signs end there, marks stay at that line
    constexpr float kBeside = 25.0f;                   // a shop or a bed keeps this far from a mark, so that both can be read,
    constexpr float kBesideWithin = 0.89f;             // and inside the rim
    constexpr float kPi = 3.14159265f;

    struct Vec
    {
        float x, y;
    };
    struct Rgb
    {
        float r, g, b;
    };
    constexpr Rgb kDark{64, 43, 35}, kCream{255, 254, 231}, kBrown{137, 111, 99}, kInk{38, 24, 10};

    // Half the side of a cell of the sheet, in units: the rim, the arrow and the signs.
    constexpr float kArrowHalf = 24.0f, kSignHalf = 18.0f;
    struct Cells
    {
        uint32_t rim, arrow, sign, width, height;
        explicit Cells(float unit)
            : rim(uint32_t(std::ceil((kRadius + kRim) * unit)) * 2u + 4u), arrow(uint32_t(std::ceil(kArrowHalf * unit)) * 2u),
              sign(uint32_t(std::ceil(kSignHalf * unit)) * 2u), width(std::max(rim, arrow + sign * uint32_t(area_map::kSigns))), height(rim + std::max(arrow, sign))
        {
        }
    };

    // Distance to a closed outline, negative inside.
    float toOutline(std::span<const Vec> p, float x, float y)
    {
        float best = 1e9f;
        bool inside = false;
        for (size_t i = 0, j = p.size() - 1u; i < p.size(); j = i++)
        {
            const float ex = p[j].x - p[i].x, ey = p[j].y - p[i].y, wx = x - p[i].x, wy = y - p[i].y;
            const float t = std::clamp((wx * ex + wy * ey) / std::max(1e-6f, ex * ex + ey * ey), 0.0f, 1.0f);
            best = std::min(best, std::hypot(wx - ex * t, wy - ey * t));
            if ((p[i].y > y) != (p[j].y > y) && x < (p[j].x - p[i].x) * (y - p[i].y) / (p[j].y - p[i].y) + p[i].x)
                inside = !inside;
        }
        return inside ? -best : best;
    }

    struct Sheet
    {
        std::vector<uint8_t> rgba;
        uint32_t width;
        // A colour over what is there; `out`: pixels outside the shape's edge.
        void put(uint32_t x, uint32_t y, Rgb c, float out)
        {
            const float a = std::clamp(0.5f - out, 0.0f, 1.0f);
            if (a <= 0.0f)
                return;
            uint8_t *p = rgba.data() + (size_t(y) * width + x) * 4u;
            const float below = float(p[3]) / 255.0f, all = a + below * (1.0f - a);
            const float color[3] = {c.r, c.g, c.b};
            for (int i = 0; i < 3; ++i)
                p[i] = uint8_t(std::lround((color[i] * a + float(p[i]) * below * (1.0f - a)) / all));
            p[3] = uint8_t(std::lround(all * 255.0f));
        }
    };

    std::array<Vec, 10> starShape(float radius, float waist)
    {
        std::array<Vec, 10> p{};
        for (int k = 0; k < 10; ++k)
        {
            const float r = k % 2 == 0 ? radius : radius * waist;
            p[size_t(k)] = {std::sin(float(k) * kPi / 5.0f) * r, -std::cos(float(k) * kPi / 5.0f) * r};
        }
        return p;
    }

    float toRoundedSquare(float half, float corner, float x, float y)
    {
        const float dx = std::fabs(x) - half + corner, dy = std::fabs(y) - half + corner;
        return std::hypot(std::max(dx, 0.0f), std::max(dy, 0.0f)) + std::min(std::max(dx, dy), 0.0f) - corner;
    }
    // About right near the edge, which is all it is asked for.
    float toEllipse(float rx, float ry, float x, float y) { return (std::hypot(x / rx, y / ry) - 1.0f) * std::min(rx, ry); }

    // The way out to the world map: a green field with a road that winds up to the hills.
    void paintRoad(Sheet &s, uint32_t px, uint32_t py, float x, float y, float unit)
    {
        constexpr float kHalf = 8.6f, kIn = kHalf * 0.86f;
        constexpr int kSteps = 24;
        static const std::vector<Vec> road = []
        {
            constexpr std::array<Vec, 7> p{{{-0.22f, 0.82f}, {-0.22f, 0.82f}, {0.40f, 0.48f}, {-0.32f, 0.12f}, {0.16f, -0.16f}, {0.02f, -0.36f}, {0.02f, -0.36f}}};
            std::vector<Vec> out;
            for (size_t i = 1; i + 2 < p.size(); ++i)
                for (int k = 0; k < kSteps; ++k)
                {
                    const float t = float(k) / float(kSteps);
                    const auto at = [&](float Vec::*m)
                    {
                        const float a = p[i - 1].*m, b = p[i].*m, c = p[i + 1].*m, d = p[i + 2].*m;
                        return 0.5f * (2.0f * b + (c - a) * t + (2.0f * a - 5.0f * b + 4.0f * c - d) * t * t + (3.0f * b - a - 3.0f * c + d) * t * t * t) * kHalf;
                    };
                    out.push_back({at(&Vec::x), at(&Vec::y)});
                }
            return out;
        }();
        static constexpr std::array<Vec, 5> kHills{{{-kIn, -0.30f * kHalf}, {-0.42f * kHalf, -0.62f * kHalf}, {-0.10f * kHalf, -0.36f * kHalf}, {0.32f * kHalf, -0.70f * kHalf}, {kIn, -0.30f * kHalf}}};
        const float edge = toRoundedSquare(kHalf, kHalf * 0.32f, x, y), in = toRoundedSquare(kIn, kHalf * 0.24f, x, y);
        if (edge * unit > 1.0f)
            return;
        s.put(px, py, kDark, edge * unit);
        s.put(px, py, {64, 122, 58}, in * unit);
        s.put(px, py, {38, 82, 40}, std::max(toOutline(kHills, x, y), in) * unit);
        float way = 1e9f;
        for (size_t i = 0; i < road.size(); ++i)
        {
            const float w = kHalf * (0.21f - 0.15f * float(i) / float(road.size()));
            way = std::min(way, toEllipse(w, w * 0.8f, x - road[i].x, y - road[i].y));
        }
        s.put(px, py, kCream, std::max(way, in) * unit);
    }

    // The save point: a pale crystal of three faces, lit from the upper left.
    void paintCrystal(Sheet &s, uint32_t px, uint32_t py, float x, float y, float unit)
    {
        constexpr float kR = 9.4f, kTall = kR * 0.70f, kSlope = kR * 0.34f, kWide = kR * 0.38f, kEdge = kR * 0.14f;
        const float r = std::hypot(x, y);
        s.put(px, py, kDark, (r - kR) * unit);
        s.put(px, py, {0, 112, 108}, (r - kR * 0.86f) * unit);
        static constexpr std::array<Vec, 6> kAll{{{0, -kTall}, {kWide, kSlope - kTall}, {kWide, kTall - kSlope}, {0, kTall}, {-kWide, kTall - kSlope}, {-kWide, kSlope - kTall}}};
        const float all = toOutline(kAll, x, y);
        if (all * unit > 0.5f)
            return;
        // the faces meet without a gap: a colour for the whole stone by where the point is
        constexpr Rgb kFaces[3][3] = {{{226, 250, 246}, {196, 238, 232}, {150, 214, 207}}, {{255, 255, 255}, {240, 252, 250}, {206, 240, 235}}, {{150, 214, 207}, {118, 196, 189}, {84, 170, 163}}};
        const float tip = std::clamp((kTall - std::fabs(y)) / kSlope, 0.05f, 1.0f); // the faces narrow to the tips
        const int face = x < -kEdge * tip ? 0 : x < kEdge * 1.3f * tip ? 1 : 2, part = y < kSlope - kTall ? 0 : y < kTall - kSlope ? 1 : 2;
        s.put(px, py, kFaces[face][part], all * unit);
    }

    // One sign, x / y in units from its middle; returns by layers from below.
    void paintSign(Sheet &s, uint32_t px, uint32_t py, area_map::Sign sign, float x, float y, float unit)
    {
        using area_map::Sign;
        const float r = std::hypot(x, y);
        switch (sign)
        {
        case Sign::Person:
            s.put(px, py, {24, 52, 22}, (r - 4.2f) * unit);
            s.put(px, py, {86, 168, 72}, (r - 2.9f) * unit);
            break;
        case Sign::Door:
            s.put(px, py, kDark, (r - 4.2f) * unit);
            s.put(px, py, {200, 156, 72}, (r - 3.0f) * unit);
            break;
        case Sign::WorldExit:
            paintRoad(s, px, py, x, y, unit);
            break;
        case Sign::Bed: // a crescent moon
            s.put(px, py, kDark, (r - 9.4f) * unit);
            s.put(px, py, {52, 82, 142}, (r - 8.0f) * unit);
            s.put(px, py, kCream, std::max(std::hypot(x + 0.2f, y) - 5.9f, 4.9f - std::hypot(x - 2.7f, y + 1.5f)) * unit);
            break;
        case Sign::Shop: // a tied money bag
        {
            s.put(px, py, kDark, (r - 9.4f) * unit);
            s.put(px, py, {178, 48, 40}, (r - 8.0f) * unit);
            constexpr std::array<Vec, 4> kNeck{{{-3.0f, -5.6f}, {3.0f, -5.6f}, {1.5f, -2.6f}, {-1.5f, -2.6f}}};
            s.put(px, py, kCream, std::min(toOutline(kNeck, x, y), toEllipse(4.6f, 3.9f, x, y - 1.7f)) * unit);
            break;
        }
        case Sign::SavePoint:
            paintCrystal(s, px, py, x, y, unit);
            break;
        case Sign::SideQuest:
        case Sign::LastChance:
        {
            // the world map's pin: an exclamation mark in a round badge
            s.put(px, py, kInk, (r - 12.0f) * unit);
            s.put(px, py, sign == Sign::SideQuest ? Rgb{255, 206, 74} : Rgb{255, 118, 40}, (r - 10.0f) * unit);
            constexpr std::array<Vec, 4> kBar{{{-2.1f, -6.6f}, {2.1f, -6.6f}, {1.2f, 1.6f}, {-1.2f, 1.6f}}};
            s.put(px, py, kInk, toOutline(kBar, x, y) * unit);
            s.put(px, py, kInk, (std::hypot(x, y - 4.9f) - 1.9f) * unit);
            break;
        }
        case Sign::Story:
        {
            static const std::array<Vec, 10> out = starShape(16.5f, 0.56f), in = starShape(12.2f, 0.52f);
            s.put(px, py, kInk, toOutline(out, x, y) * unit);
            s.put(px, py, Rgb{255, 255, 255}, toOutline(in, x, y) * unit);
            break;
        }
        }
    }
}

RingPlace ringPlace(uint32_t areaWidth, uint32_t areaHeight, float aspect)
{
    const float w = float(areaWidth), h = float(areaHeight);
    if (areaWidth < 320u || areaHeight < 240u)
        return {};
    const float pw = aspect > 0.0f ? std::min(w, h * aspect) : w, ph = aspect > 0.0f ? std::min(h, w / aspect) : h;
    RingPlace p;
    p.unit = ph / 1080.0f;
    p.radius = kRadius * p.unit;
    p.x = std::round((w + pw) * 0.5f - (kMargin + kRadius) * p.unit);
    p.y = std::round((h + ph) * 0.5f - (kPrompt + kRadius) * p.unit);
    return p;
}

SignSheet makeSignSheet(float unit)
{
    const Cells cells(unit);
    Sheet s{std::vector<uint8_t>(size_t(cells.width) * cells.height * 4u, uint8_t(0)), cells.width};
    const float middle = float(cells.rim) * 0.5f, radius = kRadius * unit;
    for (uint32_t y = 0; y < cells.rim; ++y)
        for (uint32_t x = 0; x < cells.rim; ++x)
        {
            const float r = std::hypot(float(x) + 0.5f - middle, float(y) + 0.5f - middle) - radius;
            if (r < -4.0f * unit - 1.0f || r > kRim * unit + 1.0f)
                continue;
            const auto band = [&](Rgb c, float at, float wide) { s.put(x, y, c, std::fabs(r - at * unit) - wide * 0.5f * unit); };
            band(kDark, 6.4f, 1.8f);
            band(kCream, 4.4f, 2.8f);
            band(kBrown, 1.8f, 2.8f);
            band(kCream, -0.5f, 2.2f);
            band(kDark, -2.0f, 1.6f);
        }
    // the arrow of the world map: up
    constexpr float kArrow = 1.25f;
    static constexpr std::array<Vec, 8> kShape{{{0.0f, -13.5f}, {6.0f, -1.1f}, {6.0f, 11.5f}, {3.6f, 11.5f}, {0.0f, 7.9f}, {-3.6f, 11.5f}, {-6.0f, 11.5f}, {-6.0f, -1.1f}}};
    const auto arrow = [&](float grow, float squeeze)
    {
        std::array<Vec, 8> p = kShape;
        for (Vec &v : p)
            v = {v.x * grow * kArrow, v.y * grow * squeeze * kArrow};
        return p;
    };
    const std::array<Vec, 8> edge = arrow(1.18f, 0.97f), light = arrow(1.0f, 1.0f), core = arrow(0.72f, 0.97f);
    for (uint32_t y = 0; y < cells.arrow; ++y)
        for (uint32_t x = 0; x < cells.arrow; ++x)
        {
            const float ux = (float(x) + 0.5f - float(cells.arrow) * 0.5f) / unit, uy = (float(y) + 0.5f - float(cells.arrow) * 0.5f) / unit;
            s.put(x, cells.rim + y, {59, 39, 34}, toOutline(edge, ux, uy) * unit);
            s.put(x, cells.rim + y, {232, 230, 205}, toOutline(light, ux, uy) * unit);
            s.put(x, cells.rim + y, {226, 92, 30}, toOutline(core, ux, uy) * unit);
        }
    for (int k = 0; k < area_map::kSigns; ++k)
        for (uint32_t y = 0; y < cells.sign; ++y)
            for (uint32_t x = 0; x < cells.sign; ++x)
                paintSign(s, cells.arrow + uint32_t(k) * cells.sign + x, cells.rim + y, area_map::Sign(k), (float(x) + 0.5f - float(cells.sign) * 0.5f) / unit,
                          (float(y) + 0.5f - float(cells.sign) * 0.5f) / unit, unit);
    return {unit, cells.width, cells.height, std::make_shared<const std::vector<uint8_t>>(std::move(s.rgba))};
}

std::shared_ptr<const render::OverlayList> ringList(const area_map::View &view, const RingPlace &place, const SignSheet &sheet, const RingIds &ids,
                                                    uint32_t areaWidth, uint32_t areaHeight)
{
    if (view.opacity <= 0.0f || !view.picture || !view.pixels || view.picture->width == 0u || place.empty() || !sheet.rgba || view.radius <= 0.0f)
        return nullptr;
    auto list = std::make_shared<render::OverlayList>();
    list->displayWidth = float(areaWidth);
    list->displayHeight = float(areaHeight);
    list->textures.push_back({ids.white, 1u, 2u, 2u, ids.whitePixels});
    list->textures.push_back({ids.plan, view.version, view.picture->width, view.picture->height, view.pixels});
    list->textures.push_back({ids.sheet, ids.sheetVersion, sheet.width, sheet.height, sheet.rgba});
    constexpr uint32_t kWhite = ~0u >> 8;
    const auto alpha = [&](float a) { return uint32_t(std::lround(std::clamp(a * view.opacity, 0.0f, 1.0f) * 255.0f)) << 24; };
    const auto begin = [&](uint64_t texture)
    {
        render::OverlayCommand c{};
        c.clip[2] = float(areaWidth);
        c.clip[3] = float(areaHeight);
        c.texture = texture;
        c.indexOffset = uint32_t(list->indices.size());
        c.vertexOffset = uint32_t(list->vertices.size());
        list->commands.push_back(c);
    };
    const auto index = [&](uint32_t i)
    {
        list->indices.push_back(uint16_t(i));
        ++list->commands.back().indexCount;
    };
    // the disc, once dark and once with the plan
    constexpr int kSides = 72;
    const float sinH = std::sin(view.heading), cosH = std::cos(view.heading), scale = view.radius / place.radius; // units a pixel
    const area_map::PlanPicture &plan = *view.picture;
    const auto disc = [&](uint32_t color, auto &&uv)
    {
        const uint32_t base = uint32_t(list->vertices.size()) - list->commands.back().vertexOffset;
        const auto point = [&](float dx, float dy)
        {
            const Vec t = uv(dx, dy);
            list->vertices.push_back({place.x + dx, place.y + dy, t.x, t.y, color});
        };
        point(0, 0);
        for (int k = 0; k < kSides; ++k)
        {
            const float a = float(k) * 2.0f * kPi / float(kSides);
            point(std::sin(a) * place.radius, -std::cos(a) * place.radius);
        }
        for (uint32_t k = 0; k < uint32_t(kSides); ++k)
        {
            index(base);
            index(base + 1u + k);
            index(base + 1u + (k + 1u) % uint32_t(kSides));
        }
    };
    begin(ids.white);
    disc(alpha(150.0f / 255.0f) | (36u << 16) | (40u << 8) | 44u, [](float, float) { return Vec{0.5f, 0.5f}; });
    begin(ids.plan);
    disc(alpha(1.0f) | kWhite, [&](float dx, float dy)
         {
             // right on the ring = (cos h, sin h) on the floor, up = (sin h, -cos h)
             const float wx = view.x + (dx * cosH - dy * sinH) * scale, wz = view.z + (dx * sinH + dy * cosH) * scale;
             return Vec{(wx - plan.x0) / plan.texel / float(plan.width), (wz - plan.z0) / plan.texel / float(plan.height)};
         });
    // signs, arrow and rim
    begin(ids.sheet);
    const Cells cells(sheet.unit);
    const auto sprite = [&](float cx, float cy, uint32_t sx, uint32_t sy, uint32_t side, float turn, float opacity)
    {
        const uint32_t base = uint32_t(list->vertices.size()) - list->commands.back().vertexOffset;
        const float half = float(side) * 0.5f, s = std::sin(turn), c = std::cos(turn);
        for (const Vec q : {Vec{-half, -half}, Vec{half, -half}, Vec{half, half}, Vec{-half, half}})
            list->vertices.push_back({cx + q.x * c - q.y * s, cy + q.x * s + q.y * c, (float(sx) + q.x + half) / float(sheet.width),
                                      (float(sy) + q.y + half) / float(sheet.height), alpha(opacity) | kWhite});
        for (const uint32_t i : {0u, 1u, 2u, 0u, 2u, 3u})
            index(base + i);
    };
    // where the signs land, seen from the ring's middle
    struct Placed
    {
        float x, y;
        area_map::Sign sign;
    };
    std::vector<Placed> placed;
    for (const area_map::Dot &d : view.dots)
    {
        const float wx = (d.x - view.x) / scale, wz = (d.z - view.z) / scale;
        Placed p{wx * cosH + wz * sinH, -wx * sinH + wz * cosH, d.sign};
        const float away = std::hypot(p.x, p.y) / place.radius;
        if (d.sign >= area_map::Sign::SideQuest)
        {
            if (away > kMarksWithin)
            {
                p.x *= kMarksWithin / away;
                p.y *= kMarksWithin / away;
            }
        }
        else if (away > kSignsWithin)
            continue;
        placed.push_back(p);
    }
    for (Placed &p : placed)
        if (p.sign == area_map::Sign::Shop || p.sign == area_map::Sign::Bed)
            for (const Placed &mark : placed)
            {
                const float dx = p.x - mark.x, dy = p.y - mark.y, off = std::hypot(dx, dy), beside = kBeside * place.unit;
                if (mark.sign < area_map::Sign::SideQuest || off >= beside)
                    continue;
                if (off > place.unit)
                {
                    p.x = mark.x + dx / off * beside;
                    p.y = mark.y + dy / off * beside;
                }
                else // the same place: along the ring, so that it stays inside and does not jump when the map turns
                {
                    const float far = std::hypot(mark.x, mark.y);
                    p.x = mark.x + (far > place.unit ? -mark.y / far : 1.0f) * beside;
                    p.y = mark.y + (far > place.unit ? mark.x / far : 0.0f) * beside;
                }
                if (const float away = std::hypot(p.x, p.y) / place.radius; away > kBesideWithin)
                {
                    p.x *= kBesideWithin / away;
                    p.y *= kBesideWithin / away;
                }
            }
    sprite(place.x, place.y, 0u, 0u, cells.rim, 0.0f, 1.0f);
    for (const Placed &p : placed) // the view has them in order: marks over signs
        sprite(std::round(place.x + p.x), std::round(place.y + p.y), cells.arrow + uint32_t(p.sign) * cells.sign, cells.rim, cells.sign, 0.0f, 1.0f);
    sprite(place.x, place.y, 0u, cells.rim, cells.arrow, view.face, 1.0f);
    return render::overlayValid(*list) ? list : nullptr;
}
}
