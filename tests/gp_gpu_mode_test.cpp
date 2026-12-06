// SPDX-License-Identifier: MIT
// What GCRECOMP_GPU_XFORM / GCRECOMP_GPU_LIGHT mean (gpu_mode.h): the GPU does the vertex work by default, `=0` switches it off. No GL.
#include <cstdio>

#include "gpu_mode.h"

using gcrecomp::gp::gpu_mode_from_env;

static int g_failures = 0;
static void expect(const char* what, const char* xform, const char* light, bool want_light, bool want_xform, bool want_explicit) {
    const auto m = gpu_mode_from_env(xform, light);
    if (m.light != want_light || m.xform != want_xform || m.xform_explicit != want_explicit) {
        std::printf("FAIL %s: light %d xform %d explicit %d, wanted %d %d %d\n", what, m.light, m.xform, m.xform_explicit, want_light, want_xform, want_explicit);
        ++g_failures;
    }
}

int main() {
    expect("defaults: the GPU lights and transforms", nullptr, nullptr, true, true, false);
    expect("empty variables are unset", "", "", true, true, false);
    expect("XFORM=0: the lighting alone", "0", nullptr, true, false, false);
    expect("LIGHT=0: the CPU path (the reference of the goldens)", nullptr, "0", false, false, false);
    expect("both 0: the CPU path", "0", "0", false, false, false);
    expect("LIGHT=0 wins over XFORM=1", "1", "0", false, false, true);
    expect("XFORM=1 is explicit", "1", nullptr, true, true, true);
    expect("both 1", "1", "1", true, true, true);
    expect("LIGHT=1 alone: lighting and transform (the transform is a default now)", nullptr, "1", true, true, false);
    if (g_failures) return 1;
    std::printf("gp_gpu_mode_test: ok\n");
    return 0;
}
