// arm64 only (included by vu1_native.cpp when not x86): the 256-bit AVX/AVX2 intrinsics that file uses, emulated as
// two 128-bit halves on top of sse2neon. On arm64 cpuHasAvx2() is false, so nativeAvx2() never selects these paths;
// the emulation exists so the file compiles unchanged, and each operation keeps the x86 lane semantics in case a
// path is forced on for a comparison run.
#pragma once

#if !defined(__aarch64__) && !defined(_M_ARM64)
#error "toa_avx2_neon.h is for arm64 builds only"
#endif

#include "sse2neon.h"

#include <cstdint>

struct toa_m256
{
    __m128 lo, hi;
};
struct toa_m256i
{
    __m128i lo, hi;
};
typedef toa_m256 __m256;
typedef toa_m256i __m256i;

#ifndef _CMP_EQ_OQ
#define _CMP_EQ_OQ 0x00
#define _CMP_LT_OS 0x01
#define _CMP_GE_OS 0x0D
#define _CMP_GT_OS 0x0E
#endif

#define TOA_M256_INLINE static inline __attribute__((always_inline))

TOA_M256_INLINE __m256 toa_m256_make(__m128 lo, __m128 hi)
{
    __m256 r;
    r.lo = lo;
    r.hi = hi;
    return r;
}
TOA_M256_INLINE __m256i toa_m256i_make(__m128i lo, __m128i hi)
{
    __m256i r;
    r.lo = lo;
    r.hi = hi;
    return r;
}

#define TOA_M256_BINARY_PS(name, op)                                                                                  \
    TOA_M256_INLINE __m256 name(__m256 a, __m256 b) { return toa_m256_make(op(a.lo, b.lo), op(a.hi, b.hi)); }
#define TOA_M256_BINARY_SI(name, op)                                                                                  \
    TOA_M256_INLINE __m256i name(__m256i a, __m256i b) { return toa_m256i_make(op(a.lo, b.lo), op(a.hi, b.hi)); }

TOA_M256_BINARY_PS(_mm256_add_ps, _mm_add_ps)
TOA_M256_BINARY_PS(_mm256_mul_ps, _mm_mul_ps)
TOA_M256_BINARY_PS(_mm256_min_ps, _mm_min_ps)
TOA_M256_BINARY_PS(_mm256_and_ps, _mm_and_ps)
TOA_M256_BINARY_PS(_mm256_or_ps, _mm_or_ps)
TOA_M256_BINARY_PS(_mm256_andnot_ps, _mm_andnot_ps)
TOA_M256_BINARY_SI(_mm256_and_si256, _mm_and_si128)
TOA_M256_BINARY_SI(_mm256_or_si256, _mm_or_si128)
TOA_M256_BINARY_SI(_mm256_andnot_si256, _mm_andnot_si128)
TOA_M256_BINARY_SI(_mm256_cmpeq_epi32, _mm_cmpeq_epi32)

#undef TOA_M256_BINARY_PS
#undef TOA_M256_BINARY_SI

// Only the predicates vu1_native.cpp uses. EQ_OQ is false on NaN; LT/GE/GT_OS are the ordered compares, false on
// NaN, as _mm_cmplt/_mm_cmpge/_mm_cmpgt are.
TOA_M256_INLINE __m128 toa_cmp_ps_half(__m128 a, __m128 b, int predicate)
{
    switch (predicate)
    {
    case _CMP_EQ_OQ:
        return _mm_cmpeq_ps(a, b);
    case _CMP_LT_OS:
        return _mm_cmplt_ps(a, b);
    case _CMP_GE_OS:
        return _mm_cmpge_ps(a, b);
    case _CMP_GT_OS:
        return _mm_cmpgt_ps(a, b);
    default:
        __builtin_trap();
    }
}
TOA_M256_INLINE __m256 _mm256_cmp_ps(__m256 a, __m256 b, int predicate)
{
    return toa_m256_make(toa_cmp_ps_half(a.lo, b.lo, predicate), toa_cmp_ps_half(a.hi, b.hi, predicate));
}

TOA_M256_INLINE __m256 _mm256_set1_ps(float v) { return toa_m256_make(_mm_set1_ps(v), _mm_set1_ps(v)); }
TOA_M256_INLINE __m256i _mm256_set1_epi32(int v) { return toa_m256i_make(_mm_set1_epi32(v), _mm_set1_epi32(v)); }
TOA_M256_INLINE __m256i _mm256_setr_epi32(int e0, int e1, int e2, int e3, int e4, int e5, int e6, int e7)
{
    return toa_m256i_make(_mm_setr_epi32(e0, e1, e2, e3), _mm_setr_epi32(e4, e5, e6, e7));
}
TOA_M256_INLINE __m256 _mm256_setzero_ps() { return toa_m256_make(_mm_setzero_ps(), _mm_setzero_ps()); }
TOA_M256_INLINE __m256i _mm256_setzero_si256() { return toa_m256i_make(_mm_setzero_si128(), _mm_setzero_si128()); }

// The upper half of a 128->256 cast is undefined on x86; zero here.
TOA_M256_INLINE __m256 _mm256_castps128_ps256(__m128 a) { return toa_m256_make(a, _mm_setzero_ps()); }
TOA_M256_INLINE __m128 _mm256_castps256_ps128(__m256 a) { return a.lo; }
TOA_M256_INLINE __m256i _mm256_castps_si256(__m256 a)
{
    return toa_m256i_make(_mm_castps_si128(a.lo), _mm_castps_si128(a.hi));
}
TOA_M256_INLINE __m256 _mm256_castsi256_ps(__m256i a)
{
    return toa_m256_make(_mm_castsi128_ps(a.lo), _mm_castsi128_ps(a.hi));
}
TOA_M256_INLINE __m256 _mm256_cvtepi32_ps(__m256i a) { return toa_m256_make(_mm_cvtepi32_ps(a.lo), _mm_cvtepi32_ps(a.hi)); }

TOA_M256_INLINE __m256 _mm256_insertf128_ps(__m256 a, __m128 b, int lane)
{
    return lane & 1 ? toa_m256_make(a.lo, b) : toa_m256_make(b, a.hi);
}
TOA_M256_INLINE __m128 _mm256_extractf128_ps(__m256 a, int lane) { return lane & 1 ? a.hi : a.lo; }

TOA_M256_INLINE __m256 _mm256_load_ps(const float *p) { return toa_m256_make(_mm_loadu_ps(p), _mm_loadu_ps(p + 4)); }
TOA_M256_INLINE void _mm256_storeu_ps(float *p, __m256 a)
{
    _mm_storeu_ps(p, a.lo);
    _mm_storeu_ps(p + 4, a.hi);
}
TOA_M256_INLINE __m256i _mm256_loadu_si256(const __m256i *p)
{
    const __m128i *q = reinterpret_cast<const __m128i *>(p);
    return toa_m256i_make(_mm_loadu_si128(q), _mm_loadu_si128(q + 1));
}
TOA_M256_INLINE void _mm256_store_si256(__m256i *p, __m256i a)
{
    __m128i *q = reinterpret_cast<__m128i *>(p);
    _mm_storeu_si128(q, a.lo);
    _mm_storeu_si128(q + 1, a.hi);
}

TOA_M256_INLINE int _mm256_movemask_ps(__m256 a) { return _mm_movemask_ps(a.lo) | (_mm_movemask_ps(a.hi) << 4); }

TOA_M256_INLINE __m256i _mm256_srai_epi32(__m256i a, int count)
{
    return toa_m256i_make(_mm_srai_epi32(a.lo, count), _mm_srai_epi32(a.hi, count));
}
TOA_M256_INLINE __m256i _mm256_slli_epi32(__m256i a, int count)
{
    return toa_m256i_make(_mm_slli_epi32(a.lo, count), _mm_slli_epi32(a.hi, count));
}

TOA_M256_INLINE void _mm256_zeroupper() {}

// Immediate-operand forms stay macros: the 128-bit shuffles and blends need a constant. _mm256_permute_ps applies the
// same 4-lane control to each half; _mm256_blend_ps takes bits 0-3 for the low half, 4-7 for the high half.
#define _mm256_permute_ps(a, imm)                                                                                     \
    toa_m256_make(_mm_shuffle_ps((a).lo, (a).lo, (imm)), _mm_shuffle_ps((a).hi, (a).hi, (imm)))
#define _mm256_blend_ps(a, b, imm)                                                                                    \
    toa_m256_make(_mm_blend_ps((a).lo, (b).lo, (imm) & 0xF), _mm_blend_ps((a).hi, (b).hi, ((imm) >> 4) & 0xF))
