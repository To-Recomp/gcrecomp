// SPDX-License-Identifier: MIT
// GCRECOMP_GPU_XFORM=1: the vertex shader's transform against the parser's (the CPU path), through the real OpenGL path. Needs a GL 3.3
// context but no window system (not part of ctest, like gp_render_check):
//   SDL_VIDEO_DRIVER=offscreen ./gp_xform_check
// Random position matrices, projections (perspective and orthographic), depth mappings and triangles are drawn twice, once with clip-space vertices
// computed here with the parser's arithmetic and once as decoded vertices with xform_constants() for the shader; the EFB's depth buffers (GP_SHOT_DEPTH)
// are compared pixel by pixel: the shader's depth must stay within a few 24-bit steps of the CPU's, and the covered pixels must be the same up to
// the edge. The same with per-vertex matrix indices (the palette). It also reports how the two paths order coplanar surfaces: the pixels where a
// polygon drawn by the shader lands behind, at and in front of the same polygon drawn by the CPU path (a decal drawn over its surface with another
// path than the surface would z-fight where it lands behind; two draws of one path never do).
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "gcrecomp/runtime.h"
#include "gl_loader.h"
#include "test_env.h"
#include "gp_internal.h"
#include "lighting.h"

using namespace gcrecomp;
using namespace gcrecomp::gp;

static State s;
static std::filesystem::path g_shots;
static uint32_t rng = 987654321u;
static uint32_t next() {
    rng = rng * 1664525u + 1013904223u;
    return rng >> 8;
}
static float fl(float lo, float hi) { return lo + (hi - lo) * float(next() & 0xFFFF) / 65535.0f; }
static void put(uint32_t a, float f) { std::memcpy(&s.xf[a], &f, 4); }

static void clear_efb() {
    s.bp[0x4F] = 0; s.bp[0x50] = 0; s.bp[0x51] = 0xFFFFFF;
    CopyRequest r{};
    r.clear = true;
    r.to_xfb = true;
    r.w = 640;
    r.h = 480;
    renderer::copy_efb(r, s);
}

// Presents the frame (no clear) and returns the depth buffer it wrote.
static std::vector<uint32_t> present_depth() {
    CopyRequest r{};
    r.to_xfb = true;
    r.w = 640;
    r.h = 480;
    renderer::copy_efb(r, s);
    std::filesystem::path newest;
    for (const auto& e : std::filesystem::directory_iterator(g_shots))
        if (e.path().extension() == ".depth" && e.path() > newest) newest = e.path();
    std::ifstream f(newest, std::ios::binary);
    std::string magic;
    int w = 0, h = 0;
    f >> magic >> w >> h;
    f.get();
    std::vector<uint32_t> d(size_t(w) * h);
    f.read(reinterpret_cast<char*>(d.data()), std::streamsize(d.size() * 4));
    return d;
}

// What Parser::draw does to a vertex (the scalar path).
static void cpu_clip(const float pos[3], uint32_t pos_mtx, float out[4]) {
    const uint32_t m = pos_mtx * 4;
    auto xf = [&](uint32_t a) { float f; std::memcpy(&f, &s.xf[a], 4); return f; };
    float view[3];
    for (int r = 0; r < 3; ++r) view[r] = xf(m + r * 4 + 0) * pos[0] + xf(m + r * 4 + 1) * pos[1] + xf(m + r * 4 + 2) * pos[2] + xf(m + r * 4 + 3);
    const float p0 = xf(0x1020), p1 = xf(0x1021), p2 = xf(0x1022), p3 = xf(0x1023), p4 = xf(0x1024), p5 = xf(0x1025);
    float cx, cy, cz, cw;
    if (s.xf[0x1026] != 0) {
        cx = p0 * view[0] + p1; cy = p2 * view[1] + p3; cz = p4 * view[2] + p5; cw = 1.0f;
    } else {
        cx = p0 * view[0] + p1 * view[2]; cy = p2 * view[1] + p3 * view[2]; cz = p4 * view[2] + p5; cw = -view[2];
    }
    const float zgc = cw != 0.0f ? cz / cw : 0.0f;
    const float depth = (xf(0x101F) + zgc * xf(0x101C)) / 16777215.0f;
    out[0] = cx; out[1] = cy; out[2] = (2.0f * depth - 1.0f) * cw; out[3] = cw;
}

struct Tri {
    float pos[3][3];
    uint32_t mtx[3];
};

// The depth gradient of the triangle on the screen, in depth steps (of 2^24 - 1) per pixel, from the CPU's clip coordinates and the viewport of this
// check (640x480 pixels). 0 when a vertex is behind the eye or the triangle is edge-on: those keep the basic tolerance.
//
// The rasteriser snaps a vertex to a 1/256 pixel grid, so when the two paths' clip coordinates differ by one float ulp a vertex can land one grid step
// apart in one of them, which moves the depth at a pixel by the gradient times 1/256. On a flat triangle that is a step or two; on one that runs from
// the near to the far plane across 300 pixels (about 34000 steps a pixel) it is over a hundred. The tolerance follows the gradient.
static double depth_gradient(const Tri& t) {
    double p[3][3];
    for (int i = 0; i < 3; ++i) {
        float c[4];
        cpu_clip(t.pos[i], t.mtx[i], c);
        if (c[3] <= 0.0f) return 0.0;
        p[i][0] = double(c[0]) / c[3] * 320.0;
        p[i][1] = double(c[1]) / c[3] * 240.0;
        p[i][2] = (double(c[2]) / c[3] * 0.5 + 0.5) * 16777215.0;
    }
    const double ux = p[1][0] - p[0][0], uy = p[1][1] - p[0][1], uz = p[1][2] - p[0][2];
    const double vx = p[2][0] - p[0][0], vy = p[2][1] - p[0][1], vz = p[2][2] - p[0][2];
    const double nx = uy * vz - uz * vy, ny = uz * vx - ux * vz, nz = ux * vy - uy * vx;
    if (std::fabs(nz) < 1e-9) return 0.0;
    return std::hypot(nx / nz, ny / nz);
}

static void draw_cpu(const Tri& t) {
    float v[3 * 12] = {};
    for (int i = 0; i < 3; ++i) {
        cpu_clip(t.pos[i], t.mtx[i], &v[i * 12]);
        for (int k = 0; k < 8; ++k) v[i * 12 + 4 + k] = 1.0f;
    }
    ++s.gen;
    DrawCall call{kTriangles, 3, v};
    call.stride = 12;
    renderer::draw(call, s);
}

static uint32_t g_hserial = 0, g_pserial = 0;

static void draw_gpu(const Tri& t, bool palette, bool new_palette) {
    float v[3 * 7] = {};
    const uint32_t stride = palette ? 7 : 6;
    if (palette && new_palette) ++g_pserial;
    ++g_hserial;  // every draw here has constants of its own
    for (int i = 0; i < 3; ++i) {
        std::memcpy(&v[i * stride], t.pos[i], sizeof t.pos[i]);
        v[i * stride + 3] = xform_header_index(g_hserial);
        std::memset(&v[i * stride + 4], 255, 8);  // both colours white
        if (palette) v[i * stride + 6] = float(t.mtx[i]);
    }
    float d[kXformMaxVec4 * 4];
    uint32_t base_tex[8] = {};
    const uint32_t n = xform_constants(s, 0, base_tex, palette ? xform_palette_index(g_pserial) : -1, g_projection_x_scale.load(), d);
    if (palette && new_palette) xform_palette(s, d + 4 * n);
    ++s.gen;
    DrawCall call{kTriangles, 3, v};
    call.stride = stride;
    call.xform = true;
    call.has_pm = palette;
    call.new_palette = palette && new_palette;
    call.xsent = n;
    call.xvec4 = n + (call.new_palette ? uint32_t(kXformPaletteVec4) : 0u);
    call.hserial = g_hserial;
    call.pserial = g_pserial;
    call.xdata = d;
    renderer::draw(call, s);
}

int main() {
    if (!g_mem.init()) return 2;
    set_env("GCRECOMP_GPU_XFORM", "1");
    set_env("GP_SHOT_DEPTH", "1");
    g_shots = std::filesystem::temp_directory_path() / "gp_xform_check_frames";
    std::filesystem::remove_all(g_shots);
    std::filesystem::create_directories(g_shots);
    const std::string dir = g_shots.string();
    if (!renderer::init(640, 528, dir.c_str(), 0)) {
        std::fprintf(stderr, "cannot create a GL context (try SDL_VIDEO_DRIVER=offscreen)\n");
        return 2;
    }
    if (!gcrecomp::gp::g_gpu_xform) {
        std::fprintf(stderr, "this GL context cannot do GCRECOMP_GPU_XFORM (see the [GL] line)\n");
        return 2;
    }
    put(0x101A, 320); put(0x101B, -240); put(0x101D, 320); put(0x101E, 288);
    s.bp[0x20] = (342 << 12) | 342;
    s.bp[0x21] = ((342 + 639) << 12) | (342 + 527);
    s.bp[0xC0] = 10;
    s.bp[0xC1] = 5 << 4;
    s.bp[0xF6] = 4; s.bp[0xF7] = 14; s.bp[0xF8] = 4; s.bp[0xF9] = 14;
    s.bp[0xF3] = (7 << 16) | (7 << 19);
    s.bp[0x41] = 8 | 0x10 | (3u << 12);
    s.bp[0x40] = 1 | (7 << 1) | 0x10;  // depth test always, depth write: the depth of this draw alone
    s.xf[0x100E] = s.xf[0x100F] = s.xf[0x1010] = s.xf[0x1011] = 1;  // no lighting, the vertex colours
    LightingSetup setup;
    prepare_lighting(s.xf, setup);
    renderer::set_lighting(setup);

    int failures = 0;
    for (int mode = 0; mode < 3; ++mode) {  // 0: one matrix, 1: per-vertex indices (palette), 2: the same and the palette sent once
        const char* name = mode == 0 ? "one matrix" : mode == 1 ? "per-vertex matrix indices" : "per-vertex matrix indices, palette kept";
        uint64_t covered = 0, only_one = 0, lower = 0, equal = 0, higher = 0;  // GPU depth lower / equal / higher than the CPU's
        uint32_t worst = 0, worst_over = 0;  // the largest difference, and the largest one past what the triangle's depth gradient allows
        int self_bad = 0;
        const int scenes = 120;
        for (int scene = 0; scene < scenes; ++scene) {
            for (int m = 0; m < 8 && (mode != 2 || scene == 0); ++m) {  // matrices at rows 3m (mode 2: once)
                const uint32_t b = 3 * m * 4;
                for (int r = 0; r < 3; ++r)
                    for (int c = 0; c < 3; ++c) put(b + r * 4 + c, fl(-1, 1));
                put(b + 3, fl(-2, 2)); put(b + 7, fl(-2, 2)); put(b + 11, fl(-600, -20));
            }
            const bool ortho = scene % 4 == 3;
            s.xf[0x1026] = ortho ? 1 : 0;
            if (ortho) {
                put(0x1020, fl(0.2f, 1)); put(0x1021, fl(-0.3f, 0.3f)); put(0x1022, fl(0.2f, 1)); put(0x1023, fl(-0.3f, 0.3f));
                put(0x1024, fl(-0.05f, -0.001f)); put(0x1025, fl(-1.2f, -0.8f));
            } else {
                // The projection of the game's scenes (a 60 degree lens, near 20, far 20000) with some jitter.
                put(0x1020, fl(5, 7)); put(0x1021, fl(-0.2f, 0.2f)); put(0x1022, fl(7, 9)); put(0x1023, fl(-0.2f, 0.2f));
                put(0x1024, fl(-0.003f, -0.002f)); put(0x1025, fl(-60, -40));
            }
            if (scene % 2) { put(0x101F, 16777215.0f); put(0x101C, 16777215.0f); }  // what the game sets
            else { put(0x101F, 16777215.0f * fl(0, 0.5f)); put(0x101C, 16777215.0f * fl(0.3f, 1)); }
            Tri t;
            for (int i = 0; i < 3; ++i) {
                for (float& x : t.pos[i]) x = fl(-1, 1);
                t.mtx[i] = mode == 0 ? 0 : 3 * (next() % 8);
            }
            if (mode == 0)
                for (int i = 1; i < 3; ++i) t.mtx[i] = 0;
            const uint32_t allowed = 4 + uint32_t(std::ceil(depth_gradient(t) / 128.0));  // 4 steps, and two 1/256 pixel steps of the gradient
            clear_efb();
            draw_cpu(t);
            const std::vector<uint32_t> a = present_depth();
            clear_efb();
            draw_gpu(t, mode != 0, mode != 2 || scene == 0);  // mode 2: the palette is sent when the matrices changed, here once per scene
            if (mode == 2 && scene != 0) {
                // (the palette of this scene is new: XF memory changed)
            }
            const std::vector<uint32_t> b = present_depth();
            clear_efb();
            draw_gpu(t, mode != 0, mode != 2 || scene == 0);
            const std::vector<uint32_t> b2 = present_depth();
            if (b != b2) ++self_bad;
            for (size_t i = 0; i < a.size(); ++i) {
                const bool ca = a[i] < 16777215, cb = b[i] < 16777215;
                if (ca != cb) {
                    ++only_one;
                    continue;
                }
                if (!ca) continue;
                ++covered;
                const int d = int(b[i]) - int(a[i]);
                worst = std::max<uint32_t>(worst, uint32_t(std::abs(d)));
                if (uint32_t(std::abs(d)) > allowed) worst_over = std::max<uint32_t>(worst_over, uint32_t(std::abs(d)) - allowed);
                (d < 0 ? lower : d == 0 ? equal : higher)++;
            }
        }
        const bool ok = worst_over == 0 && self_bad == 0 && only_one * 2000 <= covered + 1;
        std::printf("%s %-42s %llu pixels drawn by both, worst depth difference %u steps, shader lower/equal/higher: %.1f%% / %.1f%% / %.1f%%, covered by only one path: %llu, repeat differs in %d scenes\n",
                    ok ? "ok  " : "FAIL", name, (unsigned long long)covered, worst, 100.0 * lower / std::max<uint64_t>(covered, 1), 100.0 * equal / std::max<uint64_t>(covered, 1),
                    100.0 * higher / std::max<uint64_t>(covered, 1), (unsigned long long)only_one, self_bad);
        if (!ok) ++failures;
    }
    renderer::shutdown();
    std::filesystem::remove_all(g_shots);
    return failures ? 1 : 0;
}
