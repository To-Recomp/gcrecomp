// SPDX-License-Identifier: MIT
// Which vertex work the GPU does: the meaning of GCRECOMP_GPU_XFORM and GCRECOMP_GPU_LIGHT.
#pragma once

#include <cstdlib>

namespace gcrecomp::gp {

// The vertex shader lights the vertices (`light`) and transforms them (`xform`, which needs the lighting: the shader lights the transformed positions).
// Both are on by default; GCRECOMP_GPU_XFORM=0 keeps the lighting alone, GCRECOMP_GPU_LIGHT=0 switches both off (the CPU path: the reference the
// goldens pin), whatever GCRECOMP_GPU_XFORM says. `xform_explicit`: GCRECOMP_GPU_XFORM=1 was given, which keeps the transform on a driver whose
// shader compiler lacks GL_ARB_gpu_shader5 (depth then a step or two off the CPU's); by default the transform is dropped there.
// What the renderer cannot do (see renderer::init), or a draw it cannot take, falls back to the CPU path by itself.
struct GpuMode {
    bool light = true, xform = true, xform_explicit = false;
};

inline GpuMode gpu_mode_from_env(const char* xform, const char* light) {
    auto on = [](const char* v, bool otherwise) { return v && *v ? std::atoi(v) != 0 : otherwise; };
    GpuMode m;
    const bool l = on(light, true), x = on(xform, true);
    m.light = l;
    m.xform = l && x;
    m.xform_explicit = xform && *xform && std::atoi(xform) != 0;
    return m;
}

}  // namespace gcrecomp::gp
