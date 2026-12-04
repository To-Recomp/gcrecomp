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

#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <emmintrin.h>
#define GCRECOMP_LIGHT_SSE2 1
#endif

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


#ifdef GCRECOMP_LIGHT_SSE2
namespace {

using V = __m128;
inline V splat(float x) { return _mm_set1_ps(x); }
inline V sel(V mask, V a, V b) { return _mm_or_ps(_mm_and_ps(mask, a), _mm_andnot_ps(mask, b)); }  // mask ? a : b
// std::max(a, b) is (a < b) ? b : a and std::min(a, b) is (b < a) ? b : a: not maxps / minps, which differ on NaN and on +-0.
inline V std_max(V a, V b) { return sel(_mm_cmplt_ps(a, b), b, a); }
inline V std_min(V a, V b) { return sel(_mm_cmplt_ps(b, a), b, a); }
inline V clamp01v(V v) { return std_min(std_max(v, _mm_setzero_ps()), splat(1.0f)); }
inline V dotv(const V a[3], const V b[3]) { return _mm_add_ps(_mm_add_ps(_mm_mul_ps(a[0], b[0]), _mm_mul_ps(a[1], b[1])), _mm_mul_ps(a[2], b[2])); }
inline V quad(float a, float b, float c, float d) { return _mm_set_ps(d, c, b, a); }

// light_factor() for four vertices.
V light_factor4(const LightingSetup::Factor& f, const V pos[3], const V normal[3]) {
    const V zero = _mm_setzero_ps();
    V to_light[3] = {_mm_sub_ps(splat(f.pos[0]), pos[0]), _mm_sub_ps(splat(f.pos[1]), pos[1]), _mm_sub_ps(splat(f.pos[2]), pos[2])};
    const V dist2 = dotv(to_light, to_light);
    const V dist = _mm_sqrt_ps(dist2);
    const V positive = _mm_cmpgt_ps(dist, zero);
    for (V& c : to_light) c = sel(positive, _mm_div_ps(c, dist), c);

    V attn = splat(1.0f);
    switch (f.attn) {
        case kAttnSpec: {
            const V dir[3] = {splat(f.dir[0]), splat(f.dir[1]), splat(f.dir[2])};
            const V n_l = dotv(to_light, normal);
            const V x = sel(_mm_cmpge_ps(n_l, zero), std_max(zero, dotv(dir, normal)), zero);
            const V num = _mm_add_ps(_mm_add_ps(splat(f.a[0]), _mm_mul_ps(splat(f.a[1]), x)), _mm_mul_ps(_mm_mul_ps(splat(f.a[2]), x), x));
            const V den = _mm_add_ps(_mm_add_ps(splat(f.k[0]), _mm_mul_ps(splat(f.k[1]), x)), _mm_mul_ps(_mm_mul_ps(splat(f.k[2]), x), x));
            attn = sel(_mm_cmpneq_ps(den, zero), _mm_div_ps(num, den), zero);
            break;
        }
        case kAttnSpot: {
            const V dir[3] = {splat(f.dir[0]), splat(f.dir[1]), splat(f.dir[2])};
            const V cos_angle = std_max(zero, dotv(to_light, dir));
            const V cos_att = _mm_add_ps(_mm_add_ps(splat(f.a[0]), _mm_mul_ps(splat(f.a[1]), cos_angle)), _mm_mul_ps(_mm_mul_ps(splat(f.a[2]), cos_angle), cos_angle));
            const V dist_att = _mm_add_ps(_mm_add_ps(splat(f.k[0]), _mm_mul_ps(splat(f.k[1]), dist)), _mm_mul_ps(splat(f.k[2]), dist2));
            attn = sel(_mm_cmpneq_ps(dist_att, zero), _mm_div_ps(std_max(zero, cos_att), dist_att), zero);
            break;
        }
        default: {
            const V at_vertex = _mm_cmpeq_ps(dist, zero);  // a light exactly at the vertex has no direction: the normal (full diffuse)
            for (int i = 0; i < 3; ++i) to_light[i] = sel(at_vertex, normal[i], to_light[i]);
            break;
        }
    }
    if (f.diffuse == kDiffNone) return attn;
    const V n_dot_l = dotv(to_light, normal);
    return _mm_mul_ps(attn, f.diffuse == kDiffClamp ? std_max(zero, n_dot_l) : n_dot_l);
}

}  // namespace

void light_vertex4(const LightingSetup& setup, int n, const float vertex_color[4][2][4], const float view_pos[4][3], const float normal[4][3],
                   float* const out[4]) {
    // Lanes past n repeat the last vertex (their results are not stored).
    int lane[4];
    for (int i = 0; i < 4; ++i) lane[i] = i < n ? i : n - 1;
    V pos[3], nrm[3];
    for (int c = 0; c < 3; ++c) {
        pos[c] = quad(view_pos[lane[0]][c], view_pos[lane[1]][c], view_pos[lane[2]][c], view_pos[lane[3]][c]);
        nrm[c] = quad(normal[lane[0]][c], normal[lane[1]][c], normal[lane[2]][c], normal[lane[3]][c]);
    }
    V factor[32];
    for (uint32_t f = 0; f < setup.nfactors; ++f) factor[f] = light_factor4(setup.factors[f], pos, nrm);
    // The four components (RGB, A) of each channel as vectors over the vertices: a 4x4 transpose gives one RGBA vector per vertex.
    V comp[2][4];
    for (uint32_t i = 0; i < 4; ++i) {
        const LightingSetup::Component& c = setup.comp[i];
        const int ch = int(i >> 1), first = c.first, count = c.count;
        for (int j = 0; j < count; ++j) {
            const int k = first + j;
            const V vc = quad(vertex_color[lane[0]][ch][k], vertex_color[lane[1]][ch][k], vertex_color[lane[2]][ch][k], vertex_color[lane[3]][ch][k]);
            const V mat = c.vertex_material ? vc : splat(c.material[k]);
            V value;
            if (!c.lit) {
                value = mat;
            } else {
                V sum = c.vertex_ambient ? vc : splat(c.ambient[k]);
                for (uint32_t m = 0; m < c.nlights; ++m) sum = _mm_add_ps(sum, _mm_mul_ps(splat(setup.light_color[c.light[m]][k]), factor[c.factor[m]]));
                value = clamp01v(_mm_mul_ps(mat, clamp01v(sum)));
            }
            comp[ch][k] = value;
        }
    }
    for (int ch = 0; ch < 2; ++ch) {
        V r0 = comp[ch][0], r1 = comp[ch][1], r2 = comp[ch][2], r3 = comp[ch][3];
        _MM_TRANSPOSE4_PS(r0, r1, r2, r3);
        const V rows[4] = {r0, r1, r2, r3};
        for (int v = 0; v < n; ++v) _mm_storeu_ps(out[v] + ch * 4, rows[v]);
    }
}
#else
void light_vertex4(const LightingSetup& setup, int n, const float vertex_color[4][2][4], const float view_pos[4][3], const float normal[4][3],
                   float* const out[4]) {
    for (int v = 0; v < n; ++v) light_vertex(setup, vertex_color[v], view_pos[v], normal[v], reinterpret_cast<float(*)[4]>(out[v]));
}
#endif

void pack_lighting(const LightingSetup& setup, LightingUniforms& out) {
    out = LightingUniforms();  // the unused entries are zero: two equal lightings pack to equal bytes
    out.nfactors = int32_t(setup.nfactors);
    for (uint32_t f = 0; f < setup.nfactors; ++f) {
        const LightingSetup::Factor& fa = setup.factors[f];
        float* r0 = out.fa[4 * f];
        float* r1 = out.fa[4 * f + 1];
        float* r2 = out.fa[4 * f + 2];
        float* r3 = out.fa[4 * f + 3];
        for (int k = 0; k < 3; ++k) {
            r0[k] = fa.a[k];
            r1[k] = fa.k[k];
            r2[k] = fa.pos[k];
            r3[k] = fa.dir[k];
        }
        r0[3] = float(fa.attn);
        r1[3] = float(fa.diffuse);
        r2[3] = r3[3] = 0.0f;
    }
    for (int l = 0; l < 8; ++l)
        for (int k = 0; k < 4; ++k) out.lcolor[l][k] = setup.light_color[l][k];
    for (int i = 0; i < 4; ++i) {
        const LightingSetup::Component& c = setup.comp[i];
        out.cmeta[i][0] = (c.lit ? 1 : 0) | (c.vertex_material ? 2 : 0) | (c.vertex_ambient ? 4 : 0);
        out.cmeta[i][1] = c.nlights;
        out.cmeta[i][2] = c.first;
        out.cmeta[i][3] = c.count;
        for (int k = 0; k < 4; ++k) {
            out.cmat[i][k] = c.material[k];
            out.camb[i][k] = c.ambient[k];
        }
        for (int n = 0; n < 8; ++n) {
            out.clf[i * 8 + n][0] = c.light[n];
            out.clf[i * 8 + n][1] = c.factor[n];
            out.clf[i * 8 + n][2] = out.clf[i * 8 + n][3] = 0;
        }
    }
}

// The vertex shader's lighting, written as it is there (gl_renderer.cpp kLightingGlsl).
void light_vertex_packed(const LightingUniforms& u, const float vertex_color[2][4], const float view_pos[3], const float normal[3], float out[2][4]) {
    float factor[32];
    for (int f = 0; f < u.nfactors; ++f) {
        const float* A = u.fa[4 * f];
        const float* K = u.fa[4 * f + 1];
        const float* fpos = u.fa[4 * f + 2];
        const float* fdir = u.fa[4 * f + 3];
        const int attn_fn = int(A[3]), diffuse = int(K[3]);
        float tl[3] = {fpos[0] - view_pos[0], fpos[1] - view_pos[1], fpos[2] - view_pos[2]};
        const float dist2 = tl[0] * tl[0] + tl[1] * tl[1] + tl[2] * tl[2];
        const float dist = std::sqrt(dist2);
        if (dist > 0.0f) {
            tl[0] /= dist;
            tl[1] /= dist;
            tl[2] /= dist;
        }
        auto dot3 = [](const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
        float attn = 1.0f;
        if (attn_fn == kAttnSpec) {
            const float n_l = dot3(tl, normal);
            const float x = n_l >= 0.0f ? std::max(0.0f, dot3(fdir, normal)) : 0.0f;
            const float num = A[0] + A[1] * x + A[2] * x * x;
            const float den = K[0] + K[1] * x + K[2] * x * x;
            attn = den != 0.0f ? num / den : 0.0f;
        } else if (attn_fn == kAttnSpot) {
            const float cos_angle = std::max(0.0f, dot3(tl, fdir));
            const float cos_att = A[0] + A[1] * cos_angle + A[2] * cos_angle * cos_angle;
            const float dist_att = K[0] + K[1] * dist + K[2] * dist2;
            attn = dist_att != 0.0f ? std::max(0.0f, cos_att) / dist_att : 0.0f;
        } else if (dist == 0.0f) {
            tl[0] = normal[0];
            tl[1] = normal[1];
            tl[2] = normal[2];
        }
        if (diffuse == kDiffNone) {
            factor[f] = attn;
        } else {
            const float ndl = dot3(tl, normal);
            factor[f] = attn * (diffuse == kDiffClamp ? std::max(0.0f, ndl) : ndl);
        }
    }
    for (int i = 0; i < 4; ++i) {
        const int ch = i >> 1;
        const int32_t flags = u.cmeta[i][0], nlights = u.cmeta[i][1], first = u.cmeta[i][2], count = u.cmeta[i][3];
        for (int j = 0; j < count; ++j) {
            const int k = first + j;
            const float mat = (flags & 2) ? vertex_color[ch][k] : u.cmat[i][k];
            float value;
            if (!(flags & 1)) {
                value = mat;
            } else {
                float sum = (flags & 4) ? vertex_color[ch][k] : u.camb[i][k];
                for (int n = 0; n < nlights; ++n) sum += u.lcolor[u.clf[i * 8 + n][0]][k] * factor[u.clf[i * 8 + n][1]];
                value = clamp01(mat * clamp01(sum));
            }
            out[ch][k] = value;
        }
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

#ifdef GCRECOMP_LIGHT_SSE2
void transform_normal4(const uint32_t* xf, int n, const uint32_t index[4], const float model_normal[4][3], float out[4][3]) {
    int lane[4];
    for (int i = 0; i < 4; ++i) lane[i] = i < n ? i : n - 1;
    const V zero = _mm_setzero_ps();
    V nrm[3];
    for (int c = 0; c < 3; ++c) nrm[c] = quad(model_normal[lane[0]][c], model_normal[lane[1]][c], model_normal[lane[2]][c], model_normal[lane[3]][c]);
    uint32_t base[4];
    for (int i = 0; i < 4; ++i) base[i] = kXfNormalMatrices + (index[lane[i]] & 31) * 3;
    const bool same = base[0] == base[1] && base[0] == base[2] && base[0] == base[3];
    V r[3];
    for (int row = 0; row < 3; ++row) {
        V m[3];
        for (int c = 0; c < 3; ++c) {
            const uint32_t o = uint32_t(row * 3 + c);
            m[c] = same ? splat(xf_f(xf, base[0] + o)) : quad(xf_f(xf, base[0] + o), xf_f(xf, base[1] + o), xf_f(xf, base[2] + o), xf_f(xf, base[3] + o));
        }
        r[row] = _mm_add_ps(_mm_add_ps(_mm_mul_ps(m[0], nrm[0]), _mm_mul_ps(m[1], nrm[1])), _mm_mul_ps(m[2], nrm[2]));
    }
    const V len = _mm_sqrt_ps(dotv(r, r));
    const V positive = _mm_cmpgt_ps(len, zero);
    alignas(16) float res[3][4];
    for (int row = 0; row < 3; ++row) _mm_store_ps(res[row], sel(positive, _mm_div_ps(r[row], len), r[row]));
    for (int v = 0; v < n; ++v)
        for (int row = 0; row < 3; ++row) out[v][row] = res[row][v];
}
#else
void transform_normal4(const uint32_t* xf, int n, const uint32_t index[4], const float model_normal[4][3], float out[4][3]) {
    for (int v = 0; v < n; ++v) transform_normal(xf, index[v], model_normal[v], out[v]);
}
#endif

}  // namespace gcrecomp::gp
