#include "area_plan.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace toa::area_map
{
namespace
{
    constexpr uint32_t kHeader = 0x10u, kPartSize = 24u, kMaxParts = 256u, kMaxModel = 4u << 20;
    constexpr uint32_t kMaxSide = 640u;     // cells along the longer side
    constexpr float kMinCell = 8.0f;
    constexpr float kFloorSlope = 0.55f;    // a triangle this flat or flatter is floor, the others are walls
    constexpr float kStep = 25.0f;          // higher edges stop the player
    constexpr float kHead = 90.0f;          // walls above this height over the floor do not
    constexpr float kBody = 18.0f;          // the player's radius
    constexpr float kSameFloor = 4.0f;      // floors closer than this are one
    constexpr float kClimb = 30.0f;         // from one cell to the next
    constexpr float kGap = 22.0f;           // thinner gaps are closed,
    constexpr float kHole = 26000.0f;       // and smaller holes filled (square units): pillars and seams, noise at this size
    constexpr float kFar = 1e9f;

    template <typename T>
    T at(std::span<const uint8_t> bytes, size_t offset)
    {
        T value;
        std::memcpy(&value, bytes.data() + offset, sizeof value);
        return value;
    }

    struct Triangle
    {
        Point p[3];
    };
    struct Wall
    {
        uint32_t cell;
        float low, high;
    };
    struct Floor
    {
        uint32_t cell;
        float y;
    };

    bool sane(const Point &p) { return std::fabs(p.x) < 1e5f && std::fabs(p.y) < 1e5f && std::fabs(p.z) < 1e5f; } // false for NaN too

    bool readModel(std::span<const uint8_t> model, std::vector<Triangle> &floors, std::vector<Triangle> &walls)
    {
        const uint32_t size = modelSize(model);
        if (size == 0u || size > model.size())
            return false;
        const uint32_t parts = at<uint32_t>(model, 8u);
        for (uint32_t k = 0; k < parts; ++k)
        {
            const size_t record = kHeader + size_t(kPartSize) * k;
            const uint32_t points = at<uint16_t>(model, record + 2u), count = at<uint16_t>(model, record + 6u);
            const uint32_t pointsAt = at<uint32_t>(model, record + 8u), trianglesAt = at<uint32_t>(model, record + 16u);
            if (uint64_t(pointsAt) + uint64_t(points) * 12u > size || uint64_t(trianglesAt) + uint64_t(count) * 12u > size)
                return false;
            for (uint32_t t = 0; t < count; ++t)
            {
                Triangle tri;
                bool good = true;
                for (uint32_t c = 0; c < 3u; ++c)
                {
                    const uint32_t index = at<uint16_t>(model, trianglesAt + size_t(t) * 12u + c * 2u);
                    if (index >= points)
                        return false;
                    tri.p[c] = at<Point>(model, pointsAt + size_t(index) * 12u);
                    good = good && sane(tri.p[c]);
                }
                if (!good)
                    continue;
                const Point &a = tri.p[0], &b = tri.p[1], &c = tri.p[2];
                const float ux = b.x - a.x, uy = b.y - a.y, uz = b.z - a.z, wx = c.x - a.x, wy = c.y - a.y, wz = c.z - a.z;
                const float nx = uy * wz - uz * wy, ny = uz * wx - ux * wz, nz = ux * wy - uy * wx;
                const float length = std::sqrt(nx * nx + ny * ny + nz * nz);
                (length > 0.0f && std::fabs(ny) / length > kFloorSlope ? floors : walls).push_back(tri);
            }
        }
        return !floors.empty();
    }

    // Squared distance transform of one row (Felzenszwalb, Huttenlocher), in cells.
    void distanceRow(const float *in, float *out, int n, int *site, float *border)
    {
        int k = 0;
        site[0] = 0;
        border[0] = -kFar;
        border[1] = kFar;
        for (int q = 1; q < n; ++q)
        {
            float s;
            for (;;)
            {
                const int v = site[k];
                s = ((in[q] + float(q) * float(q)) - (in[v] + float(v) * float(v))) / float(2 * (q - v));
                if (s > border[k] || k == 0)
                    break;
                --k;
            }
            if (s <= border[k])
                s = border[k]; // k == 0
            ++k;
            site[k] = q;
            border[k] = s;
            border[k + 1] = kFar;
        }
        k = 0;
        for (int q = 0; q < n; ++q)
        {
            while (border[k + 1] < float(q))
                ++k;
            const float d = float(q - site[k]);
            out[q] = d * d + in[site[k]];
        }
    }

    // Per cell the distance in cells to the nearest cell with mask == want.
    std::vector<float> distanceTo(const std::vector<uint8_t> &mask, uint8_t want, uint32_t w, uint32_t h)
    {
        const size_t longest = std::max(w, h);
        std::vector<float> d(size_t(w) * h), in(longest), out(longest), border(longest + 1u);
        std::vector<int> site(longest);
        for (size_t i = 0; i < d.size(); ++i)
            d[i] = mask[i] == want ? 0.0f : 1e7f;
        for (uint32_t y = 0; y < h; ++y)
        {
            distanceRow(d.data() + size_t(y) * w, out.data(), int(w), site.data(), border.data());
            std::copy_n(out.data(), w, d.data() + size_t(y) * w);
        }
        for (uint32_t x = 0; x < w; ++x)
        {
            for (uint32_t y = 0; y < h; ++y)
                in[y] = d[size_t(y) * w + x];
            distanceRow(in.data(), out.data(), int(h), site.data(), border.data());
            for (uint32_t y = 0; y < h; ++y)
                d[size_t(y) * w + x] = std::sqrt(out[y]);
        }
        return d;
    }

    void soften(std::vector<float> &field, uint32_t w, uint32_t h)
    {
        std::vector<float> row(std::max(w, h));
        const auto pass = [&](size_t start, size_t step, uint32_t n)
        {
            for (uint32_t i = 0; i < n; ++i)
                row[i] = field[start + step * i];
            for (uint32_t i = 0; i < n; ++i)
            {
                const auto v = [&](int k) { return row[size_t(std::clamp(int(i) + k, 0, int(n) - 1))]; };
                field[start + step * i] = (v(-2) + v(2) + 4.0f * (v(-1) + v(1)) + 6.0f * v(0)) / 16.0f;
            }
        };
        for (int turn = 0; turn < 2; ++turn)
        {
            for (uint32_t y = 0; y < h; ++y)
                pass(size_t(y) * w, 1u, w);
            for (uint32_t x = 0; x < w; ++x)
                pass(x, w, h);
        }
    }

    // The outline: gaps closed, small holes filled, then the smoothed distance to it.
    void outline(Plan &plan)
    {
        const uint32_t w = plan.width, h = plan.height;
        std::vector<uint8_t> mask(size_t(w) * h);
        for (size_t i = 0; i < mask.size(); ++i)
            mask[i] = plan.first[i + 1u] > plan.first[i];
        const float reach = std::max(1.0f, std::round(kGap / plan.cell));
        {
            const std::vector<float> out = distanceTo(mask, 1u, w, h);
            std::vector<uint8_t> grown(mask.size());
            for (size_t i = 0; i < mask.size(); ++i)
                grown[i] = out[i] <= reach;
            const std::vector<float> in = distanceTo(grown, 0u, w, h);
            for (size_t i = 0; i < mask.size(); ++i)
                mask[i] = mask[i] || (grown[i] && in[i] > reach);
        }
        std::vector<uint8_t> seen(mask);
        std::vector<uint32_t> queue;
        for (uint32_t start = 0; start < mask.size(); ++start)
        {
            if (seen[start])
                continue;
            queue.assign(1u, start);
            seen[start] = 1u;
            bool open = false;
            for (size_t i = 0; i < queue.size(); ++i)
            {
                const uint32_t c = queue[i], x = c % w, y = c / w;
                if (x == 0u || y == 0u || x + 1u == w || y + 1u == h)
                    open = true;
                const auto visit = [&](uint32_t n)
                {
                    if (!seen[n])
                    {
                        seen[n] = 1u;
                        queue.push_back(n);
                    }
                };
                if (x > 0u) visit(c - 1u);
                if (x + 1u < w) visit(c + 1u);
                if (y > 0u) visit(c - w);
                if (y + 1u < h) visit(c + w);
            }
            if (!open && float(queue.size()) * plan.cell * plan.cell < kHole)
                for (const uint32_t c : queue)
                    mask[c] = 1u;
        }
        const std::vector<float> out = distanceTo(mask, 1u, w, h), in = distanceTo(mask, 0u, w, h);
        plan.edge.resize(mask.size());
        for (size_t i = 0; i < mask.size(); ++i)
            plan.edge[i] = (mask[i] ? 0.5f - in[i] : out[i] - 0.5f) * plan.cell;
        soften(plan.edge, w, h);
    }
}

uint32_t modelSize(std::span<const uint8_t> header)
{
    if (header.size() < kHeader || std::memcmp(header.data(), "CB7 ", 4u) != 0)
        return 0u;
    const uint32_t parts = at<uint32_t>(header, 8u), size = at<uint32_t>(header, 12u);
    return parts != 0u && parts <= kMaxParts && size <= kMaxModel && size >= kHeader + parts * kPartSize ? size : 0u;
}

bool Plan::holds(const Point &p, float around) const
{
    if (empty())
        return false;
    const int r = int(std::ceil(around / cell)), cx = int(std::floor((p.x - x0) / cell)), cz = int(std::floor((p.z - z0) / cell));
    for (int z = std::max(0, cz - r); z <= std::min(int(height) - 1, cz + r); ++z)
        for (int x = std::max(0, cx - r); x <= std::min(int(width) - 1, cx + r); ++x)
            for (uint32_t i = first[size_t(z) * width + size_t(x)]; i < first[size_t(z) * width + size_t(x) + 1u]; ++i)
                if (std::fabs(floors[i] - p.y) < 80.0f)
                    return true;
    return false;
}

Plan makePlan(std::span<const uint8_t> model, std::span<const Point> from, const std::atomic<bool> *stop)
{
    const auto stopped = [stop] { return stop && stop->load(std::memory_order_relaxed); };
    std::vector<Triangle> floorFaces, wallFaces;
    if (!readModel(model, floorFaces, wallFaces) || stopped())
        return {};
    float lowX = kFar, highX = -kFar, lowZ = kFar, highZ = -kFar;
    for (const Triangle &t : floorFaces)
        for (const Point &p : t.p)
        {
            lowX = std::min(lowX, p.x), highX = std::max(highX, p.x);
            lowZ = std::min(lowZ, p.z), highZ = std::max(highZ, p.z);
        }
    Plan plan;
    plan.cell = std::max(kMinCell, std::max(highX - lowX, highZ - lowZ) / float(kMaxSide));
    const float cell = plan.cell;
    plan.width = uint32_t((highX - lowX) / cell) + 5u;
    plan.height = uint32_t((highZ - lowZ) / cell) + 5u;
    plan.x0 = lowX - 2.0f * cell;
    plan.z0 = lowZ - 2.0f * cell;
    const uint32_t w = plan.width, h = plan.height;
    const size_t cells = size_t(w) * h;
    const auto column = [&](float x) { return int(std::floor((x - plan.x0) / cell)); };
    const auto line = [&](float z) { return int(std::floor((z - plan.z0) / cell)); };

    // floors
    std::vector<Floor> hits;
    for (const Triangle &t : floorFaces)
    {
        const Point &a = t.p[0], &b = t.p[1], &c = t.p[2];
        const float d = (b.z - c.z) * (a.x - c.x) + (c.x - b.x) * (a.z - c.z);
        if (std::fabs(d) < 1e-6f)
            continue;
        const int x0 = std::max(0, column(std::min({a.x, b.x, c.x})) - 1), x1 = std::min(int(w) - 1, column(std::max({a.x, b.x, c.x})) + 1);
        const int z0 = std::max(0, line(std::min({a.z, b.z, c.z})) - 1), z1 = std::min(int(h) - 1, line(std::max({a.z, b.z, c.z})) + 1);
        for (int z = z0; z <= z1; ++z)
            for (int x = x0; x <= x1; ++x)
            {
                const float px = plan.x0 + (float(x) + 0.5f) * cell, pz = plan.z0 + (float(z) + 0.5f) * cell;
                const float l1 = ((b.z - c.z) * (px - c.x) + (c.x - b.x) * (pz - c.z)) / d;
                const float l2 = ((c.z - a.z) * (px - c.x) + (a.x - c.x) * (pz - c.z)) / d, l3 = 1.0f - l1 - l2;
                if (l1 >= -0.02f && l2 >= -0.02f && l3 >= -0.02f)
                    hits.push_back({uint32_t(z) * w + uint32_t(x), l1 * a.y + l2 * b.y + l3 * c.y});
            }
    }
    if (stopped())
        return {};
    std::sort(hits.begin(), hits.end(), [](const Floor &a, const Floor &b) { return a.cell != b.cell ? a.cell < b.cell : a.y < b.y; });
    std::vector<uint32_t> first(cells + 1u, 0u);
    std::vector<float> floors;
    floors.reserve(hits.size());
    {
        size_t i = 0;
        for (uint32_t c = 0; c < cells; ++c)
        {
            first[c] = uint32_t(floors.size());
            for (; i < hits.size() && hits[i].cell == c; ++i)
                if (floors.size() == first[c] || hits[i].y - floors.back() > kSameFloor)
                    floors.push_back(hits[i].y);
        }
        first[cells] = uint32_t(floors.size());
    }

    // walls, as wide as the player is
    std::vector<Wall> stops;
    {
        const int r = int(std::ceil(std::max(0.0f, kBody - cell / 2.0f) / cell));
        std::vector<std::pair<int, int>> disk;
        for (int p = -r; p <= r; ++p)
            for (int q = -r; q <= r; ++q)
                if (float(p * p + q * q) * cell * cell <= kBody * kBody + 1.0f)
                    disk.push_back({p, q});
        for (const Triangle &t : wallFaces)
        {
            const float low = std::min({t.p[0].y, t.p[1].y, t.p[2].y}), high = std::max({t.p[0].y, t.p[1].y, t.p[2].y});
            if (high - low < kStep * 0.6f)
                continue;
            const Point *a = &t.p[0], *b = &t.p[1];
            float longest = -1.0f;
            for (int e = 0; e < 3; ++e)
            {
                const Point &p = t.p[e], &q = t.p[(e + 1) % 3];
                const float l = (p.x - q.x) * (p.x - q.x) + (p.z - q.z) * (p.z - q.z);
                if (l > longest)
                    longest = l, a = &p, b = &q;
            }
            const int steps = int(std::sqrt(std::max(0.0f, longest)) / (cell * 0.5f)) + 1;
            int lastX = std::numeric_limits<int>::min(), lastZ = lastX;
            for (int s = 0; s <= steps; ++s)
            {
                const float k = float(s) / float(steps);
                const int x = column(a->x + (b->x - a->x) * k), z = line(a->z + (b->z - a->z) * k);
                if (x == lastX && z == lastZ)
                    continue;
                lastX = x, lastZ = z;
                for (const auto &[p, q] : disk)
                    if (x + p >= 0 && x + p < int(w) && z + q >= 0 && z + q < int(h))
                        stops.push_back({uint32_t(z + q) * w + uint32_t(x + p), low, high});
            }
        }
        std::sort(stops.begin(), stops.end(), [](const Wall &a, const Wall &b) { return a.cell < b.cell; });
    }
    if (stopped())
        return {};
    std::vector<uint32_t> firstStop(cells + 1u, 0u);
    for (const Wall &s : stops)
        ++firstStop[s.cell + 1u];
    for (size_t c = 0; c < cells; ++c)
        firstStop[c + 1u] += firstStop[c];
    std::vector<uint8_t> blocked(floors.size(), 0u), reached(floors.size(), 0u);
    std::vector<uint32_t> cellOf(floors.size());
    for (uint32_t c = 0; c < cells; ++c)
        for (uint32_t i = first[c]; i < first[c + 1u]; ++i)
        {
            cellOf[i] = c;
            for (uint32_t s = firstStop[c]; s < firstStop[c + 1u] && !blocked[i]; ++s)
                blocked[i] = stops[s].high > floors[i] + kStep && stops[s].low < floors[i] + kHead;
        }

    // what is connected with one of the points
    std::vector<uint32_t> queue;
    for (const Point &p : from)
    {
        if (!sane(p))
            continue;
        const int cx = column(p.x), cz = line(p.z);
        for (int r = 0; r < 8; ++r)
        {
            float best = 80.0f;
            uint32_t found = UINT32_MAX;
            for (int dz = -r; dz <= r; ++dz)
                for (int dx = -r; dx <= r; ++dx)
                {
                    const int x = cx + dx, z = cz + dz;
                    if (std::max(std::abs(dx), std::abs(dz)) != r || x < 0 || z < 0 || x >= int(w) || z >= int(h))
                        continue;
                    const uint32_t c = uint32_t(z) * w + uint32_t(x);
                    for (uint32_t i = first[c]; i < first[c + 1u]; ++i)
                        if (const float off = std::fabs(floors[i] - p.y); off < best && !blocked[i])
                            best = off, found = i;
                }
            if (found == UINT32_MAX)
                continue;
            if (!reached[found])
            {
                reached[found] = 1u;
                queue.push_back(found);
            }
            break;
        }
    }
    const float climb = std::max(kClimb, cell * 1.9f);
    const auto around = [&](uint32_t c, auto &&visit)
    {
        const uint32_t x = c % w, z = c / w;
        if (x > 0u) visit(c - 1u);
        if (x + 1u < w) visit(c + 1u);
        if (z > 0u) visit(c - w);
        if (z + 1u < h) visit(c + w);
    };
    for (size_t i = 0; i < queue.size(); ++i)
    {
        if ((i & 0xFFFFu) == 0u && stopped())
            return {};
        const uint32_t f = queue[i];
        around(cellOf[f], [&](uint32_t n)
        {
            for (uint32_t k = first[n]; k < first[n + 1u]; ++k)
                if (!reached[k] && !blocked[k] && std::fabs(floors[k] - floors[f]) <= climb)
                {
                    reached[k] = 1u;
                    queue.push_back(k);
                }
        });
    }
    // up to the walls again
    for (int turn = int(std::ceil(std::max(0.0f, kBody - cell / 2.0f) / cell)); turn > 0; --turn)
    {
        std::vector<uint32_t> more;
        for (const uint32_t f : queue)
            around(cellOf[f], [&](uint32_t n)
            {
                for (uint32_t k = first[n]; k < first[n + 1u]; ++k)
                    if (!reached[k] && std::fabs(floors[k] - floors[f]) < 42.0f)
                    {
                        reached[k] = 1u;
                        more.push_back(k);
                    }
            });
        queue.insert(queue.end(), more.begin(), more.end());
    }
    if (queue.empty())
        return {};

    plan.first.assign(cells + 1u, 0u);
    plan.floors.reserve(queue.size());
    uint32_t x0 = w, x1 = 0u, z0 = h, z1 = 0u;
    for (uint32_t c = 0; c < cells; ++c)
    {
        plan.first[c] = uint32_t(plan.floors.size());
        for (uint32_t i = first[c]; i < first[c + 1u]; ++i)
            if (reached[i])
                plan.floors.push_back(floors[i]);
        if (plan.floors.size() > plan.first[c])
        {
            x0 = std::min(x0, c % w), x1 = std::max(x1, c % w);
            z0 = std::min(z0, c / w), z1 = std::max(z1, c / w);
        }
    }
    plan.first[cells] = uint32_t(plan.floors.size());
    plan.reach = float(std::max(x1 - x0, z1 - z0) + 1u) * cell;
    outline(plan);
    return plan;
}

PlanPicture paintPlan(const Plan &plan, float height, float texel, float line)
{
    PlanPicture out;
    if (plan.empty() || !(texel > 0.0f))
        return out;
    constexpr float kFloor[3] = {222, 211, 170}, kHigh[3] = {238, 230, 198}, kLow[3] = {176, 160, 124}, kEdge[3] = {70, 48, 38};
    constexpr float kFull = 500.0f; // units up or down to the lightest / darkest
    texel = std::max(texel, std::max(float(plan.width), float(plan.height)) * plan.cell / 2000.0f);
    out.texel = texel;
    out.width = uint32_t(std::ceil(float(plan.width) * plan.cell / texel)) + 2u;
    out.height = uint32_t(std::ceil(float(plan.height) * plan.cell / texel)) + 2u;
    out.x0 = plan.x0 - texel;
    out.z0 = plan.z0 - texel;
    out.rgba.assign(size_t(out.width) * out.height * 4u, uint8_t(0));
    std::vector<float> shade(size_t(plan.width) * plan.height, kFar); // per cell -1 .. 1
    for (size_t c = 0; c < shade.size(); ++c)
        for (uint32_t i = plan.first[c]; i < plan.first[c + 1u]; ++i)
            if (const float off = plan.floors[i] - height; shade[c] == kFar || std::fabs(off) < std::fabs(shade[c]))
                shade[c] = off;
    for (uint32_t y = 0; y < out.height; ++y)
        for (uint32_t x = 0; x < out.width; ++x)
        {
            const float cx = (out.x0 + (float(x) + 0.5f) * texel - plan.x0) / plan.cell - 0.5f;
            const float cz = (out.z0 + (float(y) + 0.5f) * texel - plan.z0) / plan.cell - 0.5f;
            const int ix = int(std::floor(cx)), iz = int(std::floor(cz));
            const float fx = cx - float(ix), fz = cz - float(iz);
            float edge = 0.0f, tone = 0.0f, weight = 0.0f;
            for (int k = 0; k < 4; ++k)
            {
                const int gx = std::clamp(ix + (k & 1), 0, int(plan.width) - 1), gz = std::clamp(iz + (k >> 1), 0, int(plan.height) - 1);
                const size_t c = size_t(gz) * plan.width + size_t(gx);
                const float part = ((k & 1) ? fx : 1.0f - fx) * ((k >> 1) ? fz : 1.0f - fz);
                edge += plan.edge[c] * part;
                if (shade[c] != kFar)
                    tone += shade[c] * part, weight += part;
            }
            const float inside = std::clamp(0.5f - edge / texel, 0.0f, 1.0f), all = std::clamp(0.5f + (line - edge) / texel, 0.0f, 1.0f);
            if (all <= 0.0f || x == 0u || y == 0u || x + 1u == out.width || y + 1u == out.height)
                continue;
            const float t = weight > 0.0f ? std::clamp(tone / weight / kFull, -1.0f, 1.0f) : 0.0f;
            uint8_t *p = out.rgba.data() + (size_t(y) * out.width + x) * 4u;
            for (int c = 0; c < 3; ++c)
            {
                const float floor = t >= 0.0f ? kFloor[c] + (kHigh[c] - kFloor[c]) * t : kFloor[c] + (kFloor[c] - kLow[c]) * t;
                p[c] = uint8_t(std::lround(kEdge[c] + (floor - kEdge[c]) * inside));
            }
            p[3] = uint8_t(std::lround(235.0f * all));
        }
    // the colour runs on into the empty texels, so a smoothed edge does not darken
    for (size_t i = 0; i < out.rgba.size(); i += 4u)
        if (out.rgba[i + 3u] == 0u)
            for (int c = 0; c < 3; ++c)
                out.rgba[i + size_t(c)] = uint8_t(kEdge[c]);
    return out;
}
}
