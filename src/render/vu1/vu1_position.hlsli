// The screen position of a level B vertex, bit for bit as the VU1 programs compute it (gs_draw.hlsl's vs_vu1, and C++ in the offline
// check). The programs' floats round toward zero with denormals as 0 at every step, so neither the GPU's rounding nor a fused
// multiply-add gives the same last bits, and a vertex that lands one 1/16 pixel off its neighbour's leaves a crack between two
// triangles. Everything here is therefore integer arithmetic on the floats' bits. Values are finite, as the programs' inputs are;
// no NaN or infinity handling. Shorter than vu1_softfloat.hlsli's functions: no flags, no classes.
// The includer defines VP_LOAD(address): the qword of the VU memory buffer at that index as uint4 bits.
#ifndef VU1_POSITION_HLSLI
#define VU1_POSITION_HLSLI

#include "vu1_common.hlsli"

// Sign, exponent and 24-bit mantissa packed; exponent out of range: 0 of the sign, or the largest number.
VU1_FN uint vp_pack(uint sign, uint m, int e)
{
    if (e <= 0)
        return sign;
    if (e >= 255)
        return sign | 0x7F7FFFFFu;
    return sign | (uint(e) << 23) | (m & 0x7FFFFFu);
}

VU1_FN uint vp_mul(uint a, uint b)
{
    const uint sign = (a ^ b) & 0x80000000u;
    const uint ea = (a >> 23) & 0xFFu, eb = (b >> 23) & 0xFFu;
    if (ea == 0u || eb == 0u)
        return sign;
    const uint ma = (a & 0x7FFFFFu) | 0x800000u, mb = (b & 0x7FFFFFu) | 0x800000u;
    // 24 x 24 bits in 12-bit halves; hi:lo = the product's upper 24 and lower 24 bits.
    const uint al = ma & 0xFFFu, ah = ma >> 12, bl = mb & 0xFFFu, bh = mb >> 12;
    const uint mid = ah * bl + al * bh;
    const uint low = ((mid & 0xFFFu) << 12) + al * bl;
    const uint hi = ah * bh + (mid >> 12) + (low >> 24);
    if ((hi & 0x800000u) != 0u)
        return vp_pack(sign, hi, int(ea + eb) - 126);
    return vp_pack(sign, (hi << 1) | ((low >> 23) & 1u), int(ea + eb) - 127);
}

VU1_FN uint vp_add(uint a, uint b)
{
    if ((a & 0x7FFFFFFFu) < (b & 0x7FFFFFFFu))
    {
        const uint t = a;
        a = b;
        b = t;
    }
    const uint sign = a & 0x80000000u;
    const uint ea = (a >> 23) & 0xFFu, eb = (b >> 23) & 0xFFu;
    if (ea == 0u)
        return a & b & 0x80000000u;
    if (eb == 0u)
        return a;
    // Seven guard bits. The bits of b that are shifted out only matter for a difference, which they make smaller.
    const uint ma = ((a & 0x7FFFFFu) | 0x800000u) << 7, mb = ((b & 0x7FFFFFu) | 0x800000u) << 7;
    const uint shift = umin2(ea - eb, 31u);
    const uint part = mb >> shift;
    int e = int(ea);
    if (((a ^ b) & 0x80000000u) == 0u)
    {
        uint m = ma + part;
        if ((m & 0x80000000u) != 0u)
        {
            m >>= 1;
            e += 1;
        }
        return vp_pack(sign, m >> 7, e);
    }
    const uint d = ma - part - ((part << shift) != mb ? 1u : 0u);
    if (d == 0u)
        return 0u;
    const uint up = 30u - firstbithigh(d);
    return vp_pack(sign, (d << up) >> 7, e - int(up));
}

// a / b; b not 0. The quotient's 24 bits come from a float estimate (any GPU's, a few units off) and an integer remainder.
VU1_FN uint vp_div(uint a, uint b)
{
    const uint sign = (a ^ b) & 0x80000000u;
    const uint ea = (a >> 23) & 0xFFu, eb = (b >> 23) & 0xFFu;
    if (ea == 0u)
        return sign;
    if (eb == 0u)
        return sign | 0x7F7FFFFFu;
    uint ma = (a & 0x7FFFFFu) | 0x800000u;
    const uint mb = (b & 0x7FFFFFu) | 0x800000u;
    int e = int(ea) - int(eb) + 127;
    if (ma < mb)
    {
        ma <<= 1;
        e -= 1;
    }
    uint q = uint(float(ma) / float(mb) * 8388608.0f);
    int r = int((ma << 23) - q * mb); // the remainder's low 32 bits: it is far below 2^31
    const int k = int(float(r) / float(mb));
    q += uint(k);
    r -= k * int(mb);
    if (r < 0)
    {
        q -= 1u;
        r += int(mb);
    }
    if (r >= int(mb))
        q += 1u;
    return vp_pack(sign, q, e);
}

// FTOI4: the value times 16, truncated.
VU1_FN int vp_ftoi4(uint a)
{
    const int x = int((a >> 23) & 0xFFu) - 146; // the mantissa's shift left
    if (x <= -24)
        return 0;
    const uint m = (a & 0x7FFFFFu) | 0x800000u;
    if (x >= 7)
        return (a & 0x80000000u) != 0u ? -0x7FFFFFFF : 0x7FFFFFFF;
    const uint mag = x >= 0 ? m << uint(x) : m >> uint(-x);
    return (a & 0x80000000u) != 0u ? -int(mag) : int(mag);
}

// acc + s * t
VU1_FN uint vp_madd(uint acc, uint s, uint t)
{
    return vp_add(acc, vp_mul(s, t));
}

// The programs' set-up (0x0000-0x0138) of a camera row (0x3F0-0x3F3), x or y: (row - row.w / 2) * scale (0x3F7).
VU1_FN uint vp_row(uint c, uint cw, uint scale)
{
    return vp_mul(vp_add(c, vp_mul(cw, 0x3F000000u) ^ 0x80000000u), scale);
}

// ((r3 + r0 * x) + r1 * y) + r2 * z
VU1_FN uint vp_dot(uint r0, uint r1, uint r2, uint r3, uint x, uint y, uint z)
{
    return vp_madd(vp_madd(vp_madd(r3, r0, x), r1, y), r2, z);
}

// The programs that compute the fog in the same registers as the position (0x3FF.x bit 0, not with bits 1 and 3: those go through
// the clipper) scale w by the fog's factor (0x3F6.z) and divide the factor by that: other last bits of Q.
VU1_FN bool vp_fogQ(uint flags)
{
    return (flags & 1u) != 0u && (flags & 10u) != 10u;
}

struct VpVertex
{
    int x;   // XYZF2's X, Y: 1/16 pixel, the drawing offset included
    int y;
    int z;
    uint q;  // Q = 1 / w, a float's bits
    int fog; // 0-255 (meaningless when the draw has no fog)
};

// The vertex at qword base of a batch in the VU memory window that starts at qword win. Skinned (7c83 and its kin): the four matrix
// rows are blended by the weights first (a weight's low byte names its bone's rows), then the position goes through them.
VU1_FN VpVertex vp_vertex(uint win, uint base, bool skinned)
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
    const uint4 fogK = VP_LOAD(win + 0x3F6u), scale = VP_LOAD(win + 0x3F7u), shift = VP_LOAD(win + 0x3F8u), centre = VP_LOAD(win + 0x3F9u);
    const bool fogQ = vp_fogQ(VP_LOAD(win + 0x3FFu)[0]);
    // The set-up's camera rows applied to the position: x and y scaled to the screen, and w.
    uint clip[3];
    clip[0] = clip[1] = clip[2] = 0u;
    for (uint i = 0u; i < 4u; ++i)
    {
        const uint4 row = VP_LOAD(win + (i == 0u ? 0x3F3u : 0x3EFu + i)); // the translation first, as the programs do
        const uint of = i == 0u ? 0x3F800000u : p[i - 1u];
        for (c = 0u; c < 3u; ++c)
        {
            const uint k = c < 2u ? vp_row(row[c], row[3], scale[c]) : fogQ ? vp_mul(row[3], fogK[2]) : row[3];
            clip[c] = vp_madd(clip[c], k, of);
        }
    }
    VpVertex o;
    o.q = vp_div(fogQ ? fogK[2] : 0x3F800000u, clip[2]);
    uint s[2];
    for (c = 0u; c < 2u; ++c)
        s[c] = vp_madd(vp_add(shift[c], centre[c]), clip[c], o.q);
    o.x = vp_ftoi4(s[0]);
    o.y = vp_ftoi4(s[1]);
    o.z = vp_ftoi4(vp_madd(shift[2], scale[2], o.q)) >> 4;
    // clamp(w * k.z - k.w * k.z, 0, 255), truncated
    const uint fog = vp_add(vp_mul(fogK[3], fogK[2]) ^ 0x80000000u, fogQ ? clip[2] : vp_mul(clip[2], fogK[2]));
    const int level = vp_ftoi4(fog) >> 4;
    o.fog = level < 0 ? 0 : level > 255 ? 255 : level;
    return o;
}

#endif
