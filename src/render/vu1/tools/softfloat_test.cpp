// Checks vu1_softfloat.hlsli (compiled as C++) against the host's SSE arithmetic with the MXCSR VU1 runs use
// (rounding toward zero, FTZ and DAZ: VU1InterpreterAccess::runLoopWith) on random and edge-case operands: products, sums, differences, quotients and
// square roots bit for bit, and the classes (zero, below FLT_MIN, above FLT_MAX) of sums, products and product-sums
// against the compiled VU1 code's own rule (fmacExact): the exact value rounded toward zero to a double.
//
//   softfloat_test [cases] [seed]        exit code 0 when nothing differs
#include "../vu1_softfloat.hlsli"

#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <xmmintrin.h>

namespace
{
    float asF(uint bits)
    {
        float f;
        std::memcpy(&f, &bits, 4);
        return f;
    }

    uint asU(float f)
    {
        uint u;
        std::memcpy(&u, &f, 4);
        return u;
    }

    std::mt19937_64 rng;

    uint randBits(bool allowDenormal)
    {
        const uint kind = static_cast<uint>(rng() % 16u);
        const uint sign = (rng() & 1u) ? kSign : 0u;
        uint e;
        if (kind < 2u)
            e = static_cast<uint>(rng() % 6u) + 1u; // near FLT_MIN
        else if (kind < 4u)
            e = 254u - static_cast<uint>(rng() % 6u); // near FLT_MAX
        else if (kind < 5u)
            e = allowDenormal ? 0u : 1u;
        else if (kind < 7u)
            e = 120u + static_cast<uint>(rng() % 16u);
        else
            e = static_cast<uint>(rng() % 254u) + 1u;
        uint m;
        const uint mk = static_cast<uint>(rng() % 8u);
        if (mk == 0u)
            m = 0u;
        else if (mk == 1u)
            m = 0x7FFFFFu;
        else if (mk == 2u)
            m = 1u;
        else
            m = static_cast<uint>(rng()) & 0x7FFFFFu;
        if (e == 0u && m == 0u && (rng() & 1u))
            return sign; // zero
        return sign | (e << 23) | m;
    }

    // An operand close to -a (cancellations).
    uint near(uint a)
    {
        uint b = a ^ kSign;
        const int delta = static_cast<int>(rng() % 9u) - 4;
        const uint m = (b & 0x7FFFFFu);
        b = (b & ~0x7FFFFFu) | ((m + static_cast<uint>(delta)) & 0x7FFFFFu);
        return b;
    }

    uint classOf(double x)
    {
        const double ax = std::fabs(x);
        if (ax == 0.0)
            return kClsZero;
        if (ax < static_cast<double>(1.17549435082228750797e-38f))
            return kClsSmall;
        if (ax > static_cast<double>(3.40282346638528859812e+38f))
            return kClsOver;
        return 0u;
    }

    // Operands as doubles, read through a volatile so that the compiler keeps the double operations at run time
    // (under the MXCSR set in main).
    double q(uint bits)
    {
        volatile double d = static_cast<double>(asF(bits));
        return d;
    }

    uint64_t failures = 0;

    void fail(const char *what, uint a, uint b, uint c, uint got, uint want)
    {
        if (++failures <= 30u)
            std::printf("%s %08x %08x %08x: got %08x want %08x\n", what, a, b, c, got, want);
    }
}

int main(int argc, char **argv)
{
    const uint64_t cases = argc > 1 ? std::strtoull(argv[1], nullptr, 0) : 2000000u;
    rng.seed(argc > 2 ? std::strtoull(argv[2], nullptr, 0) : 1u);
    _mm_setcsr(_mm_getcsr() | 0x6000u | 0x8040u); // VU1 runs: round toward zero, FTZ, DAZ (runLoopWith)

    for (uint64_t n = 0; n < cases; ++n)
    {
        // Products and sums of normalized operands and of raw (possibly denormal) addends.
        const uint a = sf_norm(randBits(false));
        uint b = sf_norm(randBits(false));
        if ((n & 7u) == 0u)
            b = sf_norm(near(a));
        volatile float fa = asF(a), fb = asF(b);

        uint cls = 0u;
        const uint mul = sf_mul(a, b, cls);
        const uint mulWant = asU(fa * fb);
        if (mul != mulWant)
            fail("mul", a, b, 0u, mul, mulWant);
        if (cls != classOf(q(a) * q(b)))
            fail("mul-class", a, b, 0u, cls, classOf(q(a) * q(b)));

        const uint ra = randBits(true);
        uint rb = randBits(true);
        if ((n & 3u) == 0u)
            rb = near(ra);
        volatile float ga = asF(ra), gb = asF(rb);
        const uint add = sf_add(ra, rb, cls);
        const uint addWant = asU(ga + gb);
        if (add != addWant)
            fail("add", ra, rb, 0u, add, addWant);
        if (cls != classOf(q(ra) + q(rb)))
            fail("add-class", ra, rb, 0u, cls, classOf(q(ra) + q(rb)));
        const uint sub = sf_sub(ra, rb, cls);
        const uint subWant = asU(ga - gb);
        if (sub != subWant)
            fail("sub", ra, rb, 0u, sub, subWant);

        if ((rb & 0x7F800000u) != 0u) // the VU code divides only by normalized nonzero operands
        {
            const uint div = sf_div(ra, rb);
            const uint divWant = asU(ga / gb);
            if (div != divWant)
                fail("div", ra, rb, 0u, div, divWant);
        }
        const uint root = sf_sqrt(ra);
        volatile float absA = std::fabs(ga);
        const uint rootWant = asU(std::sqrt(absA));
        if (root != rootWant)
            fail("sqrt", ra, 0u, 0u, root, rootWant);

        // ITOF/FTOI against the runtime's definitions.
        const uint iv = static_cast<uint>(rng());
        const uint shift = (n % 4u == 0u) ? 0u : (n % 4u == 1u) ? 4u : (n % 4u == 2u) ? 12u : 15u;
        volatile int ivs = static_cast<int>(iv);
        const uint itofWant = asU(static_cast<float>(ivs) / static_cast<float>(1u << shift));
        if (sf_itof(iv, shift) != itofWant)
            fail("itof", iv, shift, 0u, sf_itof(iv, shift), itofWant);
        {
            const double scaled = static_cast<double>(asF(a)) * static_cast<double>(1u << shift);
            int32_t want;
            if (scaled >= 2147483647.0)
                want = 2147483647;
            else if (scaled <= -2147483648.0)
                want = INT32_MIN;
            else
                want = static_cast<int32_t>(scaled);
            if (sf_ftoi(a, shift) != static_cast<uint>(want))
                fail("ftoi", a, shift, 0u, sf_ftoi(a, shift), static_cast<uint>(want));
        }

        // Product-sums: acc + s*t.
        const uint acc = sf_norm(randBits(false));
        const uint s = sf_norm(randBits(false));
        const uint t = sf_norm(randBits(false));
        const bool negate = (n & 1u) != 0u;
        uint sign = 0u;
        const uint mcls = sf_madd_class(acc, s, t, negate, sign);
        const double prod = q(s) * q(t);
        const double exact = negate ? q(acc) - prod : q(acc) + prod;
        {
            if (mcls != classOf(exact))
                fail("madd-class", acc, s, t, mcls, classOf(exact));
            const bool negative = std::signbit(exact);
            if ((sign != 0u) != negative)
                fail("madd-sign", acc, s, t, sign, negative ? kSign : 0u);
        }
        // Cancelling product-sums: acc = -(s*t) truncated, a few ulps off.
        if (!sf_is_zero(s) && !sf_is_zero(t))
        {
            uint pc = 0u;
            const uint p = sf_mul(s, t, pc);
            if (pc == 0u)
            {
                const uint acc3 = sf_norm(near(negate ? p ^ kSign : p));
                const uint c3 = sf_madd_class(acc3, s, t, negate, sign);
                const double e3 = negate ? q(acc3) - prod : q(acc3) + prod;
                if (c3 != classOf(e3))
                    fail("madd-cancel-class", acc3, s, t, c3, classOf(e3));
                const bool negative = std::signbit(e3);
                if ((sign != 0u) != negative)
                    fail("madd-cancel-sign", acc3, s, t, sign, negative ? kSign : 0u);
            }
        }
    }

    // Edges the random cases rarely reach: the ends of the range with something far smaller.
    const uint edges[][4] = {
        {0x00800000u, 0x80000001u, 0x00800000u, 0u}, // FLT_MIN - tiny
        {0x7F7FFFFFu, 0x3F800000u, 0x3F800000u, 0u}, // FLT_MAX + 1
        {0x7F7FFFFFu, 0x3F800000u, 0x3F800000u, 1u}, // FLT_MAX - 1
        {0xFF7FFFFFu, 0x7F7FFFFFu, 0x7F7FFFFFu, 0u}, // -FLT_MAX + huge
        {0x00800000u, 0x00800000u, 0x00800000u, 1u}, // FLT_MIN - tiny product
    };
    for (const auto &edge : edges)
    {
        uint sign = 0u;
        const uint c = sf_madd_class(edge[0], edge[1], edge[2], edge[3] != 0u, sign);
        const double prod = q(edge[1]) * q(edge[2]);
        const double exact = edge[3] ? q(edge[0]) - prod : q(edge[0]) + prod;
        std::printf("edge %08x %c %08x*%08x: class %u (exact says %u)\n", edge[0], edge[3] ? '-' : '+', edge[1], edge[2],
                    c, classOf(exact));
    }
    std::printf("%" PRIu64 " cases, %" PRIu64 " failures\n", cases, failures);
    return failures == 0u ? 0 : 1;
}
