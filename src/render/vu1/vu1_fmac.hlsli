// One FMAC lane as the compiled VU1 code computes it (docs/findings/016-vu1-gpu.md): shared by the interpreter core
// (vu1_core.hlsli) and the loop kernels (vu1_skin.hlsli), so both round and classify alike.
#ifndef VU1_FMAC_HLSLI
#define VU1_FMAC_HLSLI

#include "vu1_layout.hlsli"
#include "vu1_softfloat.hlsli"

// The class flags (Z S U O = 1 2 4 8) of a value of class cls and sign.
VU1_FN uint vu_class_flags(uint cls, uint sign)
{
    uint flags = sign != 0u ? 2u : 0u;
    if (cls == kClsZero)
        flags |= 1u;
    else if (cls == kClsOver)
        flags |= 8u;
    else if (cls == kClsSmall)
        flags |= 5u;
    return flags;
}

// The MAC bits of a lane's class flags (lane: x = 8).
VU1_FN uint vu_mac_bits(uint flags, uint lane)
{
    uint mac = 0u;
    if ((flags & 1u) != 0u)
        mac |= lane;
    if ((flags & 2u) != 0u)
        mac |= lane << 4;
    if ((flags & 4u) != 0u)
        mac |= lane << 8;
    if ((flags & 8u) != 0u)
        mac |= lane << 12;
    return mac;
}

// The class flags of the product s * t (the sticky flags a product-sum adds).
VU1_FN uint vu_product_flags(uint s, uint t)
{
    uint pcls;
    sf_mul(s, t, pcls);
    return vu_class_flags(pcls, (s ^ t) & kSign);
}

// s op t (a: the accumulator of the product-sums), operands normalized: the float result rounded toward zero, replaced
// by +-0 or +-FLT_MAX where the exact value is below FLT_MIN or above FLT_MAX (normalizeFmacResult). flags: the class
// flags of the exact value; productFlags: those of the product (for MADD, MSUB and OPMSUB).
VU1_FN uint vu_fmac_lane(uint kind, uint s, uint t, uint a, OUT(uint) flags, OUT(uint) productFlags)
{
    uint r = 0u;
    uint cls = 0u;
    uint sign = 0u;
    productFlags = 0u;
    if (kind == UK_ADD)
    {
        r = sf_add(s, t, cls);
        sign = r & kSign;
    }
    else if (kind == UK_SUB)
    {
        r = sf_sub(s, t, cls);
        sign = r & kSign;
    }
    else if (kind == UK_MUL || kind == UK_OPMULA)
    {
        r = sf_mul(s, t, cls);
        sign = (s ^ t) & kSign;
    }
    else // MADD, MSUB, OPMSUB
    {
        const bool negate = kind != UK_MADD;
        uint pcls;
        const uint p = sf_mul(s, t, pcls);
        productFlags = vu_class_flags(pcls, (s ^ t) & kSign);
        uint rcls;
        r = negate ? sf_sub(a, p, rcls) : sf_add(a, p, rcls);
        const uint ar = r & 0x7FFFFFFFu;
        const uint ap = p & 0x7FFFFFFFu;
        // fmacCore's "safe" test: the float result decides the class (it is far from both ends and from a
        // cancellation, so the exact value is too).
        if (ar >= 0x01800000u && ar < 0x7EFFFFFFu && ap >= 0x00800000u && ap < kFltMax && (ap >> 23) <= (ar >> 23) + 20u)
        {
            cls = 0u;
            sign = r & kSign;
        }
        else
            cls = sf_madd_class(a, s, t, negate, sign);
    }
    if (cls == kClsZero || cls == kClsSmall)
        r = sign;
    else if (cls == kClsOver)
        r = sign | kFltMax;
    flags = vu_class_flags(cls, sign);
    return r;
}

#endif
