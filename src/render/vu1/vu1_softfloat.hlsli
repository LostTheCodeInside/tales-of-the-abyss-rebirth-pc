// Single-precision arithmetic in integer operations, bit for bit as the port's VU1 code computes it on the host: SSE
// with MXCSR rounding toward zero, flush-to-zero and denormals-are-zero (VU1InterpreterAccess::runLoopWith), so a
// denormal operand counts as 0 of its sign, a result below FLT_MIN is 0 of its sign and an overflow gives +-FLT_MAX. GPUs cannot be told to round toward
// zero everywhere (Direct3D 12 has no rounding control), hence no float instruction here at all.
//
// Classification (cls) of a result, as the compiled VU1 code's fmacExact decides it: from the exact value rounded
// toward zero to a double (SSE2 under the same MXCSR). kClsZero: it is 0; kClsSmall: not 0 but below FLT_MIN;
// kClsOver: above FLT_MAX. The double only differs from the exact value just above FLT_MAX: FLT_MAX plus less than
// 2^75 is not above FLT_MAX as a double (the interpreter's long double draws that line at 2^63 on Linux).
#ifndef VU1_SOFTFLOAT_HLSLI
#define VU1_SOFTFLOAT_HLSLI

#include "vu1_common.hlsli"

#define kSign 0x80000000u
#define kFltMax 0x7F7FFFFFu
#define kClsZero 1u
#define kClsSmall 2u
#define kClsOver 4u

// The VU's view of an operand (VU1Interpreter::normalizeOperand): a denormal is 0, exponent 255 the largest number.
VU1_FN uint sf_norm(uint a)
{
    const uint e = (a >> 23) & 0xFFu;
    if (e == 0u)
        return a & kSign;
    if (e == 0xFFu)
        return (a & kSign) | kFltMax;
    return a;
}

// a > b for finite values, +0 equal to -0 (SSE's MAXPS/MINPS and the interpreter's comparisons, no NaN here).
VU1_FN bool sf_gt(uint a, uint b)
{
    if (((a | b) & 0x7FFFFFFFu) == 0u)
        return false;
    const bool na = (a & kSign) != 0u;
    const bool nb = (b & kSign) != 0u;
    if (na != nb)
        return !na;
    return na ? a < b : a > b;
}

VU1_FN bool sf_is_zero(uint a)
{
    return (a & 0x7FFFFFFFu) == 0u;
}

// Denormals-are-zero: a denormal operand is 0 of its sign.
VU1_FN uint sf_daz(uint a)
{
    return (a & 0x7F800000u) == 0u ? (a & kSign) : a;
}

// a < 0: negative and not zero (-0 < 0 is false).
VU1_FN bool sf_is_neg(uint a)
{
    return (a & kSign) != 0u && (a & 0x7FFFFFFFu) != 0u;
}

// 24 x 24 bit product: hi (16 bits) : lo (32 bits).
VU1_FN void sf_mul24(uint a, uint b, OUT(uint) hi, OUT(uint) lo)
{
    const uint a0 = a & 0xFFFFu;
    const uint a1 = a >> 16;
    const uint b0 = b & 0xFFFFu;
    const uint b1 = b >> 16;
    const uint p00 = a0 * b0;
    const uint mid = a0 * b1 + a1 * b0;
    const uint p11 = a1 * b1;
    lo = p00 + (mid << 16);
    hi = p11 + (mid >> 16) + (lo < p00 ? 1u : 0u);
}

// Mantissa with the hidden bit (bit 23) and the exponent of a nonzero finite value; denormals are normalized, their
// exponent going below 1.
VU1_FN void sf_unpack(uint a, OUT(uint) m, OUT(int) e)
{
    const uint ex = (a >> 23) & 0xFFu;
    m = a & 0x7FFFFFu;
    if (ex != 0u)
    {
        m |= 0x800000u;
        e = int(ex);
    }
    else
    {
        const uint shift = 23u - firstbithigh(m);
        m <<= shift;
        e = 1 - int(shift);
    }
}

// The bits of sign | m x 2^(e - 150) for a 24-bit mantissa m (bit 23 set) truncated already, e the biased exponent of
// that form: an exponent above 254 saturates (round toward zero), below 1 the value flushes to 0 (flush-to-zero; with
// round toward zero a value below FLT_MIN never rounds up to it).
VU1_FN uint sf_pack(uint sign, uint m, int e)
{
    if (e >= 255)
        return sign | kFltMax;
    if (e >= 1)
        return sign | (uint(e) << 23) | (m & 0x7FFFFFu);
    return sign;
}

// a * b rounded toward zero, and the class of the exact product.
VU1_FN uint sf_mul(uint a, uint b, OUT(uint) cls)
{
    a = sf_daz(a);
    b = sf_daz(b);
    const uint sign = (a ^ b) & kSign;
    cls = 0u;
    if (sf_is_zero(a) || sf_is_zero(b))
    {
        cls = kClsZero;
        return sign;
    }
    uint ma;
    uint mb;
    int ea;
    int eb;
    sf_unpack(a, ma, ea);
    sf_unpack(b, mb, eb);
    uint hi;
    uint lo;
    sf_mul24(ma, mb, hi, lo);
    uint m;
    bool rest;
    int e;
    if ((hi & 0x8000u) != 0u)
    {
        m = (hi << 8) | (lo >> 24);
        rest = (lo & 0xFFFFFFu) != 0u;
        e = ea + eb - 126;
    }
    else
    {
        m = (hi << 9) | (lo >> 23);
        rest = (lo & 0x7FFFFFu) != 0u;
        e = ea + eb - 127;
    }
    if (e >= 255 || (e == 254 && m == 0xFFFFFFu && rest))
        cls = kClsOver;
    else if (e <= 0)
        cls = kClsSmall;
    return sf_pack(sign, m, e);
}

// ---------------------------------------------------------------------------------------------------------------
// Exact sums in 128-bit integers, for the classes the float result alone cannot tell (a cancellation in a product-sum,
// a result near either end of the range).

struct U128
{
    uint a; // bits 0-31
    uint b;
    uint c;
    uint d; // bits 96-127
};

VU1_FN U128 u128_make(uint a, uint b, uint c, uint d)
{
    U128 r;
    r.a = a;
    r.b = b;
    r.c = c;
    r.d = d;
    return r;
}

// (hi:lo) << k, k < 96, the result fitting in 128 bits.
VU1_FN U128 u128_shl64(uint hi, uint lo, uint k)
{
    const uint q = k >> 5;
    const uint r = k & 31u;
    const uint u0 = lo << r;
    const uint u1 = r != 0u ? (hi << r) | (lo >> (32u - r)) : hi;
    const uint u2 = r != 0u ? hi >> (32u - r) : 0u;
    if (q == 0u)
        return u128_make(u0, u1, u2, 0u);
    if (q == 1u)
        return u128_make(0u, u0, u1, u2);
    return u128_make(0u, 0u, u0, u1);
}

VU1_FN U128 u128_add(U128 x, U128 y)
{
    U128 r;
    r.a = x.a + y.a;
    uint carry = r.a < x.a ? 1u : 0u;
    r.b = x.b + y.b + carry;
    carry = (r.b < x.b || (carry != 0u && r.b == x.b)) ? 1u : 0u;
    r.c = x.c + y.c + carry;
    carry = (r.c < x.c || (carry != 0u && r.c == x.c)) ? 1u : 0u;
    r.d = x.d + y.d + carry;
    return r;
}

// x - y, x >= y.
VU1_FN U128 u128_sub(U128 x, U128 y)
{
    U128 r;
    r.a = x.a - y.a;
    uint borrow = x.a < y.a ? 1u : 0u;
    r.b = x.b - y.b - borrow;
    borrow = (x.b < y.b || (borrow != 0u && x.b == y.b)) ? 1u : 0u;
    r.c = x.c - y.c - borrow;
    borrow = (x.c < y.c || (borrow != 0u && x.c == y.c)) ? 1u : 0u;
    r.d = x.d - y.d - borrow;
    return r;
}

// Index of the highest set bit, -1 for 0.
VU1_FN int u128_msb(U128 x)
{
    if (x.d != 0u)
        return 96 + int(firstbithigh(x.d));
    if (x.c != 0u)
        return 64 + int(firstbithigh(x.c));
    if (x.b != 0u)
        return 32 + int(firstbithigh(x.b));
    if (x.a != 0u)
        return int(firstbithigh(x.a));
    return -1;
}

// x << k for k < 128 (bits shifted out are lost).
VU1_FN U128 u128_shl(U128 x, uint k)
{
    while (k >= 32u)
    {
        x = u128_make(0u, x.a, x.b, x.c);
        k -= 32u;
    }
    if (k == 0u)
        return x;
    return u128_make(x.a << k, (x.b << k) | (x.a >> (32u - k)), (x.c << k) | (x.b >> (32u - k)),
                     (x.d << k) | (x.c >> (32u - k)));
}

// The class and sign of x + y for two nonzero values, each a 48-bit mantissa with its msb at bit 47 (h: bits 32-47,
// l: bits 0-31) times 2^(msb - 47), signs sx and sy.
VU1_FN uint sf_class_sum(uint xh, uint xl, int msbX, uint sx, uint yh, uint yl, int msbY, uint sy, OUT(uint) sign)
{
    bool xLarger;
    if (msbX != msbY)
        xLarger = msbX > msbY;
    else if (xh != yh)
        xLarger = xh > yh;
    else if (xl != yl)
        xLarger = xl > yl;
    else
    {
        if (sx != sy)
        {
            sign = 0u;
            return kClsZero;
        }
        xLarger = true;
    }
    const uint lh = xLarger ? xh : yh;
    const uint ll = xLarger ? xl : yl;
    const int msbL = xLarger ? msbX : msbY;
    const uint sh = xLarger ? yh : xh;
    const uint sl = xLarger ? yl : xl;
    const int msbS = xLarger ? msbY : msbX;
    const bool same = sx == sy;
    sign = xLarger ? sx : sy;
    const uint dist = uint(msbL - msbS);
    if (dist > 79u)
    {
        // The smaller one only moves the double below the larger one when it subtracts: FLT_MIN exactly drops
        // below FLT_MIN, and nothing crosses FLT_MAX (a 48-bit value above FLT_MAX is at least 2^80 above it).
        const bool lMin = msbL == -126 && lh == 0x8000u && ll == 0u;
        if (msbL < -126 || (lMin && !same))
            return kClsSmall;
        if (msbL > 127 || (msbL == 127 && (lh > 0xFFFFu || (lh == 0xFFFFu && ll > 0xFF000000u))))
            return kClsOver;
        return 0u;
    }
    // L at bits 79-126, the smaller one below it at its distance: both exact in 128 bits.
    const U128 wl = u128_shl64(lh, ll, 79u);
    const U128 ws = u128_shl64(sh, sl, 79u - dist);
    U128 r;
    if (same)
        r = u128_add(wl, ws);
    else
        r = u128_sub(wl, ws);
    const int msbR = u128_msb(r);
    if (msbR < 0)
        return kClsZero; // cannot happen: equal magnitudes were handled above
    const int msbSum = msbL + (msbR - 126);
    if (msbSum < -126)
        return kClsSmall;
    if (msbSum > 127)
        return kClsOver;
    if (msbSum == 127)
    {
        // Normalized to bit 127, the double keeps bits 75-127: above FLT_MAX when its 24 top bits are all set and any
        // of the next 29 is.
        const U128 n = u128_shl(r, uint(127 - msbR));
        if ((n.d >> 8) == 0xFFFFFFu && ((n.d & 0xFFu) != 0u || (n.c >> 11) != 0u))
            return kClsOver;
    }
    return 0u;
}

// a + b rounded toward zero, and the class of the exact sum. An exact zero is +0 unless both are -0.
VU1_FN uint sf_add(uint a, uint b, OUT(uint) cls)
{
    a = sf_daz(a);
    b = sf_daz(b);
    uint aa = a & 0x7FFFFFFFu;
    uint bb = b & 0x7FFFFFFFu;
    cls = 0u;
    if (aa < bb)
    {
        const uint t = a;
        a = b;
        b = t;
        const uint tt = aa;
        aa = bb;
        bb = tt;
    }
    if (aa == 0u)
    {
        cls = kClsZero;
        return a & b & kSign;
    }
    const uint sign = a & kSign;
    if (bb == 0u)
        return a;
    uint ea = aa >> 23;
    uint eb = bb >> 23;
    uint ma = aa & 0x7FFFFFu;
    uint mb = bb & 0x7FFFFFu;
    if (ea != 0u)
        ma |= 0x800000u;
    else
        ea = 1u;
    if (eb != 0u)
        mb |= 0x800000u;
    else
        eb = 1u;
    ma <<= 3;
    mb <<= 3;
    const uint d = ea - eb;
    if (d != 0u)
    {
        if (d >= 27u)
            mb = 1u;
        else
            mb = (mb >> d) | ((mb & ((1u << d) - 1u)) != 0u ? 1u : 0u);
    }
    uint e = ea;
    uint m;
    if ((a ^ b) < kSign) // same sign
    {
        m = ma + mb;
        if (m >= (1u << 27))
        {
            m = (m >> 1) | (m & 1u);
            e += 1u;
        }
        if (e >= 255u)
        {
            cls = kClsOver;
            return sign | kFltMax;
        }
    }
    else
    {
        m = ma - mb;
        if (m == 0u)
        {
            cls = kClsZero;
            return 0u;
        }
        const uint top = firstbithigh(m);
        if (top < 26u)
        {
            const uint shift = umin2(26u - top, e - 1u);
            m <<= shift;
            e -= shift;
        }
    }
    const uint mant = m >> 3;
    if ((mant & 0x800000u) == 0u)
    {
        cls = kClsSmall;
        return sign;
    }
    if (e == 254u && mant == 0xFFFFFFu && (m & 7u) != 0u)
    {
        // Just above FLT_MAX (same signs, both normal here): whether the double sum is above it.
        const uint fa = (aa & 0x7FFFFFu) | 0x800000u;
        const uint fb = (bb & 0x7FFFFFu) | 0x800000u;
        uint ignored;
        cls = sf_class_sum(fa >> 8, fa << 24, int(aa >> 23) - 127, 0u, fb >> 8, fb << 24, int(bb >> 23) - 127, 0u,
                           ignored);
    }
    return sign | (e << 23) | (mant & 0x7FFFFFu);
}

VU1_FN uint sf_sub(uint a, uint b, OUT(uint) cls)
{
    return sf_add(a, b ^ kSign, cls);
}

VU1_FN uint sf_add0(uint a, uint b)
{
    uint cls;
    return sf_add(a, b, cls);
}

VU1_FN uint sf_mul0(uint a, uint b)
{
    uint cls;
    return sf_mul(a, b, cls);
}

// a / b rounded toward zero, b neither zero nor denormal.
VU1_FN uint sf_div(uint a, uint b)
{
    a = sf_daz(a);
    const uint sign = (a ^ b) & kSign;
    if (sf_is_zero(a))
        return sign;
    uint ma;
    uint mb;
    int ea;
    int eb;
    sf_unpack(a, ma, ea);
    sf_unpack(b, mb, eb);
    int e = ea - eb + 127;
    uint rem = ma;
    if (rem < mb)
    {
        rem <<= 1;
        e -= 1;
    }
    uint q = 0u;
    for (uint i = 0u; i < 24u; ++i)
    {
        q <<= 1;
        if (rem >= mb)
        {
            rem -= mb;
            q |= 1u;
        }
        rem <<= 1;
    }
    return sf_pack(sign, q, e);
}

// sqrt(|a|) rounded toward zero (the sign is dropped).
VU1_FN uint sf_sqrt(uint a)
{
    a = sf_daz(a);
    if (sf_is_zero(a))
        return 0u;
    uint m;
    int e;
    sf_unpack(a & 0x7FFFFFFFu, m, e);
    // |a| = m x 2^(e - 150) = (m x 2^23 or m x 2^24) x 2^(2k) with an even exponent; the root of the 48-bit integer
    // has 24 bits.
    const int u = e - 127;
    const bool odd = (u & 1) != 0;
    const int half = (odd ? u - 1 : u) / 2;
    uint hi;
    uint lo;
    if (odd)
    {
        hi = m >> 8;
        lo = m << 24;
    }
    else
    {
        hi = m >> 9;
        lo = m << 23;
    }
    uint root = 0u;
    uint rem = 0u;
    for (int i = 23; i >= 0; --i)
    {
        const uint bit = uint(2 * i);
        const uint two = bit >= 32u ? (hi >> (bit - 32u)) & 3u : (lo >> bit) & 3u;
        rem = (rem << 2) | two;
        const uint trial = (root << 2) | 1u;
        root <<= 1;
        if (rem >= trial)
        {
            rem -= trial;
            root |= 1u;
        }
    }
    return sf_pack(0u, root, half + 127);
}

// ITOF0/4/12/15: the integer's value rounded toward zero, times 2^-shift (exact).
VU1_FN uint sf_itof(uint bits, uint shift)
{
    if (bits == 0u)
        return 0u;
    const uint sign = bits & kSign;
    const uint mag = sign != 0u ? 0u - bits : bits;
    const uint top = firstbithigh(mag);
    const uint m = top <= 23u ? mag << (23u - top) : mag >> (top - 23u);
    return sign | ((127u + top - shift) << 23) | (m & 0x7FFFFFu);
}

// FTOI0/4/12/15 of a normalized value: value x 2^shift truncated, clamped to the int32 range.
VU1_FN uint sf_ftoi(uint a, uint shift)
{
    const uint ex = (a >> 23) & 0xFFu;
    if (ex == 0u)
        return 0u;
    const int x = int(ex) - 150 + int(shift);
    const bool negative = (a & kSign) != 0u;
    if (x >= 8)
        return negative ? 0x80000000u : 0x7FFFFFFFu;
    const uint m = (a & 0x7FFFFFu) | 0x800000u;
    uint mag;
    if (x >= 0)
        mag = m << uint(x);
    else if (x <= -24)
        mag = 0u;
    else
        mag = m >> uint(-x);
    return negative ? 0u - mag : mag;
}

// The class (cls) and sign of acc + s x t (negate: acc - s x t); acc, s, t normalized operands.
VU1_FN uint sf_madd_class(uint acc, uint s, uint t, bool negate, OUT(uint) sign)
{
    const uint ps = ((s ^ t) & kSign) ^ (negate ? kSign : 0u);
    const bool accZero = sf_is_zero(acc);
    if (sf_is_zero(s) || sf_is_zero(t))
    {
        if (accZero)
        {
            sign = acc & ps;
            return kClsZero;
        }
        sign = acc & kSign;
        return 0u; // acc itself: normalized, so neither small nor above FLT_MAX
    }
    // The product exactly: a 48-bit mantissa (msb at bit 47) times 2^(msbP - 47).
    uint ms;
    uint mt;
    int es;
    int et;
    sf_unpack(s, ms, es);
    sf_unpack(t, mt, et);
    uint ph;
    uint pl;
    sf_mul24(ms, mt, ph, pl);
    int msbP = es + et - 253;
    if ((ph & 0x8000u) == 0u)
    {
        ph = (ph << 1) | (pl >> 31);
        pl <<= 1;
        msbP -= 1;
    }
    if (accZero)
    {
        sign = ps;
        if (msbP < -126)
            return kClsSmall;
        if (msbP > 127 || (msbP == 127 && (ph > 0xFFFFu || (ph == 0xFFFFu && pl > 0xFF000000u))))
            return kClsOver;
        return 0u;
    }
    const uint ma = (acc & 0x7FFFFFu) | 0x800000u;
    return sf_class_sum(ma >> 8, ma << 24, int((acc >> 23) & 0xFFu) - 127, acc & kSign, ph, pl, msbP, ps, sign);
}

#endif
