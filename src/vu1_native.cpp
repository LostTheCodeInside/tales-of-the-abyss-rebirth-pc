// Native versions of hot VU1 microprogram routines of Tales of the Abyss (docs/findings/006-vu1-renderer.md).
// vu1_recomp enters them from the block table of every captured image that holds the routine's exact code; each one
// runs (part of) the routine or returns Fallback, and then the compiled block runs it. PS2X_VU1_NATIVE=0 turns them
// off, PS2X_VU1_NATIVE_VERIFY=1 compares them with the compiled code, PS2X_VU1_NATIVE_LOG=1 counts what they take.
// Some loops also have an AVX2 path, on by default where the CPU and the OS support AVX2: the skinning loop and the
// strip pre-pass (two vertices at a time), and straight from memory the vertex unpack loop (a vertex per operation)
// and the lighting's ambient and final colour loops (two vertices). PS2X_VU1_NATIVE_AVX2=0 keeps the SSE paths,
// =verify runs the first two beside the SSE path and reports where they differ.
//
// They do the work of the microcode in the same order with the compiled code's own operations (FMAC, FTOI, DIV,
// stores, XGKICK), so the results are bit for bit the same, but without its per-instruction pipeline model: the
// register and flag values that later code reads are written back where they hand over, and the cycle count is the
// number of instruction pairs run.
#include "ps2_vu1_impl.inl"
#include "vu1_lean_fmac.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <type_traits>
#if defined(__aarch64__) || defined(_M_ARM64)
// arm64 (macOS): SSE through sse2neon, the 256-bit types emulated; cpuHasAvx2() is false, so the AVX2 paths never run.
#include "toa_avx2_neon.h"
#define TOA_TARGET_AVX2
#define TOA_NO_X86_CPUID 1
#elif defined(__clang__) || defined(__GNUC__)
#include <immintrin.h>
#include <cpuid.h>
// The AVX2 paths are compiled per function (the file stays -msse4.1) and entered only after cpuHasAvx2().
#define TOA_TARGET_AVX2 __attribute__((target("avx2")))
#else
#include <immintrin.h>
#include <intrin.h>
#define TOA_TARGET_AVX2
#endif

// The helper lambdas are forced inline: MSVC does not inline them in functions this large, and every FMAC was a call.
#if defined(__clang__)
#define TOA_INLINE_LAMBDA __attribute__((always_inline))
#else
#define TOA_INLINE_LAMBDA [[msvc::forceinline]]
#endif

namespace
{
    constexpr uint64_t kStripClipKey = 0x5354524950434C50ull; // "STRIPCLP": the key in vu1_recomp's kNativeRoutines
    constexpr uint64_t kTransformKey = 0x58464F524D50524Aull; // "XFORMPRJ"
    constexpr uint64_t kLightingKey = 0x4C49474854494E47ull;  // "LIGHTING"
    constexpr uint64_t kStripPrepassKey = 0x5354524950505245ull; // "STRIPPRE"
    constexpr uint64_t kSkinKey = 0x534B494E4C4F4F50ull;         // "SKINLOOP"
    constexpr uint64_t kStripAdcKey = 0x5354524950414443ull;     // "STRIPADC"
    constexpr uint64_t kStripOutKey = 0x53545249504F5554ull;     // "STRIPOUT"
    constexpr uint64_t kUnpackKey = 0x554E5041434B4E4Dull;       // "UNPACKNM"
    constexpr uint64_t kCharPrepassKey = 0x4348415250524550ull;  // "CHARPREP"
    constexpr uint64_t kTexTransformKey = 0x54455858464F524Dull; // "TEXXFORM"
    constexpr uint64_t kClipBufferKey = 0x434C495042554652ull;   // "CLIPBUFR"
    constexpr uint64_t kProjDualKey = 0x50524F4A4455414Cull;     // "PROJDUAL"
    constexpr uint64_t kPreProjKey = 0x50524550524F4A54ull;      // "PREPROJT"

    bool nativeLog();

    // PS2X_VU1_NATIVE_LOG=1 for the routines that keep the FMAC flags: runs taken and left to the compiled code.
    struct RoutineCounters
    {
        const char *name;
        std::atomic<uint64_t> calls{0u};
        std::atomic<uint64_t> fallbacks{0u};
    };

    void countRoutine(RoutineCounters &c, bool taken)
    {
        if (!nativeLog())
            return;
        if (taken)
            c.calls.fetch_add(1u, std::memory_order_relaxed);
        else
            c.fallbacks.fetch_add(1u, std::memory_order_relaxed);
        const uint64_t total = c.calls.load() + c.fallbacks.load();
        if (nativeLog() && (total % 20000u == 0u || (total & (total - 1u)) == 0u))
            std::fprintf(stderr, "[vu1-native] %s: %llu runs taken, %llu left to the compiled code\n", c.name,
                         static_cast<unsigned long long>(c.calls.load()), static_cast<unsigned long long>(c.fallbacks.load()));
    }

    bool nativeLog()
    {
        static const bool log = []
        {
            const char *value = std::getenv("PS2X_VU1_NATIVE_LOG");
            return value && *value && *value != '0';
        }();
        return log;
    }

    struct NativeCounters
    {
        std::atomic<uint64_t> calls{0u};
        std::atomic<uint64_t> triangles{0u};
        std::atomic<uint64_t> handedOver{0u};
        std::atomic<uint64_t> rejected{0u};
        std::atomic<uint64_t> packets{0u};
        std::atomic<uint64_t> edges{0u};         // x/y clipper edges with PS2X_VU1_NATIVE_EDGESKIP on
        std::atomic<uint64_t> edgesDeferred{0u}; // of them, without the two FMACs
        std::atomic<uint64_t> edgesNoDiv{0u};    // without the division
        std::atomic<uint64_t> edgesFilled{0u};   // deferred FMACs done at a hand-over
    };

    NativeCounters &stripCounters()
    {
        static NativeCounters counters;
        return counters;
    }

    void reportStripCounters()
    {
        if (!nativeLog())
            return;
        NativeCounters &c = stripCounters();
        if (c.calls.load() % 20000u == 0u)
            std::fprintf(stderr,
                         "[vu1-native] strip+clip: %llu calls, %llu triangles drawn and %llu rejected natively, %llu to the clipper, "
                         "%llu packets\n",
                         static_cast<unsigned long long>(c.calls.load()), static_cast<unsigned long long>(c.triangles.load()),
                         static_cast<unsigned long long>(c.rejected.load()), static_cast<unsigned long long>(c.handedOver.load()),
                         static_cast<unsigned long long>(c.packets.load()));
        if (c.calls.load() % 20000u == 0u && c.edges.load() != 0u)
            std::fprintf(stderr,
                         "[vu1-native] strip+clip edge skip: %llu x/y edges, %llu without the two FMACs (%llu filled in at a "
                         "hand-over), %llu without the division\n",
                         static_cast<unsigned long long>(c.edges.load()), static_cast<unsigned long long>(c.edgesDeferred.load()),
                         static_cast<unsigned long long>(c.edgesFilled.load()), static_cast<unsigned long long>(c.edgesNoDiv.load()));
    }

    // What the lighting routine did, for PS2X_VU1_NATIVE_LOG: commands by kind, and the point lights' vertices.
    struct LightCounters
    {
        std::atomic<uint64_t> calls{0u};
        std::atomic<uint64_t> ambient{0u};
        std::atomic<uint64_t> directional{0u};
        std::atomic<uint64_t> point{0u};
        std::atomic<uint64_t> pointVertices{0u};
        std::atomic<uint64_t> handedOver{0u};
    };

    void reportLightCounters(uint32_t ambient, uint32_t directional, uint32_t point, uint32_t pointVertices, uint32_t handedOver)
    {
        if (!nativeLog())
            return;
        static LightCounters c;
        c.ambient += ambient;
        c.directional += directional;
        c.point += point;
        c.pointVertices += pointVertices;
        c.handedOver += handedOver;
        if (++c.calls % 20000u == 0u)
            std::fprintf(stderr,
                         "[vu1-native] lighting: %llu calls, %llu ambient, %llu directional and %llu point lights (%llu vertices), "
                         "%llu commands to the compiled code\n",
                         static_cast<unsigned long long>(c.calls.load()), static_cast<unsigned long long>(c.ambient.load()),
                         static_cast<unsigned long long>(c.directional.load()), static_cast<unsigned long long>(c.point.load()),
                         static_cast<unsigned long long>(c.pointVertices.load()), static_cast<unsigned long long>(c.handedOver.load()));
    }

    // The VU's CLIP judgement of one vertex (VU1InterpreterAccess::clipOp): six bits, +x -x +y -y +z -z.
    uint32_t clipBits(__m128 fs, __m128 ft)
    {
        const uint32_t wBits = static_cast<uint32_t>(_mm_extract_ps(ft, 3));
        const int32_t limit = (wBits & 0x7F800000u) != 0u ? static_cast<int32_t>(wBits & 0x7FFFFFFFu) : 0x007FFFFF;
        const __m128i bits = _mm_castps_si128(fs);
        const __m128i bounds = _mm_set1_epi32(limit);
        const uint32_t positive = static_cast<uint32_t>(_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpgt_epi32(bits, bounds)))) & 7u;
        const uint32_t negative = static_cast<uint32_t>(_mm_movemask_ps(_mm_castsi128_ps(
                                      _mm_cmpgt_epi32(_mm_xor_si128(bits, _mm_set1_epi32(static_cast<int32_t>(0x80000000u))), bounds)))) &
                                  7u;
        return (positive & 1u) | ((positive & 2u) << 1u) | ((positive & 4u) << 2u) | ((negative & 1u) << 1u) |
               ((negative & 2u) << 2u) | ((negative & 4u) << 3u);
    }

    int32_t i16(int32_t value)
    {
        return static_cast<int16_t>(value);
    }

    // Debugging: PS2X_VU1_NATIVE_ENTRIES=<mask> enters only at 0x1520 (1), 0x15A0 (2), 0x1E40 (4), the transform (8),
    // the lighting (16), the strip pre-pass (32), the character renderer's strip output (64), the strip output with
    // smaller packets (128), the skinning loop (256), the strip output with the ADC bit from CLIP (512), the strip output
    // without clipping (1024), the vertex unpack loop (2048), the character renderer's pre-pass (4096), the
    // clip-to-buffer routine at 0x1510 (32768) and at 0x15B8 (65536), the projected strip at 0x2778 (131072) and the
    // clipper's pre-pass at 0x1390 (262144): the default mask is 0x7DFFF (v1bf, 2026-11-18: the skinned lighting,
    // 16384, added); off by default: the textured transform (8192);
    // PS2X_VU1_NATIVE_TRACE=<calls> prints the first calls (entry, exit, registers).
    uint32_t enabledEntries()
    {
        static const uint32_t mask = []
        {
            const char *value = std::getenv("PS2X_VU1_NATIVE_ENTRIES");
            return value && *value ? static_cast<uint32_t>(std::strtoul(value, nullptr, 0)) : 0x7DFFFu;
        }();
        return mask;
    }

    // The strip+clip, transform, lighting, strip pre-pass and skinning routines do their ADD, SUB, MUL (and MADD/MSUB
    // where safe) as the plain SSE operations (src/vu1_lean_fmac.h, see fastBlock<kStripClipKey, 0u>): the same values,
    // without the range checks. On by default; PS2X_VU1_NATIVE_LEAN=0 keeps the compiled code's exact FMAC for every one (A/B checks).
    bool leanClip()
    {
        static const bool lean = []
        {
            const char *value = std::getenv("PS2X_VU1_NATIVE_LEAN");
            return value && *value ? *value != '0' : true;
        }();
        return lean;
    }

#if defined(TOA_NO_X86_CPUID)
#elif defined(__clang__) || defined(__GNUC__)
    __attribute__((target("xsave"))) uint64_t readXcr0()
    {
        return _xgetbv(0u);
    }
#else
    uint64_t readXcr0()
    {
        return _xgetbv(0u);
    }
#endif

    // AVX2 usable: the CPU has it and the OS saves the YMM state (CPUID 7.0 EBX bit 5, OSXSAVE + AVX, XCR0 bits 1-2).
    bool cpuHasAvx2()
    {
        static const bool has = []
        {
#if defined(TOA_NO_X86_CPUID)
            return false;
#else
            uint32_t eax = 0u, ebx = 0u, ecx = 0u, edx = 0u;
#endif
#if defined(TOA_NO_X86_CPUID)
#elif defined(__clang__) || defined(__GNUC__)
            if (__get_cpuid_max(0u, nullptr) < 7u)
                return false;
            __cpuid_count(1u, 0u, eax, ebx, ecx, edx);
            if ((ecx & 0x18000000u) != 0x18000000u) // OSXSAVE, AVX
                return false;
            if ((readXcr0() & 6u) != 6u) // after the OSXSAVE test: XGETBV exists
                return false;
            __cpuid_count(7u, 0u, eax, ebx, ecx, edx);
            return (ebx & 0x20u) != 0u;
#else
            int regs[4];
            __cpuid(regs, 0);
            if (regs[0] < 7)
                return false;
            __cpuidex(regs, 1, 0);
            if ((static_cast<uint32_t>(regs[2]) & 0x18000000u) != 0x18000000u)
                return false;
            if ((readXcr0() & 6u) != 6u)
                return false;
            __cpuidex(regs, 7, 0);
            (void)eax, (void)ebx, (void)ecx, (void)edx;
            return (static_cast<uint32_t>(regs[1]) & 0x20u) != 0u;
#endif
        }();
        return has;
    }

    // PS2X_VU1_NATIVE_AVX2: the routines' 256-bit paths (the skinning loop, the strip pre-pass, the vertex unpack
    // loop, the lighting's ambient and final loops). Default (unset, 1): the AVX2 path where the CPU and the OS have
    // AVX2, else the SSE path; 0 = the SSE path; verify = the skinning loop and the strip pre-pass run both and
    // report differences on stderr, keeping the SSE path's result (the other loops stay on their SSE path).
    enum class Avx2Mode { Off, On, Verify };
    Avx2Mode nativeAvx2()
    {
        static const Avx2Mode mode = []
        {
            const char *value = std::getenv("PS2X_VU1_NATIVE_AVX2");
            if ((value && *value == '0') || !cpuHasAvx2())
                return Avx2Mode::Off;
            return value && (*value == 'v' || *value == 'V') ? Avx2Mode::Verify : Avx2Mode::On;
        }();
        return mode;
    }

    bool skinReuse()
    {
        static const bool reuse = []
        {
            const char *value = std::getenv("PS2X_VU1_SKIN_REUSE");
            return !value || *value != '0';
        }();
        return reuse;
    }

    // PS2X_VU1_NATIVE_LOG: what the skinning loop's AVX2 path took and why it stopped.
    struct SkinAvx2Counters
    {
        std::atomic<uint64_t> calls{0u};
        std::atomic<uint64_t> avxVertices{0u};
        std::atomic<uint64_t> sseVertices{0u};
        std::atomic<uint64_t> reusedVertices{0u};
        std::atomic<uint64_t> unsafeStops{0u};
        std::atomic<uint64_t> aliasStops{0u};
        std::atomic<uint64_t> verifyDiffs{0u};
    };
    SkinAvx2Counters &skinAvx2Counters()
    {
        static SkinAvx2Counters counters;
        return counters;
    }

    // PS2X_VU1_NATIVE_LOG: what the strip pre-pass's AVX2 path took.
    struct PrepassAvx2Counters
    {
        std::atomic<uint64_t> calls{0u};
        std::atomic<uint64_t> avxPasses{0u};
        std::atomic<uint64_t> ssePasses{0u};
        std::atomic<uint64_t> unsafePasses{0u};
        std::atomic<uint64_t> verifyDiffs{0u};
    };
    PrepassAvx2Counters &prepassAvx2Counters()
    {
        static PrepassAvx2Counters counters;
        return counters;
    }

    // vu1_lean::productSum<false> on two vertices (one per 128-bit lane); unsafe gathers the lanes of `lanes` that are
    // outside its range (there the SSE path's fmacF gives the result).
    TOA_TARGET_AVX2 inline __m256 leanMadd8(__m256 s, __m256 t, __m256 a, __m256 lanes, __m256 &unsafe)
    {
        const __m256 product = _mm256_mul_ps(s, t);
        const __m256 value = _mm256_add_ps(a, product);
        const __m256 absMask = _mm256_castsi256_ps(_mm256_set1_epi32(0x7FFFFFFF));
        const __m256 zero = _mm256_setzero_ps();
        const __m256 absValue = _mm256_and_ps(value, absMask);
        const __m256 absProduct = _mm256_and_ps(product, absMask);
        const __m256 productFinite = _mm256_cmp_ps(absProduct, _mm256_set1_ps(std::numeric_limits<float>::max()), _CMP_LT_OS);
        __m256 ok = _mm256_and_ps(_mm256_cmp_ps(absValue, _mm256_set1_ps(4.0f * std::numeric_limits<float>::min()), _CMP_GE_OS),
                                  _mm256_cmp_ps(absValue, _mm256_set1_ps(0.5f * std::numeric_limits<float>::max()), _CMP_LT_OS));
        ok = _mm256_and_ps(ok, _mm256_cmp_ps(absValue, _mm256_mul_ps(absProduct, _mm256_set1_ps(1.0f / 2097152.0f)), _CMP_GT_OS));
        ok = _mm256_and_ps(ok, _mm256_and_ps(_mm256_cmp_ps(absProduct, _mm256_set1_ps(std::numeric_limits<float>::min()), _CMP_GE_OS),
                                             productFinite));
        ok = _mm256_or_ps(ok, _mm256_or_ps(_mm256_cmp_ps(s, zero, _CMP_EQ_OQ), _mm256_cmp_ps(t, zero, _CMP_EQ_OQ)));
        ok = _mm256_or_ps(ok, _mm256_and_ps(_mm256_cmp_ps(value, zero, _CMP_EQ_OQ),
                                            _mm256_and_ps(_mm256_cmp_ps(absProduct, _mm256_set1_ps(0x1p-78f), _CMP_GE_OS), productFinite)));
        unsafe = _mm256_or_ps(unsafe, _mm256_andnot_ps(ok, lanes));
        return value;
    }

    // PS2X_VU1_NATIVE_LOG: the blocks the vertex unpack loop's AVX2 path took.
    struct UnpackAvx2Counters
    {
        std::atomic<uint64_t> calls{0u};
        std::atomic<uint64_t> avxBlocks{0u};
        std::atomic<uint64_t> sseBlocks{0u};
    };
    UnpackAvx2Counters &unpackAvx2Counters()
    {
        static UnpackAvx2Counters counters;
        return counters;
    }

    // Blocks of the vertex unpack loop (fastBlock<kUnpackKey, 0u>) from memory alone, a vertex per 256-bit operation:
    // of each vertex's four qwords, qword 2 becomes ITOF0 of itself and qword 3 ITOF0 of itself times scale (I).
    // qword: the block's first qword in VU memory (16 a block, none of them past the memory's end). As in the loop,
    // a block's qwords are all read before any of them is written. accZero and accSign gather the products, as the
    // loop's lean MULi do.
    TOA_TARGET_AVX2 void unpackBlocks(uint8_t *mem, uint32_t qword, uint32_t blocks, __m128 scale, __m128 &accZero, __m128 &accSign)
    {
        const __m256 factor = _mm256_insertf128_ps(_mm256_set1_ps(1.0f), scale, 1);
        __m256 zero = _mm256_setzero_ps(), sign = _mm256_setzero_ps();
        for (uint32_t block = 0; block < blocks; ++block, qword += 16u)
        {
            __m256 value[4];
            for (uint32_t k = 0; k < 4u; ++k)
                value[k] = _mm256_mul_ps(
                    _mm256_cvtepi32_ps(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(mem + ((qword + 2u + 4u * k) << 4)))), factor);
            for (uint32_t k = 0; k < 4u; ++k)
            {
                _mm256_storeu_ps(reinterpret_cast<float *>(mem + ((qword + 2u + 4u * k) << 4)), value[k]);
                zero = _mm256_or_ps(zero, _mm256_cmp_ps(value[k], _mm256_setzero_ps(), _CMP_EQ_OQ));
                sign = _mm256_or_ps(sign, value[k]);
            }
        }
        accZero = _mm_or_ps(accZero, _mm256_extractf128_ps(zero, 1));
        accSign = _mm_or_ps(accSign, _mm256_extractf128_ps(sign, 1));
    }

    // PS2X_VU1_NATIVE_LOG: the vertices the lighting loops' AVX2 paths took.
    struct LightAvx2Counters
    {
        std::atomic<uint64_t> calls{0u};
        std::atomic<uint64_t> ambientVertices{0u};
        std::atomic<uint64_t> endVertices{0u};
    };
    LightAvx2Counters &lightAvx2Counters()
    {
        static LightAvx2Counters counters;
        return counters;
    }

    TOA_TARGET_AVX2 inline __m256 vnorm8(__m256 value) // vnorm on two qwords
    {
        const __m256i bits = _mm256_castps_si256(value);
        const __m256i expMask = _mm256_set1_epi32(0x7F800000);
        const __m256i exponent = _mm256_and_si256(bits, expMask);
        const __m256i sign = _mm256_and_si256(bits, _mm256_set1_epi32(static_cast<int>(0x80000000u)));
        const __m256i zero = _mm256_cmpeq_epi32(exponent, _mm256_setzero_si256());
        const __m256i huge = _mm256_cmpeq_epi32(exponent, expMask);
        __m256i result = _mm256_or_si256(_mm256_andnot_si256(zero, bits), _mm256_and_si256(zero, sign));
        result = _mm256_or_si256(_mm256_andnot_si256(huge, result),
                                 _mm256_and_si256(huge, _mm256_or_si256(sign, _mm256_set1_epi32(0x7F7FFFFF))));
        return _mm256_castsi256_ps(result);
    }

    // The lighting routine's colour loops (fastBlock<kLightingKey, 0u>) from memory alone, two vertices per 256-bit
    // operation: the colour is qword `qword` of VU memory and every fourth after it, `pairs` times two of them.
    // Ambient (0x04D8): colour.xyz = vnorm(colour).xyz + ambient.xyz, w left as it is. The end (0x0458): colour =
    // min(vnorm(colour), limit) * scale. The loops' lean ADD and MUL are the plain operations, as here.
    TOA_TARGET_AVX2 void lightColours(uint8_t *mem, uint32_t qword, uint32_t pairs, bool ambient, __m128 first, __m128 second)
    {
        constexpr uint32_t kRing = 0x4000u / 16u - 1u; // qword addresses wrap as qaddr's
        const __m256 a = _mm256_insertf128_ps(_mm256_castps128_ps256(first), first, 1);
        const __m256 b = _mm256_insertf128_ps(_mm256_castps128_ps256(second), second, 1);
        for (uint32_t pair = 0; pair < pairs; ++pair, qword += 8u)
        {
            float *const low = reinterpret_cast<float *>(mem + ((qword & kRing) << 4));
            float *const high = reinterpret_cast<float *>(mem + (((qword + 4u) & kRing) << 4));
            const __m256 raw = _mm256_insertf128_ps(_mm256_castps128_ps256(_mm_loadu_ps(low)), _mm_loadu_ps(high), 1);
            const __m256 value = ambient ? _mm256_blend_ps(_mm256_add_ps(vnorm8(raw), a), raw, 0x88)
                                         : _mm256_mul_ps(_mm256_min_ps(vnorm8(raw), a), b);
            _mm_storeu_ps(low, _mm256_castps256_ps128(value));
            _mm_storeu_ps(high, _mm256_extractf128_ps(value, 1));
        }
    }

    // One pass of the strip pre-pass's loop (fastBlock<kStripPrepassKey, 0u>, 0x1388-0x13F0: two halves, a vertex
    // each) as 256-bit operations, the first half in the lower lane and the second in the upper one. A half's ten
    // FMACs read only the loop's constants (vf28-vf30, vf25 and ACC as every half starts with it: vf31's xyw and
    // vf26.z), the vertex it transforms (first = vf05, second = vf06 as the first half's LQ loads it)
    // and the transformed vertex before it, whose clip vector it makes (before = vf04 for the first half; the first
    // half's own result for the second). Out: the positions (x, y, w: vf03, vf04) and the clip vectors (vf16, vf15).
    // False, and nothing in out, when an operation is outside vu1_lean::productSum's safe range in a lane it writes.
    struct PrepassPair
    {
        __m128 position[2];
        __m128 clip[2];
    };
    struct PrepassConstants // each in both lanes: ACC, vf28-vf30, vf25
    {
        alignas(32) float acc[8];
        alignas(32) float rows[3][8];
        alignas(32) float scale[8];
        void set(float *to, __m128 value)
        {
            _mm_store_ps(to, value);
            _mm_store_ps(to + 4, value);
        }
    };
    TOA_TARGET_AVX2 bool prepassPair(const PrepassConstants &constants, __m128 first, __m128 second, __m128 before, PrepassPair &out)
    {
        const __m256 xyw = _mm256_castsi256_ps(_mm256_setr_epi32(-1, -1, 0, -1, -1, -1, 0, -1));
        const __m256 zOnly = _mm256_castsi256_ps(_mm256_setr_epi32(0, 0, -1, 0, 0, 0, -1, 0));
        const __m256 start = _mm256_load_ps(constants.acc);
        const __m256 vertex = _mm256_insertf128_ps(_mm256_castps128_ps256(first), second, 1);
        const __m256 row0 = _mm256_load_ps(constants.rows[0]);
        const __m256 row1 = _mm256_load_ps(constants.rows[1]);
        const __m256 row2 = _mm256_load_ps(constants.rows[2]);
        const __m256 scale2 = _mm256_load_ps(constants.scale);
        __m256 unsafe = _mm256_setzero_ps();
        __m256 sum = leanMadd8(row0, _mm256_permute_ps(vertex, 0x00), start, xyw, unsafe);            // 0x1388, 0x13C0
        sum = leanMadd8(row1, _mm256_permute_ps(vertex, 0x55), sum, xyw, unsafe);                     // 0x13A0, 0x13D8
        const __m256 position = leanMadd8(row2, _mm256_permute_ps(vertex, 0xAA), sum, xyw, unsafe);   // 0x13A8, 0x13E0
        const __m256 source = _mm256_insertf128_ps(_mm256_castps128_ps256(before), _mm256_castps256_ps128(position), 1);
        const __m256 clipZ = leanMadd8(scale2, _mm256_permute_ps(source, 0xFF), start, zOnly, unsafe); // 0x1390, 0x13C8
        const __m256 clip = _mm256_blend_ps(_mm256_mul_ps(source, scale2), clipZ, 0x44);              // 0x1398, 0x13D0
        if (_mm256_movemask_ps(unsafe) != 0)
            return false;
        out.position[0] = _mm256_castps256_ps128(position);
        out.position[1] = _mm256_extractf128_ps(position, 1);
        out.clip[0] = _mm256_castps256_ps128(clip);
        out.clip[1] = _mm256_extractf128_ps(clip, 1);
        return true;
    }

    uint64_t traceLimit()
    {
        static const uint64_t limit = []
        {
            const char *value = std::getenv("PS2X_VU1_NATIVE_TRACE");
            return value && *value ? std::strtoull(value, nullptr, 0) : 0ull;
        }();
        return limit;
    }

    // The strip+clip counters run only for PS2X_VU1_NATIVE_LOG and PS2X_VU1_NATIVE_TRACE (which numbers the calls):
    // otherwise they would cost a locked add per call, triangle and packet.
    bool stripCounting()
    {
        static const bool counting = nativeLog() || traceLimit() != 0u;
        return counting;
    }

    // Debugging: PS2X_VU1_NATIVE_PATHS=<mask> lets the strip routine take only some triangles (1 culled, 2 accepted
    // with a strip restart, 4 accepted, 8 the rest) and hands the others to the compiled code.
    uint32_t pathMask()
    {
        static const uint32_t mask = []
        {
            const char *value = std::getenv("PS2X_VU1_NATIVE_PATHS");
            return value && *value ? static_cast<uint32_t>(std::strtoul(value, nullptr, 0)) : 0xFu;
        }();
        return mask;
    }

    // Debugging: PS2X_VU1_NATIVE_HEADS=<n> lets the strip routine take n - 1 triangles a call, then hands the rest to the
    // compiled code (to find the first triangle it gets wrong).
    bool stripDebug()
    {
        static const bool on = [] { const char *v = std::getenv("PS2X_VU1_NATIVE_DEBUG"); return v && *v == '1'; }();
        return on;
    }

    // PS2X_VU1_NATIVE_EDGESKIP=1 (default 0): in the x/y stages of the strip routine's clipper, an edge with both
    // ends outside the plane leaves out the two FMACs whose results the next edge overwrites unread (MULAy ACC and
    // MSUBx vf14), and an edge that does not cross leaves out the DIV's division (its status bits are kept). The last
    // edge of a stage and a hand-over to the compiled code get the full values, so the state is the same.
    bool edgeSkip()
    {
        static const bool on = [] { const char *v = std::getenv("PS2X_VU1_NATIVE_EDGESKIP"); return v && *v == '1'; }();
        return on;
    }

    // Tests: PS2X_VU1_NATIVE_EDGE_LEAVE=<n> makes every n-th check before an x/y clipper edge hand over to the
    // compiled code (the exit a pending GIF packet or the budget takes), with or without the skip.
    uint32_t edgeLeaveEvery()
    {
        static const uint32_t every = []
        {
            const char *value = std::getenv("PS2X_VU1_NATIVE_EDGE_LEAVE");
            return value && *value ? static_cast<uint32_t>(std::strtoul(value, nullptr, 0)) : 0u;
        }();
        return every;
    }

    std::atomic<uint32_t> &edgeLeaveChecks()
    {
        static std::atomic<uint32_t> checks{0u};
        return checks;
    }

    bool edgeLeave()
    {
        const uint32_t every = edgeLeaveEvery();
        return every != 0u && edgeLeaveChecks().fetch_add(1u, std::memory_order_relaxed) % every == every - 1u;
    }

    // The test hand-overs (PS2X_VU1_NATIVE_EDGE_LEAVE, PS2X_VU1_NATIVE_CLIP_LEAVE) for `count` checks at once: takes
    // them when none of them hands over, else takes none (the checks then run one by one).
    bool takeChecks(uint32_t every, std::atomic<uint32_t> &checks, uint32_t count)
    {
        if (every == 0u)
            return true;
        uint32_t at = checks.load(std::memory_order_relaxed);
        for (;;)
        {
            for (uint32_t i = 0; i < count; ++i)
                if ((at + i) % every == every - 1u)
                    return false;
            if (checks.compare_exchange_weak(at, at + count, std::memory_order_relaxed))
                return true;
        }
    }

    // PS2X_VU1_NATIVE_DEADSKIP=1 (default 0): in the x/y planes of both clippers (fastBlock<kStripClipKey> and
    // fastBlock<kClipBufferKey>), a triangle whose three edges have both ends outside the plane (the polygon comes out
    // empty) takes its three edges in one stretch, as the loop computes them, without what the loop overwrites unread
    // (the first two edges' vf07, vf14, ACC and stores, but for edge 2's SQ vf14, 0(vi08), which edge 3 loads back)
    // and the first two DIVs (Q is read only by a crossing edge's MULq after its own DIV; a zero denominator divides,
    // for its status bits; the last edge divides where Q is handed over). Checks are taken for the three edges before
    // the first; anything else (a check that would hand over, a distance of zero) runs the loop. Part 2: the x/y
    // headers a polygon only passes on are jumped over (see stageXY).
    bool deadSkip()
    {
        static const bool on = [] { const char *v = std::getenv("PS2X_VU1_NATIVE_DEADSKIP"); return v && *v == '1'; }();
        return on;
    }

    // PS2X_VU1_NATIVE_LOG=1 with the dead-triangle skip on: x/y edge loops per clipper, those of one triangle, those
    // wholly outside the plane, those the skip took, part 2's header jumps and the headers passed; printed at exit.
    struct DeadCounters
    {
        const char *name;
        std::atomic<uint64_t> loops{0u};
        std::atomic<uint64_t> triangles{0u};
        std::atomic<uint64_t> outside{0u};
        std::atomic<uint64_t> taken{0u};
        std::atomic<uint64_t> jumps{0u};   // header runs that went straight to a later stage
        std::atomic<uint64_t> headers{0u}; // the headers they passed
        ~DeadCounters()
        {
            if (loops.load() != 0u || jumps.load() != 0u)
                std::fprintf(stderr,
                             "[vu1-native] %s dead-triangle skip: %llu x/y edge loops, %llu of one triangle, %llu of them "
                             "wholly outside, %llu taken; %llu header jumps past %llu headers\n",
                             name, static_cast<unsigned long long>(loops.load()), static_cast<unsigned long long>(triangles.load()),
                             static_cast<unsigned long long>(outside.load()), static_cast<unsigned long long>(taken.load()),
                             static_cast<unsigned long long>(jumps.load()), static_cast<unsigned long long>(headers.load()));
        }
    };

    DeadCounters &deadCounters(uint32_t routine)
    {
        static DeadCounters counters[2] = {{"strip+clip"}, {"clip to buffer"}};
        return counters[routine];
    }

    uint32_t headLimit()
    {
        static const uint32_t limit = []
        {
            const char *value = std::getenv("PS2X_VU1_NATIVE_HEADS");
            return value && *value ? static_cast<uint32_t>(std::strtoul(value, nullptr, 0)) : 0u;
        }();
        return limit;
    }
}

// The field renderer's strip output with clipping, 0x1520-0x1EC8 (finding 006), and the character renderer's variant
// at 0x2320 (images 89c8, 6351, f306): a batch of strip vertices becomes GS packets of three qwords a vertex (ST, RGBA,
// XYZ2), kicked from two alternating buffers. Entered at the start of a packet (0x1520), the loop's head (0x15A0) or
// its tail (0x1E40). Accepted and rejected triangles and the clipper (plane by plane, then the polygon as a strip) are
// all done here; the comments give the field renderer's addresses.
template <>
VU1InterpreterAccess::StepResult VU1InterpreterAccess::fastBlock<kStripClipKey, 0u>(VU1Interpreter &vu, Vu1FastCtx &ctx)
{
    const uint32_t entry = vu.m_state.pc;
    // Where the routine sits. The field renderer's at 0x1520 (entries 0x1520, 0x15A0, 0x1E40). The character
    // renderer's variant (0x2320, 0x2398, 0x2C58) skips the triangles its pre-pass culled (a flag in the w of each
    // vertex's ST, read into vi15) and moves a few pairs; its clipper and strip output are the same code 0xE00 later.
    // Other renderers hold the field's code elsewhere with smaller packets (44 or 20 vertices instead of 46) and the
    // clipper's buffers after them.
    struct Layout
    {
        uint32_t base;
        bool character;
        int32_t vertices; // in a full packet
        int32_t clipIn;   // vi03 at the clipper: the triangle's copy from clipIn + 1, the clipper's output at clipIn + 6
    };
    static constexpr Layout kLayouts[] = {{0x1520u, false, 0x2E, 0x8B},  // field renderer (8ff1...)
                                          {0x2320u, true, 0x2E, 0x8B},   // character renderer (89c8...)
                                          {0x15C8u, false, 0x2C, 0x85},  // 7229..., 9b6e..., dfcc...
                                          {0x17F0u, false, 0x14, 0x3E}}; // 7c83..., 8d50...
    const Layout *layout = nullptr;
    uint32_t entryBit = 0u;
    for (const Layout &candidate : kLayouts)
    {
        const uint32_t head = candidate.base + (candidate.character ? 0x78u : 0x80u);
        const uint32_t tail = candidate.base + (candidate.character ? 0x938u : 0x920u);
        entryBit = entry == candidate.base ? 1u : entry == head ? 2u : entry == tail ? 4u : 0u;
        if (entryBit != 0u)
        {
            layout = &candidate;
            break;
        }
    }
    if (!layout)
        return StepResult::Fallback;
    const bool character = layout->character;
    const uint32_t shift = layout->base - 0x1520u;
    // The packet: its GIF tag and 3 qwords a vertex from vi14; after it the clipper's input (vi03, the triangle's copy
    // from clipIn + 1) and output (vi08): vi14+0x8B and vi14+0x91 in the field renderer.
    const int32_t packetVertices = layout->vertices;
    const int32_t clipIn = layout->clipIn;
    const int32_t clipOut = clipIn + 6;
    if ((entryBit & enabledEntries()) == 0u || (character && (enabledEntries() & 64u) == 0u) ||
        (packetVertices != 0x2E && (enabledEntries() & 128u) == 0u))
        return StepResult::Fallback;
    // The run's cycle budget (the game's 65536-cycle cap, which only a run that never ends reaches): the compiled code
    // stops at the first pair at or past it. The routine runs only while kBudgetSlack more cycles stay within it (more
    // than the longest stretch between two of its checks: a triangle outside the clipper's loops, the tail, the
    // packet's close without its XGKICK stall, the next init), checks again before each triangle and each clipper
    // round, and leaves the XGKICK to the compiled code when the stall reaches the budget.
    constexpr uint64_t kBudgetSlack = 512u;
    if (ctx.cycle + kBudgetSlack > ctx.budget)
        return StepResult::Fallback;
    // XGKICK of the packet's close (0x1EA8 in the field renderer).
    const uint32_t kickPc = layout->base + (character ? 0x9A0u : 0x988u);
    uint8_t *const mem = ctx.mem;
    int32_t vi[16];
    for (uint32_t i = 0; i < 16u; ++i)
        vi[i] = vu.m_state.vi[i];
    const int32_t end = vi[10];
    // The vertices from vi06 to vi10, four qwords each: anything else is left to the compiled code.
    if (vi[6] < 0 || vi[6] > end || end > 0x400 || ((end - vi[6]) & 3) != 0)
        return StepResult::Fallback;
    if (stripCounting())
    {
        ++stripCounters().calls;
        reportStripCounters();
    }

    // The body in two builds: Lean (default; PS2X_VU1_NATIVE_LEAN=0 turns it off) does ADD, SUB and MUL as the plain
    // SSE operation. The VU runs with round toward zero, FTZ and DAZ and these FMACs read normalized registers (no
    // denormal, inf or NaN), so
    // the plain operation gives the value fmacExact gives: a sum or product of magnitude below FLT_MIN is flushed to
    // a zero of its sign (round toward zero cannot lift it to FLT_MIN, so the float and the double result agree that
    // it is tiny), one above FLT_MAX becomes FLT_MAX of its sign, x + -x is +0 in both. Only the U and O flags differ,
    // and the routine drops these FMACs' flags. MADD/MSUB keep range checks (the product is rounded before the sum: a
    // cancelling sum can come out an exact zero where the exact sum is tiny of the other sign), and so do the edge
    // tests (addMac, subMac), whose MAC FMAND reads. MADD/MSUB go through vu1_lean::productSum first, which also takes
    // results of exactly zero; the rest falls back to fmacF. The body keeps its indentation.
    const auto body = [&](auto leanTag) -> StepResult
    {
    constexpr bool kLean = decltype(leanTag)::value;

    // Registers: raw values and the normalized copies FMACs read (ctx.norm); 32 = ACC.
    __m128 r[33], n[33];
    for (uint32_t i = 0; i < 32u; ++i)
    {
        r[i] = _mm_loadu_ps(vu.m_state.vf[i]);
        n[i] = _mm_load_ps(ctx.norm[i]);
    }
    r[32] = _mm_loadu_ps(vu.m_state.acc);
    n[32] = _mm_load_ps(ctx.norm[32]);
    constexpr uint32_t ACC = 32u;
    const __m128 vf0 = kVf0();
    uint64_t cyc = ctx.cycle;
    const auto set = [&](uint32_t reg, uint32_t dest, __m128 value) TOA_INLINE_LAMBDA
    {
        r[reg] = blendDest(r[reg], value, dest);
        n[reg] = blendDest(n[reg], value, dest);
    };
    const auto load = [&](uint32_t reg, uint32_t dest, int32_t base, int32_t imm) TOA_INLINE_LAMBDA { { const __m128 raw = ldq(mem, qaddr(base, imm)); r[reg] = blendDest(r[reg], raw, dest); n[reg] = blendDest(n[reg], vnorm(raw), dest); } };
    const auto store = [&](uint32_t reg, uint32_t dest, int32_t base, int32_t imm) TOA_INLINE_LAMBDA
    { stq(vu, ctx, cyc, qaddr(base, imm), r[reg], dest); };
    // The GIF reads a kicked packet from VU memory while the routine runs, a qword every two cycles. The routine's
    // stores carry the cycle of their block's start, earlier than the compiled code's, so a store into the part the
    // GIF has still to read can reach the GIF where the compiled code's would not (a packet that runs into the buffer
    // being filled: only a perturbed GIF tag does that). Each stretch of stores (the init, a triangle, a clipper edge,
    // a pair of output vertices, the tag) first checks that the qwords it may write lie outside that part, and is left
    // to the compiled code where they might not. The part only shrinks, so the check holds for the stretch's later
    // stores. A packet whose end tag the GIF has not read yet counts as all of VU memory.
    const auto gifPending = [&](int32_t from, uint32_t count) -> bool
    {
        xgkickSync(vu, ctx, cyc);
        const VU1Interpreter::XgkickPipeline &x = vu.m_xgkick;
        if (!x.active)
            return false;
        if (x.totalBytes == 0u || x.totalBytes < x.copiedBytes || ((x.totalBytes - x.copiedBytes) >> 4) >= 0x400u)
            return true;
        const uint32_t left = (x.totalBytes - x.copiedBytes) >> 4;
        const uint32_t start = ((x.sourceAddress + x.copiedBytes) >> 4) & 0x3FFu;
        const uint32_t at = static_cast<uint32_t>(from) & 0x3FFu;
        return ((at - start) & 0x3FFu) < left || ((start - at) & 0x3FFu) < count;
    };
    const auto add = [&](uint32_t dest, __m128 s, __m128 t) TOA_INLINE_LAMBDA
    {
        if constexpr (kLean)
            return vu1_lean::add(s, t);
        else
        {
            __m128 unused;
            FmacFlags flags;
            return fmacF<FK::Add>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused, flags);
        }
    };
    const auto sub = [&](uint32_t dest, __m128 s, __m128 t) TOA_INLINE_LAMBDA
    {
        if constexpr (kLean)
            return vu1_lean::sub(s, t);
        else
        {
            __m128 unused;
            FmacFlags flags;
            return fmacF<FK::Sub>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused, flags);
        }
    };
    const auto mul = [&](uint32_t dest, __m128 s, __m128 t) TOA_INLINE_LAMBDA
    {
        if constexpr (kLean)
            return vu1_lean::mul(s, t);
        else
        {
            __m128 unused;
            FmacFlags flags;
            return fmacF<FK::Mul>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused, flags);
        }
    };
    const auto madd = [&](uint32_t dest, __m128 s, __m128 t, __m128 a) TOA_INLINE_LAMBDA
    {
        if constexpr (kLean)
        {
            __m128 value;
            if (vu1_lean::productSum<false>(s, t, a, kRev4[dest], value))
                return value;
        }
        __m128 unused;
        FmacFlags flags;
        return fmacF<FK::Madd>(vu, ctx, cyc, dest, s, t, a, unused, flags);
    };
    const auto msub = [&](uint32_t dest, __m128 s, __m128 t, __m128 a) TOA_INLINE_LAMBDA
    {
        if constexpr (kLean)
        {
            __m128 value;
            if (vu1_lean::productSum<true>(s, t, a, kRev4[dest], value))
                return value;
        }
        __m128 unused;
        FmacFlags flags;
        return fmacF<FK::Msub>(vu, ctx, cyc, dest, s, t, a, unused, flags);
    };
    // The clipper's edge tests read the MAC flags of one ADD/SUB (FMAND four cycles later).
    uint32_t macEdge = 0u;
    const auto addMac = [&](uint32_t dest, __m128 s, __m128 t) TOA_INLINE_LAMBDA
    {
        __m128 unused;
        FmacFlags flags;
        const __m128 value = fmacF<FK::Add>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused, flags);
        macEdge = flags.mac;
        return value;
    };
    const auto subMac = [&](uint32_t dest, __m128 s, __m128 t) TOA_INLINE_LAMBDA
    {
        __m128 unused;
        FmacFlags flags;
        const __m128 value = fmacF<FK::Sub>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused, flags);
        macEdge = flags.mac;
        return value;
    };
    const auto move = [&](uint32_t to, uint32_t from, uint32_t dest) TOA_INLINE_LAMBDA
    {
        r[to] = blendDest(r[to], r[from], dest);
        n[to] = blendDest(n[to], n[from], dest);
    };
    // MR32: x <- y, y <- z, z <- w, w <- x.
    const auto mr32 = [&](uint32_t to, uint32_t from, uint32_t dest) TOA_INLINE_LAMBDA
    {
        r[to] = blendDest(r[to], _mm_shuffle_ps(r[from], r[from], _MM_SHUFFLE(0, 3, 2, 1)), dest);
        n[to] = blendDest(n[to], _mm_shuffle_ps(n[from], n[from], _MM_SHUFFLE(0, 3, 2, 1)), dest);
    };
    const auto lane = [](__m128 v, uint32_t component)
    {
        switch (component)
        {
        case 0u:
            return bcast<0u>(v);
        case 1u:
            return bcast<1u>(v);
        case 2u:
            return bcast<2u>(v);
        default:
            return bcast<3u>(v);
        }
    };
    const auto sqi = [&](uint32_t reg, int32_t &base) TOA_INLINE_LAMBDA
    {
        stq(vu, ctx, cyc, qaddr(base, 0), r[reg], 0xFu);
        base = i16(base + 1);
    };
    const auto lqi = [&](uint32_t reg, uint32_t dest, int32_t &base) TOA_INLINE_LAMBDA
    {
        { const __m128 raw = ldq(mem, qaddr(base, 0)); r[reg] = blendDest(r[reg], raw, dest); n[reg] = blendDest(n[reg], vnorm(raw), dest); }
        base = i16(base + 1);
    };
    const auto lqd = [&](uint32_t reg, uint32_t dest, int32_t &base) TOA_INLINE_LAMBDA
    {
        base = i16(base - 1);
        { const __m128 raw = ldq(mem, qaddr(base, 0)); r[reg] = blendDest(r[reg], raw, dest); n[reg] = blendDest(n[reg], vnorm(raw), dest); }
    };

    // Start from settled state: the compiled code's pending flag records and Q.
    commitFlags(vu, ctx, std::numeric_limits<uint64_t>::max() / 2u);
    if (vu.m_fdiv.valid)
        commitDivResult(vu);
    uint32_t status = vu.m_state.status;
    // CLIP shifts into the working clip flags (the visible ones follow 4 cycles later): with no record pending both
    // are the same, and both are written back.
    uint32_t clip = vu.m_workingClip & 0xFFFFFFu;
    const auto clipShift = [&](uint32_t reg) TOA_INLINE_LAMBDA { clip = ((clip << 6) | clipBits(r[reg], r[reg])) & 0xFFFFFFu; };
    const auto clipShift2 = [&](uint32_t fs, uint32_t ft) TOA_INLINE_LAMBDA { clip = ((clip << 6) | clipBits(r[fs], r[ft])) & 0xFFFFFFu; };
    // DIV Q, vf00.w, ft.w (VU1InterpreterAccess::divOp); the status D/I bits as commitDivResult leaves them.
    const auto divide = [&](float denRaw) TOA_INLINE_LAMBDA
    {
        const float num = vu.normalizeOperand(1.0f);
        const float den = vu.normalizeOperand(denRaw);
        uint32_t di = 0u;
        float result;
        if (den == 0.0f)
        {
            di = num == 0.0f ? 0x10u : 0x20u;
            result = std::signbit(num) != std::signbit(den) ? -std::numeric_limits<float>::max() : std::numeric_limits<float>::max();
        }
        else
            result = num / den;
        uint32_t ignored = 0u;
        result = vu.normalizeResult(result, ignored);
        status = (status & 0xFCFu) | di | (di << 6);
        return _mm_set1_ps(result);
    };

    __m128 qNext = _mm_set1_ps(vu.m_state.q); // the last DIV: 1/w of the vertex in vf05 (0x1578, 0x1E48)
    __m128 q, q3, q4;
    bool accepted = false, restart = false, full = false, more = false, tooShort = false, t = false;
    const uint32_t programEnd = character ? 0x3958u : shift + 0x2A98u;
    uint32_t exitPc = programEnd;
    // ILW.w vi15, 1(vi06).w: the cull flag of the triangle that ends with the vertex at vi06 (character renderer).
    const auto cullFlag = [&]() TOA_INLINE_LAMBDA { vi[15] = i16(static_cast<int32_t>(ldw(mem, qaddr(vi[6], 1) + 12u) & 0xFFFFu)); };
    __m128 qClip = qNext, qFan = qNext;
    uint32_t clipPre = 0u;  // the clip flags before 0x15E0's CLIP, which 0x16A8 and 0x16B8 do not see yet
    uint32_t stage = 0u;    // the x/y clipping stage: -y, +y, -x, +x
    bool headerDone = false; // its first pair already ran in the delay slot of the stage before
    uint32_t guard = 0u;    // pairs run in the clipper, against a runaway loop
    uint32_t heads = 0u;    // triangles taken (PS2X_VU1_NATIVE_HEADS)
    const auto debugState = [&](char where)
    {
        uint32_t w[4][4];
        std::memcpy(w[0], &r[3], 16u);
        std::memcpy(w[1], &r[4], 16u);
        std::memcpy(w[2], &r[5], 16u);
        std::memcpy(w[3], &r[15], 16u);
        uint64_t memHash = 0xcbf29ce484222325ull;
        for (uint32_t i = 0; i < 0x4000u; ++i)
            memHash = (memHash ^ mem[i]) * 0x100000001b3ull;
        std::fprintf(stderr, "%c mem=%016llx v6=%d v7=%d v8=%d v9=%d v15=%d clip=%06x vf03=%08x,%08x vf04=%08x,%08x vf05=%08x,%08x vf15=%08x,%08x cycle %llu\n",
                     where, static_cast<unsigned long long>(memHash), vi[6], vi[7], vi[8], vi[9], vi[15], clip, w[0][0], w[0][3], w[1][0],
                     w[1][3], w[2][0], w[2][3], w[3][0], w[3][3], static_cast<unsigned long long>(cyc));
    };
    bool handOff = false;
    if (entryBit == 2u)
        goto head;
    if (entryBit == 4u)
        goto tail;

init:
    // 0x1520: a new packet; vf03-vf05 = the first triangle, vf15 the vertex after.
    if (gifPending(vi[14] + clipIn + 1, 5u)) // its stores: clipIn + 1, + 3, + 5
    {
        exitPc = layout->base;
        handOff = true;
        goto leave;
    }
    set(17, 0x3u, sub(0x3u, vf0, vf0));
    load(3, 0xFu, vi[6], 0);
    set(17, 0x4u, add(0x4u, vf0, bcast<3u>(vf0)));
    load(4, 0xFu, vi[6], 4);
    set(19, 0x2u, add(0x2u, vf0, bcast<3u>(vf0)));
    load(5, 0xFu, vi[6], 8);
    set(19, 0x5u, sub(0x5u, vf0, vf0));
    vi[2] = 0xC0;
    set(ACC, 0x2u, add(0x2u, vf0, n[26]));
    vi[9] = i16(0 - packetVertices);
    set(1, 0xDu, mul(0xDu, n[3], n[25]));
    vi[7] = i16(vi[14] + 1);
    set(1, 0x2u, madd(0x2u, n[25], bcast<3u>(n[3]), n[ACC]));
    vi[6] = i16(vi[6] + 8);
    set(22, 0xDu, mul(0xDu, n[4], n[25]));
    if (character)
        cullFlag(); // 0x2358 ILW.w vi15, 1(vi06).w: the first triangle's
    else
        vi[5] = 1; // 0x1558: the strip starts here
    set(22, 0x2u, madd(0x2u, n[25], bcast<3u>(n[4]), n[ACC]));
    stq(vu, ctx, cyc, qaddr(vi[14], clipIn + 3), vf0, 0xFu);
    set(24, 0xDu, mul(0xDu, n[5], n[25]));
    store(17, 0xFu, vi[14], clipIn + 5);
    set(24, 0x2u, madd(0x2u, n[25], bcast<3u>(n[5]), n[ACC]));
    store(19, 0xFu, vi[14], clipIn + 1);
    set(23, 0x8u, sub(0x8u, vf0, bcast<2u>(n[23])));
    qNext = divide(laneF<3u>(r[5]));
    clipShift(1);
    load(15, 0xFu, vi[6], 4);
    clipShift(22);
    vi[8] = i16(vi[14] + clipOut);
    clipShift(24);
    vi[3] = i16(vi[14] + clipIn);
    if (!character)
    {
        set(ACC, 0x1u, mul(0x1u, n[23], bcast<0u>(n[23]))); // 0x1598 (the character renderer's head has it)
        ++cyc;
    }
    cyc += 15u;

head:
    if (stripDebug())
        debugState('H');
    // A triangle's stores: clipIn + 2 and + 4, and up to nine output qwords from vi07 (the clipper's stretches check
    // their own).
    if (cyc + kBudgetSlack > ctx.budget || gifPending(vi[14] + clipIn + 2, 3u) || gifPending(vi[7], 9u) ||
        (headLimit() != 0u && ++heads >= headLimit()) ||
        (pathMask() & (character && vi[15] != 0               ? 1u
                       : (clip & 0x03FFFFu) == 0u && vi[5] != 0 ? 2u
                       : (clip & 0x03FFFFu) == 0u               ? 4u
                                                                : 8u)) == 0u)
    {
        exitPc = layout->base + (character ? 0x78u : 0x80u);
        handOff = true; // to the compiled block, not back into this routine through the block table
        goto leave;
    }
    if (character)
    {
        // 0x2398: MULAx.w ACC.w | SQ vf03, 143(vi14); 0x23A0: ADDx vf01 | IBNE vi15, vi00, 0x2C30 (culled: rejected);
        // 0x23A8: ADDx vf22 | SQ vf05, 141(vi14), the delay slot; then the same tests as 0x15B0-0x15C0.
        set(ACC, 0x1u, mul(0x1u, n[23], bcast<0u>(n[23])));
        store(3, 0xFu, vi[14], clipIn + 4);
        set(1, 0xFu, add(0xFu, n[22], bcast<0u>(vf0)));
        t = vi[15] != 0;
        set(22, 0xFu, add(0xFu, n[24], bcast<0u>(vf0)));
        store(5, 0xFu, vi[14], clipIn + 2);
        cyc += 3u;
        if (t)
        {
            if (stripCounting())
                ++stripCounters().rejected;
            goto reject;
        }
        set(12, 0x1u, madd(0x1u, n[5], bcast<2u>(n[23]), n[ACC])); // 0x23B0 | FCAND vi01, 0x03FFFF
        accepted = (clip & 0x03FFFFu) == 0u;
        set(10, 0x1u, madd(0x1u, n[3], bcast<2u>(n[23]), n[ACC])); // 0x23B8 | IBEQ vi01, vi00, 0x2AC8
    }
    else
    {
        // 0x15A0: the triangle vf03-vf05, its clip flags the last three in `clip`.
        set(12, 0x1u, madd(0x1u, n[5], bcast<2u>(n[23]), n[ACC]));
        store(3, 0xFu, vi[14], clipIn + 4);
        set(10, 0x1u, madd(0x1u, n[3], bcast<2u>(n[23]), n[ACC]));
        store(5, 0xFu, vi[14], clipIn + 2);
        set(1, 0xFu, add(0xFu, n[22], bcast<0u>(vf0)));
        accepted = (clip & 0x03FFFFu) == 0u;
        set(22, 0xFu, add(0xFu, n[24], bcast<0u>(vf0)));
        cyc += 2u;
    }
    set(16, 0xFu, add(0xFu, n[3], bcast<0u>(vf0))); // 0x15C0, the delay slot
    vi[1] = ((clip | 0xFDF7DFu) & 0xFFFFFFu) == 0xFFFFFFu ? 1 : 0;
    cyc += 3u;
    if (!accepted)
        goto notAccepted;
    if (stripCounting())
        ++stripCounters().triangles;

    // 0x1CC0: accepted. q = 1/vf05.w (the DIV at 0x1E48 or 0x1578).
    q = qNext;
    if (character)
        ++cyc; // stall: 0x2AC8 MINIi.w reads vf12.w three pairs after 0x23B0's MADDz.w (in the field, four after)
    set(12, 0x1u, _mm_min_ps(n[12], iN(vu)));
    load(18, 0xDu, vi[6], 1);
    set(5, 0x2u, add(0x2u, vf0, bcast<2u>(n[31])));
    load(19, 0xFu, vi[6], 2);
    set(18, 0x2u, add(0x2u, vf0, bcast<3u>(vf0)));
    load(6, 0xDu, vi[6], -7);
    set(ACC, 0xFu, add(0xFu, n[2], bcast<0u>(vf0)));
    load(9, 0xFu, vi[6], -6);
    set(12, 0x1u, _mm_max_ps(n[12], n[2]));
    load(7, 0xDu, vi[6], -3);
    set(12, 0xEu, madd(0xEu, n[5], q, n[ACC]));
    restart = vi[5] != 0;
    set(18, 0xEu, mul(0xEu, n[18], q));
    q3 = divide(laneF<3u>(r[3])); // 0x1CF0, issued on both paths
    cyc += 7u;
    if (restart)
    {
        // 0x1CF8: the strip starts again here: vf03 and vf04 first, without drawing (ADC).
        set(10, 0x1u, _mm_min_ps(n[10], iN(vu)));
        load(16, 0xFu, vi[6], -2);
        set(ACC, 0x1u, mul(0x1u, n[23], bcast<0u>(n[23])));
        r[3] = blendDest(r[3], r[31], 0x2u);
        n[3] = blendDest(n[3], n[31], 0x2u);
        set(19, 0xFu, ftoi<0u>(n[19]));
        r[4] = blendDest(r[4], r[31], 0x2u);
        n[4] = blendDest(n[4], n[31], 0x2u);
        set(11, 0x1u, madd(0x1u, n[4], bcast<2u>(n[23]), n[ACC]));
        vi[4] = 0x4000;
        set(6, 0x2u, add(0x2u, vf0, bcast<3u>(vf0)));
        vi[4] = i16(vi[4] + vi[4]);
        set(10, 0x1u, _mm_max_ps(n[10], n[2]));
        vi[5] = 0;
        q = q3;
        set(10, 0xEu, madd(0xEu, n[3], q, n[ACC]));
        q4 = divide(laneF<3u>(r[4])); // 0x1D28
        set(11, 0x1u, _mm_min_ps(n[11], iN(vu)));
        vi[7] = i16(vi[7] + 9);
        set(6, 0xEu, mul(0xEu, n[6], q));
        store(18, 0xFu, vi[7], -3);
        set(7, 0x2u, add(0x2u, vf0, bcast<3u>(vf0)));
        vi[9] = i16(vi[9] + 3);
        set(10, 0xFu, ftoi<4u>(n[10]));
        vi[8] = i16(vi[14] + clipOut);
        set(9, 0xFu, ftoi<0u>(n[9]));
        vi[3] = i16(vi[14] + clipIn);
        set(11, 0x1u, _mm_max_ps(n[11], n[2]));
        vi[6] = i16(vi[6] + 4);
        q = q4;
        set(11, 0xEu, madd(0xEu, n[4], q, n[ACC]));
        store(6, 0xFu, vi[7], -9);
        set(7, 0xEu, mul(0xEu, n[7], q));
        vi[1] = i16(static_cast<int32_t>(static_cast<uint32_t>(_mm_extract_ps(r[10], 3)) & 0xFFFFu));
        set(16, 0xFu, ftoi<0u>(n[16]));
        store(10, 0xEu, vi[7], -7);
        set(ACC, 0x2u, mul(0x2u, n[25], bcast<3u>(n[15])));
        store(9, 0xFu, vi[7], -8);
        set(11, 0xFu, ftoi<4u>(n[11]));
        store(19, 0xFu, vi[7], -2);
        set(24, 0x2u, madd(0x2u, n[26], bcast<3u>(vf0), n[ACC]));
        vi[1] = i16(vi[1] | vi[4]);
        set(12, 0xFu, ftoi<4u>(n[12]));
        stw(vu, ctx, cyc, qaddr(vi[7], -7), vi[1], 0x1u);
        set(24, 0xDu, mul(0xDu, n[15], n[25]));
        store(7, 0xFu, vi[7], -6);
        set(3, 0xFu, add(0xFu, n[4], bcast<0u>(vf0)));
        vi[1] = i16(static_cast<int32_t>(static_cast<uint32_t>(_mm_extract_ps(r[11], 3)) & 0xFFFFu));
        set(4, 0xFu, add(0xFu, n[5], bcast<0u>(vf0)));
        store(11, 0xEu, vi[7], -4);
        if (!character) // the character renderer does vf05 = vf15 at its tail (0x2C58)
            set(5, 0xFu, add(0xFu, n[15], bcast<0u>(vf0)));
        store(16, 0xFu, vi[7], -5);
        store(12, 0xFu, vi[7], -1);
        vi[1] = i16(vi[1] | vi[4]);
        if (character)
        {
            cullFlag(); // 0x2BD0, then 0x2BD8 B 0x2C58
            ++cyc;
        }
        stw(vu, ctx, cyc, qaddr(vi[7], -4), vi[1], 0x1u); // 0x1DD0, the delay slot of B 0x1E40
        cyc += 28u;
    }
    else
    {
        // 0x1DD8: the strip goes on: only vf05.
        if (character)
        {
            vi[6] = i16(vi[6] + 4); // 0x2BE8 (0x1E00 here)
            ++cyc;
        }
        set(19, 0xFu, ftoi<0u>(n[19]));
        vi[8] = i16(vi[14] + clipOut);
        set(ACC, 0x2u, mul(0x2u, n[25], bcast<3u>(n[15])));
        vi[3] = i16(vi[14] + clipIn);
        set(12, 0xFu, ftoi<4u>(n[12]));
        vi[9] = i16(vi[9] + 1);
        set(24, 0x2u, madd(0x2u, n[26], bcast<3u>(vf0), n[ACC]));
        store(18, 0xFu, vi[7], 0);
        vi[7] = i16(vi[7] + 1);
        set(24, 0xDu, mul(0xDu, n[15], n[25]));
        store(19, 0xFu, vi[7], 0);
        vi[7] = i16(vi[7] + 1);
        set(3, 0xFu, add(0xFu, n[4], bcast<0u>(vf0)));
        if (character)
            cullFlag(); // 0x2C18
        else
            vi[6] = i16(vi[6] + 4);
        set(4, 0xFu, add(0xFu, n[5], bcast<0u>(vf0)));
        if (!character)
            set(5, 0xFu, add(0xFu, n[15], bcast<0u>(vf0))); // 0x1E10, the delay slot of B 0x1E40
        store(12, 0xFu, vi[7], 0);
        vi[7] = i16(vi[7] + 1);
        cyc += 8u;
    }

tail:
    if (stripDebug())
        debugState('T');
    if (character)
    {
        // 0x2C58: ADDx vf05, vf15, vf00x | IBGEZ vi09, 0x2C78; 0x2C60: CLIPw vf01 | DIV Q, vf00.w, vf15.w (the delay
        // slot); 0x2C68: CLIPw vf22 | IBNE vi06, vi10, 0x2398; 0x2C70: CLIPw vf24 | LQ vf15, 4(vi06) (the delay slot).
        // A full packet gets one CLIP here, the field renderer's two.
        set(5, 0xFu, add(0xFu, n[15], bcast<0u>(vf0)));
        full = static_cast<int16_t>(vi[9]) >= 0;
        clipShift(1);
        qNext = divide(laneF<3u>(r[15]));
        cyc += 2u;
        if (!full)
        {
            clipShift(22);
            more = vi[6] != end;
            clipShift(24);
            load(15, 0xFu, vi[6], 4);
            cyc += 2u;
            if (more)
                goto head;
        }
    }
    else
    {
        // 0x1E40: the next triangle's clip flags, 1/w of the next vertex.
        clipShift(1);
        full = static_cast<int16_t>(vi[9]) >= 0;
        clipShift(22); // 0x1E48, the delay slot of IBGEZ
        qNext = divide(laneF<3u>(r[15]));
        cyc += 2u;
        if (!full)
        {
            clipShift(24);
            more = vi[6] != end;
            set(ACC, 0x1u, mul(0x1u, n[23], bcast<0u>(n[23]))); // 0x1E58, the delay slot of IBNE
            load(15, 0xFu, vi[6], 4);
            cyc += 2u;
            if (more)
                goto head;
        }
    }

    // 0x1E60: close the packet: GIF tag NLOOP with EOP, kick it, swap the buffers.
    vi[9] = i16(vi[9] + packetVertices);
    vi[5] = i16(vi[9] - 3);
    vi[8] = 0x4000;
    tooShort = static_cast<int16_t>(vi[5]) < 0;
    vi[8] = i16(vi[8] + vi[8]); // 0x1E80, the delay slot of IBLTZ
    cyc += 5u;
    if (tooShort)
        goto leave;
    if (gifPending(vi[14], 1u))
    {
        exitPc = kickPc - 0x20u; // 0x1E88 IOR vi08, vi08, vi09; the tag's ISW follows
        goto leave;
    }
    vi[8] = i16(vi[8] | vi[9]);
    stw(vu, ctx, cyc, qaddr(vi[14], 0), vi[8], 0x8u);
    vi[15] = vi[13];
    vi[13] = vi[14];
    cyc += 4u;
    {
        // 0x1EA8 XGKICK vi14: the stall up to the budget. Where it gets there, or the rest might not fit, the compiled
        // code takes the pair from here (its budget check, stall and kick).
        uint64_t ready = cyc;
        if (!xgkickStall(vu, ctx, cyc, ready, ctx.budget) || cyc + kBudgetSlack > ctx.budget)
        {
            exitPc = kickPc;
            goto leave;
        }
        xgkickStart(vu, ctx, cyc, vi[14]);
    }
    if (stripCounting())
        ++stripCounters().packets;
    vi[14] = vi[15];
    more = vi[6] != end;
    vi[6] = i16(vi[6] - 8); // 0x1EC0, the delay slot of IBNE
    cyc += 4u;
    if (more)
        goto init;
    cyc += 2u; // 0x1EC8 B 0x2A98 and its delay slot
    goto leave;

notAccepted:
    // 0x15C8: ADDw.y vf06.y, vf00.y, vf04w | IBNE vi01, vi00, 0x1E18 (all three behind the near plane: rejected)
    set(6, 0x4u, add(0x4u, vf0, bcast<3u>(n[4])));
    t = vi[1] != 0;
    // 0x15D0: ADDw.x vf06.x, vf00.x, vf03w | FCAND vi01, 0x020820
    set(6, 0x8u, add(0x8u, vf0, bcast<3u>(n[3])));
    vi[1] = (clip & 0x020820u) != 0u ? 1 : 0;
    cyc += 2u;
    if (t)
    {
        if (stripCounting())
            ++stripCounters().rejected;
        goto reject;
    }
    if (stripCounting())
        ++stripCounters().handedOver;

    // The clipper (0x15D8-0x1CB8): Sutherland-Hodgman, plane by plane, from the triangle's copy at vi14+0x8B into
    // vi14+0x91 and back, then the polygon goes out as a strip (0x1B20).
    // 0x15D8: ADDx vf18, vf04, vf00x | IBEQ vi01, vi00, 0x16A8 (no -z: skip the near plane)
    set(18, 0xFu, add(0xFu, n[4], bcast<0u>(vf0)));
    t = vi[1] == 0;
    // 0x15E0: CLIPw.xyz vf00.xyz, vf00.w | LQ vf17, -1(vi08)
    clipPre = clip;
    clipShift(0);
    load(17, 0xFu, vi[8], -1);
    cyc += 2u;
    if (t)
        goto plusZ;

    // -z: 0x15E8 SUBw.w vf20.w, vf04.w, vf03w | IADDIU vi04, vi08, 0
    set(20, 0x1u, sub(0x1u, n[4], bcast<3u>(n[3])));
    vi[4] = vi[8];
    ++cyc;
minusZEdge:
    if (++guard > 4096u || cyc + kBudgetSlack > ctx.budget || gifPending(vi[8], 4u)) // an edge: up to 4 from vi08
    {
        exitPc = shift + 0x15F0u;
        goto leave;
    }
    set(7, 0xCu, subMac(0xCu, n[6], bcast<3u>(n[27]))); // 0x15F0 SUBw.xy vf07.xy, vf06.xy, vf27w
    load(8, 0xFu, vi[3], 2);
    set(6, 0x8u, add(0x8u, vf0, bcast<1u>(n[6]))); // 0x15F8 ADDy.x vf06.x, vf00.x, vf06y
    load(19, 0xFu, vi[3], 1);
    set(9, 0xCu, mul(0xCu, n[18], n[25])); // 0x1600 MUL.xy vf09.xy, vf18.xy, vf25.xy
    vi[3] = i16(vi[3] + 2);
    set(ACC, 0x2u, add(0x2u, vf0, n[26])); // 0x1608 ADDA.z ACC.z, vf00.z, vf26.z | DIV Q, vf00.w, vf20.w
    qClip = divide(laneF<3u>(r[20]));
    set(6, 0x4u, add(0x4u, vf0, bcast<3u>(n[8]))); // 0x1610 ADDw.y vf06.y, vf00.y, vf08w | FMAND vi01, vi02
    vi[1] = i16(static_cast<int32_t>(macEdge & static_cast<uint16_t>(vi[2])));
    set(9, 0x2u, madd(0x2u, n[25], bcast<3u>(n[18]), n[ACC])); // 0x1618 MADDw.z vf09.z, vf25.z, vf18w | IBEQ vi01, vi02
    t = i16(vi[1]) == i16(vi[2]);
    set(ACC, 0xDu, mul(0xDu, n[16], bcast<1u>(n[7]))); // 0x1620 MULAy.xyw ACC, vf16, vf07y | MOVE vf16, vf18
    move(16, 18, 0xFu);
    cyc += 7u;
    if (t)
    {
        cyc += 2u; // 0x1690 reads vf16, which the MOVE in 0x1620 (the branch's delay slot) wrote two pairs before
        goto minusZNext; // both ends outside
    }
    set(14, 0xDu, msub(0xDu, n[18], bcast<0u>(n[7]), n[ACC])); // 0x1628 MSUBx.xyw vf14 | IBEQ vi01, vi00, 0x1678
    t = vi[1] == 0;
    set(ACC, 0xFu, mul(0xFu, n[17], bcast<1u>(n[7]))); // 0x1630 MULAy ACC, vf17, vf07y
    cyc += 2u;
    if (t)
        goto minusZKeep; // both inside
    set(21, 0xFu, msub(0xFu, n[19], bcast<0u>(n[7]), n[ACC])); // 0x1638 MSUBx vf21, vf19, vf07x
    set(14, 0xDu, mul(0xDu, n[14], qClip));                    // 0x1640 MULq.xyw vf14
    set(20, 0x2u, sub(0x2u, vf0, bcast<3u>(n[27])));           // 0x1648 SUBw.z vf20.z, vf00.z, vf27w
    set(21, 0xFu, mul(0xFu, n[21], qClip));                    // 0x1650 MULq vf21 | IADDIU vi02, vi00, 0x40
    vi[2] = 0x40;
    set(20, 0xDu, mul(0xDu, n[14], n[25])); // 0x1658 MUL.xyw vf20, vf14, vf25 | SQI vf14, (vi08++)
    sqi(14, vi[8]);
    sqi(21, vi[8]); // 0x1660
    t = i16(vi[1]) == i16(vi[2]); // 0x1668 IBEQ vi01, vi02, 0x1688
    clipShift2(20, 14); // 0x1670 CLIPw.xyz vf20.xyz, vf14.w | IADDIU vi02, vi00, 0xC0
    vi[2] = 0xC0;
    // Stalls: 0x1640 reads vf14 three pairs after 0x1628 wrote it, 0x1658 the vf14 of 0x1640, 0x1660 the vf21 of 0x1650.
    cyc += 8u + 3u;
    if (t)
        goto minusZNext;
minusZKeep:
    sqi(18, vi[8]); // 0x1678
    clipShift2(9, 18); // 0x1680 CLIPw.xyz vf09.xyz, vf18.w | SQI vf19, (vi08++)
    sqi(19, vi[8]);
    cyc += 2u;
minusZNext:
    set(18, 0xFu, add(0xFu, n[8], bcast<0u>(vf0))); // 0x1688 ADDx vf18, vf08, vf00x | IBNE vi03, vi04, 0x15F0
    t = vi[3] != vi[4];
    set(20, 0x1u, sub(0x1u, n[8], bcast<3u>(n[16]))); // 0x1690 SUBw.w vf20.w, vf08.w, vf16w | MOVE vf17, vf19
    move(17, 19, 0xFu);
    cyc += 2u;
    if (t)
        goto minusZEdge;
    t = vi[8] == vi[4]; // 0x1698 IBEQ vi08, vi04, 0x1E18 (nothing left)
    load(16, 0xFu, vi[8], -2); // 0x16A0
    cyc += 2u;
    if (t)
        goto reject;
    clipPre = clip; // the CLIPs are long done here

plusZ:
    // 0x16A8: FCAND vi01, 0x7DF7DF | 0x16B0 IBEQ vi01, vi00, 0x1B20 (no flag left: out)
    vi[1] = (clipPre & 0x7DF7DFu) != 0u ? 1 : 0;
    t = vi[1] == 0;
    // 0x16B8: SUBw.y vf06.y, vf00.y, vf18w | FCOR vi01, 0xBEFBEF
    set(6, 0x4u, sub(0x4u, vf0, bcast<3u>(n[18])));
    vi[1] = ((clipPre | 0xBEFBEFu) & 0xFFFFFFu) == 0xFFFFFFu ? 1 : 0;
    cyc += 3u;
    if (t)
        goto output;
    // 0x16C0: SUBw.x vf06.x, vf00.x, vf16w | IBNE vi01, vi00, 0x1E18
    set(6, 0x8u, sub(0x8u, vf0, bcast<3u>(n[16])));
    t = vi[1] != 0;
    vi[1] = (clip & 0x410410u) != 0u ? 1 : 0; // 0x16C8 FCAND vi01, 0x410410 (0x15E0's CLIP is seen now)
    cyc += 2u;
    if (t)
        goto reject;
    t = vi[1] == 0; // 0x16D0 IBEQ vi01, vi00, 0x1790
    load(17, 0xFu, vi[8], -1); // 0x16D8
    cyc += 2u;
    if (t)
    {
        stage = 0u;
        headerDone = false;
        goto stageXY;
    }
    set(20, 0x4u, sub(0x4u, n[6], bcast<0u>(n[6]))); // 0x16E0 SUBx.y vf20.y, vf06.y, vf06x | IADDIU vi04, vi08, 0
    vi[4] = vi[8];
    ++cyc;
plusZEdge:
    if (++guard > 4096u || cyc + kBudgetSlack > ctx.budget || gifPending(vi[8], 4u))
    {
        exitPc = shift + 0x16E8u;
        goto leave;
    }
    set(7, 0xCu, addMac(0xCu, n[6], bcast<3u>(n[26]))); // 0x16E8 ADDw.xy vf07.xy, vf06.xy, vf26w | LQ vf08, 2(vi03)
    load(8, 0xFu, vi[3], 2);
    set(14, 0xFu, add(0xFu, n[16], bcast<0u>(vf0))); // 0x16F0 ADDx vf14, vf16, vf00x | LQ vf19, 1(vi03)
    load(19, 0xFu, vi[3], 1);
    set(16, 0xFu, add(0xFu, n[18], bcast<0u>(vf0))); // 0x16F8 ADDx vf16, vf18, vf00x | IADDIU vi03, vi03, 2
    vi[3] = i16(vi[3] + 2);
    set(6, 0x8u, add(0x8u, vf0, bcast<1u>(n[6]))); // 0x1700 ADDy.x vf06.x, vf00.x, vf06y | DIV Q, vf00.w, vf20.y
    qClip = divide(laneF<1u>(r[20]));
    set(6, 0x4u, sub(0x4u, vf0, bcast<3u>(n[8]))); // 0x1708 SUBw.y vf06.y, vf00.y, vf08w | FMAND vi01, vi02
    vi[1] = i16(static_cast<int32_t>(macEdge & static_cast<uint16_t>(vi[2])));
    set(ACC, 0xFu, mul(0xFu, n[14], bcast<1u>(n[7]))); // 0x1710 MULAy ACC, vf14, vf07y | IBEQ vi01, vi02, 0x1770
    t = i16(vi[1]) == i16(vi[2]);
    store(14, 0xFu, vi[8], 0); // 0x1718 MSUBx vf14, vf16, vf07x | SQ vf14, 0(vi08): the store takes the old vf14
    set(14, 0xFu, msub(0xFu, n[16], bcast<0u>(n[7]), n[ACC]));
    cyc += 7u;
    if (t)
        goto plusZNext;
    set(ACC, 0xFu, mul(0xFu, n[17], bcast<1u>(n[7]))); // 0x1720 MULAy ACC, vf17, vf07y | SQ vf17, 1(vi08)
    store(17, 0xFu, vi[8], 1);
    set(21, 0xFu, msub(0xFu, n[19], bcast<0u>(n[7]), n[ACC])); // 0x1728 MSUBx vf21 | IBEQ vi01, vi00, 0x1770
    t = vi[1] == 0;
    vi[8] = i16(vi[8] + 2); // 0x1730
    cyc += 3u;
    if (t)
        goto plusZNext;
    set(14, 0xFu, mul(0xFu, n[14], qClip)); // 0x1738 MULq vf14 | IADDIU vi02, vi00, 0x40
    vi[2] = 0x40;
    set(21, 0xFu, mul(0xFu, n[21], qClip)); // 0x1740 MULq vf21
    t = i16(vi[1]) == i16(vi[2]); // 0x1748 IBEQ vi01, vi02, 0x1760
    vi[2] = 0xC0; // 0x1750
    cyc += 4u + 1u; // stall: 0x1740 reads vf21 three pairs after 0x1728 wrote it
    if (!t)
    {
        vi[8] = i16(vi[8] - 2); // 0x1758
        ++cyc;
    }
    sqi(14, vi[8]); // 0x1760
    sqi(21, vi[8]); // 0x1768
    cyc += 2u;
plusZNext:
    set(18, 0xFu, add(0xFu, n[8], bcast<0u>(vf0))); // 0x1770 ADDx vf18, vf08, vf00x | IBNE vi03, vi04, 0x16E8
    t = vi[3] != vi[4];
    set(20, 0x4u, sub(0x4u, n[6], bcast<0u>(n[6]))); // 0x1778 SUBx.y vf20.y, vf06.y, vf06x | MOVE vf17, vf19
    move(17, 19, 0xFu);
    cyc += 2u;
    if (t)
        goto plusZEdge;
    load(16, 0xFu, vi[8], -2); // 0x1780
    stage = 0u;
    goto stageEnd; // 0x1788 IBEQ vi08, vi04, 0x1E18, the next stage's first pair in its delay slot

stageXY:
    // -y (0x1790), +y (0x1878), -x (0x1960), +x (0x1A48): the same code with other masks, sign and component.
    {
        static constexpr uint32_t kAny[4] = {0x3CF3CFu, 0x1C71C7u, 0x0C30C3u, 0x041041u};
        static constexpr uint32_t kAll[4] = {0xDF7DF7u, 0xEFBEFBu, 0xF7DF7Du, 0xFBEFBEu};
        static constexpr uint32_t kSome[4] = {0x208208u, 0x104104u, 0x082082u, 0x041041u};
        // PS2X_VU1_NATIVE_DEADSKIP, part 2: a header whose plane no vertex is outside of (FCAND some = 0) only passes
        // on to the next stage, and the next header writes what it wrote (ACC.y, vf06.y, ACC.x, vf06.x, vi01) before
        // anything reads it; only its LQ vf17, -1(vi08) can stay (the next header rejects before its own), so it is
        // loaded here. With a later plane crossed (some vertex outside), FCAND any is 1 and FCOR all is 0 in every
        // header passed, so the polygon goes on to the first stage whose plane it crosses: its header runs at once,
        // with the cycles of the ones passed (7 pairs each; 6 for one whose first pair ran in the delay slot before).
        if (deadSkip() && stage < 3u && (clip & kSome[stage]) == 0u && (clip & kAny[stage]) != 0u)
        {
            uint32_t to = stage + 1u;
            while (to < 3u && (clip & kSome[to]) == 0u)
                ++to;
            cyc += (to - stage) * 7u - (headerDone ? 1u : 0u);
            load(17, 0xFu, vi[8], -1);
            if (nativeLog())
            {
                deadCounters(0u).jumps.fetch_add(1u, std::memory_order_relaxed);
                deadCounters(0u).headers.fetch_add(to - stage, std::memory_order_relaxed);
            }
            stage = to;
            headerDone = false;
        }
        const uint32_t coef = stage < 2u ? 27u : 26u;
        const uint32_t comp = stage < 2u ? 1u : 0u;
        const bool minus = (stage & 1u) != 0u;
        const auto acc = [&](uint32_t dest, __m128 s, __m128 tt) TOA_INLINE_LAMBDA { return minus ? msub(dest, s, tt, n[ACC]) : madd(dest, s, tt, n[ACC]); };
        if (!headerDone)
        {
            set(ACC, 0x4u, add(0x4u, vf0, bcast<3u>(n[18]))); // ADDAw.y ACC.y, vf00.y, vf18w | FCAND vi01, any
            vi[1] = (clip & kAny[stage]) != 0u ? 1 : 0;
            ++cyc;
        }
        set(6, 0x4u, acc(0x4u, n[coef], lane(n[18], comp))); // MADD/MSUB.y vf06.y | IBEQ vi01, vi00, 0x1B20
        t = vi[1] == 0;
        set(ACC, 0x8u, add(0x8u, vf0, bcast<3u>(n[16]))); // ADDAw.x ACC.x, vf00.x, vf16w | FCOR vi01, all
        vi[1] = ((clip | kAll[stage]) & 0xFFFFFFu) == 0xFFFFFFu ? 1 : 0;
        cyc += 2u;
        if (t)
            goto output;
        set(6, 0x8u, acc(0x8u, n[coef], lane(n[16], comp))); // MADD/MSUB.x vf06.x | IBNE vi01, vi00, 0x1E18
        t = vi[1] != 0;
        vi[1] = (clip & kSome[stage]) != 0u ? 1 : 0; // FCAND vi01, some
        cyc += 2u;
        if (t)
            goto reject;
        t = vi[1] == 0; // IBEQ vi01, vi00, the next stage (after +x: 0x1B20)
        load(17, 0xFu, vi[8], -1);
        cyc += 2u;
        if (t)
        {
            if (stage == 3u)
                goto output;
            ++stage;
            headerDone = false;
            goto stageXY;
        }
        set(20, 0x4u, sub(0x4u, n[6], bcast<0u>(n[6]))); // SUBx.y vf20.y, vf06.y, vf06x | IADDIU vi04, vi08, 0
        vi[4] = vi[8];
        ++cyc;
        const bool skipEdges = edgeSkip();
        bool edgeDeferred = false;
        // PS2X_VU1_NATIVE_DEADSKIP (see deadSkip): a triangle wholly outside the plane. Edge e (0-2) starts with the
        // distances of its ends in vf06.x and vf06.y, loads the next vertex from vi03 + 2e + 2 (vf08; its distance
        // becomes vf06.y) and the qword before it (vf19). All three edges have both ends outside when the two at the
        // start and the first two loaded vertices' distances are below zero (as the MAC sign bits FMAND reads say;
        // a distance of zero runs the loop). The edge-skip counters leave these edges out.
        bool deadTaken = false;
        if (deadSkip())
        {
            DeadCounters &dc = deadCounters(0u);
            const bool log = nativeLog();
            if (log)
                dc.loops.fetch_add(1u, std::memory_order_relaxed);
            if (i16(vi[4] - vi[3]) == 6 && (vi[2] & ~0xC0) == 0)
            {
                if (log)
                    dc.triangles.fetch_add(1u, std::memory_order_relaxed);
                __m128 dist[2];
                bool outside = laneF<0u>(n[6]) < 0.0f && laneF<1u>(n[6]) < 0.0f;
                for (int32_t e = 0; e < 2 && outside; ++e)
                {
                    // ADDAw.y ACC.y, vf00.y, vf08w, then MADD/MSUB.y (the result's y; ACC's other lanes are not read)
                    const __m128 p = vnorm(ldq(mem, qaddr(vi[3], 2 * e + 2)));
                    const __m128 a = blendDest(n[ACC], add(0x4u, vf0, bcast<3u>(p)), 0x4u);
                    dist[e] = minus ? msub(0x4u, n[coef], lane(p, comp), a) : madd(0x4u, n[coef], lane(p, comp), a);
                    outside = laneF<1u>(dist[e]) < 0.0f;
                }
                if (outside && log)
                    dc.outside.fetch_add(1u, std::memory_order_relaxed);
                // The loop's checks before each of the three edges: the budget and the guard grow, the GIF part only
                // shrinks, so the first edge's check holds for the other two.
                if (outside && guard + 3u <= 4096u && cyc + 20u + kBudgetSlack <= ctx.budget && !gifPending(vi[8], 4u) &&
                    takeChecks(edgeLeaveEvery(), edgeLeaveChecks(), 3u))
                {
                    if (log)
                        dc.taken.fetch_add(1u, std::memory_order_relaxed);
                    deadTaken = true;
                    guard += 3u;
                    // DIV Q, vf00.w, vf20.y without the division (the status bits of a denominator that is not zero:
                    // none; a zero one divides).
                    const auto deadDiv = [&]() TOA_INLINE_LAMBDA
                    {
                        const float den = laneF<1u>(r[20]);
                        uint32_t denBits;
                        std::memcpy(&denBits, &den, sizeof(denBits));
                        if ((denBits & 0x7F800000u) == 0u)
                            qClip = divide(den);
                        else
                            status &= 0xFCFu;
                    };
                    // Edges 1 and 2: what a later edge reads (vf06, vf16, vf18, vf20.y; vf17 below), and edge 2's
                    // SQ vf14, 0(vi08): vi03 + 6 is vi08 (vi04), so edge 3 loads it back.
                    for (int32_t e = 0; e < 2; ++e)
                    {
                        if (e == 1)
                        {
                            cyc += 10u;
                            set(14, 0xFu, add(0xFu, n[16], bcast<0u>(vf0))); // ADDx vf14, vf16, vf00x
                            store(14, 0xFu, vi[8], 0);
                        }
                        set(16, 0xFu, add(0xFu, n[18], bcast<0u>(vf0)));       // ADDx vf16, vf18, vf00x
                        set(6, 0x8u, add(0x8u, vf0, bcast<1u>(n[6])));         // ADDy.x vf06.x, vf00.x, vf06y
                        deadDiv();                                              // DIV Q, vf00.w, vf20.y
                        set(6, 0x4u, dist[e]);                                  // MADD/MSUB.y vf06.y
                        set(18, 0xFu, add(0xFu, vnorm(ldq(mem, qaddr(vi[3], 2 * e + 2))), bcast<0u>(vf0))); // ADDx vf18, vf08
                        set(20, 0x4u, sub(0x4u, n[6], bcast<0u>(n[6])));       // SUBx.y vf20.y, vf06.y, vf06x
                    }
                    load(17, 0xFu, vi[3], 3); // MOVE vf17, vf19 of edge 2
                    // Edge 3, as the loop's edge with both ends outside.
                    cyc += 10u;
                    set(7, 0xCu, add(0xCu, n[6], vf0)); // ADD.xy vf07.xy, vf06.xy, vf00.xy: both below zero
                    macEdge = 0xC0u;
                    load(8, 0xFu, vi[3], 6);
                    set(14, 0xFu, add(0xFu, n[16], bcast<0u>(vf0)));
                    load(19, 0xFu, vi[3], 5);
                    set(16, 0xFu, add(0xFu, n[18], bcast<0u>(vf0)));
                    vi[3] = i16(vi[3] + 6);
                    set(6, 0x8u, add(0x8u, vf0, bcast<1u>(n[6])));
                    deadDiv();
                    set(ACC, 0x4u, add(0x4u, vf0, bcast<3u>(n[8])));
                    vi[1] = i16(static_cast<int32_t>(macEdge & static_cast<uint16_t>(vi[2])));
                    set(6, 0x4u, acc(0x4u, n[coef], lane(n[8], comp)));
                    store(14, 0xFu, vi[8], 0);
                    set(ACC, 0xFu, mul(0xFu, n[14], bcast<1u>(n[7])));
                    set(14, 0xFu, msub(0xFu, n[16], bcast<0u>(n[7]), n[ACC]));
                    store(17, 0xFu, vi[8], 1);
                    set(18, 0xFu, add(0xFu, n[8], bcast<0u>(vf0)));
                    set(20, 0x4u, sub(0x4u, n[6], bcast<0u>(n[6])));
                    move(17, 19, 0xFu);
                    cyc += 10u;
                    t = false;
                }
            }
        }
        for (; !deadTaken;)
        {
            if (++guard > 4096u || cyc + kBudgetSlack > ctx.budget || gifPending(vi[8], 4u) || edgeLeave())
            {
                if (edgeDeferred)
                {
                    // The edge before left these out (PS2X_VU1_NATIVE_EDGESKIP); vf14, vf16 and vf07 are still its.
                    set(ACC, 0xFu, mul(0xFu, n[14], bcast<1u>(n[7])));
                    set(14, 0xFu, msub(0xFu, n[16], bcast<0u>(n[7]), n[ACC]));
                    if (stripCounting())
                        ++stripCounters().edgesFilled;
                }
                exitPc = shift + 0x17D0u + stage * 0xE8u;
                goto leave;
            }
            edgeDeferred = false;
            set(7, 0xCu, addMac(0xCu, n[6], vf0)); // ADD.xy vf07.xy, vf06.xy, vf00.xy | LQ vf08, 2(vi03)
            load(8, 0xFu, vi[3], 2);
            set(14, 0xFu, add(0xFu, n[16], bcast<0u>(vf0))); // ADDx vf14, vf16, vf00x | LQ vf19, 1(vi03)
            load(19, 0xFu, vi[3], 1);
            set(16, 0xFu, add(0xFu, n[18], bcast<0u>(vf0))); // ADDx vf16, vf18, vf00x | IADDIU vi03, vi03, 2
            vi[3] = i16(vi[3] + 2);
            set(6, 0x8u, add(0x8u, vf0, bcast<1u>(n[6]))); // ADDy.x vf06.x, vf00.x, vf06y | DIV Q, vf00.w, vf20.y
            // Q is read only by a crossing edge's MULq. With the skip the division waits for that; the status takes
            // the DIV's bits here: none for a denominator that is not zero (a zero one divides at once).
            bool qDeferred = false;
            if (skipEdges)
            {
                const float den = laneF<1u>(r[20]);
                uint32_t denBits;
                std::memcpy(&denBits, &den, sizeof(denBits));
                qDeferred = (denBits & 0x7F800000u) != 0u;
            }
            if (qDeferred)
                status &= 0xFCFu;
            else
                qClip = divide(laneF<1u>(r[20]));
            if (skipEdges && stripCounting())
            {
                ++stripCounters().edges;
                if (qDeferred)
                    ++stripCounters().edgesNoDiv;
            }
            set(ACC, 0x4u, add(0x4u, vf0, bcast<3u>(n[8]))); // ADDAw.y ACC.y, vf00.y, vf08w | FMAND vi01, vi02
            vi[1] = i16(static_cast<int32_t>(macEdge & static_cast<uint16_t>(vi[2])));
            set(6, 0x4u, acc(0x4u, n[coef], lane(n[8], comp))); // MADD/MSUB.y vf06.y | SQ vf14, 0(vi08)
            store(14, 0xFu, vi[8], 0);
            t = i16(vi[1]) == i16(vi[2]); // IBEQ vi01, vi02, next
            // Both ends outside and another edge after this one: that edge writes vf14 and ACC before it reads them
            // (ACC.y, which its MADD/MSUB.y reads, by its ADDAw.y), so the two FMACs wait for a hand-over, if any.
            if (skipEdges && t && vi[3] != vi[4])
            {
                edgeDeferred = true;
                if (stripCounting())
                    ++stripCounters().edgesDeferred;
            }
            else
            {
                set(ACC, 0xFu, mul(0xFu, n[14], bcast<1u>(n[7]))); // MULAy ACC, vf14, vf07y
                set(14, 0xFu, msub(0xFu, n[16], bcast<0u>(n[7]), n[ACC])); // MSUBx vf14, vf16, vf07x | SQ vf17, 1(vi08)
            }
            store(17, 0xFu, vi[8], 1);
            cyc += 8u;
            if (!t)
            {
                set(ACC, 0xFu, mul(0xFu, n[17], bcast<1u>(n[7]))); // MULAy ACC, vf17, vf07y | IBEQ vi01, vi00, next
                t = vi[1] == 0;
                set(21, 0xFu, msub(0xFu, n[19], bcast<0u>(n[7]), n[ACC])); // MSUBx vf21 | IADDIU vi08, vi08, 2
                vi[8] = i16(vi[8] + 2);
                cyc += 2u;
                if (!t)
                {
                    if (qDeferred)
                    {
                        qClip = divide(laneF<1u>(r[20])); // vf20.y is still the DIV's
                        if (stripCounting())
                            --stripCounters().edgesNoDiv;
                    }
                    set(14, 0xFu, mul(0xFu, n[14], qClip)); // MULq vf14 | IADDIU vi02, vi00, 0x40
                    vi[2] = 0x40;
                    set(21, 0xFu, mul(0xFu, n[21], qClip)); // MULq vf21
                    t = i16(vi[1]) == i16(vi[2]);           // IBEQ vi01, vi02
                    vi[2] = 0xC0;
                    // Stalls: the MULq vf14 reads vf14 three pairs after the MSUBx wrote it, the MULq vf21 the vf21 of
                    // the MSUBx two pairs (and the stall) before it.
                    cyc += 4u + 2u;
                    if (!t)
                    {
                        vi[8] = i16(vi[8] - 2);
                        ++cyc;
                    }
                    sqi(14, vi[8]);
                    sqi(21, vi[8]);
                    cyc += 2u;
                }
            }
            set(18, 0xFu, add(0xFu, n[8], bcast<0u>(vf0))); // ADDx vf18, vf08, vf00x | IBNE vi03, vi04, the loop
            t = vi[3] != vi[4];
            set(20, 0x4u, sub(0x4u, n[6], bcast<0u>(n[6]))); // SUBx.y vf20.y, vf06.y, vf06x | MOVE vf17, vf19
            move(17, 19, 0xFu);
            cyc += 2u;
            if (!t)
                break;
        }
        if (stage == 3u)
            goto output; // 0x1B18 falls into 0x1B20
        load(16, 0xFu, vi[8], -2); // LQ vf16, -2(vi08)
        ++stage;
    }
stageEnd:
    // IBEQ vi08, vi04, 0x1E18; its delay slot is the first pair of the stage `stage`.
    t = vi[8] == vi[4];
    set(ACC, 0x4u, add(0x4u, vf0, bcast<3u>(n[18])));
    vi[1] = (clip & (stage == 0u ? 0x3CF3CFu : stage == 1u ? 0x1C71C7u : stage == 2u ? 0x0C30C3u : 0x041041u)) != 0u ? 1 : 0;
    cyc += 3u;
    if (t)
        goto reject;
    headerDone = true;
    goto stageXY;

output:
    // 0x1B20: the polygon from vi04 to vi08 goes out as a strip, ends taken alternately (ADC on the first two).
    set(21, 0x2u, add(0x2u, n[31], vf0)); // ADD.z vf21.z, vf31.z, vf00.z | IBEQ vi08, vi04, 0x1E18
    t = vi[8] == vi[4];
    set(14, 0x2u, add(0x2u, n[31], vf0)); // 0x1B28 ADD.z vf14.z, vf31.z, vf00.z | LQI.xyw vf21, (vi04++)
    lqi(21, 0xDu, vi[4]);
    cyc += 2u;
    if (t)
        goto reject;
    set(ACC, 0x2u, mul(0x2u, n[25], bcast<3u>(n[15]))); // 0x1B30 MULAw.z ACC.z, vf25.z, vf15w | LQI vf18, (vi04++)
    lqi(18, 0xFu, vi[4]);
    set(24, 0x2u, madd(0x2u, n[26], bcast<3u>(vf0), n[ACC])); // 0x1B38 MADDw.z vf24.z | LQ vf06, -7(vi06)
    load(6, 0xFu, vi[6], -7);
    set(24, 0xDu, mul(0xDu, n[15], n[25])); // 0x1B40 MUL.xyw vf24, vf15, vf25 | LQ vf07, -3(vi06)
    load(7, 0xFu, vi[6], -3);
    set(3, 0xFu, add(0xFu, n[4], bcast<0u>(vf0))); // 0x1B48 ADDx vf03, vf04, vf00x | LQ vf08, 1(vi06)
    load(8, 0xFu, vi[6], 1);
    set(ACC, 0x1u, mul(0x1u, n[21], bcast<2u>(n[23]))); // 0x1B50 MULAz.w ACC.w, vf21.w, vf23z | DIV Q, vf00.w, vf21.w
    qFan = divide(laneF<3u>(r[21]));
    set(17, 0x1u, msub(0x1u, n[23], bcast<2u>(n[23]), n[ACC])); // 0x1B58 MSUBz.w vf17.w | MR32.z vf12.z, vf00.z
    mr32(12, 0u, 0x2u);
    set(ACC, 0xDu, mul(0xDu, n[6], bcast<1u>(n[18]))); // 0x1B60 MULAy.xyw ACC, vf06, vf18y | IADDIU vi11, vi00, 0x4000
    vi[11] = 0x4000;
    set(ACC, 0xDu, madd(0xDu, n[7], bcast<2u>(n[18]), n[ACC])); // 0x1B68 MADDAz.xyw ACC, vf07, vf18z | IADD vi11
    vi[11] = i16(vi[11] + vi[11]);
    set(12, 0xDu, madd(0xDu, n[8], bcast<3u>(n[18]), n[ACC])); // 0x1B70 MADDw.xyw vf12, vf08, vf18w | LQ vf09, -6(vi06)
    load(9, 0xFu, vi[6], -6);
    set(17, 0x1u, _mm_min_ps(n[17], iN(vu))); // 0x1B78 MINIi.w vf17.w | LQ vf10, -2(vi06)
    load(10, 0xFu, vi[6], -2);
    set(ACC, 0xFu, add(0xFu, n[2], bcast<0u>(vf0))); // 0x1B80 ADDAx ACC, vf02, vf00x | LQ vf11, 2(vi06)
    load(11, 0xFu, vi[6], 2);
    set(17, 0xEu, madd(0xEu, n[21], qFan, n[ACC])); // 0x1B88 MADDq.xyz vf17, vf21, Q | LQD vf20, (--vi08)
    lqd(20, 0xFu, vi[8]);
    set(12, 0xEu, mul(0xEu, n[12], qFan)); // 0x1B90 MULq.xyz vf12 | LQD.xyw vf14, (--vi08)
    lqd(14, 0xDu, vi[8]);
    set(17, 0x1u, _mm_max_ps(n[17], n[2])); // 0x1B98 MAX.w vf17.w, vf17.w, vf02.w | ISUB vi15, vi08, vi04
    vi[15] = i16(vi[8] - vi[4]);
    set(ACC, 0xFu, mul(0xFu, n[9], bcast<1u>(n[18]))); // 0x1BA0 MULAy ACC, vf09, vf18y | IADDIU vi05, vi00, 1
    vi[5] = 1;
    set(ACC, 0xFu, madd(0xFu, n[10], bcast<2u>(n[18]), n[ACC])); // 0x1BA8 MADDAz ACC, vf10, vf18z | IADDIU vi06, vi06, 4
    vi[6] = i16(vi[6] + 4);
    set(13, 0xFu, madd(0xFu, n[11], bcast<3u>(n[18]), n[ACC])); // 0x1BB0 MADDw vf13, vf11, vf18w | IADDIU vi03, vi14, 0x8B
    vi[3] = i16(vi[14] + clipIn);
    if (stripDebug())
    {
        std::fprintf(stderr, "F");
        for (const uint32_t reg : {6u, 7u, 8u, 12u, 17u, 18u, 21u, 32u})
        {
            uint32_t w[4], m[4];
            std::memcpy(w, &r[reg], 16u);
            std::memcpy(m, &n[reg], 16u);
            std::fprintf(stderr, " vf%u=%08x,%08x,%08x,%08x", reg, w[0], w[1], w[2], w[3]);
            if (std::memcmp(w, m, 16u) != 0)
                std::fprintf(stderr, "(n %08x,%08x,%08x,%08x)", m[0], m[1], m[2], m[3]);
        }
        std::fprintf(stderr, "\n");
    }
    set(17, 0xFu, ftoi<4u>(n[17])); // 0x1BB8 FTOI4 vf17
    cyc += 18u;
    for (;;)
    {
        if (++guard > 4096u || cyc + kBudgetSlack > ctx.budget || gifPending(vi[7], 6u)) // two vertices: 6 from vi07
        {
            exitPc = shift + 0x1BC0u;
            goto leave;
        }
        set(ACC, 0x1u, mul(0x1u, n[14], bcast<2u>(n[23]))); // 0x1BC0 MULAz.w ACC.w, vf14.w, vf23z | DIV Q, vf00.w, vf14.w
        qFan = divide(laneF<3u>(r[14]));
        set(19, 0x1u, msub(0x1u, n[23], bcast<2u>(n[23]), n[ACC])); // 0x1BC8 MSUBz.w vf19.w | MR32.z vf16.z, vf00.z
        mr32(16, 0u, 0x2u);
        set(13, 0xFu, ftoi<0u>(n[13])); // 0x1BD0 FTOI0 vf13 | IADDIU vi09, vi09, 1
        vi[9] = i16(vi[9] + 1);
        set(ACC, 0xDu, mul(0xDu, n[6], bcast<1u>(n[20]))); // 0x1BD8 MULAy.xyw ACC, vf06, vf20y | MTIR vi01, vf17.w
        vi[1] = i16(static_cast<int32_t>(static_cast<uint32_t>(_mm_extract_ps(r[17], 3)) & 0xFFFFu));
        set(ACC, 0xDu, madd(0xDu, n[7], bcast<2u>(n[20]), n[ACC])); // 0x1BE0 MADDAz.xyw ACC, vf07, vf20z | SQ vf12, 0(vi07)
        store(12, 0xFu, vi[7], 0);
        set(16, 0xDu, madd(0xDu, n[8], bcast<3u>(n[20]), n[ACC])); // 0x1BE8 MADDw.xyw vf16 | SQ.xyz vf17, 2(vi07)
        store(17, 0xEu, vi[7], 2);
        set(19, 0x1u, _mm_min_ps(n[19], iN(vu))); // 0x1BF0 MINIi.w vf19.w | SQ vf13, 1(vi07)
        store(13, 0xFu, vi[7], 1);
        set(ACC, 0xFu, add(0xFu, n[2], bcast<0u>(vf0))); // 0x1BF8 ADDAx ACC, vf02, vf00x | IOR vi01, vi01, vi11
        vi[1] = i16(vi[1] | vi[11]);
        set(19, 0xEu, madd(0xEu, n[14], qFan, n[ACC])); // 0x1C00 MADDq.xyz vf19, vf14, Q | IADDIU vi07, vi07, 3
        vi[7] = i16(vi[7] + 3);
        set(16, 0xEu, mul(0xEu, n[16], qFan)); // 0x1C08 MULq.xyz vf16 | IBLTZ vi15, 0x1CB0
        t = i16(vi[15]) < 0;
        set(19, 0x1u, _mm_max_ps(n[19], n[2])); // 0x1C10 MAX.w vf19.w | ISW.w vi01, -1(vi07)
        stw(vu, ctx, cyc, qaddr(vi[7], -1), vi[1], 0x1u);
        cyc += 11u; // 0x1BC0-0x1C10
        if (t)
            break;
        set(ACC, 0xFu, mul(0xFu, n[9], bcast<1u>(n[20]))); // 0x1C18 MULAy ACC, vf09, vf20y | LQI.xyw vf21, (vi04++)
        lqi(21, 0xDu, vi[4]);
        set(ACC, 0xFu, madd(0xFu, n[10], bcast<2u>(n[20]), n[ACC])); // 0x1C20 MADDAz ACC, vf10, vf20z | LQI vf18, (vi04++)
        lqi(18, 0xFu, vi[4]);
        set(13, 0xFu, madd(0xFu, n[11], bcast<3u>(n[20]), n[ACC])); // 0x1C28 MADDw vf13, vf11, vf20w | ISUB vi15, vi08, vi04
        vi[15] = i16(vi[8] - vi[4]);
        set(19, 0xFu, ftoi<4u>(n[19])); // 0x1C30 FTOI4 vf19 | IADDIU vi09, vi09, 1
        vi[9] = i16(vi[9] + 1);
        set(ACC, 0x1u, mul(0x1u, n[21], bcast<2u>(n[23]))); // 0x1C38 MULAz.w ACC.w, vf21.w, vf23z | DIV Q, vf00.w, vf21.w
        qFan = divide(laneF<3u>(r[21]));
        set(17, 0x1u, msub(0x1u, n[23], bcast<2u>(n[23]), n[ACC])); // 0x1C40 MSUBz.w vf17.w | MR32.z vf12.z, vf00.z
        mr32(12, 0u, 0x2u);
        set(13, 0xFu, ftoi<0u>(n[13])); // 0x1C48 FTOI0 vf13 | LQD vf20, (--vi08)
        lqd(20, 0xFu, vi[8]);
        set(ACC, 0xDu, mul(0xDu, n[6], bcast<1u>(n[18]))); // 0x1C50 MULAy.xyw ACC, vf06, vf18y | MTIR vi01, vf19.w
        vi[1] = i16(static_cast<int32_t>(static_cast<uint32_t>(_mm_extract_ps(r[19], 3)) & 0xFFFFu));
        set(ACC, 0xDu, madd(0xDu, n[7], bcast<2u>(n[18]), n[ACC])); // 0x1C58 MADDAz.xyw ACC, vf07, vf18z | SQ vf16, 0(vi07)
        store(16, 0xFu, vi[7], 0);
        set(12, 0xDu, madd(0xDu, n[8], bcast<3u>(n[18]), n[ACC])); // 0x1C60 MADDw.xyw vf12 | SQ.xyz vf19, 2(vi07)
        store(19, 0xEu, vi[7], 2);
        set(17, 0x1u, _mm_min_ps(n[17], iN(vu))); // 0x1C68 MINIi.w vf17.w | SQ vf13, 1(vi07)
        store(13, 0xFu, vi[7], 1);
        set(ACC, 0xFu, add(0xFu, n[2], bcast<0u>(vf0))); // 0x1C70 ADDAx ACC, vf02, vf00x | IOR vi01, vi01, vi11
        vi[1] = i16(vi[1] | vi[11]);
        set(17, 0xEu, madd(0xEu, n[21], qFan, n[ACC])); // 0x1C78 MADDq.xyz vf17, vf21, Q | IADDIU vi07, vi07, 3
        vi[7] = i16(vi[7] + 3);
        set(12, 0xEu, mul(0xEu, n[12], qFan)); // 0x1C80 MULq.xyz vf12 | IBLTZ vi15, 0x1CB0
        t = i16(vi[15]) < 0;
        set(17, 0x1u, _mm_max_ps(n[17], n[2])); // 0x1C88 MAX.w vf17.w | ISW.w vi01, -1(vi07)
        stw(vu, ctx, cyc, qaddr(vi[7], -1), vi[1], 0x1u);
        cyc += 15u; // 0x1C18-0x1C88
        if (t)
            break;
        set(ACC, 0xFu, mul(0xFu, n[9], bcast<1u>(n[18]))); // 0x1C90 MULAy ACC, vf09, vf18y | LQD.xyw vf14, (--vi08)
        lqd(14, 0xDu, vi[8]);
        set(ACC, 0xFu, madd(0xFu, n[10], bcast<2u>(n[18]), n[ACC])); // 0x1C98 MADDAz ACC, vf10, vf18z | IADDIU vi11, vi00, 0
        vi[11] = 0;
        set(13, 0xFu, madd(0xFu, n[11], bcast<3u>(n[18]), n[ACC])); // 0x1CA0 MADDw vf13, vf11, vf18w | B 0x1BC0
        set(17, 0xFu, ftoi<4u>(n[17])); // 0x1CA8 FTOI4 vf17 | ISUB vi15, vi08, vi04
        vi[15] = i16(vi[8] - vi[4]);
        cyc += 4u;
    }
    if (character)
    {
        // 0x2AB0: ILW.w vi15, 1(vi06).w; 0x2AB8: ADDx vf04, vf05, vf00x | B 0x2C58; 0x2AC0: IADDIU vi08, vi14, 0x91
        cullFlag();
        set(4, 0xFu, add(0xFu, n[5], bcast<0u>(vf0)));
        vi[8] = i16(vi[14] + clipOut);
        cyc += 3u;
        goto tail;
    }
    // 0x1CB0: ADDx vf04, vf05, vf00x | B 0x1E40; 0x1CB8: ADDx vf05, vf15, vf00x | IADDIU vi08, vi14, 0x91
    set(4, 0xFu, add(0xFu, n[5], bcast<0u>(vf0)));
    set(5, 0xFu, add(0xFu, n[15], bcast<0u>(vf0)));
    vi[8] = i16(vi[14] + clipOut);
    cyc += 2u;
    goto tail;

reject:
    // 0x1E18: rejected; the next accepted triangle restarts the strip.
    set(ACC, 0x2u, mul(0x2u, n[25], bcast<3u>(n[15])));
    vi[5] = 1;
    if (character)
    {
        // 0x2C38-0x2C50: vi06 first, vf03 by ADDx (not MOVE), the next cull flag; vf05 = vf15 at the tail.
        set(24, 0x2u, madd(0x2u, n[26], bcast<3u>(vf0), n[ACC]));
        vi[6] = i16(vi[6] + 4);
        set(24, 0xDu, mul(0xDu, n[15], n[25]));
        vi[8] = i16(vi[14] + clipOut);
        set(3, 0xFu, add(0xFu, n[4], bcast<0u>(vf0)));
        vi[3] = i16(vi[14] + clipIn);
        set(4, 0xFu, add(0xFu, n[5], bcast<0u>(vf0)));
        cullFlag();
        cyc += 5u;
        goto tail;
    }
    set(24, 0x2u, madd(0x2u, n[26], bcast<3u>(vf0), n[ACC]));
    move(3, 4, 0xFu);
    set(24, 0xDu, mul(0xDu, n[15], n[25]));
    vi[8] = i16(vi[14] + clipOut);
    set(4, 0xFu, add(0xFu, n[5], bcast<0u>(vf0)));
    vi[3] = i16(vi[14] + clipIn);
    set(5, 0xFu, add(0xFu, n[15], bcast<0u>(vf0)));
    vi[6] = i16(vi[6] + 4);
    cyc += 5u;
    goto tail;

leave:
    // Hand over with the state the compiled code would have at exitPc: registers, Q, flags.
    for (uint32_t i = 1; i < 32u; ++i)
    {
        _mm_storeu_ps(vu.m_state.vf[i], r[i]);
        _mm_store_ps(ctx.norm[i], n[i]);
    }
    _mm_storeu_ps(vu.m_state.acc, r[ACC]);
    _mm_store_ps(ctx.norm[ACC], n[ACC]);
    for (uint32_t i = 1; i < 16u; ++i)
        vu.m_state.vi[i] = vi[i];
    _mm_store_ss(&vu.m_state.q, qNext);
    vu.m_fdiv = {};
    vu.m_state.status = status;
    vu.m_state.clip = clip;
    vu.m_workingClip = clip;
    ctx.clipHead = ctx.clipTail;
    for (uint32_t reg = 0; reg < 32u; ++reg)
        for (uint32_t lane = 0; lane < 4u; ++lane)
            vu.m_vfReady[reg][lane] = std::min<uint64_t>(vu.m_vfReady[reg][lane], cyc);
    for (uint32_t reg = 0; reg < 16u; ++reg)
        vu.m_viReady[reg] = std::min<uint64_t>(vu.m_viReady[reg], cyc);
    vu.m_viBranchBackupValid = false;
    if (traceLimit() != 0u && stripCounters().calls.load() <= traceLimit())
        std::fprintf(stderr, "[vu1-native] call %llu: 0x%04x -> 0x%04x vi05=%d vi06=%d vi07=%d vi09=%d vi10=%d vi14=%d clip=%06x cycles %llu\n",
                     static_cast<unsigned long long>(stripCounters().calls.load()), entry, exitPc, vi[5], vi[6], vi[7], vi[9], vi[10],
                     vi[14], clip, static_cast<unsigned long long>(cyc - ctx.cycle));
    ctx.cycle = cyc;
    vu.m_state.pc = exitPc;
    return handOff ? StepResult::Fallback : StepResult::Continue;
    };
    // The lean FMACs need normalized operands: n[] are, so are the DIV results; Q from before the call is checked.
    const float qIn = vu.m_state.q;
    const float qNorm = vu.normalizeOperand(qIn);
    const bool qNormalized = std::memcmp(&qIn, &qNorm, sizeof(float)) == 0;
    return leanClip() && qNormalized ? body(std::true_type{}) : body(std::false_type{});
}

// <clip-buffer>
// The clipper that fills a vertex buffer (images 9c8f..., 4598... and 22 more at 0x1510; 22 others hold the same bytes
// at 0x15B8, its branches are relative): a batch of strip vertices (four qwords each from vi11 to vi10) goes triangle
// by triangle into the buffer at 0x319, four qwords a vertex (the position in clip space with z = 2048 on a strip's
// first two vertices and 0 after, and the vertex's two attribute qwords). A triangle inside the view volume is copied
// (0x1C38), one outside a plane is dropped (0x1CF0), the rest go through the field renderer's clipper planes (the
// same code as fastBlock<kStripClipKey, 0u>'s, 0x10 later, with z kept in the -z pass); the polygon then goes out
// from its two ends alternately with the attributes weighted by the clipper's barycentric coordinates (0x1B30).
// When the buffer has 29 vertices or the batch ends, 0x1D20 calls the output subroutine (0x2778, compiled code) and
// comes back to 0x1510 for the rest. One entry, 0x1510; PS2X_VU1_NATIVE_ENTRIES bit 32768 (off by default; 65536 for
// the copy at 0x15B8). The
// comments of the new parts give 9c8f's addresses, those of the planes the field renderer's.
template <>
VU1InterpreterAccess::StepResult VU1InterpreterAccess::fastBlock<kClipBufferKey, 0u>(VU1Interpreter &vu, Vu1FastCtx &ctx)
{
    const uint32_t base = vu.m_state.pc;
    // The copy at 0x15B8 has its own bit, 65536: no recorded scene enters it (the world map's and the Albiore's
    // images hold it), so it has not run against the compiled code yet.
    if ((base != 0x1510u && base != 0x15B8u) || (enabledEntries() & (base == 0x1510u ? 32768u : 65536u)) == 0u)
        return StepResult::Fallback;
    // The planes' addresses below are the field renderer's (its routine at 0x1520, the planes from 0x15D8; here from
    // base + 0xD8).
    const uint32_t shift = base - 0x1500u;
    // As fastBlock<kStripClipKey, 0u>: the routine runs only while kBudgetSlack more cycles stay within the run's
    // budget, and checks again before each triangle, each clipper edge and each pair of polygon vertices.
    constexpr uint64_t kBudgetSlack = 512u;
    static RoutineCounters counters{"clip to buffer"}; // PS2X_VU1_NATIVE_LOG=1
    const auto refuse = [&]
    {
        countRoutine(counters, false);
        return StepResult::Fallback;
    };
    if (ctx.cycle + kBudgetSlack > ctx.budget)
        return refuse();
    uint8_t *const mem = ctx.mem;
    int32_t vi[16];
    for (uint32_t i = 0; i < 16u; ++i)
        vi[i] = vu.m_state.vi[i];
    // The vertices from vi11 to vi10, four qwords each, at least one triangle: anything else is left to the compiled
    // code. So is an entry that would stall: the init reads vi10, vi11, vi14 and (for its stores) vf17.x and vf19.x
    // from before; every other register is written here first.
    const int32_t end = vi[10];
    if (vi[11] < 0 || end > 0x400 || end - vi[11] < 12 || ((end - vi[11]) & 3) != 0)
        return refuse();
    if (vu.m_viReady[10] > ctx.cycle || vu.m_viReady[11] > ctx.cycle || vu.m_viReady[14] > ctx.cycle)
        return refuse();
    for (uint32_t lane = 0; lane < 4u; ++lane)
        if (vu.m_vfReady[17][lane] > ctx.cycle || vu.m_vfReady[19][lane] > ctx.cycle)
            return refuse();
    countRoutine(counters, true);
    // Tests: PS2X_VU1_NATIVE_CLIP_LEAVE=<n> makes every n-th check below (the init, a triangle, a clipper edge, a
    // polygon round) hand over to the compiled code, as a pending GIF packet or the budget would.
    static const uint32_t leaveEvery = []
    {
        const char *value = std::getenv("PS2X_VU1_NATIVE_CLIP_LEAVE");
        return value && *value ? static_cast<uint32_t>(std::strtoul(value, nullptr, 0)) : 0u;
    }();
    static std::atomic<uint32_t> leaveChecks{0u};
    const auto forced = [&]() TOA_INLINE_LAMBDA
    { return leaveEvery != 0u && leaveChecks.fetch_add(1u, std::memory_order_relaxed) % leaveEvery == leaveEvery - 1u; };

    // The body in two builds, Lean and exact, as fastBlock<kStripClipKey, 0u> (see there). The body keeps its
    // indentation.
    const auto body = [&](auto leanTag) -> StepResult
    {
    constexpr bool kLean = decltype(leanTag)::value;

    // Registers: raw values and the normalized copies FMACs read (ctx.norm); 32 = ACC.
    __m128 r[33], n[33];
    for (uint32_t i = 0; i < 32u; ++i)
    {
        r[i] = _mm_loadu_ps(vu.m_state.vf[i]);
        n[i] = _mm_load_ps(ctx.norm[i]);
    }
    r[32] = _mm_loadu_ps(vu.m_state.acc);
    n[32] = _mm_load_ps(ctx.norm[32]);
    constexpr uint32_t ACC = 32u;
    const __m128 vf0 = kVf0();
    uint64_t cyc = ctx.cycle;
    const auto set = [&](uint32_t reg, uint32_t dest, __m128 value) TOA_INLINE_LAMBDA
    {
        r[reg] = blendDest(r[reg], value, dest);
        n[reg] = blendDest(n[reg], value, dest);
    };
    const auto load = [&](uint32_t reg, uint32_t dest, int32_t base, int32_t imm) TOA_INLINE_LAMBDA { { const __m128 raw = ldq(mem, qaddr(base, imm)); r[reg] = blendDest(r[reg], raw, dest); n[reg] = blendDest(n[reg], vnorm(raw), dest); } };
    const auto store = [&](uint32_t reg, uint32_t dest, int32_t base, int32_t imm) TOA_INLINE_LAMBDA
    { stq(vu, ctx, cyc, qaddr(base, imm), r[reg], dest); };
    // The GIF reads a kicked packet from VU memory while the routine runs, a qword every two cycles. The routine's
    // stores carry the cycle of their block's start, earlier than the compiled code's, so a store into the part the
    // GIF has still to read can reach the GIF where the compiled code's would not (a packet that runs into the buffer
    // being filled: only a perturbed GIF tag does that). Each stretch of stores (the init, a triangle, a clipper edge,
    // a pair of output vertices, the tag) first checks that the qwords it may write lie outside that part, and is left
    // to the compiled code where they might not. The part only shrinks, so the check holds for the stretch's later
    // stores. A packet whose end tag the GIF has not read yet counts as all of VU memory.
    const auto gifPending = [&](int32_t from, uint32_t count) -> bool
    {
        xgkickSync(vu, ctx, cyc);
        const VU1Interpreter::XgkickPipeline &x = vu.m_xgkick;
        if (!x.active)
            return false;
        if (x.totalBytes == 0u || x.totalBytes < x.copiedBytes || ((x.totalBytes - x.copiedBytes) >> 4) >= 0x400u)
            return true;
        const uint32_t left = (x.totalBytes - x.copiedBytes) >> 4;
        const uint32_t start = ((x.sourceAddress + x.copiedBytes) >> 4) & 0x3FFu;
        const uint32_t at = static_cast<uint32_t>(from) & 0x3FFu;
        return ((at - start) & 0x3FFu) < left || ((start - at) & 0x3FFu) < count;
    };
    const auto add = [&](uint32_t dest, __m128 s, __m128 t) TOA_INLINE_LAMBDA
    {
        if constexpr (kLean)
            return vu1_lean::add(s, t);
        else
        {
            __m128 unused;
            FmacFlags flags;
            return fmacF<FK::Add>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused, flags);
        }
    };
    const auto sub = [&](uint32_t dest, __m128 s, __m128 t) TOA_INLINE_LAMBDA
    {
        if constexpr (kLean)
            return vu1_lean::sub(s, t);
        else
        {
            __m128 unused;
            FmacFlags flags;
            return fmacF<FK::Sub>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused, flags);
        }
    };
    const auto mul = [&](uint32_t dest, __m128 s, __m128 t) TOA_INLINE_LAMBDA
    {
        if constexpr (kLean)
            return vu1_lean::mul(s, t);
        else
        {
            __m128 unused;
            FmacFlags flags;
            return fmacF<FK::Mul>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused, flags);
        }
    };
    const auto madd = [&](uint32_t dest, __m128 s, __m128 t, __m128 a) TOA_INLINE_LAMBDA
    {
        if constexpr (kLean)
        {
            __m128 value;
            if (vu1_lean::productSum<false>(s, t, a, kRev4[dest], value))
                return value;
        }
        __m128 unused;
        FmacFlags flags;
        return fmacF<FK::Madd>(vu, ctx, cyc, dest, s, t, a, unused, flags);
    };
    const auto msub = [&](uint32_t dest, __m128 s, __m128 t, __m128 a) TOA_INLINE_LAMBDA
    {
        if constexpr (kLean)
        {
            __m128 value;
            if (vu1_lean::productSum<true>(s, t, a, kRev4[dest], value))
                return value;
        }
        __m128 unused;
        FmacFlags flags;
        return fmacF<FK::Msub>(vu, ctx, cyc, dest, s, t, a, unused, flags);
    };
    // The clipper's edge tests read the MAC flags of one ADD/SUB (FMAND four cycles later).
    uint32_t macEdge = 0u;
    const auto addMac = [&](uint32_t dest, __m128 s, __m128 t) TOA_INLINE_LAMBDA
    {
        __m128 unused;
        FmacFlags flags;
        const __m128 value = fmacF<FK::Add>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused, flags);
        macEdge = flags.mac;
        return value;
    };
    const auto subMac = [&](uint32_t dest, __m128 s, __m128 t) TOA_INLINE_LAMBDA
    {
        __m128 unused;
        FmacFlags flags;
        const __m128 value = fmacF<FK::Sub>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused, flags);
        macEdge = flags.mac;
        return value;
    };
    const auto move = [&](uint32_t to, uint32_t from, uint32_t dest) TOA_INLINE_LAMBDA
    {
        r[to] = blendDest(r[to], r[from], dest);
        n[to] = blendDest(n[to], n[from], dest);
    };
    // MR32: x <- y, y <- z, z <- w, w <- x.
    const auto mr32 = [&](uint32_t to, uint32_t from, uint32_t dest) TOA_INLINE_LAMBDA
    {
        r[to] = blendDest(r[to], _mm_shuffle_ps(r[from], r[from], _MM_SHUFFLE(0, 3, 2, 1)), dest);
        n[to] = blendDest(n[to], _mm_shuffle_ps(n[from], n[from], _MM_SHUFFLE(0, 3, 2, 1)), dest);
    };
    const auto lane = [](__m128 v, uint32_t component)
    {
        switch (component)
        {
        case 0u:
            return bcast<0u>(v);
        case 1u:
            return bcast<1u>(v);
        case 2u:
            return bcast<2u>(v);
        default:
            return bcast<3u>(v);
        }
    };
    const auto sqi = [&](uint32_t reg, int32_t &base) TOA_INLINE_LAMBDA
    {
        stq(vu, ctx, cyc, qaddr(base, 0), r[reg], 0xFu);
        base = i16(base + 1);
    };
    const auto lqi = [&](uint32_t reg, uint32_t dest, int32_t &base) TOA_INLINE_LAMBDA
    {
        { const __m128 raw = ldq(mem, qaddr(base, 0)); r[reg] = blendDest(r[reg], raw, dest); n[reg] = blendDest(n[reg], vnorm(raw), dest); }
        base = i16(base + 1);
    };
    const auto lqd = [&](uint32_t reg, uint32_t dest, int32_t &base) TOA_INLINE_LAMBDA
    {
        base = i16(base - 1);
        { const __m128 raw = ldq(mem, qaddr(base, 0)); r[reg] = blendDest(r[reg], raw, dest); n[reg] = blendDest(n[reg], vnorm(raw), dest); }
    };

    // Start from settled state: the compiled code's pending flag records and Q.
    commitFlags(vu, ctx, std::numeric_limits<uint64_t>::max() / 2u);
    if (vu.m_fdiv.valid)
        commitDivResult(vu);
    uint32_t status = vu.m_state.status;
    // CLIP shifts into the working clip flags (the visible ones follow 4 cycles later): with no record pending both
    // are the same, and both are written back.
    uint32_t clip = vu.m_workingClip & 0xFFFFFFu;
    const auto clipShift = [&](uint32_t reg) TOA_INLINE_LAMBDA { clip = ((clip << 6) | clipBits(r[reg], r[reg])) & 0xFFFFFFu; };
    const auto clipShift2 = [&](uint32_t fs, uint32_t ft) TOA_INLINE_LAMBDA { clip = ((clip << 6) | clipBits(r[fs], r[ft])) & 0xFFFFFFu; };
    // DIV Q, vf00.w, ft.w (VU1InterpreterAccess::divOp); the status D/I bits as commitDivResult leaves them.
    const auto divide = [&](float denRaw) TOA_INLINE_LAMBDA
    {
        const float num = vu.normalizeOperand(1.0f);
        const float den = vu.normalizeOperand(denRaw);
        uint32_t di = 0u;
        float result;
        if (den == 0.0f)
        {
            di = num == 0.0f ? 0x10u : 0x20u;
            result = std::signbit(num) != std::signbit(den) ? -std::numeric_limits<float>::max() : std::numeric_limits<float>::max();
        }
        else
            result = num / den;
        uint32_t ignored = 0u;
        result = vu.normalizeResult(result, ignored);
        status = (status & 0xFCFu) | di | (di << 6);
        return _mm_set1_ps(result);
    };

    __m128 qClip = _mm_set1_ps(vu.m_state.q); // the last DIV: Q at the hand-over (only the planes' edges divide)
    bool accepted = false, t = false;
    uint32_t exitPc = base;
    uint32_t clipPre = 0u;   // the clip flags before the planes' first CLIP, which the +z tests do not see yet
    uint32_t stage = 0u;     // the x/y clipping stage: -y, +y, -x, +x
    bool headerDone = false; // its first pair already ran in the delay slot of the stage before
    uint32_t guard = 0u;     // triangles, clipper edges and polygon rounds, against a runaway loop
    bool handOff = false;

    // 0x1510-0x15A0: a new buffer; vf03-vf05 = the first triangle, vf15 the vertex after. Its stores: vi14 + 1, + 3,
    // + 5 (the barycentric coordinates of the triangle's corners, the clipper's input). 19 pairs, no stall.
    if (gifPending(vi[14] + 1, 5u) || forced())
    {
        handOff = true;
        goto leave;
    }
    set(25, 0x1u, mul(0x1u, vf0, bcast<3u>(vf0)));          // 0x1510 MULw.w vf25.w, vf00.w, vf00w | LQ vf26, 1021(vi00)
    load(26, 0xFu, 0, 1021);
    set(17, 0x3u, sub(0x3u, vf0, vf0));                      // 0x1518 SUB.zw vf17.zw | LQ vf27, 1022(vi00)
    load(27, 0xFu, 0, 1022);
    set(17, 0x4u, add(0x4u, vf0, bcast<3u>(vf0)));          // 0x1520 ADDw.y vf17.y | LQ vf03, 0(vi11)
    load(3, 0xFu, vi[11], 0);
    set(19, 0x2u, add(0x2u, vf0, bcast<3u>(vf0)));          // 0x1528 ADDw.z vf19.z | LQ vf04, 4(vi11)
    load(4, 0xFu, vi[11], 4);
    mr32(25, 26, 0x8u);                                      // 0x1530 ADDy.x vf26.x, vf00.x, vf26y | MR32.x vf25.x, vf26
    set(26, 0x8u, add(0x8u, vf0, bcast<1u>(n[26])));
    set(25, 0x6u, add(0x6u, vf0, n[27]));                    // 0x1538 ADD.yz vf25.yz, vf00.yz, vf27.yz | LQ vf05, 8(vi11)
    load(5, 0xFu, vi[11], 8);
    set(27, 0x8u, add(0x8u, vf0, bcast<1u>(n[27])));        // 0x1540 ADDy.x vf27.x, vf00.x, vf27y | IADDIU vi02, vi00, 0xC0
    vi[2] = 0xC0;
    set(19, 0x5u, sub(0x5u, vf0, vf0));                      // 0x1548 SUB.yw vf19.yw | ISUBIU vi09, vi00, 0x1D
    vi[9] = -0x1D;
    set(ACC, 0x2u, add(0x2u, vf0, n[26]));                   // 0x1550 ADDA.z ACC.z, vf00.z, vf26.z | IADDIU vi07, vi00, 0x319
    vi[7] = 0x319;
    set(1, 0xDu, mul(0xDu, n[3], n[25]));                    // 0x1558 MUL.xyw vf01, vf03, vf25 | IADDIU vi11, vi11, 8
    vi[11] = i16(vi[11] + 8);
    set(1, 0x2u, madd(0x2u, n[25], bcast<3u>(n[3]), n[ACC])); // 0x1560 MADDw.z vf01.z, vf25.z, vf03w | IADDIU vi05, vi00, 1
    vi[5] = 1;
    set(22, 0xDu, mul(0xDu, n[4], n[25]));                   // 0x1568 MUL.xyw vf22, vf04, vf25 | SQ vf00, 3(vi14)
    stq(vu, ctx, cyc, qaddr(vi[14], 3), vf0, 0xFu);
    set(22, 0x2u, madd(0x2u, n[25], bcast<3u>(n[4]), n[ACC])); // 0x1570 MADDw.z vf22.z | SQ vf17, 5(vi14)
    store(17, 0xFu, vi[14], 5);
    set(24, 0xDu, mul(0xDu, n[5], n[25]));                   // 0x1578 MUL.xyw vf24, vf05, vf25 | SQ vf19, 1(vi14)
    store(19, 0xFu, vi[14], 1);
    set(24, 0x2u, madd(0x2u, n[25], bcast<3u>(n[5]), n[ACC])); // 0x1580 MADDw.z vf24.z | LOI 2048
    set(23, 0x1u, mul(0x1u, vf0, _mm_set1_ps(2048.0f)));     // 0x1588 MULi.w vf23.w, vf00.w, I | LQ vf15, 4(vi11)
    load(15, 0xFu, vi[11], 4);
    clipShift(1);                                            // 0x1590 CLIPw vf01 | IADDIU vi08, vi14, 6
    vi[8] = i16(vi[14] + 6);
    clipShift(22);                                           // 0x1598 CLIPw vf22 | LOI 255
    vu.m_state.i = 255.0f;
    clipShift(24);                                           // 0x15A0 CLIPw vf24
    cyc += 19u;

head:
    // 0x15A8: the triangle vf03-vf05, its clip flags the last three in `clip`. Its stores: vi14 + 2 and + 4, and up
    // to three vertices at vi07 (the planes and the polygon check their own).
    if (++guard > 4096u || cyc + kBudgetSlack > ctx.budget || gifPending(vi[14] + 2, 3u) || gifPending(vi[7], 12u) ||
        forced())
    {
        exitPc = base + 0x98u;
        handOff = true; // to the compiled block, which holds this pair
        goto leave;
    }
    set(1, 0xFu, add(0xFu, n[22], bcast<0u>(vf0)));          // 0x15A8 ADDx vf01, vf22, vf00x | IADDIU vi03, vi14, 0
    vi[3] = vi[14];
    set(22, 0xFu, add(0xFu, n[24], bcast<0u>(vf0)));         // 0x15B0 ADDx vf22, vf24, vf00x | SQ vf03, 4(vi14)
    store(3, 0xFu, vi[14], 4);
    set(ACC, 0x2u, mul(0x2u, n[26], bcast<3u>(vf0)));        // 0x15B8 MULAw.z ACC.z, vf26.z, vf00w | SQ vf05, 2(vi14)
    store(5, 0xFu, vi[14], 2);
    set(24, 0x2u, madd(0x2u, n[25], bcast<3u>(n[15]), n[ACC])); // 0x15C0 MADDw.z vf24.z, vf25.z, vf15w | FCAND vi01, 0x03FFFF
    accepted = (clip & 0x03FFFFu) == 0u;
    set(24, 0xDu, mul(0xDu, n[15], n[25]));                  // 0x15C8 MUL.xyw vf24, vf15, vf25 | IBEQ vi01, vi00, 0x1C38
    set(16, 0xFu, add(0xFu, n[3], bcast<0u>(vf0)));          // 0x15D0 ADDx vf16, vf03, vf00x | FCOR vi01, 0xFDF7DF
    vi[1] = ((clip | 0xFDF7DFu) & 0xFFFFFFu) == 0xFFFFFFu ? 1 : 0;
    cyc += 6u;
    if (accepted)
        goto accept;
    set(6, 0x4u, add(0x4u, vf0, bcast<3u>(n[4])));           // 0x15D8 ADDw.y vf06.y, vf00.y, vf04w | IBNE vi01, vi00, 0x1CF0
    t = vi[1] != 0;                                          // all three behind the near plane: rejected
    set(6, 0x8u, add(0x8u, vf0, bcast<3u>(n[3])));           // 0x15E0 ADDw.x vf06.x, vf00.x, vf03w | FCAND vi01, 0x020820
    vi[1] = (clip & 0x020820u) != 0u ? 1 : 0;
    cyc += 2u;
    if (t)
        goto reject;
    // The clipper (0x15D8-0x1CB8): Sutherland-Hodgman, plane by plane, from the triangle's copy at vi14+0x8B into
    // vi14+0x91 and back, then the polygon goes out as a strip (0x1B20).
    // 0x15D8: ADDx vf18, vf04, vf00x | IBEQ vi01, vi00, 0x16A8 (no -z: skip the near plane)
    set(18, 0xFu, add(0xFu, n[4], bcast<0u>(vf0)));
    t = vi[1] == 0;
    // 0x15E0: CLIPw.xyz vf00.xyz, vf00.w | LQ vf17, -1(vi08)
    clipPre = clip;
    clipShift(0);
    load(17, 0xFu, vi[8], -1);
    cyc += 2u;
    if (t)
        goto plusZ;

    // -z: 0x15E8 SUBw.w vf20.w, vf04.w, vf03w | IADDIU vi04, vi08, 0
    set(20, 0x1u, sub(0x1u, n[4], bcast<3u>(n[3])));
    vi[4] = vi[8];
    ++cyc;
minusZEdge:
    if (++guard > 4096u || cyc + kBudgetSlack > ctx.budget || gifPending(vi[8], 4u) || forced()) // an edge: up to 4 from vi08
    {
        exitPc = shift + 0x15F0u;
        goto leave;
    }
    set(7, 0xCu, subMac(0xCu, n[6], bcast<3u>(n[27]))); // 0x15F0 SUBw.xy vf07.xy, vf06.xy, vf27w
    load(8, 0xFu, vi[3], 2);
    set(6, 0x8u, add(0x8u, vf0, bcast<1u>(n[6]))); // 0x15F8 ADDy.x vf06.x, vf00.x, vf06y
    load(19, 0xFu, vi[3], 1);
    set(9, 0xCu, mul(0xCu, n[18], n[25])); // 0x1600 MUL.xy vf09.xy, vf18.xy, vf25.xy
    vi[3] = i16(vi[3] + 2);
    set(ACC, 0x2u, add(0x2u, vf0, n[26])); // 0x1608 ADDA.z ACC.z, vf00.z, vf26.z | DIV Q, vf00.w, vf20.w
    qClip = divide(laneF<3u>(r[20]));
    set(6, 0x4u, add(0x4u, vf0, bcast<3u>(n[8]))); // 0x1610 ADDw.y vf06.y, vf00.y, vf08w | FMAND vi01, vi02
    vi[1] = i16(static_cast<int32_t>(macEdge & static_cast<uint16_t>(vi[2])));
    set(9, 0x2u, madd(0x2u, n[25], bcast<3u>(n[18]), n[ACC])); // 0x1618 MADDw.z vf09.z, vf25.z, vf18w | IBEQ vi01, vi02
    t = i16(vi[1]) == i16(vi[2]);
    set(ACC, 0xFu, mul(0xFu, n[16], bcast<1u>(n[7]))); // 0x1620 MULAy.xyw ACC, vf16, vf07y | MOVE vf16, vf18
    move(16, 18, 0xFu);
    cyc += 7u;
    if (t)
    {
        cyc += 2u; // 0x1690 reads vf16, which the MOVE in 0x1620 (the branch's delay slot) wrote two pairs before
        goto minusZNext; // both ends outside
    }
    set(14, 0xFu, msub(0xFu, n[18], bcast<0u>(n[7]), n[ACC])); // 0x1628 MSUBx.xyw vf14 | IBEQ vi01, vi00, 0x1678
    t = vi[1] == 0;
    set(ACC, 0xFu, mul(0xFu, n[17], bcast<1u>(n[7]))); // 0x1630 MULAy ACC, vf17, vf07y
    cyc += 2u;
    if (t)
        goto minusZKeep; // both inside
    set(21, 0xFu, msub(0xFu, n[19], bcast<0u>(n[7]), n[ACC])); // 0x1638 MSUBx vf21, vf19, vf07x
    set(14, 0xFu, mul(0xFu, n[14], qClip));                    // 0x1640 MULq.xyw vf14
    set(20, 0x2u, sub(0x2u, vf0, bcast<3u>(n[27])));           // 0x1648 SUBw.z vf20.z, vf00.z, vf27w
    set(21, 0xFu, mul(0xFu, n[21], qClip));                    // 0x1650 MULq vf21 | IADDIU vi02, vi00, 0x40
    vi[2] = 0x40;
    set(20, 0xDu, mul(0xDu, n[14], n[25])); // 0x1658 MUL.xyw vf20, vf14, vf25 | SQI vf14, (vi08++)
    sqi(14, vi[8]);
    sqi(21, vi[8]); // 0x1660
    t = i16(vi[1]) == i16(vi[2]); // 0x1668 IBEQ vi01, vi02, 0x1688
    clipShift2(20, 14); // 0x1670 CLIPw.xyz vf20.xyz, vf14.w | IADDIU vi02, vi00, 0xC0
    vi[2] = 0xC0;
    // Stalls: 0x1640 reads vf14 three pairs after 0x1628 wrote it, 0x1658 the vf14 of 0x1640, 0x1660 the vf21 of 0x1650.
    cyc += 8u + 3u;
    if (t)
        goto minusZNext;
minusZKeep:
    sqi(18, vi[8]); // 0x1678
    clipShift2(9, 18); // 0x1680 CLIPw.xyz vf09.xyz, vf18.w | SQI vf19, (vi08++)
    sqi(19, vi[8]);
    cyc += 2u;
minusZNext:
    set(18, 0xFu, add(0xFu, n[8], bcast<0u>(vf0))); // 0x1688 ADDx vf18, vf08, vf00x | IBNE vi03, vi04, 0x15F0
    t = vi[3] != vi[4];
    set(20, 0x1u, sub(0x1u, n[8], bcast<3u>(n[16]))); // 0x1690 SUBw.w vf20.w, vf08.w, vf16w | MOVE vf17, vf19
    move(17, 19, 0xFu);
    cyc += 2u;
    if (t)
        goto minusZEdge;
    t = vi[8] == vi[4]; // 0x1698 IBEQ vi08, vi04, 0x1E18 (nothing left)
    load(16, 0xFu, vi[8], -2); // 0x16A0
    cyc += 2u;
    if (t)
        goto reject;
    clipPre = clip; // the CLIPs are long done here

plusZ:
    // 0x16A8: FCAND vi01, 0x7DF7DF | 0x16B0 IBEQ vi01, vi00, 0x1B20 (no flag left: out)
    vi[1] = (clipPre & 0x7DF7DFu) != 0u ? 1 : 0;
    t = vi[1] == 0;
    // 0x16B8: SUBw.y vf06.y, vf00.y, vf18w | FCOR vi01, 0xBEFBEF
    set(6, 0x4u, sub(0x4u, vf0, bcast<3u>(n[18])));
    vi[1] = ((clipPre | 0xBEFBEFu) & 0xFFFFFFu) == 0xFFFFFFu ? 1 : 0;
    cyc += 3u;
    if (t)
        goto output;
    // 0x16C0: SUBw.x vf06.x, vf00.x, vf16w | IBNE vi01, vi00, 0x1E18
    set(6, 0x8u, sub(0x8u, vf0, bcast<3u>(n[16])));
    t = vi[1] != 0;
    vi[1] = (clip & 0x410410u) != 0u ? 1 : 0; // 0x16C8 FCAND vi01, 0x410410 (0x15E0's CLIP is seen now)
    cyc += 2u;
    if (t)
        goto reject;
    t = vi[1] == 0; // 0x16D0 IBEQ vi01, vi00, 0x1790
    load(17, 0xFu, vi[8], -1); // 0x16D8
    cyc += 2u;
    if (t)
    {
        stage = 0u;
        headerDone = false;
        goto stageXY;
    }
    set(20, 0x4u, sub(0x4u, n[6], bcast<0u>(n[6]))); // 0x16E0 SUBx.y vf20.y, vf06.y, vf06x | IADDIU vi04, vi08, 0
    vi[4] = vi[8];
    ++cyc;
plusZEdge:
    if (++guard > 4096u || cyc + kBudgetSlack > ctx.budget || gifPending(vi[8], 4u) || forced())
    {
        exitPc = shift + 0x16E8u;
        goto leave;
    }
    set(7, 0xCu, addMac(0xCu, n[6], bcast<3u>(n[26]))); // 0x16E8 ADDw.xy vf07.xy, vf06.xy, vf26w | LQ vf08, 2(vi03)
    load(8, 0xFu, vi[3], 2);
    set(14, 0xFu, add(0xFu, n[16], bcast<0u>(vf0))); // 0x16F0 ADDx vf14, vf16, vf00x | LQ vf19, 1(vi03)
    load(19, 0xFu, vi[3], 1);
    set(16, 0xFu, add(0xFu, n[18], bcast<0u>(vf0))); // 0x16F8 ADDx vf16, vf18, vf00x | IADDIU vi03, vi03, 2
    vi[3] = i16(vi[3] + 2);
    set(6, 0x8u, add(0x8u, vf0, bcast<1u>(n[6]))); // 0x1700 ADDy.x vf06.x, vf00.x, vf06y | DIV Q, vf00.w, vf20.y
    qClip = divide(laneF<1u>(r[20]));
    set(6, 0x4u, sub(0x4u, vf0, bcast<3u>(n[8]))); // 0x1708 SUBw.y vf06.y, vf00.y, vf08w | FMAND vi01, vi02
    vi[1] = i16(static_cast<int32_t>(macEdge & static_cast<uint16_t>(vi[2])));
    set(ACC, 0xFu, mul(0xFu, n[14], bcast<1u>(n[7]))); // 0x1710 MULAy ACC, vf14, vf07y | IBEQ vi01, vi02, 0x1770
    t = i16(vi[1]) == i16(vi[2]);
    store(14, 0xFu, vi[8], 0); // 0x1718 MSUBx vf14, vf16, vf07x | SQ vf14, 0(vi08): the store takes the old vf14
    set(14, 0xFu, msub(0xFu, n[16], bcast<0u>(n[7]), n[ACC]));
    cyc += 7u;
    if (t)
        goto plusZNext;
    set(ACC, 0xFu, mul(0xFu, n[17], bcast<1u>(n[7]))); // 0x1720 MULAy ACC, vf17, vf07y | SQ vf17, 1(vi08)
    store(17, 0xFu, vi[8], 1);
    set(21, 0xFu, msub(0xFu, n[19], bcast<0u>(n[7]), n[ACC])); // 0x1728 MSUBx vf21 | IBEQ vi01, vi00, 0x1770
    t = vi[1] == 0;
    vi[8] = i16(vi[8] + 2); // 0x1730
    cyc += 3u;
    if (t)
        goto plusZNext;
    set(14, 0xFu, mul(0xFu, n[14], qClip)); // 0x1738 MULq vf14 | IADDIU vi02, vi00, 0x40
    vi[2] = 0x40;
    set(21, 0xFu, mul(0xFu, n[21], qClip)); // 0x1740 MULq vf21
    t = i16(vi[1]) == i16(vi[2]); // 0x1748 IBEQ vi01, vi02, 0x1760
    vi[2] = 0xC0; // 0x1750
    cyc += 4u + 1u; // stall: 0x1740 reads vf21 three pairs after 0x1728 wrote it
    if (!t)
    {
        vi[8] = i16(vi[8] - 2); // 0x1758
        ++cyc;
    }
    sqi(14, vi[8]); // 0x1760
    sqi(21, vi[8]); // 0x1768
    cyc += 2u;
plusZNext:
    set(18, 0xFu, add(0xFu, n[8], bcast<0u>(vf0))); // 0x1770 ADDx vf18, vf08, vf00x | IBNE vi03, vi04, 0x16E8
    t = vi[3] != vi[4];
    set(20, 0x4u, sub(0x4u, n[6], bcast<0u>(n[6]))); // 0x1778 SUBx.y vf20.y, vf06.y, vf06x | MOVE vf17, vf19
    move(17, 19, 0xFu);
    cyc += 2u;
    if (t)
        goto plusZEdge;
    load(16, 0xFu, vi[8], -2); // 0x1780
    stage = 0u;
    goto stageEnd; // 0x1788 IBEQ vi08, vi04, 0x1E18, the next stage's first pair in its delay slot

stageXY:
    // -y (0x1790), +y (0x1878), -x (0x1960), +x (0x1A48): the same code with other masks, sign and component.
    {
        static constexpr uint32_t kAny[4] = {0x3CF3CFu, 0x1C71C7u, 0x0C30C3u, 0x041041u};
        static constexpr uint32_t kAll[4] = {0xDF7DF7u, 0xEFBEFBu, 0xF7DF7Du, 0xFBEFBEu};
        static constexpr uint32_t kSome[4] = {0x208208u, 0x104104u, 0x082082u, 0x041041u};
        // PS2X_VU1_NATIVE_DEADSKIP, part 2: a header whose plane no vertex is outside of (FCAND some = 0) only passes
        // on to the next stage, and the next header writes what it wrote (ACC.y, vf06.y, ACC.x, vf06.x, vi01) before
        // anything reads it; only its LQ vf17, -1(vi08) can stay (the next header rejects before its own), so it is
        // loaded here. With a later plane crossed (some vertex outside), FCAND any is 1 and FCOR all is 0 in every
        // header passed, so the polygon goes on to the first stage whose plane it crosses: its header runs at once,
        // with the cycles of the ones passed (7 pairs each; 6 for one whose first pair ran in the delay slot before).
        if (deadSkip() && stage < 3u && (clip & kSome[stage]) == 0u && (clip & kAny[stage]) != 0u)
        {
            uint32_t to = stage + 1u;
            while (to < 3u && (clip & kSome[to]) == 0u)
                ++to;
            cyc += (to - stage) * 7u - (headerDone ? 1u : 0u);
            load(17, 0xFu, vi[8], -1);
            if (nativeLog())
            {
                deadCounters(1u).jumps.fetch_add(1u, std::memory_order_relaxed);
                deadCounters(1u).headers.fetch_add(to - stage, std::memory_order_relaxed);
            }
            stage = to;
            headerDone = false;
        }
        const uint32_t coef = stage < 2u ? 27u : 26u;
        const uint32_t comp = stage < 2u ? 1u : 0u;
        const bool minus = (stage & 1u) != 0u;
        const auto acc = [&](uint32_t dest, __m128 s, __m128 tt) TOA_INLINE_LAMBDA { return minus ? msub(dest, s, tt, n[ACC]) : madd(dest, s, tt, n[ACC]); };
        if (!headerDone)
        {
            set(ACC, 0x4u, add(0x4u, vf0, bcast<3u>(n[18]))); // ADDAw.y ACC.y, vf00.y, vf18w | FCAND vi01, any
            vi[1] = (clip & kAny[stage]) != 0u ? 1 : 0;
            ++cyc;
        }
        set(6, 0x4u, acc(0x4u, n[coef], lane(n[18], comp))); // MADD/MSUB.y vf06.y | IBEQ vi01, vi00, 0x1B20
        t = vi[1] == 0;
        set(ACC, 0x8u, add(0x8u, vf0, bcast<3u>(n[16]))); // ADDAw.x ACC.x, vf00.x, vf16w | FCOR vi01, all
        vi[1] = ((clip | kAll[stage]) & 0xFFFFFFu) == 0xFFFFFFu ? 1 : 0;
        cyc += 2u;
        if (t)
            goto output;
        set(6, 0x8u, acc(0x8u, n[coef], lane(n[16], comp))); // MADD/MSUB.x vf06.x | IBNE vi01, vi00, 0x1E18
        t = vi[1] != 0;
        vi[1] = (clip & kSome[stage]) != 0u ? 1 : 0; // FCAND vi01, some
        cyc += 2u;
        if (t)
            goto reject;
        t = vi[1] == 0; // IBEQ vi01, vi00, the next stage (after +x: 0x1B20)
        load(17, 0xFu, vi[8], -1);
        cyc += 2u;
        if (t)
        {
            if (stage == 3u)
                goto output;
            ++stage;
            headerDone = false;
            goto stageXY;
        }
        set(20, 0x4u, sub(0x4u, n[6], bcast<0u>(n[6]))); // SUBx.y vf20.y, vf06.y, vf06x | IADDIU vi04, vi08, 0
        vi[4] = vi[8];
        ++cyc;
        // PS2X_VU1_NATIVE_DEADSKIP: a triangle wholly outside the plane, as fastBlock<kStripClipKey, 0u>'s (see there).
        // Here Q is handed over, so the last edge divides.
        bool deadTaken = false;
        if (deadSkip())
        {
            DeadCounters &dc = deadCounters(1u);
            const bool log = nativeLog();
            if (log)
                dc.loops.fetch_add(1u, std::memory_order_relaxed);
            if (i16(vi[4] - vi[3]) == 6 && (vi[2] & ~0xC0) == 0)
            {
                if (log)
                    dc.triangles.fetch_add(1u, std::memory_order_relaxed);
                __m128 dist[2];
                bool outside = laneF<0u>(n[6]) < 0.0f && laneF<1u>(n[6]) < 0.0f;
                for (int32_t e = 0; e < 2 && outside; ++e)
                {
                    const __m128 p = vnorm(ldq(mem, qaddr(vi[3], 2 * e + 2)));
                    const __m128 a = blendDest(n[ACC], add(0x4u, vf0, bcast<3u>(p)), 0x4u);
                    dist[e] = minus ? msub(0x4u, n[coef], lane(p, comp), a) : madd(0x4u, n[coef], lane(p, comp), a);
                    outside = laneF<1u>(dist[e]) < 0.0f;
                }
                if (outside && log)
                    dc.outside.fetch_add(1u, std::memory_order_relaxed);
                if (outside && guard + 3u <= 4096u && cyc + 20u + kBudgetSlack <= ctx.budget && !gifPending(vi[8], 4u) &&
                    takeChecks(leaveEvery, leaveChecks, 3u))
                {
                    if (log)
                        dc.taken.fetch_add(1u, std::memory_order_relaxed);
                    deadTaken = true;
                    guard += 3u;
                    const auto deadDiv = [&]() TOA_INLINE_LAMBDA
                    {
                        const float den = laneF<1u>(r[20]);
                        uint32_t denBits;
                        std::memcpy(&denBits, &den, sizeof(denBits));
                        if ((denBits & 0x7F800000u) == 0u)
                            qClip = divide(den);
                        else
                            status &= 0xFCFu;
                    };
                    for (int32_t e = 0; e < 2; ++e)
                    {
                        if (e == 1)
                        {
                            cyc += 10u;
                            set(14, 0xFu, add(0xFu, n[16], bcast<0u>(vf0)));
                            store(14, 0xFu, vi[8], 0);
                        }
                        set(16, 0xFu, add(0xFu, n[18], bcast<0u>(vf0)));
                        set(6, 0x8u, add(0x8u, vf0, bcast<1u>(n[6])));
                        deadDiv();
                        set(6, 0x4u, dist[e]);
                        set(18, 0xFu, add(0xFu, vnorm(ldq(mem, qaddr(vi[3], 2 * e + 2))), bcast<0u>(vf0)));
                        set(20, 0x4u, sub(0x4u, n[6], bcast<0u>(n[6])));
                    }
                    load(17, 0xFu, vi[3], 3);
                    cyc += 10u;
                    set(7, 0xCu, add(0xCu, n[6], vf0));
                    macEdge = 0xC0u;
                    load(8, 0xFu, vi[3], 6);
                    set(14, 0xFu, add(0xFu, n[16], bcast<0u>(vf0)));
                    load(19, 0xFu, vi[3], 5);
                    set(16, 0xFu, add(0xFu, n[18], bcast<0u>(vf0)));
                    vi[3] = i16(vi[3] + 6);
                    set(6, 0x8u, add(0x8u, vf0, bcast<1u>(n[6])));
                    qClip = divide(laneF<1u>(r[20]));
                    set(ACC, 0x4u, add(0x4u, vf0, bcast<3u>(n[8])));
                    vi[1] = i16(static_cast<int32_t>(macEdge & static_cast<uint16_t>(vi[2])));
                    set(6, 0x4u, acc(0x4u, n[coef], lane(n[8], comp)));
                    store(14, 0xFu, vi[8], 0);
                    set(ACC, 0xFu, mul(0xFu, n[14], bcast<1u>(n[7])));
                    set(14, 0xFu, msub(0xFu, n[16], bcast<0u>(n[7]), n[ACC]));
                    store(17, 0xFu, vi[8], 1);
                    set(18, 0xFu, add(0xFu, n[8], bcast<0u>(vf0)));
                    set(20, 0x4u, sub(0x4u, n[6], bcast<0u>(n[6])));
                    move(17, 19, 0xFu);
                    cyc += 10u;
                    t = false;
                }
            }
        }
        for (; !deadTaken;)
        {
            if (++guard > 4096u || cyc + kBudgetSlack > ctx.budget || gifPending(vi[8], 4u) || forced())
            {
                exitPc = shift + 0x17D0u + stage * 0xE8u;
                goto leave;
            }
            set(7, 0xCu, addMac(0xCu, n[6], vf0)); // ADD.xy vf07.xy, vf06.xy, vf00.xy | LQ vf08, 2(vi03)
            load(8, 0xFu, vi[3], 2);
            set(14, 0xFu, add(0xFu, n[16], bcast<0u>(vf0))); // ADDx vf14, vf16, vf00x | LQ vf19, 1(vi03)
            load(19, 0xFu, vi[3], 1);
            set(16, 0xFu, add(0xFu, n[18], bcast<0u>(vf0))); // ADDx vf16, vf18, vf00x | IADDIU vi03, vi03, 2
            vi[3] = i16(vi[3] + 2);
            set(6, 0x8u, add(0x8u, vf0, bcast<1u>(n[6]))); // ADDy.x vf06.x, vf00.x, vf06y | DIV Q, vf00.w, vf20.y
            qClip = divide(laneF<1u>(r[20]));
            set(ACC, 0x4u, add(0x4u, vf0, bcast<3u>(n[8]))); // ADDAw.y ACC.y, vf00.y, vf08w | FMAND vi01, vi02
            vi[1] = i16(static_cast<int32_t>(macEdge & static_cast<uint16_t>(vi[2])));
            set(6, 0x4u, acc(0x4u, n[coef], lane(n[8], comp))); // MADD/MSUB.y vf06.y | SQ vf14, 0(vi08)
            store(14, 0xFu, vi[8], 0);
            set(ACC, 0xFu, mul(0xFu, n[14], bcast<1u>(n[7]))); // MULAy ACC, vf14, vf07y | IBEQ vi01, vi02, next
            t = i16(vi[1]) == i16(vi[2]);
            set(14, 0xFu, msub(0xFu, n[16], bcast<0u>(n[7]), n[ACC])); // MSUBx vf14, vf16, vf07x | SQ vf17, 1(vi08)
            store(17, 0xFu, vi[8], 1);
            cyc += 8u;
            if (!t)
            {
                set(ACC, 0xFu, mul(0xFu, n[17], bcast<1u>(n[7]))); // MULAy ACC, vf17, vf07y | IBEQ vi01, vi00, next
                t = vi[1] == 0;
                set(21, 0xFu, msub(0xFu, n[19], bcast<0u>(n[7]), n[ACC])); // MSUBx vf21 | IADDIU vi08, vi08, 2
                vi[8] = i16(vi[8] + 2);
                cyc += 2u;
                if (!t)
                {
                    set(14, 0xFu, mul(0xFu, n[14], qClip)); // MULq vf14 | IADDIU vi02, vi00, 0x40
                    vi[2] = 0x40;
                    set(21, 0xFu, mul(0xFu, n[21], qClip)); // MULq vf21
                    t = i16(vi[1]) == i16(vi[2]);           // IBEQ vi01, vi02
                    vi[2] = 0xC0;
                    // Stalls: the MULq vf14 reads vf14 three pairs after the MSUBx wrote it, the MULq vf21 the vf21 of
                    // the MSUBx two pairs (and the stall) before it.
                    cyc += 4u + 2u;
                    if (!t)
                    {
                        vi[8] = i16(vi[8] - 2);
                        ++cyc;
                    }
                    sqi(14, vi[8]);
                    sqi(21, vi[8]);
                    cyc += 2u;
                }
            }
            set(18, 0xFu, add(0xFu, n[8], bcast<0u>(vf0))); // ADDx vf18, vf08, vf00x | IBNE vi03, vi04, the loop
            t = vi[3] != vi[4];
            set(20, 0x4u, sub(0x4u, n[6], bcast<0u>(n[6]))); // SUBx.y vf20.y, vf06.y, vf06x | MOVE vf17, vf19
            move(17, 19, 0xFu);
            cyc += 2u;
            if (!t)
                break;
        }
        if (stage == 3u)
            goto output; // 0x1B18 falls into 0x1B20
        load(16, 0xFu, vi[8], -2); // LQ vf16, -2(vi08)
        ++stage;
    }
stageEnd:
    // IBEQ vi08, vi04, 0x1E18; its delay slot is the first pair of the stage `stage`.
    t = vi[8] == vi[4];
    set(ACC, 0x4u, add(0x4u, vf0, bcast<3u>(n[18])));
    vi[1] = (clip & (stage == 0u ? 0x3CF3CFu : stage == 1u ? 0x1C71C7u : stage == 2u ? 0x0C30C3u : 0x041041u)) != 0u ? 1 : 0;
    cyc += 3u;
    if (t)
        goto reject;
    headerDone = true;
    goto stageXY;

output:
    // 0x1B30: the polygon from vi04 to vi08 goes out, ends taken alternately (a strip), each vertex with its two
    // attribute qwords: the triangle's (vf06-vf08 and vf09-vf11) weighted by the vertex's barycentric coordinates.
    t = vi[8] == vi[4];   // 0x1B30 IBEQ vi08, vi04, 0x1CF0 (nothing left)
    lqi(20, 0xDu, vi[4]); // 0x1B38 LQI.xyw vf20, (vi04++)
    cyc += 2u;
    if (t)
        goto reject;
    set(20, 0x2u, add(0x2u, vf0, bcast<3u>(n[23])));              // 0x1B40 ADDw.z vf20.z, vf00.z, vf23w | LQI vf19, (vi04++)
    lqi(19, 0xFu, vi[4]);
    set(3, 0x2u, add(0x2u, vf0, bcast<3u>(n[23])));               // 0x1B48 ADDw.z vf03.z, vf00.z, vf23w | LQ vf06, -7(vi11)
    load(6, 0xFu, vi[11], -7);
    load(7, 0xFu, vi[11], -3);                                    // 0x1B50
    load(8, 0xFu, vi[11], 1);                                     // 0x1B58
    load(9, 0xFu, vi[11], -6);                                    // 0x1B60
    set(ACC, 0xFu, mul(0xFu, n[6], bcast<1u>(n[19])));            // 0x1B68 MULAy ACC, vf06, vf19y | LQ vf10, -2(vi11)
    load(10, 0xFu, vi[11], -2);
    set(ACC, 0xFu, madd(0xFu, n[7], bcast<2u>(n[19]), n[ACC]));   // 0x1B70 MADDAz ACC, vf07, vf19z | LQ vf11, 2(vi11)
    load(11, 0xFu, vi[11], 2);
    set(16, 0xFu, madd(0xFu, n[8], bcast<3u>(n[19]), n[ACC]));    // 0x1B78 MADDw vf16, vf08, vf19w | LQD vf21, (--vi08)
    lqd(21, 0xFu, vi[8]);
    set(ACC, 0xFu, mul(0xFu, n[9], bcast<1u>(n[19])));            // 0x1B80 MULAy ACC, vf09, vf19y | LQD.xyw vf03, (--vi08)
    lqd(3, 0xDu, vi[8]);
    set(ACC, 0xFu, madd(0xFu, n[10], bcast<2u>(n[19]), n[ACC]));  // 0x1B88 MADDAz ACC, vf10, vf19z | ISUB vi01, vi08, vi04
    vi[1] = i16(vi[8] - vi[4]);
    set(17, 0xFu, madd(0xFu, n[11], bcast<3u>(n[19]), n[ACC]));   // 0x1B90 MADDw vf17, vf11, vf19w | IADDIU vi11, vi11, 4
    vi[11] = i16(vi[11] + 4);
    cyc += 11u;
fanLoop:
    // 0x1B98: two vertices a round, eight qwords from vi07. The stores take the registers before the pair's FMAC.
    if (++guard > 4096u || cyc + kBudgetSlack > ctx.budget || gifPending(vi[7], 8u) || forced())
    {
        exitPc = base + 0x688u;
        goto leave;
    }
    store(20, 0xFu, vi[7], 0);                                    // 0x1B98 MULAy ACC, vf06, vf21y | SQ vf20, 0(vi07)
    set(ACC, 0xFu, mul(0xFu, n[6], bcast<1u>(n[21])));
    set(ACC, 0xFu, madd(0xFu, n[7], bcast<2u>(n[21]), n[ACC]));   // 0x1BA0 MADDAz ACC, vf07, vf21z | LQI vf20, (vi04++)
    lqi(20, 0xFu, vi[4]);
    store(16, 0xFu, vi[7], 1);                                    // 0x1BA8 MADDw vf16, vf08, vf21w | SQ vf16, 1(vi07)
    set(16, 0xFu, madd(0xFu, n[8], bcast<3u>(n[21]), n[ACC]));
    set(ACC, 0xFu, mul(0xFu, n[9], bcast<1u>(n[21])));            // 0x1BB0 MULAy ACC, vf09, vf21y | SQ vf17, 2(vi07)
    store(17, 0xFu, vi[7], 2);
    set(ACC, 0xFu, madd(0xFu, n[10], bcast<2u>(n[21]), n[ACC]));  // 0x1BB8 MADDAz ACC, vf10, vf21z | LQI vf19, (vi04++)
    lqi(19, 0xFu, vi[4]);
    set(17, 0xFu, madd(0xFu, n[11], bcast<3u>(n[21]), n[ACC]));   // 0x1BC0 MADDw vf17, vf11, vf21w | IADDIU vi07, vi07, 4
    vi[7] = i16(vi[7] + 4);
    t = i16(vi[1]) < 0;                                           // 0x1BC8 IBLTZ vi01, 0x1C28
    vi[9] = i16(vi[9] + 1);                                       // 0x1BD0, the delay slot
    cyc += 8u;
    if (t)
        goto fanDone;
    vi[1] = i16(vi[8] - vi[4]);                                   // 0x1BD8 ISUB vi01, vi08, vi04
    store(3, 0xFu, vi[7], 0);                                     // 0x1BE0 MULAy ACC, vf06, vf19y | SQ vf03, 0(vi07)
    set(ACC, 0xFu, mul(0xFu, n[6], bcast<1u>(n[19])));
    set(ACC, 0xFu, madd(0xFu, n[7], bcast<2u>(n[19]), n[ACC]));   // 0x1BE8 MADDAz ACC, vf07, vf19z | LQD vf21, (--vi08)
    lqd(21, 0xFu, vi[8]);
    store(16, 0xFu, vi[7], 1);                                    // 0x1BF0 MADDw vf16, vf08, vf19w | SQ vf16, 1(vi07)
    set(16, 0xFu, madd(0xFu, n[8], bcast<3u>(n[19]), n[ACC]));
    set(ACC, 0xFu, mul(0xFu, n[9], bcast<1u>(n[19])));            // 0x1BF8 MULAy ACC, vf09, vf19y | SQ vf17, 2(vi07)
    store(17, 0xFu, vi[7], 2);
    set(ACC, 0xFu, madd(0xFu, n[10], bcast<2u>(n[19]), n[ACC]));  // 0x1C00 MADDAz ACC, vf10, vf19z | LQD vf03, (--vi08)
    lqd(3, 0xFu, vi[8]);
    set(17, 0xFu, madd(0xFu, n[11], bcast<3u>(n[19]), n[ACC]));   // 0x1C08 MADDw vf17, vf11, vf19w | IADDIU vi07, vi07, 4
    vi[7] = i16(vi[7] + 4);
    vi[9] = i16(vi[9] + 1);                                       // 0x1C10
    t = i16(vi[1]) >= 0;                                          // 0x1C18 IBGEZ vi01, 0x1B98
    vi[1] = i16(vi[8] - vi[4]);                                   // 0x1C20, the delay slot
    cyc += 10u;
    if (t)
        goto fanLoop;
fanDone:
    set(3, 0xFu, add(0xFu, n[4], bcast<0u>(vf0))); // 0x1C28 ADDx vf03, vf04, vf00x | B 0x1D00
    set(4, 0xFu, add(0xFu, n[5], bcast<0u>(vf0))); // 0x1C30 ADDx vf04, vf05, vf00x | IADDIU vi05, vi00, 1
    vi[5] = 1;                                     // the next accepted triangle restarts the strip
    cyc += 2u;
    goto next;

accept:
    // 0x1C38: inside the view volume. z = 2048 marks a strip's first two vertices, 0 the others.
    set(5, 0x2u, add(0x2u, vf0, bcast<2u>(vf0)));    // 0x1C38 ADDz.z vf05.z, vf00.z, vf00z | IBEQ vi05, vi00, 0x1CB0
    t = vi[5] == 0;
    set(3, 0x2u, add(0x2u, vf0, bcast<3u>(n[23]))); // 0x1C40 ADDw.z vf03.z, vf00.z, vf23w | IADDIU vi09, vi09, 1
    vi[9] = i16(vi[9] + 1);
    cyc += 2u;
    if (!t)
    {
        // 0x1C48-0x1CA8: the strip starts here: the triangle's first two vertices. 13 pairs, no stall.
        set(4, 0x2u, add(0x2u, vf0, bcast<3u>(n[23]))); // 0x1C48 ADDw.z vf04.z, vf00.z, vf23w | LQ vf06, -7(vi11)
        load(6, 0xFu, vi[11], -7);
        load(7, 0xFu, vi[11], -6);                      // 0x1C50
        vi[5] = 0;                                      // 0x1C58
        store(3, 0xFu, vi[7], 0);                       // 0x1C60
        store(6, 0xFu, vi[7], 1);                       // 0x1C68
        store(7, 0xFu, vi[7], 2);                       // 0x1C70
        load(6, 0xFu, vi[11], -3);                      // 0x1C78
        load(7, 0xFu, vi[11], -2);                      // 0x1C80
        vi[9] = i16(vi[9] + 2);                         // 0x1C88
        store(4, 0xFu, vi[7], 4);                       // 0x1C90 ADDz.z vf04.z, vf00.z, vf00z | SQ vf04, 4(vi07): the old z
        set(4, 0x2u, add(0x2u, vf0, bcast<2u>(vf0)));
        store(6, 0xFu, vi[7], 5);                       // 0x1C98
        store(7, 0xFu, vi[7], 6);                       // 0x1CA0
        vi[7] = i16(vi[7] + 8);                         // 0x1CA8
        cyc += 13u;
    }
    load(6, 0xFu, vi[11], 1);                      // 0x1CB0 LQ vf06, 1(vi11)
    load(7, 0xFu, vi[11], 2);                      // 0x1CB8 LQ vf07, 2(vi11)
    vi[7] = i16(vi[7] + 4);                        // 0x1CC0
    vi[11] = i16(vi[11] + 4);                      // 0x1CC8
    store(5, 0xFu, vi[7], -4);                     // 0x1CD0
    store(6, 0xFu, vi[7], -3);                     // 0x1CD8
    set(3, 0xFu, add(0xFu, n[4], bcast<0u>(vf0))); // 0x1CE0 ADDx vf03, vf04, vf00x | B 0x1D00
    store(7, 0xFu, vi[7], -2);                     // 0x1CE8 ADDx vf04, vf05, vf00x | SQ vf07, -2(vi07)
    set(4, 0xFu, add(0xFu, n[5], bcast<0u>(vf0)));
    cyc += 8u;
    goto next;

reject:
    // 0x1CF0: dropped; the next accepted triangle restarts the strip.
    set(3, 0xFu, add(0xFu, n[4], bcast<0u>(vf0))); // 0x1CF0 ADDx vf03, vf04, vf00x | IADDIU vi05, vi00, 1
    vi[5] = 1;
    set(4, 0xFu, add(0xFu, n[5], bcast<0u>(vf0))); // 0x1CF8 ADDx vf04, vf05, vf00x | IADDIU vi11, vi11, 4
    vi[11] = i16(vi[11] + 4);
    cyc += 2u;

next:
    set(5, 0xFu, add(0xFu, n[15], bcast<0u>(vf0))); // 0x1D00 ADDx vf05, vf15, vf00x | IBGEZ vi09, 0x1D20 (the buffer is full)
    t = i16(vi[9]) >= 0;
    clipShift(1);                                   // 0x1D08 CLIPw vf01 | LQ vf15, 4(vi11), the delay slot
    load(15, 0xFu, vi[11], 4);
    cyc += 2u;
    if (!t)
    {
        clipShift(22);                              // 0x1D10 CLIPw vf22 | IBNE vi11, vi10, 0x15A8
        t = i16(vi[11]) != i16(vi[10]);
        clipShift(24);                              // 0x1D18 CLIPw vf24 | IADDIU vi08, vi14, 6
        vi[8] = i16(vi[14] + 6);
        cyc += 2u;
        if (t)
            goto head;
    }
    // 0x1D20: the buffer goes out: vi09 = its vertices; fewer than three end the program (0x2758), else the output
    // subroutine at 0x2778 (BAL: vi08 = the return, 0x1D50), which the compiled code runs.
    vi[5] = i16(vi[9] + 0x1A); // 0x1D20
    vi[9] = i16(vi[5] + 3);    // 0x1D28
    t = i16(vi[5]) < 0;        // 0x1D30 IBLTZ vi05, 0x2758
    vi[1] = 0x319;             // 0x1D38, the delay slot
    if (t)
    {
        cyc += 4u;
        exitPc = base + 0x1248u;
        goto leave;
    }
    vi[8] = static_cast<int32_t>((base + 0x840u) / 8u); // 0x1D40 BAL vi08, 0x2778
    vi[6] = vi[1];                                      // 0x1D48 IADDIU vi06, vi01, 0
    cyc += 6u;
    exitPc = base + 0x1268u;

leave:
    // Hand over with the state the compiled code would have at exitPc: registers, Q, flags.
    for (uint32_t i = 1; i < 32u; ++i)
    {
        _mm_storeu_ps(vu.m_state.vf[i], r[i]);
        _mm_store_ps(ctx.norm[i], n[i]);
    }
    _mm_storeu_ps(vu.m_state.acc, r[ACC]);
    _mm_store_ps(ctx.norm[ACC], n[ACC]);
    for (uint32_t i = 1; i < 16u; ++i)
        vu.m_state.vi[i] = vi[i];
    _mm_store_ss(&vu.m_state.q, qClip);
    vu.m_fdiv = {};
    vu.m_state.status = status;
    vu.m_state.clip = clip;
    vu.m_workingClip = clip;
    ctx.clipHead = ctx.clipTail;
    for (uint32_t reg = 0; reg < 32u; ++reg)
        for (uint32_t lane = 0; lane < 4u; ++lane)
            vu.m_vfReady[reg][lane] = std::min<uint64_t>(vu.m_vfReady[reg][lane], cyc);
    for (uint32_t reg = 0; reg < 16u; ++reg)
        vu.m_viReady[reg] = std::min<uint64_t>(vu.m_viReady[reg], cyc);
    vu.m_viBranchBackupValid = false;
    if (nativeLog())
    {
        // How the runs end: at the buffer's output or the program's end, or handed over before (a pending GIF packet,
        // the budget, the guard, PS2X_VU1_NATIVE_CLIP_LEAVE).
        static std::atomic<uint64_t> whole{0u}, early{0u};
        (exitPc == base + 0x1248u || exitPc == base + 0x1268u ? whole : early).fetch_add(1u, std::memory_order_relaxed);
        const uint64_t total = whole.load() + early.load();
        if (total % 20000u == 0u || (total & (total - 1u)) == 0u)
            std::fprintf(stderr, "[vu1-native] clip to buffer ends: %llu at the buffer's output or the end, %llu handed over before\n",
                         static_cast<unsigned long long>(whole.load()), static_cast<unsigned long long>(early.load()));
    }
    ctx.cycle = cyc;
    vu.m_state.pc = exitPc;
    return handOff ? StepResult::Fallback : StepResult::Continue;
    };
    // The lean FMACs need normalized operands: n[] are, so are the DIV results; Q from before the call is checked.
    const float qIn = vu.m_state.q;
    const float qNorm = vu.normalizeOperand(qIn);
    const bool qNormalized = std::memcmp(&qIn, &qNorm, sizeof(float)) == 0;
    return leanClip() && qNormalized ? body(std::true_type{}) : body(std::false_type{});
}
// </clip-buffer>










// The field renderer's strip output with a transform and no clipping, 0x0E50-0x0FC8 (finding 006): each vertex goes
// through the matrix vf28-vf31 (w scaled by vf27.z), q = vf27.z/w, XYZ2 = FTOI4(xyz*q + vf02.xyz) with the w clamped
// between vf22.w and vf27.w, ST*q and the colour; two vertices a loop. Its Q reads depend on DIV's 7-cycle latency
// (the ST of a vertex takes the Q of the DIV before the one just issued), so the pairs are counted here as the
// compiled code counts them; the loop has no stalls. Other renderers hold the same code at 0x0EF8 and 0x1120 (the
// character renderer); its branch to the end is relative, so the exit is always the entry + 0x1C30.
template <>
VU1InterpreterAccess::StepResult VU1InterpreterAccess::fastBlock<kTransformKey, 0u>(VU1Interpreter &vu, Vu1FastCtx &ctx)
{
    const uint32_t entryPc = vu.m_state.pc;
    if ((entryPc != 0x0E50u && entryPc != 0x0EF8u && entryPc != 0x1120u) || (enabledEntries() & 8u) == 0u)
        return StepResult::Fallback;
    const uint32_t exitPc = entryPc + 0x1C30u;
    uint8_t *const mem = ctx.mem;
    int32_t vi[16];
    for (uint32_t i = 0; i < 16u; ++i)
        vi[i] = vu.m_state.vi[i];
    const int32_t top = static_cast<int16_t>(vu.m_state.top & 0x3FFu);
    // The vertices from XTOP to vi10, four qwords each: anything else is left to the compiled code.
    if (vi[10] < top || vi[10] > 0x400 || ((vi[10] - top) & 3) != 0 || vi[10] - top < 8)
        return StepResult::Fallback;

    // ADD, SUB, MUL and the safe MADDs as plain SSE operations where PS2X_VU1_NATIVE_LEAN allows it (src/vu1_lean_fmac.h,
    // as fastBlock<kStripClipKey, 0u>): the routine drops their flags. The body keeps its indentation.
    const auto body = [&](auto leanTag) -> StepResult
    {
    constexpr bool kLean = decltype(leanTag)::value;

    __m128 r[33], n[33];
    for (uint32_t i = 0; i < 32u; ++i)
    {
        r[i] = _mm_loadu_ps(vu.m_state.vf[i]);
        n[i] = _mm_load_ps(ctx.norm[i]);
    }
    r[32] = _mm_loadu_ps(vu.m_state.acc);
    n[32] = _mm_load_ps(ctx.norm[32]);
    constexpr uint32_t ACC = 32u;
    const __m128 vf0 = kVf0();
    uint64_t cyc = ctx.cycle;
    const auto set = [&](uint32_t reg, uint32_t dest, __m128 value) TOA_INLINE_LAMBDA
    {
        r[reg] = blendDest(r[reg], value, dest);
        n[reg] = blendDest(n[reg], value, dest);
    };
    const auto load = [&](uint32_t reg, uint32_t dest, int32_t base, int32_t imm) TOA_INLINE_LAMBDA { { const __m128 raw = ldq(mem, qaddr(base, imm)); r[reg] = blendDest(r[reg], raw, dest); n[reg] = blendDest(n[reg], vnorm(raw), dest); } };
    const auto store = [&](uint32_t reg, uint32_t dest, int32_t base, int32_t imm) TOA_INLINE_LAMBDA
    { stq(vu, ctx, cyc, qaddr(base, imm), r[reg], dest); };
    const auto sqi = [&](uint32_t reg, int32_t &base) TOA_INLINE_LAMBDA
    {
        stq(vu, ctx, cyc, qaddr(base, 0), r[reg], 0xFu);
        base = static_cast<int16_t>(base + 1);
    };
    const auto add = [&](uint32_t dest, __m128 s, __m128 t) TOA_INLINE_LAMBDA
    {
        if constexpr (kLean)
            return vu1_lean::add(s, t);
        else
        {
            __m128 unused;
            FmacFlags flags;
            return fmacF<FK::Add>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused, flags);
        }
    };
    const auto sub = [&](uint32_t dest, __m128 s, __m128 t) TOA_INLINE_LAMBDA
    {
        if constexpr (kLean)
            return vu1_lean::sub(s, t);
        else
        {
            __m128 unused;
            FmacFlags flags;
            return fmacF<FK::Sub>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused, flags);
        }
    };
    const auto mul = [&](uint32_t dest, __m128 s, __m128 t) TOA_INLINE_LAMBDA
    {
        if constexpr (kLean)
            return vu1_lean::mul(s, t);
        else
        {
            __m128 unused;
            FmacFlags flags;
            return fmacF<FK::Mul>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused, flags);
        }
    };
    const auto madd = [&](uint32_t dest, __m128 s, __m128 t) TOA_INLINE_LAMBDA
    {
        if constexpr (kLean)
        {
            __m128 value;
            if (vu1_lean::productSum<false>(s, t, n[ACC], kRev4[dest], value))
                return value;
        }
        __m128 unused;
        FmacFlags flags;
        return fmacF<FK::Madd>(vu, ctx, cyc, dest, s, t, n[ACC], unused, flags);
    };
    const auto mr32z = [&](uint32_t to) TOA_INLINE_LAMBDA // MR32.z vfNN.z, vf00.z: z <- vf00.w
    {
        const __m128 rotated = _mm_shuffle_ps(vf0, vf0, _MM_SHUFFLE(0, 3, 2, 1));
        r[to] = blendDest(r[to], rotated, 0x2u);
        n[to] = blendDest(n[to], rotated, 0x2u);
    };

    commitFlags(vu, ctx, std::numeric_limits<uint64_t>::max() / 2u);
    if (vu.m_fdiv.valid)
        commitDivResult(vu);
    uint32_t status = vu.m_state.status;
    // Q: the committed value, and the DIV in flight (ready 7 cycles after it was issued, as queueQAt).
    float q = vu.m_state.q;
    float pendingValue = 0.0f;
    uint64_t pendingReady = 0u;
    uint32_t pendingDi = 0u;
    bool pending = false;
    const auto syncQ = [&]() TOA_INLINE_LAMBDA
    {
        if (pending && pendingReady <= cyc)
        {
            q = pendingValue;
            status = (status & 0xFCFu) | pendingDi | (pendingDi << 6);
            pending = false;
        }
    };
    const auto qv = [&]() TOA_INLINE_LAMBDA
    {
        syncQ();
        return _mm_set1_ps(q);
    };
    const auto divide = [&](float numRaw, float denRaw) TOA_INLINE_LAMBDA
    {
        syncQ();
        const float num = vu.normalizeOperand(numRaw);
        const float den = vu.normalizeOperand(denRaw);
        uint32_t di = 0u;
        float result;
        if (den == 0.0f)
        {
            di = num == 0.0f ? 0x10u : 0x20u;
            result = std::signbit(num) != std::signbit(den) ? -std::numeric_limits<float>::max() : std::numeric_limits<float>::max();
        }
        else
            result = num / den;
        uint32_t ignored = 0u;
        pendingValue = vu.normalizeResult(result, ignored);
        pendingReady = cyc + 7u;
        pendingDi = di;
        pending = true;
    };

    // 0x0E50-0x0F08: the matrix, the first two vertices, the GIF tag.
    set(26, 0xEu, add(0xEu, n[31], bcast<0u>(vf0)));
    load(27, 0x3u, 0, 1014);
    ++cyc;
    set(23, 0xCu, add(0xCu, n[28], bcast<0u>(vf0)));
    load(5, 0xEu, vi[1], 0);
    ++cyc;
    set(24, 0xCu, add(0xCu, n[29], bcast<0u>(vf0)));
    load(7, 0xCu, vi[1], 1);
    ++cyc;
    set(25, 0xEu, add(0xEu, n[30], bcast<0u>(vf0)));
    load(13, 0xFu, vi[1], 2);
    ++cyc;
    set(26, 0x1u, mul(0x1u, n[31], bcast<2u>(n[27]))); // 0x0E70, and LOI 255
    vu.m_state.i = std::bit_cast<float>(0x437F0000u);
    ++cyc;
    set(23, 0x1u, mul(0x1u, n[28], bcast<2u>(n[27])));
    mr32z(7);
    ++cyc;
    set(24, 0x1u, mul(0x1u, n[29], bcast<2u>(n[27])));
    mr32z(8);
    ++cyc;
    set(25, 0x1u, mul(0x1u, n[30], bcast<2u>(n[27])));
    load(6, 0xEu, vi[1], 4);
    ++cyc;
    set(ACC, 0xFu, mul(0xFu, n[26], bcast<3u>(vf0))); // 0x0E90
    load(8, 0xCu, vi[1], 5);
    ++cyc;
    set(ACC, 0xDu, madd(0xDu, n[23], bcast<0u>(n[5])));
    load(14, 0xFu, vi[1], 6);
    ++cyc;
    set(ACC, 0xDu, madd(0xDu, n[24], bcast<1u>(n[5])));
    load(1, 0x7u, 0, 1018);
    ++cyc;
    set(5, 0xFu, madd(0xFu, n[25], bcast<2u>(n[5]))); // 0x0EA8
    vi[5] = static_cast<int16_t>(vi[14] + 1);
    ++cyc;
    set(22, 0xEu, sub(0xEu, vf0, n[2]));
    vi[6] = top;
    ++cyc;
    set(22, 0x1u, mul(0x1u, n[27], bcast<2u>(n[27])));
    vi[8] = 0x4000;
    ++cyc;
    set(ACC, 0x1u, mul(0x1u, vf0, iN(vu))); // 0x0EC0
    store(1, 0x7u, vi[14], 0);
    ++cyc;
    divide(laneF<2u>(r[27]), laneF<3u>(r[5])); // 0x0EC8, with the upper MADDz.w vf27.w reading the old vf27
    set(27, 0x1u, madd(0x1u, n[27], bcast<2u>(n[27])));
    ++cyc;
    set(ACC, 0xFu, mul(0xFu, n[26], bcast<3u>(vf0)));
    vi[8] = static_cast<int16_t>(vi[8] + vi[8]);
    ++cyc;
    set(3, 0x1u, _mm_max_ps(n[5], n[22])); // 0x0ED8
    vi[8] = static_cast<int16_t>(vi[8] | vi[9]);
    ++cyc;
    set(ACC, 0xDu, madd(0xDu, n[23], bcast<0u>(n[6])));
    stw(vu, ctx, cyc, qaddr(vi[14], 0), vi[8], 0x8u);
    ++cyc;
    set(ACC, 0xDu, madd(0xDu, n[24], bcast<1u>(n[6])));
    ++cyc;
    set(6, 0xFu, madd(0xFu, n[25], bcast<2u>(n[6]))); // 0x0EF0
    ++cyc;
    set(3, 0x1u, _mm_min_ps(n[3], n[27]));
    ++cyc;
    set(3, 0xEu, mul(0xEu, n[5], qv())); // 0x0F00
    ++cyc;
    set(ACC, 0xFu, mul(0xFu, n[26], bcast<3u>(vf0)));
    ++cyc;

    bool more = true;
    for (;;)
    {
        // 0x0F10: the vertex in vf03/vf07/vf13, the next one transformed into vf05.
        set(11, 0xFu, ftoi<0u>(n[13]));
        load(5, 0xEu, vi[6], 8);
        ++cyc;
        set(4, 0x1u, _mm_max_ps(n[6], n[22])); // 0x0F18 | DIV Q, vf27.z, vf06.w
        divide(laneF<2u>(r[27]), laneF<3u>(r[6]));
        ++cyc;
        set(3, 0xFu, sub(0xFu, n[3], n[22]));
        ++cyc;
        set(15, 0xEu, mul(0xEu, n[7], qv())); // 0x0F28: the DIV above is not done: the Q before it
        load(7, 0xCu, vi[6], 9);
        ++cyc;
        set(ACC, 0xDu, madd(0xDu, n[23], bcast<0u>(n[5])));
        load(13, 0xFu, vi[6], 10);
        ++cyc;
        set(ACC, 0xDu, madd(0xDu, n[24], bcast<1u>(n[5])));
        ++cyc;
        set(3, 0xFu, ftoi<4u>(n[3])); // 0x0F40
        vi[6] = static_cast<int16_t>(vi[6] + 4);
        ++cyc;
        set(5, 0xFu, madd(0xFu, n[25], bcast<2u>(n[5])));
        sqi(15, vi[5]);
        ++cyc;
        set(4, 0xEu, mul(0xEu, n[6], qv())); // 0x0F50
        sqi(11, vi[5]);
        ++cyc;
        set(4, 0x1u, _mm_min_ps(n[4], n[27])); // 0x0F58 | IBEQ vi06, vi10, 0x0FC0
        more = vi[6] != vi[10];
        ++cyc;
        set(ACC, 0xFu, mul(0xFu, n[26], bcast<3u>(vf0))); // 0x0F60, the delay slot
        sqi(3, vi[5]);
        ++cyc;
        if (!more)
            break;

        // 0x0F68: the vertex in vf04/vf08/vf14, the next one transformed into vf06.
        set(12, 0xFu, ftoi<0u>(n[14]));
        load(6, 0xEu, vi[6], 8);
        ++cyc;
        set(3, 0x1u, _mm_max_ps(n[5], n[22])); // 0x0F70 | DIV Q, vf27.z, vf05.w
        divide(laneF<2u>(r[27]), laneF<3u>(r[5]));
        ++cyc;
        set(4, 0xFu, sub(0xFu, n[4], n[22]));
        ++cyc;
        set(16, 0xEu, mul(0xEu, n[8], qv())); // 0x0F80
        load(8, 0xCu, vi[6], 9);
        ++cyc;
        set(ACC, 0xDu, madd(0xDu, n[23], bcast<0u>(n[6])));
        load(14, 0xFu, vi[6], 10);
        ++cyc;
        set(ACC, 0xDu, madd(0xDu, n[24], bcast<1u>(n[6])));
        ++cyc;
        set(4, 0xFu, ftoi<4u>(n[4])); // 0x0F98
        vi[6] = static_cast<int16_t>(vi[6] + 4);
        ++cyc;
        set(6, 0xFu, madd(0xFu, n[25], bcast<2u>(n[6])));
        sqi(16, vi[5]);
        ++cyc;
        set(3, 0xEu, mul(0xEu, n[5], qv())); // 0x0FA8
        sqi(12, vi[5]);
        ++cyc;
        set(3, 0x1u, _mm_min_ps(n[3], n[27])); // 0x0FB0 | IBNE vi06, vi10, 0x0F10
        more = vi[6] != vi[10];
        ++cyc;
        set(ACC, 0xFu, mul(0xFu, n[26], bcast<3u>(vf0))); // 0x0FB8, the delay slot
        sqi(4, vi[5]);
        ++cyc;
        if (!more)
            break;
    }
    // 0x0FC0: B 0x2A80, XGKICK vi14 in its delay slot.
    ++cyc;
    {
        uint64_t ready = cyc;
        xgkickStall(vu, ctx, cyc, ready, std::numeric_limits<uint64_t>::max() / 4u);
        xgkickStart(vu, ctx, cyc, vi[14]);
    }
    ++cyc;

    for (uint32_t i = 1; i < 32u; ++i)
    {
        _mm_storeu_ps(vu.m_state.vf[i], r[i]);
        _mm_store_ps(ctx.norm[i], n[i]);
    }
    _mm_storeu_ps(vu.m_state.acc, r[ACC]);
    _mm_store_ps(ctx.norm[ACC], n[ACC]);
    for (uint32_t i = 1; i < 16u; ++i)
        vu.m_state.vi[i] = vi[i];
    vu.m_state.q = q;
    vu.m_state.status = status;
    vu.m_fdiv = {};
    if (pending)
        queueQAt(vu, pendingReady - 7u, pendingValue, 7u, pendingDi); // still in flight
    for (uint32_t reg = 0; reg < 32u; ++reg)
        for (uint32_t lane = 0; lane < 4u; ++lane)
            vu.m_vfReady[reg][lane] = std::min<uint64_t>(vu.m_vfReady[reg][lane], cyc);
    for (uint32_t reg = 0; reg < 16u; ++reg)
        vu.m_viReady[reg] = std::min<uint64_t>(vu.m_viReady[reg], cyc);
    vu.m_viBranchBackupValid = false;
    ctx.cycle = cyc;
    vu.m_state.pc = exitPc;
    return StepResult::Continue;
    };
    // The lean FMACs need normalized operands: n[] are, so are the DIV results; Q from before the call is checked.
    const float qIn = vu.m_state.q;
    const float qNorm = vu.normalizeOperand(qIn);
    const bool qNormalized = std::memcmp(&qIn, &qNorm, sizeof(float)) == 0;
    return leanClip() && qNormalized ? body(std::true_type{}) : body(std::false_type{});
}

// The field renderer's strip output with a transform and the ADC bit from CLIP, 0x1118-0x12F8 (other renderers hold
// the same code at 0x11C0 and 0x13E8; the addresses below are those of the 0x1118 copy). The prologue builds the
// matrix vf23-vf26 (vf28-vf31 with w scaled by vf27.z), vf19 (= -vf02 with w - 2048.5), vf20-vf22, the GIF tag and the
// first two vertices' positions. Each loop vertex is transformed (an ACC chain into vf03/vf04), judged by CLIP and
// written as ST*q, the colour (FTOI0) and FTOI4(pos*q - vf22), or FTOI4(pos*q - vf19) where FCAND 0x3FFFF finds one of
// the last three judgements outside (the w then carries the ADC bit); the fog in w is clamped between vf22.w and
// vf27.w. Two vertices a loop, then XGKICK and the program's end. The loop has no stalls; Q follows DIV's 7 cycles and
// FCAND sees the clip flags 4 cycles after CLIP. Unlike the routines above, this one keeps the FMAC flags: MAC and
// status end as the compiled code leaves them, the FMACs of the last cycles still in the flag pipeline.
template <>
VU1InterpreterAccess::StepResult VU1InterpreterAccess::fastBlock<kStripAdcKey, 0u>(VU1Interpreter &vu, Vu1FastCtx &ctx)
{
    static RoutineCounters counters{"strip+adc"};
    const uint32_t base = vu.m_state.pc;
    if ((base != 0x1118u && base != 0x11C0u && base != 0x13E8u) || (enabledEntries() & 512u) == 0u)
        return StepResult::Fallback;
    uint8_t *const mem = ctx.mem;
    int32_t vi[16];
    for (uint32_t i = 0; i < 16u; ++i)
        vi[i] = vu.m_state.vi[i];
    const int32_t top = static_cast<int16_t>(vu.m_state.top & 0x3FFu);
    uint64_t cyc = ctx.cycle;
    // The vertices from XTOP to vi10, four qwords each, within the cycle budget, and the registers the routine reads
    // before it writes them ready (the compiled code would stall on them): anything else is left to the compiled code.
    // A DIV in flight must be done by the routine's own (19 pairs in; the compiled code would wait for it there), and
    // FMAC flags in flight fold in the same order.
    const int32_t vertices = (vi[10] - top) / 4;
    bool ready = vi[10] > top && vi[10] <= 0x400 && ((vi[10] - top) & 3) == 0 &&
                 cyc + 27u + 14u * static_cast<uint64_t>(vertices) + 2u <= ctx.budget &&
                 !(vu.m_fdiv.valid && vu.m_fdiv.readyCycle > cyc + 19u);
    for (const uint32_t reg : {2u, 28u, 29u, 30u, 31u})
        for (uint32_t lane = 0; lane < 4u; ++lane)
            ready = ready && vu.m_vfReady[reg][lane] <= cyc;
    for (const uint32_t reg : {1u, 9u, 10u, 14u})
        ready = ready && vu.m_viReady[reg] <= cyc;
    if (!ready)
    {
        countRoutine(counters, false);
        return StepResult::Fallback;
    }
    countRoutine(counters, true);

    __m128 r[33], n[33];
    for (uint32_t i = 0; i < 32u; ++i)
    {
        r[i] = _mm_loadu_ps(vu.m_state.vf[i]);
        n[i] = _mm_load_ps(ctx.norm[i]);
    }
    r[32] = _mm_loadu_ps(vu.m_state.acc);
    n[32] = _mm_load_ps(ctx.norm[32]);
    constexpr uint32_t ACC = 32u;
    const __m128 vf0 = kVf0();
    const auto set = [&](uint32_t reg, uint32_t dest, __m128 value) TOA_INLINE_LAMBDA
    {
        r[reg] = blendDest(r[reg], value, dest);
        n[reg] = blendDest(n[reg], value, dest);
    };
    const auto setRaw = [&](uint32_t reg, uint32_t dest, __m128 value) TOA_INLINE_LAMBDA // a value that may not be normalized
    {
        r[reg] = blendDest(r[reg], value, dest);
        n[reg] = blendDest(n[reg], vnorm(value), dest);
    };
    const auto load = [&](uint32_t reg, uint32_t dest, int32_t at, int32_t imm) TOA_INLINE_LAMBDA
    { setRaw(reg, dest, ldq(mem, qaddr(at, imm))); };
    const auto sqi = [&](uint32_t reg, int32_t &at) TOA_INLINE_LAMBDA
    {
        stq(vu, ctx, cyc, qaddr(at, 0), r[reg], 0xFu);
        at = static_cast<int16_t>(at + 1);
    };
    const auto rotate = [](__m128 value) { return _mm_shuffle_ps(value, value, _MM_SHUFFLE(0, 3, 2, 1)); }; // MR32

    commitFlags(vu, ctx, std::numeric_limits<uint64_t>::max() / 2u);
    if (vu.m_fdiv.valid)
        commitDivResult(vu);
    uint32_t status = vu.m_state.status;
    // The FMAC flags as vu1_recomp's fast segments keep them (fmacV): the sticky zero/sign bits of every FMAC in two
    // vectors, the exact path's flags in a scalar; the full MAC/status only of the final FMACs, the last one the flag
    // pipeline has passed at the end and the one still in it (the loop's last pass takes the exact versions there).
    struct FlagRecord
    {
        uint64_t cycle;
        uint32_t mac;
        uint32_t status;
        uint32_t extra;
    } lastFolded{}, inFlight{};
    __m128 accZero = _mm_setzero_ps(), accSign = _mm_setzero_ps();
    uint32_t accScalar = 0u;
    const auto keep = [&](FlagRecord &record, const FmacFlags &flags) TOA_INLINE_LAMBDA
    {
        record = {cyc, flags.mac, flags.status, flags.extra};
        accScalar |= flags.status | flags.extra;
    };
    const auto add = [&](uint32_t dest, __m128 s, __m128 t, FlagRecord *record = nullptr) TOA_INLINE_LAMBDA
    {
        __m128 unused;
        if (record)
        {
            FmacFlags flags;
            const __m128 value = fmacF<FK::Add>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused, flags);
            keep(*record, flags);
            return value;
        }
        return fmacV<FK::Add>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused, accZero, accSign, accScalar);
    };
    const auto sub = [&](uint32_t dest, __m128 s, __m128 t, FlagRecord *record = nullptr) TOA_INLINE_LAMBDA
    {
        __m128 unused;
        if (record)
        {
            FmacFlags flags;
            const __m128 value = fmacF<FK::Sub>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused, flags);
            keep(*record, flags);
            return value;
        }
        return fmacV<FK::Sub>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused, accZero, accSign, accScalar);
    };
    const auto mul = [&](uint32_t dest, __m128 s, __m128 t, FlagRecord *record = nullptr) TOA_INLINE_LAMBDA
    {
        __m128 unused;
        if (record)
        {
            FmacFlags flags;
            const __m128 value = fmacF<FK::Mul>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused, flags);
            keep(*record, flags);
            return value;
        }
        return fmacV<FK::Mul>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused, accZero, accSign, accScalar);
    };
    const auto madd = [&](uint32_t dest, __m128 s, __m128 t, FlagRecord *record = nullptr) TOA_INLINE_LAMBDA
    {
        __m128 unused;
        if (record)
        {
            FmacFlags flags;
            const __m128 value = fmacF<FK::Madd>(vu, ctx, cyc, dest, s, t, n[ACC], unused, flags);
            keep(*record, flags);
            return value;
        }
        return fmacV<FK::Madd>(vu, ctx, cyc, dest, s, t, n[ACC], unused, accZero, accSign, accScalar);
    };
    const auto msub = [&](uint32_t dest, __m128 s, __m128 t, FlagRecord *record = nullptr) TOA_INLINE_LAMBDA
    {
        __m128 unused;
        if (record)
        {
            FmacFlags flags;
            const __m128 value = fmacF<FK::Msub>(vu, ctx, cyc, dest, s, t, n[ACC], unused, flags);
            keep(*record, flags);
            return value;
        }
        return fmacV<FK::Msub>(vu, ctx, cyc, dest, s, t, n[ACC], unused, accZero, accSign, accScalar);
    };
    // CLIP shifts into the working flags at once; FCAND reads the visible ones, which follow 4 cycles later.
    uint32_t working = vu.m_workingClip;
    uint32_t visible = vu.m_state.clip;
    struct PendingClip
    {
        uint64_t ready;
        uint32_t value;
    } clips[4];
    uint32_t clipHead = 0u, clipTail = 0u;
    const auto pushClip = [&]() TOA_INLINE_LAMBDA
    {
        if (clipTail - clipHead == 4u) // not reached: CLIP and FCSET are at least 5 cycles apart here
            visible = clips[clipHead++ & 3u].value;
        clips[clipTail++ & 3u] = {cyc + VU1Interpreter::kFmacLatency, working};
    };
    const auto clip = [&](uint32_t reg) TOA_INLINE_LAMBDA // CLIPw.xyz vfNN.xyz, vfNN.w
    {
        working = ((working << 6) | clipBits(r[reg], r[reg])) & 0xFFFFFFu;
        pushClip();
    };
    const auto fcand = [&]() TOA_INLINE_LAMBDA // FCAND vi01, 0x03FFFF
    {
        while (clipHead != clipTail && clips[clipHead & 3u].ready <= cyc)
            visible = clips[clipHead++ & 3u].value;
        return (visible & 0x3FFFFu) != 0u ? 1 : 0;
    };
    // Q: the committed value, and the DIV in flight.
    float q = vu.m_state.q;
    bool pending = false;
    float pendingValue = 0.0f;
    uint64_t pendingReady = 0u;
    uint32_t pendingDi = 0u;
    const auto syncQ = [&]() TOA_INLINE_LAMBDA
    {
        if (pending && pendingReady <= cyc)
        {
            q = pendingValue;
            status = (status & 0xFCFu) | pendingDi | (pendingDi << 6);
            pending = false;
        }
    };
    const auto qv = [&]() TOA_INLINE_LAMBDA
    {
        syncQ();
        return vnorm(_mm_set1_ps(q));
    };
    const auto divide = [&](float numRaw, float denRaw) TOA_INLINE_LAMBDA // divOp; the one before is done by then
    {
        syncQ();
        const float num = vu.normalizeOperand(numRaw);
        const float den = vu.normalizeOperand(denRaw);
        uint32_t di = 0u;
        float result;
        if (den == 0.0f)
        {
            di = num == 0.0f ? 0x10u : 0x20u;
            result = std::signbit(num) != std::signbit(den) ? -std::numeric_limits<float>::max() : std::numeric_limits<float>::max();
        }
        else
            result = num / den;
        uint32_t ignored = 0u;
        pendingValue = vu.normalizeResult(result, ignored);
        pendingReady = cyc + 7u;
        pendingDi = di;
        pending = true;
    };

    // 0x1118-0x11E8: the matrix and constants, the GIF tag, the first vertex transformed and judged.
    set(26, 0xEu, add(0xEu, n[31], bcast<0u>(vf0)));
    load(27, 0x3u, 0, 1014);
    ++cyc;
    set(23, 0xCu, add(0xCu, n[28], bcast<0u>(vf0))); // 0x1120
    load(21, 0xFu, 0, 1021);
    ++cyc;
    set(24, 0xCu, add(0xCu, n[29], bcast<0u>(vf0)));
    load(20, 0x6u, 0, 1022);
    ++cyc;
    set(25, 0xEu, add(0xEu, n[30], bcast<0u>(vf0)));
    load(5, 0xEu, vi[1], 0);
    ++cyc;
    set(26, 0x1u, mul(0x1u, n[31], bcast<2u>(n[27]))); // 0x1138
    load(1, 0x7u, 0, 1018);
    ++cyc;
    set(23, 0x1u, mul(0x1u, n[28], bcast<2u>(n[27])));
    setRaw(20, 0x8u, rotate(r[21])); // MR32.x vf20.x, vf21.x
    ++cyc;
    set(24, 0x1u, mul(0x1u, n[29], bcast<2u>(n[27])));
    set(20, 0x1u, vf0); // MOVE.w vf20.w, vf00.w
    ++cyc;
    set(25, 0x1u, mul(0x1u, n[30], bcast<2u>(n[27]))); // 0x1150
    vi[5] = static_cast<int16_t>(vi[14] + 1);
    ++cyc;
    set(21, 0x2u, mul(0x2u, n[21], bcast<2u>(n[27])));
    vi[6] = top;
    ++cyc;
    set(20, 0xCu, mul(0xCu, n[20], bcast<2u>(n[27]))); // 0x1160
    stq(vu, ctx, cyc, qaddr(vi[14], 0), r[1], 0x7u);
    ++cyc;
    set(22, 0x1u, mul(0x1u, n[27], bcast<2u>(n[27])));
    set(9, 0x2u, rotate(vf0)); // MR32.z vf09.z, vf00.z
    ++cyc;
    set(22, 0xEu, sub(0xEu, vf0, n[2])); // 0x1170
    set(10, 0x2u, rotate(vf0));
    ++cyc;
    set(ACC, 0xDu, mul(0xDu, n[26], bcast<3u>(vf0)));
    setRaw(3, 0x2u, r[26]); // MOVE.z vf03.z, vf26.z
    ++cyc;
    set(ACC, 0xDu, madd(0xDu, n[23], bcast<0u>(n[5]))); // 0x1180
    setRaw(4, 0x2u, r[26]);
    ++cyc;
    set(ACC, 0xDu, madd(0xDu, n[24], bcast<1u>(n[5])));
    vi[8] = 0x7FFF;
    ++cyc;
    set(3, 0xDu, madd(0xDu, n[25], bcast<2u>(n[5]))); // 0x1190
    vi[7] = static_cast<int16_t>(vi[8] + 1);
    ++cyc;
    set(ACC, 0xFu, mul(0xFu, n[22], bcast<3u>(vf0))); // 0x1198, LOI 2048.5
    vu.m_state.i = std::bit_cast<float>(0x45000800u);
    ++cyc;
    set(19, 0xFu, msub(0xFu, vf0, iN(vu))); // 0x11A0, LOI 255
    vu.m_state.i = std::bit_cast<float>(0x437F0000u);
    ++cyc;
    set(ACC, 0x2u, add(0x2u, n[21], vf0));
    load(6, 0xEu, vi[1], 4);
    ++cyc;
    set(15, 0x2u, madd(0x2u, n[20], bcast<3u>(n[3]))); // 0x11B0, and DIV Q, vf27.z, vf03.w
    divide(laneF<2u>(r[27]), laneF<3u>(r[3]));
    ++cyc;
    set(15, 0xDu, mul(0xDu, n[3], n[20])); // 0x11B8, and FCSET 0
    working = 0u;
    pushClip();
    ++cyc;
    set(ACC, 0x1u, mul(0x1u, vf0, iN(vu))); // 0x11C0
    vi[15] = static_cast<int16_t>(vi[7] | vi[9]);
    ++cyc;
    set(27, 0x1u, madd(0x1u, n[27], bcast<2u>(n[27]))); // the old vf27.w, and ISW.x vi15
    stw(vu, ctx, cyc, qaddr(vi[14], 0), vi[15], 0x8u);
    ++cyc;
    set(17, 0x1u, _mm_max_ps(n[3], n[22])); // 0x11D0
    ++cyc;
    set(ACC, 0xDu, mul(0xDu, n[26], bcast<3u>(vf0)));
    ++cyc;
    clip(15); // 0x11E0
    ++cyc;
    set(ACC, 0xDu, madd(0xDu, n[23], bcast<0u>(n[6])));
    ++cyc;

    for (;;)
    {
        // 0x11F0: the vertex in vf03/vf09/vf11, the next one transformed into vf04 and judged.
        set(17, 0x1u, _mm_min_ps(n[17], n[27]));
        load(9, 0xCu, vi[6], 1);
        ++cyc;
        set(17, 0xEu, mul(0xEu, n[3], qv()));
        load(11, 0xFu, vi[6], 2);
        ++cyc;
        set(ACC, 0xDu, madd(0xDu, n[24], bcast<1u>(n[6]))); // 0x1200
        vi[1] = fcand();
        ++cyc;
        set(4, 0xDu, madd(0xDu, n[25], bcast<2u>(n[6]))); // IBNE vi01, vi00, 0x1228
        const bool outside = vi[1] != 0;
        ++cyc;
        set(7, 0xEu, mul(0xEu, n[9], qv())); // 0x1210, the delay slot
        ++cyc;
        set(17, 0xFu, sub(0xFu, n[17], outside ? n[19] : n[22])); // 0x1218 or 0x1228, then B 0x1238
        ++cyc;
        setRaw(11, 0xFu, ftoi<0u>(n[11]));
        ++cyc;
        set(16, 0x2u, madd(0x2u, n[20], bcast<3u>(n[4]))); // 0x1238
        vi[6] = static_cast<int16_t>(vi[6] + 4);
        bool more = vi[6] != vi[10]; // IBEQ at 0x1260
        ++cyc;
        set(16, 0xDu, mul(0xDu, n[4], n[20])); // DIV Q, vf27.z, vf04.w
        divide(laneF<2u>(r[27]), laneF<3u>(r[4]));
        ++cyc;
        setRaw(17, 0xFu, ftoi<4u>(n[17])); // 0x1248
        load(5, 0xEu, vi[6], 4);
        ++cyc;
        set(18, 0x1u, _mm_max_ps(n[4], n[22]));
        sqi(7, vi[5]);
        ++cyc;
        set(ACC, 0xDu, mul(0xDu, n[26], bcast<3u>(vf0), more ? nullptr : &lastFolded)); // 0x1258
        sqi(11, vi[5]);
        ++cyc;
        clip(16); // IBEQ vi06, vi10, 0x12F0
        ++cyc;
        set(ACC, 0xDu, madd(0xDu, n[23], bcast<0u>(n[5]), more ? nullptr : &inFlight)); // 0x1268, the delay slot
        sqi(17, vi[5]);
        ++cyc;
        if (!more)
            break;

        // 0x1270: the vertex in vf04/vf10/vf12, the next one transformed into vf03 and judged.
        set(18, 0x1u, _mm_min_ps(n[18], n[27]));
        load(10, 0xCu, vi[6], 1);
        ++cyc;
        set(18, 0xEu, mul(0xEu, n[4], qv()));
        load(12, 0xFu, vi[6], 2);
        ++cyc;
        set(ACC, 0xDu, madd(0xDu, n[24], bcast<1u>(n[5]))); // 0x1280
        vi[1] = fcand();
        ++cyc;
        set(3, 0xDu, madd(0xDu, n[25], bcast<2u>(n[5]))); // IBNE vi01, vi00, 0x12A8
        const bool outside2 = vi[1] != 0;
        ++cyc;
        set(8, 0xEu, mul(0xEu, n[10], qv())); // 0x1290, the delay slot
        ++cyc;
        set(18, 0xFu, sub(0xFu, n[18], outside2 ? n[19] : n[22])); // 0x1298 or 0x12A8, then B 0x12B8
        ++cyc;
        setRaw(12, 0xFu, ftoi<0u>(n[12]));
        ++cyc;
        set(15, 0x2u, madd(0x2u, n[20], bcast<3u>(n[3]))); // 0x12B8
        vi[6] = static_cast<int16_t>(vi[6] + 4);
        more = vi[6] != vi[10]; // IBNE at 0x12E0
        ++cyc;
        set(15, 0xDu, mul(0xDu, n[3], n[20])); // DIV Q, vf27.z, vf03.w
        divide(laneF<2u>(r[27]), laneF<3u>(r[3]));
        ++cyc;
        setRaw(18, 0xFu, ftoi<4u>(n[18])); // 0x12C8
        load(6, 0xEu, vi[6], 4);
        ++cyc;
        set(17, 0x1u, _mm_max_ps(n[3], n[22]));
        sqi(8, vi[5]);
        ++cyc;
        set(ACC, 0xDu, mul(0xDu, n[26], bcast<3u>(vf0), more ? nullptr : &lastFolded)); // 0x12D8
        sqi(12, vi[5]);
        ++cyc;
        clip(15); // IBNE vi06, vi10, 0x11F0
        ++cyc;
        set(ACC, 0xDu, madd(0xDu, n[23], bcast<0u>(n[6]), more ? nullptr : &inFlight)); // 0x12E8, the delay slot
        sqi(18, vi[5]);
        ++cyc;
        if (!more)
            break;
    }
    // 0x12F0: B 0x2A80, XGKICK vi14 in its delay slot.
    ++cyc;
    {
        const uint64_t at = cyc;
        xgkickStall(vu, ctx, cyc, at, std::numeric_limits<uint64_t>::max() / 4u);
        xgkickStart(vu, ctx, cyc, vi[14]);
    }
    ++cyc;

    for (uint32_t i = 1; i < 32u; ++i)
    {
        _mm_storeu_ps(vu.m_state.vf[i], r[i]);
        _mm_store_ps(ctx.norm[i], n[i]);
    }
    _mm_storeu_ps(vu.m_state.acc, r[ACC]);
    _mm_store_ps(ctx.norm[ACC], n[ACC]);
    for (uint32_t i = 1; i < 16u; ++i)
        vu.m_state.vi[i] = vi[i];
    syncQ();
    vu.m_state.q = q;
    // MAC and status as the last FMAC the pipeline has passed leaves them (the sticky bits of the one still in it are
    // in already; its fold adds nothing); that one goes to the compiled code's FIFO.
    {
        const auto nibbles = [](uint32_t mac)
        {
            return ((mac & 0x000Fu) != 0u ? 1u : 0u) | ((mac & 0x00F0u) != 0u ? 2u : 0u) | ((mac & 0x0F00u) != 0u ? 4u : 0u) |
                   ((mac & 0xF000u) != 0u ? 8u : 0u);
        };
        vu.m_state.mac = lastFolded.mac;
        status = (status & 0xFF0u) | nibbles(lastFolded.mac) | ((stickyOf(accZero, accSign) | accScalar) << 6);
        pushFmacFlags(vu, ctx, inFlight.cycle, inFlight.mac, inFlight.status, inFlight.extra);
    }
    vu.m_state.status = status;
    vu.m_fdiv = {};
    if (pending)
        queueQAt(vu, pendingReady - 7u, pendingValue, 7u, pendingDi); // still in flight
    while (clipHead != clipTail && clips[clipHead & 3u].ready <= cyc)
        visible = clips[clipHead++ & 3u].value;
    vu.m_state.clip = visible;
    vu.m_workingClip = working;
    for (; clipHead != clipTail; ++clipHead)
    {
        Vu1FlagRecord &record = clipPush(vu, ctx, clips[clipHead & 3u].ready - VU1Interpreter::kFmacLatency);
        record.clip = clips[clipHead & 3u].value;
        record.writes = Vu1FlagRecord::kClip;
    }
    for (uint32_t reg = 0; reg < 32u; ++reg)
        for (uint32_t lane = 0; lane < 4u; ++lane)
            vu.m_vfReady[reg][lane] = std::min<uint64_t>(vu.m_vfReady[reg][lane], cyc);
    for (uint32_t reg = 0; reg < 16u; ++reg)
        vu.m_viReady[reg] = std::min<uint64_t>(vu.m_viReady[reg], cyc);
    vu.m_viBranchBackupValid = false;
    ctx.cycle = cyc;
    vu.m_state.pc = base + (0x2A80u - 0x1118u);
    return StepResult::Continue;
}

// The textured strip output with a transform and the ADC bit from CLIP, 0x0FD0-0x1118 (other renderers hold the same
// code at 0x1078, 0x12A0 and 0x1348; the addresses below are those of the 0x0FD0 copy). The first two vertices'
// positions come from vi01 (+0, +4), the rest from XTOP + 8 on, two vertices ahead of their output. Each vertex goes
// through vf28-vf31 (an ACC chain into vf03/vf04, z = vf31.z), is judged by CLIP (x, y, w scaled by vf26, z =
// vf27.z + vf26.z*w) and written as ST*q (z 1), the colour (FTOI0) and FTOI4(pos*q + vf02) with w 0x7FFF, or -32768
// (the ADC bit) where FCAND 0x3FFFF finds one of the last three judgements outside; q = 1/w. The first FCAND also sees
// the two judgements before the routine. Two vertices a loop, then B 0x2A80 (relative: the entry + 0x1AB0) with XGKICK
// in its delay slot. No pair stalls; Q follows DIV's 7 cycles and FCAND sees a CLIP 5 cycles later. It keeps the FMAC
// flags as the strip output with the ADC bit does.
template <>
VU1InterpreterAccess::StepResult VU1InterpreterAccess::fastBlock<kTexTransformKey, 0u>(VU1Interpreter &vu, Vu1FastCtx &ctx)
{
    static RoutineCounters counters{"textured transform"};
    const uint32_t base = vu.m_state.pc;
    if ((base != 0x0FD0u && base != 0x1078u && base != 0x12A0u && base != 0x1348u) || (enabledEntries() & 8192u) == 0u)
        return StepResult::Fallback;
    uint8_t *const mem = ctx.mem;
    int32_t vi[16];
    for (uint32_t i = 0; i < 16u; ++i)
        vi[i] = vu.m_state.vi[i];
    const int32_t top = static_cast<int16_t>(vu.m_state.top & 0x3FFu);
    uint64_t cyc = ctx.cycle;
    // The vertices from XTOP to vi10, four qwords each, within the cycle budget (15 pairs, 12 a vertex, 2), and the
    // registers the routine reads before it writes them ready (vf09.w and vf10.w go out with ST): anything else is left
    // to the compiled code. A DIV in flight must be done by the routine's own (10 pairs in).
    const int32_t vertices = (vi[10] - top) / 4;
    bool ready = vi[10] > top && vi[10] <= 0x400 && ((vi[10] - top) & 3) == 0 &&
                 cyc + 17u + 12u * static_cast<uint64_t>(vertices) <= ctx.budget &&
                 !(vu.m_fdiv.valid && vu.m_fdiv.readyCycle > cyc + 10u);
    for (const uint32_t reg : {2u, 9u, 10u, 28u, 29u, 30u, 31u})
        for (uint32_t lane = 0; lane < 4u; ++lane)
            ready = ready && vu.m_vfReady[reg][lane] <= cyc;
    for (const uint32_t reg : {1u, 9u, 10u, 14u})
        ready = ready && vu.m_viReady[reg] <= cyc;
    if (!ready)
    {
        countRoutine(counters, false);
        return StepResult::Fallback;
    }
    countRoutine(counters, true);

    __m128 r[33], n[33];
    for (uint32_t i = 0; i < 32u; ++i)
    {
        r[i] = _mm_loadu_ps(vu.m_state.vf[i]);
        n[i] = _mm_load_ps(ctx.norm[i]);
    }
    r[32] = _mm_loadu_ps(vu.m_state.acc);
    n[32] = _mm_load_ps(ctx.norm[32]);
    constexpr uint32_t ACC = 32u;
    const __m128 vf0 = kVf0();
    const auto set = [&](uint32_t reg, uint32_t dest, __m128 value) TOA_INLINE_LAMBDA
    {
        r[reg] = blendDest(r[reg], value, dest);
        n[reg] = blendDest(n[reg], value, dest);
    };
    const auto setRaw = [&](uint32_t reg, uint32_t dest, __m128 value) TOA_INLINE_LAMBDA // a value that may not be normalized
    {
        r[reg] = blendDest(r[reg], value, dest);
        n[reg] = blendDest(n[reg], vnorm(value), dest);
    };
    const auto load = [&](uint32_t reg, uint32_t dest, int32_t at, int32_t imm) TOA_INLINE_LAMBDA
    { setRaw(reg, dest, ldq(mem, qaddr(at, imm))); };
    const auto sqi = [&](uint32_t reg, int32_t &at) TOA_INLINE_LAMBDA
    {
        stq(vu, ctx, cyc, qaddr(at, 0), r[reg], 0xFu);
        at = static_cast<int16_t>(at + 1);
    };
    const auto rotate = [](__m128 value) { return _mm_shuffle_ps(value, value, _MM_SHUFFLE(0, 3, 2, 1)); }; // MR32
    const auto mfir = [](int32_t value) // MFIR: the integer register sign-extended
    { return _mm_castsi128_ps(_mm_set1_epi32(static_cast<int16_t>(value))); };

    commitFlags(vu, ctx, std::numeric_limits<uint64_t>::max() / 2u);
    if (vu.m_fdiv.valid)
        commitDivResult(vu);
    uint32_t status = vu.m_state.status;
    // The FMAC flags as the compiled code keeps them (vu1_recomp's dead-flag analysis, the same in every image of the
    // family): only the MUL.xyw at 0x1088/0x10E8 and the MADDz in the branch's delay slot leave a MAC/status record;
    // every other FMAC gives its value and no flags (fmacE). The records of a finished pass are folded here in order
    // (nothing in the loop reads MAC or status); the last pass's two go into the flag pipeline at the exit.
    struct FlagRecord
    {
        uint64_t cycle;
        uint32_t mac;
        uint32_t status;
        uint32_t extra;
    } mulRecord{}, maddRecord{};
    uint32_t mac = vu.m_state.mac;
    const auto fold = [&](const FlagRecord &record) TOA_INLINE_LAMBDA // foldFlag
    {
        mac = record.mac;
        const uint32_t current = record.status & 0xFu;
        status = (status & 0xFF0u) | current | ((current | record.extra) << 6);
    };
    const auto add = [&](uint32_t dest, __m128 s, __m128 t) TOA_INLINE_LAMBDA
    {
        __m128 unused;
        return fmacE<FK::Add>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused);
    };
    const auto mul = [&](uint32_t dest, __m128 s, __m128 t, FlagRecord *record = nullptr) TOA_INLINE_LAMBDA
    {
        __m128 unused;
        if (record) // fmacF and the segment's record: its own flags are its sticky bits too
        {
            FmacFlags flags;
            const __m128 value = fmacF<FK::Mul>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused, flags);
            *record = {cyc, flags.mac, flags.status, flags.status | flags.extra};
            return value;
        }
        return fmacE<FK::Mul>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused);
    };
    const auto madd = [&](uint32_t dest, __m128 s, __m128 t, FlagRecord *record = nullptr) TOA_INLINE_LAMBDA
    {
        __m128 unused;
        if (record) // fmac: the full record
        {
            FmacFlags flags;
            const __m128 value = fmacF<FK::Madd>(vu, ctx, cyc, dest, s, t, n[ACC], unused, flags);
            *record = {cyc, flags.mac, flags.status, flags.extra};
            return value;
        }
        return fmacE<FK::Madd>(vu, ctx, cyc, dest, s, t, n[ACC], unused);
    };
    // CLIP shifts into the working flags at once; FCAND reads the visible ones, which follow 4 cycles later.
    uint32_t working = vu.m_workingClip;
    uint32_t visible = vu.m_state.clip;
    struct PendingClip
    {
        uint64_t ready;
        uint32_t value;
    } clips[4];
    uint32_t clipHead = 0u, clipTail = 0u;
    const auto clip = [&](uint32_t reg) TOA_INLINE_LAMBDA // CLIPw.xyz vfNN.xyz, vfNN.w
    {
        working = ((working << 6) | clipBits(r[reg], r[reg])) & 0xFFFFFFu;
        if (clipTail - clipHead == 4u) // not reached: an FCAND reads each CLIP 5 cycles later
            visible = clips[clipHead++ & 3u].value;
        clips[clipTail++ & 3u] = {cyc + VU1Interpreter::kFmacLatency, working};
    };
    const auto fcand = [&]() TOA_INLINE_LAMBDA // FCAND vi01, 0x03FFFF
    {
        while (clipHead != clipTail && clips[clipHead & 3u].ready <= cyc)
            visible = clips[clipHead++ & 3u].value;
        return (visible & 0x3FFFFu) != 0u ? 1 : 0;
    };
    // Q: the committed value, and the DIV in flight.
    float q = vu.m_state.q;
    bool pending = false;
    float pendingValue = 0.0f;
    uint64_t pendingReady = 0u;
    uint32_t pendingDi = 0u;
    const auto syncQ = [&]() TOA_INLINE_LAMBDA
    {
        if (pending && pendingReady <= cyc)
        {
            q = pendingValue;
            status = (status & 0xFCFu) | pendingDi | (pendingDi << 6);
            pending = false;
        }
    };
    const auto qv = [&]() TOA_INLINE_LAMBDA
    {
        syncQ();
        return vnorm(_mm_set1_ps(q));
    };
    const auto divide = [&](float denRaw) TOA_INLINE_LAMBDA // DIV Q, vf00.w, den; the one before is done by then
    {
        syncQ();
        const float num = 1.0f;
        const float den = vu.normalizeOperand(denRaw);
        uint32_t di = 0u;
        float result;
        if (den == 0.0f)
        {
            di = 0x20u;
            result = std::signbit(den) ? -std::numeric_limits<float>::max() : std::numeric_limits<float>::max();
        }
        else
            result = num / den;
        uint32_t ignored = 0u;
        pendingValue = vu.normalizeResult(result, ignored);
        pendingReady = cyc + 7u;
        pendingDi = di;
        pending = true;
    };

    // 0x0FD0-0x1040: vf26, vf27, the GIF tag, the first two vertices transformed, the first judged.
    set(26, 0x1u, mul(0x1u, vf0, bcast<3u>(vf0))); // MULw.w vf26.w, vf00.w, vf00w
    load(5, 0xEu, vi[1], 0);
    ++cyc;
    set(3, 0x2u, add(0x2u, vf0, bcast<2u>(n[31]))); // 0x0FD8
    load(27, 0xFu, 0, 1021);
    ++cyc;
    set(4, 0x2u, add(0x2u, vf0, bcast<2u>(n[31])));
    load(26, 0x6u, 0, 1022);
    ++cyc;
    set(ACC, 0xDu, mul(0xDu, n[31], bcast<3u>(vf0))); // 0x0FE8
    load(1, 0x7u, 0, 1018);
    ++cyc;
    set(ACC, 0xDu, madd(0xDu, n[28], bcast<0u>(n[5])));
    set(7, 0x2u, rotate(vf0)); // MR32.z vf07.z, vf00.z
    ++cyc;
    set(ACC, 0xDu, madd(0xDu, n[29], bcast<1u>(n[5]))); // 0x0FF8
    setRaw(26, 0x8u, rotate(r[27])); // MR32.x vf26.x, vf27.x
    ++cyc;
    set(3, 0xDu, madd(0xDu, n[30], bcast<2u>(n[5])));
    load(6, 0xEu, vi[1], 4);
    ++cyc;
    set(27, 0xDu, mul(0xDu, n[31], bcast<3u>(vf0))); // 0x1008
    stq(vu, ctx, cyc, qaddr(vi[14], 0), r[1], 0x7u);
    ++cyc;
    set(ACC, 0xDu, mul(0xDu, n[31], bcast<3u>(vf0)));
    vi[6] = top;
    ++cyc;
    set(ACC, 0x2u, add(0x2u, n[27], vf0)); // 0x1018
    vi[5] = static_cast<int16_t>(vi[14] + 1);
    ++cyc;
    set(15, 0x2u, madd(0x2u, n[26], bcast<3u>(n[3]))); // DIV Q, vf00.w, vf03.w
    divide(laneF<3u>(r[3]));
    ++cyc;
    set(15, 0xDu, mul(0xDu, n[3], n[26])); // 0x1028
    vi[7] = 0x7FFF;
    ++cyc;
    set(ACC, 0xDu, madd(0xDu, n[28], bcast<0u>(n[6])));
    vi[8] = static_cast<int16_t>(vi[7] + 1);
    ++cyc;
    set(ACC, 0xDu, madd(0xDu, n[29], bcast<1u>(n[6]))); // 0x1038
    vi[15] = static_cast<int16_t>(vi[8] | vi[9]);
    ++cyc;
    set(4, 0xDu, madd(0xDu, n[30], bcast<2u>(n[6]))); // ISW.x vi15
    stw(vu, ctx, cyc, qaddr(vi[14], 0), vi[15], 0x8u);
    ++cyc;

    for (;;)
    {
        // 0x1048: the vertex in vf03/vf15 judged and written, the one after next transformed into vf03.
        clip(15);
        load(7, 0xCu, vi[6], 1);
        ++cyc;
        set(ACC, 0xEu, mul(0xEu, n[2], bcast<3u>(vf0))); // 0x1050
        load(11, 0xFu, vi[6], 2);
        ++cyc;
        set(19, 0xEu, madd(0xEu, n[3], qv()));
        vi[6] = static_cast<int16_t>(vi[6] + 4);
        bool more = vi[6] != vi[10]; // IBEQ at 0x1098
        ++cyc;
        set(ACC, 0xFu, mul(0xFu, n[27], bcast<3u>(vf0))); // 0x1060
        load(5, 0xEu, vi[6], 4);
        ++cyc;
        set(9, 0xEu, mul(0xEu, n[7], qv())); // DIV Q, vf00.w, vf04.w
        divide(laneF<3u>(r[4]));
        ++cyc;
        setRaw(11, 0xFu, ftoi<0u>(n[11])); // 0x1070
        vi[1] = fcand();
        ++cyc;
        setRaw(19, 0xEu, ftoi<4u>(n[19]));
        vi[1] = static_cast<int16_t>(vi[7] + vi[1]);
        ++cyc;
        set(16, 0x2u, madd(0x2u, n[26], bcast<3u>(n[4]))); // 0x1080
        setRaw(19, 0x1u, mfir(vi[1]));
        ++cyc;
        set(16, 0xDu, mul(0xDu, n[4], n[26], &mulRecord));
        sqi(9, vi[5]);
        ++cyc;
        set(ACC, 0xDu, madd(0xDu, n[28], bcast<0u>(n[5]))); // 0x1090
        sqi(11, vi[5]);
        ++cyc;
        set(ACC, 0xDu, madd(0xDu, n[29], bcast<1u>(n[5])));
        ++cyc;
        set(3, 0xDu, madd(0xDu, n[30], bcast<2u>(n[5]), &maddRecord)); // 0x10A0, the delay slot
        sqi(19, vi[5]);
        ++cyc;
        if (!more)
            break;
        fold(mulRecord);
        fold(maddRecord);

        // 0x10A8: the vertex in vf04/vf16, the one after next into vf04.
        clip(16);
        load(7, 0xCu, vi[6], 1);
        ++cyc;
        set(ACC, 0xEu, mul(0xEu, n[2], bcast<3u>(vf0))); // 0x10B0
        load(12, 0xFu, vi[6], 2);
        ++cyc;
        set(20, 0xEu, madd(0xEu, n[4], qv()));
        vi[6] = static_cast<int16_t>(vi[6] + 4);
        more = vi[6] != vi[10]; // IBNE at 0x10F8
        ++cyc;
        set(ACC, 0xFu, mul(0xFu, n[27], bcast<3u>(vf0))); // 0x10C0
        load(6, 0xEu, vi[6], 4);
        ++cyc;
        set(10, 0xEu, mul(0xEu, n[7], qv())); // DIV Q, vf00.w, vf03.w
        divide(laneF<3u>(r[3]));
        ++cyc;
        setRaw(12, 0xFu, ftoi<0u>(n[12])); // 0x10D0
        vi[1] = fcand();
        ++cyc;
        setRaw(20, 0xEu, ftoi<4u>(n[20]));
        vi[1] = static_cast<int16_t>(vi[7] + vi[1]);
        ++cyc;
        set(15, 0x2u, madd(0x2u, n[26], bcast<3u>(n[3]))); // 0x10E0
        setRaw(20, 0x1u, mfir(vi[1]));
        ++cyc;
        set(15, 0xDu, mul(0xDu, n[3], n[26], &mulRecord));
        sqi(10, vi[5]);
        ++cyc;
        set(ACC, 0xDu, madd(0xDu, n[28], bcast<0u>(n[6]))); // 0x10F0
        sqi(12, vi[5]);
        ++cyc;
        set(ACC, 0xDu, madd(0xDu, n[29], bcast<1u>(n[6])));
        ++cyc;
        set(4, 0xDu, madd(0xDu, n[30], bcast<2u>(n[6]), &maddRecord)); // 0x1100, the delay slot
        sqi(20, vi[5]);
        ++cyc;
        if (!more)
            break;
        fold(mulRecord);
        fold(maddRecord);
    }
    // 0x1108: B 0x2A80, XGKICK vi14 in its delay slot.
    ++cyc;
    {
        const uint64_t at = cyc;
        xgkickStall(vu, ctx, cyc, at, std::numeric_limits<uint64_t>::max() / 4u);
        xgkickStart(vu, ctx, cyc, vi[14]);
    }
    ++cyc;

    for (uint32_t i = 1; i < 32u; ++i)
    {
        _mm_storeu_ps(vu.m_state.vf[i], r[i]);
        _mm_store_ps(ctx.norm[i], n[i]);
    }
    _mm_storeu_ps(vu.m_state.acc, r[ACC]);
    _mm_store_ps(ctx.norm[ACC], n[ACC]);
    for (uint32_t i = 1; i < 16u; ++i)
        vu.m_state.vi[i] = vi[i];
    syncQ();
    vu.m_state.q = q;
    vu.m_state.mac = mac;
    vu.m_state.status = status;
    pushFmacFlags(vu, ctx, mulRecord.cycle, mulRecord.mac, mulRecord.status, mulRecord.extra);
    pushFmacFlags(vu, ctx, maddRecord.cycle, maddRecord.mac, maddRecord.status, maddRecord.extra);
    vu.m_fdiv = {};
    if (pending)
        queueQAt(vu, pendingReady - 7u, pendingValue, 7u, pendingDi); // still in flight
    while (clipHead != clipTail && clips[clipHead & 3u].ready <= cyc)
        visible = clips[clipHead++ & 3u].value;
    vu.m_state.clip = visible;
    vu.m_workingClip = working;
    for (; clipHead != clipTail; ++clipHead)
    {
        Vu1FlagRecord &record = clipPush(vu, ctx, clips[clipHead & 3u].ready - VU1Interpreter::kFmacLatency);
        record.clip = clips[clipHead & 3u].value;
        record.writes = Vu1FlagRecord::kClip;
    }
    for (uint32_t reg = 0; reg < 32u; ++reg)
        for (uint32_t lane = 0; lane < 4u; ++lane)
            vu.m_vfReady[reg][lane] = std::min<uint64_t>(vu.m_vfReady[reg][lane], cyc);
    for (uint32_t reg = 0; reg < 16u; ++reg)
        vu.m_viReady[reg] = std::min<uint64_t>(vu.m_viReady[reg], cyc);
    vu.m_viBranchBackupValid = false;
    ctx.cycle = cyc;
    vu.m_state.pc = base + (0x2A80u - 0x0FD0u);
    return StepResult::Continue;
}
// <proj-dual>
// The projected strip and its flat copy, 0x2778-0x29E0 (images 608a... and the others of the family; the same bytes
// at 0x3700, 0x2A48 and 0x39D0, the code is position independent): BAL vi08 from the pre-pass. Part A projects the
// vertices from vi06 to the end vi07 gives (two a pass, 21 pairs), kicks two packets (vi02 = 957, vi14) and rotates
// the three output buffers; part B writes a flat copy of the batch's x/y from vi01 (one vertex a half, 6 pairs), kicks
// vi02 = 960 and returns through JR vi08 with XGKICK vi14 in its delay slot. Every pair runs in program order at the
// compiled code's cycle; nothing stalls inside (each LQ and FMAC result is read 4 or more pairs later). Where a kick
// stalls up to the budget, or the next stretch would not fit, the compiled code takes over at that pc with the state
// it would have there. The FMAC flags: the MULw.xy at 0x2890 and the ADDz.xyz at 0x2958/0x2988 leave records, every
// other FMAC gives its value only (vu1_recomp's dead-flag analysis).
template <>
VU1InterpreterAccess::StepResult VU1InterpreterAccess::fastBlock<kProjDualKey, 0u>(VU1Interpreter &vu, Vu1FastCtx &ctx)
{
    static RoutineCounters counters{"projected strip"};
    const uint32_t base = vu.m_state.pc;
    if ((base != 0x2778u && base != 0x3700u && base != 0x2A48u && base != 0x39D0u) || (enabledEntries() & 131072u) == 0u)
        return StepResult::Fallback;
    uint8_t *const mem = ctx.mem;
    int32_t vi[16];
    for (uint32_t i = 0; i < 16u; ++i)
        vi[i] = vu.m_state.vi[i];
    uint64_t cyc = ctx.cycle;
    const uint64_t budget = ctx.budget;
    // The pass count of part A (vi02 = ((vi07 - vi01 + 4) & 0x7FF8) + vi01 against vi06, 8 qwords a pass) and the
    // half count of part B (vi04 from vi01 to vi07, 4 a half).
    const int32_t endA = i16(i16(i16(i16(vi[7] - vi[1]) + 4) & 0x7FF8) + vi[1]);
    const uint32_t spanA = static_cast<uint16_t>(endA - vi[6]);
    const uint32_t spanB = static_cast<uint16_t>(vi[7] - vi[1]);
    const uint32_t passes = spanA / 8u, halves = spanB / 4u;
    bool ready = (spanA & 7u) == 0u && passes >= 1u && passes <= 128u && (spanB & 3u) == 0u && halves >= 1u &&
                 halves <= 256u && cyc + 44u + 21u * passes + 6u * halves <= budget &&
                 !(vu.m_fdiv.valid && vu.m_fdiv.readyCycle > cyc + 10u);
    // Read before the routine writes them: vf02, vf31, the w lanes of vf03/vf04/vf09/vf10 (stored whole), vi01, vi06
    // (third pair), vi07, vi08 (JR), vi09, vi12, vi13, vi14.
    for (const uint32_t reg : {2u, 3u, 4u, 9u, 10u, 31u})
        for (uint32_t lane = 0; lane < 4u; ++lane)
            ready = ready && vu.m_vfReady[reg][lane] <= cyc;
    for (const uint32_t reg : {1u, 7u, 9u, 12u, 13u, 14u})
        ready = ready && vu.m_viReady[reg] <= cyc;
    ready = ready && vu.m_viReady[6] <= cyc + 2u && vu.m_viReady[8] <= cyc + 2u;
    if (!ready)
    {
        countRoutine(counters, false);
        return StepResult::Fallback;
    }
    countRoutine(counters, true);

    __m128 r[33], n[33];
    for (uint32_t i = 0; i < 32u; ++i)
    {
        r[i] = _mm_loadu_ps(vu.m_state.vf[i]);
        n[i] = _mm_load_ps(ctx.norm[i]);
    }
    r[32] = _mm_loadu_ps(vu.m_state.acc);
    n[32] = _mm_load_ps(ctx.norm[32]);
    constexpr uint32_t ACC = 32u;
    const __m128 vf0 = kVf0();
    const auto set = [&](uint32_t reg, uint32_t dest, __m128 value) TOA_INLINE_LAMBDA
    {
        r[reg] = blendDest(r[reg], value, dest);
        n[reg] = blendDest(n[reg], value, dest);
    };
    const auto setRaw = [&](uint32_t reg, uint32_t dest, __m128 value) TOA_INLINE_LAMBDA // a value that may not be normalized
    {
        r[reg] = blendDest(r[reg], value, dest);
        n[reg] = blendDest(n[reg], vnorm(value), dest);
    };
    const auto load = [&](uint32_t reg, uint32_t dest, int32_t at, int32_t imm) TOA_INLINE_LAMBDA
    { setRaw(reg, dest, ldq(mem, qaddr(at, imm))); };
    const auto store = [&](uint32_t reg, uint32_t dest, int32_t at, int32_t imm) TOA_INLINE_LAMBDA
    { stq(vu, ctx, cyc, qaddr(at, imm), r[reg], dest); };
    const auto sqi = [&](uint32_t reg, int32_t &at) TOA_INLINE_LAMBDA
    {
        stq(vu, ctx, cyc, qaddr(at, 0), r[reg], 0xFu);
        at = i16(at + 1);
    };

    commitFlags(vu, ctx, std::numeric_limits<uint64_t>::max() / 2u);
    if (vu.m_fdiv.valid)
        commitDivResult(vu);
    uint32_t status = vu.m_state.status;
    uint32_t mac = vu.m_state.mac;
    // The flag records: the two latest go into the flag pipeline at the exit, older ones (12 or more cycles back, so
    // long committed) are folded here in order. Nothing in the routine reads MAC or status.
    struct FlagRecord
    {
        uint64_t cycle;
        uint32_t mac;
        uint32_t status;
        uint32_t extra;
    } records[2]{};
    uint32_t recordCount = 0u;
    const auto record = [&](const FmacFlags &flags) TOA_INLINE_LAMBDA
    {
        const FlagRecord next{cyc, flags.mac, flags.status, flags.status | flags.extra};
        if (recordCount < 2u)
        {
            records[recordCount++] = next;
            return;
        }
        mac = records[0].mac; // foldFlag
        const uint32_t current = records[0].status & 0xFu;
        status = (status & 0xFF0u) | current | ((current | records[0].extra) << 6);
        records[0] = records[1];
        records[1] = next;
    };
    const auto add = [&](uint32_t dest, __m128 s, __m128 t, bool flagged = false) TOA_INLINE_LAMBDA
    {
        __m128 unused;
        if (flagged)
        {
            FmacFlags flags;
            const __m128 value = fmacF<FK::Add>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused, flags);
            record(flags);
            return value;
        }
        return fmacE<FK::Add>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused);
    };
    const auto mul = [&](uint32_t dest, __m128 s, __m128 t, bool flagged = false) TOA_INLINE_LAMBDA
    {
        __m128 unused;
        if (flagged)
        {
            FmacFlags flags;
            const __m128 value = fmacF<FK::Mul>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused, flags);
            record(flags);
            return value;
        }
        return fmacE<FK::Mul>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused);
    };
    const auto madd = [&](uint32_t dest, __m128 s, __m128 t) TOA_INLINE_LAMBDA
    {
        __m128 unused;
        return fmacE<FK::Madd>(vu, ctx, cyc, dest, s, t, n[ACC], unused);
    };
    // Q: the committed value, and the DIV in flight (two DIVs are 9 or more pairs apart, the first 10 pairs in).
    float q = vu.m_state.q;
    bool pending = false;
    float pendingValue = 0.0f;
    uint64_t pendingReady = 0u;
    uint32_t pendingDi = 0u;
    const auto syncQ = [&]() TOA_INLINE_LAMBDA
    {
        if (pending && pendingReady <= cyc)
        {
            q = pendingValue;
            status = (status & 0xFCFu) | pendingDi | (pendingDi << 6);
            pending = false;
        }
    };
    const auto qv = [&]() TOA_INLINE_LAMBDA
    {
        syncQ();
        return vnorm(_mm_set1_ps(q));
    };
    const auto divide = [&](float denRaw) TOA_INLINE_LAMBDA // DIV Q, vf00.w, den
    {
        syncQ();
        const float den = vu.normalizeOperand(denRaw);
        uint32_t di = 0u;
        float result;
        if (den == 0.0f)
        {
            di = 0x20u;
            result = std::signbit(den) ? -std::numeric_limits<float>::max() : std::numeric_limits<float>::max();
        }
        else
            result = 1.0f / den;
        uint32_t ignored = 0u;
        pendingValue = vu.normalizeResult(result, ignored);
        pendingReady = cyc + 7u;
        pendingDi = di;
        pending = true;
    };

    const uint32_t shift = base - 0x2778u; // exit pcs: the 0x2778 image's, moved with the code
    uint32_t exitPc = 0u;
    bool jumped = false; // exitPc is JR vi08's target, not one of the routine's pcs
    StepResult result = StepResult::Continue;
    int32_t backupValue = 0;
    uint32_t backupReg = 0u;
    bool backupValid = false;
    // XGKICK: the compiled code's budget check and stall; false = it takes the kick from here.
    const auto kick = [&](int32_t address) TOA_INLINE_LAMBDA
    {
        if (cyc >= budget || !xgkickStall(vu, ctx, cyc, cyc, budget))
            return false;
        xgkickStart(vu, ctx, cyc, address);
        ++cyc;
        return true;
    };

    // 0x2778-0x2808: the constants, the first vertex pair loaded, the first DIV, the end of part A.
    load(1, 0x7u, 0, 1018);
    ++cyc;
    load(23, 0x3u, 0, 1014);
    ++cyc;
    load(5, 0xFu, vi[6], 0);
    ++cyc;
    load(7, 0xDu, vi[6], 1);
    ++cyc;
    set(ACC, 0xFu, add(0xFu, n[2], bcast<0u>(vf0))); // 0x2798 ADDAx
    load(11, 0xFu, vi[6], 2);
    ++cyc;
    {
        __m128 unused; // 0x27A0 MSUBAz.w ACC.w, vf23.w, vf23z
        set(ACC, 0x1u, fmacE<FK::Msub>(vu, ctx, cyc, 0x1u, n[23], bcast<2u>(n[23]), n[ACC], unused));
    }
    load(6, 0xFu, vi[6], 4);
    ++cyc;
    set(17, 0x1u, madd(0x1u, n[5], bcast<2u>(n[23]))); // 0x27A8
    vi[5] = i16(vi[14] + 1);
    ++cyc;
    set(3, 0xCu, mul(0xCu, n[5], bcast<3u>(vf0)));
    vi[4] = i16(vi[12] + 1);
    ++cyc;
    set(3, 0x2u, add(0x2u, vf0, bcast<2u>(n[31]))); // 0x27B8
    vi[15] = 0x7FF8;
    ++cyc;
    set(4, 0x2u, add(0x2u, vf0, bcast<2u>(n[31])));
    store(1, 0x7u, vi[14], 0);
    ++cyc;
    set(15, 0x1u, _mm_min_ps(n[17], iN(vu))); // 0x27C8 MINIi.w | DIV Q, vf00.w, vf05.w
    divide(laneF<3u>(r[5]));
    ++cyc;
    set(7, 0x2u, add(0x2u, vf0, bcast<3u>(vf0)));
    vi[2] = i16(vi[7] - vi[1]);
    ++cyc;
    set(8, 0x2u, add(0x2u, vf0, bcast<3u>(vf0))); // 0x27D8
    vi[2] = i16(vi[2] + 4);
    ++cyc;
    vi[2] = i16(vi[2] & vi[15]);
    ++cyc;
    set(15, 0x1u, _mm_max_ps(n[15], n[2])); // 0x27E8
    vi[2] = i16(vi[2] + vi[1]);
    ++cyc;
    set(18, 0x1u, madd(0x1u, n[6], bcast<2u>(n[23])));
    vi[15] = i16(vi[15] + 8);
    ++cyc;
    set(4, 0xCu, mul(0xCu, n[6], bcast<3u>(vf0))); // 0x27F8
    vi[9] = i16(vi[15] | vi[9]);
    ++cyc;
    set(15, 0xEu, madd(0xEu, n[3], qv()));
    stw(vu, ctx, cyc, qaddr(vi[14], 0), vi[9], 0x8u);
    ++cyc;
    set(15, 0x1u, add(0x1u, n[15], bcast<2u>(n[5]))); // 0x2808
    ++cyc;

    // 0x2810-0x28B0: two vertices a pass, IBNE vi06, vi02 at 0x28A8.
    for (;;)
    {
        set(16, 0x1u, _mm_min_ps(n[18], iN(vu))); // 0x2810 MINIi.w | DIV Q, vf00.w, vf06.w
        divide(laneF<3u>(r[6]));
        ++cyc;
        set(9, 0xEu, mul(0xEu, n[7], qv()));
        load(5, 0xFu, vi[6], 8);
        ++cyc;
        setRaw(11, 0xFu, ftoi<0u>(n[11])); // 0x2820
        load(8, 0xDu, vi[6], 5);
        ++cyc;
        setRaw(15, 0xFu, ftoi<4u>(n[15]));
        load(12, 0xFu, vi[6], 6);
        ++cyc;
        set(16, 0x1u, _mm_max_ps(n[16], n[2])); // 0x2830
        vi[6] = i16(vi[6] + 8);
        ++cyc;
        set(17, 0x1u, madd(0x1u, n[5], bcast<2u>(n[23])));
        sqi(9, vi[5]);
        ++cyc;
        set(3, 0xCu, mul(0xCu, n[5], bcast<3u>(vf0))); // 0x2840
        sqi(11, vi[5]);
        ++cyc;
        store(11, 0xFu, vi[4], 1);
        ++cyc;
        set(16, 0xEu, madd(0xEu, n[4], qv())); // 0x2850
        store(15, 0xFu, vi[4], 2);
        ++cyc;
        set(16, 0x1u, add(0x1u, n[16], bcast<2u>(n[6])));
        sqi(15, vi[5]);
        ++cyc;
        set(15, 0x1u, _mm_min_ps(n[17], iN(vu))); // 0x2860 MINIi.w | DIV Q, vf00.w, vf05.w
        divide(laneF<3u>(r[5]));
        ++cyc;
        set(10, 0xEu, mul(0xEu, n[8], qv()));
        load(6, 0xFu, vi[6], 4);
        ++cyc;
        setRaw(12, 0xFu, ftoi<0u>(n[12])); // 0x2870
        load(7, 0xDu, vi[6], 1);
        ++cyc;
        setRaw(16, 0xFu, ftoi<4u>(n[16]));
        load(11, 0xFu, vi[6], 2);
        ++cyc;
        set(15, 0x1u, _mm_max_ps(n[15], n[2])); // 0x2880
        vi[4] = i16(vi[4] + 6);
        ++cyc;
        set(18, 0x1u, madd(0x1u, n[6], bcast<2u>(n[23])));
        sqi(10, vi[5]);
        ++cyc;
        set(4, 0xCu, mul(0xCu, n[6], bcast<3u>(vf0), true)); // 0x2890, a flag record
        sqi(12, vi[5]);
        ++cyc;
        store(12, 0xFu, vi[4], -2);
        ++cyc;
        set(15, 0xEu, madd(0xEu, n[3], qv())); // 0x28A0
        store(16, 0xFu, vi[4], -1);
        ++cyc;
        set(15, 0x1u, add(0x1u, n[15], bcast<2u>(n[5])));
        const bool more = vi[6] != vi[2];
        ++cyc;
        sqi(16, vi[5]); // 0x28B0, the delay slot
        ++cyc;
        if (!more)
            break;
    }
    // 0x28B8 B 0x28C8, IADDIU vi02, vi00, 957 in its delay slot; 0x28C8 XGKICK vi02.
    ++cyc;
    const int32_t endVi2 = vi[2];
    vi[2] = 957;
    ++cyc;
    if (!kick(vi[2]))
    {
        exitPc = 0x28C8u;
        backupValue = endVi2, backupReg = 2u, backupValid = true;
        goto leave;
    }
    if (cyc + 3u > budget)
    {
        exitPc = 0x28D0u;
        goto leave;
    }
    // 0x28D0-0x28F0: the buffers rotate (vi12 <- vi13 <- vi14 <- vi12) around XGKICK vi14.
    vi[15] = vi[12];
    ++cyc;
    vi[12] = vi[13];
    ++cyc;
    {
        const int32_t oldVi13 = vi[13];
        vi[13] = vi[14];
        ++cyc;
        if (!kick(vi[14]))
        {
            exitPc = 0x28E8u;
            backupValue = oldVi13, backupReg = 13u, backupValid = true;
            goto leave;
        }
    }
    if (cyc + 12u + 6u * halves > budget)
    {
        exitPc = 0x28F0u;
        goto leave;
    }
    vi[14] = vi[15];
    ++cyc;

    // 0x28F8-0x2940: part B's header and first vertex.
    load(1, 0x7u, 0, 956);
    ++cyc;
    vi[6] = i16(vi[13] + 1);
    ++cyc;
    load(5, 0x2u, vi[6], 0); // 0x2908
    ++cyc;
    vi[4] = vi[1];
    ++cyc;
    load(7, 0x3u, vi[4], 1); // 0x2918
    ++cyc;
    stw(vu, ctx, cyc, qaddr(vi[14], 0), vi[9], 0x8u);
    ++cyc;
    set(3, 0xEu, add(0xEu, vf0, bcast<2u>(n[5]))); // 0x2928
    load(6, 0x2u, vi[6], 3);
    ++cyc;
    vi[5] = i16(vi[14] + 1);
    ++cyc;
    store(1, 0x7u, vi[14], 0); // 0x2938
    ++cyc;
    ++cyc;

    // 0x2948-0x29A0: one vertex a half; IBEQ vi04, vi07 at 0x2968 and IBNE vi04, vi07 at 0x2998 end it.
    for (;;)
    {
        set(3, 0x8u, mul(0x8u, n[3], bcast<2u>(n[7]))); // 0x2948
        vi[4] = i16(vi[4] + 4);
        ++cyc;
        set(3, 0x4u, mul(0x4u, n[3], bcast<3u>(n[7])));
        load(8, 0x3u, vi[4], 1);
        ++cyc;
        set(4, 0xEu, add(0xEu, vf0, bcast<2u>(n[6]), true)); // 0x2958, a flag record
        vi[6] = i16(vi[6] + 6);
        ++cyc;
        load(5, 0x2u, vi[6], 0);
        ++cyc;
        bool done = vi[4] == vi[7]; // 0x2968
        ++cyc;
        store(3, 0xFu, vi[5], 0); // the delay slot
        ++cyc;
        if (done)
            break;
        set(4, 0x8u, mul(0x8u, n[4], bcast<2u>(n[8]))); // 0x2978
        vi[4] = i16(vi[4] + 4);
        ++cyc;
        set(4, 0x4u, mul(0x4u, n[4], bcast<3u>(n[8])));
        load(7, 0x3u, vi[4], 1);
        ++cyc;
        set(3, 0xEu, add(0xEu, vf0, bcast<2u>(n[5]), true)); // 0x2988, a flag record
        vi[5] = i16(vi[5] + 6);
        ++cyc;
        load(6, 0x2u, vi[6], 3);
        ++cyc;
        done = vi[4] == vi[7]; // 0x2998
        ++cyc;
        store(4, 0xFu, vi[5], -3); // the delay slot
        ++cyc;
        if (done)
            break;
    }
    // 0x29A8 IADDIU vi02, vi00, 960; 0x29B0 XGKICK vi02.
    {
        const int32_t oldVi2 = vi[2];
        vi[2] = 960;
        ++cyc;
        if (!kick(vi[2]))
        {
            exitPc = 0x29B0u;
            backupValue = oldVi2, backupReg = 2u, backupValid = true;
            goto leave;
        }
    }
    if (cyc + 4u > budget)
    {
        exitPc = 0x29B8u;
        goto leave;
    }
    // 0x29B8-0x29D8: the buffers rotate again; JR vi08 with XGKICK vi14 in its delay slot.
    vi[15] = vi[12];
    ++cyc;
    vi[12] = vi[13];
    ++cyc;
    vi[13] = vi[14];
    ++cyc;
    {
        const uint32_t target = (static_cast<uint32_t>(static_cast<uint16_t>(vi[8])) * 8u) & 0x3FFFu;
        ++cyc;
        if (!kick(vi[14]))
        {
            // The compiled code's exit in the delay slot: the branch still to be taken.
            vu.m_state.branchPending = true;
            vu.m_state.branchTarget = target;
            vu.m_state.branchDelay = 0u;
            exitPc = 0x29D8u;
            result = StepResult::Budget;
            goto leave;
        }
        exitPc = target;
        jumped = true;
    }

leave:
    for (uint32_t i = 1; i < 32u; ++i)
    {
        _mm_storeu_ps(vu.m_state.vf[i], r[i]);
        _mm_store_ps(ctx.norm[i], n[i]);
    }
    _mm_storeu_ps(vu.m_state.acc, r[ACC]);
    _mm_store_ps(ctx.norm[ACC], n[ACC]);
    for (uint32_t i = 1; i < 16u; ++i)
        vu.m_state.vi[i] = vi[i];
    syncQ();
    vu.m_state.q = q;
    vu.m_state.mac = mac;
    vu.m_state.status = status;
    for (uint32_t i = 0; i < recordCount; ++i)
        pushFmacFlags(vu, ctx, records[i].cycle, records[i].mac, records[i].status, records[i].extra);
    vu.m_fdiv = {};
    if (pending)
        queueQAt(vu, pendingReady - 7u, pendingValue, 7u, pendingDi); // still in flight
    // Every result is ready by now (the last FMAC and LQ are 4 or more pairs back at each exit); only the lanes the
    // routine writes are touched, the others keep what was pending.
    static constexpr struct
    {
        uint8_t reg, lanes; // bit k = lane k (x = 0)
    } kWritten[] = {{1, 0xE}, {3, 0x7}, {4, 0x7}, {5, 0xF}, {6, 0xF}, {7, 0xF}, {8, 0xF}, {9, 0x7}, {10, 0x7},
                    {11, 0xF}, {12, 0xF}, {15, 0xF}, {16, 0xF}, {17, 0x8}, {18, 0x8}, {23, 0xC}};
    for (const auto &written : kWritten)
        for (uint32_t lane = 0; lane < 4u; ++lane)
            if (written.lanes & (1u << lane))
                vu.m_vfReady[written.reg][lane] = std::min<uint64_t>(vu.m_vfReady[written.reg][lane], cyc);
    for (const uint32_t reg : {2u, 4u, 5u, 6u, 9u, 12u, 13u, 14u, 15u})
        vu.m_viReady[reg] = std::min<uint64_t>(vu.m_viReady[reg], cyc);
    vu.m_viBranchBackupValue = backupValue;
    vu.m_viBranchBackupReg = backupReg;
    vu.m_viBranchBackupValid = backupValid;
    ctx.cycle = cyc;
    vu.m_state.pc = jumped ? exitPc : exitPc + shift;
    return result;
}


// Tales of the Abyss renderers: the clipper's pre-pass, 0x1390-0x1508 (21 images; 16 hold it at 0x1438, and the
// addresses below are those of the 0x1390 copy). The same loop as the strip pre-pass (0x1410-0x1478 here is its
// 0x1388-0x13F0): each vertex position is transformed by vf28-vf31 (z left 0), stored back where it was read and judged
// by CLIP; the FCGET four pairs later ANDs the flags into vi02 (culled: 0x2758) and ORs them into vi03 (clipped: the
// clipper at 0x1510). A batch with no flag goes to the projected strip at 0x2778 by BAL vi08 (vi09 = 28, or vi07 =
// vi10 when vi05 = vi10 - (top + 0x70) <= 0). Unlike the strip pre-pass, the compiled code keeps the MAC/status of the
// MADDAy (0x1428, 0x1460) and the MULAw (0x1438, 0x1470) of each pass, so those two are exact and recorded; the MULAw
// is vf31 * vf00.w, the same value and flags every pass. The only stall is the entry's wait for vi01. PS2X_VU1_NATIVE_ENTRIES
// bit 262144, off by default.
template <>
VU1InterpreterAccess::StepResult VU1InterpreterAccess::fastBlock<kPreProjKey, 0u>(VU1Interpreter &vu, Vu1FastCtx &ctx)
{
    static RoutineCounters counters{"pre-pass proj"};
    const uint32_t base = vu.m_state.pc;
    if ((base != 0x1390u && base != 0x1438u) || (enabledEntries() & 262144u) == 0u)
        return StepResult::Fallback;
    const uint32_t shift = base - 0x1390u;
    uint8_t *const mem = ctx.mem;
    int32_t vi[16];
    for (uint32_t i = 0; i < 16u; ++i)
        vi[i] = vu.m_state.vi[i];
    const int32_t top = i16(static_cast<int32_t>(vu.m_state.top & 0x3FFu));
    const int32_t span = vi[10] - top;
    uint64_t cyc = std::max<uint64_t>(ctx.cycle, vu.m_viReady[1]); // 0x1390 LQ reads vi01
    const uint64_t budget = ctx.budget;
    // The batch from XTOP to vi10, four qwords a vertex, one CLIP a half.
    bool ready = span >= 4 && (span & 3) == 0 && span <= 0x400 && vu.m_viReady[10] <= cyc &&
                 cyc + 31u + 7u * static_cast<uint32_t>(span / 4) <= budget &&
                 !(vu.m_fdiv.valid && vu.m_fdiv.readyCycle > cyc + 26u);
    for (const uint32_t reg : {28u, 29u, 30u, 31u})
        for (uint32_t lane = 0; lane < 4u; ++lane)
            ready = ready && vu.m_vfReady[reg][lane] <= cyc;
    if (!ready)
    {
        countRoutine(counters, false);
        return StepResult::Fallback;
    }
    countRoutine(counters, true);

    __m128 r[33], n[33];
    for (uint32_t i = 0; i < 32u; ++i)
    {
        r[i] = _mm_loadu_ps(vu.m_state.vf[i]);
        n[i] = _mm_load_ps(ctx.norm[i]);
    }
    r[32] = _mm_loadu_ps(vu.m_state.acc);
    n[32] = _mm_load_ps(ctx.norm[32]);
    constexpr uint32_t ACC = 32u;
    const __m128 vf0 = kVf0();
    const auto set = [&](uint32_t reg, uint32_t dest, __m128 value) TOA_INLINE_LAMBDA
    {
        r[reg] = blendDest(r[reg], value, dest);
        n[reg] = blendDest(n[reg], value, dest);
    };
    const auto load = [&](uint32_t reg, uint32_t dest, int32_t at, int32_t imm) TOA_INLINE_LAMBDA
    {
        const __m128 raw = ldq(mem, qaddr(at, imm));
        r[reg] = blendDest(r[reg], raw, dest);
        n[reg] = blendDest(n[reg], vnorm(raw), dest);
    };
    const auto store = [&](uint32_t reg, int32_t at, int32_t imm) TOA_INLINE_LAMBDA
    { stq(vu, ctx, cyc, qaddr(at, imm), r[reg], 0xFu); };
    const auto add = [&](uint32_t dest, __m128 s, __m128 t) TOA_INLINE_LAMBDA
    {
        __m128 unused;
        return fmacE<FK::Add>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused);
    };
    const auto mul = [&](uint32_t dest, __m128 s, __m128 t) TOA_INLINE_LAMBDA
    {
        __m128 unused;
        return fmacE<FK::Mul>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused);
    };
    const auto madd = [&](uint32_t dest, __m128 s, __m128 t) TOA_INLINE_LAMBDA
    {
        __m128 unused;
        return fmacE<FK::Madd>(vu, ctx, cyc, dest, s, t, n[ACC], unused);
    };
    const auto rotate = [](__m128 value) { return _mm_shuffle_ps(value, value, _MM_SHUFFLE(0, 3, 2, 1)); }; // MR32

    commitFlags(vu, ctx, std::numeric_limits<uint64_t>::max() / 2u);
    if (vu.m_fdiv.valid)
        commitDivResult(vu); // done before the exit (26 or more pairs on); nothing here reads Q or status
    uint32_t status = vu.m_state.status;
    uint32_t mac = vu.m_state.mac;
    // The flag records, as fastBlock<kProjDualKey, 0u>: the two latest go into the flag pipeline at the exit, older
    // ones (a pass or more back, so long committed) are folded here in order. Nothing in the routine reads MAC or status.
    struct FlagRecord
    {
        uint64_t cycle;
        uint32_t mac;
        uint32_t status;
        uint32_t extra;
    } records[2]{};
    uint32_t recordCount = 0u;
    const auto record = [&](uint32_t flagMac, uint32_t flagStatus, uint32_t flagExtra) TOA_INLINE_LAMBDA
    {
        const FlagRecord next{cyc, flagMac, flagStatus, flagExtra};
        if (recordCount < 2u)
        {
            records[recordCount++] = next;
            return;
        }
        mac = records[0].mac; // foldFlag
        const uint32_t current = records[0].status & 0xFu;
        status = (status & 0xFF0u) | current | ((current | records[0].extra) << 6);
        records[0] = records[1];
        records[1] = next;
    };
    const auto maddaY = [&](uint32_t from) TOA_INLINE_LAMBDA // MADDAy.xyw ACC, vf29, vfNN.y: fmacF, recorded
    {
        __m128 unused;
        FmacFlags flags;
        set(ACC, 0xDu, fmacF<FK::Madd>(vu, ctx, cyc, 0xDu, n[29], bcast<1u>(n[from]), n[ACC], unused, flags));
        record(flags.mac, flags.status, flags.status | flags.extra);
    };
    // CLIP shifts into the working flags at once; FCGET reads the visible ones, which follow 4 cycles later.
    uint32_t working = vu.m_workingClip;
    uint32_t visible = vu.m_state.clip;
    struct PendingClip
    {
        uint64_t ready;
        uint32_t value;
    } clips[4];
    uint32_t clipHead = 0u, clipTail = 0u;
    const auto clip = [&](uint32_t reg) TOA_INLINE_LAMBDA // CLIPw.xyz vfNN.xyz, vfNN.w
    {
        working = ((working << 6) | clipBits(r[reg], r[reg])) & 0xFFFFFFu;
        clips[clipTail++ & 3u] = {cyc + VU1Interpreter::kFmacLatency, working};
    };
    const auto fcget = [&]() TOA_INLINE_LAMBDA
    {
        while (clipHead != clipTail && clips[clipHead & 3u].ready <= cyc)
            visible = clips[clipHead++ & 3u].value;
        return static_cast<int32_t>(static_cast<int16_t>(visible & 0x0FFFu));
    };
    const auto leave = [&](uint32_t exitPc, int32_t backupValue, uint32_t backupReg, bool backupValid) TOA_INLINE_LAMBDA
    {
        for (uint32_t i = 1; i < 32u; ++i)
        {
            _mm_storeu_ps(vu.m_state.vf[i], r[i]);
            _mm_store_ps(ctx.norm[i], n[i]);
        }
        _mm_storeu_ps(vu.m_state.acc, r[ACC]);
        _mm_store_ps(ctx.norm[ACC], n[ACC]);
        for (uint32_t i = 1; i < 16u; ++i)
            vu.m_state.vi[i] = vi[i];
        vu.m_state.mac = mac;
        vu.m_state.status = status;
        for (uint32_t i = 0; i < recordCount; ++i)
            pushFmacFlags(vu, ctx, records[i].cycle, records[i].mac, records[i].status, records[i].extra);
        fcget(); // what is due by now
        vu.m_workingClip = working;
        vu.m_state.clip = visible;
        for (; clipHead != clipTail; ++clipHead) // still on its way: the compiled code's clip record
        {
            Vu1FlagRecord &pending = clipPush(vu, ctx, clips[clipHead & 3u].ready - VU1Interpreter::kFmacLatency);
            pending.clip = clips[clipHead & 3u].value;
            pending.writes = Vu1FlagRecord::kClip;
        }
        for (uint32_t reg = 0; reg < 32u; ++reg)
            for (uint32_t lane = 0; lane < 4u; ++lane)
                vu.m_vfReady[reg][lane] = std::min<uint64_t>(vu.m_vfReady[reg][lane], cyc);
        for (uint32_t reg = 0; reg < 16u; ++reg)
            vu.m_viReady[reg] = std::min<uint64_t>(vu.m_viReady[reg], cyc);
        for (uint32_t lane = 0; lane < 4u; ++lane)
            vu.m_accReady[lane] = std::min<uint64_t>(vu.m_accReady[lane], cyc);
        vu.m_viBranchBackupValue = backupValue;
        vu.m_viBranchBackupReg = backupReg;
        vu.m_viBranchBackupValid = backupValid;
        ctx.cycle = cyc;
        vu.m_state.pc = exitPc + shift;
    };

    // 0x1390-0x1408: vf03/vf04 = the first two positions transformed, vf25 = the clip scale (vf26.y, vf27.y, vf27.z,
    // 1), ACC.z = vf26.z (kept for the whole pre-pass), vf15 = the first clip input and its CLIP.
    set(3, 0x2u, add(0x2u, vf0, bcast<2u>(vf0)));
    load(5, 0xEu, vi[1], 0);
    ++cyc;
    set(4, 0x2u, add(0x2u, vf0, bcast<2u>(vf0)));
    load(26, 0xFu, 0, 1021);
    ++cyc;
    set(25, 0x1u, mul(0x1u, vf0, bcast<3u>(vf0))); // 0x13A0
    load(27, 0xFu, 0, 1022);
    ++cyc;
    set(ACC, 0xDu, mul(0xDu, n[31], bcast<3u>(vf0)));
    vi[4] = top; // XTOP
    ++cyc;
    set(ACC, 0xDu, madd(0xDu, n[28], bcast<0u>(n[5]))); // 0x13B0
    load(6, 0xEu, vi[1], 4);
    ++cyc;
    set(ACC, 0xDu, madd(0xDu, n[29], bcast<1u>(n[5]))); // 0x13B8 | MR32.x vf25.x, vf26.x
    r[25] = blendDest(r[25], rotate(r[26]), 0x8u);
    n[25] = blendDest(n[25], rotate(n[26]), 0x8u);
    ++cyc;
    set(3, 0xDu, madd(0xDu, n[30], bcast<2u>(n[5]))); // 0x13C0 | MOVE.yz vf25.yz, vf27.yz
    r[25] = blendDest(r[25], r[27], 0x6u);
    n[25] = blendDest(n[25], n[27], 0x6u);
    ++cyc;
    set(ACC, 0xDu, mul(0xDu, n[31], bcast<3u>(vf0))); // 0x13C8
    vi[3] = 0;
    ++cyc;
    set(ACC, 0x2u, add(0x2u, vf0, n[26])); // 0x13D0
    vi[2] = 0x3F;
    ++cyc;
    set(ACC, 0xDu, madd(0xDu, n[28], bcast<0u>(n[6]))); // 0x13D8
    vi[6] = 0x3F;
    ++cyc;
    set(15, 0x2u, madd(0x2u, n[25], bcast<3u>(n[3]))); // 0x13E0: clip z = vf26.z + vf25.z * w
    vi[7] = i16(vi[4] + 0x70);
    ++cyc;
    set(15, 0xDu, mul(0xDu, n[3], n[25])); // 0x13E8
    load(5, 0xEu, vi[1], 8);
    ++cyc;
    set(ACC, 0xDu, madd(0xDu, n[29], bcast<1u>(n[6]))); // 0x13F0
    vi[5] = i16(vi[10] - vi[7]);
    ++cyc;
    set(4, 0xDu, madd(0xDu, n[30], bcast<2u>(n[6]))); // 0x13F8
    vi[9] = i16(static_cast<int32_t>(vu.m_state.itop & 0x3FFu)); // XITOP
    ++cyc;
    set(ACC, 0xDu, mul(0xDu, n[31], bcast<3u>(vf0))); // 0x1400, and LOI 255
    vu.m_state.i = std::bit_cast<float>(0x437F0000u);
    ++cyc;
    clip(15); // 0x1408
    ++cyc;

    // The loop's MULAw: vf31 * vf00.w each pass (vf31 is not written here), so one value and one flag record.
    FmacFlags mulaFlags;
    __m128 mulaUnused;
    const __m128 mula = fmacF<FK::Mul>(vu, ctx, cyc, 0xDu, n[31], bcast<3u>(vf0), _mm_setzero_ps(), mulaUnused, mulaFlags);

    // 0x1410-0x1478: two vertices a loop. vf05/vf03/vf16 and vf06/vf04/vf15 alternate; each position is stored where
    // it was read once it is transformed, and judged by the CLIP after it.
    for (;;)
    {
        set(ACC, 0xDu, madd(0xDu, n[28], bcast<0u>(n[5]))); // 0x1410
        vi[4] = i16(vi[4] + 4);
        ++cyc;
        set(16, 0x2u, madd(0x2u, n[25], bcast<3u>(n[4]))); // 0x1418
        store(3, vi[4], -4);
        ++cyc;
        set(16, 0xDu, mul(0xDu, n[4], n[25])); // 0x1420
        load(6, 0xEu, vi[4], 8);
        ++cyc;
        maddaY(5); // 0x1428
        vi[1] = fcget();
        ++cyc;
        set(3, 0xDu, madd(0xDu, n[30], bcast<2u>(n[5]))); // 0x1430
        vi[2] = i16(vi[2] & vi[1]);
        ++cyc;
        set(ACC, 0xDu, mula); // 0x1438 | IBEQ vi04, vi10, 0x1480
        record(mulaFlags.mac, mulaFlags.status, mulaFlags.extra);
        const bool done = i16(vi[4]) == i16(vi[10]);
        ++cyc;
        clip(16); // 0x1440, the delay slot
        vi[3] = i16(vi[3] | vi[1]);
        ++cyc;
        if (done)
            break;

        set(ACC, 0xDu, madd(0xDu, n[28], bcast<0u>(n[6]))); // 0x1448
        vi[4] = i16(vi[4] + 4);
        ++cyc;
        set(15, 0x2u, madd(0x2u, n[25], bcast<3u>(n[3]))); // 0x1450
        store(4, vi[4], -4);
        ++cyc;
        set(15, 0xDu, mul(0xDu, n[3], n[25])); // 0x1458
        load(5, 0xEu, vi[4], 8);
        ++cyc;
        maddaY(6); // 0x1460
        vi[1] = fcget();
        ++cyc;
        set(4, 0xDu, madd(0xDu, n[30], bcast<2u>(n[6]))); // 0x1468
        vi[2] = i16(vi[2] & vi[1]);
        ++cyc;
        set(ACC, 0xDu, mula); // 0x1470 | IBNE vi04, vi10, 0x1410
        record(mulaFlags.mac, mulaFlags.status, mulaFlags.extra);
        const bool more = i16(vi[4]) != i16(vi[10]);
        ++cyc;
        clip(15); // 0x1478, the delay slot
        vi[3] = i16(vi[3] | vi[1]);
        ++cyc;
        if (!more)
            break;
    }

    // 0x1480-0x1508: culled, clipped, or the projected strip by BAL.
    vi[3] = i16(vi[3] & vi[6]); // 0x1480
    ++cyc;
    const bool culled = vi[2] != 0; // 0x1488 IBNE vi02, vi00, 0x2758
    ++cyc;
    vi[11] = top; // 0x1490 XTOP, the delay slot
    ++cyc;
    if (culled)
    {
        leave(0x2758u, 0, 0u, false);
        return StepResult::Continue;
    }
    const bool clipped = vi[3] != 0; // 0x1498 IBNE vi03, vi00, 0x1510
    ++cyc;
    vi[1] = top; // 0x14A0 XTOP, the delay slot
    ++cyc;
    if (clipped)
    {
        leave(0x1510u, 0, 0u, false);
        return StepResult::Continue;
    }
    const bool le = i16(vi[5]) <= 0; // 0x14A8 IBLEZ vi05, 0x14F0
    ++cyc;
    vi[6] = vi[1]; // 0x14B0, the delay slot
    ++cyc;
    int32_t backupValue;
    uint32_t backupReg;
    if (!le)
    {
        vi[8] = static_cast<int32_t>((0x14C8u + shift) / 8u); // 0x14B8 BAL vi08, 0x2778
        ++cyc;
        backupValue = vi[9], backupReg = 9u;
        vi[9] = 28; // 0x14C0, the delay slot
        ++cyc;
    }
    else
    {
        vi[8] = static_cast<int32_t>((0x1500u + shift) / 8u); // 0x14F0 BAL vi08, 0x2778
        ++cyc;
        backupValue = vi[7], backupReg = 7u;
        vi[7] = vi[10]; // 0x14F8, the delay slot
        ++cyc;
    }
    leave(0x2778u, backupValue, backupReg, true);
    return StepResult::Continue;
}

// The field renderer's strip output with a transform and no clipping, 0x0D30-0x0E48, the program's first stage mode
// (JR vi12 at 0x0D20; XTOP vi01 in its delay slot); other renderers hold the same code at 0x0DD8, 0x1000 (the skinned
// ones) and 0x10A8, and the addresses below are those of the 0x0D30 copy. Each vertex is transformed by vf28-vf31
// (w included), q = 1/w (a DIV issued 7 pairs before the MADDq that reads it), XYZ2 = FTOI4(pos*q + vf02) with w 0, ST*q
// (z 1) and the colour (FTOI0); two vertices a loop, then XGKICK and the program's end. The WAITQ before the loop waits
// two cycles for the first q; the loop has no stalls. Like the strip output with the ADC bit, it keeps the FMAC flags.
template <>
VU1InterpreterAccess::StepResult VU1InterpreterAccess::fastBlock<kStripOutKey, 0u>(VU1Interpreter &vu, Vu1FastCtx &ctx)
{
    static RoutineCounters counters{"strip output"};
    const uint32_t base = vu.m_state.pc;
    if ((base != 0x0D30u && base != 0x0DD8u && base != 0x1000u && base != 0x10A8u) || (enabledEntries() & 1024u) == 0u)
        return StepResult::Fallback;
    uint8_t *const mem = ctx.mem;
    int32_t vi[16];
    for (uint32_t i = 0; i < 16u; ++i)
        vi[i] = vu.m_state.vi[i];
    const int32_t top = static_cast<int16_t>(vu.m_state.top & 0x3FFu);
    uint64_t cyc = ctx.cycle;
    // The vertices from XTOP to vi10, four qwords each, within the cycle budget, and the registers the routine reads
    // before it writes them ready (vf19.w and vf20.w are stored as they are); a DIV in flight done by the routine's own
    // (10 pairs in). Anything else is left to the compiled code.
    const int32_t vertices = (vi[10] - top) / 4;
    bool ready = vi[10] > top && vi[10] <= 0x400 && ((vi[10] - top) & 3) == 0 &&
                 cyc + 32u + 9u * static_cast<uint64_t>(vertices) <= ctx.budget &&
                 !(vu.m_fdiv.valid && vu.m_fdiv.readyCycle > cyc + 10u);
    for (const uint32_t reg : {2u, 19u, 20u, 28u, 29u, 30u, 31u})
        for (uint32_t lane = 0; lane < 4u; ++lane)
            ready = ready && vu.m_vfReady[reg][lane] <= cyc;
    for (const uint32_t reg : {1u, 9u, 10u, 14u})
        ready = ready && vu.m_viReady[reg] <= cyc;
    if (!ready)
    {
        countRoutine(counters, false);
        return StepResult::Fallback;
    }
    countRoutine(counters, true);

    __m128 r[33], n[33];
    for (uint32_t i = 0; i < 32u; ++i)
    {
        r[i] = _mm_loadu_ps(vu.m_state.vf[i]);
        n[i] = _mm_load_ps(ctx.norm[i]);
    }
    r[32] = _mm_loadu_ps(vu.m_state.acc);
    n[32] = _mm_load_ps(ctx.norm[32]);
    constexpr uint32_t ACC = 32u;
    const __m128 vf0 = kVf0();
    const auto set = [&](uint32_t reg, uint32_t dest, __m128 value) TOA_INLINE_LAMBDA
    {
        r[reg] = blendDest(r[reg], value, dest);
        n[reg] = blendDest(n[reg], value, dest);
    };
    const auto setRaw = [&](uint32_t reg, uint32_t dest, __m128 value) TOA_INLINE_LAMBDA // a value that may not be normalized
    {
        r[reg] = blendDest(r[reg], value, dest);
        n[reg] = blendDest(n[reg], vnorm(value), dest);
    };
    const auto load = [&](uint32_t reg, uint32_t dest, int32_t at, int32_t imm) TOA_INLINE_LAMBDA
    { setRaw(reg, dest, ldq(mem, qaddr(at, imm))); };
    const auto sqi = [&](uint32_t reg, int32_t &at) TOA_INLINE_LAMBDA
    {
        stq(vu, ctx, cyc, qaddr(at, 0), r[reg], 0xFu);
        at = static_cast<int16_t>(at + 1);
    };

    commitFlags(vu, ctx, std::numeric_limits<uint64_t>::max() / 2u);
    if (vu.m_fdiv.valid)
        commitDivResult(vu);
    uint32_t status = vu.m_state.status;
    // The FMAC flags as vu1_recomp's fast segments keep them (fmacV): the sticky zero/sign bits of every FMAC in two
    // vectors, the exact path's flags in a scalar; the full MAC/status only of the final FMACs, the last one the flag
    // pipeline has passed at the end and the one still in it (the loop's last pass takes the exact versions there).
    struct FlagRecord
    {
        uint64_t cycle;
        uint32_t mac;
        uint32_t status;
        uint32_t extra;
    } lastFolded{}, inFlight{};
    __m128 accZero = _mm_setzero_ps(), accSign = _mm_setzero_ps();
    uint32_t accScalar = 0u;
    const auto keep = [&](FlagRecord &record, const FmacFlags &flags) TOA_INLINE_LAMBDA
    {
        record = {cyc, flags.mac, flags.status, flags.extra};
        accScalar |= flags.status | flags.extra;
    };
    const auto add = [&](uint32_t dest, __m128 s, __m128 t, FlagRecord *record = nullptr) TOA_INLINE_LAMBDA
    {
        __m128 unused;
        if (record)
        {
            FmacFlags flags;
            const __m128 value = fmacF<FK::Add>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused, flags);
            keep(*record, flags);
            return value;
        }
        return fmacV<FK::Add>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused, accZero, accSign, accScalar);
    };
    const auto mul = [&](uint32_t dest, __m128 s, __m128 t, FlagRecord *record = nullptr) TOA_INLINE_LAMBDA
    {
        __m128 unused;
        if (record)
        {
            FmacFlags flags;
            const __m128 value = fmacF<FK::Mul>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused, flags);
            keep(*record, flags);
            return value;
        }
        return fmacV<FK::Mul>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused, accZero, accSign, accScalar);
    };
    const auto madd = [&](uint32_t dest, __m128 s, __m128 t, FlagRecord *record = nullptr) TOA_INLINE_LAMBDA
    {
        __m128 unused;
        if (record)
        {
            FmacFlags flags;
            const __m128 value = fmacF<FK::Madd>(vu, ctx, cyc, dest, s, t, n[ACC], unused, flags);
            keep(*record, flags);
            return value;
        }
        return fmacV<FK::Madd>(vu, ctx, cyc, dest, s, t, n[ACC], unused, accZero, accSign, accScalar);
    };
    // Q: the committed value, and the DIV in flight.
    float q = vu.m_state.q;
    bool pending = false;
    float pendingValue = 0.0f;
    uint64_t pendingReady = 0u;
    uint32_t pendingDi = 0u;
    const auto syncQ = [&]() TOA_INLINE_LAMBDA
    {
        if (pending && pendingReady <= cyc)
        {
            q = pendingValue;
            status = (status & 0xFCFu) | pendingDi | (pendingDi << 6);
            pending = false;
        }
    };
    const auto qv = [&]() TOA_INLINE_LAMBDA
    {
        syncQ();
        return vnorm(_mm_set1_ps(q));
    };
    const auto divide = [&](float numRaw, float denRaw) TOA_INLINE_LAMBDA // divOp; the one before is done by then
    {
        syncQ();
        const float num = vu.normalizeOperand(numRaw);
        const float den = vu.normalizeOperand(denRaw);
        uint32_t di = 0u;
        float result;
        if (den == 0.0f)
        {
            di = num == 0.0f ? 0x10u : 0x20u;
            result = std::signbit(num) != std::signbit(den) ? -std::numeric_limits<float>::max() : std::numeric_limits<float>::max();
        }
        else
            result = num / den;
        uint32_t ignored = 0u;
        pendingValue = vu.normalizeResult(result, ignored);
        pendingReady = cyc + 7u;
        pendingDi = di;
        pending = true;
    };

    // 0x0D30-0x0DA8: the first two vertices transformed, the GIF tag, the first q.
    load(3, 0xEu, vi[1], 0);
    ++cyc;
    load(7, 0xCu, vi[1], 1);
    ++cyc;
    load(13, 0xFu, vi[1], 2); // 0x0D40
    ++cyc;
    set(ACC, 0xFu, mul(0xFu, n[31], bcast<3u>(vf0)));
    load(1, 0x7u, 0, 1018);
    ++cyc;
    set(ACC, 0xDu, madd(0xDu, n[28], bcast<0u>(n[3]))); // 0x0D50
    load(4, 0xEu, vi[1], 4);
    ++cyc;
    set(ACC, 0xDu, madd(0xDu, n[29], bcast<1u>(n[3])));
    load(8, 0xCu, vi[1], 5);
    ++cyc;
    set(3, 0xFu, madd(0xFu, n[30], bcast<2u>(n[3]))); // 0x0D60
    load(14, 0xFu, vi[1], 6);
    ++cyc;
    set(ACC, 0xFu, mul(0xFu, n[31], bcast<3u>(vf0)));
    stq(vu, ctx, cyc, qaddr(vi[14], 0), r[1], 0x7u);
    ++cyc;
    set(ACC, 0xDu, madd(0xDu, n[28], bcast<0u>(n[4]))); // 0x0D70
    vi[8] = 0x4000;
    ++cyc;
    set(ACC, 0xDu, madd(0xDu, n[29], bcast<1u>(n[4])));
    vi[8] = static_cast<int16_t>(vi[8] + vi[8]);
    ++cyc;
    set(4, 0xFu, madd(0xFu, n[30], bcast<2u>(n[4]))); // 0x0D80, and DIV Q, vf00.w, vf03.w
    divide(1.0f, laneF<3u>(r[3]));
    ++cyc;
    set(15, 0x1u, mul(0x1u, vf0, bcast<0u>(vf0)));
    vi[15] = static_cast<int16_t>(vi[8] | vi[9]);
    ++cyc;
    set(7, 0x2u, add(0x2u, vf0, bcast<3u>(vf0))); // 0x0D90, and ISW.x vi15
    stw(vu, ctx, cyc, qaddr(vi[14], 0), vi[15], 0x8u);
    ++cyc;
    set(16, 0x1u, mul(0x1u, vf0, bcast<0u>(vf0)));
    vi[6] = top;
    ++cyc;
    set(8, 0x2u, add(0x2u, vf0, bcast<3u>(vf0))); // 0x0DA0
    vi[5] = static_cast<int16_t>(vi[14] + 1);
    ++cyc;
    cyc = std::max(cyc, pendingReady); // 0x0DA8: WAITQ, with the upper MULAw
    set(ACC, 0xEu, mul(0xEu, n[2], bcast<3u>(vf0)));
    ++cyc;

    for (;;)
    {
        // 0x0DB0: the vertex in vf03/vf07/vf13, the one after next loaded into them.
        set(15, 0xEu, madd(0xEu, n[3], qv()));
        load(3, 0xEu, vi[6], 8);
        ++cyc;
        set(19, 0xEu, mul(0xEu, n[7], qv()));
        load(7, 0xCu, vi[6], 9);
        ++cyc;
        setRaw(11, 0xFu, ftoi<0u>(n[13])); // 0x0DC0, and DIV Q, vf00.w, vf04.w
        divide(1.0f, laneF<3u>(r[4]));
        ++cyc;
        set(ACC, 0xFu, mul(0xFu, n[31], bcast<3u>(vf0)));
        load(13, 0xFu, vi[6], 10);
        ++cyc;
        setRaw(15, 0xFu, ftoi<4u>(n[15])); // 0x0DD0
        vi[6] = static_cast<int16_t>(vi[6] + 4);
        bool more = vi[6] != vi[10]; // IBEQ at 0x0DE8
        ++cyc;
        set(ACC, 0xDu, madd(0xDu, n[28], bcast<0u>(n[3])));
        sqi(19, vi[5]);
        ++cyc;
        set(ACC, 0xDu, madd(0xDu, n[29], bcast<1u>(n[3]))); // 0x0DE0
        sqi(11, vi[5]);
        ++cyc;
        set(3, 0xFu, madd(0xFu, n[30], bcast<2u>(n[3]), more ? nullptr : &lastFolded)); // IBEQ vi06, vi10, 0x0E40
        ++cyc;
        set(ACC, 0xEu, mul(0xEu, n[2], bcast<3u>(vf0), more ? nullptr : &inFlight)); // 0x0DF0, the delay slot
        sqi(15, vi[5]);
        ++cyc;
        if (!more)
            break;

        // 0x0DF8: the vertex in vf04/vf08/vf14, the one after next loaded into them.
        set(16, 0xEu, madd(0xEu, n[4], qv()));
        load(4, 0xEu, vi[6], 8);
        ++cyc;
        set(20, 0xEu, mul(0xEu, n[8], qv())); // 0x0E00
        load(8, 0xCu, vi[6], 9);
        ++cyc;
        setRaw(12, 0xFu, ftoi<0u>(n[14])); // DIV Q, vf00.w, vf03.w
        divide(1.0f, laneF<3u>(r[3]));
        ++cyc;
        set(ACC, 0xFu, mul(0xFu, n[31], bcast<3u>(vf0))); // 0x0E10
        load(14, 0xFu, vi[6], 10);
        ++cyc;
        setRaw(16, 0xFu, ftoi<4u>(n[16]));
        vi[6] = static_cast<int16_t>(vi[6] + 4);
        more = vi[6] != vi[10]; // IBNE at 0x0E30
        ++cyc;
        set(ACC, 0xDu, madd(0xDu, n[28], bcast<0u>(n[4]))); // 0x0E20
        sqi(20, vi[5]);
        ++cyc;
        set(ACC, 0xDu, madd(0xDu, n[29], bcast<1u>(n[4])));
        sqi(12, vi[5]);
        ++cyc;
        set(4, 0xFu, madd(0xFu, n[30], bcast<2u>(n[4]), more ? nullptr : &lastFolded)); // 0x0E30, IBNE vi06, vi10, 0x0DB0
        ++cyc;
        set(ACC, 0xEu, mul(0xEu, n[2], bcast<3u>(vf0), more ? nullptr : &inFlight)); // the delay slot
        sqi(16, vi[5]);
        ++cyc;
        if (!more)
            break;
    }
    // 0x0E40: B 0x2A80, XGKICK vi14 in its delay slot.
    ++cyc;
    {
        const uint64_t at = cyc;
        xgkickStall(vu, ctx, cyc, at, std::numeric_limits<uint64_t>::max() / 4u);
        xgkickStart(vu, ctx, cyc, vi[14]);
    }
    ++cyc;

    for (uint32_t i = 1; i < 32u; ++i)
    {
        _mm_storeu_ps(vu.m_state.vf[i], r[i]);
        _mm_store_ps(ctx.norm[i], n[i]);
    }
    _mm_storeu_ps(vu.m_state.acc, r[ACC]);
    _mm_store_ps(ctx.norm[ACC], n[ACC]);
    for (uint32_t i = 1; i < 16u; ++i)
        vu.m_state.vi[i] = vi[i];
    syncQ();
    vu.m_state.q = q;
    // MAC and status as the last FMAC the pipeline has passed leaves them (the sticky bits of the one still in it are
    // in already; its fold adds nothing); that one goes to the compiled code's FIFO.
    {
        const auto nibbles = [](uint32_t mac)
        {
            return ((mac & 0x000Fu) != 0u ? 1u : 0u) | ((mac & 0x00F0u) != 0u ? 2u : 0u) | ((mac & 0x0F00u) != 0u ? 4u : 0u) |
                   ((mac & 0xF000u) != 0u ? 8u : 0u);
        };
        vu.m_state.mac = lastFolded.mac;
        status = (status & 0xFF0u) | nibbles(lastFolded.mac) | ((stickyOf(accZero, accSign) | accScalar) << 6);
        pushFmacFlags(vu, ctx, inFlight.cycle, inFlight.mac, inFlight.status, inFlight.extra);
    }
    vu.m_state.status = status;
    vu.m_fdiv = {};
    if (pending)
        queueQAt(vu, pendingReady - 7u, pendingValue, 7u, pendingDi); // still in flight
    for (uint32_t reg = 0; reg < 32u; ++reg)
        for (uint32_t lane = 0; lane < 4u; ++lane)
            vu.m_vfReady[reg][lane] = std::min<uint64_t>(vu.m_vfReady[reg][lane], cyc);
    for (uint32_t reg = 0; reg < 16u; ++reg)
        vu.m_viReady[reg] = std::min<uint64_t>(vu.m_viReady[reg], cyc);
    vu.m_viBranchBackupValid = false;
    ctx.cycle = cyc;
    vu.m_state.pc = base + (0x2A80u - 0x0D30u);
    return StepResult::Continue;
}

// The field renderer's lighting, 0x03B0-0x07C8 (finding 006; six other images hold the same code at 0x03B8 or 0x0410,
// and the addresses below are those of the 0x03B0 copy): a list of commands from vi02 (0x3D4 on) applied to the
// batch's colours (qword 2 of each vertex; position in qword 0, normal in qword 3). The dispatch at 0x03B0 loads a
// command (type in its first qword's w) and transforms its vector by vf08-vf11 on the way. Type 2 (vi05) adds an
// ambient colour, four vertices a loop; type 1 (vi04) a directional light, colour * max(N.L, 0), four vertices a
// loop; 0x80 a point light, colour * max(N.D, 0) * (1/|D| - 1/range) kept at least the old colour, two vertices a
// loop with each RSQRT issued 13 pairs before the MADDq that reads it. Types 0x81 and 0x82 are left to the compiled
// code (0x07D0, 0x09B8), which comes back through 0x03B0; any other value ends the list: the colours are clamped to
// 255, scaled by M[1019], and the program goes on at 0x0D20. The cycle count is the compiled code's: the stalls where
// a handler reads what the dispatch or its own set-up just wrote are taken; the loops have none. The skinned renderers
// (7c83..., 28 images) hold the same code at 0x04E8, 0x0500, 0x0510, 0x0518, 0x0570 or 0x0588, but their end is
// 0x0AD8 after the start (0x0FE8 for the copy at 0x0510) instead of 0x0970.
template <>
VU1InterpreterAccess::StepResult VU1InterpreterAccess::fastBlock<kLightingKey, 0u>(VU1Interpreter &vu, Vu1FastCtx &ctx)
{
    // The same code sits at 0x03B0, 0x03B8 or 0x0410 (vu1_recomp enters it where it found it); its branches are relative.
    const uint32_t base = vu.m_state.pc;
    const bool skinned = base == 0x04E8u || base == 0x0500u || base == 0x0510u || base == 0x0518u || base == 0x0570u ||
                         base == 0x0588u;
    if ((base != 0x03B0u && base != 0x03B8u && base != 0x0410u && !skinned) || (enabledEntries() & 16u) == 0u ||
        (skinned && (enabledEntries() & 16384u) == 0u))
        return StepResult::Fallback;
    const auto at03B0 = [base](uint32_t pc) { return base + (pc - 0x03B0u); }; // an address of the 0x03B0 copy here
    uint8_t *const mem = ctx.mem;
    int32_t vi[16];
    for (uint32_t i = 0; i < 16u; ++i)
        vi[i] = vu.m_state.vi[i];
    const int32_t top = static_cast<int16_t>(vu.m_state.top & 0x3FFu);
    // The batch from vi01 to vi10, four qwords a vertex; vi11 is vi10 rounded up to four vertices. Anything else, and
    // set-up values still in the pipeline, are left to the compiled code.
    if (vi[10] - vi[1] < 4 || ((vi[10] - vi[1]) & 3) != 0 || vi[11] - vi[1] < 16 || ((vi[11] - vi[1]) & 15) != 0 ||
        vi[11] - vi[1] > 0x400 || vi[10] > vi[11])
        return StepResult::Fallback;
    uint64_t cyc = ctx.cycle;
    static constexpr struct
    {
        uint8_t reg;
        uint8_t dest;
    } kInputs[] = {{3u, 0xAu}, {8u, 0xFu}, {9u, 0xEu}, {10u, 0xEu}, {11u, 0xFu}, {25u, 0x8u}};
    for (const auto &input : kInputs)
        for (uint32_t lane = 0; lane < 4u; ++lane)
            if ((input.dest & (8u >> lane)) != 0u && vu.m_vfReady[input.reg][lane] > cyc)
                return StepResult::Fallback;

    // ADD, SUB, MUL and the safe MADD/MSUBs as plain SSE operations where PS2X_VU1_NATIVE_LEAN allows it
    // (src/vu1_lean_fmac.h, as fastBlock<kStripClipKey, 0u>): the routine drops their flags, and its operands are
    // normalized (n[], qv(), iN). The body keeps its indentation.
    const auto body = [&](auto leanTag) -> StepResult
    {
    constexpr bool kLean = decltype(leanTag)::value;

    __m128 r[33], n[33];
    for (uint32_t i = 0; i < 32u; ++i)
    {
        r[i] = _mm_loadu_ps(vu.m_state.vf[i]);
        n[i] = _mm_load_ps(ctx.norm[i]);
    }
    r[32] = _mm_loadu_ps(vu.m_state.acc);
    n[32] = _mm_load_ps(ctx.norm[32]);
    constexpr uint32_t ACC = 32u;
    const __m128 vf0 = kVf0();
    const auto set = [&](uint32_t reg, uint32_t dest, __m128 value) TOA_INLINE_LAMBDA
    {
        r[reg] = blendDest(r[reg], value, dest);
        n[reg] = blendDest(n[reg], value, dest);
    };
    const auto load = [&](uint32_t reg, uint32_t dest, int32_t base, int32_t imm) TOA_INLINE_LAMBDA { { const __m128 raw = ldq(mem, qaddr(base, imm)); r[reg] = blendDest(r[reg], raw, dest); n[reg] = blendDest(n[reg], vnorm(raw), dest); } };
    const auto store = [&](uint32_t reg, uint32_t dest, int32_t base, int32_t imm) TOA_INLINE_LAMBDA
    { stq(vu, ctx, cyc, qaddr(base, imm), r[reg], dest); };
    const auto add = [&](uint32_t dest, __m128 s, __m128 t) TOA_INLINE_LAMBDA
    {
        if constexpr (kLean)
            return vu1_lean::add(s, t);
        else
        {
            __m128 unused;
            FmacFlags flags;
            return fmacF<FK::Add>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused, flags);
        }
    };
    const auto sub = [&](uint32_t dest, __m128 s, __m128 t) TOA_INLINE_LAMBDA
    {
        if constexpr (kLean)
            return vu1_lean::sub(s, t);
        else
        {
            __m128 unused;
            FmacFlags flags;
            return fmacF<FK::Sub>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused, flags);
        }
    };
    const auto mul = [&](uint32_t dest, __m128 s, __m128 t) TOA_INLINE_LAMBDA
    {
        if constexpr (kLean)
            return vu1_lean::mul(s, t);
        else
        {
            __m128 unused;
            FmacFlags flags;
            return fmacF<FK::Mul>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused, flags);
        }
    };
    const auto madd = [&](uint32_t dest, __m128 s, __m128 t) TOA_INLINE_LAMBDA
    {
        if constexpr (kLean)
        {
            __m128 value;
            if (vu1_lean::productSum<false>(s, t, n[ACC], kRev4[dest], value))
                return value;
        }
        __m128 unused;
        FmacFlags flags;
        return fmacF<FK::Madd>(vu, ctx, cyc, dest, s, t, n[ACC], unused, flags);
    };
    const auto msub = [&](uint32_t dest, __m128 s, __m128 t) TOA_INLINE_LAMBDA
    {
        if constexpr (kLean)
        {
            __m128 value;
            if (vu1_lean::productSum<true>(s, t, n[ACC], kRev4[dest], value))
                return value;
        }
        __m128 unused;
        FmacFlags flags;
        return fmacF<FK::Msub>(vu, ctx, cyc, dest, s, t, n[ACC], unused, flags);
    };
    const auto mr32 = [&](uint32_t to, uint32_t from) TOA_INLINE_LAMBDA // MR32.xyzw: x <- y, y <- z, z <- w, w <- x
    {
        const __m128 raw = r[from];
        const __m128 norm = n[from];
        r[to] = _mm_shuffle_ps(raw, raw, _MM_SHUFFLE(0, 3, 2, 1));
        n[to] = _mm_shuffle_ps(norm, norm, _MM_SHUFFLE(0, 3, 2, 1));
    };
    const auto at = [&](uint64_t ready) TOA_INLINE_LAMBDA { cyc = std::max(cyc, ready); }; // a stall until an operand is ready

    // At most this many cycles from a dispatch to the next one (or through the list's end): the point light's set-up
    // (about 25 pairs and 18 stalls, each at most an RSQRT's 13) and a pair of vertices from TOP to vi10 in 30 pairs and
    // two RSQRT waits, or another handler's set-up and 26 pairs or fewer for four vertices from vi01 to vi11. A command
    // that might not end within the budget is left to the compiled code, which stops where the budget ends (before the
    // first command nothing has changed yet).
    const uint32_t pointPairs = vi[10] - top >= 4 && vi[10] - top <= 0x400 ? static_cast<uint32_t>(vi[10] - top) / 8u + 1u : 0u;
    const uint64_t commandBound = std::max<uint64_t>(512u + 64u * (pointPairs + 1u), 128u + 32u * (static_cast<uint32_t>(vi[11] - vi[1]) / 16u + 1u));
    if (cyc + commandBound > ctx.budget)
        return StepResult::Fallback; // the first command might not end within the budget: nothing has changed yet
    // The flags still in the pipeline commit now (the routine keeps its own). A DIV or RSQRT not ready yet stays in
    // flight: its Q and D/I bits come at its cycle (syncQ below), as in the compiled code. Before, it was committed
    // here, so Q changed early and the routine's first DIV did not wait for it.
    {
        const auto fdiv = vu.m_fdiv;
        const bool inFlight = fdiv.valid && fdiv.readyCycle > cyc;
        if (inFlight)
            vu.m_fdiv.valid = false;
        commitFlags(vu, ctx, std::numeric_limits<uint64_t>::max() / 2u);
        if (inFlight)
            vu.m_fdiv = fdiv;
    }
    uint32_t status = vu.m_state.status;
    // Q: the committed value, and the DIV or RSQRT in flight (as m_fdiv: a new one waits for it, a read of Q does not).
    float q = vu.m_state.q;
    bool pending = vu.m_fdiv.valid;
    float pendingValue = vu.m_fdiv.value;
    uint64_t pendingReady = vu.m_fdiv.readyCycle;
    uint32_t pendingDi = vu.m_fdiv.statusDi & 0x30u;
    const auto syncQ = [&]() TOA_INLINE_LAMBDA
    {
        if (pending && pendingReady <= cyc)
        {
            q = pendingValue;
            status = (status & 0xFCFu) | pendingDi | (pendingDi << 6);
            pending = false;
        }
    };
    const auto qv = [&]() TOA_INLINE_LAMBDA
    {
        syncQ();
        return vnorm(_mm_set1_ps(q));
    };
    const auto waitFdiv = [&]() TOA_INLINE_LAMBDA
    {
        if (pending)
            at(pendingReady);
    };
    const auto queueQ = [&](float result, uint32_t latency, uint32_t di) TOA_INLINE_LAMBDA
    {
        uint32_t ignored = 0u;
        pendingValue = vu.normalizeResult(result, ignored);
        pendingReady = cyc + latency;
        pendingDi = di;
        pending = true;
    };
    const auto divide = [&](float numRaw, float denRaw) TOA_INLINE_LAMBDA // divOp, after waitFdiv
    {
        syncQ();
        const float num = vu.normalizeOperand(numRaw);
        const float den = vu.normalizeOperand(denRaw);
        if (den == 0.0f)
            queueQ(std::signbit(num) != std::signbit(den) ? -std::numeric_limits<float>::max() : std::numeric_limits<float>::max(), 7u,
                   num == 0.0f ? 0x10u : 0x20u);
        else
            queueQ(num / den, 7u, 0u);
    };
    const auto rsqrt = [&](float numRaw, float radicandRaw) TOA_INLINE_LAMBDA // rsqrtOp, after waitFdiv
    {
        syncQ();
        const float num = vu.normalizeOperand(numRaw);
        const float radicand = vu.normalizeOperand(radicandRaw);
        const float den = std::sqrt(std::fabs(radicand));
        if (den != 0.0f)
            queueQ(num / den, 13u, radicand < 0.0f ? 0x10u : 0u);
        else
            queueQ(std::signbit(num) ? -std::numeric_limits<float>::max() : std::numeric_limits<float>::max(), 13u,
                   num == 0.0f ? 0x10u : 0x20u);
    };

    // Registers and pipeline state for the code that runs next; hold() then marks a value still in flight there.
    const auto leave = [&](uint32_t exitPc) TOA_INLINE_LAMBDA
    {
        for (uint32_t i = 1; i < 32u; ++i)
        {
            _mm_storeu_ps(vu.m_state.vf[i], r[i]);
            _mm_store_ps(ctx.norm[i], n[i]);
        }
        _mm_storeu_ps(vu.m_state.acc, r[ACC]);
        _mm_store_ps(ctx.norm[ACC], n[ACC]);
        for (uint32_t i = 1; i < 16u; ++i)
            vu.m_state.vi[i] = vi[i];
        vu.m_state.q = q;
        vu.m_state.status = status;
        vu.m_fdiv = {};
        if (pending)
            queueQAt(vu, pendingReady - 1u, pendingValue, 1u, pendingDi); // ready at pendingReady
        for (uint32_t reg = 0; reg < 32u; ++reg)
            for (uint32_t lane = 0; lane < 4u; ++lane)
                vu.m_vfReady[reg][lane] = std::min<uint64_t>(vu.m_vfReady[reg][lane], cyc);
        for (uint32_t reg = 0; reg < 16u; ++reg)
            vu.m_viReady[reg] = std::min<uint64_t>(vu.m_viReady[reg], cyc);
        for (uint32_t lane = 0; lane < 4u; ++lane)
            vu.m_accReady[lane] = std::min<uint64_t>(vu.m_accReady[lane], cyc);
        vu.m_viBranchBackupValid = false;
        ctx.cycle = cyc;
        vu.m_state.pc = exitPc;
    };
    const auto hold = [&](uint32_t reg, uint32_t dest, uint64_t ready) TOA_INLINE_LAMBDA
    {
        for (uint32_t lane = 0; lane < 4u; ++lane)
            if ((dest & (8u >> lane)) != 0u)
                vu.m_vfReady[reg][lane] = std::max<uint64_t>(vu.m_vfReady[reg][lane], ready);
    };
    // When the dispatch's loads and products are ready.
    uint64_t ready4 = 0u, ready5w = 0u, ready5xyz = 0u, ready7 = 0u, ready10w = 0u;
    const auto holdDispatch = [&]() TOA_INLINE_LAMBDA
    {
        hold(4, 0xFu, ready4);
        hold(5, 0x1u, ready5w);
        hold(5, 0xEu, ready5xyz);
        hold(7, 0xEu, ready7);
        hold(10, 0x1u, ready10w);
    };
    uint32_t ambients = 0u, directionals = 0u, points = 0u, pointVertices = 0u, commands = 0u;
    const bool blockPaths = kLean && nativeAvx2() == Avx2Mode::On; // lightColours
    uint32_t ambientAvx2 = 0u, endAvx2 = 0u;
    const auto report = [&](uint32_t handedOver) TOA_INLINE_LAMBDA { reportLightCounters(ambients, directionals, points, pointVertices, handedOver); };
    for (;;)
    {
        if (cyc + commandBound > ctx.budget)
        {
            if (commands == 0u)
                return StepResult::Fallback;
            leave(base);
            report(1u);
            return StepResult::Fallback;
        }
        if (++commands > 64u) // not a light list: the compiled code goes on from here
        {
            leave(base);
            report(1u);
            return StepResult::Fallback;
        }
        // 0x03B0-0x03D8: the command, its vectors in vf05, vf06 and vf04 (colour), vf10.w = -vf11.w.
        vi[3] = static_cast<int16_t>(ldw(mem, qaddr(vi[2], 0) + 12u) & 0xFFFFu); // ILWR.w vi03, (vi02).w
        ++cyc;
        load(5, 0xFu, vi[2], 1);
        ready5w = ready5xyz = cyc + 4u;
        ++cyc;
        load(6, 0xFu, vi[2], 2);
        ++cyc;
        set(ACC, 0x1u, mul(0x1u, vf0, bcast<0u>(vf0))); // 0x03C8
        load(4, 0xFu, vi[2], 0);
        ready4 = cyc + 4u;
        ++cyc;
        set(10, 0x1u, msub(0x1u, vf0, bcast<3u>(n[11]))); // 0x03D0 | IBEQ vi03, vi05, 0x04B0
        ready10w = cyc + 4u;
        const int16_t command = static_cast<int16_t>(vi[3]);
        ++cyc;
        set(ACC, 0xEu, mul(0xEu, n[8], bcast<0u>(n[5]))); // 0x03D8, the delay slot
        vi[6] = 0x80;
        ++cyc;
        if (command == static_cast<int16_t>(vi[5]))
        {
            // 0x04B0: ambient. vf04 *= vf03.x; colour += vf04, four vertices a loop from vi01 to vi11.
            ++ambients;
            at(ready4);
            set(4, 0xEu, mul(0xEu, n[4], bcast<0u>(n[3])));
            load(12, 0xEu, vi[1], 2);
            ++cyc;
            load(13, 0xEu, vi[1], 6);
            ++cyc;
            load(14, 0xEu, vi[1], 10);
            ++cyc;
            load(15, 0xEu, vi[1], 14);
            ++cyc;
            vi[3] = i16(vi[1] + 0x10); // 0x04D0
            ++cyc;
            // PS2X_VU1_NATIVE_AVX2: all but the last loop straight from memory (lightColours); the last one then
            // finds its four colours in vf12-vf15 as the loop before it would have loaded them.
            if (blockPaths && vi[11] > vi[3] && ((vi[11] - vi[3]) & 15) == 0 && vi[11] - vi[1] + 32 <= 0x400 && !vu.m_xgkick.active)
            {
                const uint32_t blocks = static_cast<uint32_t>(vi[11] - vi[3]) / 16u;
                lightColours(mem, static_cast<uint32_t>(vi[3] - 14), 2u * blocks, true, n[4], n[4]);
                cyc += 10u * blocks;
                vi[3] = i16(vi[3] + 0x10 * static_cast<int32_t>(blocks));
                for (int32_t k = 0; k < 4; ++k)
                    load(12u + static_cast<uint32_t>(k), 0xEu, vi[3], -14 + 4 * k);
                ambientAvx2 += 4u * blocks;
            }
            for (;;)
            {
                set(16, 0xEu, add(0xEu, n[12], n[4])); // 0x04D8
                load(12, 0xEu, vi[3], 2);
                ++cyc;
                set(17, 0xEu, add(0xEu, n[13], n[4]));
                load(13, 0xEu, vi[3], 6);
                ++cyc;
                set(18, 0xEu, add(0xEu, n[14], n[4]));
                load(14, 0xEu, vi[3], 10);
                ++cyc;
                set(19, 0xEu, add(0xEu, n[15], n[4]));
                load(15, 0xEu, vi[3], 14);
                ++cyc;
                store(16, 0xEu, vi[3], -14); // 0x04F8
                ++cyc;
                store(17, 0xEu, vi[3], -10);
                ++cyc;
                store(18, 0xEu, vi[3], -6);
                ++cyc;
                store(19, 0xEu, vi[3], -2);
                ++cyc;
                const bool more = static_cast<int16_t>(vi[3]) != static_cast<int16_t>(vi[11]); // 0x0518 IBNE vi03, vi11
                ++cyc;
                vi[3] = i16(vi[3] + 0x10); // 0x0520, the delay slot
                ++cyc;
                if (!more)
                    break;
            }
            ++cyc; // 0x0528 B 0x03B0
            vi[2] = i16(vi[2] + 1);
            ++cyc;
            continue;
        }
        set(ACC, 0xEu, madd(0xEu, n[9], bcast<1u>(n[5]))); // 0x03E0 | IBEQ vi03, vi04, 0x0538
        ++cyc;
        set(7, 0xEu, madd(0xEu, n[10], bcast<2u>(n[5]))); // 0x03E8, the delay slot: vf07 = the direction transformed
        ready7 = cyc + 4u;
        vi[7] = 0x81;
        ++cyc;
        if (command == static_cast<int16_t>(vi[4]))
        {
            // 0x0538: directional. vf07 = direction * vf10.w, vf04 = colour * vf03.z; for four vertices a loop
            // (vi03 from vi01 to vi11) the dot products N.L in vf24 (each summed in its own order), then
            // colour += vf04 * max(N.L, 0). The next four normals are multiplied and partly summed in the same loop.
            ++directionals;
            at(std::max(ready7, ready10w));
            set(7, 0xEu, mul(0xEu, n[7], bcast<3u>(n[10])));
            load(12, 0xEu, vi[1], 3);
            ++cyc;
            at(ready4);
            set(4, 0xEu, mul(0xEu, n[4], bcast<2u>(n[3]))); // 0x0540
            load(13, 0xEu, vi[1], 7);
            ++cyc;
            load(14, 0xEu, vi[1], 11);
            ++cyc;
            load(15, 0xEu, vi[1], 15);
            ++cyc;
            set(12, 0xEu, mul(0xEu, n[12], n[7])); // 0x0558
            ++cyc;
            set(13, 0xEu, mul(0xEu, n[13], n[7]));
            ++cyc;
            set(14, 0xEu, mul(0xEu, n[14], n[7]));
            ++cyc;
            set(15, 0xEu, mul(0xEu, n[15], n[7]));
            ++cyc;
            set(12, 0x8u, add(0x8u, n[12], bcast<2u>(n[12]))); // 0x0578
            ++cyc;
            set(13, 0x4u, add(0x4u, n[13], bcast<0u>(n[13])));
            ++cyc;
            set(14, 0x2u, add(0x2u, n[14], bcast<1u>(n[14])));
            vi[3] = vi[1];
            ++cyc;
            {
                // 0x0590: ADDz.y vf15.y | MR32 vf26, vf15, which reads vf15 before the add writes it
                const __m128 raw = r[15];
                const __m128 norm = n[15];
                set(15, 0x4u, add(0x4u, n[15], bcast<2u>(n[15])));
                r[26] = _mm_shuffle_ps(raw, raw, _MM_SHUFFLE(0, 3, 2, 1));
                n[26] = _mm_shuffle_ps(norm, norm, _MM_SHUFFLE(0, 3, 2, 1));
            }
            ++cyc;
            for (;;)
            {
                set(24, 0x8u, add(0x8u, n[12], bcast<1u>(n[12]))); // 0x0598
                load(12, 0xEu, vi[3], 19);
                ++cyc;
                set(24, 0x4u, add(0x4u, n[13], bcast<2u>(n[13])));
                load(13, 0xEu, vi[3], 23);
                ++cyc;
                set(24, 0x2u, add(0x2u, n[14], bcast<0u>(n[14])));
                load(14, 0xEu, vi[3], 27);
                ++cyc;
                set(24, 0x1u, add(0x1u, n[26], bcast<1u>(n[15])));
                load(15, 0xEu, vi[3], 31);
                ++cyc;
                load(16, 0xEu, vi[3], 2); // 0x05B8
                ++cyc;
                set(12, 0xEu, mul(0xEu, n[12], n[7]));
                load(17, 0xEu, vi[3], 6);
                ++cyc;
                set(13, 0xEu, mul(0xEu, n[13], n[7]));
                load(18, 0xEu, vi[3], 10);
                ++cyc;
                set(24, 0xFu, _mm_max_ps(n[24], bcast<0u>(vf0))); // 0x05D0
                load(19, 0xEu, vi[3], 14);
                ++cyc;
                set(14, 0xEu, mul(0xEu, n[14], n[7]));
                ++cyc;
                set(15, 0xEu, mul(0xEu, n[15], n[7]));
                ++cyc;
                set(ACC, 0xEu, add(0xEu, n[16], vf0)); // 0x05E8
                ++cyc;
                set(20, 0xEu, madd(0xEu, n[4], bcast<0u>(n[24])));
                ++cyc;
                set(ACC, 0xEu, add(0xEu, n[17], vf0));
                ++cyc;
                set(21, 0xEu, madd(0xEu, n[4], bcast<1u>(n[24]))); // 0x0600
                ++cyc;
                set(ACC, 0xEu, add(0xEu, n[18], vf0));
                vi[3] = i16(vi[3] + 0x10);
                ++cyc;
                set(22, 0xEu, madd(0xEu, n[4], bcast<2u>(n[24]))); // 0x0610
                store(20, 0xEu, vi[3], -14);
                ++cyc;
                set(ACC, 0xEu, add(0xEu, n[19], vf0));
                mr32(26, 15);
                ++cyc;
                set(23, 0xEu, madd(0xEu, n[4], bcast<3u>(n[24]))); // 0x0620
                store(21, 0xEu, vi[3], -10);
                ++cyc;
                set(12, 0x8u, add(0x8u, n[12], bcast<2u>(n[12])));
                ++cyc;
                set(13, 0x4u, add(0x4u, n[13], bcast<0u>(n[13]))); // 0x0630
                store(22, 0xEu, vi[3], -6);
                ++cyc;
                set(14, 0x2u, add(0x2u, n[14], bcast<1u>(n[14]))); // 0x0638 | IBNE vi03, vi11, 0x0598
                const bool more = static_cast<int16_t>(vi[3]) != static_cast<int16_t>(vi[11]);
                ++cyc;
                set(15, 0x4u, add(0x4u, n[15], bcast<2u>(n[15]))); // 0x0640, the delay slot
                store(23, 0xEu, vi[3], -2);
                ++cyc;
                if (!more)
                    break;
            }
            ++cyc; // 0x0648 B 0x03B0
            vi[2] = i16(vi[2] + 2);
            ++cyc;
            continue;
        }
        set(ACC, 0xEu, madd(0xEu, n[10], bcast<2u>(n[5]))); // 0x03F0 | IBEQ vi03, vi06, 0x0658
        ++cyc;
        set(5, 0xEu, madd(0xEu, n[11], bcast<3u>(vf0))); // 0x03F8, the delay slot: vf05 = the position transformed
        ready5xyz = cyc + 4u;
        vi[6] = 0x82;
        ++cyc;
        if (command == 0x80)
        {
            if (vi[10] - top < 4 || ((vi[10] - top) & 3) != 0 || vi[10] - top > 0x400)
            {
                leave(at03B0(0x0658u));
                holdDispatch();
                report(1u);
                return StepResult::Continue;
            }
            // 0x0658: point light at vf05.xyz; vf05.w = range * vf08.w, vf04 = colour * vf03.z, vf04.w = -1/range.
            // Per vertex (vi03 from XTOP to vi10): D = vf05 - position, |D|^2 and N.D summed as (x + z) + y, then
            // colour = max(colour + vf04 * max(N.D, 0) * (1/|D| - 1/range), colour). The set-up's stalls come from
            // its own results; s[k] is when its k-th pair issued.
            ++points;
            uint64_t s[15];
            at(ready5w);
            s[0] = cyc;
            set(5, 0x1u, mul(0x1u, n[5], n[8]));
            load(20, 0xEu, vi[1], 0);
            ++cyc;
            at(ready4); // 0x0660
            s[1] = cyc;
            set(4, 0xEu, mul(0xEu, n[4], bcast<2u>(n[3])));
            load(21, 0xEu, vi[1], 4);
            ++cyc;
            at(ready4); // 0x0668
            s[2] = cyc;
            set(4, 0x1u, sub(0x1u, n[4], n[4]));
            load(14, 0xEu, vi[1], 3);
            ++cyc;
            at(std::max(ready5xyz, s[0] + 4u)); // 0x0670
            s[3] = cyc;
            set(20, 0xEu, sub(0xEu, n[5], n[20]));
            load(15, 0xEu, vi[1], 7);
            ++cyc;
            at(std::max({ready5xyz, s[0] + 4u, s[1] + 4u})); // 0x0678 | DIV Q, vf00.w, vf05.w
            waitFdiv();
            s[4] = cyc;
            set(21, 0xEu, sub(0xEu, n[5], n[21]));
            divide(laneF<3u>(vf0), laneF<3u>(r[5]));
            ++cyc;
            at(s[3] + 4u); // 0x0680
            s[5] = cyc;
            set(26, 0xEu, mul(0xEu, n[20], n[20]));
            load(16, 0xEu, vi[1], 2);
            ++cyc;
            at(std::max(s[2], s[3]) + 4u); // 0x0688
            s[6] = cyc;
            set(14, 0xEu, mul(0xEu, n[20], n[14]));
            load(17, 0xEu, vi[1], 6);
            ++cyc;
            at(std::max(s[3], s[4]) + 4u); // 0x0690 | XTOP vi03
            s[7] = cyc;
            set(15, 0xEu, mul(0xEu, n[21], n[15]));
            vi[3] = top;
            ++cyc;
            at(s[5] + 4u); // 0x0698
            set(ACC, 0x8u, add(0x8u, n[26], bcast<2u>(n[26])));
            ++cyc;
            s[9] = cyc; // 0x06A0
            set(26, 0x8u, madd(0x8u, n[25], bcast<1u>(n[26])));
            ++cyc;
            at(std::max(s[6], s[9]) + 4u); // 0x06A8 | RSQRT Q, vf00.w, vf26.x (the first vertex's)
            waitFdiv();
            set(ACC, 0x8u, add(0x8u, n[14], bcast<2u>(n[14])));
            rsqrt(laneF<3u>(vf0), laneF<0u>(r[26]));
            ++cyc;
            s[11] = cyc; // 0x06B0
            set(14, 0x8u, madd(0x8u, n[25], bcast<1u>(n[14])));
            ++cyc;
            at(s[2] + 4u); // 0x06B8 SUBq.w: Q is the DIV's
            set(4, 0x1u, sub(0x1u, n[4], qv()));
            ++cyc;
            at(s[11] + 4u); // 0x06C0
            s[13] = cyc;
            set(12, 0x8u, _mm_max_ps(n[14], bcast<0u>(vf0)));
            ++cyc;
            at(s[4] + 4u); // 0x06C8
            s[14] = cyc;
            set(27, 0xEu, mul(0xEu, n[21], n[21]));
            ++cyc;
            at(s[7] + 4u); // 0x06D0
            set(ACC, 0x8u, add(0x8u, n[15], bcast<2u>(n[15])));
            ++cyc;
            set(15, 0x8u, madd(0x8u, n[25], bcast<1u>(n[15]))); // 0x06D8
            load(20, 0xEu, vi[1], 8);
            ++cyc;
            at(std::max(s[1], s[13]) + 4u); // 0x06E0
            set(12, 0xEu, mul(0xEu, n[4], bcast<0u>(n[12])));
            ++cyc;
            at(s[14] + 4u); // 0x06E8
            set(ACC, 0x8u, add(0x8u, n[27], bcast<2u>(n[27])));
            ++cyc;
            for (;;)
            {
                // 0x06F0: the even vertex in vf12/vf14/vf16/vf20/vf26, the odd one's |D|^2 finished in vf27.
                set(27, 0x8u, madd(0x8u, n[25], bcast<1u>(n[27])));
                load(14, 0xEu, vi[3], 11);
                ++cyc;
                set(20, 0xEu, sub(0xEu, n[5], n[20]));
                ++cyc;
                set(ACC, 0xEu, add(0xEu, n[16], vf0)); // 0x0700
                ++cyc;
                set(ACC, 0xEu, madd(0xEu, n[12], bcast<3u>(n[4])));
                ++cyc;
                waitFdiv(); // 0x0710 MADDq | RSQRT Q, vf00.w, vf27.x: Q is the RSQRT 13 pairs back
                set(12, 0xEu, madd(0xEu, n[12], qv()));
                rsqrt(laneF<3u>(vf0), laneF<0u>(r[27]));
                ++cyc;
                set(14, 0xEu, mul(0xEu, n[20], n[14]));
                ++cyc;
                set(26, 0xEu, mul(0xEu, n[20], n[20])); // 0x0720
                ++cyc;
                set(13, 0x8u, _mm_max_ps(n[15], bcast<0u>(vf0)));
                ++cyc;
                set(12, 0xEu, _mm_max_ps(n[12], n[16])); // 0x0730
                load(16, 0xEu, vi[3], 10);
                ++cyc;
                set(ACC, 0x8u, add(0x8u, n[14], bcast<2u>(n[14])));
                vi[3] = i16(vi[3] + 4);
                ++cyc;
                set(14, 0x8u, madd(0x8u, n[25], bcast<1u>(n[14]))); // 0x0740
                load(21, 0xEu, vi[3], 8);
                ++cyc;
                set(13, 0xEu, mul(0xEu, n[4], bcast<0u>(n[13]))); // 0x0748 | IBEQ vi03, vi10, 0x07C0
                const bool odd = static_cast<int16_t>(vi[3]) == static_cast<int16_t>(vi[10]);
                ++cyc;
                set(ACC, 0x8u, add(0x8u, n[26], bcast<2u>(n[26]))); // 0x0750, the delay slot
                store(12, 0xEu, vi[3], -2);
                ++cyc;
                ++pointVertices;
                if (odd)
                    break;
                // 0x0758: the odd vertex in vf13/vf15/vf17/vf21/vf27, the next even one's |D|^2 in vf26.
                set(26, 0x8u, madd(0x8u, n[25], bcast<1u>(n[26])));
                load(15, 0xEu, vi[3], 11);
                ++cyc;
                set(21, 0xEu, sub(0xEu, n[5], n[21])); // 0x0760
                ++cyc;
                set(ACC, 0xEu, add(0xEu, n[17], vf0));
                ++cyc;
                set(ACC, 0xEu, madd(0xEu, n[13], bcast<3u>(n[4]))); // 0x0770
                ++cyc;
                waitFdiv(); // 0x0778 MADDq | RSQRT Q, vf00.w, vf26.x
                set(13, 0xEu, madd(0xEu, n[13], qv()));
                rsqrt(laneF<3u>(vf0), laneF<0u>(r[26]));
                ++cyc;
                set(15, 0xEu, mul(0xEu, n[21], n[15])); // 0x0780
                ++cyc;
                set(27, 0xEu, mul(0xEu, n[21], n[21]));
                ++cyc;
                set(12, 0x8u, _mm_max_ps(n[14], bcast<0u>(vf0))); // 0x0790
                ++cyc;
                set(13, 0xEu, _mm_max_ps(n[13], n[17]));
                load(17, 0xEu, vi[3], 10);
                ++cyc;
                set(ACC, 0x8u, add(0x8u, n[15], bcast<2u>(n[15]))); // 0x07A0
                vi[3] = i16(vi[3] + 4);
                ++cyc;
                set(15, 0x8u, madd(0x8u, n[25], bcast<1u>(n[15])));
                load(20, 0xEu, vi[3], 8);
                ++cyc;
                set(12, 0xEu, mul(0xEu, n[4], bcast<0u>(n[12]))); // 0x07B0 | IBNE vi03, vi10, 0x06F0
                const bool more = static_cast<int16_t>(vi[3]) != static_cast<int16_t>(vi[10]);
                ++cyc;
                set(ACC, 0x8u, add(0x8u, n[27], bcast<2u>(n[27]))); // 0x07B8, the delay slot
                store(13, 0xEu, vi[3], -2);
                ++cyc;
                ++pointVertices;
                if (!more)
                    break;
            }
            ++cyc; // 0x07C0 B 0x03B0
            vi[2] = i16(vi[2] + 2);
            ++cyc;
            continue;
        }
        ++cyc; // 0x0400 IBEQ vi03, vi07, 0x07D0
        vu.m_state.i = std::bit_cast<float>(0x437F0000u); // 0x0408 LOI 255
        ++cyc;
        if (command == 0x81)
        {
            leave(at03B0(0x07D0u));
            holdDispatch();
            report(1u);
            return StepResult::Continue;
        }
        ++cyc; // 0x0410 IBEQ vi03, vi06, 0x09B8
        load(12, 0xFu, vi[1], 2); // 0x0418, the delay slot and the end's first load
        const uint64_t ready12 = cyc + 4u;
        ++cyc;
        if (command == 0x82)
        {
            leave(at03B0(0x09B8u));
            holdDispatch();
            hold(12, 0xFu, ready12);
            report(1u);
            return StepResult::Continue;
        }
        break;
    }

    // 0x0420: the end of the list. colour = min(colour, 255) * M[1019], four vertices a loop from vi01 to vi11.
    load(13, 0xFu, vi[1], 6);
    ++cyc;
    load(14, 0xFu, vi[1], 10);
    ++cyc;
    load(15, 0xFu, vi[1], 14);
    ++cyc;
    const __m128 limit = iN(vu);
    set(16, 0xFu, _mm_min_ps(n[12], limit)); // 0x0438
    load(20, 0xFu, 0, 1019);
    ++cyc;
    set(17, 0xFu, _mm_min_ps(n[13], limit));
    vi[3] = i16(vi[1] + 0x10);
    ++cyc;
    set(18, 0xFu, _mm_min_ps(n[14], limit));
    ++cyc;
    set(19, 0xFu, _mm_min_ps(n[15], limit));
    ++cyc;
    uint64_t last = cyc;
    // The MAC and status flags the code after the routine sees (its FMAND reads the flag pipeline as it stands, for
    // example 0x30A0 right after the return to 0x3090): the final pass's MUL in 0x0470 has passed the pipeline when
    // the routine leaves, the MUL in 0x04B0 is still in it (the MINIs set no flags). The other FMACs' flags are not
    // kept: nothing reads the sticky status bits.
    FmacFlags passed;
    // PS2X_VU1_NATIVE_AVX2: all but the final pass straight from memory (lightColours); the final one then finds its
    // four colours, clamped, in vf16-vf19 as the pass before it would have left them.
    if (blockPaths && vi[11] > vi[3] && ((vi[11] - vi[3]) & 15) == 0 && vi[11] - vi[1] + 32 <= 0x400 && !vu.m_xgkick.active)
    {
        const uint32_t blocks = static_cast<uint32_t>(vi[11] - vi[3]) / 16u;
        lightColours(mem, static_cast<uint32_t>(vi[3] - 14), 2u * blocks, false, limit, n[20]);
        cyc += 10u * blocks;
        vi[3] = i16(vi[3] + 0x10 * static_cast<int32_t>(blocks));
        for (int32_t k = 0; k < 4; ++k)
            r[16 + k] = n[16 + k] = _mm_min_ps(vnorm(ldq(mem, qaddr(vi[3], -14 + 4 * k))), limit);
        endAvx2 += 4u * blocks;
    }
    if (nativeLog() && blockPaths)
    {
        LightAvx2Counters &counters = lightAvx2Counters();
        counters.ambientVertices += ambientAvx2;
        counters.endVertices += endAvx2;
        if (++counters.calls % 20000u == 0u)
            std::fprintf(stderr, "[vu1-native] lighting: %llu ends of a list, AVX2 took %llu vertices of ambient lights and %llu of the end\n",
                         static_cast<unsigned long long>(counters.calls.load()), static_cast<unsigned long long>(counters.ambientVertices.load()),
                         static_cast<unsigned long long>(counters.endVertices.load()));
    }
    for (;;)
    {
        const bool finalPass = static_cast<int16_t>(vi[3]) == static_cast<int16_t>(vi[11]); // 0x0498's IBNE, ahead
        set(16, 0xFu, mul(0xFu, n[16], n[20])); // 0x0458
        load(12, 0xFu, vi[3], 2);
        ++cyc;
        set(17, 0xFu, mul(0xFu, n[17], n[20]));
        load(13, 0xFu, vi[3], 6);
        ++cyc;
        set(18, 0xFu, mul(0xFu, n[18], n[20]));
        load(14, 0xFu, vi[3], 10);
        ++cyc;
        if (finalPass)
        {
            __m128 unused;
            fmacF<FK::Mul>(vu, ctx, cyc, 0xFu, n[19], n[20], _mm_setzero_ps(), unused, passed);
        }
        set(19, 0xFu, mul(0xFu, n[19], n[20]));
        load(15, 0xFu, vi[3], 14);
        ++cyc;
        store(16, 0xFu, vi[3], -14); // 0x0478
        ++cyc;
        store(17, 0xFu, vi[3], -10);
        ++cyc;
        set(16, 0xFu, _mm_min_ps(n[12], limit)); // 0x0488
        store(18, 0xFu, vi[3], -6);
        ++cyc;
        set(17, 0xFu, _mm_min_ps(n[13], limit));
        store(19, 0xFu, vi[3], -2);
        ++cyc;
        set(18, 0xFu, _mm_min_ps(n[14], limit)); // 0x0498 | IBNE vi03, vi11, 0x0458
        const bool more = static_cast<int16_t>(vi[3]) != static_cast<int16_t>(vi[11]);
        ++cyc;
        last = cyc; // 0x04A0, the delay slot
        set(19, 0xFu, _mm_min_ps(n[15], limit));
        vi[3] = i16(vi[3] + 0x10);
        ++cyc;
        if (!more)
            break;
    }
    ++cyc; // 0x04A8 B 0x0D20
    const uint64_t slot = cyc;
    FmacFlags inFlight;
    {
        __m128 unused;
        fmacF<FK::Mul>(vu, ctx, slot, 0xEu, n[4], bcast<0u>(n[3]), _mm_setzero_ps(), unused, inFlight);
    }
    set(4, 0xEu, mul(0xEu, n[4], bcast<0u>(n[3]))); // 0x04B0, the delay slot
    load(12, 0xEu, vi[1], 2);
    ++cyc;
    leave(skinned ? base + 0x0AD8u : at03B0(0x0D20u));
    vu.m_state.mac = passed.mac;
    {
        const uint32_t current = passed.status & 0xFu;
        vu.m_state.status = (vu.m_state.status & 0xFF0u) | current | ((current | passed.extra) << 6);
    }
    pushFmacFlags(vu, ctx, slot, inFlight.mac, inFlight.status, inFlight.extra);
    hold(18, 0xFu, last + 3u);
    hold(19, 0xFu, last + 4u);
    hold(4, 0xEu, slot + 4u);
    hold(12, 0xEu, slot + 4u);
    report(0u);
    return StepResult::Continue;
    };
    return leanClip() ? body(std::true_type{}) : body(std::false_type{});
}

// The field renderer's strip stage before the clipper, 0x1300-0x1518 (finding 006; the same code sits at 0x13A8 and
// 0x15D0 in other images, and the addresses below are those of the 0x1300 copy). A pre-pass transforms each vertex
// position by vf28-vf31 (z left 0) and stores it back, and judges it with CLIP: the FCGET four pairs later ANDs the
// flags into vi02 (a plane all vertices are outside of: the batch is dropped at 0x2A98) and ORs them into vi03 (any
// flag: the clipper at 0x1520). A batch with no flag is drawn by the strip output below it: q = 1/w (a DIV 7 pairs
// before the MADDq that reads it), XYZ2 = FTOI4(pos*q + vf02) with the fog clamped to [vf02.w, 255], ST*q, colour;
// two vertices a loop, then XGKICK and the program's end. No stalls in either loop.
template <>
VU1InterpreterAccess::StepResult VU1InterpreterAccess::fastBlock<kStripPrepassKey, 0u>(VU1Interpreter &vu, Vu1FastCtx &ctx)
{
    const uint32_t base = vu.m_state.pc;
    if ((base != 0x1300u && base != 0x13A8u && base != 0x15D0u) || (enabledEntries() & 32u) == 0u)
        return StepResult::Fallback;
    const auto at1300 = [base](uint32_t pc) { return base + (pc - 0x1300u); }; // an address of the 0x1300 copy here
    uint8_t *const mem = ctx.mem;
    int32_t vi[16];
    for (uint32_t i = 0; i < 16u; ++i)
        vi[i] = vu.m_state.vi[i];
    const int32_t top = static_cast<int16_t>(vu.m_state.top & 0x3FFu);
    // The batch from XTOP to vi10, four qwords a vertex; anything else, and inputs still in the pipeline, are left to
    // the compiled code.
    if (vi[10] - top < 4 || ((vi[10] - top) & 3) != 0 || vi[10] - top > 0x400)
        return StepResult::Fallback;
    uint64_t cyc = ctx.cycle;
    for (const uint32_t reg : {2u, 28u, 29u, 30u, 31u})
        for (uint32_t lane = 0; lane < 4u; ++lane)
            if (vu.m_vfReady[reg][lane] > cyc)
                return StepResult::Fallback;

    // ADD, SUB, MUL and the safe MADD/MSUBs as plain SSE operations where PS2X_VU1_NATIVE_LEAN allows it
    // (src/vu1_lean_fmac.h, as fastBlock<kStripClipKey, 0u>): the routine drops their flags, and its operands are
    // normalized (n[], qv()). The body keeps its indentation.
    const auto body = [&](auto leanTag) -> StepResult
    {
    constexpr bool kLean = decltype(leanTag)::value;
    __m128 r[33], n[33];
    for (uint32_t i = 0; i < 32u; ++i)
    {
        r[i] = _mm_loadu_ps(vu.m_state.vf[i]);
        n[i] = _mm_load_ps(ctx.norm[i]);
    }
    r[32] = _mm_loadu_ps(vu.m_state.acc);
    n[32] = _mm_load_ps(ctx.norm[32]);
    constexpr uint32_t ACC = 32u;
    const __m128 vf0 = kVf0();
    const auto set = [&](uint32_t reg, uint32_t dest, __m128 value) TOA_INLINE_LAMBDA
    {
        r[reg] = blendDest(r[reg], value, dest);
        n[reg] = blendDest(n[reg], value, dest);
    };
    const auto load = [&](uint32_t reg, uint32_t dest, int32_t base, int32_t imm) TOA_INLINE_LAMBDA
    { { const __m128 raw = ldq(mem, qaddr(base, imm)); r[reg] = blendDest(r[reg], raw, dest); n[reg] = blendDest(n[reg], vnorm(raw), dest); } };
    const auto store = [&](uint32_t reg, uint32_t dest, int32_t base, int32_t imm) TOA_INLINE_LAMBDA
    { stq(vu, ctx, cyc, qaddr(base, imm), r[reg], dest); };
    const auto sqi = [&](uint32_t reg, int32_t &base) TOA_INLINE_LAMBDA
    {
        stq(vu, ctx, cyc, qaddr(base, 0), r[reg], 0xFu);
        base = static_cast<int16_t>(base + 1);
    };
    const auto add = [&](uint32_t dest, __m128 s, __m128 t) TOA_INLINE_LAMBDA
    {
        if constexpr (kLean)
            return vu1_lean::add(s, t);
        else
        {
            __m128 unused;
            FmacFlags flags;
            return fmacF<FK::Add>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused, flags);
        }
    };
    const auto mul = [&](uint32_t dest, __m128 s, __m128 t) TOA_INLINE_LAMBDA
    {
        if constexpr (kLean)
            return vu1_lean::mul(s, t);
        else
        {
            __m128 unused;
            FmacFlags flags;
            return fmacF<FK::Mul>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused, flags);
        }
    };
    const auto madd = [&](uint32_t dest, __m128 s, __m128 t) TOA_INLINE_LAMBDA
    {
        if constexpr (kLean)
        {
            __m128 value;
            if (vu1_lean::productSum<false>(s, t, n[ACC], kRev4[dest], value))
                return value;
        }
        __m128 unused;
        FmacFlags flags;
        return fmacF<FK::Madd>(vu, ctx, cyc, dest, s, t, n[ACC], unused, flags);
    };
    const auto msub = [&](uint32_t dest, __m128 s, __m128 t) TOA_INLINE_LAMBDA
    {
        if constexpr (kLean)
        {
            __m128 value;
            if (vu1_lean::productSum<true>(s, t, n[ACC], kRev4[dest], value))
                return value;
        }
        __m128 unused;
        FmacFlags flags;
        return fmacF<FK::Msub>(vu, ctx, cyc, dest, s, t, n[ACC], unused, flags);
    };
    const auto rotate = [](__m128 value) { return _mm_shuffle_ps(value, value, _MM_SHUFFLE(0, 3, 2, 1)); }; // MR32

    commitFlags(vu, ctx, std::numeric_limits<uint64_t>::max() / 2u);
    uint32_t status = vu.m_state.status;
    // CLIP shifts into the working flags at once; FCGET reads the visible ones, which follow 4 cycles later.
    uint32_t working = vu.m_workingClip;
    uint32_t visible = vu.m_state.clip;
    struct PendingClip
    {
        uint64_t ready;
        uint32_t value;
    } clips[4];
    uint32_t clipHead = 0u, clipTail = 0u;
    const auto clip = [&](uint32_t reg) TOA_INLINE_LAMBDA // CLIPw.xyz vfNN.xyz, vfNN.w
    {
        working = ((working << 6) | clipBits(r[reg], r[reg])) & 0xFFFFFFu;
        clips[clipTail++ & 3u] = {cyc + VU1Interpreter::kFmacLatency, working};
    };
    const auto fcget = [&]() TOA_INLINE_LAMBDA
    {
        while (clipHead != clipTail && clips[clipHead & 3u].ready <= cyc)
            visible = clips[clipHead++ & 3u].value;
        return static_cast<int32_t>(static_cast<int16_t>(visible & 0x0FFFu));
    };
    // Q: the committed value, and the DIV in flight (as m_fdiv: a new one waits for it, a read of Q does not).
    float q = vu.m_state.q;
    bool pending = vu.m_fdiv.valid;
    float pendingValue = vu.m_fdiv.value;
    uint64_t pendingReady = vu.m_fdiv.readyCycle;
    uint32_t pendingDi = vu.m_fdiv.statusDi & 0x30u;
    const auto syncQ = [&]() TOA_INLINE_LAMBDA
    {
        if (pending && pendingReady <= cyc)
        {
            q = pendingValue;
            status = (status & 0xFCFu) | pendingDi | (pendingDi << 6);
            pending = false;
        }
    };
    const auto qv = [&]() TOA_INLINE_LAMBDA
    {
        syncQ();
        return vnorm(_mm_set1_ps(q));
    };
    const auto divide = [&](float numRaw, float denRaw) TOA_INLINE_LAMBDA // divOp, with the wait for the one in flight
    {
        if (pending)
            cyc = std::max(cyc, pendingReady);
        syncQ();
        const float num = vu.normalizeOperand(numRaw);
        const float den = vu.normalizeOperand(denRaw);
        uint32_t di = 0u;
        float result;
        if (den == 0.0f)
        {
            di = num == 0.0f ? 0x10u : 0x20u;
            result = std::signbit(num) != std::signbit(den) ? -std::numeric_limits<float>::max() : std::numeric_limits<float>::max();
        }
        else
            result = num / den;
        uint32_t ignored = 0u;
        pendingValue = vu.normalizeResult(result, ignored);
        pendingReady = cyc + 7u;
        pendingDi = di;
        pending = true;
    };
    const auto leave = [&](uint32_t exitPc) TOA_INLINE_LAMBDA
    {
        for (uint32_t i = 1; i < 32u; ++i)
        {
            _mm_storeu_ps(vu.m_state.vf[i], r[i]);
            _mm_store_ps(ctx.norm[i], n[i]);
        }
        _mm_storeu_ps(vu.m_state.acc, r[ACC]);
        _mm_store_ps(ctx.norm[ACC], n[ACC]);
        for (uint32_t i = 1; i < 16u; ++i)
            vu.m_state.vi[i] = vi[i];
        vu.m_state.q = q;
        vu.m_state.status = status;
        vu.m_fdiv = {};
        if (pending)
            queueQAt(vu, pendingReady - 1u, pendingValue, 1u, pendingDi); // ready at pendingReady
        fcget(); // what is due by now
        vu.m_workingClip = working;
        vu.m_state.clip = visible;
        for (; clipHead != clipTail; ++clipHead) // still on its way: the compiled code's clip record
        {
            Vu1FlagRecord &record = clipPush(vu, ctx, clips[clipHead & 3u].ready - VU1Interpreter::kFmacLatency);
            record.clip = clips[clipHead & 3u].value;
            record.writes = Vu1FlagRecord::kClip;
        }
        for (uint32_t reg = 0; reg < 32u; ++reg)
            for (uint32_t lane = 0; lane < 4u; ++lane)
                vu.m_vfReady[reg][lane] = std::min<uint64_t>(vu.m_vfReady[reg][lane], cyc);
        for (uint32_t reg = 0; reg < 16u; ++reg)
            vu.m_viReady[reg] = std::min<uint64_t>(vu.m_viReady[reg], cyc);
        for (uint32_t lane = 0; lane < 4u; ++lane)
            vu.m_accReady[lane] = std::min<uint64_t>(vu.m_accReady[lane], cyc);
        vu.m_viBranchBackupValid = false;
        ctx.cycle = cyc;
        vu.m_state.pc = exitPc;
    };

    // 0x1300-0x1380: vf03/vf04 = the first two positions transformed, vf25 = the clip scale (vf26.y, vf27.y, vf27.z, 1),
    // ACC.z = vf26.z (kept for the whole pre-pass), the GIF tags' yzw, the first CLIP.
    set(3, 0x2u, add(0x2u, vf0, bcast<2u>(vf0)));
    load(5, 0xEu, vi[1], 0);
    ++cyc;
    set(4, 0x2u, add(0x2u, vf0, bcast<2u>(vf0)));
    load(26, 0xFu, 0, 1021);
    ++cyc;
    set(25, 0x1u, mul(0x1u, vf0, bcast<3u>(vf0))); // 0x1310
    load(27, 0xFu, 0, 1022);
    ++cyc;
    set(ACC, 0xDu, mul(0xDu, n[31], bcast<3u>(vf0)));
    vi[4] = top; // XTOP
    ++cyc;
    set(ACC, 0xDu, madd(0xDu, n[28], bcast<0u>(n[5]))); // 0x1320
    load(6, 0xEu, vi[1], 4);
    ++cyc;
    set(ACC, 0xDu, madd(0xDu, n[29], bcast<1u>(n[5]))); // 0x1328 | MR32.x vf25.x, vf26.x
    r[25] = blendDest(r[25], rotate(r[26]), 0x8u);
    n[25] = blendDest(n[25], rotate(n[26]), 0x8u);
    ++cyc;
    set(26, 0x8u, add(0x8u, vf0, bcast<1u>(n[26]))); // 0x1330 | MOVE.yz vf25.yz, vf27.yz
    r[25] = blendDest(r[25], r[27], 0x6u);
    n[25] = blendDest(n[25], n[27], 0x6u);
    ++cyc;
    {
        // 0x1338 MADDz.xyw vf03 | MR32.x vf27.x, vf27.x (reads vf27 before nothing else writes it)
        const __m128 rot = rotate(r[27]), rotN = rotate(n[27]);
        set(3, 0xDu, madd(0xDu, n[30], bcast<2u>(n[5])));
        r[27] = blendDest(r[27], rot, 0x8u);
        n[27] = blendDest(n[27], rotN, 0x8u);
    }
    ++cyc;
    set(ACC, 0xDu, mul(0xDu, n[31], bcast<3u>(vf0))); // 0x1340
    load(1, 0x7u, 0, 1018);
    ++cyc;
    set(ACC, 0xDu, madd(0xDu, n[28], bcast<0u>(n[6])));
    load(23, 0x3u, 0, 1014);
    ++cyc;
    set(ACC, 0x2u, add(0x2u, vf0, n[26])); // 0x1350
    vi[3] = 0;
    ++cyc;
    set(15, 0x2u, madd(0x2u, n[25], bcast<3u>(n[3]))); // 0x1358: clip z = vf26.z + vf25.z * w
    vi[2] = 0x3F;
    ++cyc;
    set(15, 0xDu, mul(0xDu, n[3], n[25])); // 0x1360
    load(5, 0xEu, vi[1], 8);
    ++cyc;
    set(ACC, 0xDu, madd(0xDu, n[29], bcast<1u>(n[6]))); // 0x1368
    store(1, 0x7u, vi[13], 0);
    ++cyc;
    set(4, 0xDu, madd(0xDu, n[30], bcast<2u>(n[6]))); // 0x1370
    store(1, 0x7u, vi[14], 0);
    ++cyc;
    set(ACC, 0xDu, mul(0xDu, n[31], bcast<3u>(vf0))); // 0x1378, and LOI 255
    vu.m_state.i = std::bit_cast<float>(0x437F0000u);
    ++cyc;
    clip(15); // 0x1380
    vi[6] = 0x3F;
    ++cyc;

    // 0x1388-0x13F0: two vertices a loop. vf03/vf15 and vf04/vf16 alternate; each position is stored where it was
    // read once it is transformed, and judged by the CLIP after it.
    //
    // PS2X_VU1_NATIVE_AVX2 (lean only): a pass that is not the batch's last half has its FMACs done by prepassPair,
    // two vertices per 256-bit operation, and only the rest is done here, pair by pair as below: the stores and
    // loads, FCGET and CLIP at their cycles. ACC is left alone: every half ends with the xyw it started with. A pass
    // with an operation outside the lean range is the SSE loop's. verify: the SSE loop runs every pass and the
    // pair's values are compared with what it leaves.
    const Avx2Mode avx2 = kLean ? nativeAvx2() : Avx2Mode::Off;
    uint32_t avx2Passes = 0u, ssePasses = 0u, unsafePasses = 0u;
    PrepassConstants constants;
    if (avx2 != Avx2Mode::Off)
    {
        constants.set(constants.acc, n[ACC]);
        for (uint32_t row = 0; row < 3u; ++row)
            constants.set(constants.rows[row], n[28u + row]);
        constants.set(constants.scale, n[25]);
    }
    bool odd = false;
    for (;;)
    {
        PrepassPair pair;
        bool predicted = false;
        if (avx2 != Avx2Mode::Off && static_cast<int16_t>(vi[4] + 4) != static_cast<int16_t>(vi[10]))
        {
            // The second half's vertex: what the first half's LQ (0x1398) loads, read here before that half's SQ,
            // which is 12 qwords before it.
            const __m128 second = blendDest(n[6], vnorm(ldq(mem, qaddr(i16(vi[4] + 4), 8))), 0xEu);
            predicted = prepassPair(constants, n[5], second, n[4], pair);
            if (!predicted)
                ++unsafePasses;
            else if (avx2 == Avx2Mode::On)
            {
                vi[4] = i16(vi[4] + 4); // 0x1388
                ++cyc;
                store(3, 0xFu, vi[4], -4); // 0x1390
                ++cyc;
                load(6, 0xEu, vi[4], 8);
                ++cyc;
                vi[1] = fcget(); // 0x13A0
                ++cyc;
                set(3, 0xDu, pair.position[0]);
                vi[2] = i16(vi[2] & vi[1]);
                ++cyc;
                ++cyc; // 0x13B0: not the last vertex (checked above)
                r[16] = n[16] = pair.clip[0];
                clip(16); // 0x13B8
                vi[3] = i16(vi[3] | vi[1]);
                ++cyc;
                vi[4] = i16(vi[4] + 4); // 0x13C0
                ++cyc;
                store(4, 0xFu, vi[4], -4); // 0x13C8
                ++cyc;
                load(5, 0xEu, vi[4], 8);
                ++cyc;
                vi[1] = fcget(); // 0x13D8
                ++cyc;
                set(4, 0xDu, pair.position[1]);
                vi[2] = i16(vi[2] & vi[1]);
                ++cyc;
                const bool more = static_cast<int16_t>(vi[4]) != static_cast<int16_t>(vi[10]); // 0x13E8
                ++cyc;
                r[15] = n[15] = pair.clip[1];
                clip(15); // 0x13F0
                vi[3] = i16(vi[3] | vi[1]);
                ++cyc;
                ++avx2Passes;
                if (!more)
                    break;
                continue;
            }
        }
        ++ssePasses;
        set(ACC, 0xDu, madd(0xDu, n[28], bcast<0u>(n[5]))); // 0x1388
        vi[4] = i16(vi[4] + 4);
        ++cyc;
        set(16, 0x2u, madd(0x2u, n[25], bcast<3u>(n[4]))); // 0x1390
        store(3, 0xFu, vi[4], -4);
        ++cyc;
        set(16, 0xDu, mul(0xDu, n[4], n[25]));
        load(6, 0xEu, vi[4], 8);
        ++cyc;
        set(ACC, 0xDu, madd(0xDu, n[29], bcast<1u>(n[5]))); // 0x13A0 | FCGET vi01
        vi[1] = fcget();
        ++cyc;
        set(3, 0xDu, madd(0xDu, n[30], bcast<2u>(n[5])));
        vi[2] = i16(vi[2] & vi[1]);
        ++cyc;
        set(ACC, 0xDu, mul(0xDu, n[31], bcast<3u>(vf0))); // 0x13B0 | IBEQ vi04, vi10, 0x13F8
        odd = static_cast<int16_t>(vi[4]) == static_cast<int16_t>(vi[10]);
        ++cyc;
        clip(16); // 0x13B8, the delay slot
        vi[3] = i16(vi[3] | vi[1]);
        ++cyc;
        if (odd)
            break;
        set(ACC, 0xDu, madd(0xDu, n[28], bcast<0u>(n[6]))); // 0x13C0
        vi[4] = i16(vi[4] + 4);
        ++cyc;
        set(15, 0x2u, madd(0x2u, n[25], bcast<3u>(n[3]))); // 0x13C8
        store(4, 0xFu, vi[4], -4);
        ++cyc;
        set(15, 0xDu, mul(0xDu, n[3], n[25]));
        load(5, 0xEu, vi[4], 8);
        ++cyc;
        set(ACC, 0xDu, madd(0xDu, n[29], bcast<1u>(n[6]))); // 0x13D8 | FCGET vi01
        vi[1] = fcget();
        ++cyc;
        set(4, 0xDu, madd(0xDu, n[30], bcast<2u>(n[6])));
        vi[2] = i16(vi[2] & vi[1]);
        ++cyc;
        set(ACC, 0xDu, mul(0xDu, n[31], bcast<3u>(vf0))); // 0x13E8 | IBNE vi04, vi10, 0x1388
        const bool more = static_cast<int16_t>(vi[4]) != static_cast<int16_t>(vi[10]);
        ++cyc;
        clip(15); // 0x13F0, the delay slot
        vi[3] = i16(vi[3] | vi[1]);
        ++cyc;
        if (predicted)
        {
            const auto same = [](__m128 a, __m128 b, int lanes)
            { return (_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(_mm_castps_si128(a), _mm_castps_si128(b)))) & lanes) == lanes; };
            if (!(same(n[3], pair.position[0], 0xB) && same(n[4], pair.position[1], 0xB) && same(n[16], pair.clip[0], 0xF) &&
                  same(n[15], pair.clip[1], 0xF)) &&
                prepassAvx2Counters().verifyDiffs.fetch_add(1u) < 20u)
                std::fprintf(stderr, "[vu1-native] strip pre-pass AVX2 verify: the pass before vi04=0x%X differs from the SSE loop (cycle %llu)\n",
                             static_cast<unsigned>(vi[4] & 0xFFFF), static_cast<unsigned long long>(cyc));
        }
        if (!more)
            break;
    }
    if (nativeLog() && avx2 != Avx2Mode::Off)
    {
        PrepassAvx2Counters &counters = prepassAvx2Counters();
        counters.avxPasses += avx2Passes;
        counters.ssePasses += ssePasses;
        counters.unsafePasses += unsafePasses;
        if (++counters.calls % 20000u == 0u)
            std::fprintf(stderr,
                         "[vu1-native] strip pre-pass: %llu calls, %llu passes by AVX2 and %llu by SSE (%llu of them with an "
                         "unsafe operation), %llu verify differences\n",
                         static_cast<unsigned long long>(counters.calls.load()), static_cast<unsigned long long>(counters.avxPasses.load()),
                         static_cast<unsigned long long>(counters.ssePasses.load()), static_cast<unsigned long long>(counters.unsafePasses.load()),
                         static_cast<unsigned long long>(counters.verifyDiffs.load()));
    }
    vi[3] = i16(vi[3] & vi[6]); // 0x13F8
    ++cyc;
    const bool culled = vi[2] != 0; // 0x1400 IBNE vi02, vi00, 0x2A98
    ++cyc;
    vi[6] = top; // 0x1408, the delay slot: XTOP vi06
    ++cyc;
    if (culled)
    {
        leave(at1300(0x2A98u));
        return StepResult::Continue;
    }
    const bool clipped = vi[3] != 0; // 0x1410 IBNE vi03, vi00, 0x1520
    ++cyc;
    vi[5] = i16(vi[14] + 1); // 0x1418, the delay slot
    ++cyc;
    if (clipped)
    {
        leave(at1300(0x1520u));
        return StepResult::Continue;
    }

    // 0x1420-0x1480: the strip output's set-up: the first vertex (vf05 position, vf07 ST, vf11 colour) and the
    // second one's position, ACC = (vf02.xyz, vf02.w - vf23.w*vf23.z), the GIF tag (NLOOP | EOP), the buffers swapped.
    load(5, 0xDu, vi[6], 0); // 0x1420
    ++cyc;
    load(7, 0xDu, vi[6], 1);
    ++cyc;
    set(ACC, 0xFu, add(0xFu, n[2], bcast<0u>(vf0))); // 0x1430
    load(11, 0xFu, vi[6], 2);
    ++cyc;
    set(ACC, 0x1u, msub(0x1u, n[23], bcast<2u>(n[23]))); // 0x1438 MSUBAz.w
    load(6, 0xDu, vi[6], 4);
    ++cyc;
    if (pending) // 0x1440 MADDz.w vf15.w | DIV Q, vf00.w, vf05.w: the DIV waits for one in flight
        cyc = std::max(cyc, pendingReady);
    set(15, 0x1u, madd(0x1u, n[5], bcast<2u>(n[23])));
    divide(laneF<3u>(vf0), laneF<3u>(r[5]));
    ++cyc;
    vi[15] = vi[13]; // 0x1448
    ++cyc;
    vi[8] = 0x4000;
    ++cyc;
    set(5, 0x2u, add(0x2u, vf0, bcast<2u>(n[31]))); // 0x1458
    vi[8] = i16(vi[8] + vi[8]);
    ++cyc;
    set(3, 0x1u, _mm_min_ps(n[15], iN(vu))); // 0x1460 MINIi.w
    vi[8] = i16(vi[8] | vi[9]);
    ++cyc;
    set(7, 0x2u, add(0x2u, vf0, bcast<3u>(vf0))); // 0x1468
    stw(vu, ctx, cyc, qaddr(vi[14], 0), vi[8], 0x8u);
    ++cyc;
    set(16, 0x1u, madd(0x1u, n[6], bcast<2u>(n[23]))); // 0x1470
    vi[13] = vi[14];
    ++cyc;
    set(3, 0xEu, madd(0xEu, n[5], qv())); // 0x1478 MADDq.xyz: the first DIV, 7 pairs back
    vi[14] = vi[15];
    ++cyc;

    for (;;)
    {
        // 0x1480: the vertex in vf03/vf07/vf11 out, the next in vf04 (q from the DIV here, 7 pairs on).
        set(3, 0x1u, _mm_max_ps(n[3], n[2])); // MAX.w | DIV Q, vf00.w, vf06.w
        divide(laneF<3u>(vf0), laneF<3u>(r[6]));
        ++cyc;
        set(7, 0xEu, mul(0xEu, n[7], qv())); // 0x1488: the DIV above is not done: the Q before it
        load(8, 0xDu, vi[6], 5);
        ++cyc;
        set(11, 0xFu, ftoi<0u>(n[11]));
        load(12, 0xFu, vi[6], 6);
        ++cyc;
        set(6, 0x2u, add(0x2u, vf0, bcast<2u>(n[31]))); // 0x1498
        vi[6] = i16(vi[6] + 4);
        ++cyc;
        set(3, 0xFu, ftoi<4u>(n[3])); // 0x14A0
        load(5, 0xDu, vi[6], 4);
        ++cyc;
        set(4, 0x1u, _mm_min_ps(n[16], iN(vu)));
        sqi(7, vi[5]);
        ++cyc;
        set(8, 0x2u, add(0x2u, vf0, bcast<3u>(vf0))); // 0x14B0
        sqi(11, vi[5]);
        ++cyc;
        set(4, 0xEu, madd(0xEu, n[6], qv())); // 0x14B8 | IBEQ vi06, vi10, 0x1510
        const bool last = static_cast<int16_t>(vi[6]) == static_cast<int16_t>(vi[10]);
        ++cyc;
        set(15, 0x1u, madd(0x1u, n[5], bcast<2u>(n[23]))); // 0x14C0, the delay slot
        sqi(3, vi[5]);
        ++cyc;
        if (last)
            break;
        // 0x14C8: the vertex in vf04/vf08/vf12 out, the next in vf03.
        set(4, 0x1u, _mm_max_ps(n[4], n[2])); // MAX.w | DIV Q, vf00.w, vf05.w
        divide(laneF<3u>(vf0), laneF<3u>(r[5]));
        ++cyc;
        set(8, 0xEu, mul(0xEu, n[8], qv())); // 0x14D0
        load(7, 0xDu, vi[6], 5);
        ++cyc;
        set(12, 0xFu, ftoi<0u>(n[12]));
        load(11, 0xFu, vi[6], 6);
        ++cyc;
        set(5, 0x2u, add(0x2u, vf0, bcast<2u>(n[31]))); // 0x14E0
        vi[6] = i16(vi[6] + 4);
        ++cyc;
        set(4, 0xFu, ftoi<4u>(n[4])); // 0x14E8
        load(6, 0xDu, vi[6], 4);
        ++cyc;
        set(3, 0x1u, _mm_min_ps(n[15], iN(vu)));
        sqi(8, vi[5]);
        ++cyc;
        set(7, 0x2u, add(0x2u, vf0, bcast<3u>(vf0))); // 0x14F8
        sqi(12, vi[5]);
        ++cyc;
        set(3, 0xEu, madd(0xEu, n[5], qv())); // 0x1500 | IBNE vi06, vi10, 0x1480
        const bool more = static_cast<int16_t>(vi[6]) != static_cast<int16_t>(vi[10]);
        ++cyc;
        set(16, 0x1u, madd(0x1u, n[6], bcast<2u>(n[23]))); // 0x1508, the delay slot
        sqi(4, vi[5]);
        ++cyc;
        if (!more)
            break;
    }
    // 0x1510: B 0x2A98 with XGKICK vi13 in its delay slot.
    ++cyc;
    {
        uint64_t ready = cyc;
        xgkickStall(vu, ctx, cyc, ready, std::numeric_limits<uint64_t>::max() / 4u);
        xgkickStart(vu, ctx, cyc, vi[13]);
    }
    ++cyc;
    leave(at1300(0x2A98u));
    return StepResult::Continue;
    };
    return leanClip() ? body(std::true_type{}) : body(std::false_type{});
}

// Tales of the Abyss character renderer (images 89c8..., 6351...): the strip stage's transform, clip and cull pre-pass,
// 0x1FF8-0x2200, entered after the previous batch's XGKICK. The vertices from vi01 up to vi10, four qwords each, two a
// loop (vi04 += 8 up to vi11 = vi01 + ((vi10 - vi01 + 4) & 0x7FF8)): each position is transformed by vf24 (vf31 with
// z = w) and vf28-vf30 (z = w for the pass, cleared after it), stored where it was read and judged by CLIPw (vf25 the
// clip scale); FCGET folds the clip flags into vi02 (all out: culled) and vi03 (any out: clipped). The normal of each
// triangle (vf21, OPMULA/OPMSUB of the last two positions) dotted with the vertex (vf19.z/vf20.z) gives the cull flag
// from its MAC sign (FMAND), stored in the w of the vertex's second qword. Then 0x3958 (culled), 0x2320 (clipped) or
// 0x2208 (the strip output). 38 pairs before the loop, 23 a loop, 3 or 5 after it; no register is read within its
// latency of its write, so no pair stalls. The MAC/status flags are kept: the sticky bits of every FMAC, the MAC of
// the two MADDy.z the FMANDs read, and the last ones the flag pipeline has passed at the exit or still holds.
template <>
VU1InterpreterAccess::StepResult VU1InterpreterAccess::fastBlock<kCharPrepassKey, 0u>(VU1Interpreter &vu, Vu1FastCtx &ctx)
{
    static RoutineCounters counters{"character pre-pass"};
    if (vu.m_state.pc != 0x1FF8u || (enabledEntries() & 4096u) == 0u)
        return StepResult::Fallback;
    uint8_t *const mem = ctx.mem;
    int32_t vi[16];
    for (uint32_t i = 0; i < 16u; ++i)
        vi[i] = vu.m_state.vi[i];
    uint64_t cyc = ctx.cycle;
    // The loop's end as the code computes it (0x2040-0x2060), at least one loop and the batch within VU memory, every
    // pair within the cycle budget, the registers the routine reads before it writes them ready (the compiled code
    // would stall on them) and no DIV in flight (commitFlags below would fold it early): else the compiled code.
    const int32_t span = i16(i16(vi[10] - vi[1]) + 4) & 0x7FF8;
    const int32_t loops = span / 8 - 1;
    bool ready = loops >= 1 && span <= 0x400 && cyc + 38u + 23u * static_cast<uint64_t>(loops) + 5u <= ctx.budget &&
                 !(vu.m_fdiv.valid && vu.m_fdiv.readyCycle > cyc);
    for (const uint32_t reg : {28u, 29u, 30u, 31u})
        for (uint32_t lane = 0; lane < 4u; ++lane)
            ready = ready && vu.m_vfReady[reg][lane] <= cyc;
    for (const uint32_t reg : {1u, 10u, 13u, 14u})
        ready = ready && vu.m_viReady[reg] <= cyc;
    if (!ready)
    {
        countRoutine(counters, false);
        return StepResult::Fallback;
    }
    countRoutine(counters, true);

    __m128 r[33], n[33];
    for (uint32_t i = 0; i < 32u; ++i)
    {
        r[i] = _mm_loadu_ps(vu.m_state.vf[i]);
        n[i] = _mm_load_ps(ctx.norm[i]);
    }
    r[32] = _mm_loadu_ps(vu.m_state.acc);
    n[32] = _mm_load_ps(ctx.norm[32]);
    constexpr uint32_t ACC = 32u;
    const __m128 vf0 = kVf0();
    const auto set = [&](uint32_t reg, uint32_t dest, __m128 value) TOA_INLINE_LAMBDA
    {
        r[reg] = blendDest(r[reg], value, dest);
        n[reg] = blendDest(n[reg], value, dest);
    };
    const auto load = [&](uint32_t reg, uint32_t dest, int32_t at, int32_t imm) TOA_INLINE_LAMBDA
    {
        const __m128 raw = ldq(mem, qaddr(at, imm));
        r[reg] = blendDest(r[reg], raw, dest);
        n[reg] = blendDest(n[reg], vnorm(raw), dest);
    };
    const auto store = [&](uint32_t reg, uint32_t dest, int32_t at, int32_t imm) TOA_INLINE_LAMBDA
    { stq(vu, ctx, cyc, qaddr(at, imm), r[reg], dest); };
    const auto move = [&](uint32_t to, uint32_t from) TOA_INLINE_LAMBDA // MOVE.xyzw
    {
        r[to] = r[from];
        n[to] = n[from];
    };
    const auto mr32x = [&](uint32_t to, uint32_t from) TOA_INLINE_LAMBDA // MR32.x
    {
        const __m128 raw = r[from], norm = n[from];
        r[to] = blendDest(r[to], _mm_shuffle_ps(raw, raw, _MM_SHUFFLE(0, 3, 2, 1)), 0x8u);
        n[to] = blendDest(n[to], _mm_shuffle_ps(norm, norm, _MM_SHUFFLE(0, 3, 2, 1)), 0x8u);
    };

    commitFlags(vu, ctx, std::numeric_limits<uint64_t>::max() / 2u);
    uint32_t status = vu.m_state.status;
    // The FMAC flags as vu1_recomp's fast segments keep them (fmacV): the sticky zero/sign bits of every FMAC in two
    // vectors, the exact path's flags in a scalar; the full MAC/status of the FMACs that are read (FMAND) or end the
    // routine (the loop's last MUL.xyw, the three SUB.z after it).
    struct FlagRecord
    {
        uint64_t cycle;
        uint32_t mac;
        uint32_t status;
        uint32_t extra;
    } cull{}, last{}, clear[3]{};
    __m128 accZero = _mm_setzero_ps(), accSign = _mm_setzero_ps();
    uint32_t accScalar = 0u;
    const auto hold = [&](FlagRecord &record, const FmacFlags &flags) TOA_INLINE_LAMBDA
    { record = {cyc, flags.mac, flags.status, flags.extra}; };
    const auto add = [&](uint32_t dest, __m128 s, __m128 t) TOA_INLINE_LAMBDA
    {
        __m128 unused;
        return fmacV<FK::Add>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused, accZero, accSign, accScalar);
    };
    const auto mul = [&](uint32_t dest, __m128 s, __m128 t) TOA_INLINE_LAMBDA
    {
        __m128 unused;
        return fmacV<FK::Mul>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused, accZero, accSign, accScalar);
    };
    const auto madd = [&](uint32_t dest, __m128 s, __m128 t) TOA_INLINE_LAMBDA
    {
        __m128 unused;
        return fmacV<FK::Madd>(vu, ctx, cyc, dest, s, t, n[ACC], unused, accZero, accSign, accScalar);
    };
    const auto opmula = [&](__m128 s, __m128 t) TOA_INLINE_LAMBDA // OPMULA.xyz
    {
        __m128 unused;
        return fmacV<FK::Opmula>(vu, ctx, cyc, 0xEu, s, t, _mm_setzero_ps(), unused, accZero, accSign, accScalar);
    };
    const auto opmsub = [&](__m128 s, __m128 t) TOA_INLINE_LAMBDA // OPMSUB.xyz
    {
        __m128 unused;
        return fmacV<FK::Opmsub>(vu, ctx, cyc, 0xEu, s, t, n[ACC], unused, accZero, accSign, accScalar);
    };
    // The MADDy.z whose MAC an FMAND reads 4 pairs later (the FMACs between are not through the pipeline yet).
    const auto maddCull = [&](__m128 s, __m128 t) TOA_INLINE_LAMBDA
    {
        __m128 unused;
        FmacFlags flags;
        const __m128 value = fmacF<FK::Madd>(vu, ctx, cyc, 0x2u, s, t, n[ACC], unused, flags);
        hold(cull, flags);
        accScalar |= flags.status | flags.extra;
        return value;
    };
    const auto fmand = [&]() TOA_INLINE_LAMBDA // FMAND vi01, vi05
    { return i16(static_cast<int32_t>(cull.mac & static_cast<uint32_t>(static_cast<uint16_t>(vi[5])))); };
    // CLIP shifts into the working flags at once; FCGET reads the visible ones, which follow 4 cycles later.
    uint32_t working = vu.m_workingClip;
    uint32_t visible = vu.m_state.clip;
    struct PendingClip
    {
        uint64_t ready;
        uint32_t value;
    } clips[4];
    uint32_t clipHead = 0u, clipTail = 0u;
    const auto clip = [&](uint32_t reg) TOA_INLINE_LAMBDA // CLIPw.xyz vfNN.xyz, vfNN.w
    {
        working = ((working << 6) | clipBits(r[reg], r[reg])) & 0xFFFFFFu;
        clips[clipTail++ & 3u] = {cyc + VU1Interpreter::kFmacLatency, working};
    };
    const auto fcget = [&]() TOA_INLINE_LAMBDA
    {
        while (clipHead != clipTail && clips[clipHead & 3u].ready <= cyc)
            visible = clips[clipHead++ & 3u].value;
        return static_cast<int32_t>(static_cast<int16_t>(visible & 0x0FFFu));
    };

    // 0x1FF8-0x2120: vf24 = (vf31.xy, vf31.w, vf31.w), vf28-vf30 z = w, vf25 the clip scale (vf26.y, vf27.yz, 1),
    // vf22 = 1; the first two positions transformed (vf03/vf04), stored with a cull flag of 0, clip-judged; the next two
    // (vf05/vf06) transformed, the first's CLIP values and the normal vf21 of vf04/vf05.
    load(3, 0xEu, vi[1], 0); // 0x1FF8
    ++cyc;
    set(24, 0xDu, add(0xDu, n[31], bcast<0u>(vf0))); // 0x2000
    load(26, 0xFu, 0, 1021);
    ++cyc;
    set(24, 0x2u, add(0x2u, vf0, bcast<3u>(n[31])));
    load(27, 0xFu, 0, 1022);
    ++cyc;
    set(25, 0x1u, mul(0x1u, vf0, bcast<3u>(vf0))); // 0x2010
    vi[4] = i16(vi[1] + 8);
    ++cyc;
    set(28, 0x2u, add(0x2u, vf0, bcast<3u>(n[28])));
    load(4, 0xEu, vi[1], 4);
    ++cyc;
    set(29, 0x2u, add(0x2u, vf0, bcast<3u>(n[29]))); // 0x2020
    mr32x(25, 26);
    ++cyc;
    set(30, 0x2u, add(0x2u, vf0, bcast<3u>(n[30])));
    mr32x(27, 27);
    ++cyc;
    set(25, 0x6u, add(0x6u, vf0, n[27])); // 0x2030
    load(1, 0x7u, 0, 1018);
    ++cyc;
    set(26, 0x8u, add(0x8u, vf0, bcast<1u>(n[26])));
    load(23, 0x3u, 0, 1014);
    ++cyc;
    set(ACC, 0xFu, mul(0xFu, n[24], bcast<3u>(vf0))); // 0x2040
    vi[5] = 0x7FF8;
    ++cyc;
    set(ACC, 0xFu, madd(0xFu, n[28], bcast<0u>(n[3])));
    vi[11] = i16(vi[10] - vi[1]);
    ++cyc;
    set(ACC, 0xFu, madd(0xFu, n[29], bcast<1u>(n[3]))); // 0x2050
    vi[11] = i16(vi[11] + 4);
    ++cyc;
    set(3, 0xFu, madd(0xFu, n[30], bcast<2u>(n[3])));
    vi[11] = i16(vi[11] & vi[5]);
    ++cyc;
    set(ACC, 0xFu, mul(0xFu, n[24], bcast<3u>(vf0))); // 0x2060
    vi[11] = i16(vi[11] + vi[1]);
    ++cyc;
    set(ACC, 0xFu, madd(0xFu, n[28], bcast<0u>(n[4])));
    store(1, 0x7u, vi[13], 0);
    ++cyc;
    set(ACC, 0xFu, madd(0xFu, n[29], bcast<1u>(n[4]))); // 0x2070
    store(1, 0x7u, vi[14], 0);
    ++cyc;
    set(4, 0xFu, madd(0xFu, n[30], bcast<2u>(n[4]))); // 0x2078 | LOI 255
    vu.m_state.i = std::bit_cast<float>(0x437F0000u);
    ++cyc;
    set(ACC, 0x2u, add(0x2u, vf0, n[26])); // 0x2080
    stw(vu, ctx, cyc, qaddr(vi[1], 1), 0, 0x1u);
    ++cyc;
    set(15, 0x2u, madd(0x2u, n[25], bcast<3u>(n[3])));
    stw(vu, ctx, cyc, qaddr(vi[1], 5), 0, 0x1u);
    ++cyc;
    set(15, 0xDu, mul(0xDu, n[3], n[25])); // 0x2090
    store(3, 0xFu, vi[1], 0);
    ++cyc;
    set(16, 0x2u, madd(0x2u, n[25], bcast<3u>(n[4])));
    store(4, 0xFu, vi[1], 4);
    ++cyc;
    set(16, 0xDu, mul(0xDu, n[4], n[25])); // 0x20A0
    load(7, 0xEu, vi[4], 0);
    ++cyc;
    set(22, 0xEu, add(0xEu, vf0, bcast<3u>(vf0)));
    load(8, 0xEu, vi[4], 4);
    ++cyc;
    clip(15); // 0x20B0 | ILW.z vi07, 1023(vi00)
    vi[7] = i16(static_cast<int32_t>(ldw(mem, qaddr(0, 1023) + 8u) & 0xFFFFu));
    ++cyc;
    set(ACC, 0xFu, mul(0xFu, n[24], bcast<3u>(vf0)));
    vi[3] = 0;
    ++cyc;
    set(ACC, 0xFu, madd(0xFu, n[28], bcast<0u>(n[7]))); // 0x20C0
    vi[2] = 0x3F;
    ++cyc;
    set(ACC, 0xFu, madd(0xFu, n[29], bcast<1u>(n[7])));
    vi[6] = 0x3F;
    ++cyc;
    set(5, 0xFu, madd(0xFu, n[30], bcast<2u>(n[7]))); // 0x20D0
    vi[5] = 0x7FE0;
    ++cyc;
    set(ACC, 0xFu, mul(0xFu, n[24], bcast<3u>(vf0)));
    vi[8] = i16(vi[5] + 0x20);
    ++cyc;
    set(ACC, 0xFu, madd(0xFu, n[28], bcast<0u>(n[8]))); // 0x20E0
    vi[7] = i16(vi[7] + vi[5]);
    ++cyc;
    set(ACC, 0xFu, madd(0xFu, n[29], bcast<1u>(n[8])));
    vi[7] = i16(vi[7] | vi[5]);
    ++cyc;
    clip(16); // 0x20F0
    vi[5] = 0x20;
    ++cyc;
    set(6, 0xFu, madd(0xFu, n[30], bcast<2u>(n[8]))); // 0x20F8 | FCGET vi01
    vi[1] = fcget();
    ++cyc;
    set(ACC, 0xEu, opmula(n[5], n[4])); // 0x2100
    vi[2] = i16(vi[2] & vi[1]);
    ++cyc;
    set(21, 0xEu, opmsub(n[4], n[5]));
    vi[3] = i16(vi[3] | vi[1]);
    ++cyc;
    set(ACC, 0x2u, add(0x2u, vf0, n[26])); // 0x2110 | FCGET vi01
    vi[1] = fcget();
    ++cyc;
    set(15, 0x2u, madd(0x2u, n[25], bcast<3u>(n[5])));
    vi[2] = i16(vi[2] & vi[1]);
    ++cyc;
    set(15, 0xDu, mul(0xDu, n[5], n[25])); // 0x2120
    vi[3] = i16(vi[3] | vi[1]);
    ++cyc;

    // 0x2128-0x21D8: two vertices a loop. vf05/vf06 (transformed the loop before) are stored and become vf03/vf04;
    // vf19.z/vf20.z = the normal vf21 dotted with vf03/vf06, whose sign the FMANDs turn into the two cull flags; the
    // next two positions are transformed into vf05/vf06, clip-judged one loop on, and give the next normal.
    bool more = true;
    while (more)
    {
        const bool finalLoop = i16(vi[4] + 8) == static_cast<int16_t>(vi[11]);
        set(19, 0xEu, mul(0xEu, n[21], n[3])); // 0x2128
        store(5, 0xFu, vi[4], 0);
        ++cyc;
        set(16, 0x2u, madd(0x2u, n[25], bcast<3u>(n[6])));
        store(6, 0xFu, vi[4], 4);
        ++cyc;
        set(20, 0xEu, mul(0xEu, n[21], n[6])); // 0x2138
        move(3, 5);
        ++cyc;
        clip(15);
        move(4, 6);
        ++cyc;
        set(16, 0xDu, mul(0xDu, n[6], n[25])); // 0x2148
        load(7, 0xEu, vi[4], 8);
        ++cyc;
        set(ACC, 0x2u, add(0x2u, n[19], bcast<0u>(n[19])));
        load(8, 0xEu, vi[4], 12);
        ++cyc;
        set(19, 0x2u, maddCull(n[22], bcast<1u>(n[19]))); // 0x2158
        vi[4] = i16(vi[4] + 8);
        ++cyc;
        set(ACC, 0xFu, mul(0xFu, n[24], bcast<3u>(vf0))); // 0x2160 | FCGET vi01
        vi[1] = fcget();
        ++cyc;
        set(ACC, 0xFu, madd(0xFu, n[28], bcast<0u>(n[7])));
        vi[2] = i16(vi[2] & vi[1]);
        ++cyc;
        set(ACC, 0xFu, madd(0xFu, n[29], bcast<1u>(n[7]))); // 0x2170
        vi[3] = i16(vi[3] | vi[1]);
        ++cyc;
        clip(16); // 0x2178 | FMAND vi01, vi05: the MAC of 0x2158
        vi[1] = fmand();
        ++cyc;
        set(5, 0xFu, madd(0xFu, n[30], bcast<2u>(n[7]))); // 0x2180
        vi[1] = i16(vi[7] + vi[1]);
        ++cyc;
        set(ACC, 0x2u, add(0x2u, n[20], bcast<0u>(n[20])));
        vi[1] = i16(vi[1] & vi[8]);
        ++cyc;
        set(20, 0x2u, maddCull(n[22], bcast<1u>(n[20]))); // 0x2190
        stw(vu, ctx, cyc, qaddr(vi[4], -7), vi[1], 0x1u);
        ++cyc;
        set(ACC, 0xFu, mul(0xFu, n[24], bcast<3u>(vf0))); // 0x2198 | FCGET vi01
        vi[1] = fcget();
        ++cyc;
        set(ACC, 0xFu, madd(0xFu, n[28], bcast<0u>(n[8])));
        vi[2] = i16(vi[2] & vi[1]);
        ++cyc;
        set(ACC, 0xFu, madd(0xFu, n[29], bcast<1u>(n[8]))); // 0x21A8
        vi[3] = i16(vi[3] | vi[1]);
        ++cyc;
        set(6, 0xFu, madd(0xFu, n[30], bcast<2u>(n[8]))); // 0x21B0 | FMAND vi01, vi05: the MAC of 0x2190
        vi[1] = fmand();
        ++cyc;
        set(ACC, 0xEu, opmula(n[5], n[4])); // 0x21B8
        vi[1] = i16(vi[7] + vi[1]);
        ++cyc;
        set(21, 0xEu, opmsub(n[4], n[5]));
        vi[1] = i16(vi[1] + vi[8]);
        ++cyc;
        set(ACC, 0x2u, add(0x2u, vf0, n[26])); // 0x21C8
        vi[1] = i16(vi[1] & vi[8]);
        ++cyc;
        set(15, 0x2u, madd(0x2u, n[25], bcast<3u>(n[5]))); // 0x21D0 | IBNE vi04, vi11, 0x2128
        more = static_cast<int16_t>(vi[4]) != static_cast<int16_t>(vi[11]);
        ++cyc;
        if (finalLoop) // 0x21D8, the delay slot: the last pass keeps the MUL's flags
        {
            __m128 unused;
            FmacFlags flags;
            set(15, 0xDu, fmacF<FK::Mul>(vu, ctx, cyc, 0xDu, n[5], n[25], _mm_setzero_ps(), unused, flags));
            hold(last, flags);
            accScalar |= flags.status | flags.extra;
        }
        else
            set(15, 0xDu, mul(0xDu, n[5], n[25]));
        stw(vu, ctx, cyc, qaddr(vi[4], -3), vi[1], 0x1u);
        ++cyc;
    }

    // 0x21E0-0x2200: vf28-vf30 z cleared (their flags are the routine's last), vi03 masked to the clip bits; culled
    // (vi02 != 0) goes to 0x3958, else XTOP vi06, then clipped (vi03 != 0) to 0x2320 with vi07 = vi14 + 1, else 0x2208.
    const auto sub = [&](uint32_t reg, FlagRecord &record) TOA_INLINE_LAMBDA // SUB.z vfNN.z, vfNN.z, vfNN.z
    {
        __m128 unused;
        FmacFlags flags;
        set(reg, 0x2u, fmacF<FK::Sub>(vu, ctx, cyc, 0x2u, n[reg], n[reg], _mm_setzero_ps(), unused, flags));
        hold(record, flags);
    };
    sub(28, clear[0]); // 0x21E0
    vi[3] = i16(vi[3] & vi[6]);
    ++cyc;
    sub(29, clear[1]); // 0x21E8 | IBNE vi02, vi00, 0x3958
    const bool culled = vi[2] != 0;
    ++cyc;
    sub(30, clear[2]); // 0x21F0, the delay slot: XTOP vi06
    vi[6] = static_cast<int16_t>(vu.m_state.top & 0x3FFu);
    ++cyc;
    uint32_t exitPc = 0x3958u;
    if (!culled)
    {
        const bool clipped = vi[3] != 0; // 0x21F8 IBNE vi03, vi00, 0x2320
        ++cyc;
        vi[7] = i16(vi[14] + 1); // 0x2200, the delay slot
        ++cyc;
        exitPc = clipped ? 0x2320u : 0x2208u;
    }

    for (uint32_t i = 1; i < 32u; ++i)
    {
        _mm_storeu_ps(vu.m_state.vf[i], r[i]);
        _mm_store_ps(ctx.norm[i], n[i]);
    }
    _mm_storeu_ps(vu.m_state.acc, r[ACC]);
    _mm_store_ps(ctx.norm[ACC], n[ACC]);
    for (uint32_t i = 1; i < 16u; ++i)
        vu.m_state.vi[i] = vi[i];
    // MAC and status as the last FMAC the pipeline has passed leaves them, with the sticky bits of every one it has
    // passed; the SUB.z still in it go to the compiled code's FIFO, as its own FMACs would.
    {
        const auto nibbles = [](uint32_t mac)
        {
            return ((mac & 0x000Fu) != 0u ? 1u : 0u) | ((mac & 0x00F0u) != 0u ? 2u : 0u) | ((mac & 0x0F00u) != 0u ? 4u : 0u) |
                   ((mac & 0xF000u) != 0u ? 8u : 0u);
        };
        uint32_t mac = last.mac;
        uint32_t folded = 0u;
        for (; folded < 3u && clear[folded].cycle + VU1Interpreter::kFmacLatency <= cyc; ++folded)
        {
            mac = clear[folded].mac;
            accScalar |= clear[folded].status | clear[folded].extra;
        }
        vu.m_state.mac = mac;
        status = (status & 0xFF0u) | nibbles(mac) | ((stickyOf(accZero, accSign) | accScalar) << 6);
        for (uint32_t i = folded; i < 3u; ++i)
            pushFmacFlags(vu, ctx, clear[i].cycle, clear[i].mac, clear[i].status, clear[i].extra);
    }
    vu.m_state.status = status;
    fcget(); // what is due by now
    vu.m_workingClip = working;
    vu.m_state.clip = visible;
    for (; clipHead != clipTail; ++clipHead) // still on its way: the compiled code's clip record
    {
        Vu1FlagRecord &record = clipPush(vu, ctx, clips[clipHead & 3u].ready - VU1Interpreter::kFmacLatency);
        record.clip = clips[clipHead & 3u].value;
        record.writes = Vu1FlagRecord::kClip;
    }
    for (uint32_t reg = 0; reg < 32u; ++reg)
        for (uint32_t lane = 0; lane < 4u; ++lane)
            vu.m_vfReady[reg][lane] = std::min<uint64_t>(vu.m_vfReady[reg][lane], cyc);
    for (uint32_t i = 0; i < 3u; ++i) // the SUB.z results, 4 cycles after their issue
        vu.m_vfReady[28u + i][2] = clear[i].cycle + VU1Interpreter::kFmacLatency;
    for (uint32_t reg = 0; reg < 16u; ++reg)
        vu.m_viReady[reg] = std::min<uint64_t>(vu.m_viReady[reg], cyc);
    for (uint32_t lane = 0; lane < 4u; ++lane)
        vu.m_accReady[lane] = std::min<uint64_t>(vu.m_accReady[lane], cyc);
    vu.m_viBranchBackupValid = false;
    ctx.cycle = cyc;
    vu.m_state.pc = exitPc;
    return StepResult::Continue;
}

// Tales of the Abyss skinned renderers (images 7c83..., 8d50...): 0x0268-0x0350, one vertex a loop of 30 pairs with the
// next vertex's loads interleaved. The four bone matrices whose rows 696-699 vi05, vi09, vi06 and vi07 index, blended by
// the vertex's weights (vf18), make vf20-vf23, which transform its position (vf13) and normal (vf16); position, vf14,
// vf15 (ITOF0) and normal go out four qwords a vertex (vi08) in place of the five it came in (vi03), up to vi10. Then
// 0x0358/0x0360 (vf25 = 1, vi05 = 2) and on to 0x0510. No register is read within its latency of its write (4 pairs,
// ACC 1) and the loop has no stall, so the pairs run in order, 30 cycles a vertex.
template <>
VU1InterpreterAccess::StepResult VU1InterpreterAccess::fastBlock<kSkinKey, 0u>(VU1Interpreter &vu, Vu1FastCtx &ctx)
{
    if (vu.m_state.pc != 0x0268u || (enabledEntries() & 256u) == 0u)
        return StepResult::Fallback;
    int32_t vi[16];
    for (uint32_t i = 0; i < 16u; ++i)
        vi[i] = vu.m_state.vi[i];
    // Whole vertices up to vi10, and the loop's first reads ready when they come (the set-up's last loads land then);
    // anything else is left to the compiled code.
    if (vi[8] >= vi[10] || ((vi[10] - vi[8]) & 3) != 0 || vi[10] - vi[8] > 0x400)
        return StepResult::Fallback;
    uint64_t cyc = ctx.cycle;
    // (register, the pair that first reads it before the loop writes it)
    static constexpr std::pair<uint32_t, uint32_t> kFirstReads[] = {{24u, 0u}, {18u, 0u}, {25u, 1u},  {26u, 2u}, {27u, 3u},
                                                                    {13u, 17u}, {16u, 20u}, {14u, 24u}, {15u, 25u}};
    for (const auto &[reg, pair] : kFirstReads)
        for (uint32_t lane = 0; lane < 4u; ++lane)
            if (vu.m_vfReady[reg][lane] > cyc + pair)
                return StepResult::Fallback;
    for (const uint32_t reg : {3u, 5u, 6u, 7u, 8u, 9u, 10u})
        if (vu.m_viReady[reg] > cyc)
            return StepResult::Fallback;

    uint8_t *const mem = ctx.mem;
    // ADD, SUB, MUL and the safe MADD/MSUBs as plain SSE operations where PS2X_VU1_NATIVE_LEAN allows it
    // (src/vu1_lean_fmac.h, as fastBlock<kStripClipKey, 0u>): the routine drops their flags, and its operands are
    // normalized (n[]). The body keeps its indentation.
    const auto body = [&](auto leanTag) -> StepResult
    {
    constexpr bool kLean = decltype(leanTag)::value;
    __m128 r[33], n[33];
    for (uint32_t i = 0; i < 32u; ++i)
    {
        r[i] = _mm_loadu_ps(vu.m_state.vf[i]);
        n[i] = _mm_load_ps(ctx.norm[i]);
    }
    r[32] = _mm_loadu_ps(vu.m_state.acc);
    n[32] = _mm_load_ps(ctx.norm[32]);
    constexpr uint32_t ACC = 32u;
    const __m128 vf0 = kVf0();
    const auto set = [&](uint32_t reg, uint32_t dest, __m128 value) TOA_INLINE_LAMBDA
    {
        r[reg] = blendDest(r[reg], value, dest);
        n[reg] = blendDest(n[reg], value, dest);
    };
    const auto load = [&](uint32_t reg, int32_t base, int32_t imm) TOA_INLINE_LAMBDA { { const __m128 raw = ldq(mem, qaddr(base, imm)); r[reg] = raw; n[reg] = vnorm(raw); } };
    const auto lqi = [&](uint32_t reg, int32_t &base) TOA_INLINE_LAMBDA
    {
        { const __m128 raw = ldq(mem, qaddr(base, 0)); r[reg] = raw; n[reg] = vnorm(raw); }
        base = i16(base + 1);
    };
    const auto sqi = [&](uint32_t reg, int32_t &base) TOA_INLINE_LAMBDA
    {
        stq(vu, ctx, cyc, qaddr(base, 0), r[reg], 0xFu);
        base = i16(base + 1);
    };
    const auto ilw = [&](uint32_t lane) TOA_INLINE_LAMBDA
    { return i16(static_cast<int32_t>(ldw(mem, qaddr(vi[3], 0) + lane * 4u) & 0xFFFFu)); };
    const auto add = [&](uint32_t dest, __m128 s, __m128 t) TOA_INLINE_LAMBDA
    {
        if constexpr (kLean)
            return vu1_lean::add(s, t);
        else
        {
            __m128 unused;
            FmacFlags flags;
            return fmacF<FK::Add>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused, flags);
        }
    };
    const auto mul = [&](uint32_t dest, __m128 s, __m128 t) TOA_INLINE_LAMBDA
    {
        if constexpr (kLean)
            return vu1_lean::mul(s, t);
        else
        {
            __m128 unused;
            FmacFlags flags;
            return fmacF<FK::Mul>(vu, ctx, cyc, dest, s, t, _mm_setzero_ps(), unused, flags);
        }
    };
    bool safeBlend = false;
    const auto madd = [&](uint32_t dest, __m128 s, __m128 t) TOA_INLINE_LAMBDA
    {
        if constexpr (kLean)
        {
            __m128 value;
            if (vu1_lean::productSum<false>(s, t, n[ACC], kRev4[dest], value))
                return value;
            safeBlend = false;
        }
        __m128 unused;
        FmacFlags flags;
        return fmacF<FK::Madd>(vu, ctx, cyc, dest, s, t, n[ACC], unused, flags);
    };
    // One row of the blended matrix: ACC = row a * weight x + b * y + c * z, then dest = ACC + d * w (0x0268-0x0280 and
    // the like); each pair's load of the next row (lower) lands after the row's read (upper), as in the pair.
    const auto blendRow = [&](uint32_t dest, int32_t row) TOA_INLINE_LAMBDA
    {
        set(ACC, 0xFu, mul(0xFu, n[24], bcast<0u>(n[18])));
        load(24, vi[5], row);
        set(ACC, 0xFu, madd(0xFu, n[25], bcast<1u>(n[18])));
        load(25, vi[9], row);
        set(ACC, 0xFu, madd(0xFu, n[26], bcast<2u>(n[18])));
        load(26, vi[6], row);
        set(dest, 0xFu, madd(0xFu, n[27], bcast<3u>(n[18])));
    };

    // A vertex is 30 cycles: the routine takes one only while it ends within the run's cycle budget; the compiled code
    // goes on from the loop's top (and stops at the budget's pair) otherwise.
    constexpr uint64_t kVertexCycles = 30u;
    if (cyc + kVertexCycles > ctx.budget)
        return StepResult::Fallback;
    commitFlags(vu, ctx, std::numeric_limits<uint64_t>::max() / 2u);
    const int32_t total = (vi[10] - vi[8]) / 4; // whole vertices up to vi10 (checked above): 1 to 256
    uint32_t vertices = 0u;
    const bool reuse = kLean && skinReuse();
    const auto sameWeights = [](__m128 a, __m128 b) TOA_INLINE_LAMBDA
    {
        const __m128i equal = _mm_cmpeq_epi32(_mm_castps_si128(a), _mm_castps_si128(b));
        return _mm_movemask_ps(_mm_castsi128_ps(equal)) == 15;
    };
    constexpr uint32_t kRing = kFastMemSize / 16u - 1u; // qword addresses wrap as qaddr's
    const auto disjoint = [](uint32_t a, uint32_t aCount, uint32_t b, uint32_t bCount) TOA_INLINE_LAMBDA
    { return ((b - a) & kRing) >= aCount && ((a - b) & kRing) >= bCount; };
    uint32_t reused = 0u;
    const Avx2Mode avx2Mode = kLean ? nativeAvx2() : Avx2Mode::Off;
    const bool scalarReuse = reuse && avx2Mode == Avx2Mode::Off;
    bool scalarHit = false;
    const auto scalarVertex = [&]() TOA_INLINE_LAMBDA
    {
        const __m128 rawWeights = r[18];
        safeBlend = true;
        if (scalarHit)
        {
            ++reused;
            lqi(4, vi[3]);
            lqi(5, vi[3]);
            lqi(6, vi[3]);
            lqi(27, vi[3]);
        }
        else
        {
            blendRow(20u, 696); // 0x0268-0x0280 | the rows 696 of the next blend
            load(27, vi[7], 696);
            blendRow(21u, 697); // 0x0288-0x02A0
            load(27, vi[7], 697);
            blendRow(22u, 698); // 0x02A8-0x02C0
            load(27, vi[7], 698);
            set(ACC, 0xFu, mul(0xFu, n[24], bcast<0u>(n[18]))); // 0x02C8 MULAx ACC, vf24, vf18x | LQI vf04, (vi03++)
            lqi(4, vi[3]);
            set(ACC, 0xFu, madd(0xFu, n[25], bcast<1u>(n[18]))); // 0x02D0 MADDAy | LQI vf05
            lqi(5, vi[3]);
            set(ACC, 0xFu, madd(0xFu, n[26], bcast<2u>(n[18]))); // 0x02D8 MADDAz | LQI vf06
            lqi(6, vi[3]);
            set(23, 0xFu, madd(0xFu, n[27], bcast<3u>(n[18]))); // 0x02E0 MADDw vf23 | LQI vf27
            lqi(27, vi[3]);
        }
        const bool keep = scalarReuse && vertices != 0u && safeBlend;
        set(ACC, 0xFu, mul(0xFu, n[20], bcast<3u>(vf0))); // 0x02E8 MULAw ACC, vf20, vf00w | ILW.x vi05, 0(vi03)
        vi[5] = ilw(0u);
        set(ACC, 0xFu, madd(0xFu, n[21], bcast<0u>(n[13]))); // 0x02F0 MADDAx ACC, vf21, vf13x | ILW.y vi09
        vi[9] = ilw(1u);
        set(ACC, 0xFu, madd(0xFu, n[22], bcast<1u>(n[13]))); // 0x02F8 MADDAy ACC, vf22, vf13y | ILW.z vi06
        vi[6] = ilw(2u);
        set(13, 0xFu, madd(0xFu, n[23], bcast<2u>(n[13]))); // 0x0300 MADDz vf13, vf23, vf13z | ILW.w vi07
        vi[7] = ilw(3u);
        set(ACC, 0xFu, mul(0xFu, n[21], bcast<0u>(n[16]))); // 0x0308 MULAx ACC, vf21, vf16x | LQI vf18, (vi03++)
        lqi(18, vi[3]);
        set(ACC, 0xFu, madd(0xFu, n[22], bcast<1u>(n[16]))); // 0x0310 MADDAy ACC, vf22, vf16y | LQ vf24, 699(vi05)
        load(24, vi[5], 699);
        set(16, 0xFu, madd(0xFu, n[23], bcast<2u>(n[16]))); // 0x0318 MADDz vf16, vf23, vf16z | LQ vf25, 699(vi09)
        load(25, vi[9], 699);
        // The entry rows may be stale. Later, rows 699 start loading before the preceding stores,
        // so exclude both those stores and this pass's stores from the whole palette span of each bone.
        scalarHit = keep && sameWeights(rawWeights, r[18]);
        if (scalarHit)
        {
            for (uint32_t reg : {5u, 9u, 6u, 7u})
                if (!disjoint(static_cast<uint32_t>(vi[8] - 4), 8u, static_cast<uint32_t>(vi[reg] + 696), 4u))
                    scalarHit = false;
        }
        sqi(13, vi[8]); // 0x0320
        sqi(14, vi[8]); // 0x0328
        const __m128 converted = itof<0u>(r[27]); // 0x0330 ITOF0 vf27, vf27 | SQI vf15, (vi08++)
        sqi(15, vi[8]);
        set(27, 0xFu, converted);
        const __m128 position = add(0xFu, n[4], bcast<0u>(vf0)); // 0x0338 ADDx vf13, vf04, vf00x | SQI vf16, (vi08++)
        sqi(16, vi[8]);
        set(13, 0xFu, position);
        set(14, 0xFu, add(0xFu, n[5], bcast<0u>(vf0))); // 0x0340 ADDx vf14, vf05, vf00x | LQ vf26, 699(vi06)
        load(26, vi[6], 699);
        set(15, 0xFu, itof<0u>(r[6])); // 0x0348 ITOF0 vf15, vf06 | IBNE vi08, vi10, 0x0268
        set(16, 0xFu, mul(0xFu, n[27], iN(vu))); // 0x0350 MULi vf16, vf27, I | LQ vf27, 699(vi07)
        load(27, vi[7], 699);
        cyc += kVertexCycles;
        ++vertices;
    };

    // Two vertices per 256-bit operation (PS2X_VU1_NATIVE_AVX2, lean only). The loop's values come from memory
    // alone: a vertex is five stream qwords (position, vf14, vf15 as integers, the normal as integers, the weights
    // with the bone indices in their low 16 bits) and the 16 matrix rows its indices name; the loop's registers only
    // hand them from one pass to the next. So the pair (k, k+1) is computed from the first vertex as the registers
    // hold it and the second from memory, with the lean routine's own operations in both lanes, and the registers
    // are written once at the end as the loop leaves them after that many passes. Left to the SSE loop (one vertex,
    // then again): a pair with an operation outside vu1_lean::productSum's safe range in any lane (fmacF's exact
    // result is wanted there), and a pair whose eight stores overlap a qword read later than the loop reads it
    // before them (the second vertex's rows, the following vertex's stream and rows 699: read ahead here). The
    // stores carry their own pass's cycle, as the loop's (the GIF may be reading a packet).
    struct SkinStore
    {
        uint32_t address;
        float value[4];
    };
    enum class SkinStop { Count, Unsafe, Alias };
    bool nextMatches = false;
    SkinStop skinStop = SkinStop::Count;
    // Takes up to maxPairs pairs; with log the stores go there and not to memory (one pair only: verify).
    const auto avx2Pairs = [&](SkinStore *log, uint32_t maxPairs) TOA_TARGET_AVX2 -> uint32_t
    {
        const auto at = [&](uint32_t qword) TOA_INLINE_LAMBDA TOA_TARGET_AVX2
        { return reinterpret_cast<const float *>(mem + ((qword & kRing) << 4)); };
        const auto pair = [](__m128 low, __m128 high) TOA_INLINE_LAMBDA TOA_TARGET_AVX2
        { return _mm256_insertf128_ps(_mm256_castps128_ps256(low), high, 1); };
        const auto load2 = [&](uint32_t low, uint32_t high) TOA_INLINE_LAMBDA TOA_TARGET_AVX2
        { return pair(_mm_loadu_ps(at(low)), _mm_loadu_ps(at(high))); };
        const auto lower = [](__m256 v) TOA_INLINE_LAMBDA TOA_TARGET_AVX2 { return _mm256_castps256_ps128(v); };
        const auto upper = [](__m256 v) TOA_INLINE_LAMBDA TOA_TARGET_AVX2 { return _mm256_extractf128_ps(v, 1); };
        const auto norm8 = [](__m256 value) TOA_INLINE_LAMBDA TOA_TARGET_AVX2 // vnorm
        {
            const __m256i bits = _mm256_castps_si256(value);
            const __m256i expMask = _mm256_set1_epi32(0x7F800000);
            const __m256i exponent = _mm256_and_si256(bits, expMask);
            const __m256i sign = _mm256_and_si256(bits, _mm256_set1_epi32(static_cast<int>(0x80000000u)));
            const __m256i zero = _mm256_cmpeq_epi32(exponent, _mm256_setzero_si256());
            const __m256i huge = _mm256_cmpeq_epi32(exponent, expMask);
            __m256i result = _mm256_or_si256(_mm256_andnot_si256(zero, bits), _mm256_and_si256(zero, sign));
            result = _mm256_or_si256(_mm256_andnot_si256(huge, result),
                                     _mm256_and_si256(huge, _mm256_or_si256(sign, _mm256_set1_epi32(0x7F7FFFFF))));
            return _mm256_castsi256_ps(result);
        };
        // vu1_lean::productSum<false> on both vertices; safe gathers the lanes that are in its range.
        __m256 safe = _mm256_setzero_ps();
        const auto madd8 = [&](__m256 s, __m256 t, __m256 a) TOA_INLINE_LAMBDA TOA_TARGET_AVX2
        {
            const __m256 product = _mm256_mul_ps(s, t);
            const __m256 value = _mm256_add_ps(a, product);
            const __m256 absMask = _mm256_castsi256_ps(_mm256_set1_epi32(0x7FFFFFFF));
            const __m256 zero = _mm256_setzero_ps();
            const __m256 absValue = _mm256_and_ps(value, absMask);
            const __m256 absProduct = _mm256_and_ps(product, absMask);
            const __m256 productFinite = _mm256_cmp_ps(absProduct, _mm256_set1_ps(std::numeric_limits<float>::max()), _CMP_LT_OS);
            __m256 ok = _mm256_and_ps(_mm256_cmp_ps(absValue, _mm256_set1_ps(4.0f * std::numeric_limits<float>::min()), _CMP_GE_OS),
                                      _mm256_cmp_ps(absValue, _mm256_set1_ps(0.5f * std::numeric_limits<float>::max()), _CMP_LT_OS));
            ok = _mm256_and_ps(ok, _mm256_cmp_ps(absValue, _mm256_mul_ps(absProduct, _mm256_set1_ps(1.0f / 2097152.0f)), _CMP_GT_OS));
            ok = _mm256_and_ps(ok, _mm256_and_ps(_mm256_cmp_ps(absProduct, _mm256_set1_ps(std::numeric_limits<float>::min()), _CMP_GE_OS),
                                                 productFinite));
            ok = _mm256_or_ps(ok, _mm256_or_ps(_mm256_cmp_ps(s, zero, _CMP_EQ_OQ), _mm256_cmp_ps(t, zero, _CMP_EQ_OQ)));
            ok = _mm256_or_ps(ok, _mm256_and_ps(_mm256_cmp_ps(value, zero, _CMP_EQ_OQ),
                                                _mm256_and_ps(_mm256_cmp_ps(absProduct, _mm256_set1_ps(0x1p-78f), _CMP_GE_OS), productFinite)));
            safe = _mm256_and_ps(safe, ok);
            return value;
        };

        // The pair's first vertex, as the registers hold it (later: as read ahead with the pair before).
        __m128 weightsLo = n[18], positionLo = n[13], normalLo = n[16], vf14Lo = r[14], vf15Lo = r[15];
        __m128 rowLo[4] = {n[24], n[25], n[26], n[27]}; // its rows 699
        uint32_t boneLo[4] = {static_cast<uint32_t>(vi[5]), static_cast<uint32_t>(vi[9]), static_cast<uint32_t>(vi[6]),
                              static_cast<uint32_t>(vi[7])};
        __m128 rawStream[4] = {}, rawRow[4] = {}; // for the registers at the end
        // Verify enters once per pair. Carry the preceding pair's matrix and the prefetched key through r.
        __m128 matrix[4] = {r[20], r[21], r[22], r[23]};
        rawStream[3] = r[18];
        __m128 accLast = _mm_setzero_ps();
        uint32_t in = static_cast<uint32_t>(vi[3]), out = static_cast<uint32_t>(vi[8]);
        uint64_t c = cyc;
        uint32_t taken = 0u, logged = 0u;
        const __m128 i4 = iN(vu);
        const __m256 iNorm = pair(i4, i4);
        const __m256 zero = _mm256_setzero_ps();
        const __m256 one = _mm256_set1_ps(1.0f); // vf00w
        skinStop = SkinStop::Count;
        while (taken < 2u * maxPairs && total - static_cast<int32_t>(vertices + taken) >= 2 && c + 2u * kVertexCycles <= ctx.budget)
        {
            // The stream of the pair's second vertex (lower lane) and of the vertex after the pair (upper lane).
            const __m256 q0 = load2(in, in + 5u), q1 = load2(in + 1u, in + 6u), q2 = load2(in + 2u, in + 7u);
            const __m256 q3 = load2(in + 3u, in + 8u), q4 = load2(in + 4u, in + 9u);
            alignas(32) int32_t bone[8]; // ILW: the low 16 bits of each weight word, sign extended
            _mm256_store_si256(reinterpret_cast<__m256i *>(bone),
                               _mm256_srai_epi32(_mm256_slli_epi32(_mm256_castps_si256(q4), 16), 16));
            bool clear = disjoint(out, 8u, in + 5u, 5u);
            for (uint32_t j = 0; j < 4u; ++j)
                clear = clear && disjoint(out, 8u, static_cast<uint32_t>(bone[j]) + 696u, 4u) &&
                        disjoint(out, 8u, static_cast<uint32_t>(bone[4u + j]) + 699u, 1u);
            if (!clear)
            {
                skinStop = SkinStop::Alias;
                break;
            }
            const __m256 position = _mm256_add_ps(norm8(q0), zero);                             // 0x0338 ADDx vf13, vf04, vf00x
            const __m256 vf14 = _mm256_add_ps(norm8(q1), zero);                                 // 0x0340 ADDx vf14, vf05, vf00x
            const __m256 vf15 = _mm256_cvtepi32_ps(_mm256_castps_si256(q2));                    // 0x0348 ITOF0 vf15, vf06
            const __m256 normal = _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_castps_si256(q3)), iNorm); // 0x0330 ITOF0, 0x0350 MULi
            const __m256 weights = norm8(q4);
            __m256 raw699[4], row699[4];
            for (uint32_t j = 0; j < 4u; ++j)
            {
                raw699[j] = load2(static_cast<uint32_t>(bone[j]) + 699u, static_cast<uint32_t>(bone[4u + j]) + 699u);
                row699[j] = norm8(raw699[j]);
            }

            // The pair: rows 699, 696, 697, 698 of the four bones make vf20-vf23.
            const __m256 p = pair(positionLo, lower(position));
            const __m256 nv = pair(normalLo, lower(normal));
            safe = _mm256_castsi256_ps(_mm256_set1_epi32(-1));
            __m256 m[4];
            const bool hit = nextMatches && sameWeights(rawStream[3], lower(q4));
            if (hit)
            {
                for (uint32_t j = 0; j < 4u; ++j)
                    m[j] = pair(matrix[j], matrix[j]);
            }
            else
            {
                const __m256 w = pair(weightsLo, lower(weights));
                const __m256 wx = _mm256_permute_ps(w, 0x00), wy = _mm256_permute_ps(w, 0x55), wz = _mm256_permute_ps(w, 0xAA),
                             ww = _mm256_permute_ps(w, 0xFF);
                for (uint32_t row = 0; row < 4u; ++row)
                {
                    __m256 rows[4];
                    for (uint32_t j = 0; j < 4u; ++j)
                        rows[j] = row == 0u ? pair(rowLo[j], lower(row699[j]))
                                            : norm8(load2(boneLo[j] + 695u + row, static_cast<uint32_t>(bone[j]) + 695u + row));
                    __m256 acc = _mm256_mul_ps(rows[0], wx);
                    acc = madd8(rows[1], wy, acc);
                    acc = madd8(rows[2], wz, acc);
                    m[row] = madd8(rows[3], ww, acc);
                }
            }
            __m256 acc = _mm256_mul_ps(m[0], one);                         // 0x02E8 MULAw ACC, vf20, vf00w
            acc = madd8(m[1], _mm256_permute_ps(p, 0x00), acc);            // 0x02F0
            acc = madd8(m[2], _mm256_permute_ps(p, 0x55), acc);            // 0x02F8
            const __m256 outPosition = madd8(m[3], _mm256_permute_ps(p, 0xAA), acc); // 0x0300
            acc = _mm256_mul_ps(m[1], _mm256_permute_ps(nv, 0x00));        // 0x0308
            acc = madd8(m[2], _mm256_permute_ps(nv, 0x55), acc);           // 0x0310
            const __m256 outNormal = madd8(m[3], _mm256_permute_ps(nv, 0xAA), acc); // 0x0318
            if (_mm256_movemask_ps(safe) != 0xFF)
            {
                skinStop = SkinStop::Unsafe;
                break;
            }

            const auto put = [&](uint64_t cycle, uint32_t qword, __m128 value) TOA_INLINE_LAMBDA TOA_TARGET_AVX2
            {
                const uint32_t address = (qword & kRing) << 4;
                if (log)
                {
                    log[logged].address = address;
                    _mm_storeu_ps(log[logged].value, value);
                    ++logged;
                }
                else
                    stq(vu, ctx, cycle, address, value, 0xFu);
            };
            put(c, out, lower(outPosition)); // 0x0320-0x0338 of the first vertex's pass
            put(c, out + 1u, vf14Lo);
            put(c, out + 2u, vf15Lo);
            put(c, out + 3u, lower(outNormal));
            put(c + kVertexCycles, out + 4u, upper(outPosition)); // and of the second's
            put(c + kVertexCycles, out + 5u, lower(vf14));
            put(c + kVertexCycles, out + 6u, lower(vf15));
            put(c + kVertexCycles, out + 7u, upper(outNormal));

            // Only the second vertex came entirely from memory. The alias check above protects all
            // four rows of each of its bones from both passes' stores, including the early reads of 699.
            nextMatches = reuse && sameWeights(lower(q4), upper(q4));
            reused += hit ? 2u : 0u;
            weightsLo = upper(weights);
            positionLo = upper(position);
            normalLo = upper(normal);
            vf14Lo = upper(vf14);
            vf15Lo = upper(vf15);
            rawStream[0] = upper(q0);
            rawStream[1] = upper(q1);
            rawStream[2] = upper(q2);
            rawStream[3] = upper(q4);
            for (uint32_t j = 0; j < 4u; ++j)
            {
                rowLo[j] = upper(row699[j]);
                rawRow[j] = upper(raw699[j]);
                boneLo[j] = static_cast<uint32_t>(bone[4u + j]);
                matrix[j] = upper(m[j]);
            }
            accLast = upper(acc);
            in += 10u;
            out += 8u;
            c += 2u * kVertexCycles;
            taken += 2u;
        }
        if (taken != 0u)
        {
            // The registers as the loop's pass of the last vertex taken leaves them.
            for (uint32_t i = 0; i < 3u; ++i) // vf04-vf06: the next vertex's first three qwords
            {
                r[4u + i] = rawStream[i];
                n[4u + i] = vnorm(rawStream[i]);
            }
            r[13] = n[13] = positionLo;
            r[14] = n[14] = vf14Lo;
            r[15] = n[15] = vf15Lo;
            r[16] = n[16] = normalLo;
            r[18] = rawStream[3];
            n[18] = weightsLo;
            for (uint32_t j = 0; j < 4u; ++j)
            {
                r[20u + j] = n[20u + j] = matrix[j];
                r[24u + j] = rawRow[j];
                n[24u + j] = rowLo[j];
            }
            r[ACC] = n[ACC] = accLast;
            vi[3] = i16(vi[3] + 5 * static_cast<int32_t>(taken));
            vi[8] = i16(vi[8] + 4 * static_cast<int32_t>(taken));
            vi[5] = static_cast<int32_t>(boneLo[0]);
            vi[9] = static_cast<int32_t>(boneLo[1]);
            vi[6] = static_cast<int32_t>(boneLo[2]);
            vi[7] = static_cast<int32_t>(boneLo[3]);
            cyc = c;
            vertices += taken;
        }
        _mm256_zeroupper();
        return taken;
    };

    uint32_t avx2Misses = 0u; // tries in a row that took no pair: after two the rest of the call stays on the SSE loop
    uint32_t avx2Vertices = 0u;
    for (;;)
    {
        if (avx2Mode != Avx2Mode::Off && avx2Misses < 2u && total - static_cast<int32_t>(vertices) >= 2 &&
            cyc + 2u * kVertexCycles <= ctx.budget)
        {
            uint32_t taken;
            if (avx2Mode == Avx2Mode::Verify)
            {
                // One pair into a log, then the same two vertices by the SSE loop, which keeps its result.
                SkinStore log[8];
                __m128 r0[33], n0[33], r1[33], n1[33];
                int32_t vi0[16], vi1[16];
                std::copy(r, r + 33, r0);
                std::copy(n, n + 33, n0);
                std::copy(vi, vi + 16, vi0);
                const uint64_t cyc0 = cyc;
                const uint32_t vertices0 = vertices;
                taken = avx2Pairs(log, 1u);
                if (taken != 0u)
                {
                    std::copy(r, r + 33, r1);
                    std::copy(n, n + 33, n1);
                    std::copy(vi, vi + 16, vi1);
                    const uint64_t cyc1 = cyc;
                    std::copy(r0, r0 + 33, r);
                    std::copy(n0, n0 + 33, n);
                    std::copy(vi0, vi0 + 16, vi);
                    cyc = cyc0;
                    vertices = vertices0;
                    scalarVertex();
                    scalarVertex();
                    bool same = cyc == cyc1 && std::memcmp(vi, vi1, sizeof(vi1)) == 0 && std::memcmp(r, r1, sizeof(r1)) == 0 &&
                                std::memcmp(n, n1, sizeof(n1)) == 0;
                    for (uint32_t i = 0; i < 8u; ++i)
                        same = same && std::memcmp(mem + log[i].address, log[i].value, 16u) == 0;
                    if (!same && skinAvx2Counters().verifyDiffs.fetch_add(1u) < 20u)
                        std::fprintf(stderr, "[vu1-native] skinning AVX2 verify: pair at vi08=0x%X differs from the SSE loop (cycle %llu)\n",
                                     static_cast<unsigned>(vi0[8] & 0xFFFF), static_cast<unsigned long long>(cyc0));
                }
            }
            else
                taken = avx2Pairs(nullptr, 0x80u);
            avx2Vertices += taken;
            avx2Misses = taken != 0u ? 0u : avx2Misses + 1u;
            if (nativeLog() && skinStop != SkinStop::Count)
                ++(skinStop == SkinStop::Unsafe ? skinAvx2Counters().unsafeStops : skinAvx2Counters().aliasStops);
            if (static_cast<int32_t>(vertices) == total || cyc + kVertexCycles > ctx.budget)
                break;
            // Verify consecutive pairs too, without inserting a scalar pass between them.
            if (reuse && avx2Mode == Avx2Mode::Verify && taken != 0u)
                continue;
        }
        nextMatches = false;
        scalarVertex();
        if (i16(vi[8]) == i16(vi[10]) || vertices > 0x100u || cyc + kVertexCycles > ctx.budget)
            break;
    }
    if (nativeLog())
    {
        SkinAvx2Counters &counters = skinAvx2Counters();
        counters.reusedVertices += reused;
        counters.avxVertices += avx2Vertices;
        counters.sseVertices += vertices - avx2Vertices;
        if (++counters.calls % 20000u == 0u)
            std::fprintf(stderr,
                         "[vu1-native] skinning: %llu calls, %llu vertices by AVX2 and %llu by SSE, AVX2 stopped %llu times on an "
                         "unsafe operation and %llu on overlapping stores, %llu vertices reused the matrix, %llu verify differences\n",
                         static_cast<unsigned long long>(counters.calls.load()), static_cast<unsigned long long>(counters.avxVertices.load()),
                         static_cast<unsigned long long>(counters.sseVertices.load()), static_cast<unsigned long long>(counters.unsafeStops.load()),
                         static_cast<unsigned long long>(counters.aliasStops.load()), static_cast<unsigned long long>(counters.reusedVertices.load()),
                         static_cast<unsigned long long>(counters.verifyDiffs.load()));
    }
    if (i16(vi[8]) != i16(vi[10]))
    {
        // More vertices than a batch holds, or than the budget leaves: on in the compiled code, at the loop's top.
        vu.m_state.pc = 0x0268u;
    }
    else if (cyc + 2u > ctx.budget)
    {
        vu.m_state.pc = 0x0358u; // the end's two pairs would pass the budget: the compiled code stops at its pair
    }
    else
    {
        set(25, 0x1u, add(0x1u, vf0, bcast<0u>(vf0))); // 0x0358 ADDx.w vf25.w, vf00.w, vf00x | B 0x0510
        set(25, 0xEu, add(0xEu, vf0, bcast<3u>(vf0))); // 0x0360 ADDw.xyz vf25.xyz, vf00.xyz, vf00w | IADDIU vi05, vi00, 2
        vi[5] = 2;
        cyc += 2u;
        vu.m_state.pc = 0x0510u;
    }
    for (uint32_t i = 1; i < 32u; ++i)
    {
        _mm_storeu_ps(vu.m_state.vf[i], r[i]);
        _mm_store_ps(ctx.norm[i], n[i]);
    }
    _mm_storeu_ps(vu.m_state.acc, r[ACC]);
    _mm_store_ps(ctx.norm[ACC], n[ACC]);
    for (uint32_t i = 1; i < 16u; ++i)
        vu.m_state.vi[i] = vi[i];
    // Results still on their way when the compiled code goes on (4 cycles after their pair): vf14 and vf26 from 0x0340,
    // vf15 from 0x0348, vf16 and vf27 from 0x0350, vf25.w from 0x0358, vf25.xyz from 0x0360.
    for (uint32_t reg = 0; reg < 32u; ++reg)
        for (uint32_t lane = 0; lane < 4u; ++lane)
            vu.m_vfReady[reg][lane] = std::min<uint64_t>(vu.m_vfReady[reg][lane], cyc);
    const bool ended = vu.m_state.pc == 0x0510u;
    const uint64_t at0350 = ended ? cyc - 3u : cyc - 1u; // the cycle 0x0350 ran in
    const auto landing = [&](uint32_t reg, uint32_t lanes, uint64_t issued)
    {
        for (uint32_t lane = 0; lane < 4u; ++lane)
            if ((lanes & (1u << lane)) != 0u)
                vu.m_vfReady[reg][lane] = std::max<uint64_t>(vu.m_vfReady[reg][lane], issued + 4u);
    };
    landing(14u, 0xFu, at0350 - 2u);
    landing(26u, 0xFu, at0350 - 2u);
    landing(15u, 0xFu, at0350 - 1u);
    landing(16u, 0xFu, at0350);
    landing(27u, 0xFu, at0350);
    if (ended)
    {
        landing(25u, 0x8u, cyc - 2u); // lane w
        landing(25u, 0x7u, cyc - 1u); // lanes x, y, z
    }
    for (uint32_t reg = 0; reg < 16u; ++reg)
        vu.m_viReady[reg] = std::min<uint64_t>(vu.m_viReady[reg], cyc);
    for (uint32_t lane = 0; lane < 4u; ++lane)
        vu.m_accReady[lane] = std::min<uint64_t>(vu.m_accReady[lane], cyc);
    vu.m_viBranchBackupValid = false;
    ctx.cycle = cyc;
    return StepResult::Continue;
    };
    return leanClip() ? body(std::true_type{}) : body(std::false_type{});
}

// The vertex unpack loop at the start of the batch (0x0238-0x02C0 in 4fc2... and 9601..., at 0x0210, 0x0228, 0x0240,
// 0x0298 or 0x02B0 in other renderers; the addresses below are those of the 0x0238 copy): per 16 qwords (vi03 - 16,
// four vertices of four qwords) qword 2 of each vertex becomes ITOF0 of itself and qword 3 ITOF0 times I (LOI 1/128
// at 0x01E0: the normal); vf16-vf19 enter as ITOF0 of the first block's qwords 3 (0x0218-0x0230). 18 pairs a loop, the
// branch at 0x02B8 (vi03 against vi11) and vi03 += 16 in its delay slot, then on to 0x02C8. No register is read
// within its latency of its write, so no pair stalls. The MULi keep MAC/status: the sticky bits of every one, MAC
// and the Z/S bits of the last (0x0250 of the last loop), which the flag pipeline has passed 15 pairs later.
template <>
VU1InterpreterAccess::StepResult VU1InterpreterAccess::fastBlock<kUnpackKey, 0u>(VU1Interpreter &vu, Vu1FastCtx &ctx)
{
    const uint32_t base = vu.m_state.pc;
    if ((base != 0x0238u && base != 0x0210u && base != 0x0228u && base != 0x0240u && base != 0x0298u && base != 0x02B0u) ||
        (enabledEntries() & 2048u) == 0u)
        return StepResult::Fallback;
    int32_t vi[16];
    for (uint32_t i = 0; i < 16u; ++i)
        vi[i] = vu.m_state.vi[i];
    // Whole blocks of 16 qwords up to vi11 (18 cycles each) within the cycle budget, I = 1/128 (the products are then
    // exact), the first reads ready.
    if (vi[11] < vi[3] || ((vi[11] - vi[3]) & 15) != 0 || vi[11] - vi[3] > 0x400 ||
        std::bit_cast<uint32_t>(vu.m_state.i) != 0x3C000000u ||
        ctx.cycle + 18u * (static_cast<uint64_t>(vi[11] - vi[3]) / 16u + 1u) > ctx.budget)
        return StepResult::Fallback;
    uint64_t cyc = ctx.cycle;
    for (uint32_t k = 0; k < 4u; ++k)
        for (uint32_t lane = 0; lane < 4u; ++lane)
            if (vu.m_vfReady[16u + k][lane] > cyc + k)
                return StepResult::Fallback;
    if (vu.m_viReady[3] > cyc || vu.m_viReady[11] > cyc)
        return StepResult::Fallback;

    uint8_t *const mem = ctx.mem;
    __m128 r[32], n[32];
    for (uint32_t i = 12; i < 24u; ++i)
    {
        r[i] = _mm_loadu_ps(vu.m_state.vf[i]);
        n[i] = _mm_load_ps(ctx.norm[i]);
    }
    commitFlags(vu, ctx, std::numeric_limits<uint64_t>::max() / 2u);
    const __m128 scale = iN(vu);
    __m128 accZero = _mm_setzero_ps(), accSign = _mm_setzero_ps();
    uint32_t accScalar = 0u;
    FmacFlags last{};
    const auto load = [&](uint32_t reg, int32_t imm) TOA_INLINE_LAMBDA
    {
        const __m128 raw = ldq(mem, qaddr(vi[3], imm));
        r[reg] = raw;
        n[reg] = vnorm(raw);
    };
    const auto store = [&](uint32_t reg, int32_t imm) TOA_INLINE_LAMBDA { stq(vu, ctx, cyc, qaddr(vi[3], imm), r[reg], 0xFu); };
    const auto itof0 = [&](uint32_t to, uint32_t from) TOA_INLINE_LAMBDA
    {
        const __m128 value = itof<0u>(r[from]);
        r[to] = value;
        n[to] = value;
    };
    // PS2X_VU1_NATIVE_AVX2: the loops between the first and the last straight from memory (unpackBlocks), while no
    // XGKICK is copying a packet (the SQs then only write) and the batch with the block after it does not wrap onto
    // itself. A loop reads vf16-vf19 as the one before left them, ITOF0 of its qwords 3: the first loop's come from
    // before the routine, so it stays here, and the loop after these blocks gets them from memory, which nothing has
    // written yet. The last loop stays here too: its registers and its flags are the routine's.
    const bool avx2 = nativeAvx2() == Avx2Mode::On && vi[11] - vi[3] + 32 <= 0x400;
    uint32_t avx2Blocks = 0u, sseBlocks = 0u;
    for (bool first = true;; first = false)
    {
        if (avx2 && !first && vi[3] != vi[11] && !vu.m_xgkick.active)
        {
            constexpr uint32_t kRing = kFastMemSize / 16u - 1u;
            const uint32_t start = static_cast<uint32_t>(vi[3] - 16) & kRing;
            const uint32_t blocks = std::min(static_cast<uint32_t>(vi[11] - vi[3]) / 16u, (kRing + 1u - start) / 16u);
            if (blocks != 0u)
            {
                unpackBlocks(mem, start, blocks, scale, accZero, accSign);
                cyc += 18u * blocks;
                vi[3] = (vi[3] + 0x10 * static_cast<int32_t>(blocks)) & 0xFFFF;
                for (uint32_t k = 0; k < 4u; ++k)
                    r[16u + k] = n[16u + k] = itof<0u>(ldq(mem, qaddr(vi[3], -13 + 4 * static_cast<int32_t>(k))));
                avx2Blocks += blocks;
            }
        }
        ++sseBlocks;
        const bool lastLoop = vi[3] == vi[11];
        // 0x0238-0x0250: MULi vf16..vf19 | LQ vf20..vf23, -14/-10/-6/-2(vi03). The first loop's vf16-vf19 come from
        // before the routine (exact FMACs); later ones are ITOF0 results, integers, which 1/128 scales exactly.
        for (uint32_t k = 0; k < 4u; ++k)
        {
            __m128 value;
            __m128 unused;
            if (lastLoop && k == 3u)
            {
                value = fmacF<FK::Mul>(vu, ctx, cyc, 0xFu, n[16u + k], scale, _mm_setzero_ps(), unused, last);
                accScalar |= last.status | last.extra;
            }
            else if (first)
                value = fmacV<FK::Mul>(vu, ctx, cyc, 0xFu, n[16u + k], scale, _mm_setzero_ps(), unused, accZero, accSign, accScalar);
            else
            {
                value = vu1_lean::mul(n[16u + k], scale);
                accZero = _mm_or_ps(accZero, _mm_cmpeq_ps(value, _mm_setzero_ps()));
                accSign = _mm_or_ps(accSign, value);
            }
            r[16u + k] = value;
            n[16u + k] = value;
            load(20u + k, -14 + 4 * static_cast<int32_t>(k));
            ++cyc;
        }
        // 0x0258-0x0270: ITOF0 vf20..vf23 | LQ vf12..vf15, 3/7/11/15(vi03).
        for (uint32_t k = 0; k < 4u; ++k)
        {
            itof0(20u + k, 20u + k);
            load(12u + k, 3 + 4 * static_cast<int32_t>(k));
            ++cyc;
        }
        // 0x0278-0x0290: ITOF0 vf16..vf19 from vf12..vf15 | SQ vf16..vf19 (the MULi results), -13/-9/-5/-1(vi03).
        for (uint32_t k = 0; k < 4u; ++k)
        {
            store(16u + k, -13 + 4 * static_cast<int32_t>(k));
            itof0(16u + k, 12u + k);
            ++cyc;
        }
        // 0x0298-0x02B0: SQ vf20..vf23, -14/-10/-6/-2(vi03).
        for (uint32_t k = 0; k < 4u; ++k)
        {
            store(20u + k, -14 + 4 * static_cast<int32_t>(k));
            ++cyc;
        }
        // 0x02B8 IBNE vi03, vi11, 0x0238 and 0x02C0 IADDIU vi03, vi03, 0x10 in its delay slot.
        cyc += 2u;
        vi[3] = (vi[3] + 0x10) & 0xFFFF; // 16 bits, as IBNE compares them
        if (lastLoop)
            break;
    }
    if (nativeLog() && nativeAvx2() == Avx2Mode::On)
    {
        UnpackAvx2Counters &counters = unpackAvx2Counters();
        counters.avxBlocks += avx2Blocks;
        counters.sseBlocks += sseBlocks;
        if (++counters.calls % 20000u == 0u)
            std::fprintf(stderr, "[vu1-native] vertex unpack: %llu calls, %llu blocks by AVX2 and %llu by SSE\n",
                         static_cast<unsigned long long>(counters.calls.load()), static_cast<unsigned long long>(counters.avxBlocks.load()),
                         static_cast<unsigned long long>(counters.sseBlocks.load()));
    }

    for (uint32_t i = 12; i < 24u; ++i)
    {
        _mm_storeu_ps(vu.m_state.vf[i], r[i]);
        _mm_store_ps(ctx.norm[i], n[i]);
    }
    vu.m_state.vi[3] = static_cast<uint16_t>(vi[3]);
    {
        const auto nibbles = [](uint32_t mac)
        {
            return ((mac & 0x000Fu) != 0u ? 1u : 0u) | ((mac & 0x00F0u) != 0u ? 2u : 0u) | ((mac & 0x0F00u) != 0u ? 4u : 0u) |
                   ((mac & 0xF000u) != 0u ? 8u : 0u);
        };
        vu.m_state.mac = last.mac;
        vu.m_state.status = (vu.m_state.status & 0xFF0u) | nibbles(last.mac) | ((stickyOf(accZero, accSign) | accScalar) << 6);
    }
    for (uint32_t reg = 0; reg < 32u; ++reg)
        for (uint32_t lane = 0; lane < 4u; ++lane)
            vu.m_vfReady[reg][lane] = std::min<uint64_t>(vu.m_vfReady[reg][lane], cyc);
    for (uint32_t reg = 0; reg < 16u; ++reg)
        vu.m_viReady[reg] = std::min<uint64_t>(vu.m_viReady[reg], cyc);
    vu.m_viBranchBackupValid = false;
    ctx.cycle = cyc;
    vu.m_state.pc = base + 0x90u;
    return StepResult::Continue;
}
