// SPDX-License-Identifier: MIT
//
// GX vertex lighting: the XF color and alpha channels. Self-contained (no GP state, no display) so
// it can be unit-tested with synthetic XF memory.
#pragma once

#include <cstdint>

namespace gcrecomp::gp {

// XF register addresses used by the lighting unit.
constexpr uint32_t kXfNormalMatrices = 0x0400;  // 3 words per matrix index, 3x3 row-major
constexpr uint32_t kXfLights = 0x0600;          // 8 lights of 16 words
constexpr uint32_t kXfAmbient0 = 0x100A;        // + channel: ambient color, RGBA8
constexpr uint32_t kXfMaterial0 = 0x100C;       // + channel: material color, RGBA8
constexpr uint32_t kXfColorCtrl0 = 0x100E;      // + channel: color (RGB) channel control
constexpr uint32_t kXfAlphaCtrl0 = 0x1010;      // + channel: alpha channel control

// What the XF lighting registers say, decoded once for many vertices: the channel controls, material and ambient colors,
// the lights used (position, direction, colors, attenuation terms) and the distinct light intensities (light, diffuse and
// attenuation function) the four channel controls need. It depends only on XF 0x0600-0x067F (lights), 0x100A-0x1011
// (ambient, material, channel controls): rebuild it with prepare_lighting() after any of those changes, not per vertex.
struct LightingSetup {
    // A light intensity: attenuation * diffuse of one light under one (diffuse function, attenuation function) pair.
    struct Factor {
        uint8_t attn;     // attenuation function (control bits 9-10): 0 none, 1 specular, 2 none, 3 spot + distance
        uint8_t diffuse;  // diffuse function (control bits 7-8)
        float a[3];       // angle attenuation a0 a1 a2
        float k[3];       // distance attenuation k0 k1 k2 (for specular: normalised when the diffuse function is not "none")
        float pos[3];
        float dir[3];
    };
    // One channel control: color RGB or alpha of channel 0 or 1.
    struct Component {
        bool lit;              // lighting enabled (control bit 1)
        bool vertex_material;  // material source is the vertex color
        bool vertex_ambient;
        uint8_t first, count;  // 0, 3 for RGB; 3, 1 for alpha
        uint8_t nlights;       // lights enabled in the control, in light order
        uint8_t light[8];      // their indices
        uint8_t factor[8];     // the entry of `factors` of each
        float material[4];     // register material and ambient colors (RGBA, 0..1), used where the source is not the vertex
        float ambient[4];
    };
    Component comp[4];       // color 0 RGB, alpha 0, color 1 RGB, alpha 1
    uint32_t nfactors = 0;   // the entries of `factors` in use
    Factor factors[32];
    float light_color[8][4];  // RGBA of each light, 0..1
};

// The lighting state laid out for the GPU path (GCRECOMP_GPU_LIGHT): the uniforms of the vertex shader in gl_renderer.cpp, which reads
// exactly this. pack_lighting() fills it from a LightingSetup; light_vertex_packed() is the same arithmetic as the shader, in the same
// order, on the packed data (the unit test compares it with light_vertex, which tests the packing and the shader's algorithm; the
// GL result differs from it only by what the GPU does to a float operation).
struct LightingUniforms {
    int32_t nfactors = 0;
    // Factor f: fa[4f] = (a0, a1, a2, attenuation function), fa[4f+1] = (k0, k1, k2, diffuse function), fa[4f+2] = position,
    // fa[4f+3] = direction.
    float fa[32 * 4][4] = {};
    float lcolor[8][4] = {};      // light colours, RGBA 0..1
    int32_t cmeta[4][4] = {};     // per channel control: flags (1 lit, 2 vertex material, 4 vertex ambient), lights, first component, components
    float cmat[4][4] = {}, camb[4][4] = {};  // material and ambient registers
    int32_t clf[32][4] = {};      // [control * 8 + n] = (light, factor) of the n-th light of the control
};
void pack_lighting(const LightingSetup& setup, LightingUniforms& out);
void light_vertex_packed(const LightingUniforms& u, const float vertex_color[2][4], const float view_pos[3], const float normal[3], float out[2][4]);

// Decodes XF lighting state (see LightingSetup).
void prepare_lighting(const uint32_t* xf, LightingSetup& out);

// Light colors for the two channels of one vertex.
//   setup         prepare_lighting() of the XF memory
//   vertex_color  per-channel vertex color (RGBA 0..1), used where the control selects the vertex
//                 as source for material or ambient
//   view_pos      vertex position after the position matrix (view space; light positions are too)
//   normal        unit normal in view space (see transform_normal)
//   out           resulting RGBA per channel
// With lighting disabled in a control register the material source passes through unchanged.
void light_vertex(const LightingSetup& setup, const float vertex_color[2][4], const float view_pos[3], const float normal[3],
                  float out[2][4]);

// Up to four vertices at once, bit for bit what `n` calls of light_vertex(setup, ...) give (the SSE2 version does each operation
// of the scalar one on four vertices at a time, in the same order; the selects reproduce std::min / std::max, NaNs and signed
// zeros included). vertex_color[i], view_pos[i], normal[i] are those of vertex i; out[i] points at its two RGBA channels.
void light_vertex4(const LightingSetup& setup, int n, const float vertex_color[4][2][4], const float view_pos[4][3], const float normal[4][3],
                   float* const out[4]);

// The same from XF memory (xf: at least 0x1100 words; floats are stored as their bit patterns): prepares and lights one vertex.
void light_vertex(const uint32_t* xf, const float vertex_color[2][4], const float view_pos[3], const float normal[3], float out[2][4]);

// transform_normal() for up to four vertices (index[i], model_normal[i] -> out[i]), bit for bit, four at a time (SSE2).
void transform_normal4(const uint32_t* xf, int n, const uint32_t index[4], const float model_normal[4][3], float out[4][3]);

// Transforms a model-space normal by the 3x3 normal matrix `index` (the vertex's position matrix
// index) and normalizes it.
void transform_normal(const uint32_t* xf, uint32_t index, const float model_normal[3], float out[3]);

}  // namespace gcrecomp::gp
