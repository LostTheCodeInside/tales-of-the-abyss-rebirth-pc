#pragma once
// Plain SSE replacements for the exact FMAC emulation (fmacF/fmacExact, ps2_vu1_impl.inl) where they give the same
// value, for native VU1 routines that drop the FMAC's flags. Valid only under the VU's MXCSR (round toward zero, FTZ,
// DAZ) and for normalized operands (normalizeOperand: no denormals, no exponent 255), as the routines' n[] are.
// Checked against fmacF by lean_fmac_fuzz.cpp.
#include <cstdint>
#include <limits>
#include <xmmintrin.h>
#include <emmintrin.h>

#if defined(__GNUC__) || defined(__clang__)
#define VU1_LEAN_INLINE __attribute__((always_inline)) inline
#else
#define VU1_LEAN_INLINE __forceinline
#endif

namespace vu1_lean
{
// ADD, SUB, MUL: fmacExact replaces the float result only where the exact value (in double) is below FLT_MIN, by a
// zero of its sign, or above FLT_MAX, by FLT_MAX of its sign. With round toward zero and FTZ the float operation gives
// the same there: a tiny result flushes to a zero of the exact value's sign (also for a cancelling ADD/SUB, exact in
// double) and an overflow rounds to FLT_MAX, never to infinity. x + -x is +0 in both. Only the U/O flags differ.
VU1_LEAN_INLINE __m128 add(__m128 s, __m128 t) { return _mm_add_ps(s, t); }
VU1_LEAN_INLINE __m128 sub(__m128 s, __m128 t) { return _mm_sub_ps(s, t); }
VU1_LEAN_INLINE __m128 mul(__m128 s, __m128 t) { return _mm_mul_ps(s, t); }

// MADD (Sub false) or MSUB (Sub true) as the plain SSE operations: the value, and
// whether it is the one fmacExact gives in every lane of laneMask (movemask order). fmacExact keeps the float
// result except where the exact sum (in double) is below FLT_MIN (a zero of its sign) or above FLT_MAX. Safe:
// - the range test of fmacCore: the result well inside the normal range and not from a cancellation that the
//   product's rounding could decide (|result| > |product| * 2^-21), the product normal; or an operand of the
//   product zero (the product is then exact);
// - a result of exactly zero with |product| in [2^-78, FLT_MAX): a nonzero float sum would be at least 2^-102 (a is
//   then within a factor 2 of the product), so a = -product (MSUB: a = product) and the result is +0 (RZ). The
//   exact sum is then the product's rounding error: an exact 0 (+0 under RZ) or a multiple of 2^-125 > FLT_MIN,
//   below FLT_MAX, and fmacExact keeps the +0.
// Anything else takes fmacExact (the caller's fmacF).
template <bool Sub>
VU1_LEAN_INLINE bool productSum(__m128 s, __m128 t, __m128 a, uint32_t laneMask, __m128 &value)
{
    const __m128 product = _mm_mul_ps(s, t);
    value = Sub ? _mm_sub_ps(a, product) : _mm_add_ps(a, product);
    const __m128 absMask = _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF));
    const __m128 zero = _mm_setzero_ps();
    const __m128 absValue = _mm_and_ps(value, absMask);
    const __m128 absProduct = _mm_and_ps(product, absMask);
    const __m128 productFinite = _mm_cmplt_ps(absProduct, _mm_set1_ps(std::numeric_limits<float>::max()));
    __m128 safe = _mm_and_ps(_mm_cmpge_ps(absValue, _mm_set1_ps(4.0f * std::numeric_limits<float>::min())),
                             _mm_cmplt_ps(absValue, _mm_set1_ps(0.5f * std::numeric_limits<float>::max())));
    safe = _mm_and_ps(safe, _mm_cmpgt_ps(absValue, _mm_mul_ps(absProduct, _mm_set1_ps(1.0f / 2097152.0f))));
    safe = _mm_and_ps(safe, _mm_and_ps(_mm_cmpge_ps(absProduct, _mm_set1_ps(std::numeric_limits<float>::min())), productFinite));
    // The range test alone passes nearly always: the two rarer cases are looked at only when it does not.
    if ((static_cast<uint32_t>(_mm_movemask_ps(safe)) & laneMask) == laneMask) [[likely]]
        return true;
    safe = _mm_or_ps(safe, _mm_or_ps(_mm_cmpeq_ps(s, zero), _mm_cmpeq_ps(t, zero)));
    safe = _mm_or_ps(safe, _mm_and_ps(_mm_cmpeq_ps(value, zero),
                                      _mm_and_ps(_mm_cmpge_ps(absProduct, _mm_set1_ps(0x1p-78f)), productFinite)));
    return (static_cast<uint32_t>(_mm_movemask_ps(safe)) & laneMask) == laneMask;
}
} // namespace vu1_lean
