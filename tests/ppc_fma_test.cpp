// SPDX-License-Identifier: MIT
//
// ppc_fma() and psq_inv_scale() (include/gcrecomp/ppc_helpers.h). ppc_fma() against std::fma: the same bits for random operands of every magnitude, for the
// classes that go wrong (NaNs with different payloads and signs, infinities, zeros of both signs, denormals, the largest and the
// smallest normals, results that overflow, underflow or cancel exactly) and for a few answers worked out by hand. Run with the
// hardware path on (when the processor has FMA3) and off.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "gcrecomp/ppc_helpers.h"

static int g_failures = 0;
static uint64_t bits(double d) {
    uint64_t b;
    std::memcpy(&b, &d, 8);
    return b;
}
static double from(uint64_t b) {
    double d;
    std::memcpy(&d, &b, 8);
    return d;
}
static void check(double a, double b, double c) {
    const double got = ppc_fma(a, b, c), want = std::fma(a, b, c);
    if (bits(got) != bits(want)) {
        if (g_failures < 20)
            std::printf("ppc_fma(%016llx, %016llx, %016llx) = %016llx, std::fma = %016llx\n", (unsigned long long)bits(a), (unsigned long long)bits(b),
                        (unsigned long long)bits(c), (unsigned long long)bits(got), (unsigned long long)bits(want));
        ++g_failures;
    }
}

static uint64_t g_rng = 0x9E3779B97F4A7C15ull;
static uint64_t next() {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return g_rng;
}

static void run(const char* what) {
    const int before = g_failures;
    std::vector<uint64_t> special = {
        0x0000000000000000ull, 0x8000000000000000ull,  // +0 -0
        0x0000000000000001ull, 0x8000000000000001ull,  // smallest denormals
        0x000FFFFFFFFFFFFFull, 0x800FFFFFFFFFFFFFull,  // largest denormals
        0x0010000000000000ull, 0x8010000000000000ull,  // smallest normals
        0x7FEFFFFFFFFFFFFFull, 0xFFEFFFFFFFFFFFFFull,  // largest finite
        0x7FF0000000000000ull, 0xFFF0000000000000ull,  // infinities
        0x7FF8000000000000ull, 0xFFF8000000000000ull,  // quiet NaNs, both signs
        0x7FF8000000000123ull, 0xFFF800000000BEEFull,  // with payloads
        0x7FF0000000000001ull, 0xFFF4000000000000ull,  // signalling NaNs
        0x3FF0000000000000ull, 0xBFF0000000000000ull,  // +-1
        0x3FF0000000000001ull, 0x3FEFFFFFFFFFFFFFull,  // 1 + ulp, 1 - ulp/2
        0x4000000000000000ull, 0x3FE0000000000000ull,  // 2, 0.5
        0x7FE0000000000000ull, 0x0020000000000000ull,  // 2^1023, 2^-1022 * 2
        0x41F0000000000000ull, 0x3E10000000000000ull,
    };
    for (uint64_t a : special)
        for (uint64_t b : special)
            for (uint64_t c : special) check(from(a), from(b), from(c));
    for (int i = 0; i < 3000000; ++i) {
        uint64_t a = next(), b = next(), c = next();
        switch (i & 7) {  // vary the shape of the operands
            case 1: a = (a & 0x800FFFFFFFFFFFFFull) | ((0x3FF + (next() % 40) - 20) << 52); break;       // near 1
            case 2: b = (b & 0x800FFFFFFFFFFFFFull) | ((0x3FF + (next() % 40) - 20) << 52); c = (c & 0x800FFFFFFFFFFFFFull) | ((0x3FF + (next() % 40) - 20) << 52); break;
            case 3: a &= 0x800FFFFFFFFFFFFFull; break;                                                    // denormal
            case 4: c = bits(-(from(a) * from(b))); break;                                                // cancels
            case 5: a = (a & 0x800FFFFFFFFFFFFFull) | ((0x3FF + 500 + (next() % 20)) << 52); b = (b & 0x800FFFFFFFFFFFFFull) | ((0x3FF + 500 + (next() % 20)) << 52); break;  // overflow
            case 6: a = (a & 0x800FFFFFFFFFFFFFull) | ((0x3FF - 510 + (next() % 20)) << 52); b = (b & 0x800FFFFFFFFFFFFFull) | ((0x3FF - 510 + (next() % 20)) << 52); break;  // underflow
            default: break;
        }
        check(from(a), from(b), from(c));
    }
    // Worked out by hand.
    const double eps = std::ldexp(1.0, -52);
    check(1.0 + eps, 1.0 - eps, -1.0);  // 1 - eps^2 - 1 = -eps^2 exactly
    if (ppc_fma(1.0 + eps, 1.0 - eps, -1.0) != -eps * eps) { ++g_failures; std::printf("fma(1+e, 1-e, -1) is not -e^2\n"); }
    if (bits(ppc_fma(0.0, 5.0, -0.0)) != 0) { ++g_failures; std::printf("fma(+0, 5, -0) is not +0\n"); }
    if (bits(ppc_fma(-0.0, 5.0, -0.0)) != 0x8000000000000000ull) { ++g_failures; std::printf("fma(-0, 5, -0) is not -0\n"); }
    if (ppc_fma(2.0, 3.0, 4.0) != 10.0) { ++g_failures; std::printf("fma(2,3,4) is not 10\n"); }
    std::printf("%s: %s\n", what, g_failures == before ? "ok" : "FAILED");
}

// psq_inv_scale(field) is 1 / psq_scale(field), bit for bit, for every 6-bit field.
static void check_psq_scales() {
    for (uint32_t f = 0; f < 64; ++f) {
        const float a = 1.0f / psq_scale(f), b = psq_inv_scale(f);
        if (std::memcmp(&a, &b, 4) != 0) {
            std::printf("psq_inv_scale(%u) differs from 1 / psq_scale\n", f);
            ++g_failures;
        }
    }
}

int main() {
    check_psq_scales();
    std::printf("hardware FMA %s\n", g_gcrecomp_hw_fma ? "in use" : "not in use (software only on this run)");
    run("as configured");
    const bool had = g_gcrecomp_hw_fma;
    g_gcrecomp_hw_fma = false;
    run("software path");
    g_gcrecomp_hw_fma = had;
    if (g_failures == 0) std::printf("ppc_fma_test: ok\n");
    return g_failures ? 1 : 0;
}
