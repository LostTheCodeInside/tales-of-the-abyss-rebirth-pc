// Level B debug check (default off): PS2X_LEVELB_GPU_CHECK=1 checks each level B span's CPU triangles against vs_vu1's
// strip computed on the CPU from the ring copy (in floats, floored to 1/16 pixel: the shader's X, Y, Z are the VU's own bits,
// vu1_position.hlsli, so a vertex near a grid line may be a step off here). Per
// kind: strip triangles, CPU triangles, matched (in order), CPU-only (level B would not draw them), strip-only (level B
// would draw them, the CPU program did not), their 1x areas, and attribute differences of the matched ones. Included
// inside NativeBackend (private section).
struct LbV
{
    float x, y, z, r, g, b, a, s0, t0, s1, t1, q, fog;
    bool bad; // read outside the copied VU memory
    int32_t pre[4];
    float st[4], pos[4];
};
struct LbCheck
{
    double cpuOnlyIn = 0, stripOnlyIn = 0;
    uint64_t logStrip = 0, logAttr = 0, logCpu = 0;
    uint64_t spans = 0, itop = 0, stripTris = 0, cpuTris = 0, matched = 0, unordered = 0, cpuOnly = 0, stripOnly = 0, color = 0,
             st = 0, q = 0, z = 0, fog = 0, bad = 0, notTri = 0;
    // merge items 1-3: repaired = matched triangles the in-order pairing put on another strip triangle than the first
    // one at the same positions; clipSpans = spans with CPU-only triangles; newV = CPU-only vertices at no strip vertex,
    // by where they lie: 5 px outside the scissor's top, bottom, left, right edge, or elsewhere
    uint64_t repaired = 0, clipSpans = 0, newV[5] = {};
    double stripArea = 0, cpuArea = 0, cpuOnlyArea = 0, stripOnlyArea = 0;
};
LbCheck m_lbChk[5];
std::vector<LbV> m_lbStrip;
std::vector<uint8_t> m_lbUsed;
uint32_t m_lbChkKind = 0, m_lbChkLog = 0, m_lbChkSeq = 0;
bool m_lbChkOn = false, m_lbRectSet = false;
float m_lbK[4][4] = {}; // 0x3D4 light, 0x3FB scale, 0x3FC extra, 0x3BE scroll
uint32_t m_lbTop = 0, m_lbItop = 0;
uint8_t m_lbCull = 0;
uint32_t m_lbCursor = 0, m_lbSpanCpuOnly = 0; // in-order pairing: the next strip triangle a CPU triangle may match
double m_lbOx = 0, m_lbOy = 0;
// A run cut at the camera (vs_vu1_cut): the triangles of the shader's list, from the C++ build of vu1_clip.hlsli, in the shader's bits. The CPU's must
// be the same ones in the same order.
struct LbCutTri
{
    float x[3], y[3], fog[3], q[3], s[2][3], t[2][3];
    double z[3];
    int32_t rgba[3][4];
    bool whole, out; // out: the pipeline leaves this side out
};
struct LbCutCheck
{
    uint64_t runs = 0, tris = 0, whole = 0, cpuTris = 0, matched = 0, order = 0, cpuOnly = 0, listOnly = 0, culled = 0, flat = 0, z = 0, fog = 0, q = 0, st = 0, color = 0;
    double cpuOnlyArea = 0, listOnlyIn = 0, culledIn = 0;
};
LbCutCheck m_lbCutChk[5];
std::vector<LbCutTri> m_lbCutTris;
std::vector<uint8_t> m_lbCutUsed[2];
uint32_t m_lbCutCursor[2] = {}, m_lbCutLog = 0;
bool m_lbCutOn = false;

void lbCutBegin(const toa_lbgpu::Run &r)
{
    namespace vp = toa_vuclip;
    vp::t_mem = r.mem;
    const uint32_t stride = r.kind == 1u ? 5u : 4u;
    auto f = [&](uint32_t qw, int i) { float v; std::memcpy(&v, r.mem + (qw & 0x3FFu) * 16u + i * 4, 4); return v; };
    auto pre = [&](uint32_t qw, int i) { int32_t v; std::memcpy(&v, r.mem + (qw & 0x3FFu) * 16u + i * 4, 4); return static_cast<float>(v); };
    auto light = [&](uint32_t base, int i)
    {
        if (r.kind <= 1u || r.kind == 4u)
            return std::min(pre(base + 2u, i) + (i < 3 ? f(0x3D4u, i) * f(0x3FCu, 0) : 0.0f), 255.0f) * f(0x3FBu, i);
        return i < 3 ? std::min(pre(base + 2u, i) + f(0x3FCu, i), 255.0f) * f(0x3D4u, i) * f(0x3FBu, i) : pre(base + 2u, 3) * f(0x3FBu, 3);
    };
    auto tex = [&](uint32_t base, int i) { return f(base + 1u, i) + (r.kind == 3u ? f(0x3BEu, i & 1) : 0.0f); };
    auto bits = [](float v) { return std::bit_cast<uint32_t>(v); };
    m_lbCutTris.clear();
    std::vector<uint32_t> words; // what the shader is given (lbCutList): no part the clipper leaves may be missing
    toa::render::lbCutList(r.mem, r.kind, r.top, r.itop, 0u, words);
    static uint64_t listed = 0, missing = 0, wrongWhole = 0;
    listed += words.size();
    LbCutCheck &c = m_lbCutChk[m_lbChkKind];
    ++c.runs;
    for (uint32_t t = 0; t + 2u < r.itop; ++t)
        for (uint32_t k = 0; k < toa_lbgpu::kCutVertices / 3u; ++k)
        {
            LbCutTri o{};
            bool none = false;
            for (uint32_t i = 0; i < 3u && !none; ++i)
            {
                const vp::VpCorner v = vp::vp_corner(0u, r.top, stride, r.kind == 1u, t, k * 3u + i);
                if ((none = v.none))
                    break;
                o.whole = v.whole;
                float st[4];
                const vp::VpVertex s = vp::vp_screen(0u, v.p[0], v.p[1], v.p[2]);
                if (v.whole)
                {
                    const uint32_t base = r.top + v.vertex * stride;
                    for (int a = 0; a < 4; ++a)
                        st[a] = tex(base, a), o.rgba[i][a] = static_cast<int32_t>(std::floor(light(base, a)));
                }
                else
                {
                    const uint32_t b0 = r.top + t * stride, b1 = b0 + stride, b2 = b1 + stride;
                    for (int a = 0; a < 4; ++a)
                    {
                        st[a] = std::bit_cast<float>(vp::vp_blend(v, bits(tex(b0, a)), bits(tex(b1, a)), bits(tex(b2, a))));
                        o.rgba[i][a] = static_cast<int32_t>(vp::vp_ftoi4(vp::vp_blend(v, bits(light(b0, a)), bits(light(b1, a)), bits(light(b2, a))))) >> 4;
                    }
                }
                const float q = std::bit_cast<float>(s.q);
                o.x[i] = static_cast<int32_t>(s.x) / 16.0f, o.y[i] = static_cast<int32_t>(s.y) / 16.0f;
                o.z[i] = static_cast<double>(s.z), o.fog[i] = static_cast<float>(s.fog), o.q[i] = q;
                o.s[0][i] = st[0] * q, o.t[0][i] = st[1] * q, o.s[1][i] = st[2] * q, o.t[1][i] = st[3] * q;
            }
            if (none)
                continue;
            const uint32_t word = (r.top & 0x3FFu) | t << 10 | k << 18, wholeWord = word | 1u << 21;
            const bool asWhole = std::find(words.begin(), words.end(), wholeWord) != words.end();
            wrongWhole += asWhole && !o.whole;
            missing += !asWhole && std::find(words.begin(), words.end(), word) == words.end();
            const double turn = static_cast<double>(o.x[1] - o.x[0]) * (o.y[2] - o.y[0]) - static_cast<double>(o.x[2] - o.x[0]) * (o.y[1] - o.y[0]); // y down
            o.out = m_lbCull != 0u && (turn == 0.0 || (turn > 0.0) != (m_lbCull == 1u));
            c.whole += o.whole;
            m_lbCutTris.push_back(o);
        }
    c.tris += m_lbCutTris.size();
    if (c.runs % 20000u == 0u || ((missing || wrongWhole) && c.runs % 500u == 0u))
        std::fprintf(stderr, "[lbcut] list: kind %u, %llu words so far, %llu parts missing, %llu wrongly whole\n", m_lbChkKind, static_cast<unsigned long long>(listed), static_cast<unsigned long long>(missing), static_cast<unsigned long long>(wrongWhole));
    m_lbCutUsed[0].assign(m_lbCutTris.size(), 0u);
    m_lbCutUsed[1].assign(m_lbCutTris.size(), 0u);
    m_lbCutCursor[0] = m_lbCutCursor[1] = 0u;
}

void lbCutTri(const GSPrimitiveBatch &b, uint32_t pass)
{
    LbCutCheck &c = m_lbCutChk[m_lbChkKind];
    const GSVertex *g = b.vertices.data();
    ++c.cpuTris;
    const uint32_t n = static_cast<uint32_t>(m_lbCutTris.size());
    int at = -1, turn[3] = {0, 1, 2};
    // exact: q and S, T as well (a strip may hold two triangles at the same place)
    auto same = [&](uint32_t j, bool exact)
    {
        static constexpr int kTurns[6][3] = {{0, 1, 2}, {0, 2, 1}, {1, 2, 0}, {2, 1, 0}, {2, 0, 1}, {1, 0, 2}};
        const LbCutTri &o = m_lbCutTris[j];
        double best = -1.0; // corners at one place: the order whose q and S, T are nearest
        for (const auto &p : kTurns)
            if (g[0].x == o.x[p[0]] && g[0].y == o.y[p[0]] && g[1].x == o.x[p[1]] && g[1].y == o.y[p[1]] && g[2].x == o.x[p[2]] && g[2].y == o.y[p[2]])
            {
                double off = 0.0;
                for (int i = 0; i < 3; ++i)
                    off += std::fabs(static_cast<double>(g[i].q) - o.q[p[i]]) + std::fabs(static_cast<double>(g[i].s) - o.s[pass][p[i]]) + std::fabs(static_cast<double>(g[i].t) - o.t[pass][p[i]]);
                if (best < 0.0 || off < best)
                    best = off, std::copy(p, p + 3, turn);
            }
        return best >= 0.0 && (!exact || best < 1e-8);
    };
    for (const bool exact : {true, false})
    {
        for (uint32_t j = m_lbCutCursor[pass]; j < n && at < 0; ++j)
            if (!m_lbCutUsed[pass][j] && same(j, exact))
                at = static_cast<int>(j), m_lbCutCursor[pass] = j + 1u;
        for (uint32_t j = 0; j < n && at < 0; ++j)
            if (!m_lbCutUsed[pass][j] && same(j, exact))
                at = static_cast<int>(j), ++c.order;
    }
    if (at < 0)
    {
        const double area = lbArea(g[0].x, g[0].y, g[1].x, g[1].y, g[2].x, g[2].y);
        ++c.cpuOnly;
        c.cpuOnlyArea += area;
        if (m_lbCutLog < 60u)
            ++m_lbCutLog, std::fprintf(stderr, "[lbcut] cpu-only f%llu seq %u kind %u pass %u after %u of %u: (%.4f,%.4f) (%.4f,%.4f) (%.4f,%.4f) area %.2f\n",
                                       static_cast<unsigned long long>(m_fields), m_lbChkSeq, m_lbChkKind, pass, m_lbCutCursor[pass], n, g[0].x, g[0].y, g[1].x, g[1].y, g[2].x,
                                       g[2].y, area);
        return;
    }
    ++c.matched;
    m_lbCutUsed[pass][at] = 1u;
    const LbCutTri &o = m_lbCutTris[at];
    if (o.out)
    {
        const double area = lbArea(o.x[0], o.y[0], o.x[1], o.y[1], o.x[2], o.y[2]);
        c.flat += area == 0.0, c.culled += area > 0.0, c.culledIn += area > 0.0 ? lbClipArea(o.x, o.y) : 0.0;
        if (area > 0.0 && m_lbCutLog < 60u)
            ++m_lbCutLog, std::fprintf(stderr, "[lbcut] side f%llu seq %u kind %u pass %u tri %d%s: (%.4f,%.4f) (%.4f,%.4f) (%.4f,%.4f) area %.3f\n", static_cast<unsigned long long>(m_fields),
                                       m_lbChkSeq, m_lbChkKind, pass, at, o.whole ? " whole" : "", o.x[0], o.y[0], o.x[1], o.y[1], o.x[2], o.y[2], area);
    }
    bool z = false, fog = false, q = false, st = false, color = false;
    for (int i = 0; i < 3; ++i)
    {
        const int k = turn[i];
        z |= static_cast<double>(g[i].z) != o.z[k];
        fog |= static_cast<float>(g[i].fog) != o.fog[k];
        q |= g[i].q != o.q[k];
        auto off = [](float a, float e) { return std::fabs(a - e) > 2e-6f * std::max(1e-3f, std::fabs(e)); };
        st |= off(g[i].s, o.s[pass][k]) || off(g[i].t, o.t[pass][k]);
        const int32_t rgba[4] = {g[i].r, g[i].g, g[i].b, g[i].a};
        for (int a = 0; a < 4; ++a)
            color |= rgba[a] != std::min(o.rgba[k][a], 255);
        if ((z || fog || q || st || color) && m_lbCutLog < 60u)
            ++m_lbCutLog, std::fprintf(stderr, "[lbcut] differs f%llu seq %u kind %u pass %u tri %d%s: cpu z %.0f fog %u q %.9g st %.9g %.9g rgba %u %u %u %u | list z %.0f fog %.0f q %.9g st %.9g %.9g rgba %d %d %d %d\n",
                                       static_cast<unsigned long long>(m_fields), m_lbChkSeq, m_lbChkKind, pass, at, o.whole ? " whole" : "", static_cast<double>(g[i].z), g[i].fog, g[i].q,
                                       g[i].s, g[i].t, g[i].r, g[i].g, g[i].b, g[i].a, o.z[k], o.fog[k], o.q[k], o.s[pass][k], o.t[pass][k], o.rgba[k][0], o.rgba[k][1], o.rgba[k][2], o.rgba[k][3]);
    }
    c.z += z, c.fog += fog, c.q += q, c.st += st, c.color += color;
}

void lbCutEnd()
{
    LbCutCheck &c = m_lbCutChk[m_lbChkKind];
    for (uint32_t pass = 0; pass < (toa_lbgpu::twoPass(m_lbChkKind) ? 2u : 1u); ++pass)
        for (size_t j = 0; j < m_lbCutTris.size(); ++j)
        {
            const LbCutTri &o = m_lbCutTris[j];
            if (m_lbCutUsed[pass][j] || o.out || lbArea(o.x[0], o.y[0], o.x[1], o.y[1], o.x[2], o.y[2]) <= 0.0)
                continue;
            const double in = m_lbRectSet ? lbClipArea(o.x, o.y) : 1.0;
            ++c.listOnly;
            c.listOnlyIn += in;
            if (in > 0.0 && m_lbCutLog < 60u)
                ++m_lbCutLog, std::fprintf(stderr, "[lbcut] list-only f%llu seq %u kind %u pass %u tri %zu%s: (%.4f,%.4f) (%.4f,%.4f) (%.4f,%.4f) in scissor %.2f\n",
                                           static_cast<unsigned long long>(m_fields), m_lbChkSeq, m_lbChkKind, pass, j, o.whole ? " whole" : "", o.x[0], o.y[0], o.x[1], o.y[1], o.x[2],
                                           o.y[2], in);
        }
}

void lbCutReport(double fields)
{
    for (uint32_t k = 0; k < 5u; ++k)
    {
        const LbCutCheck &c = m_lbCutChk[k];
        if (c.runs)
            std::fprintf(stderr,
                         "[lbcut] kind %u per field: %.1f runs, list %.1f triangles (%.1f not cut), cpu %.1f, matched %.1f; all: %llu matched, %llu out of order, %llu cpu-only (%.1f px), "
                         "%llu list-only (%.1f px in scissor), %llu flat, %llu on the side left out (%.1f px in scissor); differ: z %llu fog %llu q %llu st %llu colour %llu\n",
                         k, c.runs / fields, c.tris / fields, c.whole / fields, c.cpuTris / fields, c.matched / fields, static_cast<unsigned long long>(c.matched),
                         static_cast<unsigned long long>(c.order), static_cast<unsigned long long>(c.cpuOnly), c.cpuOnlyArea, static_cast<unsigned long long>(c.listOnly), c.listOnlyIn,
                         static_cast<unsigned long long>(c.flat), static_cast<unsigned long long>(c.culled), c.culledIn, static_cast<unsigned long long>(c.z), static_cast<unsigned long long>(c.fog), static_cast<unsigned long long>(c.q),
                         static_cast<unsigned long long>(c.st), static_cast<unsigned long long>(c.color));
        m_lbCutChk[k] = LbCutCheck{};
    }
}
std::string m_lbDump; // PS2X_LEVELB_CHECK_TRIS=<prefix>: this field's CPU-only / strip-only / attr-diff triangles
uint64_t m_lbDumpField = ~0ull;

static const char *lbTrisPrefix()
{
    static const char *p = []
    {
        const char *v = std::getenv("PS2X_LEVELB_CHECK_TRIS");
        return v && *v ? v : nullptr;
    }();
    return p;
}

// The triangle lines of the last field go to <prefix>.<field % 4> (temp file + rename), so the field that
// PS2X_NATIVE_DUMP wrote at exit is one of the four.
void lbDumpFlush()
{
    const char *pre = lbTrisPrefix();
    if (!pre || m_lbDumpField == ~0ull)
        return;
    const std::string path = std::string(pre) + "." + std::to_string(m_lbDumpField % 4u), tmp = path + ".tmp";
    if (FILE *f = std::fopen(tmp.c_str(), "wb"))
    {
        std::fprintf(f, "field %llu\n", static_cast<unsigned long long>(m_lbDumpField));
        std::fwrite(m_lbDump.data(), 1, m_lbDump.size(), f);
        if (std::fclose(f) == 0)
            std::rename(tmp.c_str(), path.c_str());
    }
    m_lbDump.clear();
}

void lbDumpTri(char type, const float *xs, const float *ys)
{
    if (!lbTrisPrefix())
        return;
    char line[200];
    const int n = std::snprintf(line, sizeof line, "%u %u %c %.4f %.4f %.4f %.4f %.4f %.4f\n", m_lbChkKind, m_lbChkSeq, type,
                                xs[0] - m_lbOx, ys[0] - m_lbOy, xs[1] - m_lbOx, ys[1] - m_lbOy, xs[2] - m_lbOx, ys[2] - m_lbOy);
    if (n > 0 && m_lbDump.size() < (8u << 20))
        m_lbDump.append(line, static_cast<size_t>(std::min(n, static_cast<int>(sizeof line) - 1)));
}

static bool lbCheckKnob()
{
    static const bool on = []
    {
        const char *v = std::getenv("PS2X_LEVELB_GPU_CHECK");
        return v && *v && *v != '0';
    }();
    return on;
}

static double lbArea(float ax, float ay, float bx, float by, float cx, float cy)
{
    return 0.5 * std::fabs(static_cast<double>(bx - ax) * (cy - ay) - static_cast<double>(cx - ax) * (by - ay));
}

double m_lbRect[4] = {0, 0, 0, 0};
double m_lbRectY0 = 0; // the scissor's y0 (window rows) // the span's first batch's scissor in primitive coordinates (x0, y0, x1, y1)
double m_lbRowArea[5][64] = {};     // strip-only area inside the scissor per 8 window rows (kind)

// The triangle's area inside m_lbRect (Sutherland-Hodgman); minY: the clipped polygon's lowest y.
double lbClipArea(const float *xs, const float *ys, double *minY = nullptr) const
{
    double px[12], py[12], qx[12], qy[12];
    int n = 3;
    for (int i = 0; i < 3; ++i)
        px[i] = xs[i], py[i] = ys[i];
    for (int e = 0; e < 4 && n; ++e)
    {
        int m = 0;
        for (int i = 0; i < n; ++i)
        {
            const int j = (i + 1) % n;
            auto val = [&](double x, double y) { return e == 0 ? x - m_lbRect[0] : e == 1 ? y - m_lbRect[1] : e == 2 ? m_lbRect[2] - x : m_lbRect[3] - y; };
            const double a = val(px[i], py[i]), b = val(px[j], py[j]);
            if (a >= 0)
                qx[m] = px[i], qy[m] = py[i], ++m;
            if ((a >= 0) != (b >= 0))
            {
                const double t = a / (a - b);
                qx[m] = px[i] + t * (px[j] - px[i]), qy[m] = py[i] + t * (py[j] - py[i]), ++m;
            }
        }
        n = m;
        for (int i = 0; i < n; ++i)
            px[i] = qx[i], py[i] = qy[i];
    }
    double area = 0, lo = 1e30;
    for (int i = 0; i < n; ++i)
    {
        const int j = (i + 1) % n;
        area += px[i] * py[j] - px[j] * py[i];
        lo = std::min(lo, py[i]);
    }
    if (minY)
        *minY = lo;
    return 0.5 * std::fabs(area);
}

void lbCheckBegin(const toa_lbgpu::Run &r, uint32_t seq)
{
    if (lbTrisPrefix() && m_fields != m_lbDumpField)
    {
        lbDumpFlush();
        m_lbDumpField = m_fields;
    }
    m_lbChkOn = true;
    m_lbRectSet = false;
    m_lbCursor = 0, m_lbSpanCpuOnly = 0;
    m_lbChkSeq = seq;
    m_lbChkKind = std::min<uint32_t>(r.kind, 4u);
    if ((m_lbCutOn = r.cut))
    {
        m_lbCull = toa_lbgpu::cullOf(r.kind, r.mem);
        lbCutBegin(r);
        return;
    }
    LbCheck &c = m_lbChk[m_lbChkKind];
    ++c.spans;
    c.itop += r.itop;
    const uint32_t stride = r.kind == 1u ? 5u : 4u;
    auto inRange = [&](uint32_t qw)
    {
        for (uint32_t k = 0; k < r.ranges && k < toa_lbgpu::kMaxRanges; ++k)
            if (qw >= r.lo[k] && qw < r.hi[k])
                return true;
        return false;
    };
    bool bad = false;
    auto f4 = [&](uint32_t qw)
    {
        if (qw >= 0x400u || !inRange(qw))
            bad = true;
        std::array<float, 4> v{};
        std::memcpy(v.data(), r.mem + (qw & 0x3FFu) * 16u, 16);
        return v;
    };
    auto i4 = [&](uint32_t qw)
    {
        if (qw >= 0x400u || !inRange(qw))
            bad = true;
        std::array<int32_t, 4> v{};
        std::memcpy(v.data(), r.mem + (qw & 0x3FFu) * 16u, 16);
        return v;
    };
    const auto c0 = f4(0x3F0), c1 = f4(0x3F1), c2 = f4(0x3F2), c3 = f4(0x3F3);
    const auto k6 = f4(0x3F6), k7 = f4(0x3F7), k8 = f4(0x3F8), k9 = f4(0x3F9);
    const auto light = f4(0x3D4), scale = f4(0x3FB), extra = f4(0x3FC);
    const auto scroll = r.kind == 3u ? f4(0x3BE) : std::array<float, 4>{};
    for (int i = 0; i < 4; ++i)
        m_lbK[0][i] = light[i], m_lbK[1][i] = scale[i], m_lbK[2][i] = extra[i], m_lbK[3][i] = scroll[i];
    m_lbTop = r.top, m_lbItop = r.itop;
    m_lbCull = toa_lbgpu::cullOf(r.kind, r.mem);
    m_lbStrip.assign(r.itop, LbV{});
    for (uint32_t vid = 0; vid < r.itop; ++vid)
    {
        bad = false;
        const uint32_t base = r.top + vid * stride;
        auto pp = f4(base);
        float px = pp[0], py = pp[1], pz = pp[2];
        if (r.kind == 1u)
        {
            const auto w = f4(base + 4u);
            const auto bone = i4(base + 4u);
            float sx = 0, sy = 0, sz = 0;
            for (int j = 0; j < 4; ++j)
            {
                if (bone[j] == 0)
                    continue;
                const uint32_t m = 0x2B8u + (static_cast<uint32_t>(bone[j]) & 0xFFu);
                const auto m0 = f4(m), m1 = f4(m + 1u), m2 = f4(m + 2u), m3 = f4(m + 3u);
                sx += w[j] * (m0[0] * px + m1[0] * py + m2[0] * pz + m3[0]);
                sy += w[j] * (m0[1] * px + m1[1] * py + m2[1] * pz + m3[1]);
                sz += w[j] * (m0[2] * px + m1[2] * py + m2[2] * pz + m3[2]);
            }
            px = sx, py = sy, pz = sz;
        }
        const float x = px * c0[0] + py * c1[0] + pz * c2[0] + c3[0];
        const float y = px * c0[1] + py * c1[1] + pz * c2[1] + c3[1];
        const float w = px * c0[3] + py * c1[3] + pz * c2[3] + c3[3];
        const float q = 1.0f / w;
        LbV &v = m_lbStrip[vid];
        v.x = std::floor((k7[0] * (x - w * 0.5f) * q + k9[0]) * 16.0f) / 16.0f;
        v.y = std::floor((k7[1] * (y - w * 0.5f) * q + k9[1]) * 16.0f) / 16.0f;
        v.z = std::floor(k7[2] * q + k8[2]);
        v.fog = std::floor(std::clamp(k6[2] * (w - k6[3]), 0.0f, 255.0f));
        v.q = q;
        const auto st = f4(base + 1u);
        v.s0 = (st[0] + scroll[0]) * q, v.t0 = (st[1] + scroll[1]) * q;
        v.s1 = (st[2] + scroll[0]) * q, v.t1 = (st[3] + scroll[1]) * q;
        const auto pre = i4(base + 2u);
        for (int i = 0; i < 4; ++i)
            m_lbStrip[vid].pre[i] = pre[i], m_lbStrip[vid].st[i] = st[i], m_lbStrip[vid].pos[i] = pp[i];
        if (r.kind <= 1u || r.kind == 4u)
        {
            // vs_vu1's ambient-only light list of the field / skinned programs
            v.r = std::floor(std::min(static_cast<float>(pre[0]) + light[0] * extra[0], 255.0f) * scale[0]);
            v.g = std::floor(std::min(static_cast<float>(pre[1]) + light[1] * extra[0], 255.0f) * scale[1]);
            v.b = std::floor(std::min(static_cast<float>(pre[2]) + light[2] * extra[0], 255.0f) * scale[2]);
            v.a = std::floor(std::min(static_cast<float>(pre[3]), 255.0f) * scale[3]);
        }
        else
        {
            v.r = std::floor(std::min(static_cast<float>(pre[0]) + extra[0], 255.0f) * light[0] * scale[0]);
            v.g = std::floor(std::min(static_cast<float>(pre[1]) + extra[1], 255.0f) * light[1] * scale[1]);
            v.b = std::floor(std::min(static_cast<float>(pre[2]) + extra[2], 255.0f) * light[2] * scale[2]);
            v.a = std::floor(static_cast<float>(pre[3]) * scale[3]);
        }
        v.bad = bad;
        c.bad += bad;
    }
    m_lbUsed.assign(r.itop, 0u);
}

static bool lbNear(const GSVertex &g, const LbV &v)
{
    return std::fabs(g.x - v.x) <= 0.07f && std::fabs(g.y - v.y) <= 0.07f;
}

void lbCheckTri(const GSPrimitiveBatch &b, bool secondPass)
{
    if (!m_lbChkOn)
        return;
    LbCheck &c = m_lbChk[m_lbChkKind];
    if (b.vertexCount != 3u || b.state.prim.type < GS_PRIM_TRIANGLE || b.state.prim.type > GS_PRIM_TRIFAN)
    {
        ++c.notTri;
        return;
    }
    if (!m_lbRectSet)
    {
        m_lbRectSet = true;
        const GSContext &x = b.state.context;
        const double ox = x.xyoffset.ofx / 16.0, oy = x.xyoffset.ofy / 16.0;
        m_lbRect[0] = x.scissor.x0 + ox, m_lbRect[1] = x.scissor.y0 + oy, m_lbRect[2] = x.scissor.x1 + 1.0 + ox, m_lbRect[3] = x.scissor.y1 + 1.0 + oy;
        m_lbRectY0 = x.scissor.y0;
        m_lbOx = ox, m_lbOy = oy;
    }
    if (m_lbCutOn)
        return lbCutTri(b, secondPass ? 1u : 0u);
    ++c.cpuTris;
    const GSVertex *g = b.vertices.data();
    const double area = lbArea(g[0].x, g[0].y, g[1].x, g[1].y, g[2].x, g[2].y);
    c.cpuArea += area;
    const uint32_t n = static_cast<uint32_t>(m_lbStrip.size());
    int at = -1, first = -1;
    bool ordered = false;
    auto same = [&](uint32_t j) { return lbNear(g[0], m_lbStrip[j]) && lbNear(g[1], m_lbStrip[j + 1u]) && lbNear(g[2], m_lbStrip[j + 2u]); };
    for (uint32_t j = 0; j + 2u < n && first < 0; ++j)
        if (same(j))
            first = static_cast<int>(j);
    // in-order pairing: the CPU program kicks its triangles in the strip's order, so the first strip
    // triangle at or after the last match, not yet used; the first one anywhere only when there is none
    for (uint32_t j = m_lbCursor; j + 2u < n && at < 0; ++j)
        if (!m_lbUsed[j] && same(j))
            at = static_cast<int>(j), ordered = true;
    if (at < 0 && first >= 0)
        at = first, ordered = true;
    if (ordered)
    {
        c.repaired += at != first;
        m_lbCursor = static_cast<uint32_t>(at) + 1u;
    }
    for (uint32_t j = 0; j + 2u < n && at < 0; ++j)
    {
        const LbV *s = &m_lbStrip[j];
        int hit = 0;
        for (int a = 0; a < 3; ++a)
            for (int k = 0; k < 3; ++k)
                if (lbNear(g[a], s[k]))
                {
                    ++hit;
                    break;
                }
        if (hit == 3)
            at = static_cast<int>(j);
    }
    if (at < 0)
    {
        ++c.cpuOnly;
        ++m_lbSpanCpuOnly;
        c.cpuOnlyArea += area;
        {
            const float xs[3] = {g[0].x, g[1].x, g[2].x}, ys[3] = {g[0].y, g[1].y, g[2].y};
            c.cpuOnlyIn += lbClipArea(xs, ys);
            lbDumpTri('c', xs, ys);
        }
        for (int a = 0; a < 3; ++a)
        {
            bool old = false;
            for (uint32_t j = 0; j < n && !old; ++j)
                old = lbNear(g[a], m_lbStrip[j]);
            if (old)
                continue;
            auto on = [](double v, double e) { return std::fabs(v - e) < 0.07; };
            const int edge = on(g[a].y, m_lbRect[1] - 5.0) ? 0 : on(g[a].y, m_lbRect[3] + 5.0) ? 1 : on(g[a].x, m_lbRect[0] - 5.0) ? 2
                             : on(g[a].x, m_lbRect[2] + 5.0) ? 3 : 4;
            ++c.newV[edge];
        }
        if (area > 0.0 && m_lbChkLog < 400u && c.logCpu < 12u)
        {
            ++m_lbChkLog, ++c.logCpu;
            int best = -1;
            float bd = 1e30f;
            for (uint32_t j = 0; j < n; ++j)
            {
                const float d = std::fabs(g[0].x - m_lbStrip[j].x) + std::fabs(g[0].y - m_lbStrip[j].y);
                if (d < bd)
                    bd = d, best = static_cast<int>(j);
            }
            std::fprintf(stderr, "[lbcheck] cpu-only f%llu seq %u kind %u itop %u: (%.4f,%.4f) (%.4f,%.4f) (%.4f,%.4f) area %.1f; nearest strip v%d (%.4f,%.4f)%s prim %d\n",
                         static_cast<unsigned long long>(m_fields), m_lbChkSeq, m_lbChkKind, n, g[0].x, g[0].y, g[1].x, g[1].y, g[2].x, g[2].y,
                         area, best, best >= 0 ? m_lbStrip[best].x : 0.f, best >= 0 ? m_lbStrip[best].y : 0.f,
                         best >= 0 && m_lbStrip[best].bad ? " (bad read)" : "", static_cast<int>(b.state.prim.type));
        }
        return;
    }
    ++c.matched;
    c.unordered += !ordered;
    m_lbUsed[at] = 1u;
    bool anyDiff = false;
    for (int a = 0; a < 3; ++a)
    {
        const LbV *v = ordered ? &m_lbStrip[at + a] : nullptr;
        for (int k = 0; k < 3 && !v; ++k)
            if (lbNear(g[a], m_lbStrip[at + k]))
                v = &m_lbStrip[at + k];
        if (!v)
            continue;
        auto cl = [](float x) { return std::min(x, 255.0f); };
        const bool col = std::fabs(g[a].r - cl(v->r)) >= 1.0f || std::fabs(g[a].g - cl(v->g)) >= 1.0f || std::fabs(g[a].b - cl(v->b)) >= 1.0f ||
                         std::fabs(g[a].a - cl(v->a)) >= 1.0f;
        const float s = secondPass ? v->s1 : v->s0, t = secondPass ? v->t1 : v->t0;
        const bool stBad = std::fabs(g[a].s - s) > 1e-3f * std::max(1.0f, std::fabs(s)) || std::fabs(g[a].t - t) > 1e-3f * std::max(1.0f, std::fabs(t));
        const bool qBad = std::fabs(g[a].q - v->q) > 1e-4f * std::max(1e-6f, std::fabs(v->q));
        const bool zBad = std::fabs(g[a].z - v->z) > 1.5;
        const bool fogBad = std::fabs(g[a].fog - v->fog) >= 1.0f;
        c.color += col, c.st += stBad, c.q += qBad, c.z += zBad, c.fog += fogBad;
        anyDiff |= col || stBad || qBad || zBad || fogBad;
        if ((col || stBad || zBad || fogBad) && m_lbChkLog < 400u && c.logAttr < 12u)
        {
            ++m_lbChkLog, ++c.logAttr;
            std::fprintf(stderr, "[lbcheck] attr f%llu seq %u kind %u v%d: cpu rgba %u %u %u %u st %.5f %.5f q %.6g z %.0f fog %u | strip rgba %.0f %.0f %.0f %.0f st %.5f %.5f q %.6g z %.0f fog %.0f\n",
                         static_cast<unsigned long long>(m_fields), m_lbChkSeq, m_lbChkKind, static_cast<int>(v - m_lbStrip.data()), g[a].r, g[a].g, g[a].b,
                         g[a].a, g[a].s, g[a].t, g[a].q, g[a].z, g[a].fog, v->r, v->g, v->b, v->a, s, t, v->q, v->z, v->fog);
            std::fprintf(stderr, "[lbcheck]   raw top %u itop %u: pre %d %d %d %d (%08x %08x %08x %08x) st %g %g %g %g pos %g %g %g %g | light %g %g %g %g scale %g %g %g %g extra %g %g %g %g\n",
                         m_lbTop, m_lbItop, v->pre[0], v->pre[1], v->pre[2], v->pre[3], v->pre[0], v->pre[1], v->pre[2], v->pre[3], v->st[0], v->st[1], v->st[2], v->st[3],
                         v->pos[0], v->pos[1], v->pos[2], v->pos[3], m_lbK[0][0], m_lbK[0][1], m_lbK[0][2], m_lbK[0][3], m_lbK[1][0], m_lbK[1][1], m_lbK[1][2],
                         m_lbK[1][3], m_lbK[2][0], m_lbK[2][1], m_lbK[2][2], m_lbK[2][3]);
        }
    }
    if (anyDiff)
    {
        const float xs[3] = {g[0].x, g[1].x, g[2].x}, ys[3] = {g[0].y, g[1].y, g[2].y};
        lbDumpTri('a', xs, ys);
    }
}

void lbCheckEnd()
{
    if (!m_lbChkOn)
        return;
    m_lbChkOn = false;
    if (m_lbCutOn)
        return lbCutEnd();
    LbCheck &c = m_lbChk[m_lbChkKind];
    c.clipSpans += m_lbSpanCpuOnly > 0u;
    const uint32_t n = static_cast<uint32_t>(m_lbStrip.size());
    for (uint32_t j = 0; j + 2u < n; ++j)
    {
        const LbV *s = &m_lbStrip[j];
        const double area = lbArea(s[0].x, s[0].y, s[1].x, s[1].y, s[2].x, s[2].y);
        if (area <= 0.0)
            continue;
        const bool clockwise = ((s[1].x - s[0].x) * (s[2].y - s[0].y) - (s[2].x - s[0].x) * (s[1].y - s[0].y) > 0.0f) == ((j & 1u) == 0u); // y down
        if (m_lbCull != 0u && !m_lbUsed[j] && clockwise != (m_lbCull == 1u))
            continue; // the pipeline leaves this side out, as the program does
        ++c.stripTris;
        c.stripArea += area;
        if (!m_lbUsed[j])
        {
            ++c.stripOnly;
            c.stripOnlyArea += area;
            const float xs[3] = {s[0].x, s[1].x, s[2].x}, ys[3] = {s[0].y, s[1].y, s[2].y};
            double lo = 0;
            const double in = lbClipArea(xs, ys, &lo);
            c.stripOnlyIn += in;
            if (in > 0.0)
            {
                lbDumpTri('s', xs, ys);
                const int row = static_cast<int>((lo - (m_lbRect[1] - m_lbRectY0)) / 8.0);
                m_lbRowArea[m_lbChkKind][std::clamp(row, 0, 63)] += in;
            }
            if (in > 0.5 && m_lbChkLog < 400u && c.logStrip < 12u)
            {
                ++m_lbChkLog, ++c.logStrip;
                std::fprintf(stderr, "[lbcheck] strip-only f%llu seq %u kind %u v%u: (%.4f,%.4f) (%.4f,%.4f) (%.4f,%.4f) area %.1f, in scissor %.1f; scissor y %.1f-%.1f x %.1f-%.1f\n",
                             static_cast<unsigned long long>(m_fields), m_lbChkSeq, m_lbChkKind, j, s[0].x, s[0].y, s[1].x, s[1].y, s[2].x, s[2].y, area, in,
                             m_lbRect[1], m_lbRect[3], m_lbRect[0], m_lbRect[2]);
            }
        }
    }
}

void lbCheckReport(double fields)
{
    lbCutReport(fields);
    for (uint32_t k = 0; k < 5u; ++k)
    {
        LbCheck &c = m_lbChk[k];
        if (!c.spans)
            continue;
        std::fprintf(stderr,
                     "[lbcheck] kind %u per field: %.1f spans, itop %.1f, strip tris %.1f (area %.0f px), cpu tris %.1f (area %.0f px, %.2f not "
                     "triangles), matched %.1f (%.2f unordered), cpu-only %.2f (area %.0f px, %.0f in scissor), strip-only %.2f (area %.0f px, %.0f in scissor), attr diff "
                     "verts: colour %.2f st %.2f q %.2f z %.2f fog %.2f, bad reads %.2f\n",
                     k, c.spans / fields, c.itop / fields, c.stripTris / fields, c.stripArea / fields, c.cpuTris / fields, c.cpuArea / fields,
                     c.notTri / fields, c.matched / fields, c.unordered / fields, c.cpuOnly / fields, c.cpuOnlyArea / fields, c.cpuOnlyIn / fields,
                     c.stripOnly / fields, c.stripOnlyArea / fields, c.stripOnlyIn / fields, c.color / fields, c.st / fields, c.q / fields, c.z / fields, c.fog / fields, c.bad / fields);
        std::string rows = "[lbcheck] kind " + std::to_string(k) + " strip-only in-scissor area per field by 8 window rows (row:px):";
        for (int r = 0; r < 64; ++r)
            if (m_lbRowArea[k][r] / fields >= 1.0)
                rows += " " + std::to_string(r * 8) + ":" + std::to_string(static_cast<int>(m_lbRowArea[k][r] / fields));
        std::fprintf(stderr, "%s\n", rows.c_str());
        std::fprintf(stderr, "[lbcheck] kind %u per field: %.2f spans with CPU-only triangles (clipped), %.2f matched triangles re-paired in order; "
                             "CPU-only new vertices: top-5 %.2f, bottom+5 %.2f, left-5 %.2f, right+5 %.2f, elsewhere %.2f\n",
                     k, c.clipSpans / fields, c.repaired / fields, c.newV[0] / fields, c.newV[1] / fields, c.newV[2] / fields, c.newV[3] / fields,
                     c.newV[4] / fields);
        for (double &a : m_lbRowArea[k])
            a = 0;
        const uint64_t ls = c.logStrip, la = c.logAttr, lc = c.logCpu;
        c = LbCheck{};
        c.logStrip = ls, c.logAttr = la, c.logCpu = lc;
    }
}
