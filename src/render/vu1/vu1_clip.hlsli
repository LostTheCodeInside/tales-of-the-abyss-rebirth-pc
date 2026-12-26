// The programs' own clipper for a triangle strip (field program 0x1520, its copies in the skinned and the twice drawn programs), bit for bit
// like vu1_position.hlsli and with the same two builds: a batch with a vertex behind the camera (gs_draw.hlsl's vs_vu1_cut, and the C++ check).
// The GPU's clipper cannot stand in for it: the programs divide, fog and round each new vertex themselves, and the neighbours they
// draw on the CPU have those very vertices.
//
// A triangle none of whose vertices is outside the guard box (CLIP) goes out as it is. Another one is cut at the near plane first when a vertex is behind
// it, then at the planes a vertex is outside of: far, -y, +y, -x, +x. The polygon goes out as a strip that takes its corners from both ends in turn
// (first, last, second, last but one ...). At most 9 corners, so 7 triangles.
#ifndef VU1_CLIP_HLSLI
#define VU1_CLIP_HLSLI

#include "vu1_position.hlsli"

#define VP_CUT_VERTICES 21u // for one triangle of the strip, as a triangle list

// vp_vertex() in two halves, for a program whose fog is not in Q (vp_fogQ: never one that cuts). Not shared with it: the uncut runs' shader stays as it is.
// x and y scaled to the screen, and w: what the programs divide.
struct VpClip
{
    uint p[3];
};

// The vertex at qword base of a batch in the VU memory window that starts at qword win, through the set-up's camera rows. Skinned (7c83
// and its kin): the four matrix rows are blended by the weights first (a weight's low byte names its bone's rows), then the position
// goes through them.
VU1_FN VpClip vp_clipSpace(uint win, uint base, bool skinned)
{
    const uint4 model = VP_LOAD(base);
    uint p[3];
    p[0] = model[0];
    p[1] = model[1];
    p[2] = model[2];
    uint c;
    if (skinned)
    {
        const uint4 weights = VP_LOAD(base + 4u);
        uint rows[12];
        for (c = 0u; c < 12u; ++c)
            rows[c] = 0u;
        for (uint j = 0u; j < 4u; ++j)
        {
            if (weights[j] == 0u)
                continue;
            const uint bone = win + 0x2B8u + (weights[j] & 0xFFu);
            for (uint r = 0u; r < 4u; ++r)
            {
                const uint4 row = VP_LOAD(bone + r);
                for (c = 0u; c < 3u; ++c)
                    rows[r * 3u + c] = vp_madd(rows[r * 3u + c], row[c], weights[j]);
            }
        }
        for (c = 0u; c < 3u; ++c)
            p[c] = vp_dot(rows[c], rows[3u + c], rows[6u + c], rows[9u + c], model[0], model[1], model[2]);
    }
    const uint4 scale = VP_LOAD(win + 0x3F7u);
    // The set-up's camera rows applied to the position: x and y scaled to the screen, and w.
    VpClip clip;
    clip.p[0] = clip.p[1] = clip.p[2] = 0u;
    for (uint i = 0u; i < 4u; ++i)
    {
        const uint4 row = VP_LOAD(win + (i == 0u ? 0x3F3u : 0x3EFu + i)); // the translation first, as the programs do
        const uint of = i == 0u ? 0x3F800000u : p[i - 1u];
        for (c = 0u; c < 3u; ++c)
        {
            const uint k = c < 2u ? vp_row(row[c], row[3], scale[c]) : row[3];
            clip.p[c] = vp_madd(clip.p[c], k, of);
        }
    }
    return clip;
}

// The divided vertex: x, y, w as vp_clipSpace() gives them.
VU1_FN VpVertex vp_screen(uint win, uint x, uint y, uint w)
{
    const uint4 fogK = VP_LOAD(win + 0x3F6u), scale = VP_LOAD(win + 0x3F7u), shift = VP_LOAD(win + 0x3F8u), centre = VP_LOAD(win + 0x3F9u);
    VpVertex o;
    o.q = vp_div(0x3F800000u, w);
    o.x = vp_ftoi4(vp_madd(vp_add(shift[0], centre[0]), x, o.q));
    o.y = vp_ftoi4(vp_madd(vp_add(shift[1], centre[1]), y, o.q));
    o.z = vp_ftoi4(vp_madd(shift[2], scale[2], o.q)) >> 4;
    // clamp(w * k.z - k.w * k.z, 0, 255), truncated
    const uint fog = vp_add(vp_mul(fogK[3], fogK[2]) ^ 0x80000000u, vp_mul(w, fogK[2]));
    const int level = vp_ftoi4(fog) >> 4;
    o.fog = level < 0 ? 0 : level > 255 ? 255 : level;
    return o;
}

struct VpPoly
{
    uint n;
    uint p[9][3]; // x, y, w
    uint b[9][3]; // what each of the triangle's vertices adds (sum 1)
};

struct VpCorner
{
    bool none;  // nothing here: a triangle without area
    bool whole; // vertex `vertex` of the batch as it is; else a new corner, b of the triangle's three
    uint vertex;
    uint p[3];  // x, y, w
    uint b[3];
};

VU1_FN uint vp_neg(uint a)
{
    return a ^ 0x80000000u;
}

// CLIP: bits 0-5 = x > |w|, x < -|w|, y ..., z ...
VU1_FN uint vp_outside(uint a, uint w)
{
    if ((a & 0x7FFFFFFFu) <= (w & 0x7FFFFFFFu))
        return 0u;
    return (a & 0x80000000u) != 0u ? 2u : 1u;
}

VU1_FN uint vp_clipFlags(uint win, uint x, uint y, uint w)
{
    const uint4 k = VP_LOAD(win + 0x3FDu), m = VP_LOAD(win + 0x3FEu);
    return vp_outside(vp_mul(x, k[1]), w) | vp_outside(vp_mul(y, m[1]), w) << 2 | vp_outside(vp_madd(k[2], m[2], w), w) << 4;
}

// The plane's side of a vertex before its constant is added. Planes: 0 near, 1 far, 2 -y, 3 +y, 4 -x, 5 +x.
VU1_FN uint vp_side(uint win, uint plane, uint x, uint y, uint w)
{
    if (plane == 0u)
        return w;
    if (plane == 1u)
        return vp_neg(w);
    const uint k = plane < 4u ? vp_mul(VP_LOAD(win + 0x3FEu)[1], y) : vp_mul(VP_LOAD(win + 0x3FDu)[1], x);
    return vp_add(w, (plane & 1u) == 0u ? k : vp_neg(k));
}

// The polygon cut at a plane. The edges start with the one from the last corner to the first. The near plane's loop gives an edge's end, the
// others' its start, so the corners come out turned by one.
VU1_FN VpPoly vp_cut(uint win, uint plane, VpPoly a)
{
    VpPoly o;
    uint i, c;
    for (i = 0u; i < 9u; ++i)
        for (c = 0u; c < 3u; ++c)
            o.p[i][c] = o.b[i][c] = 0u;
    o.n = 0u;
    if (a.n < 3u)
        return o;
    const uint constant = plane == 0u ? vp_neg(VP_LOAD(win + 0x3FEu)[3]) : plane == 1u ? VP_LOAD(win + 0x3FDu)[3] : 0u;
    uint last = a.n - 1u;
    uint sideA = vp_side(win, plane, a.p[last][0], a.p[last][1], a.p[last][2]);
    uint da = plane < 2u ? vp_add(sideA, constant) : sideA;
    VU1_LOOP for (i = 0u; i < a.n; ++i)
    {
        const uint sideB = vp_side(win, plane, a.p[i][0], a.p[i][1], a.p[i][2]);
        const uint db = plane < 2u ? vp_add(sideB, constant) : sideB;
        const bool inA = (da & 0x80000000u) == 0u, inB = (db & 0x80000000u) == 0u;
        if (plane != 0u && inA && o.n < 9u)
        {
            for (c = 0u; c < 3u; ++c)
            {
                o.p[o.n][c] = a.p[last][c];
                o.b[o.n][c] = a.b[last][c];
            }
            o.n += 1u;
        }
        if (inA != inB && o.n < 9u)
        {
            const uint q = vp_div(0x3F800000u, vp_add(sideB, vp_neg(sideA)));
            for (c = 0u; c < 3u; ++c)
            {
                o.p[o.n][c] = vp_mul(vp_add(vp_mul(a.p[last][c], db), vp_neg(vp_mul(a.p[i][c], da))), q);
                o.b[o.n][c] = vp_mul(vp_add(vp_mul(a.b[last][c], db), vp_neg(vp_mul(a.b[i][c], da))), q);
            }
            o.n += 1u;
        }
        if (plane == 0u && inB && o.n < 9u)
        {
            for (c = 0u; c < 3u; ++c)
            {
                o.p[o.n][c] = a.p[i][c];
                o.b[o.n][c] = a.b[i][c];
            }
            o.n += 1u;
        }
        last = i;
        sideA = sideB;
        da = db;
    }
    return o;
}

// Vertex `id` (0 to VP_CUT_VERTICES - 1) of strip triangle t of the batch at qword `first`, `stride` qwords a vertex.
VU1_FN VpCorner vp_corner(uint win, uint first, uint stride, bool skinned, uint t, uint id)
{
    VpCorner o;
    o.none = true;
    o.whole = false;
    o.vertex = 0u;
    uint i, c;
    for (c = 0u; c < 3u; ++c)
        o.p[c] = o.b[c] = 0u;
    const uint k = id / 3u; // the triangle of the cut one's strip
    VpPoly a;
    for (i = 0u; i < 9u; ++i)
        for (c = 0u; c < 3u; ++c)
            a.p[i][c] = a.b[i][c] = 0u;
    // The clipper's ring starts with the triangle's second vertex.
    uint any = 0u, all = 63u;
    for (i = 0u; i < 3u; ++i)
    {
        const VpClip v = vp_clipSpace(win, first + (t + i) * stride, skinned);
        const uint at = i == 0u ? 2u : i - 1u;
        for (c = 0u; c < 3u; ++c)
            a.p[at][c] = v.p[c];
        a.b[at][i] = 0x3F800000u;
        const uint flags = vp_clipFlags(win, v.p[0], v.p[1], v.p[2]);
        any |= flags;
        all &= flags;
    }
    a.n = 3u;
    if (any == 0u)
    {
        // As the strip has it: every second triangle turns the other way.
        const uint corner = id % 3u;
        o.none = k != 0u;
        o.whole = true;
        const uint at = (t & 1u) != 0u && corner != 0u ? 3u - corner : corner;
        o.vertex = t + at;
        for (c = 0u; c < 3u; ++c)
            o.p[c] = a.p[at == 0u ? 2u : at - 1u][c];
        return o;
    }
    if (all != 0u)
        return o;
    if ((any & 32u) == 0u && t > 0u)
    {
        // The flags the CLIP before these three left count too: when the strip's last triangle was cut at the near plane, those of its
        // last new vertex, on the edge from this triangle's first vertex to the one before. They take nothing away here, but turn the corners by one.
        const VpClip v = vp_clipSpace(win, first + (t - 1u) * stride, skinned);
        if ((vp_clipFlags(win, v.p[0], v.p[1], v.p[2]) & 32u) != 0u)
        {
            const uint nearest = vp_neg(VP_LOAD(win + 0x3FEu)[3]);
            const uint da = vp_add(a.p[2][2], nearest), db = vp_add(v.p[2], nearest), q = vp_div(0x3F800000u, vp_add(v.p[2], vp_neg(a.p[2][2])));
            uint e[3];
            for (c = 0u; c < 3u; ++c)
                e[c] = vp_mul(vp_add(vp_mul(a.p[2][c], db), vp_neg(vp_mul(v.p[c], da))), q);
            any |= vp_clipFlags(win, e[0], e[1], e[2]);
        }
    }
    VU1_LOOP for (i = 0u; i < 6u; ++i)
    {
        const uint bit = i == 0u ? 32u : i == 1u ? 16u : i == 2u ? 8u : i == 3u ? 4u : i == 4u ? 2u : 1u;
        if ((any & bit) == 0u)
            continue;
        a = vp_cut(win, i, a);
        if (i != 0u)
            continue;
        any = 0u; // the new corners' own
        VU1_LOOP for (uint j = 0u; j < a.n; ++j)
            any |= vp_clipFlags(win, a.p[j][0], a.p[j][1], a.p[j][2]);
    }
    if (k + 2u >= a.n)
        return o;
    // This strip starts the other way round than the polygon, so its even triangles are turned (and all of an odd triangle once more).
    uint at = id % 3u;
    if (((t ^ k) & 1u) == 0u && at != 0u)
        at = 3u - at;
    at += k;
    at = (at & 1u) == 0u ? at / 2u : a.n - 1u - at / 2u;
    o.none = false;
    for (c = 0u; c < 3u; ++c)
    {
        o.p[c] = a.p[at][c];
        o.b[c] = a.b[at][c];
    }
    return o;
}

// The corner's value of an attribute whose bits at the triangle's three vertices are v0, v1, v2.
VU1_FN uint vp_blend(VpCorner c, uint v0, uint v1, uint v2)
{
    return vp_madd(vp_madd(vp_mul(v0, c.b[0]), v1, c.b[1]), v2, c.b[2]);
}

#endif
