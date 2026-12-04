// =============================================================================
// PPC Context - Global CPU State
//
// This file instantiates the single global PPCContext that all recompiled
// GameCube code operates on. Every recompiled function receives a pointer
// to this context and reads/writes its registers (r0-r31, f0-f31, CR, LR,
// etc.) to emulate the original PowerPC instruction behavior.
//
// The context is zeroed at startup by runtime_init() via PPCContext::reset().
// The DOL loader then sets r1 (stack pointer), r2 (SDA2 base), and r13
// (SDA base) before calling the game's entry point.
// =============================================================================

#include <cstdlib>
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <cpuid.h>
#endif
#include "gcrecomp/runtime.h"

// Whether ppc_fma() may use the FMA3 instruction (include/gcrecomp/ppc_helpers.h). Decided at load time; false before that,
// which only means the software routine.
bool g_gcrecomp_hw_fma = [] {
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    if (const char* e = std::getenv("GCRECOMP_HW_FMA"))
        if (std::atoi(e) == 0) return false;
    // CPUID leaf 1: FMA (ECX bit 12), OSXSAVE (27), AVX (28); the operating system must save the YMM state (XCR0 bits 1 and 2).
    unsigned eax, ebx, ecx, edx;
    if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx)) return false;
    if (!(ecx & (1u << 12)) || !(ecx & (1u << 27)) || !(ecx & (1u << 28))) return false;
    unsigned xcr0_lo, xcr0_hi;
    __asm__ volatile("xgetbv" : "=a"(xcr0_lo), "=d"(xcr0_hi) : "c"(0));
    return (xcr0_lo & 6u) == 6u;
#else
    return false;
#endif
}();

namespace gcrecomp {

PPCContext g_ctx;

} // namespace gcrecomp
