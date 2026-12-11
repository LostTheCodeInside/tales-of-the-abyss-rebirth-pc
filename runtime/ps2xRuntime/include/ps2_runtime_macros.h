#ifndef PS2_RUNTIME_MACROS_H
#define PS2_RUNTIME_MACROS_H
#include <cstdint>
#include <cmath>
#include <cstring>
#include <bit>
#if defined(_MSC_VER)
#include <intrin.h>
#elif defined(USE_SSE2NEON)
#include "sse2neon.h"
#else
#include <immintrin.h> // For SSE/AVX intrinsics
#endif

#include "ps2_runtime.h"

static PS2_FORCEINLINE int32_t Ps2ExtractEpi32(__m128i v, int index)
{
    switch (index & 3)
    {
    case 0:
        return _mm_extract_epi32(v, 0);
    case 1:
        return _mm_extract_epi32(v, 1);
    case 2:
        return _mm_extract_epi32(v, 2);
    default:
        return _mm_extract_epi32(v, 3);
    }
}

static PS2_FORCEINLINE int64_t Ps2ExtractEpi64(__m128i v, int index)
{
    if ((index & 1) == 0)
    {
        return _mm_cvtsi128_si64(v);
    }
    else
    {
        return _mm_extract_epi64(v, 1);
    }
}

static inline uint32_t ps2_clz32(uint32_t x)
{
    return static_cast<uint32_t>(std::countl_zero(x));
}

static PS2_FORCEINLINE uint64_t Ps2HiLoToU64(uint64_t hi, uint64_t lo)
{
    return ((hi & 0xFFFFFFFFull) << 32) | (lo & 0xFFFFFFFFull);
}

static PS2_FORCEINLINE uint64_t Ps2SignExt32ToU64(uint32_t v)
{
    return (uint64_t)(int64_t)(int32_t)v;
}

// PLZCW: Count leading bits that match the sign bit, minus 1.
// For positive values: count leading zeros minus 1 (excludes sign bit).
// For negative values: count leading ones minus 1 (excludes sign bit).
// Special cases: 0x00000000 -> 31, 0xFFFFFFFF -> 31.
static inline uint32_t ps2_plzcw32(uint32_t x)
{
    if (x == 0 || x == 0xFFFFFFFF)
        return 31;
    if (x & 0x80000000u)
        x = ~x; // If sign bit set, invert to count leading ones as zeros
    return static_cast<uint32_t>(std::countl_zero(x)) - 1;
}

#define PS2_BLENDV_PS(a, b, mask) _mm_blendv_ps((a), (b), (mask))
#define PS2_MIN_EPI32(a, b) _mm_min_epi32((a), (b))
#define PS2_MAX_EPI32(a, b) _mm_max_epi32((a), (b))
#define PS2_SHUFFLE_EPI8(v, mask) _mm_shuffle_epi8((v), (mask))

#define PS2_EXTRACT_EPI32(v, i) Ps2ExtractEpi32((v), (i))
#define PS2_EXTRACT_EPI64(v, i) Ps2ExtractEpi64((v), (i))

#define PS2_EXTRACT_EPI32_0(v) Ps2ExtractEpi32((v), 0)
#define PS2_EXTRACT_EPI32_1(v) Ps2ExtractEpi32((v), 1)
#define PS2_EXTRACT_EPI32_2(v) Ps2ExtractEpi32((v), 2)
#define PS2_EXTRACT_EPI32_3(v) Ps2ExtractEpi32((v), 3)

#define PS2_EXTRACT_EPI64_0(v) Ps2ExtractEpi64((v), 0)
#define PS2_EXTRACT_EPI64_1(v) Ps2ExtractEpi64((v), 1)

// Basic MIPS arithmetic operations
#define ADD32(a, b) ((uint32_t)((a) + (b)))
#define ADD32_OV(rs, rt, result32, overflow)              \
    do                                                    \
    {                                                     \
        int32_t _a = (int32_t)(rs);                       \
        int32_t _b = (int32_t)(rt);                       \
        int32_t _r = _a + _b;                             \
        overflow = (((_a ^ _b) >= 0) && ((_a ^ _r) < 0)); \
        result32 = (uint32_t)_r;                          \
    } while (0);
#define SUB32(a, b) ((uint32_t)((a) - (b)))
#define SUB32_OV(rs, rt, result32, overflow)             \
    do                                                   \
    {                                                    \
        int32_t _a = (int32_t)(rs);                      \
        int32_t _b = (int32_t)(rt);                      \
        int32_t _r = _a - _b;                            \
        overflow = (((_a ^ _b) < 0) && ((_a ^ _r) < 0)); \
        result32 = (uint32_t)_r;                         \
    } while (0);
#define MUL32(a, b) ((uint32_t)((a) * (b)))
#define DIV32(a, b) ((uint32_t)((a) / (b)))
#define AND32(a, b) ((uint32_t)((a) & (b)))
#define OR32(a, b) ((uint32_t)((a) | (b)))
#define XOR32(a, b) ((uint32_t)((a) ^ (b)))
#define NOR32(a, b) ((uint32_t)(~((a) | (b))))
#define SLL32(a, b) ((uint32_t)((a) << (b)))
#define SRL32(a, b) ((uint32_t)((a) >> (b)))
#define SRA32(a, b) ((uint32_t)((int32_t)(a) >> (b)))
#define SLT32(a, b) ((uint32_t)((int32_t)(a) < (int32_t)(b) ? 1 : 0))
#define SLTU32(a, b) ((uint32_t)((a) < (b) ? 1 : 0))

// PS2-specific 128-bit MMI operations
#define PS2_PEXTLW(a, b) _mm_unpacklo_epi32((__m128i)(b), (__m128i)(a))
#define PS2_PEXTUW(a, b) _mm_unpackhi_epi32((__m128i)(b), (__m128i)(a))
#define PS2_PEXTLH(a, b) _mm_unpacklo_epi16((__m128i)(b), (__m128i)(a))
#define PS2_PEXTUH(a, b) _mm_unpackhi_epi16((__m128i)(b), (__m128i)(a))
#define PS2_PEXTLB(a, b) _mm_unpacklo_epi8((__m128i)(b), (__m128i)(a))
#define PS2_PEXTUB(a, b) _mm_unpackhi_epi8((__m128i)(b), (__m128i)(a))
#define PS2_PADDW(a, b) _mm_add_epi32((__m128i)(a), (__m128i)(b))
#define PS2_PSUBW(a, b) _mm_sub_epi32((__m128i)(a), (__m128i)(b))
#define PS2_PMAXW(a, b) PS2_MAX_EPI32((__m128i)(a), (__m128i)(b))
#define PS2_PMINW(a, b) PS2_MIN_EPI32((__m128i)(a), (__m128i)(b))
#define PS2_PADDH(a, b) _mm_add_epi16((__m128i)(a), (__m128i)(b))
#define PS2_PSUBH(a, b) _mm_sub_epi16((__m128i)(a), (__m128i)(b))
#define PS2_PMAXH(a, b) _mm_max_epi16((__m128i)(a), (__m128i)(b))
#define PS2_PMINH(a, b) _mm_min_epi16((__m128i)(a), (__m128i)(b))
#define PS2_PADDB(a, b) _mm_add_epi8((__m128i)(a), (__m128i)(b))
#define PS2_PSUBB(a, b) _mm_sub_epi8((__m128i)(a), (__m128i)(b))
#define PS2_PAND(a, b) _mm_and_si128((__m128i)(a), (__m128i)(b))
#define PS2_POR(a, b) _mm_or_si128((__m128i)(a), (__m128i)(b))
#define PS2_PXOR(a, b) _mm_xor_si128((__m128i)(a), (__m128i)(b))
#define PS2_PNOR(a, b) _mm_xor_si128(_mm_or_si128((__m128i)(a), (__m128i)(b)), _mm_set1_epi32(0xFFFFFFFF))

PS2_FORCEINLINE __m128 ps2VuClampVector(__m128 value)
{
    const __m128i bits = _mm_castps_si128(value);
    const __m128i exponentMask = _mm_set1_epi32(0x7F800000);
    const __m128i special = _mm_cmpeq_epi32(_mm_and_si128(bits, exponentMask), exponentMask);
    const __m128i saturated = _mm_or_si128(_mm_and_si128(bits, _mm_set1_epi32(static_cast<int>(0x80000000u))), _mm_set1_epi32(0x7F7FFFFF));
    return _mm_castsi128_ps(_mm_or_si128(_mm_and_si128(special, saturated), _mm_andnot_si128(special, bits)));
}

PS2_FORCEINLINE float ps2FpuClamp(float value)
{
    uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    if ((bits & 0x7F800000u) == 0x7F800000u)
    {
        bits = (bits & 0x80000000u) | 0x7F7FFFFFu;
        std::memcpy(&value, &bits, sizeof(value));
    }
    return value;
}

PS2_FORCEINLINE void ps2FpuAlignOperands(float &a, float &b)
{
    uint32_t ua;
    uint32_t ub;
    std::memcpy(&ua, &a, sizeof(ua));
    std::memcpy(&ub, &b, sizeof(ub));
    const int32_t diff = static_cast<int32_t>((ua >> 23) & 0xFFu) - static_cast<int32_t>((ub >> 23) & 0xFFu);
    if (diff >= 25)
        ub &= 0x80000000u;
    else if (diff > 0)
        ub &= 0xFFFFFFFFu << (diff - 1);
    else if (diff <= -25)
        ua &= 0x80000000u;
    else if (diff < 0)
        ua &= 0xFFFFFFFFu << (-diff - 1);
    std::memcpy(&a, &ua, sizeof(a));
    std::memcpy(&b, &ub, sizeof(b));
}

PS2_FORCEINLINE float ps2FpuAdd(float a, float b)
{
    ps2FpuAlignOperands(a, b);
    return ps2FpuClamp(a + b);
}

PS2_FORCEINLINE float ps2FpuSub(float a, float b)
{
    ps2FpuAlignOperands(a, b);
    return ps2FpuClamp(a - b);
}

inline float ps2SignedFloatMax(uint32_t signSource)
{
    const uint32_t bits = (signSource & 0x80000000u) | 0x7F7FFFFFu;
    float out;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

PS2_FORCEINLINE uint32_t ps2FloatBits(float value)
{
    uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

PS2_FORCEINLINE uint32_t ps2FpuCompareKey(float value)
{
    uint32_t bits = ps2FloatBits(value);
    if ((bits & 0x7F800000u) == 0u)
        bits = 0u;
    return (bits & 0x80000000u) != 0u ? ~bits : bits ^ 0x80000000u;
}

PS2_FORCEINLINE bool ps2FloatIsZero(float value)
{
    return (ps2FloatBits(value) & 0x7F800000u) == 0u;
}

constexpr uint32_t PS2_FCR31_I = 0x00020000u;
constexpr uint32_t PS2_FCR31_D = 0x00010000u;
constexpr uint32_t PS2_FCR31_SI = 0x00000040u;
constexpr uint32_t PS2_FCR31_SD = 0x00000020u;

// DIV.S and SQRT.S round to nearest while the rest of the EE FPU rounds toward zero. The rounding-mode switch and
// the operation are one asm statement: the compiler does not model the FP environment (no strictfp), so with
// separate _mm_setcsr calls it may schedule the divide or square root outside the nearest window, and the result
// then depends on how each call site happened to be scheduled. Only the mode bits change; FTZ/DAZ stay as they are.
#if (defined(__GNUC__) || defined(__clang__)) && (defined(__x86_64__) || defined(__i386__))
#if defined(__AVX__)
#define PS2_FPU_NEAREST_DIV "vdivss %[b], %[r], %[r]\n\t"
#define PS2_FPU_NEAREST_SQRT "vsqrtss %[r], %[r], %[r]\n\t"
#else
#define PS2_FPU_NEAREST_DIV "divss %[b], %[r]\n\t"
#define PS2_FPU_NEAREST_SQRT "sqrtss %[r], %[r]\n\t"
#endif

// The EE thread's MXCSR pair (RC = nearest, and its own RC), bound once by ps2FpuBindThreadCsr right after the
// thread sets round toward zero, so DIV.S/SQRT.S skip the stmxcsr. The pair stays valid because nothing on that
// thread changes MXCSR for good afterwards (the VU1 core puts its window back before it returns). Binding also sets
// the six sticky exception flags: nothing reads them, and once set they hold, so the EE MXCSR keeps a single value
// (the GS queue and the recordings emit an Mxcsr op on every change) instead of losing them at every divide. A thread
// that never binds (old == 0: a live MXCSR always has its exception masks set) reads the live MXCSR per op.
#define PS2_FPU_THREAD_CSR 1
struct Ps2FpuCsr
{
    uint32_t nearest;
    uint32_t old;
};
inline constinit thread_local Ps2FpuCsr ps2FpuThreadCsr{0u, 0u};

inline void ps2FpuBindThreadCsr()
{
    const uint32_t csr = _mm_getcsr() | 0x3Fu;
    _mm_setcsr(csr);
    ps2FpuThreadCsr = {csr & ~0x6000u, csr};
}

inline float ps2FpuDivideNearest(float dividend, float divisor)
{
    float result = dividend;
    const Ps2FpuCsr &bound = ps2FpuThreadCsr;
    if (__builtin_expect(bound.old != 0u, 1))
    {
        __asm__ volatile("ldmxcsr %[rn]\n\t" PS2_FPU_NEAREST_DIV "ldmxcsr %[old]"
                         : [r] "+x"(result)
                         : [b] "x"(divisor), [rn] "m"(bound.nearest), [old] "m"(bound.old));
        return result;
    }
    const uint32_t csr = _mm_getcsr();
    const uint32_t nearest = csr & ~0x6000u;
    __asm__ volatile("ldmxcsr %[rn]\n\t" PS2_FPU_NEAREST_DIV "ldmxcsr %[old]"
                     : [r] "+x"(result)
                     : [b] "x"(divisor), [rn] "m"(nearest), [old] "m"(csr));
    return result;
}

inline float ps2FpuSqrtNearest(float value)
{
    float result = value;
    const Ps2FpuCsr &bound = ps2FpuThreadCsr;
    if (__builtin_expect(bound.old != 0u, 1))
    {
        __asm__ volatile("ldmxcsr %[rn]\n\t" PS2_FPU_NEAREST_SQRT "ldmxcsr %[old]"
                         : [r] "+x"(result)
                         : [rn] "m"(bound.nearest), [old] "m"(bound.old));
        return result;
    }
    const uint32_t csr = _mm_getcsr();
    const uint32_t nearest = csr & ~0x6000u;
    __asm__ volatile("ldmxcsr %[rn]\n\t" PS2_FPU_NEAREST_SQRT "ldmxcsr %[old]"
                     : [r] "+x"(result)
                     : [rn] "m"(nearest), [old] "m"(csr));
    return result;
}

#undef PS2_FPU_NEAREST_DIV
#undef PS2_FPU_NEAREST_SQRT
#elif (defined(__GNUC__) || defined(__clang__)) && defined(__aarch64__)
inline void ps2FpuBindThreadCsr() {} // the arm64 helpers read FPCR per op (mrs is cheap; no sticky flags in FPCR)

// FPCR.RMode is bits 23:22 (00 = nearest); FZ (bit 24) and the rest stay as they are.
inline float ps2FpuDivideNearest(float dividend, float divisor)
{
    uint64_t fpcr;
    __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr));
    const uint64_t nearest = fpcr & ~(uint64_t{3} << 22);
    float result;
    __asm__ volatile("msr fpcr, %[rn]\n\tfdiv %s[r], %s[a], %s[b]\n\tmsr fpcr, %[old]"
                     : [r] "=w"(result)
                     : [a] "w"(dividend), [b] "w"(divisor), [rn] "r"(nearest), [old] "r"(fpcr));
    return result;
}

inline float ps2FpuSqrtNearest(float value)
{
    uint64_t fpcr;
    __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr));
    const uint64_t nearest = fpcr & ~(uint64_t{3} << 22);
    float result;
    __asm__ volatile("msr fpcr, %[rn]\n\tfsqrt %s[r], %s[a]\n\tmsr fpcr, %[old]"
                     : [r] "=w"(result)
                     : [a] "w"(value), [rn] "r"(nearest), [old] "r"(fpcr));
    return result;
}
#else
// MSVC (no x64 inline asm): the intrinsic form; the shipped builds are clang.
inline void ps2FpuBindThreadCsr() {}

inline float ps2FpuDivideNearest(float dividend, float divisor)
{
    const uint32_t csr = _mm_getcsr();
    _mm_setcsr(csr & ~0x6000u);
    const float result = _mm_cvtss_f32(_mm_div_ss(_mm_set_ss(dividend), _mm_set_ss(divisor)));
    _mm_setcsr(csr);
    return result;
}

inline float ps2FpuSqrtNearest(float value)
{
    const uint32_t csr = _mm_getcsr();
    _mm_setcsr(csr & ~0x6000u);
    const float result = _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(value)));
    _mm_setcsr(csr);
    return result;
}
#endif

inline float ps2FpuDivide(uint32_t &fcr31, float dividend, float divisor)
{
    if (ps2FloatIsZero(divisor))
    {
        if (ps2FloatIsZero(dividend))
            fcr31 |= PS2_FCR31_I | PS2_FCR31_SI;
        else
            fcr31 |= PS2_FCR31_D | PS2_FCR31_SD;
        return ps2SignedFloatMax(ps2FloatBits(dividend) ^ ps2FloatBits(divisor));
    }
    return ps2FpuClamp(ps2FpuDivideNearest(dividend, divisor));
}

inline float ps2FpuSqrt(uint32_t &fcr31, float value)
{
    if ((ps2FloatBits(value) & 0x80000000u) != 0u && !ps2FloatIsZero(value))
        fcr31 |= PS2_FCR31_I | PS2_FCR31_SI;
    return ps2FpuClamp(ps2FpuSqrtNearest(std::fabs(value)));
}

inline float ps2FpuRsqrt(uint32_t &fcr31, float numerator, float value)
{
    if (ps2FloatIsZero(value))
    {
        fcr31 |= PS2_FCR31_D | PS2_FCR31_SD;
        return ps2SignedFloatMax(ps2FloatBits(numerator) ^ ps2FloatBits(value));
    }
    if ((ps2FloatBits(value) & 0x80000000u) != 0u)
        fcr31 |= PS2_FCR31_I | PS2_FCR31_SI;
    return ps2FpuClamp(ps2FpuDivideNearest(numerator, ps2FpuSqrtNearest(std::fabs(value))));
}

inline int32_t ps2FpuConvertToWord(float value)
{
    const uint32_t bits = ps2FloatBits(value);
    if ((bits & 0x7F800000u) >= 0x4F000000u)
        return (bits & 0x80000000u) ? INT32_MIN : INT32_MAX;
    return static_cast<int32_t>(value);
}

constexpr uint16_t PS2_VU_STATUS_I = 0x0010u;
constexpr uint16_t PS2_VU_STATUS_D = 0x0020u;
constexpr uint16_t PS2_VU_STATUS_IS = 0x0400u;
constexpr uint16_t PS2_VU_STATUS_DS = 0x0800u;

inline float ps2VuDivide(uint16_t &status, float dividend, float divisor)
{
    status &= static_cast<uint16_t>(~(PS2_VU_STATUS_I | PS2_VU_STATUS_D));
    if (ps2FloatIsZero(divisor))
    {
        if (ps2FloatIsZero(dividend))
            status |= PS2_VU_STATUS_I | PS2_VU_STATUS_IS;
        else
            status |= PS2_VU_STATUS_D | PS2_VU_STATUS_DS;
        return ps2SignedFloatMax(ps2FloatBits(dividend) ^ ps2FloatBits(divisor));
    }
    return ps2FpuClamp(dividend / divisor);
}

inline float ps2VuSqrt(uint16_t &status, float value)
{
    status &= static_cast<uint16_t>(~(PS2_VU_STATUS_I | PS2_VU_STATUS_D));
    if ((ps2FloatBits(value) & 0x80000000u) != 0u && !ps2FloatIsZero(value))
        status |= PS2_VU_STATUS_I | PS2_VU_STATUS_IS;
    return ps2FpuClamp(std::sqrt(std::fabs(value)));
}

inline float ps2VuRsqrt(uint16_t &status, float numerator, float value)
{
    status &= static_cast<uint16_t>(~(PS2_VU_STATUS_I | PS2_VU_STATUS_D));
    if (ps2FloatIsZero(value))
    {
        if (ps2FloatIsZero(numerator))
            status |= PS2_VU_STATUS_I | PS2_VU_STATUS_IS;
        else
            status |= PS2_VU_STATUS_D | PS2_VU_STATUS_DS;
        return ps2SignedFloatMax(ps2FloatBits(numerator) ^ ps2FloatBits(value));
    }
    if ((ps2FloatBits(value) & 0x80000000u) != 0u)
        status |= PS2_VU_STATUS_I | PS2_VU_STATUS_IS;
    return ps2FpuClamp(numerator / std::sqrt(std::fabs(value)));
}

// PS2 VU (Vector Unit) operations
#define PS2_VADD(a, b) ps2VuClampVector(_mm_add_ps((__m128)(a), (__m128)(b)))
#define PS2_VSUB(a, b) ps2VuClampVector(_mm_sub_ps((__m128)(a), (__m128)(b)))
#define PS2_VMUL(a, b) ps2VuClampVector(_mm_mul_ps((__m128)(a), (__m128)(b)))
#define PS2_VDIV(a, b) _mm_div_ps((__m128)(a), (__m128)(b))
#define PS2_VMULQ(a, q) ps2VuClampVector(_mm_mul_ps((__m128)(a), _mm_set1_ps(q)))
#define PS2_VBLEND(a, b, mask) PS2_BLENDV_PS((__m128)(a), (__m128)(b), (__m128)(mask))

// Memory access helpers - Hybrid Fast/Slow Path
// Fast path: Direct RDRAM access (masked).
// Slow path: Full runtime->Load/Store

static PS2_FORCEINLINE bool Ps2FastRangeIsContiguous(uint32_t offset, uint32_t bytes)
{
    return offset <= (PS2_RAM_SIZE - bytes);
}

static PS2_FORCEINLINE uint8_t Ps2FastRead8(const uint8_t *rdram, uint32_t addr)
{
    return rdram[addr & PS2_RAM_MASK];
}

static PS2_FORCEINLINE uint16_t Ps2FastRead16(const uint8_t *rdram, uint32_t addr)
{
    const uint32_t offset = addr & PS2_RAM_MASK;
    if (!Ps2FastRangeIsContiguous(offset, sizeof(uint16_t)))
    {
        uint8_t wrapped[sizeof(uint16_t)];
        for (uint32_t i = 0; i < sizeof(uint16_t); ++i)
        {
            wrapped[i] = rdram[(offset + i) & PS2_RAM_MASK];
        }
        uint16_t value;
        std::memcpy(&value, wrapped, sizeof(value));
        return value;
    }

    uint16_t value;
    std::memcpy(&value, rdram + offset, sizeof(value));
    return value;
}

static PS2_FORCEINLINE uint32_t Ps2FastRead32(const uint8_t *rdram, uint32_t addr)
{
    const uint32_t offset = addr & PS2_RAM_MASK;
    if (!Ps2FastRangeIsContiguous(offset, sizeof(uint32_t)))
    {
        uint8_t wrapped[sizeof(uint32_t)];
        for (uint32_t i = 0; i < sizeof(uint32_t); ++i)
        {
            wrapped[i] = rdram[(offset + i) & PS2_RAM_MASK];
        }
        uint32_t value;
        std::memcpy(&value, wrapped, sizeof(value));
        return value;
    }

    uint32_t value;
    std::memcpy(&value, rdram + offset, sizeof(value));
    return value;
}

static PS2_FORCEINLINE uint64_t Ps2FastRead64(const uint8_t *rdram, uint32_t addr)
{
    const uint32_t offset = addr & PS2_RAM_MASK;
    if (!Ps2FastRangeIsContiguous(offset, sizeof(uint64_t)))
    {
        uint8_t wrapped[sizeof(uint64_t)];
        for (uint32_t i = 0; i < sizeof(uint64_t); ++i)
        {
            wrapped[i] = rdram[(offset + i) & PS2_RAM_MASK];
        }
        uint64_t value;
        std::memcpy(&value, wrapped, sizeof(value));
        return value;
    }

    uint64_t value;
    std::memcpy(&value, rdram + offset, sizeof(value));
    return value;
}

static PS2_FORCEINLINE __m128i Ps2FastRead128(const uint8_t *rdram, uint32_t addr)
{
    const uint32_t offset = addr & PS2_RAM_MASK & ~0xFu;
    if (!Ps2FastRangeIsContiguous(offset, sizeof(__m128i)))
    {
        alignas(16) uint8_t wrapped[sizeof(__m128i)];
        for (uint32_t i = 0; i < sizeof(__m128i); ++i)
        {
            wrapped[i] = rdram[(offset + i) & PS2_RAM_MASK];
        }
        __m128i value;
        std::memcpy(&value, wrapped, sizeof(value));
        return value;
    }

    __m128i value;
    std::memcpy(&value, rdram + offset, sizeof(value));
    return value;
}

static PS2_FORCEINLINE void Ps2FastWrite8(uint8_t *rdram, uint32_t addr, uint8_t value)
{
    rdram[addr & PS2_RAM_MASK] = value;
}

static PS2_FORCEINLINE void Ps2FastWrite16(uint8_t *rdram, uint32_t addr, uint16_t value)
{
    const uint32_t offset = addr & PS2_RAM_MASK;
    if (!Ps2FastRangeIsContiguous(offset, sizeof(uint16_t)))
    {
        uint8_t wrapped[sizeof(uint16_t)];
        std::memcpy(wrapped, &value, sizeof(value));
        for (uint32_t i = 0; i < sizeof(uint16_t); ++i)
        {
            rdram[(offset + i) & PS2_RAM_MASK] = wrapped[i];
        }
        return;
    }
    std::memcpy(rdram + offset, &value, sizeof(value));
}

static PS2_FORCEINLINE void Ps2FastWrite32(uint8_t *rdram, uint32_t addr, uint32_t value)
{
    const uint32_t offset = addr & PS2_RAM_MASK;
    if (!Ps2FastRangeIsContiguous(offset, sizeof(uint32_t)))
    {
        uint8_t wrapped[sizeof(uint32_t)];
        std::memcpy(wrapped, &value, sizeof(value));
        for (uint32_t i = 0; i < sizeof(uint32_t); ++i)
        {
            rdram[(offset + i) & PS2_RAM_MASK] = wrapped[i];
        }
        return;
    }
    std::memcpy(rdram + offset, &value, sizeof(value));
}

static PS2_FORCEINLINE void Ps2FastWrite64(uint8_t *rdram, uint32_t addr, uint64_t value)
{
    const uint32_t offset = addr & PS2_RAM_MASK;
    if (!Ps2FastRangeIsContiguous(offset, sizeof(uint64_t)))
    {
        uint8_t wrapped[sizeof(uint64_t)];
        std::memcpy(wrapped, &value, sizeof(value));
        for (uint32_t i = 0; i < sizeof(uint64_t); ++i)
        {
            rdram[(offset + i) & PS2_RAM_MASK] = wrapped[i];
        }
        return;
    }
    std::memcpy(rdram + offset, &value, sizeof(value));
}

static PS2_FORCEINLINE void Ps2FastWrite128(uint8_t *rdram, uint32_t addr, __m128i value)
{
    const uint32_t offset = addr & PS2_RAM_MASK & ~0xFu;
    if (!Ps2FastRangeIsContiguous(offset, sizeof(__m128i)))
    {
        alignas(16) uint8_t wrapped[sizeof(__m128i)];
        std::memcpy(wrapped, &value, sizeof(value));
        for (uint32_t i = 0; i < sizeof(__m128i); ++i)
        {
            rdram[(offset + i) & PS2_RAM_MASK] = wrapped[i];
        }
        return;
    }
    std::memcpy(rdram + offset, &value, sizeof(value));
}

#define FAST_READ8(addr) Ps2FastRead8(rdram, (uint32_t)(addr))
#define FAST_READ16(addr) Ps2FastRead16(rdram, (uint32_t)(addr))
#define FAST_READ32(addr) Ps2FastRead32(rdram, (uint32_t)(addr))
#define FAST_READ64(addr) Ps2FastRead64(rdram, (uint32_t)(addr))
#define FAST_READ128(addr) Ps2FastRead128(rdram, (uint32_t)(addr))

#define FAST_WRITE8(addr, val) Ps2FastWrite8(rdram, (uint32_t)(addr), (uint8_t)(val))
#define FAST_WRITE16(addr, val) Ps2FastWrite16(rdram, (uint32_t)(addr), (uint16_t)(val))
#define FAST_WRITE32(addr, val) Ps2FastWrite32(rdram, (uint32_t)(addr), (uint32_t)(val))
#define FAST_WRITE64(addr, val) Ps2FastWrite64(rdram, (uint32_t)(addr), (uint64_t)(val))
#define FAST_WRITE128(addr, val) Ps2FastWrite128(rdram, (uint32_t)(addr), (val))

#define READ8(addr) ([&]() -> uint8_t {                       \
    uint32_t _addr = (uint32_t)(addr);                        \
    return PS2Runtime::isSpecialAddress(_addr)                \
        ? runtime->Load8(rdram, ctx, _addr)                   \
        : FAST_READ8(_addr); }())

#define READ16(addr) ([&]() -> uint16_t {                     \
    uint32_t _addr = (uint32_t)(addr);                        \
    return PS2Runtime::isSpecialAddress(_addr)                \
        ? runtime->Load16(rdram, ctx, _addr)                  \
        : FAST_READ16(_addr); }())

#define READ32(addr) ([&]() -> uint32_t {                     \
    uint32_t _addr = (uint32_t)(addr);                        \
    return PS2Runtime::isSpecialAddress(_addr)                \
        ? runtime->Load32(rdram, ctx, _addr)                  \
        : FAST_READ32(_addr); }())

#define READ64(addr) ([&]() -> uint64_t {                     \
    uint32_t _addr = (uint32_t)(addr);                        \
    return PS2Runtime::isSpecialAddress(_addr)                \
        ? runtime->Load64(rdram, ctx, _addr)                  \
        : FAST_READ64(_addr); }())

#define READ128(addr) ([&]() -> __m128i {                     \
    uint32_t _addr = (uint32_t)(addr) & ~0xFu;                \
    return PS2Runtime::isSpecialAddress(_addr)                \
        ? runtime->Load128(rdram, ctx, _addr)                 \
        : FAST_READ128(_addr); }())

#define WRITE8(addr, val)                                                            \
    do                                                                               \
    {                                                                                \
        uint32_t _addr = (addr);                                                     \
        if (PS2Runtime::isSpecialAddress(_addr))                                     \
            runtime->Store8(rdram, ctx, _addr, (val));                               \
        else                                                                         \
        {                                                                            \
            ps2TraceGuestWrite(rdram, _addr, 1u, (uint8_t)(val), 0u, "WRITE8", ctx); \
            FAST_WRITE8(_addr, (val));                                               \
        }                                                                            \
    } while (0)

#define WRITE16(addr, val)                                                             \
    do                                                                                 \
    {                                                                                  \
        uint32_t _addr = (addr);                                                       \
        if (PS2Runtime::isSpecialAddress(_addr))                                       \
            runtime->Store16(rdram, ctx, _addr, (val));                                \
        else                                                                           \
        {                                                                              \
            ps2TraceGuestWrite(rdram, _addr, 2u, (uint16_t)(val), 0u, "WRITE16", ctx); \
            FAST_WRITE16(_addr, (val));                                                \
        }                                                                              \
    } while (0)

#define WRITE32(addr, val)                                                             \
    do                                                                                 \
    {                                                                                  \
        uint32_t _addr = (addr);                                                       \
        if (PS2Runtime::isSpecialAddress(_addr))                                       \
            runtime->Store32(rdram, ctx, _addr, (val));                                \
        else                                                                           \
        {                                                                              \
            ps2TraceGuestWrite(rdram, _addr, 4u, (uint32_t)(val), 0u, "WRITE32", ctx); \
            FAST_WRITE32(_addr, (val));                                                \
        }                                                                              \
    } while (0)

#define WRITE64(addr, val)                                                             \
    do                                                                                 \
    {                                                                                  \
        uint32_t _addr = (addr);                                                       \
        if (PS2Runtime::isSpecialAddress(_addr))                                       \
            runtime->Store64(rdram, ctx, _addr, (val));                                \
        else                                                                           \
        {                                                                              \
            ps2TraceGuestWrite(rdram, _addr, 8u, (uint64_t)(val), 0u, "WRITE64", ctx); \
            FAST_WRITE64(_addr, (val));                                                \
        }                                                                              \
    } while (0)

#define WRITE128(addr, val)                                                          \
    do                                                                               \
    {                                                                                \
        uint32_t _addr = (uint32_t)(addr) & ~0xFu;                                   \
        __m128i _value = (val);                                                      \
        if (PS2Runtime::isSpecialAddress(_addr))                                     \
            runtime->Store128(rdram, ctx, _addr, _value);                            \
        else                                                                         \
        {                                                                            \
            const uint64_t _lo = static_cast<uint64_t>(PS2_EXTRACT_EPI64_0(_value)); \
            const uint64_t _hi = static_cast<uint64_t>(PS2_EXTRACT_EPI64_1(_value)); \
            ps2TraceGuestWrite(rdram, _addr, 16u, _lo, _hi, "WRITE128", ctx);        \
            FAST_WRITE128(_addr, _value);                                            \
        }                                                                            \
    } while (0)

// ramfast-1210: the recompiler's ram_fast = "shadow" emits RAMFAST_READn / RAMFAST_WRITEn for every checked access
// through a register base, with its static class (1 SP, 2 GP, 3 FN, 4 BLK, 5 OTHER) and guest pc. Without
// PS2X_RAMFAST_SHADOW they are today's READn / WRITEn; with it each access is counted (ps2_ramfast_shadow.h) and then
// runs the same READn / WRITEn, so the result is unchanged.
#ifdef PS2X_RAMFAST_SHADOW
#include "ps2_ramfast_shadow.h"
#define RAMFAST_READ8(addr, cls, pc) READ8(ps2xRamfastPass((uint32_t)(addr), 1u, (cls), (pc)))
#define RAMFAST_READ16(addr, cls, pc) READ16(ps2xRamfastPass((uint32_t)(addr), 2u, (cls), (pc)))
#define RAMFAST_READ32(addr, cls, pc) READ32(ps2xRamfastPass((uint32_t)(addr), 4u, (cls), (pc)))
#define RAMFAST_READ64(addr, cls, pc) READ64(ps2xRamfastPass((uint32_t)(addr), 8u, (cls), (pc)))
#define RAMFAST_READ128(addr, cls, pc) READ128(ps2xRamfastPass((uint32_t)(addr), 16u, (cls), (pc)))
#define RAMFAST_WRITE8(addr, val, cls, pc) WRITE8(ps2xRamfastPass((uint32_t)(addr), 1u, (cls), (pc)), val)
#define RAMFAST_WRITE16(addr, val, cls, pc) WRITE16(ps2xRamfastPass((uint32_t)(addr), 2u, (cls), (pc)), val)
#define RAMFAST_WRITE32(addr, val, cls, pc) WRITE32(ps2xRamfastPass((uint32_t)(addr), 4u, (cls), (pc)), val)
#define RAMFAST_WRITE64(addr, val, cls, pc) WRITE64(ps2xRamfastPass((uint32_t)(addr), 8u, (cls), (pc)), val)
#define RAMFAST_WRITE128(addr, val, cls, pc) WRITE128(ps2xRamfastPass((uint32_t)(addr), 16u, (cls), (pc)), val)
#else
#define RAMFAST_READ8(addr, cls, pc) READ8(addr)
#define RAMFAST_READ16(addr, cls, pc) READ16(addr)
#define RAMFAST_READ32(addr, cls, pc) READ32(addr)
#define RAMFAST_READ64(addr, cls, pc) READ64(addr)
#define RAMFAST_READ128(addr, cls, pc) READ128(addr)

#define RAMFAST_WRITE8(addr, val, cls, pc) WRITE8(addr, val)
#define RAMFAST_WRITE16(addr, val, cls, pc) WRITE16(addr, val)
#define RAMFAST_WRITE32(addr, val, cls, pc) WRITE32(addr, val)
#define RAMFAST_WRITE64(addr, val, cls, pc) WRITE64(addr, val)
#define RAMFAST_WRITE128(addr, val, cls, pc) WRITE128(addr, val)
#endif

// ramfast-1210 stage 2: the recompiler's ram_fast = "fast". Its output uses the forms below; they exist only with the
// compile define PS2X_RAMFAST_FAST, so fast output built without it fails to compile instead of running unchecked
// code without the run-time checks (the scheduler's in EeScheduler.cpp needs the define too).
//
// Ps2RamfastRangeIsPlainRam(lo, span): true when every address lo .. lo + span (span < 0x10000000, no 32-bit wrap)
// lies in one of four regions that Ps2IsSpecialAddress never flags:
//   [0x00000000, 0x10000000)  addr < PS2_IO_BASE: its first test answers "not special"
//   [0x20000000, 0x40000000)  uncached mirror: below kseg0 so physical = addr; BIOS ends at 0x20000000 and the
//                             scratchpad / IO / GS / VU ranges lie below 0x20000000 or at 0x70000000
//   [0x80000000, 0x90000000)  kseg0: physical = addr & 0x1FFFFFFF in [0, 0x10000000), below every special range
//   [0xA0000000, 0xB0000000)  kseg1: same physical range
// Each test is "lo - base < size - span", i.e. lo >= base and lo + span < base + size, so the whole range is inside
// the region and cannot wrap (base + size <= 2^32). All region bounds are multiples of 16.
//
// Equivalence (B1 guard, FunctionEmitter::emit): the guard calls it per FN base register r with lo = r + minOffset
// and span = maxEnd - minOffset over the FN accesses the checked copy emitted (maxEnd = offset + size - 1). An access
// computes a = r + offset (mod 2^32) with minOffset <= offset, offset + size - 1 <= maxEnd, so a = lo + (offset -
// minOffset) without wrap and a .. a + size - 1 lie in the region. The address today's READn / WRITEn tests is a, or
// a rounded down to 4 / 8 / 16 bytes (LWL-type, LDL-type, 128-bit); the region starts on a multiple of 16, so it is
// in the region too and Ps2IsSpecialAddress says "not special": today's code takes FAST_READn / FAST_WRITEn = mask
// with PS2_RAM_MASK + a wrap branch for an offset past PS2_RAM_SIZE - size. The unchecked form below is the same mask
// without that branch. An aligned access never takes it (a naturally aligned access ends at or before the 32 MB end),
// so the result is the same byte for byte; a misaligned 2 / 4 / 8-byte access straddling the 32 MB end (a hardware
// address error on the R5900; stage 1 counted none) reads / writes the 16-byte pad behind rdram (PS2Memory::
// initialize) instead of wrapping to address 0 (open risk F6).
#ifdef PS2X_RAMFAST_FAST
#include <atomic>
#include <cstdio>
#include <cstdlib>

static PS2_FORCEINLINE bool Ps2RamfastRangeIsPlainRam(uint32_t lo, uint32_t span)
{
    if (span >= 0x10000000u) // outside the precondition: never "plain RAM" (the tests below would underflow)
        return false;
    return lo < 0x10000000u - span || (lo - 0x20000000u) < 0x20000000u - span ||
           (lo - 0x80000000u) < 0x10000000u - span || (lo - 0xA0000000u) < 0x10000000u - span;
}

// Option A ($sp / $gp bases, offsets -0x8000 .. 0x7FFF, size <= 16): the value written by a writer site (any write
// that is not addi/addiu/daddi/daddiu of the register to itself) or set by the runtime (EeScheduler dispatch) must
// have [v - margin, v + margin + 15] inside one plain-RAM region. The margin is the offset reach (0x8000) plus 224 KB
// of constant adjusts (stack frames) after the last check: a stack that grows or shrinks more than that between two
// real writes of $sp is outside what this build proves. Real values: stacks 0x0004xxxx-0x0007xxxx (callback stacks)
// and 0x01FxXXXX, gp 0x0053D58C.
// Open risk F5: the margin is an assumption from the measured stacks, not proven for every path.
#define RAMFAST_BASE_MARGIN 0x40000u
static PS2_FORCEINLINE bool Ps2RamfastBaseIsPlainRam(uint32_t value)
{
    return Ps2RamfastRangeIsPlainRam(value - RAMFAST_BASE_MARGIN, 2u * RAMFAST_BASE_MARGIN + 15u);
}

#if defined(_MSC_VER)
#define PS2_RAMFAST_COLD __declspec(noinline)
#else
#define PS2_RAMFAST_COLD __attribute__((noinline, cold))
#endif
// A failed check: say where and stop (never continue with an unchecked base that may point at MMIO / scratchpad).
[[noreturn]] PS2_RAMFAST_COLD inline void ps2xRamfastBadBase(uint32_t value, unsigned reg, uint32_t pc, const char *where)
{
    std::fprintf(stderr,
                 "[ramfast] FATAL: %s set $%s = 0x%08X at guest pc 0x%08X; ram_fast=\"fast\" reads $sp/$gp-relative "
                 "memory unchecked and needs [value-0x%X, value+0x%X] in one plain-RAM region (0x0-0x0FFFFFFF, "
                 "0x20000000-0x3FFFFFFF, kseg0/kseg1 RAM). Stopping.\n",
                 where, reg == 29u ? "sp" : reg == 28u ? "gp" : "?", value, pc, RAMFAST_BASE_MARGIN,
                 RAMFAST_BASE_MARGIN + 15u);
    std::fflush(stderr);
    std::abort();
}

// Writer site check, emitted by the recompiler right after the instruction (in generated code: ctx in scope).
#define RAMFAST_CHECK_BASE(reg, pc)                                                     \
    do                                                                                  \
    {                                                                                   \
        const uint32_t _rfv = GPR_U32(ctx, reg);                                        \
        if (!Ps2RamfastBaseIsPlainRam(_rfv)) [[unlikely]]                               \
            ps2xRamfastBadBase(_rfv, (reg), (pc), "guest code");                        \
    } while (0)

// Zero windows: a pc range in which $sp or $gp may hold 0 because the recompiler proved no recompiled access, call
// or jump out uses it there (crt0 sub_00100008 zeroes both, and the boot context starts it with $gp = 0). The
// generated file registers each one (RAMFAST_ZERO_WINDOW, a static initializer); the dispatch and syscall checks
// accept a zero value only at a pc inside a window of that register, anything else is FATAL. The table is
// constant-initialized, filled during static initialization (one thread) and only read afterwards.
struct Ps2RamfastZeroWindow
{
    uint32_t reg, lo, hi;
};
inline constexpr unsigned kPs2RamfastMaxZeroWindows = 64u;
inline Ps2RamfastZeroWindow g_ps2xRamfastZeroWindows[kPs2RamfastMaxZeroWindows] = {};
inline unsigned g_ps2xRamfastZeroWindowCount = 0u;
inline bool ps2xRamfastAddZeroWindow(uint32_t reg, uint32_t lo, uint32_t hi)
{
    if (g_ps2xRamfastZeroWindowCount >= kPs2RamfastMaxZeroWindows)
    {
        std::fprintf(stderr, "[ramfast] FATAL: more than %u zero windows registered (table full)\n",
                     kPs2RamfastMaxZeroWindows);
        std::abort();
    }
    g_ps2xRamfastZeroWindows[g_ps2xRamfastZeroWindowCount++] = {reg, lo, hi};
    return true;
}
#define PS2_RAMFAST_CAT2(a, b) a##b
#define PS2_RAMFAST_CAT(a, b) PS2_RAMFAST_CAT2(a, b)
#define RAMFAST_ZERO_WINDOW(reg, lo, hi) \
    static const bool PS2_RAMFAST_CAT(s_ps2xRamfastZeroWindow_, __COUNTER__) = ps2xRamfastAddZeroWindow((reg), (lo), (hi))

// A zero base found by a run-time check: tolerated (and reported, the first 16 per run) only inside a registered
// window of that register, else FATAL like any other bad value.
PS2_RAMFAST_COLD inline void ps2xRamfastZeroBase(unsigned reg, uint32_t pc, const char *where)
{
    bool allowed = false;
    for (unsigned i = 0; i < g_ps2xRamfastZeroWindowCount && i < kPs2RamfastMaxZeroWindows; ++i)
    {
        const Ps2RamfastZeroWindow &w = g_ps2xRamfastZeroWindows[i];
        if (w.reg == reg && pc >= w.lo && pc <= w.hi)
            allowed = true;
    }
    if (!allowed)
        ps2xRamfastBadBase(0u, reg, pc, where);
    static std::atomic<unsigned> s_reported{0};
    if (s_reported.fetch_add(1u, std::memory_order_relaxed) < 16u)
    {
        std::fprintf(stderr, "[ramfast] note: %s with $%s = 0 at guest pc 0x%08X (inside its proven zero window)\n",
                     where, reg == 29u ? "sp" : "gp", pc);
        std::fflush(stderr);
    }
}

// The runtime's check of $sp and $gp in a context it is about to run guest code with or return to: before every
// EE scheduler dispatch (thread start, invocations, callbacks, a loaded save state) and after every syscall
// (PS2Runtime::handleSyscall: SetupThread & co. write $gp / $sp into the live context and the generated code
// continues inline).
static PS2_FORCEINLINE void ps2xRamfastCheckContext(const R5900Context &c, const char *where)
{
    const uint32_t sp = static_cast<uint32_t>(PS2_EXTRACT_EPI32_0(c.r[29]));
    const uint32_t gp = static_cast<uint32_t>(PS2_EXTRACT_EPI32_0(c.r[28]));
    if (!Ps2RamfastBaseIsPlainRam(sp)) [[unlikely]]
    {
        if (sp == 0u)
            ps2xRamfastZeroBase(29u, c.pc, where);
        else
            ps2xRamfastBadBase(sp, 29u, c.pc, where);
    }
    if (!Ps2RamfastBaseIsPlainRam(gp)) [[unlikely]]
    {
        if (gp == 0u)
            ps2xRamfastZeroBase(28u, c.pc, where);
        else
            ps2xRamfastBadBase(gp, 28u, c.pc, where);
    }
}

// Unchecked access: the mask of today's fast path (FAST_READn / FAST_WRITEn) without the wrap branch; 128-bit drops
// the low 4 bits like READ128 / WRITE128. ps2TraceGuestWrite (a no-op) is left out.
static PS2_FORCEINLINE uint8_t Ps2RamfastRead8(const uint8_t *rdram, uint32_t addr) { return rdram[addr & PS2_RAM_MASK]; }
#define PS2_RAMFAST_RAW_READ(bits, type)                                                  \
    static PS2_FORCEINLINE type Ps2RamfastRead##bits(const uint8_t *rdram, uint32_t addr) \
    {                                                                                     \
        type value;                                                                       \
        std::memcpy(&value, rdram + (addr & PS2_RAM_MASK), sizeof(value));                \
        return value;                                                                     \
    }
PS2_RAMFAST_RAW_READ(16, uint16_t)
PS2_RAMFAST_RAW_READ(32, uint32_t)
PS2_RAMFAST_RAW_READ(64, uint64_t)
#undef PS2_RAMFAST_RAW_READ
static PS2_FORCEINLINE __m128i Ps2RamfastRead128(const uint8_t *rdram, uint32_t addr)
{
    __m128i value;
    std::memcpy(&value, rdram + (addr & PS2_RAM_MASK & ~0xFu), sizeof(value));
    return value;
}
static PS2_FORCEINLINE void Ps2RamfastWrite8(uint8_t *rdram, uint32_t addr, uint8_t value) { rdram[addr & PS2_RAM_MASK] = value; }
#define PS2_RAMFAST_RAW_WRITE(bits, type)                                                            \
    static PS2_FORCEINLINE void Ps2RamfastWrite##bits(uint8_t *rdram, uint32_t addr, type value)     \
    {                                                                                                \
        std::memcpy(rdram + (addr & PS2_RAM_MASK), &value, sizeof(value));                           \
    }
PS2_RAMFAST_RAW_WRITE(16, uint16_t)
PS2_RAMFAST_RAW_WRITE(32, uint32_t)
PS2_RAMFAST_RAW_WRITE(64, uint64_t)
#undef PS2_RAMFAST_RAW_WRITE
static PS2_FORCEINLINE void Ps2RamfastWrite128(uint8_t *rdram, uint32_t addr, __m128i value)
{
    std::memcpy(rdram + (addr & PS2_RAM_MASK & ~0xFu), &value, sizeof(value));
}

// "U": option A ($sp / $gp). "F": option B1 (FN access inside the guarded fast copy). Same code, two names so the
// generated text shows which proof covers an access.
#define RAMFAST_UREAD8(addr) Ps2RamfastRead8(rdram, (uint32_t)(addr))
#define RAMFAST_UREAD16(addr) Ps2RamfastRead16(rdram, (uint32_t)(addr))
#define RAMFAST_UREAD32(addr) Ps2RamfastRead32(rdram, (uint32_t)(addr))
#define RAMFAST_UREAD64(addr) Ps2RamfastRead64(rdram, (uint32_t)(addr))
#define RAMFAST_UREAD128(addr) Ps2RamfastRead128(rdram, (uint32_t)(addr))
#define RAMFAST_UWRITE8(addr, val) Ps2RamfastWrite8(rdram, (uint32_t)(addr), (uint8_t)(val))
#define RAMFAST_UWRITE16(addr, val) Ps2RamfastWrite16(rdram, (uint32_t)(addr), (uint16_t)(val))
#define RAMFAST_UWRITE32(addr, val) Ps2RamfastWrite32(rdram, (uint32_t)(addr), (uint32_t)(val))
#define RAMFAST_UWRITE64(addr, val) Ps2RamfastWrite64(rdram, (uint32_t)(addr), (uint64_t)(val))
#define RAMFAST_UWRITE128(addr, val) Ps2RamfastWrite128(rdram, (uint32_t)(addr), (val))
#define RAMFAST_FREAD8(addr) RAMFAST_UREAD8(addr)
#define RAMFAST_FREAD16(addr) RAMFAST_UREAD16(addr)
#define RAMFAST_FREAD32(addr) RAMFAST_UREAD32(addr)
#define RAMFAST_FREAD64(addr) RAMFAST_UREAD64(addr)
#define RAMFAST_FREAD128(addr) RAMFAST_UREAD128(addr)
#define RAMFAST_FWRITE8(addr, val) RAMFAST_UWRITE8(addr, val)
#define RAMFAST_FWRITE16(addr, val) RAMFAST_UWRITE16(addr, val)
#define RAMFAST_FWRITE32(addr, val) RAMFAST_UWRITE32(addr, val)
#define RAMFAST_FWRITE64(addr, val) RAMFAST_UWRITE64(addr, val)
#define RAMFAST_FWRITE128(addr, val) RAMFAST_UWRITE128(addr, val)
#endif // PS2X_RAMFAST_FAST

// Packed Compare Greater Than (PCGT)
#define PS2_PCGTW(a, b) _mm_cmpgt_epi32((__m128i)(a), (__m128i)(b))
#define PS2_PCGTH(a, b) _mm_cmpgt_epi16((__m128i)(a), (__m128i)(b))
#define PS2_PCGTB(a, b) _mm_cmpgt_epi8((__m128i)(a), (__m128i)(b))

// Packed Add with Signed Saturation Word (PADDSW)
inline __m128i ps2_paddsw(__m128i a, __m128i b)
{

    __m128i sum = _mm_add_epi32(a, b);
    // Check for over/underflow. Clamp to either INT32_MIN/INT32_MAX.
    __m128i overflow = _mm_and_si128(_mm_xor_si128(a, sum),
                                     _mm_xor_si128(b, sum));
    // Extract input sign.
    overflow = _mm_srai_epi32(overflow, 31);
    __m128i input_sign = _mm_srai_epi32(a, 31);
    // Select saturation value based on overflow sign.
    #if defined(__SSE4_1__)
    __m128i sat = _mm_blendv_epi8(
        _mm_set1_epi32(INT32_MAX),
        _mm_set1_epi32(INT32_MIN),
        input_sign);
    return _mm_blendv_epi8(sum, sat, overflow);
    #else
    __m128i sat = _mm_or_si128(_mm_and_si128(input_sign, _mm_set1_epi32(INT32_MIN)),
                               _mm_andnot_si128(input_sign, _mm_set1_epi32(INT32_MAX)));
    return _mm_or_si128(_mm_and_si128(overflow, sat),
                        _mm_andnot_si128(overflow, sum));
    #endif
}
#define PS2_PADDSW(a, b) ps2_paddsw((__m128i)(a), (__m128i)(b))

// Packed Subtract with Signed Saturation Word (PSUBSW)
inline __m128i ps2_psubsw(__m128i a, __m128i b)
{
    __m128i diff = _mm_sub_epi32(a, b);
    // Check for over/underflow. Clamp to either INT32_MIN/INT32_MAX.
    __m128i overflow = _mm_and_si128(_mm_xor_si128(a, b),
                                     _mm_xor_si128(a, diff));
    // Extract input sign.
    overflow = _mm_srai_epi32(overflow, 31);
    __m128i input_sign = _mm_srai_epi32(a, 31);
    // Select saturation value based on overflow sign.
    #if defined(__SSE4_1__)
    __m128i sat = _mm_blendv_epi8(
        _mm_set1_epi32(INT32_MAX),
        _mm_set1_epi32(INT32_MIN),
        input_sign);
    return _mm_blendv_epi8(diff, sat, overflow);
    #else
    __m128i sat = _mm_or_si128(_mm_and_si128(input_sign, _mm_set1_epi32(INT32_MIN)),
                               _mm_andnot_si128(input_sign, _mm_set1_epi32(INT32_MAX)));
    return _mm_or_si128(_mm_and_si128(overflow, sat),
                        _mm_andnot_si128(overflow, diff));
    #endif

}
#define PS2_PSUBSW(a, b) ps2_psubsw((__m128i)(a), (__m128i)(b))

// Packed Compare Equal (PCEQ)
#define PS2_PCEQW(a, b) _mm_cmpeq_epi32((__m128i)(a), (__m128i)(b))
#define PS2_PCEQH(a, b) _mm_cmpeq_epi16((__m128i)(a), (__m128i)(b))
#define PS2_PCEQB(a, b) _mm_cmpeq_epi8((__m128i)(a), (__m128i)(b))

// Packed Absolute (PABS)
// |x| with the EE's clamp: 0x80000000 -> 0x7FFFFFFF (PABSH: 0x8000 -> 0x7FFF); the operand is rt
#define PS2_PABSW(a) _mm_sub_epi32(_mm_abs_epi32((__m128i)(a)), _mm_srli_epi32(_mm_abs_epi32((__m128i)(a)), 31))
#define PS2_PABSH(a) _mm_sub_epi16(_mm_abs_epi16((__m128i)(a)), _mm_srli_epi16(_mm_abs_epi16((__m128i)(a)), 15))
#define PS2_PABSB(a) _mm_abs_epi8((__m128i)(a))

// Packed Pack (PPAC) - Packs larger elements into smaller ones
inline __m128i ps2_paddu32(__m128i a, __m128i b)
{
    __m128i sum = _mm_add_epi32(a, b);
    __m128i overflow = _mm_cmpgt_epi32(_mm_xor_si128(a, _mm_set1_epi32(INT32_MIN)),
                                       _mm_xor_si128(sum, _mm_set1_epi32(INT32_MIN)));
    return _mm_or_si128(sum, overflow); // overflow lanes become all-1s
}
inline __m128i ps2_psubu32(__m128i a, __m128i b)
{
    __m128i diff = _mm_sub_epi32(a, b);
    // Underflow if a < b (unsigned). Clamp to 0.
    __m128i underflow = _mm_cmpgt_epi32(_mm_xor_si128(b, _mm_set1_epi32(INT32_MIN)),
                                        _mm_xor_si128(a, _mm_set1_epi32(INT32_MIN)));
    return _mm_andnot_si128(underflow, diff); // underflow lanes become 0
}

inline __m128i ps2_ppacw(__m128i rs, __m128i rt)
{
    // rs = [rs3 rs2 rs1 rs0], rt = [rt3 rt2 rt1 rt0]
    return _mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(rt), _mm_castsi128_ps(rs), _MM_SHUFFLE(2, 0, 2, 0)));
}
#define PS2_PPACW(a, b) ps2_ppacw((__m128i)(a), (__m128i)(b))

inline __m128i ps2_ppach(__m128i rs, __m128i rt)
{
    const __m128i mask = _mm_setr_epi8(
        0, 1, 4, 5, 8, 9, 12, 13,  // from rt: halfwords 0,2,4,6
        0, 1, 4, 5, 8, 9, 12, 13); // from rs: halfwords 0,2,4,6
    __m128i lo = _mm_shuffle_epi8(rt, mask);
    __m128i hi = _mm_shuffle_epi8(rs, mask);
    return _mm_unpacklo_epi64(lo, hi);
}
#define PS2_PPACH(a, b) ps2_ppach((__m128i)(a), (__m128i)(b))

inline __m128i ps2_ppacb(__m128i rs, __m128i rt)
{
    const __m128i mask = _mm_setr_epi8(
        0, 2, 4, 6, 8, 10, 12, 14,  // from rt: bytes 0,2,4,6,8,10,12,14
        0, 2, 4, 6, 8, 10, 12, 14); // from rs
    __m128i lo = _mm_shuffle_epi8(rt, mask);
    __m128i hi = _mm_shuffle_epi8(rs, mask);
    return _mm_unpacklo_epi64(lo, hi);
}
#define PS2_PPACB(a, b) ps2_ppacb((__m128i)(a), (__m128i)(b))

// Packed Interleave (PINT), (rs, rt) as in the instruction. PINTH: rd = {rt.h0, rs.h4, rt.h1, rs.h5, rt.h2, rs.h6, rt.h3, rs.h7};
// PINTEH: rd = {rt.h0, rs.h0, rt.h2, rs.h2, rt.h4, rs.h4, rt.h6, rs.h6} (checked against PCSX2's interpreter, mmi_oracle.sh).
#define PS2_PINTH(rs, rt) _mm_unpacklo_epi16((__m128i)(rt), _mm_srli_si128((__m128i)(rs), 8))
#define PS2_PINTEH(rs, rt) _mm_or_si128(_mm_and_si128((__m128i)(rt), _mm_set1_epi32(0xFFFF)), _mm_slli_epi32((__m128i)(rs), 16))

// Packed Multiply-Add (PMADD)
#define PS2_PMADDW(a, b) _mm_add_epi32(_mm_mullo_epi32(_mm_shuffle_epi32((__m128i)(a), _MM_SHUFFLE(1, 0, 3, 2)), _mm_shuffle_epi32((__m128i)(b), _MM_SHUFFLE(1, 0, 3, 2))), _mm_mullo_epi32(_mm_shuffle_epi32((__m128i)(a), _MM_SHUFFLE(3, 2, 1, 0)), _mm_shuffle_epi32((__m128i)(b), _MM_SHUFFLE(3, 2, 1, 0))))

// Packed Variable Shifts (rs, rt): words 0 and 2 only; rt.w0 / rt.w2 shifted by rs.w0 / rs.w2 & 31, each result sign-extended
// to the 64-bit half of rd (EE Core manual, PCSX2).
inline __m128i ps2_pshiftvw(__m128i rs, __m128i rt, int kind)
{
    alignas(16) uint32_t s[4], t[4];
    _mm_store_si128((__m128i *)s, rs);
    _mm_store_si128((__m128i *)t, rt);
    int64_t out[2];
    for (int i = 0; i < 2; i++)
    {
        const uint32_t n = s[2 * i] & 0x1F, v = t[2 * i];
        out[i] = kind == 0 ? (int64_t)(int32_t)(v << n) : kind == 1 ? (int64_t)(int32_t)(v >> n) : (int64_t)((int32_t)v >> n);
    }
    return _mm_set_epi64x(out[1], out[0]);
}
#define PS2_PSLLVW(rs, rt) ps2_pshiftvw((__m128i)(rs), (__m128i)(rt), 0)
#define PS2_PSRLVW(rs, rt) ps2_pshiftvw((__m128i)(rs), (__m128i)(rt), 1)
#define PS2_PSRAVW(rs, rt) ps2_pshiftvw((__m128i)(rs), (__m128i)(rt), 2)

// PMFHL: rd from the 128-bit LO and HI registers, LO = lo (bits 63:0) and lo1 (127:64), HI likewise, as the R5900
// manual and PCSX2 define them. .LW takes the low word of each 64-bit half: {LO.w0, HI.w0, LO.w2, HI.w2}, which is
// how MWCC reads a 64-bit multu product ((HI << 32) | LO); the old macros put whole 64-bit halves in instead, so
// every soft-float double multiply went wrong.
inline int64_t ps2_pmfhl_slw(uint64_t hi, uint64_t lo)
{
    const int64_t value = static_cast<int64_t>((static_cast<uint64_t>(static_cast<uint32_t>(hi)) << 32) |
                                               static_cast<uint32_t>(lo));
    return value > INT32_MAX ? INT32_MAX : (value < INT32_MIN ? INT32_MIN : value);
}

inline int64_t ps2_pmfhl_lh(uint64_t hi, uint64_t lo)
{
    return static_cast<int64_t>((lo & 0xFFFFull) | (((lo >> 32) & 0xFFFFull) << 16) | ((hi & 0xFFFFull) << 32) |
                                (((hi >> 32) & 0xFFFFull) << 48));
}

#define PS2_PMFHL_LW(ctx) _mm_set_epi32(static_cast<int32_t>((ctx)->hi1), static_cast<int32_t>((ctx)->lo1), \
                                        static_cast<int32_t>((ctx)->hi), static_cast<int32_t>((ctx)->lo))
#define PS2_PMFHL_UW(ctx) _mm_set_epi32(static_cast<int32_t>((ctx)->hi1 >> 32), static_cast<int32_t>((ctx)->lo1 >> 32), \
                                        static_cast<int32_t>((ctx)->hi >> 32), static_cast<int32_t>((ctx)->lo >> 32))
#define PS2_PMFHL_SLW(ctx) _mm_set_epi64x(ps2_pmfhl_slw((ctx)->hi1, (ctx)->lo1), ps2_pmfhl_slw((ctx)->hi, (ctx)->lo))
#define PS2_PMFHL_LH(ctx) _mm_set_epi64x(ps2_pmfhl_lh((ctx)->hi1, (ctx)->lo1), ps2_pmfhl_lh((ctx)->hi, (ctx)->lo))
// .SH saturates each word to a halfword: {LO.w0, LO.w1, HI.w0, HI.w1, LO.w2, LO.w3, HI.w2, HI.w3}.
#define PS2_PMFHL_SH(ctx) _mm_packs_epi32(_mm_set_epi64x(static_cast<int64_t>((ctx)->hi), static_cast<int64_t>((ctx)->lo)), \
                                          _mm_set_epi64x(static_cast<int64_t>((ctx)->hi1), static_cast<int64_t>((ctx)->lo1)))

// FPU (COP1) operations
#define FPU_SET_ACC(ctx, res) (ctx->f_acc = res)
#define FPU_ADD_S(a, b) ps2FpuAdd((float)(a), (float)(b))
#define FPU_SUB_S(a, b) ps2FpuSub((float)(a), (float)(b))
#define FPU_MUL_S(a, b) ps2FpuClamp((float)(a) * (float)(b))
#define FPU_DIV_S(a, b) ps2FpuClamp((float)(a) / (float)(b))
#define FPU_SQRT_S(a) ps2FpuClamp(std::sqrt(std::fabs((float)(a))))
#define FPU_ABS_S(a) fabsf((float)(a))
#define FPU_MOV_S(a) ((float)(a))
#define FPU_NEG_S(a) (-(float)(a))
#define FPU_ROUND_L_S(a) ((int64_t)roundf((float)(a)))
#define FPU_TRUNC_L_S(a) ((int64_t)(float)(a))
#define FPU_CEIL_L_S(a) ((int64_t)ceilf((float)(a)))
#define FPU_FLOOR_L_S(a) ((int64_t)floorf((float)(a)))
#define FPU_ROUND_W_S(a) ((int32_t)nearbyintf((float)(a)))
#define FPU_TRUNC_W_S(a) ((int32_t)(float)(a))
#define FPU_CEIL_W_S(a) ((int32_t)ceilf((float)(a)))
#define FPU_FLOOR_W_S(a) ((int32_t)floorf((float)(a)))
#define FPU_CVT_S_W(a) ((float)(int32_t)(a))
#define FPU_CVT_S_L(a) ((float)(int64_t)(a))
#define FPU_CVT_W_S(a) ps2FpuConvertToWord((float)(a))
#define FPU_CVT_L_S(a) ((int64_t)(float)(a))
#define FPU_C_F_S(a, b) (0)
#define FPU_C_UN_S(a, b) (0)
#define FPU_C_EQ_S(a, b) (ps2FpuCompareKey((float)(a)) == ps2FpuCompareKey((float)(b)))
#define FPU_C_UEQ_S(a, b) FPU_C_EQ_S(a, b)
#define FPU_C_OLT_S(a, b) (ps2FpuCompareKey((float)(a)) < ps2FpuCompareKey((float)(b)))
#define FPU_C_ULT_S(a, b) FPU_C_OLT_S(a, b)
#define FPU_C_OLE_S(a, b) (ps2FpuCompareKey((float)(a)) <= ps2FpuCompareKey((float)(b)))
#define FPU_C_ULE_S(a, b) FPU_C_OLE_S(a, b)
#define FPU_C_SF_S(a, b) (0)
#define FPU_C_NGLE_S(a, b) (0)
#define FPU_C_SEQ_S(a, b) FPU_C_EQ_S(a, b)
#define FPU_C_NGL_S(a, b) FPU_C_EQ_S(a, b)
#define FPU_C_LT_S(a, b) FPU_C_OLT_S(a, b)
#define FPU_C_NGE_S(a, b) FPU_C_OLT_S(a, b)
#define FPU_C_LE_S(a, b) FPU_C_OLE_S(a, b)
#define FPU_C_NGT_S(a, b) FPU_C_OLE_S(a, b)

// QFSRV: Quadword Funnel Shift Right Variable
// Concatenates rs || rt (256 bits) and right-shifts by SA bits, taking lower 128 bits.
inline __m128i ps2_qfsrv(__m128i rs, __m128i rt, uint32_t sa)
{
    if (sa == 0)
        return rt;
    if (sa >= 128)
    {
        if (sa >= 256)
            return _mm_setzero_si128();
        uint32_t shift = sa - 128;
        if (shift == 0)
            return rs;
        // Shift rs right by (sa-128) bits
        uint32_t byteShift = shift / 8;
        uint32_t bitShift = shift % 8;
        // Byte shift rs right
        alignas(16) uint8_t buf[16] = {};
        alignas(16) uint8_t src[16];
        _mm_store_si128((__m128i *)src, rs);
        for (uint32_t i = 0; i + byteShift < 16; i++)
            buf[i] = src[i + byteShift];
        __m128i result = _mm_load_si128((__m128i *)buf);
        if (bitShift > 0)
            result = _mm_or_si128(_mm_srli_epi64(result, bitShift),
                                  _mm_slli_epi64(_mm_bsrli_si128(result, 8), 64 - bitShift));
        return result;
    }
    // sa is 1..127: result = (rs || rt) >> sa, lower 128 bits
    uint32_t byteShift = sa / 8;
    uint32_t bitShift = sa % 8;
    alignas(16) uint8_t combined[32];
    _mm_store_si128((__m128i *)(combined), rt);      // low 128 bits
    _mm_store_si128((__m128i *)(combined + 16), rs); // high 128 bits
    // Shift right by byteShift bytes
    alignas(16) uint8_t shifted[16];
    for (uint32_t i = 0; i < 16; i++)
        shifted[i] = (i + byteShift < 32) ? combined[i + byteShift] : 0;
    __m128i result = _mm_load_si128((__m128i *)shifted);
    if (bitShift > 0)
    {
        uint8_t extra = (byteShift + 16 < 32) ? combined[byteShift + 16] : 0;
        __m128i hi_byte = _mm_insert_epi8(_mm_setzero_si128(), extra, 15);
        alignas(16) uint8_t src32[32];
        for (uint32_t i = 0; i < 32; i++)
            src32[i] = combined[i];
        uint64_t lo0, lo1, hi0, hi1;
        std::memcpy(&lo0, src32, 8);
        std::memcpy(&lo1, src32 + 8, 8);
        std::memcpy(&hi0, src32 + 16, 8);
        std::memcpy(&hi1, src32 + 24, 8);
        // 256-bit right shift by sa bits
        uint64_t r0, r1;
        if (sa < 64)
        {
            r0 = (lo0 >> sa) | (lo1 << (64 - sa));
            r1 = (lo1 >> sa) | (hi0 << (64 - sa));
        }
        else if (sa < 128)
        {
            uint32_t s = sa - 64;
            if (s == 0)
            {
                r0 = lo1;
                r1 = hi0;
            }
            else
            {
                r0 = (lo1 >> s) | (hi0 << (64 - s));
                r1 = (hi0 >> s) | (hi1 << (64 - s));
            }
        }
        else
        {
            r0 = 0;
            r1 = 0; // handled above
        }
        result = _mm_set_epi64x((long long)r1, (long long)r0);
    }
    return result;
}
#define PS2_QFSRV(rs, rt, sa) ps2_qfsrv((__m128i)(rs), (__m128i)(rt), (uint32_t)(sa))
#define PS2_PCPYLD(rs, rt) _mm_unpacklo_epi64(rt, rs)
// EE Core manual / PCSX2 MMI.cpp: PEXEH h0<->h2 in each doubleword; PEXEW w0<->w2; PROT3W rotates w0..w2 left (w3 kept).
#define PS2_PEXEH(rs) _mm_shufflelo_epi16(_mm_shufflehi_epi16(rs, _MM_SHUFFLE(3, 0, 1, 2)), _MM_SHUFFLE(3, 0, 1, 2))
#define PS2_PEXEW(rs) _mm_shuffle_epi32(rs, _MM_SHUFFLE(3, 0, 1, 2))
#define PS2_PROT3W(rs) _mm_shuffle_epi32(rs, _MM_SHUFFLE(3, 0, 2, 1))

// Additional VU0 operations
#define PS2_VSQRT(x) sqrtf(x)
#define PS2_VRSQRT(x) (1.0f / sqrtf(x))

#define GPR_U32(ctx_ptr, reg_idx) ((reg_idx == 0) ? 0U : static_cast<uint32_t>(PS2_EXTRACT_EPI32_0(ctx_ptr->r[reg_idx])))
#define GPR_S32(ctx_ptr, reg_idx) ((reg_idx == 0) ? 0 : PS2_EXTRACT_EPI32_0(ctx_ptr->r[reg_idx]))
#define GPR_U64(ctx_ptr, reg_idx) ((reg_idx == 0) ? 0ULL : static_cast<uint64_t>(PS2_EXTRACT_EPI64_0(ctx_ptr->r[reg_idx])))
#define GPR_S64(ctx_ptr, reg_idx) ((reg_idx == 0) ? 0LL : PS2_EXTRACT_EPI64_0(ctx_ptr->r[reg_idx]))
#define GPR_VEC(ctx_ptr, reg_idx) ((reg_idx == 0) ? _mm_setzero_si128() : ctx_ptr->r[reg_idx])

static PS2_FORCEINLINE void Ps2SetGprScalar64(R5900Context *ctx, int reg, int64_t value)
{
    if (reg != 0)
    {
        std::memcpy(&ctx->r[reg], &value, sizeof(value));
    }
}

static PS2_FORCEINLINE void Ps2SetGprLow64(R5900Context *ctx, int reg, __m128i new_low)
{
    if (reg != 0)
    {
        ctx->r[reg] = _mm_castpd_si128(_mm_move_sd(_mm_castsi128_pd(ctx->r[reg]), _mm_castsi128_pd(new_low)));
    }
}

#define SET_GPR_U32(ctx_ptr, reg_idx, val)                                \
    do                                                                    \
    {                                                                     \
        if ((reg_idx) != 0)                                               \
        {                                                                 \
            Ps2SetGprScalar64(ctx_ptr, reg_idx, (int64_t)(int32_t)(val)); \
        }                                                                 \
    } while (0)


#define SET_GPR_ZE32(ctx_ptr, reg_idx, val)                               \
    do                                                                    \
    {                                                                     \
        if ((reg_idx) != 0)                                               \
        {                                                                 \
            Ps2SetGprScalar64(ctx_ptr, reg_idx, (int64_t)(uint32_t)(val)); \
        }                                                                 \
    } while (0)

#define SET_GPR_S32(ctx_ptr, reg_idx, val)                                \
    do                                                                    \
    {                                                                     \
        if ((reg_idx) != 0)                                               \
        {                                                                 \
            Ps2SetGprScalar64(ctx_ptr, reg_idx, (int64_t)(int32_t)(val)); \
        }                                                                 \
    } while (0)

#define SET_GPR_U64(ctx_ptr, reg_idx, val)                       \
    do                                                           \
    {                                                            \
        if ((reg_idx) != 0)                                      \
        {                                                        \
            Ps2SetGprScalar64(ctx_ptr, reg_idx, (int64_t)(val)); \
        }                                                        \
    } while (0)

#define SET_GPR_S64(ctx_ptr, reg_idx, val) SET_GPR_U64(ctx_ptr, reg_idx, val)

#define SET_GPR_VEC(ctx_ptr, reg_idx, val) \
    do                                     \
    {                                      \
        if (reg_idx != 0)                  \
            ctx_ptr->r[reg_idx] = (val);   \
    } while (0)

#endif // PS2_RUNTIME_MACROS_H
