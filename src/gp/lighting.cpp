// SPDX-License-Identifier: MIT
//
// GX vertex lighting. Register layouts follow the public GameCube documentation (YAGCD, "XF") and
// the GX SDK's documented semantics; the attenuation formulas follow Dolphin's documentation of
// the hardware (behavioral reference only, no Dolphin code is used).
//
// XF registers (word addresses):
//   0x0400-0x045F  normal matrices; matrix i is 3x3 row-major at 0x0400 + 3*i, i = position matrix
//                  index of the vertex (the SDK allocates ids 0, 3, 6, ...), masked to 5 bits
//   0x0600-0x067F  8 lights, 16 words each:
//                    +0..2 reserved
//                    +3    color, RGBA8 (R in the top byte)
//                    +4..6 angle attenuation a0 a1 a2 (float)
//                    +7..9 distance attenuation k0 k1 k2 (float)
//                    +10..12 position (view space; directional lights sit far away) or, for
//                            specular lights, the half-angle vector's source position
//                    +13..15 direction (spot axis, or the specular direction)
//   0x100A/0x100B  ambient color 0/1, RGBA8
//   0x100C/0x100D  material color 0/1, RGBA8
//   0x100E/0x100F  COLOR0CNTRL / COLOR1CNTRL (RGB), 0x1010/0x1011 ALPHA0CNTRL / ALPHA1CNTRL
//     channel control bits:
//       0     material source (0 = register, 1 = vertex color)
//       1     lighting enable
//       2-5   light mask for lights 0-3
//       6     ambient source (0 = register, 1 = vertex color)
//       7-8   diffuse function (0 none, 1 sign, 2 clamp)
//       9     attenuation enable
//       10    attenuation select (0 specular, 1 spotlight/distance)
//       11-14 light mask for lights 4-7
//     Bits 9-10 therefore read as: 0/2 = no attenuation (GX_AF_NONE), 1 = specular (GX_AF_SPEC),
//     3 = spot + distance (GX_AF_SPOT).
//
// Channel result with lighting enabled (GX documentation):
//   out = clamp(material * clamp(ambient + sum over enabled lights of light_color * attn * diffuse))
// The RGB channel uses the color control and the lights' RGB, the alpha channel uses the alpha
// control and the lights' alpha.
#include "lighting.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace gcrecomp::gp {

namespace {

float xf_f(const uint32_t* xf, uint32_t addr) {
    float f;
    std::memcpy(&f, &xf[addr], 4);
    return f;
}

void unpack_rgba8(uint32_t packed, float out[4]) {
    out[0] = ((packed >> 24) & 255) / 255.0f;
    out[1] = ((packed >> 16) & 255) / 255.0f;
    out[2] = ((packed >> 8) & 255) / 255.0f;
    out[3] = (packed & 255) / 255.0f;
}

float clamp01(float v) { return std::min(std::max(v, 0.0f), 1.0f); }

float dot(const float a[3], const float b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

enum AttnFunc : uint32_t { kAttnNone = 0, kAttnSpec = 1, kAttnNoneAlt = 2, kAttnSpot = 3 };
enum DiffuseFunc : uint32_t { kDiffNone = 0, kDiffSign = 1, kDiffClamp = 2 };

// Scalar light intensity (attenuation * diffuse) of one light at the vertex. Everything that does not depend on the vertex
// (the registers' floats, the normalised distance terms of a specular light) is in the factor, made once by prepare_lighting().
float light_factor(const LightingSetup::Factor& f, const float pos[3], const float normal[3]) {
    const float* a = f.a;
    const float* k = f.k;
    const uint32_t diffuse = f.diffuse;

    float to_light[3] = {f.pos[0] - pos[0], f.pos[1] - pos[1], f.pos[2] - pos[2]};
    const float dist2 = dot(to_light, to_light);
    const float dist = std::sqrt(dist2);
    if (dist > 0.0f) {
        for (float& c : to_light) c /= dist;
    }

    float attn = 1.0f;
    switch (f.attn) {
        case kAttnSpec: {
            // Specular: the "direction" is the half-angle axis; attenuation is a rational
            // function of N . H, and only facing lights contribute.
            const float n_l = dot(to_light, normal);
            const float x = n_l >= 0.0f ? std::max(0.0f, dot(f.dir, normal)) : 0.0f;
            const float num = a[0] + a[1] * x + a[2] * x * x;
            const float den = k[0] + k[1] * x + k[2] * x * x;
            attn = den != 0.0f ? num / den : 0.0f;
            break;
        }
        case kAttnSpot: {
            const float cos_angle = std::max(0.0f, dot(to_light, f.dir));
            const float cos_att = a[0] + a[1] * cos_angle + a[2] * cos_angle * cos_angle;
            const float dist_att = k[0] + k[1] * dist + k[2] * dist2;
            attn = dist_att != 0.0f ? std::max(0.0f, cos_att) / dist_att : 0.0f;
            break;
        }
        default:  // no attenuation
            if (dist == 0.0f) {
                // A light exactly at the vertex has no direction: use the normal (full diffuse).
                to_light[0] = normal[0];
                to_light[1] = normal[1];
                to_light[2] = normal[2];
            }
            break;
    }

    if (diffuse == kDiffNone) return attn;
    const float n_dot_l = dot(to_light, normal);
    return attn * (diffuse == kDiffClamp ? std::max(0.0f, n_dot_l) : n_dot_l);
}

}  // namespace

void prepare_lighting(const uint32_t* xf, LightingSetup& out) {
    for (uint32_t l = 0; l < 8; ++l) unpack_rgba8(xf[kXfLights + l * 16 + 3], out.light_color[l]);
    out.nfactors = 0;
    // The distinct (light, diffuse + attenuation bits) pairs the controls ask for: a light's intensity depends on nothing else
    // of the control, and games set the same bits on all four.
    uint8_t key_light[32], key_bits[32];
    for (uint32_t i = 0; i < 4; ++i) {
        const uint32_t channel = i >> 1;
        const bool alpha = i & 1;
        LightingSetup::Component& c = out.comp[i];
        const uint32_t ctrl = xf[(alpha ? kXfAlphaCtrl0 : kXfColorCtrl0) + channel];
        c.lit = (ctrl >> 1) & 1;
        c.vertex_material = ctrl & 1;
        c.vertex_ambient = (ctrl >> 6) & 1;
        c.first = alpha ? 3 : 0;
        c.count = alpha ? 1 : 3;
        c.nlights = 0;
        unpack_rgba8(xf[kXfMaterial0 + channel], c.material);
        unpack_rgba8(xf[kXfAmbient0 + channel], c.ambient);
        if (!c.lit) continue;
        const uint32_t mask = ((ctrl >> 2) & 0xF) | (((ctrl >> 11) & 0xF) << 4);
        const uint8_t fkey = uint8_t((ctrl >> 7) & 0xF);
        for (uint32_t l = 0; l < 8; ++l) {
            if (!((mask >> l) & 1)) continue;
            uint32_t f = 0;
            while (f < out.nfactors && !(key_light[f] == l && key_bits[f] == fkey)) ++f;
            if (f == out.nfactors) {
                key_light[f] = uint8_t(l);
                key_bits[f] = fkey;
                const uint32_t base = kXfLights + l * 16;
                LightingSetup::Factor& fa = out.factors[f];
                fa.diffuse = fkey & 3;
                fa.attn = (fkey >> 2) & 3;
                for (int k = 0; k < 3; ++k) {
                    fa.a[k] = xf_f(xf, base + 4 + k);
                    fa.k[k] = xf_f(xf, base + 7 + k);
                    fa.pos[k] = xf_f(xf, base + 10 + k);
                    fa.dir[k] = xf_f(xf, base + 13 + k);
                }
                if (fa.attn == kAttnSpec && fa.diffuse != kDiffNone) {
                    const float len = std::sqrt(dot(fa.k, fa.k));
                    if (len > 0.0f) {
                        for (float& c2 : fa.k) c2 /= len;
                    }
                }
                ++out.nfactors;
            }
            c.light[c.nlights] = uint8_t(l);
            c.factor[c.nlights] = uint8_t(f);
            ++c.nlights;
        }
    }
}

void light_vertex(const LightingSetup& setup, const float vertex_color[2][4], const float view_pos[3], const float normal[3],
                  float out[2][4]) {
    float factor[32];
    for (uint32_t f = 0; f < setup.nfactors; ++f) factor[f] = light_factor(setup.factors[f], view_pos, normal);
    for (uint32_t i = 0; i < 4; ++i) {
        const LightingSetup::Component& c = setup.comp[i];
        const float* vc = vertex_color[i >> 1];
        float* dst = out[i >> 1] + c.first;
        const float* mat = c.vertex_material ? vc : c.material;
        const int first = c.first, count = c.count;
        if (!c.lit) {
            for (int j = 0; j < count; ++j) dst[j] = mat[first + j];
            continue;
        }
        const float* amb = c.vertex_ambient ? vc : c.ambient;
        float sum[3] = {};
        for (int j = 0; j < count; ++j) sum[j] = amb[first + j];
        for (uint32_t n = 0; n < c.nlights; ++n) {
            const float f = factor[c.factor[n]];
            const float* color = setup.light_color[c.light[n]];
            for (int j = 0; j < count; ++j) sum[j] += color[first + j] * f;
        }
        for (int j = 0; j < count; ++j) dst[j] = clamp01(mat[first + j] * clamp01(sum[j]));
    }
}

void light_vertex(const uint32_t* xf, const float vertex_color[2][4], const float view_pos[3], const float normal[3], float out[2][4]) {
    LightingSetup setup;
    prepare_lighting(xf, setup);
    light_vertex(setup, vertex_color, view_pos, normal, out);
}

void transform_normal(const uint32_t* xf, uint32_t index, const float model_normal[3], float out[3]) {
    const uint32_t base = kXfNormalMatrices + (index & 31) * 3;
    for (int r = 0; r < 3; ++r) {
        out[r] = xf_f(xf, base + r * 3 + 0) * model_normal[0] + xf_f(xf, base + r * 3 + 1) * model_normal[1] +
                 xf_f(xf, base + r * 3 + 2) * model_normal[2];
    }
    const float len = std::sqrt(dot(out, out));
    if (len > 0.0f) {
        for (int r = 0; r < 3; ++r) out[r] /= len;
    }
}

}  // namespace gcrecomp::gp
