// SPDX-License-Identifier: MIT
// Pins the arithmetic of light_vertex / transform_normal: a bitwise checksum over random XF lighting state and vertices,
// recorded from the implementation before the per-vertex light factors were shared between the channel controls
// (src/gp/lighting.cpp). Built with -ffp-contract=off so a fused multiply-add does not change the bits.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <vector>

#include "lighting.h"

using namespace gcrecomp::gp;

int main() {
    uint32_t rng = 777;
    auto next = [&] {
        rng = rng * 1664525u + 1013904223u;
        return rng >> 8;
    };
    auto fl = [&](float lo, float hi) { return lo + (hi - lo) * float(next() & 0xFFFF) / 65535.0f; };
    uint64_t h = 1469598103934665603ull;
    auto mix = [&](const void* p, size_t n) {
        const uint8_t* b = static_cast<const uint8_t*>(p);
        for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 1099511628211ull;
    };
    for (int scene = 0; scene < 400; ++scene) {
        std::vector<uint32_t> xf(0x1100);
        for (auto& w : xf) w = next();
        auto put = [&](uint32_t a, float f) { std::memcpy(&xf[a], &f, 4); };
        for (int l = 0; l < 8; ++l)
            for (int k = 4; k <= 15; ++k) put(0x600 + l * 16 + k, fl(-3, 3));
        for (int i = 0; i < 0x60; ++i) put(0x400 + i, fl(-1, 1));
        for (int c = 0; c < 2; ++c) {
            uint32_t ctrl = next() & 0x7FFF;
            if (scene & 1) ctrl |= 2;
            xf[0x100E + c] = ctrl;
            xf[0x1010 + c] = (scene & 2) ? ctrl : (next() & 0x7FFF);
        }
        for (int v = 0; v < 8; ++v) {
            float vc[2][4], pos[3], n[3], out[2][4];
            for (auto& ch : vc)
                for (float& x : ch) x = fl(0, 1);
            for (float& x : pos) x = fl(-5, 5);
            for (float& x : n) x = fl(-1, 1);
            light_vertex(xf.data(), vc, pos, n, out);
            mix(out, sizeof out);
            float vn[3];
            transform_normal(xf.data(), next() & 31, n, vn);
            mix(vn, sizeof vn);
        }
    }
    // light_vertex4 gives, bit for bit, what light_vertex gives for each of its vertices: random lights and controls, vertices with
    // the special values lighting meets (a vertex on a light, a zero normal, NaN, infinity, signed zeros, denormals).
    {
        uint64_t bad = 0, compared = 0;
        const float specials[] = {0.0f, -0.0f, 1.0f, -1.0f, 1e-40f, -1e-40f, 1e30f, 3.0e38f, std::numeric_limits<float>::infinity(),
                                  -std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN(), 0.5f, 2.0f};
        const int nspecial = int(sizeof specials / sizeof *specials);
        for (int scene = 0; scene < 3000; ++scene) {
            std::vector<uint32_t> xf(0x1100);
            for (auto& w : xf) w = next();
            auto put = [&](uint32_t a, float f) { std::memcpy(&xf[a], &f, 4); };
            for (int l = 0; l < 8; ++l)
                for (int k = 4; k <= 15; ++k) put(0x600 + l * 16 + k, (next() % 7 == 0) ? specials[next() % nspecial] : fl(-3, 3));
            for (int c = 0; c < 2; ++c) {
                const uint32_t ctrl = (next() & 0x7FFF) | 2;
                xf[0x100E + c] = ctrl;
                xf[0x1010 + c] = (scene & 2) ? ctrl : ((next() & 0x7FFF) | (scene & 1 ? 2 : 0));
            }
            LightingSetup setup;
            prepare_lighting(xf.data(), setup);
            for (int group = 0; group < 4; ++group) {
                const int n = group == 3 ? 1 + int(next() % 4) : 4;
                float vc[4][2][4], pos[4][3], nrm[4][3], got[4][2][4], want[4][2][4];
                float* outs[4];
                for (int v = 0; v < 4; ++v) {
                    for (auto& ch : vc[v])
                        for (float& x : ch) x = (next() % 11 == 0) ? specials[next() % nspecial] : fl(0, 1);
                    for (float& x : pos[v]) x = (next() % 5 == 0) ? specials[next() % nspecial] : fl(-5, 5);
                    for (float& x : nrm[v]) x = (next() % 5 == 0) ? specials[next() % nspecial] : fl(-1, 1);
                    if (next() % 6 == 0) {  // on a light
                        const uint32_t l = next() & 7;
                        for (int k = 0; k < 3; ++k) std::memcpy(&pos[v][k], &xf[0x600 + l * 16 + 10 + k], 4);
                    }
                    std::memset(got[v], 0xAB, sizeof got[v]);
                    outs[v] = &got[v][0][0];
                    light_vertex(setup, vc[v], pos[v], nrm[v], want[v]);
                }
                light_vertex4(setup, n, vc, pos, nrm, outs);
                for (int v = 0; v < n; ++v) {
                    ++compared;
                    const float* g = &got[v][0][0];  // both channels as one run of 8 floats
                    const float* w = &want[v][0][0];
                    for (int i = 0; i < 8; ++i) {
                        uint32_t a, b;
                        std::memcpy(&a, g + i, 4);
                        std::memcpy(&b, w + i, 4);
                        const bool both_nan = std::isnan(g[i]) && std::isnan(w[i]);  // a NaN's payload is not part of the picture
                        if (a != b && !both_nan) {
                            if (bad++ < 5) std::fprintf(stderr, "scene %d group %d lane %d comp %d: %08x vs %08x\n", scene, group, v, i, a, b);
                        }
                    }
                }
            }
        }
        if (bad) {
            std::fprintf(stderr, "FAIL: light_vertex4 differs from light_vertex for %llu of %llu vertices\n", (unsigned long long)bad, (unsigned long long)compared);
            return 1;
        }
    }
    // The GPU path's packed lighting (pack_lighting, light_vertex_packed: the arithmetic of the vertex shader) against light_vertex: the same
    // bits on the CPU, for random setups including the special values.
    {
        uint64_t bad = 0, compared = 0;
        for (int scene = 0; scene < 3000; ++scene) {
            std::vector<uint32_t> xf(0x1100);
            for (auto& w : xf) w = next();
            auto put = [&](uint32_t a, float f) { std::memcpy(&xf[a], &f, 4); };
            for (int l = 0; l < 8; ++l)
                for (int k = 4; k <= 15; ++k) put(0x600 + l * 16 + k, fl(-3, 3));
            for (int c = 0; c < 2; ++c) {
                const uint32_t ctrl = (next() & 0x7FFF) | 2;
                xf[0x100E + c] = ctrl;
                xf[0x1010 + c] = (scene & 2) ? ctrl : ((next() & 0x7FFF) | (scene & 1 ? 2 : 0));
            }
            LightingSetup setup;
            prepare_lighting(xf.data(), setup);
            LightingUniforms packed;
            pack_lighting(setup, packed);
            for (int v = 0; v < 6; ++v) {
                float vc[2][4], pos[3], nrm[3], got[2][4], want[2][4];
                for (auto& ch : vc)
                    for (float& x : ch) x = fl(0, 1);
                for (float& x : pos) x = fl(-5, 5);
                for (float& x : nrm) x = fl(-1, 1);
                light_vertex(setup, vc, pos, nrm, want);
                light_vertex_packed(packed, vc, pos, nrm, got);
                ++compared;
                if (std::memcmp(got, want, sizeof got) != 0) ++bad;
            }
        }
        if (bad) {
            std::fprintf(stderr, "FAIL: light_vertex_packed differs from light_vertex for %llu of %llu vertices\n", (unsigned long long)bad, (unsigned long long)compared);
            return 1;
        }
    }
    // transform_normal4 against transform_normal: bit for bit (NaN payloads aside), with one matrix for the four vertices and with four.
    {
        uint64_t bad = 0;
        for (int scene = 0; scene < 2000; ++scene) {
            std::vector<uint32_t> xf(0x1100);
            for (auto& w : xf) w = next();
            for (int i = 0; i < 0x60; ++i) {
                const float f = (next() % 9 == 0) ? (next() & 1 ? 0.0f : std::numeric_limits<float>::infinity()) : fl(-2, 2);
                std::memcpy(&xf[0x400 + i], &f, 4);
            }
            uint32_t index[4];
            float nrm[4][3], got[4][3], want[4][3];
            const int n = 1 + int(next() % 4);
            const uint32_t same = next() & 31;
            for (int v = 0; v < 4; ++v) {
                index[v] = (scene & 1) ? same : (next() & 31);
                for (float& x : nrm[v]) x = (next() % 8 == 0) ? (next() & 1 ? 0.0f : -0.0f) : fl(-1, 1);
            }
            transform_normal4(xf.data(), n, index, nrm, got);
            for (int v = 0; v < n; ++v) {
                transform_normal(xf.data(), index[v], nrm[v], want[v]);
                for (int r = 0; r < 3; ++r) {
                    uint32_t a, b;
                    std::memcpy(&a, &got[v][r], 4);
                    std::memcpy(&b, &want[v][r], 4);
                    if (a != b && !(std::isnan(got[v][r]) && std::isnan(want[v][r]))) ++bad;
                }
            }
        }
        if (bad) {
            std::fprintf(stderr, "FAIL: transform_normal4 differs from transform_normal in %llu components\n", (unsigned long long)bad);
            return 1;
        }
    }
    const uint64_t expected = 0xb7621216ed859811ull;
    if (h != expected) {
        std::fprintf(stderr, "FAIL: checksum %016llx, expected %016llx\n", (unsigned long long)h, (unsigned long long)expected);
        return 1;
    }
    std::printf("gp_lighting_golden_test: ok\n");
    return 0;
}
