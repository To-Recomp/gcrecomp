// SPDX-License-Identifier: MIT
//
// GP command stream parser and vertex decoder: parses what the SDK's GX functions write to the write-gather pipe, keeps the
// CP/XF/BP register state, decodes vertices and hands primitives to the renderer.
//
// Register layouts follow the public GameCube documentation (YAGCD) and Dolphin's
// documentation of the same hardware. No Dolphin code is used.
#include "gcrecomp/gp/gp.h"

#include <algorithm>
#include <cmath>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <chrono>
#include <memory>
#include <thread>
#include <vector>
#include <string>

#include "gcrecomp/bench.h"
#include "gcrecomp/runtime.h"
#include "gp_internal.h"
#include "gp_pipeline.h"
#include "gp_queue.h"
#include "diag.h"
#include "efb_copy.h"
#include "gp_decode.h"
#include "gp_guard.h"
#include "gp_record.h"
#include "lighting.h"

#if defined(__GNUC__) || defined(__clang__)
#define GCRECOMP_PARSER_UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#define GCRECOMP_PARSER_UNLIKELY(x) (x)
#endif

namespace gcrecomp::gp {

float State::xf_float(uint32_t addr) const {
    float f;
    std::memcpy(&f, &xf[addr], 4);
    return f;
}

uint32_t xform_constants(const State& s, uint32_t base_pos_mtx, const uint32_t base_tex_mtx[8], int palette_index, float wide, float* d) {
    const uint32_t ntexgens = std::min<uint32_t>(s.bp[0x00] & 0xF, 8);
    const bool own = palette_index < 0;
    for (uint32_t k = 0; k < 12; ++k) d[k] = own ? s.xf_float(base_pos_mtx * 4 + k) : 0.0f;
    for (uint32_t r = 0; r < 3; ++r) {
        for (uint32_t c = 0; c < 3; ++c) d[12 + r * 4 + c] = own ? s.xf_float(0x400 + (base_pos_mtx & 31) * 3 + r * 3 + c) : 0.0f;
        d[12 + r * 4 + 3] = 0.0f;
    }
    d[24] = s.xf_float(0x1020) * wide, d[25] = s.xf_float(0x1021) * wide, d[26] = s.xf_float(0x1022), d[27] = s.xf_float(0x1023);
    d[28] = s.xf_float(0x1024), d[29] = s.xf_float(0x1025), d[30] = s.xf_float(0x101F), d[31] = s.xf_float(0x101C);  // projection, far, z range
    d[32] = s.xf[0x1026] == 0 ? 0.0f : wide < 1.0f ? 2.0f + wide : 1.0f, d[33] = float(ntexgens), d[34] = 16777215.0f, d[35] = float(palette_index);
    for (uint32_t i = 0; i < ntexgens; ++i) {
        const uint32_t info = s.xf[0x1040 + i];
        float* g = d + 36 + 16 * i;
        g[0] = float((info >> 7) & 0x1F), g[1] = ((info >> 1) & 1) ? 1.0f : 0.0f, g[2] = 0.0f, g[3] = 0.0f;
        for (uint32_t k = 0; k < 12; ++k) g[4 + k] = s.xf_float(base_tex_mtx[i] * 4 + k);
    }
    return 9 + 4 * ntexgens;
}

void xform_palette(const State& s, float* d) {
    std::memcpy(d, s.xf, 264 * sizeof(uint32_t));
    std::memcpy(d + 4 * 66, s.xf + 0x400, 104 * sizeof(uint32_t));
}

Stats g_stats;
RenderStats g_render_stats;
State g_state;
std::atomic<float> g_projection_x_scale{1.0f};
std::atomic<bool> g_remove_depth_blur{false};
std::atomic<uint64_t> g_frames{0};
std::atomic<long> g_trace_request{-1};  // request_trace_frame(): the frame to trace, overrides GP_TRACE_FRAME
bool g_graphics = false;

bool g_compact_vertices = false;
bool g_gpu_light = false;
bool g_gpu_xform = false;
uint32_t g_xform_slots = 16384, g_xform_palette_slots = 2048;
std::string (*g_timeline_text)() = nullptr;  // bench.cpp's frame timeline, when GCRECOMP_BENCH is set

namespace {

bool g_hash_vertices = false;
uint64_t g_vertex_hash = 0xcbf29ce484222325ull;

// FNV-1a over 32-bit words: what a draw handed to the renderer, folded into g_vertex_hash. Any NaN counts as one value (which
// payload a NaN keeps depends on the operand order the compiler picked).
// A compact vertex (DrawCall::stride) is hashed as the full vertex it stands for: the texcoord sets it leaves out are (0, 0, 1).
void hash_draw(Primitive prim, uint32_t count, const float* vertices, uint32_t stride, bool gpu_light, bool xform = false) {
    uint64_t h = g_vertex_hash;
    h = (h ^ uint32_t(prim)) * 0x100000001b3ull;
    h = (h ^ count) * 0x100000001b3ull;
    auto fold = [&h](uint32_t word) { h = (h ^ word) * 0x100000001b3ull; };
    for (uint32_t v = 0; v < count; ++v) {
        const float* f = vertices + size_t(v) * stride;
        for (uint32_t i = 0; i < stride; ++i) {
            uint32_t w;
            std::memcpy(&w, f + i, 4);
            if (xform) {  // raw words (the colours are bytes); the slot of the draw's constants depends on how many were sent before: not hashed
                fold(i == 3 ? 0u : w);
                continue;
            }
            fold(f[i] != f[i] ? 0x7FC00000u : w);
        }
        if (!gpu_light)  // (a vertex the GPU lights has another layout: its hash is of the floats it has)
            for (uint32_t i = stride; i < uint32_t(kVertexFloats); ++i) fold((i - kVertexHeadFloats) % 3 == 2 ? 0x3F800000u : 0u);
    }
    g_vertex_hash = h;
}

// GP_TRACE: asked once, not per command (getenv is a linear scan of the environment).
bool gp_trace_enabled() {
    static const bool on = std::getenv("GP_TRACE") != nullptr;
    return on;
}

// True while the frame being drawn is the one GP_TRACE_FRAME or request_trace_frame() names.
bool tracing_frame() {
    static const long env_trace_frame = std::getenv("GP_TRACE_FRAME") ? std::atol(std::getenv("GP_TRACE_FRAME")) : -1;
    const long requested = g_trace_request.load(std::memory_order_relaxed);
    const long trace_frame = requested >= 0 ? requested : env_trace_frame;
    return trace_frame >= 0 && uint64_t(trace_frame) == g_frames;
}

// One line of the trace of the frame being drawn: GP_TRACE_FRAME sends it to stderr, a diagnostic bundle (diag.h) keeps it
// for diag.txt. `to_stderr` and `to_diag` say which of the two are on for this frame.
void trace_emit(bool to_stderr, bool to_diag, const char* fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 3, 4)))
#endif
    ;
void trace_emit(bool to_stderr, bool to_diag, const char* fmt, ...) {
    std::string line;
    va_list ap;
    va_start(ap, fmt);
    diag::vappendf(line, fmt, ap);
    va_end(ap);
    if (to_stderr) std::fputs(line.c_str(), stderr);
    if (to_diag) diag::g_bundle.trace += line;
}

uint32_t be32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}
uint16_t be16(const uint8_t* p) { return uint16_t((p[0] << 8) | p[1]); }

enum AttrMode : uint32_t { kNone = 0, kDirect = 1, kIndex8 = 2, kIndex16 = 3 };

// Where each vertex attribute comes from, and its size inside the vertex, for one VCD/VAT pair.
// 2^-n for n = 0..31, exact: v * 2^-n equals v / 2^n.
struct InvPow2 {
    float v[32];
    constexpr InvPow2() : v() {
        float f = 1.0f;
        for (int i = 0; i < 32; ++i, f *= 0.5f) v[i] = f;
    }
    constexpr float operator[](uint32_t i) const { return v[i]; }
};
constexpr InvPow2 kInvPow2;

// Converts the N components of one attribute (format fixed by the template) to floats, times `scale` (2^-shift, 1 when there is no shift:
// a product with 1.0 is the value itself, so this is what the one-component-at-a-time code gave). Chosen once per layout.
using DecodeFn = void (*)(const uint8_t* p, float scale, float* out);

struct Layout {
    bool pmidx = false;
    bool texmidx[8] = {};
    AttrMode pos = kNone, nrm = kNone, col[2] = {kNone, kNone}, tex[8] = {};
    uint32_t pos_cnt = 3, pos_fmt = 4, pos_shift = 0;
    uint32_t nrm_cnt = 3, nrm_fmt = 4;
    uint32_t col_cnt[2] = {}, col_fmt[2] = {};
    uint32_t tex_cnt[8] = {}, tex_fmt[8] = {}, tex_shift[8] = {};
    uint32_t size = 0;
    uint32_t fmt = 0;
    // What a draw needs of the layout besides its fields, worked out once with it (make_layout), not per draw: component sizes,
    // the directly stored sizes of each attribute, the texture coordinate sets that are present, the indexed arrays to resolve.
    uint32_t pos_csize = 4, nrm_csize = 4, pos_direct = 0, nrm_direct = 0, nrm_shift = 0;
    uint32_t tex_csize[8] = {}, tex_comps[8] = {}, tex_direct[8] = {}, tex_used[8] = {}, ntex_used = 0;
    bool any_texmidx = false;
    DecodeFn pos_dec = nullptr, nrm_dec = nullptr, tex_dec[8] = {};
    float pos_scale = 1.0f, nrm_scale = 1.0f, tex_scale[8] = {};
    uint8_t arrays[11] = {}, narrays = 0;  // the indexed arrays the vertices refer to (0 position, 1 normal, 2-3 colour, 4-11 texcoord)
};

uint32_t comp_size(uint32_t fmt) {
    switch (fmt) {
        case 0: case 1: return 1;
        case 2: case 3: return 2;
        default: return 4;
    }
}

uint32_t color_size(uint32_t fmt) {
    switch (fmt) {
        case 0: return 2;  // RGB565
        case 1: return 3;  // RGB888
        case 2: return 4;  // RGB888x
        case 3: return 2;  // RGBA4444
        case 4: return 3;  // RGBA6666
        default: return 4; // RGBA8888
    }
}

uint32_t attr_size(AttrMode m, uint32_t direct_size) {
    switch (m) {
        case kDirect: return direct_size;
        case kIndex8: return 1;
        case kIndex16: return 2;
        default: return 0;
    }
}

template <int FMT, int N>
void decode_comps(const uint8_t* p, float scale, float* out) {
    for (int i = 0; i < N; ++i) {
        if (FMT == 0) out[i] = float(p[i]) * scale;
        else if (FMT == 1) out[i] = float(int8_t(p[i])) * scale;
        else if (FMT == 2) out[i] = float(be16(p + 2 * i)) * scale;
        else if (FMT == 3) out[i] = float(int16_t(be16(p + 2 * i))) * scale;
        else {
            const uint32_t bits = be32(p + 4 * i);
            std::memcpy(out + i, &bits, 4);
        }
    }
}
template <int FMT>
DecodeFn pick_n(uint32_t n) {
    return n == 1 ? &decode_comps<FMT, 1> : n == 2 ? &decode_comps<FMT, 2> : &decode_comps<FMT, 3>;
}
DecodeFn pick_decode(uint32_t fmt, uint32_t n) {
    switch (fmt) {
        case 0: return pick_n<0>(n);
        case 1: return pick_n<1>(n);
        case 2: return pick_n<2>(n);
        case 3: return pick_n<3>(n);
        default: return pick_n<4>(n);
    }
}

Layout make_layout(const State& s, uint32_t fmt) {
    Layout l;
    l.fmt = fmt;
    const uint32_t lo = s.vcd_lo, hi = s.vcd_hi;
    const uint32_t a = s.vat[0][fmt], b = s.vat[1][fmt], c = s.vat[2][fmt];
    l.pmidx = lo & 1;
    for (int i = 0; i < 8; ++i) l.texmidx[i] = (lo >> (1 + i)) & 1;
    l.pos = AttrMode((lo >> 9) & 3);
    l.nrm = AttrMode((lo >> 11) & 3);
    l.col[0] = AttrMode((lo >> 13) & 3);
    l.col[1] = AttrMode((lo >> 15) & 3);
    for (int i = 0; i < 8; ++i) l.tex[i] = AttrMode((hi >> (2 * i)) & 3);

    l.pos_cnt = (a & 1) ? 3 : 2;
    l.pos_fmt = (a >> 1) & 7;
    l.pos_shift = (a >> 4) & 0x1F;
    l.nrm_cnt = ((a >> 9) & 1) ? 9 : 3;
    l.nrm_fmt = (a >> 10) & 7;
    l.col_cnt[0] = (a >> 13) & 1;
    l.col_fmt[0] = (a >> 14) & 7;
    l.col_cnt[1] = (a >> 17) & 1;
    l.col_fmt[1] = (a >> 18) & 7;
    l.tex_cnt[0] = (a >> 21) & 1;
    l.tex_fmt[0] = (a >> 22) & 7;
    l.tex_shift[0] = (a >> 25) & 0x1F;
    l.tex_cnt[1] = b & 1;
    l.tex_fmt[1] = (b >> 1) & 7;
    l.tex_shift[1] = (b >> 4) & 0x1F;
    l.tex_cnt[2] = (b >> 9) & 1;
    l.tex_fmt[2] = (b >> 10) & 7;
    l.tex_shift[2] = (b >> 13) & 0x1F;
    l.tex_cnt[3] = (b >> 18) & 1;
    l.tex_fmt[3] = (b >> 19) & 7;
    l.tex_shift[3] = (b >> 22) & 0x1F;
    l.tex_cnt[4] = (b >> 27) & 1;
    l.tex_fmt[4] = (b >> 28) & 7;
    l.tex_shift[4] = ((b >> 31) & 1) | ((c & 0xF) << 1);
    l.tex_cnt[5] = (c >> 4) & 1;
    l.tex_fmt[5] = (c >> 5) & 7;
    l.tex_shift[5] = (c >> 8) & 0x1F;
    l.tex_cnt[6] = (c >> 13) & 1;
    l.tex_fmt[6] = (c >> 14) & 7;
    l.tex_shift[6] = (c >> 17) & 0x1F;
    l.tex_cnt[7] = (c >> 22) & 1;
    l.tex_fmt[7] = (c >> 23) & 7;
    l.tex_shift[7] = (c >> 26) & 0x1F;

    uint32_t size = l.pmidx ? 1 : 0;
    for (int i = 0; i < 8; ++i) size += l.texmidx[i] ? 1 : 0;
    size += attr_size(l.pos, l.pos_cnt * comp_size(l.pos_fmt));
    size += attr_size(l.nrm, l.nrm_cnt * comp_size(l.nrm_fmt));
    for (int i = 0; i < 2; ++i) size += attr_size(l.col[i], color_size(l.col_fmt[i]));
    for (int i = 0; i < 8; ++i) size += attr_size(l.tex[i], (l.tex_cnt[i] + 1) * comp_size(l.tex_fmt[i]));
    l.size = size;
    l.pos_csize = comp_size(l.pos_fmt);
    l.nrm_csize = comp_size(l.nrm_fmt);
    l.pos_direct = l.pos_cnt * l.pos_csize;
    l.nrm_direct = l.nrm_cnt * l.nrm_csize;
    l.nrm_shift = l.nrm_fmt >= 4 ? 0 : (l.nrm_csize == 1 ? 6 : 14);
    for (uint32_t t = 0; t < 8; ++t) {
        l.tex_csize[t] = comp_size(l.tex_fmt[t]);
        l.tex_comps[t] = l.tex_cnt[t] + 1;
        l.tex_direct[t] = l.tex_comps[t] * l.tex_csize[t];
        if (l.tex[t] != kNone) l.tex_used[l.ntex_used++] = uint8_t(t);
        l.any_texmidx |= l.texmidx[t];
    }
    auto scale_of = [](uint32_t f, uint32_t shift) { return f >= 4 || shift == 0 ? 1.0f : kInvPow2[shift & 31]; };
    l.pos_dec = pick_decode(l.pos_fmt, l.pos_cnt);
    l.pos_scale = scale_of(l.pos_fmt, l.pos_shift);
    l.nrm_dec = pick_decode(l.nrm_fmt, 3);
    l.nrm_scale = scale_of(l.nrm_fmt, l.nrm_shift);
    for (uint32_t t = 0; t < 8; ++t) {
        l.tex_dec[t] = pick_decode(l.tex_fmt[t], l.tex_comps[t]);
        l.tex_scale[t] = scale_of(l.tex_fmt[t], l.tex_shift[t]);
    }
    auto indexed = [](AttrMode m) { return m == kIndex8 || m == kIndex16; };
    if (indexed(l.pos)) l.arrays[l.narrays++] = 0;
    if (indexed(l.nrm)) l.arrays[l.narrays++] = 1;
    for (int c = 0; c < 2; ++c)
        if (indexed(l.col[c])) l.arrays[l.narrays++] = uint8_t(2 + c);
    for (int t = 0; t < 8; ++t)
        if (indexed(l.tex[t])) l.arrays[l.narrays++] = uint8_t(4 + t);
    return l;
}


// n / 255.0f for n = 0..255 (the division, once: the same values).
struct Div255 {
    float v[256];
    Div255() {
        for (int i = 0; i < 256; ++i) v[i] = float(i) / 255.0f;
    }
    float operator[](uint32_t i) const { return v[i]; }
};
const Div255 kDiv255;

void read_color(const uint8_t* p, uint32_t fmt, float out[4]) {
    uint32_t r = 255, g = 255, b = 255, a = 255;
    switch (fmt) {
        case 0: {  // RGB565
            const uint32_t v = be16(p);
            r = ((v >> 11) & 31) * 255 / 31;
            g = ((v >> 5) & 63) * 255 / 63;
            b = (v & 31) * 255 / 31;
            break;
        }
        case 1: case 2: r = p[0]; g = p[1]; b = p[2]; break;
        case 3: {  // RGBA4444
            const uint32_t v = be16(p);
            r = ((v >> 12) & 15) * 17;
            g = ((v >> 8) & 15) * 17;
            b = ((v >> 4) & 15) * 17;
            a = (v & 15) * 17;
            break;
        }
        case 4: {  // RGBA6666
            const uint32_t v = (uint32_t(p[0]) << 16) | (uint32_t(p[1]) << 8) | p[2];
            r = ((v >> 18) & 63) * 255 / 63;
            g = ((v >> 12) & 63) * 255 / 63;
            b = ((v >> 6) & 63) * 255 / 63;
            a = (v & 63) * 255 / 63;
            break;
        }
        default: r = p[0]; g = p[1]; b = p[2]; a = p[3]; break;
    }
    out[0] = kDiv255[r];
    out[1] = kDiv255[g];
    out[2] = kDiv255[b];
    out[3] = kDiv255[a];
}

void unpack_rgba8(uint32_t packed, float out[4]) {
    out[0] = ((packed >> 24) & 255) / 255.0f;
    out[1] = ((packed >> 16) & 255) / 255.0f;
    out[2] = ((packed >> 8) & 255) / 255.0f;
    out[3] = (packed & 255) / 255.0f;
}


// ---- Where the draws go --------------------------------------------------------------------------------------------------
// Without a second stage the renderer is called right here. With one (docs/GP_THREADING.md) the parser, which runs on the parse
// thread, writes what the GL thread needs into the queue (gp_queue.h): the register state the renderer reads, whenever it
// changed (State::gen), the TLUT loads, the draws with their vertices decoded in place, the EFB copies and the sync points.
bool g_two_stage = false;
State* g_gl_state = nullptr;  // the GL thread's copy of the State fields the renderer reads
uint32_t g_snap_gen = ~0u;    // State::gen of the last snapshot sent
bool g_snap_full = true;      // the next snapshot carries the whole TLUT (after a reset or a state restore)

struct SnapshotRec {
    queue::Header h;
    uint32_t gen, tlut_gen, pad[4];
    uint32_t bp[256];
    float tev_reg[4][4], tev_konst[4][4];
    uint32_t xf[0x100];  // XF registers 0x1000..0x10FF
};
struct LightRec {
    queue::Header h;
    uint32_t pad[2];
    LightingSetup setup;
};
static_assert(sizeof(LightRec) % 4 == 0, "a record is a whole number of words");
struct TlutRec {
    queue::Header h;
    uint32_t offset, bytes, pad[4];
    // bytes follow
};
struct DrawRec {
    queue::Header h;
    uint32_t prim, count, pad[8];  // stride, flags, header vec4s sent, texcoord sets, header serial, palette serial, narrowing (a float's bits)
    // the constants (header, palette) and then count * stride floats follow
};
struct CopyRec {
    queue::Header h;
    CopyRequest r;
};
static_assert(sizeof(SnapshotRec) % 16 == 0 && sizeof(TlutRec) % 16 == 0 && sizeof(DrawRec) % 16 == 0, "records are 16-byte units");
constexpr size_t kTlutChunk = 32768;

size_t round16(size_t n) { return (n + 15) & ~size_t(15); }

void sink_tlut(uint32_t offset, const uint8_t* data, uint32_t bytes) {
    for (uint32_t done = 0; done < bytes;) {
        const uint32_t n = std::min<uint32_t>(bytes - done, kTlutChunk);
        const size_t size = round16(sizeof(TlutRec) + n);
        TlutRec* r = reinterpret_cast<TlutRec*>(queue::reserve(size));
        r->h = {queue::kTlut, uint32_t(size)};
        r->offset = offset + done;
        r->bytes = n;
        std::memcpy(reinterpret_cast<uint8_t*>(r) + sizeof(TlutRec), data + done, n);
        queue::commit(size);
        done += n;
    }
}

// The store guard (gp_guard.h): the textures the draws that follow will sample, registered for the batch that GXDrawDone seals. The maps are the ones
// the applied TEV stages use (gl_renderer.cpp, apply_register_state): when more are named it only guards a little more.
bool g_batch_registered = false;  // this batch holds the textures of the current register state (false after GXDrawDone and after a state change)
void register_textures(const State& s) {
    uint32_t used = 0;
    const int nstages = int(((s.bp[0x00] >> 10) & 0xF) + 1);
    for (int i = 0; i < nstages; ++i) {
        const uint32_t tref = s.bp[0x28 + i / 2];
        const uint32_t bits = (i & 1) ? (tref >> 12) : tref;
        if ((bits >> 6) & 1) used |= 1u << (bits & 7);
    }
    const uint32_t ind_mask = indirect_tev_stages(s.bp);
    for (int i = 0; i < nstages; ++i)
        if ((ind_mask >> i) & 1) used |= 1u << (decode_indirect_order(s.bp, int(decode_indirect_stage(s.bp, i).ind_stage)).map & 7);
    for (int map = 0; map < 8; ++map) {
        if (!((used >> map) & 1)) continue;
        const uint32_t img0 = s.bp[map < 4 ? 0x88 + map : 0xA8 + (map - 4)];
        const uint32_t img3 = s.bp[map < 4 ? 0x94 + map : 0xB4 + (map - 4)];
        const uint32_t mode0 = s.bp[map < 4 ? 0x80 + map : 0xA0 + (map - 4)];
        const uint32_t mode1 = s.bp[map < 4 ? 0x84 + map : 0xA4 + (map - 4)];
        const uint32_t w = (img0 & 0x3FF) + 1, h = ((img0 >> 10) & 0x3FF) + 1, fmt = (img0 >> 20) & 0xF;
        sguard::add_texture((img3 & 0xFFFFFF) << 5, uint32_t(mip_chain_bytes(w, h, fmt, mip_level_count(w, h, mode0, mode1))));
    }
}

// The renderer's view of the register state is the one of the draw it is about to get: send it when it changed.
void sink_snapshot() {
    const State& s = g_state;
    if (sguard::enabled() && (!g_batch_registered || g_snap_gen != s.gen)) {
        register_textures(s);
        g_batch_registered = true;
    }
    if (!g_snap_full && g_snap_gen == s.gen) return;
    if (g_snap_full) {
        sink_tlut(0, s.tlut, sizeof s.tlut);
        g_snap_full = false;
    }
    ++g_stats.snapshots;
    SnapshotRec* r = reinterpret_cast<SnapshotRec*>(queue::reserve(sizeof(SnapshotRec)));
    r->h = {queue::kSnapshot, uint32_t(sizeof(SnapshotRec))};
    r->gen = s.gen;
    r->tlut_gen = s.tlut_gen;
    std::memcpy(r->bp, s.bp, sizeof r->bp);
    std::memcpy(r->tev_reg, s.tev_reg, sizeof r->tev_reg);
    std::memcpy(r->tev_konst, s.tev_konst, sizeof r->tev_konst);
    std::memcpy(r->xf, s.xf + 0x1000, sizeof r->xf);
    queue::commit(sizeof(SnapshotRec));
    g_snap_gen = s.gen;
}

uint32_t g_light_sent_gen = ~0u;  // the generation of the lighting state the GL side holds (Parser::light_gen_)

// The lighting state the shader uses, sent when it changed and a draw is going to use it.
void sink_lighting(const LightingSetup& setup, uint32_t gen) {
    if (g_light_sent_gen == gen) return;
    g_light_sent_gen = gen;
    if (!g_two_stage) {
        renderer::set_lighting(setup);
        return;
    }
    const size_t size = round16(sizeof(LightRec));
    LightRec* r = reinterpret_cast<LightRec*>(queue::reserve(size));
    r->h = {queue::kLight, uint32_t(size)};
    r->setup = setup;
    queue::commit(size);
}

uint8_t* g_draw_rec = nullptr;  // the record reserved by sink_vertex_storage(), for sink_draw()

float g_xdata_local[kXformMaxVec4 * 4];
float* g_xdata = g_xdata_local;  // where the constants of the draw go (the record's, or the parser's own when the renderer is called at once)

uint32_t g_hserial = 0, g_pserial = 0;  // the constants headers and palettes sent so far (they outlive reset(): the renderer's rings go on)

float* sink_vertex_storage(Primitive prim, uint32_t count, uint32_t stride, int layout, uint32_t xvec4) {
    g_xdata = g_xdata_local;
    if (!g_two_stage) return renderer::vertex_storage(prim, count, stride, layout);
    sink_snapshot();
    const size_t xbytes = size_t(xvec4) * 16;
    g_draw_rec = queue::reserve(round16(sizeof(DrawRec) + xbytes + size_t(count) * stride * sizeof(float)));
    g_xdata = reinterpret_cast<float*>(g_draw_rec + sizeof(DrawRec));
    return reinterpret_cast<float*>(g_draw_rec + sizeof(DrawRec) + xbytes);
}

void sink_draw(const DrawCall& call) {
    if (!g_two_stage) {
        renderer::draw(call, g_state);
        return;
    }
    const size_t size = round16(sizeof(DrawRec) + size_t(call.xvec4) * 16 + size_t(call.vertex_count) * call.stride * sizeof(float));
    DrawRec* r = reinterpret_cast<DrawRec*>(g_draw_rec);
    r->h = {queue::kDraw, uint32_t(size)};
    r->prim = uint32_t(call.primitive);
    r->count = call.vertex_count;
    r->pad[0] = call.stride;
    r->pad[1] = (call.gpu_light ? 1u : 0u) | (call.xform ? 2u : 0u) | (call.has_nrm ? 4u : 0u) | (call.has_pm ? 8u : 0u) | (call.new_palette ? 16u : 0u);
    r->pad[2] = call.xsent;
    r->pad[3] = call.ns;
    r->pad[4] = call.hserial;
    r->pad[5] = call.pserial;
    std::memcpy(&r->pad[6], &call.narrow, sizeof(float));
    queue::commit(size);
}

void sink_copy_efb(const CopyRequest& req) {
    if (!g_two_stage) {
        renderer::copy_efb(req, g_state);
        return;
    }
    sink_snapshot();
    CopyRec* r = reinterpret_cast<CopyRec*>(queue::reserve(round16(sizeof(CopyRec))));
    r->h = {queue::kCopy, uint32_t(round16(sizeof(CopyRec)))};
    r->r = req;
    queue::commit(round16(sizeof(CopyRec)));
}

void write_token(uint32_t value) {
    uint8_t* pe = g_mem.hw_regs + (0xCC00100E - Memory::HW_REG_BASE);
    const uint16_t token = uint16_t(((value >> 8) & 0xFF) | ((value & 0xFF) << 8));  // big-endian in memory
    std::atomic_ref<uint16_t>(*reinterpret_cast<uint16_t*>(pe)).store(token, std::memory_order_relaxed);  // one store: the guest may read it meanwhile
}

struct TokenRec {
    queue::Header h;
    uint32_t value, pad[5];
    uint64_t value64, pad64;
};

void sink_token(uint32_t value) {
    if (!g_two_stage) {
        write_token(value);
        renderer::flush_copies();
        return;
    }
    TokenRec* r = reinterpret_cast<TokenRec*>(queue::reserve(sizeof(TokenRec)));
    r->h = {queue::kToken, uint32_t(sizeof(TokenRec))};
    r->value = value;
    queue::commit(sizeof(TokenRec));
}

// At GXDrawDone with the store guard: the draws before this record have read their textures, and the copies the GL thread has finished are written.
void sink_release_textures(uint64_t batch) {
    TokenRec* r = reinterpret_cast<TokenRec*>(queue::reserve(sizeof(TokenRec)));
    r->h = {queue::kReleaseTextures, uint32_t(sizeof(TokenRec))};
    r->value64 = batch;
    queue::commit(sizeof(TokenRec));
}

void sink_flush_copies() {
    if (!g_two_stage) {
        renderer::flush_copies();
        return;
    }
    queue::Header* r = reinterpret_cast<queue::Header*>(queue::reserve(16));
    *r = {queue::kFlushCopies, 16};
    queue::commit(16);
}

// Everything given to the GL thread so far has been done.
void sink_sync() {
    if (g_two_stage) queue::run_sync([](void*) {}, nullptr);
}

void gl_thread_handle(const queue::Header* h) {
    stress_point();
    State& s = *g_gl_state;
    switch (h->type) {
        case queue::kSnapshot: {
            const SnapshotRec* r = reinterpret_cast<const SnapshotRec*>(h);
            s.gen = r->gen;
            s.tlut_gen = r->tlut_gen;
            std::memcpy(s.bp, r->bp, sizeof r->bp);
            std::memcpy(s.tev_reg, r->tev_reg, sizeof r->tev_reg);
            std::memcpy(s.tev_konst, r->tev_konst, sizeof r->tev_konst);
            std::memcpy(s.xf + 0x1000, r->xf, sizeof r->xf);
            break;
        }
        case queue::kTlut: {
            const TlutRec* r = reinterpret_cast<const TlutRec*>(h);
            std::memcpy(s.tlut + r->offset, reinterpret_cast<const uint8_t*>(r) + sizeof(TlutRec), r->bytes);
            break;
        }
        case queue::kDraw: {
            const DrawRec* r = reinterpret_cast<const DrawRec*>(h);
            DrawCall call{Primitive(r->prim), r->count, reinterpret_cast<const float*>(reinterpret_cast<const uint8_t*>(r) + sizeof(DrawRec))};
            call.retain = true;
            call.stride = r->pad[0];
            call.gpu_light = (r->pad[1] & 1) != 0;
            call.xform = (r->pad[1] & 2) != 0;
            call.has_nrm = (r->pad[1] & 4) != 0;
            call.has_pm = (r->pad[1] & 8) != 0;
            call.new_palette = (r->pad[1] & 16) != 0;
            call.xsent = r->pad[2];
            call.hserial = r->pad[4];
            call.pserial = r->pad[5];
            std::memcpy(&call.narrow, &r->pad[6], sizeof(float));
            call.xvec4 = call.xsent + (call.new_palette ? uint32_t(kXformPaletteVec4) : 0u);
            call.ns = r->pad[3];
            call.xdata = reinterpret_cast<const float*>(r + 1);
            call.vertices = reinterpret_cast<const float*>(reinterpret_cast<const uint8_t*>(r + 1) + size_t(call.xvec4) * 16);
            renderer::draw(call, s);
            break;
        }
        case queue::kCopy:
            renderer::copy_efb(reinterpret_cast<const CopyRec*>(h)->r, s);
            break;
        case queue::kFlushCopies:
            renderer::flush_copies();
            break;
        case queue::kLight:
            renderer::set_lighting(reinterpret_cast<const LightRec*>(h)->setup);
            break;
        case queue::kToken:
            write_token(reinterpret_cast<const TokenRec*>(h)->value);
            renderer::flush_copies();
            break;
        case queue::kReleaseTextures:
            sguard::release_batch(reinterpret_cast<const TokenRec*>(h)->value64);
            renderer::flush_copies();
            break;
        default:
            break;
    }
}

// Bytes of the stream handed to the parser by the render thread: the position in the writer's stream (gp_pipeline.h).
uint64_t g_pipe_fed = 0;
uint64_t g_parse_first_ns = 0;  // the first feed after the last frame's end (GCRECOMP_BENCH)

#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <emmintrin.h>
#define GCRECOMP_PARSER_SSE2 1
#endif

#ifdef GCRECOMP_PARSER_SSE2
// ---- Four vertices at a time ---------------------------------------------------------------------------------------------------
// The decode of a vertex (fetch, format conversion) is scalar; what follows it -- the position matrix, the projection, the window depth,
// the texture coordinate generators, the normal and the lighting -- is arithmetic on floats that does not depend on the other vertices,
// and runs on four of them at once. Each operation of the scalar code is done on four lanes in the same order (the SSE2 operations round
// like their scalar forms; the selects and the sign flip are exact), so every vertex gets the bits it got when it was done alone: the
// vertex checksum of a replay is the same. A draw that is traced, and a target without SSE2, use the one-vertex path.
struct BlockCtx {
    const State* s;
    bool ortho, lit, pmidx, any_texmidx, compact, gpu_light;
    uint32_t uv_base;  // where the texcoord sets start in a vertex: 12, or 18 with the view position and normal of a vertex the GPU lights
    float p[6], far_z, z_range;
    const LightingSetup* light;
    uint32_t ntexgens, base_pos_mtx, base_tex_mtx[8];
    uint32_t row[8], projective[8];
    bool unlit_from_vertex[2][4];  // without lighting, a channel component is the vertex colour (true) or the material register
    float mat_color[2][4];
    // Constants of the draw as vectors, made once: the projection, the depth mapping, and the coefficients of the position matrix and of
    // each texgen's matrix when every vertex of the draw uses the same one (the usual case).
    __m128 vp[6], vfar, vrange;
    __m128 pm_coef[12];
    __m128 tm_coef[8][12];
};
struct Block {
    float pos[4][3], nrm[4][3], st[4][8][2], col[4][2][4];
    uint32_t pmtx[4], tmtx[4][8];
    float* out[4];
};

inline __m128 vquad(float a, float b, float c, float d) { return _mm_set_ps(d, c, b, a); }

void process_block(const BlockCtx& c, const Block& b, int n) {
    const State& s = *c.s;
    int lane[4];
    for (int i = 0; i < 4; ++i) lane[i] = i < n ? i : n - 1;  // lanes past n repeat the last vertex; their results are not stored
    // A coefficient of the matrix at XF row `index` (the same for the four vertices, or one each).
    auto coef = [&](const uint32_t idx[4], bool same, uint32_t off) -> __m128 {
        if (same) return _mm_set1_ps(s.xf_float(idx[0] * 4 + off));  // (for the matrices of the draw see the pm_coef below)
        return vquad(s.xf_float(idx[0] * 4 + off), s.xf_float(idx[1] * 4 + off), s.xf_float(idx[2] * 4 + off), s.xf_float(idx[3] * 4 + off));  // idx is per lane already
    };
    __m128 pos[3];
    for (int k = 0; k < 3; ++k) pos[k] = vquad(b.pos[lane[0]][k], b.pos[lane[1]][k], b.pos[lane[2]][k], b.pos[lane[3]][k]);
    uint32_t pm[4];
    for (int i = 0; i < 4; ++i) pm[i] = c.pmidx ? b.pmtx[lane[i]] : c.base_pos_mtx;
    const bool same_pm = !c.pmidx || (pm[0] == pm[1] && pm[0] == pm[2] && pm[0] == pm[3]);
    // Position: the 3x4 model-view matrix, then the projection.
    __m128 view[3];
    for (int r = 0; r < 3; ++r) {
        const uint32_t o = uint32_t(r * 4);
        auto k = [&](uint32_t j) { return !c.pmidx ? c.pm_coef[o + j] : coef(pm, same_pm, o + j); };
        view[r] = _mm_add_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(k(0), pos[0]), _mm_mul_ps(k(1), pos[1])), _mm_mul_ps(k(2), pos[2])), k(3));
    }
    const __m128 P0 = c.vp[0], P1 = c.vp[1], P2 = c.vp[2], P3 = c.vp[3], P4 = c.vp[4], P5 = c.vp[5];
    __m128 cx, cy, cz, cw;
    if (c.ortho) {
        cx = _mm_add_ps(_mm_mul_ps(P0, view[0]), P1);
        cy = _mm_add_ps(_mm_mul_ps(P2, view[1]), P3);
        cz = _mm_add_ps(_mm_mul_ps(P4, view[2]), P5);
        cw = _mm_set1_ps(1.0f);
    } else {
        cx = _mm_add_ps(_mm_mul_ps(P0, view[0]), _mm_mul_ps(P1, view[2]));
        cy = _mm_add_ps(_mm_mul_ps(P2, view[1]), _mm_mul_ps(P3, view[2]));
        cz = _mm_add_ps(_mm_mul_ps(P4, view[2]), P5);
        cw = _mm_xor_ps(view[2], _mm_set1_ps(-0.0f));  // -view[2]
    }
    // The window depth: zgc = w != 0 ? z / w : 0; depth = (far + zgc * range) / 16777215; z = (2 * depth - 1) * w.
    const __m128 zgc = _mm_and_ps(_mm_cmpneq_ps(cw, _mm_setzero_ps()), _mm_div_ps(cz, cw));
    const __m128 depth = _mm_div_ps(_mm_add_ps(c.vfar, _mm_mul_ps(zgc, c.vrange)), _mm_set1_ps(16777215.0f));
    const __m128 zout = _mm_mul_ps(_mm_sub_ps(_mm_mul_ps(_mm_set1_ps(2.0f), depth), _mm_set1_ps(1.0f)), cw);
    // x y z w of the four vertices: a 4x4 transpose gives one vector per vertex.
    __m128 t0 = cx, t1 = cy, t2 = zout, t3 = cw;
    _MM_TRANSPOSE4_PS(t0, t1, t2, t3);
    float* const out0[4] = {b.out[0], b.out[1], b.out[2], b.out[3]};
    const __m128 rows[4] = {t0, t1, t2, t3};
    for (int v = 0; v < n; ++v) _mm_storeu_ps(out0[v], rows[v]);

    // Colours: lit (the normal, then the lights) or the material sources.
    if (c.lit) {
        float vp[4][3], nrm_view[4][3], mn[4][3];
        alignas(16) float tmp[3][4];
        for (int k = 0; k < 3; ++k) {
            _mm_store_ps(tmp[k], view[k]);
        }
        for (int v = 0; v < 4; ++v)
            for (int k = 0; k < 3; ++k) {
                vp[v][k] = tmp[k][v];
                mn[v][k] = b.nrm[lane[v]][k];
            }
        transform_normal4(s.xf, n, pm, mn, nrm_view);
        if (c.gpu_light) {
            // The vertex shader lights it: the colours as decoded, then the view-space position and normal.
            for (int v = 0; v < n; ++v) {
                float* o = b.out[v];
                std::memcpy(o + 4, b.col[v], sizeof b.col[v]);
                std::memcpy(o + 12, vp[v], sizeof vp[v]);
                std::memcpy(o + 15, nrm_view[v], sizeof nrm_view[v]);
            }
        } else {
        float* outs[4];
        float cols[4][2][4];
        for (int v = 0; v < 4; ++v) {
            outs[v] = b.out[lane[v]] + 4;
            std::memcpy(cols[v], b.col[lane[v]], sizeof cols[v]);
        }
        light_vertex4(*c.light, n, cols, vp, nrm_view, outs);
        }
    } else {
        for (int v = 0; v < n; ++v) {
            float* shaded = b.out[v] + 4;
            for (int ch = 0; ch < 2; ++ch)
                for (int i = 0; i < 4; ++i) shaded[ch * 4 + i] = c.unlit_from_vertex[ch][i] ? b.col[v][ch][i] : c.mat_color[ch][i];
        }
    }

    // Texture coordinates: texgen i reads its source row and applies a 2x4 or 3x4 matrix.
    const __m128 one = _mm_set1_ps(1.0f), zero = _mm_setzero_ps();
    for (uint32_t i = 0; i < c.ntexgens; ++i) {
        __m128 src[4] = {zero, zero, one, one};
        const uint32_t row = c.row[i];
        if (row == 0) {
            src[0] = pos[0];
            src[1] = pos[1];
            src[2] = pos[2];
        } else if (row >= 5 && row < 13) {
            const int t = int(row) - 5;
            src[0] = vquad(b.st[lane[0]][t][0], b.st[lane[1]][t][0], b.st[lane[2]][t][0], b.st[lane[3]][t][0]);
            src[1] = vquad(b.st[lane[0]][t][1], b.st[lane[1]][t][1], b.st[lane[2]][t][1], b.st[lane[3]][t][1]);
        }
        uint32_t tm[4];
        for (int v = 0; v < 4; ++v) tm[v] = c.any_texmidx ? b.tmtx[lane[v]][i] : c.base_tex_mtx[i];
        const bool same_tm = !c.any_texmidx || (tm[0] == tm[1] && tm[0] == tm[2] && tm[0] == tm[3]);
        auto dot4 = [&](uint32_t o) {
            auto k = [&](uint32_t j) { return !c.any_texmidx ? c.tm_coef[i][o + j] : coef(tm, same_tm, o + j); };
            return _mm_add_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(k(0), src[0]), _mm_mul_ps(k(1), src[1])), _mm_mul_ps(k(2), src[2])), _mm_mul_ps(k(3), src[3]));
        };
        const bool projective = c.projective[i] != 0;
        // (u, v, w) of the four vertices -> one vector per vertex; two stores each (8 bytes and 4: a 16-byte store would run into the next set).
        __m128 q0 = dot4(0), q1 = dot4(4), q2 = projective ? dot4(8) : one, q3 = zero;
        _MM_TRANSPOSE4_PS(q0, q1, q2, q3);
        const __m128 uvs[4] = {q0, q1, q2, q3};
        for (int v = 0; v < n; ++v) {
            float* uv = b.out[v] + c.uv_base + i * 3;
            _mm_storel_pi(reinterpret_cast<__m64*>(uv), uvs[v]);
            _mm_store_ss(uv + 2, _mm_movehl_ps(uvs[v], uvs[v]));
        }
    }
}
#endif

class Parser {
public:
    bool idle() const { return buf_size_ == 0; }
    void feed(const uint8_t* data, size_t n) {
        // The stores of the game arrive a few bytes at a time (the write-gather pipe: 1 to 8): a loop beats a library call.
        if (bench::g_timing && !g_parse_first_ns) g_parse_first_ns = bench::now_ns();
        if (buf_size_ + n > buf_cap_) grow(buf_size_ + n);
        uint8_t* dst = buf_.get() + buf_size_;
        if (n <= 16) {
            for (size_t i = 0; i < n; ++i) dst[i] = data[i];
        } else {
            std::memcpy(dst, data, n);
        }
        buf_size_ += n;
        {
            // The last 256 bytes of the stream, for the dump of an unknown command: at most two copies, not one per byte.
            const size_t keep = n < 256 ? n : 256;
            const size_t start = (raw_pos_ + n - keep) & 255, first = std::min(keep, 256 - start);
            std::memcpy(raw_ + start, data + (n - keep), first);
            std::memcpy(raw_, data + (n - keep) + first, keep - first);
            raw_pos_ += n;
        }
        // A vertex command or XF load arrives a store at a time: do not decode its layout again until the bytes
        // the last attempt said it needs are there.
        if (buf_size_ < want_) return;
        size_t pos = 0;
        while (pos < buf_size_) {
            cmd_pos_ = pos;
            const size_t used = parse_one(buf_.get() + pos, buf_size_ - pos);
            if (used == 0) break;
            want_ = 0;
            remember(buf_[pos], used);
            pos += used;
        }
        if (pos) {
            buf_size_ -= pos;
            if (buf_size_) std::memmove(buf_.get(), buf_.get() + pos, buf_size_);
        }
    }

private:
    std::unique_ptr<uint8_t[]> buf_;  // the bytes of the command being received (and any that follow it)
    size_t buf_size_ = 0, buf_cap_ = 0;
    void grow(size_t need) {
        size_t cap = buf_cap_ ? buf_cap_ : 4096;
        while (cap < need) cap *= 2;
        std::unique_ptr<uint8_t[]> bigger(new uint8_t[cap]);
        if (buf_size_) std::memcpy(bigger.get(), buf_.get(), buf_size_);
        buf_ = std::move(bigger);
        buf_cap_ = cap;
    }
    size_t cmd_pos_ = 0;  // where in buf_ the command being parsed starts
    size_t want_ = 0;  // bytes the command at the head of buf_ needs (set by an incomplete parse_one), 0 = unknown
    int dl_depth_ = 0;

    // The XF lighting registers decoded for the vertices of a draw (lighting.h): rebuilt after a write to the lights or to
    // the ambient, material and channel control registers, not per vertex or per draw.
    LightingSetup light_;
    bool light_valid_ = false;
    float xhdr_[kXformHeaderMaxVec4 * 4];  // the header being built, and the last one sent (what a draw is compared with)
    float xlast_[kXformHeaderMaxVec4 * 4];
    uint32_t xlast_n_ = 0, xgen_ = 0, xgen_pserial_ = 0;
    bool xgen_pm_ = false;
    float xgen_wide_ = 1.0f;  // the x scale of the projection the cached header was built with (a 2D backdrop is not narrowed, see keeps_full_width)
    bool xlast_valid_ = false;
    bool pal_dirty_ = true;
    bool xhdr_stale_ = true;  // a write to what the header is made of since it was built (xf_written, cp_write)  // the XF matrix memory changed since the last palette sent with a draw (GCRECOMP_GPU_XFORM)
    uint32_t light_gen_ = 0;  // counts the rebuilds of light_ (what the GL side was sent)
    uint32_t recent_copies_[4] = {};  // the destinations of the last EFB copies to a texture, newest first (0: none): the pictures of the scene the game draws back
    uint32_t mat_words_[2] = {};
    float mat_cache_[2][4] = {};
    bool mat_valid_ = false;
    void xf_written(uint32_t addr, uint32_t count) {
        if (addr < 264 || (addr < 0x468 && addr + count > 0x400)) pal_dirty_ = true;
        // What the constants header is made of: the matrices (as the palette), the viewport / projection / depth registers and the texgens. s.gen
        // does not count these writes (matrices and projection are not what the renderer's state is made of): a header is stale after them.
        if (addr < 264 || (addr < 0x468 && addr + count > 0x400) || (addr < 0x1050 && addr + count > 0x101A)) xhdr_stale_ = true;
        if ((addr < kXfLights + 128 && addr + count > kXfLights) || (addr < kXfColorCtrl0 + 4 && addr + count > kXfAmbient0)) light_valid_ = false;
    }

    // The layout of each vertex format, kept while the registers it is made from are unchanged (a draw command follows
    // thousands of others with the same vertex format): cp_write() drops the ones a changed VCD or VAT register belongs to.
    Layout layout_cache_[8];
    bool layout_valid_[8] = {};
    const Layout& cached_layout(uint32_t fmt) {
        if (!layout_valid_[fmt]) {
            layout_cache_[fmt] = make_layout(g_state, fmt);
            layout_valid_[fmt] = true;
        }
        return layout_cache_[fmt];
    }

    // Returns the number of bytes consumed, or 0 when the command is not complete yet.
    size_t parse_one(const uint8_t* p, size_t n) {
        const uint8_t cmd = p[0];
        switch (cmd) {
            case 0x00: ++g_stats.commands; return 1;
            case 0x44: case 0x48: ++g_stats.commands; return 1;  // metric, invalidate vertex cache
            case 0x08:
                if (n < 6) return 0;
                ++g_stats.commands;
                cp_write(p[1], be32(p + 2));
                return 6;
            case 0x10: {
                if (n < 5) return 0;
                const uint32_t header = be32(p + 1);
                const uint32_t count = (header >> 16) + 1, addr = header & 0xFFFF;
                if (count > 1000 && !huge_reported_) {
                    huge_reported_ = true;
                    dump_raw("huge XF load header");
                }
                if (n < 5 + 4 * size_t(count)) {
                    want_ = 5 + 4 * size_t(count);
                    return 0;
                }
                ++g_stats.commands;
                if (count > 64 && gp_trace_enabled()) {
                    std::fprintf(stderr, "[GP] XF load addr=0x%04X count=%u; bytes:", addr, count);
                    for (int i = 0; i < 24; ++i) std::fprintf(stderr, " %02X", p[i]);
                    std::fprintf(stderr, "\n");
                }
                for (uint32_t i = 0; i < count; ++i) {
                    if (addr + i < 0x1100) g_state.xf[addr + i] = be32(p + 5 + 4 * i);
                }
                xf_written(addr, count);
                g_stats.xf_writes += count;
                if (addr < 0x1020 && addr + count > 0x101A) ++g_state.gen;  // viewport
                if ((addr == 0x101A || addr == 0x1020) && trace_xf_ < 10 && gp_trace_enabled()) {
                    ++trace_xf_;
                    std::fprintf(stderr, "[GP] XF 0x%04X count=%u lr=0x%08X:", addr, count, g_ctx.lr);
                    for (uint32_t i = 0; i < count && i < 8; ++i) {
                        const uint32_t w = be32(p + 5 + 4 * i);
                        float f;
                        std::memcpy(&f, &w, 4);
                        std::fprintf(stderr, " %08X(%g)", w, f);
                    }
                    std::fprintf(stderr, "\n");
                }
                return 5 + 4 * size_t(count);
            }
            case 0x20: case 0x28: case 0x30: case 0x38: {
                if (n < 5) return 0;
                ++g_stats.commands;
                xf_indexed_load((cmd >> 3) & 3, be32(p + 1));
                return 5;
            }
            case 0x40: {
                if (n < 9) return 0;
                ++g_stats.commands;
                call_display_list(be32(p + 1), be32(p + 5));
                return 9;
            }
            case 0x61:
                if (n < 5) return 0;
                ++g_stats.commands;
                bp_write(be32(p + 1));
                return 5;
            default: break;
        }
        if (cmd >= 0x80) {
            if (n < 3) return 0;
            const uint32_t count = be16(p + 1);
            const Layout& layout = cached_layout(cmd & 7);
            const size_t total = 3 + size_t(count) * layout.size;
            if (n < total) {
                want_ = total;
                return 0;
            }
            ++g_stats.commands;
            if (trace_draws_ < 12 && gp_trace_enabled()) {
                ++trace_draws_;
                std::fprintf(stderr, "[GP] draw cmd=0x%02X prim=%u count=%u fmt=%u vsize=%u vcd=%06X/%04X vat=%08X/%08X/%08X\n", cmd,
                             (cmd >> 3) & 7, count, cmd & 7, layout.size, g_state.vcd_lo, g_state.vcd_hi, g_state.vat[0][cmd & 7],
                             g_state.vat[1][cmd & 7], g_state.vat[2][cmd & 7]);
            }
            draw(Primitive((cmd >> 3) & 7), count, layout, p + 3);
            return total;
        }
        ++g_stats.unknown_commands;
        if (g_stats.unknown_commands == 1) {
            dump_raw("first unknown command");
            std::fprintf(stderr, "[GP] unknown command 0x%02X; previous commands (opcode:bytes), oldest first:", cmd);
            for (int i = 0; i < 24; ++i) {
                const auto& h = history_[(history_pos_ + i) % 24];
                std::fprintf(stderr, " %02X:%zu", h.first, h.second);
            }
            std::fprintf(stderr, "\n");
        }
        if (g_stats.unknown_commands <= 8) std::fprintf(stderr, "[GP] unknown command 0x%02X\n", cmd);
        return 1;
    }

    bool huge_reported_ = false;
    int trace_xf_ = 0;
    uint8_t raw_[256] = {};
    size_t raw_pos_ = 0;
    void dump_raw(const char* why) {
        std::fprintf(stderr, "[GP] %s; last 160 stream bytes:", why);
        for (size_t i = raw_pos_ - 160; i < raw_pos_; ++i) {
            if ((i - (raw_pos_ - 160)) % 32 == 0) std::fprintf(stderr, "\n   ");
            std::fprintf(stderr, " %02X", raw_[i & 255]);
        }
        std::fprintf(stderr, "\n");
    }
    std::pair<uint8_t, size_t> history_[24] = {};
    int history_pos_ = 0;
    int trace_draws_ = 0;
    void remember(uint8_t cmd, size_t size) {
        history_[history_pos_] = {cmd, size};
        history_pos_ = (history_pos_ + 1) % 24;
    }

    void call_display_list(uint32_t addr, uint32_t size) {
        if (dl_depth_ >= 4) return;
        const uint8_t* mem = g_mem.gp_ptr(addr);
        ++dl_depth_;
        size_t pos = 0;
        while (pos < size) {
            const size_t used = parse_one(mem + pos, size - pos);
            if (used == 0) break;
            pos += used;
        }
        --dl_depth_;
    }

    void xf_indexed_load(uint32_t which, uint32_t header) {
        // which: 0 = A (position matrices), 1 = B (normal matrices), 2 = C (post matrices), 3 = D (lights)
        const uint32_t index = header >> 16, len = ((header >> 12) & 0xF) + 1, addr = header & 0xFFF;
        const uint32_t base = g_state.array_base[12 + which], stride = g_state.array_stride[12 + which];
        const uint8_t* src = g_mem.gp_ptr(base + index * stride);
        for (uint32_t i = 0; i < len; ++i) {
            if (addr + i < 0x1100) g_state.xf[addr + i] = be32(src + 4 * i);
        }
        xf_written(addr, len);
        g_stats.xf_writes += len;
        if (addr < 0x1020 && addr + len > 0x101A) ++g_state.gen;
    }

    void cp_write(uint8_t reg, uint32_t value) {
        ++g_stats.cp_writes;
        State& s = g_state;
        auto set = [&](uint32_t& reg_value, bool all_formats, uint32_t fmt) {
            if (reg_value == value) return;
            reg_value = value;
            if (all_formats) std::memset(layout_valid_, 0, sizeof layout_valid_);
            else layout_valid_[fmt] = false;
        };
        if (reg == 0x30) s.matidx_a = value, xhdr_stale_ = true;  // (the base matrix indices are in the header)
        else if (reg == 0x40) s.matidx_b = value, xhdr_stale_ = true;
        else if (reg == 0x50) set(s.vcd_lo, true, 0);
        else if (reg == 0x60) set(s.vcd_hi, true, 0);
        else if (reg >= 0x70 && reg < 0x78) set(s.vat[0][reg - 0x70], false, reg - 0x70);
        else if (reg >= 0x80 && reg < 0x88) set(s.vat[1][reg - 0x80], false, reg - 0x80);
        else if (reg >= 0x90 && reg < 0x98) set(s.vat[2][reg - 0x90], false, reg - 0x90);
        else if (reg >= 0xA0 && reg < 0xB0) s.array_base[reg - 0xA0] = value & 0x1FFFFFFF;
        else if (reg >= 0xB0) s.array_stride[reg - 0xB0] = value & 0xFF;
    }

    void bp_write(uint32_t word) {
        ++g_stats.bp_writes;
        const uint32_t reg = word >> 24;
        const uint32_t data = word & 0xFFFFFF;
        State& s = g_state;
        if (reg == 0xFE) {
            s.bp[0xFE] = data;
            return;
        }
        const uint32_t mask = s.bp[0xFE] & 0xFFFFFF;
        const uint32_t before = s.bp[reg];
        s.bp[reg] = (s.bp[reg] & ~mask) | (data & mask);
        s.bp[0xFE] = 0xFFFFFF;
        const uint32_t value = s.bp[reg];
        if (value != before) ++s.gen;

        if (reg >= 0xE0 && reg <= 0xE7) {
            const uint32_t slot = (reg - 0xE0) / 2;
            const bool konst = (value >> 23) & 1;
            auto s10 = [](uint32_t v) {
                v &= 0x7FF;
                return (v & 0x400 ? int(v) - 0x800 : int(v)) / 255.0f;
            };
            float* dst = konst ? s.tev_konst[slot] : s.tev_reg[slot];
            if ((reg & 1) == 0) {
                dst[0] = s10(value);
                dst[3] = s10(value >> 12);
            } else {
                dst[2] = s10(value);
                dst[1] = s10(value >> 12);
            }
        }
        if (reg == 0x65) {
            // LOADTLUT1: copy `count` 32-byte lines from the address given by LOADTLUT0 into TLUT memory.
            const uint32_t src = (s.bp[0x64] & 0xFFFFFF) << 5;  // 24 bits: the Wii has MEM2 above the 64 MB a GameCube field reaches
            const uint32_t offset = (value & 0x3FF) * 512;
            const uint32_t bytes = ((value >> 10) & 0x7FF) * 32;
            if (offset + bytes <= sizeof(s.tlut)) {
                std::memcpy(s.tlut + offset, g_mem.gp_ptr(src), bytes);
                if (g_two_stage && !g_snap_full) sink_tlut(offset, s.tlut + offset, bytes);
                ++s.tlut_gen;
            ++s.gen;
            }
        }
        if (reg == 0x47 || reg == 0x48) {
            // Draw-sync token: GXReadDrawSync reads it from the PE register at 0xCC00100E. It is written where the draws before it
            // are done: by the GL thread when there is one.
            if (g_graphics) sink_token(value);
            else write_token(value);
        } else if (reg == 0x45) {
            if (g_graphics) sink_flush_copies();  // GXSetDrawDone
        } else if (reg == 0x52) {
            efb_copy(value);
        }
    }

    // The EFB copy and the registers it reads, for GP_TRACE_FRAME and the diagnostic bundle: the copy command's
    // fields (BP 0x52), the source rectangle, destination, stride, Y scale, the vertical filter taps (BP 0x53/0x54),
    // the pixel format and the clear values.
    std::string copy_text(const CopyRequest& r, uint32_t value) const {
        const State& s = g_state;
        std::string t;
        using diag::appendf;
        appendf(t, "[COPY] to_xfb=%d clear=%d src=(%d,%d) %dx%d cmd=%06X dest=0x%06X stride=%u pe_control=%06X (pixel format %u, z format %u) clear AR=%06X GB=%06X z=%06X\n",
                r.to_xfb, r.clear, r.x, r.y, r.w, r.h, value, (s.bp[0x4B] & 0xFFFFFF) << 5, s.bp[0x4D] & 0x3FF, s.bp[0x43], s.bp[0x43] & 7,
                (s.bp[0x43] >> 3) & 7, s.bp[0x4F], s.bp[0x50], s.bp[0x51]);
        const uint32_t fmt = ((value >> 4) & 7) | (((value >> 3) & 1) << 3);
        const bool depth = (s.bp[0x43] & 7) == 3;
        const uint32_t yreg = s.bp[0x4E] & 0x1FF;
        int ow = r.w, oh = r.h;
        if ((value >> 9) & 1) ow = std::max(ow / 2, 1), oh = std::max(oh / 2, 1);
        if (((value >> 10) & 1) && yreg) oh = std::max(int((uint64_t(oh) * 256 + yreg / 2) / yreg), 1);
        appendf(t, "[COPY]   %s format=%X%s clamp(top=%u bottom=%u) yuv=%u gamma=%u half_scale/mipmap=%u y_scale=%u (bp4E=%03X: x%g) frame_to_field=%u intensity=%u bit16=%u -> %dx%d texels\n",
                depth ? "depth" : "colour", fmt, ((value >> 15) & 1) ? " (intensity: luma)" : "", value & 1, (value >> 1) & 1, (value >> 2) & 1,
                (value >> 7) & 3, (value >> 9) & 1, (value >> 10) & 1, yreg, yreg ? 256.0 / yreg : 0.0, (value >> 12) & 3, (value >> 15) & 1,
                (value >> 16) & 1, ow, oh);
        const uint32_t f53 = s.bp[0x53], f54 = s.bp[0x54];
        const int c[7] = {int(f53 & 63), int((f53 >> 6) & 63), int((f53 >> 12) & 63), int((f53 >> 18) & 63), int(f54 & 63), int((f54 >> 6) & 63), int((f54 >> 12) & 63)};
        const CopyFilter flt = make_copy_filter(f53, f54);
        appendf(t, "[COPY]   vertical filter bp53=%06X bp54=%06X taps %d %d %d %d %d %d %d: lines above/this/below = %d/%d/%d of 64 (%s; there is no enable bit, the SDK always writes the taps; 0 0 21 22 21 0 0 = unfiltered, all zero = never written = unfiltered)\n",
                f53, f54, c[0], c[1], c[2], c[3], c[4], c[5], c[6], flt.above, flt.centre, flt.below, flt.identity() ? "identity" : "ACTIVE");
        appendf(t, "[COPY]   bp47/48 token=%06X sample pattern bp01..04=%06X %06X %06X %06X genmode=%06X (msaa %u)\n", s.bp[0x48], s.bp[1], s.bp[2], s.bp[3], s.bp[4], s.bp[0],
                (s.bp[0] >> 9) & 1);
        return t;
    }

    void efb_copy(uint32_t value) {
        const State& s = g_state;
        CopyRequest r;
        r.to_xfb = (value >> 14) & 1;
        if (r.to_xfb) r.stamp_ns = std::chrono::steady_clock::now().time_since_epoch().count();
        if (!r.to_xfb) {
            uint32_t dest, bytes;
            if (renderer::copy_destination(s, value, &dest, &bytes) && dest != recent_copies_[0]) {
                for (int i = 3; i > 0; --i) recent_copies_[i] = recent_copies_[i - 1];
                recent_copies_[0] = dest;
            }
        }
        if (!r.to_xfb && g_two_stage && sguard::enabled()) {
            uint32_t dest, bytes;  // the store guard (gp_guard.h): the guest must not store there before the GL thread has written the copy
            if (renderer::copy_destination(s, value, &dest, &bytes)) sguard::add_copy(dest, bytes);
        }
        if (r.to_xfb && bench::g_timing) {
            r.parse_end_ns = bench::now_ns();
            r.parse_first_ns = g_parse_first_ns ? g_parse_first_ns : r.parse_end_ns;
            g_parse_first_ns = 0;
            r.stream_end = pipeline::on_render_thread() ? g_pipe_fed - buf_size_ + cmd_pos_ + 5 : 0;  // a BP command is 5 bytes
        }
        r.clear = (value >> 11) & 1;
        const uint32_t tl = s.bp[0x49], br = s.bp[0x4A];
        r.x = int(tl & 0x3FF);
        r.y = int((tl >> 10) & 0x3FF);
        r.w = int(br & 0x3FF) + 1;
        r.h = int((br >> 10) & 0x3FF) + 1;
        // A diagnostic bundle (diag.h) covers one whole frame: it starts after the XFB copy that follows the request and
        // ends with the next one, which is recorded as well. The copy that starts it belongs to the frame before.
        const diag::Trigger::Edge edge = r.to_xfb ? diag::g_trigger.frame_presented() : diag::Trigger::Edge::None;
        if (edge == diag::Trigger::Edge::Begin) diag::g_bundle.reset();
        r.diag = diag::g_trigger.capturing() && edge != diag::Trigger::Edge::Begin;
        const bool trace_stderr = tracing_frame();
        if (trace_stderr || r.diag) {
            const std::string text = copy_text(r, value);
            if (trace_stderr) std::fputs(text.c_str(), stderr);
            if (r.diag) {
                diag::Bundle& b = diag::g_bundle;
                b.trace += text;
                b.count(r.to_xfb ? "efb copies to the XFB" : "efb copies to a texture");
                diag::note_copy_features(b, value, s.bp[0x53], s.bp[0x54], (s.bp[0x43] & 7) == 3);
            }
        }
        if (r.to_xfb && g_two_stage && sguard::enabled()) {
            // The draws of the frame are all queued: seal their textures now, so that the GL thread releases them when it has drawn them, before it
            // presents the frame (the swap waits for the display), not after it (gp_guard.h).
            sink_release_textures(sguard::seal_batch());
            g_batch_registered = false;
        }
        if (g_graphics) sink_copy_efb(r);
        if (r.diag && edge == diag::Trigger::Edge::Finish) {
            sink_sync();  // the GL thread has captured the pictures of the frame
            diag::g_bundle.trace += g_timeline_text ? g_timeline_text() : std::string("[TIMELINE] not recorded: start the game with GCRECOMP_BENCH=1\n");
            diag::finish(g_frames);
        }
        if (r.to_xfb) {
            ++g_frames;
            record::on_frame_end();
        }
    }

    // The register state a draw runs with, one [STATE] line per unit: what GP_TRACE_STATE prints and a diagnostic bundle
    // records for every draw whose state differs from the previous one's.
    std::string state_text() const {
        const State& s = g_state;
        std::string t;
        using diag::appendf;
        const uint32_t zm = s.bp[0x40], cm0 = s.bp[0x41], cm1 = s.bp[0x42], ac = s.bp[0xF3];
        appendf(t, "[STATE] gen=%06X zmode=%02X blend=%04X/%04X acmp=%06X scissor=%06X/%06X cullmode=%u\n", s.bp[0], zm, cm0, cm1, ac, s.bp[0x20], s.bp[0x21], (s.bp[0] >> 14) & 3);
        const BlendState bl = decode_blend(cm0, cm1);
        appendf(t, "[STATE]   z: test=%u func=%u write=%u early=%u | blend=%u logic=%u(op %u) src=%u dst=%u subtract=%u colour_update=%u alpha_update=%u dither=%u dst_alpha=%u(%u) | alpha test: c0=%u ref0=%u logic=%u c1=%u ref1=%u\n",
                zm & 1, (zm >> 1) & 7, (zm >> 4) & 1, (s.bp[0x43] >> 6) & 1, bl.blend, bl.logic_op, bl.logic_mode, bl.src_factor, bl.dst_factor, bl.subtract, bl.color_update,
                bl.alpha_update, (cm0 >> 2) & 1, bl.const_alpha, bl.const_alpha_value, (ac >> 16) & 7, ac & 0xFF, (ac >> 22) & 3, (ac >> 19) & 7, (ac >> 8) & 0xFF);
        const uint32_t stl = s.bp[0x20], str = s.bp[0x21];
        appendf(t, "[STATE]   viewport wd=%g ht=%g xo=%g yo=%g zr=%g far=%g efb_offset=%06X | scissor (%d,%d)-(%d,%d) | projection %g %g %g %g %g %g %s\n",
                s.xf_float(0x101A), s.xf_float(0x101B), s.xf_float(0x101D), s.xf_float(0x101E), s.xf_float(0x101C), s.xf_float(0x101F), s.bp[0x59],
                int((stl >> 12) & 0x7FF) - 342, int(stl & 0x7FF) - 342, int((str >> 12) & 0x7FF) - 342, int(str & 0x7FF) - 342, s.xf_float(0x1020), s.xf_float(0x1021),
                s.xf_float(0x1022), s.xf_float(0x1023), s.xf_float(0x1024), s.xf_float(0x1025), s.xf[0x1026] ? "orthographic" : "perspective");
        static const char* const cin[16] = {"CPREV", "APREV", "C0", "A0", "C1", "A1", "C2", "A2", "TEXC", "TEXA", "RASC", "RASA", "1", "0.5", "KONST", "0"};
        static const char* const ain[8] = {"APREV", "A0", "A1", "A2", "TEXA", "RASA", "KONST", "0"};
        static const char* const bias[4] = {"+0", "+0.5", "-0.5", "COMPARE"};
        static const char* const scale[4] = {"x1", "x2", "x4", "x0.5"};
        static const char* const dest[4] = {"PREV", "C0", "C1", "C2"};
        const int nst = int(((s.bp[0] >> 10) & 0xF) + 1);
        bool used[8] = {};
        for (int i = 0; i < nst; ++i) {
            const uint32_t ce = s.bp[0xC0 + 2 * i], ae = s.bp[0xC1 + 2 * i], tref = s.bp[0x28 + i / 2], ksel = s.bp[0xF6 + i / 2];
            appendf(t, "[STATE] stage%d color=%06X alpha=%06X tref=%06X ksel=%06X\n", i, ce, ae, tref, ksel);
            const uint32_t tb = (i & 1) ? (tref >> 12) : tref;
            if ((tb >> 6) & 1) used[tb & 7] = true;
            appendf(t, "[STATE]   stage%d: rgb %s = (%s %s lerp(%s,%s,%s) %s) %s clamp=%u | a %s = (%s %s lerp(%s,%s,%s) %s) %s clamp=%u | tex map%u coord%u %s ras chan%u | kcolor sel %u kalpha sel %u\n",
                    i, dest[(ce >> 22) & 3], cin[ce & 15], (ce >> 18) & 1 ? "-" : "+", cin[(ce >> 12) & 15], cin[(ce >> 8) & 15], cin[(ce >> 4) & 15], bias[(ce >> 16) & 3],
                    scale[(ce >> 20) & 3], (ce >> 19) & 1, dest[(ae >> 22) & 3], ain[(ae >> 4) & 7], (ae >> 18) & 1 ? "-" : "+", ain[(ae >> 13) & 7], ain[(ae >> 10) & 7],
                    ain[(ae >> 7) & 7], bias[(ae >> 16) & 3], scale[(ae >> 20) & 3], (ae >> 19) & 1, tb & 7, (tb >> 3) & 7, (tb >> 6) & 1 ? "on" : "off", (tb >> 7) & 7,
                    (i & 1) ? (ksel >> 14) & 31 : (ksel >> 4) & 31, (i & 1) ? (ksel >> 19) & 31 : (ksel >> 9) & 31);
        }
        for (int i = 0; i < 4; ++i)
            appendf(t, "[STATE] reg%d=(%g %g %g %g) konst%d=(%g %g %g %g)\n", i, s.tev_reg[i][0], s.tev_reg[i][1], s.tev_reg[i][2], s.tev_reg[i][3], i,
                    s.tev_konst[i][0], s.tev_konst[i][1], s.tev_konst[i][2], s.tev_konst[i][3]);
        for (int i = 0; i < 8; ++i)
            appendf(t, "[STATE] texgen%d info=%05X  map%d mode0=%06X img0=%06X img3=%06X\n", i, s.xf[0x1040 + i], i, s.bp[0x80 + (i < 4 ? i : i + 0x1C)],
                    s.bp[0x88 + (i < 4 ? i : i + 0x1C)], s.bp[0x94 + (i < 4 ? i : i + 0x1C)]);
        static const char* const wrap[4] = {"clamp", "repeat", "mirror", "?"};
        static const char* const minf[8] = {"nearest", "nearest/mip-nearest", "nearest/mip-linear", "?", "linear", "linear/mip-nearest", "linear/mip-linear", "?"};
        for (int m = 0; m < 8; ++m) {
            if (!used[m]) continue;
            const uint32_t mode0 = s.bp[m < 4 ? 0x80 + m : 0xA0 + (m - 4)], mode1 = s.bp[m < 4 ? 0x84 + m : 0xA4 + (m - 4)];
            const uint32_t img0 = s.bp[m < 4 ? 0x88 + m : 0xA8 + (m - 4)], img3 = s.bp[m < 4 ? 0x94 + m : 0xB4 + (m - 4)];
            const uint32_t w = (img0 & 0x3FF) + 1, h = ((img0 >> 10) & 0x3FF) + 1, fmt = (img0 >> 20) & 0xF;
            appendf(t, "[STATE]   map%d: %ux%u fmt=%X addr=%06X wrap=%s/%s mag=%s min=%s lod_bias=%g lod=[%g,%g] levels=%u (mode0=%06X mode1=%06X)\n", m, w, h, fmt,
                    (img3 & 0xFFFFFF) << 5, wrap[mode0 & 3], wrap[(mode0 >> 2) & 3], (mode0 & 0x10) ? "linear" : "nearest", minf[(mode0 >> 5) & 7], lod_bias_of(mode0),
                    min_lod_of(mode1), max_lod_of(mode1), mip_level_count(w, h, mode0, mode1), mode0, mode1);
        }
        const FogParams fog = decode_fog(s.bp);
        appendf(t, "[STATE] fog=%06X/%06X/%06X/%06X colour=%06X range=%06X/%06X ind=%06X genmode_ind=%u\n", s.bp[0xEE], s.bp[0xEF], s.bp[0xF0], s.bp[0xF1],
                s.bp[0xF2], s.bp[0xE8], s.bp[0xE9], s.bp[0x10], (s.bp[0] >> 16) & 7);
        const bool range_adjust = (s.bp[0xE8] >> 10) & 1;
        const uint32_t indirect = indirect_tev_stages(s.bp), unsupported = indirect_unsupported(s.bp);
        appendf(t, "[STATE]   fog type=%u%s ortho=%u | range adjust %s (centre %u)%s | indirect TEV stages mask=%X%s\n", fog.type, fog.type == kFogOff ? " (off)" : "", fog.ortho,
                range_adjust ? "ON" : "off", s.bp[0xE8] & 0x3FF, range_adjust ? " NOT IMPLEMENTED" : "", indirect,
                unsupported ? (unsupported & 1 ? (unsupported & 2 ? " bump alpha + S/T matrix NOT IMPLEMENTED" : " bump alpha NOT IMPLEMENTED") : " S/T matrix NOT IMPLEMENTED") : "");
        if (indirect) {
            appendf(t, "[STATE]   indirect: stages=%u iref=%06X ras1_ss=%06X/%06X\n", (s.bp[0] >> 16) & 7, s.bp[0x27], s.bp[0x25], s.bp[0x26]);
            for (int n = 0; n < 3; ++n) {
                const IndirectMatrix m = decode_indirect_matrix(s.bp, n);
                appendf(t, "[STATE]   indirect matrix %d: [%g %g %g; %g %g %g] x 2^%d (regs %06X %06X %06X)\n", n, m.m[0][0], m.m[0][1], m.m[0][2], m.m[1][0], m.m[1][1],
                        m.m[1][2], m.scale_exp, s.bp[0x06 + 3 * n], s.bp[0x07 + 3 * n], s.bp[0x08 + 3 * n]);
            }
            for (int i = 0; i < 16; ++i) {
                if (!((indirect >> i) & 1)) continue;
                const IndirectStage st = decode_indirect_stage(s.bp, i);
                const IndirectOrder o = decode_indirect_order(s.bp, int(st.ind_stage));
                appendf(t, "[STATE]   indirect TEV stage %d (IND_CMD %06X): ind stage %u map%u coord%u scale 1/2^%u,1/2^%u | format ITF_%s bias %c%c%c bump alpha %u matrix sel %u wrap %u/%u%s%s\n", i,
                        s.bp[0x10 + i] & 0x1FFFFF, st.ind_stage, o.map, o.coord, o.scale_s, o.scale_t, st.format == 0 ? "8" : st.format == 1 ? "5" : st.format == 2 ? "4" : "3",
                        (st.bias & 1) ? 'S' : '-', (st.bias & 2) ? 'T' : '-', (st.bias & 4) ? 'U' : '-', st.bump_alpha, st.matrix, st.wrap_s, st.wrap_t,
                        st.add_previous ? " +previous" : "", st.unmodified_lod ? " lod-unmodified" : "");
            }
        }
        return t;
    }

    void dump_state() const { std::fputs(state_text().c_str(), stderr); }

    // The depth-of-field pass of the field maps: after the scene's copy to a texture, the game draws that copy back over the picture as full-screen
    // quads, a little larger than the picture and half transparent, each tested against the scene's depth (compare on, no write), so what is behind
    // a depth is drawn again, offset and blended: the blur behind the characters. The world map draws its copy back with the depth test off.
    bool is_depth_blur_pass(Primitive prim, uint32_t count) const {
        const State& s = g_state;
        if (prim != kQuads || count != 4 || s.xf[0x1026] == 0) return false;
        const uint32_t z = s.bp[0x40];
        if ((z & 1) == 0 || (z & 0x10) != 0 || ((z >> 1) & 7) == 7) return false;  // the depth test on, not always passing, and no depth write
        return is_scene_copy(0);                                                    // map 0 is a copy of the scene
    }

    // Whether texture map `m` holds a copy of the scene the game made (EFB to texture) a little while ago.
    bool is_scene_copy(uint32_t m) const {
        const State& s = g_state;
        const uint32_t addr = (s.bp[(m < 4 ? 0x94u : 0xB0u) + m] & 0xFFFFFF) << 5;
        for (uint32_t c : recent_copies_)
            if (c != 0 && c == addr) return true;
        return false;
    }

    // The widescreen picture shapes narrow the 2D layers to a 4:3 picture in the middle of a wide window. What the game draws over the whole picture as a backdrop is not
    // narrowed, so it fills the window instead of leaving the scene's sides uncovered: any draw textured with a copy of the scene (the save menu's
    // background, the shards and the ripples of the battle transitions, the results screen), and an untextured one that reaches the picture's left or right
    // edge (a fade, a tint, the lines of a gradient veil). Movies and other pictures, textured with something else, stay 4:3.
    bool keeps_full_width(uint32_t count, const Layout& l, const uint8_t* data) const {
        const State& s = g_state;
        if (s.xf[0x1026] == 0 || l.pos == kNone || l.pmidx || l.pos_dec == nullptr) return false;
        const uint32_t tref = s.bp[0x28];
        if ((tref & 0x40) != 0) return is_scene_copy(tref & 7);  // stage 0 reads a texture
        if (count > 64) return false;
        const uint32_t base_pos_mtx = s.matidx_a & 0x3F;
        uint32_t skip = 0;
        for (int i = 0; i < 8; ++i) skip += l.texmidx[i] ? 1u : 0u;
        const float a = s.xf_float(0x1020), b = s.xf_float(0x1021);  // orthographic: x_ndc = a * x + b
        float lo = 1e30f, hi = -1e30f;
        for (uint32_t v = 0; v < count; ++v) {
            const uint8_t* p = data + size_t(v) * l.size + skip;
            if (l.pos == kIndex8) p = g_mem.gp_ptr(s.array_base[0]) + size_t(*p) * s.array_stride[0];
            else if (l.pos == kIndex16) p = g_mem.gp_ptr(s.array_base[0]) + size_t(be16(p)) * s.array_stride[0];
            float pos[3];
            l.pos_dec(p, l.pos_scale, pos);
            const float x = pos[0] * s.xf_float(base_pos_mtx * 4) + pos[1] * s.xf_float(base_pos_mtx * 4 + 1) + pos[2] * s.xf_float(base_pos_mtx * 4 + 2) + s.xf_float(base_pos_mtx * 4 + 3);
            const float ndc = a * x + b;
            lo = std::min(lo, ndc), hi = std::max(hi, ndc);
        }
        return lo <= -0.99f || hi >= 0.99f;
    }

    void draw(Primitive prim, uint32_t count, const Layout& l, const uint8_t* data) {
        if (count == 0) return;
        ++g_stats.draws;
        g_stats.vertices += count;
        if (!g_graphics) return;
        if (g_remove_depth_blur.load(std::memory_order_relaxed) && is_depth_blur_pass(prim, count)) return;
        float wide = g_projection_x_scale.load(std::memory_order_relaxed);  // widescreen: the x scale of the projection, 1 = the game's own
        if (wide != 1.0f) {
            // A draw into a part of the picture (the minimap, a portrait) or into a render target the game copies to a texture is not widened, whether its
            // projection is perspective or orthographic: only what covers the whole picture shows more at the sides. The world map's monsters render
            // their shadow into a 400x400 viewport with an orthographic projection; narrowing that as a 2D layer squeezed the silhouette the ground then
            // samples, and the shadow landed beside the monster.
            if (2.0f * std::fabs(g_state.xf_float(0x101A)) < 600.0f) wide = 1.0f;
            else if (keeps_full_width(count, l, data)) wide = 1.0f;
        }
        static uint32_t parse_sample_counter = 0;
        bench::ScopedNs timer(g_render_stats.parse_ns, (++parse_sample_counter & (bench::ScopedNs::kSample - 1)) == 0);  // one draw in eight, counted eight times

        const State& s = g_state;
        const uint32_t num_texgens = s.bp[0x00] & 0xF;
        const uint32_t ntexgens = std::min<uint32_t>(num_texgens, 8);
        // Compact vertices: only the texcoord sets the generators write (see kVertexHeadFloats).
        const bool compact = g_compact_vertices;
        // The lighting state, once per draw that has any; a lit draw may be lit by the vertex shader (GCRECOMP_GPU_LIGHT): its vertices then carry
        // the vertex colours as decoded and the view-space position and normal, 6 floats more.
        static const bool g_simd = !std::getenv("GCRECOMP_GP_SIMD_LIGHT") || std::atoi(std::getenv("GCRECOMP_GP_SIMD_LIGHT")) != 0;  // =0: one vertex at a time (A/B)
        const bool lit = ((s.xf[0x100E] | s.xf[0x100F] | s.xf[0x1010] | s.xf[0x1011]) & 2) != 0;
        // Matrix indices of the draw; a vertex may override them with the indices stored in it.
        const uint32_t base_pos_mtx = s.matidx_a & 0x3F;
        uint32_t base_tex_mtx[8];
        for (int i = 0; i < 8; ++i)
            base_tex_mtx[i] = i < 4 ? (s.matidx_a >> (6 * (i + 1))) & 0x3F : (s.matidx_b >> (6 * (i - 4))) & 0x3F;
        // GCRECOMP_GPU_XFORM: the vertex shader transforms (and lights, lit or not) the draw: it needs the lighting state, and raw vertices.
        bool xform = false;
        uint32_t xns = 0;
        if (g_gpu_xform) {
            const bool tri = prim == kTriangles || prim == kTriangleStrip || prim == kTriangleFan || prim == kQuads;
            if (l.any_texmidx) ++g_stats.gpu_xform_fb_tex_matrix_index;
            else if (!tri) ++g_stats.gpu_xform_fb_primitive;
            else if (!compact || tracing_frame() || diag::g_trigger.capturing()) ++g_stats.gpu_xform_fb_other;
            else xform = true;
            if (xform) {
                ++g_stats.gpu_xform_draws;
                for (uint32_t i = 0; i < ntexgens; ++i) {
                    const uint32_t row = (s.xf[0x1040 + i] >> 7) & 0x1F;
                    if (row >= 5 && row <= 12) xns = std::max(xns, row - 4);  // the coordinate sets the generators read
                }
            } else {
                ++g_stats.gpu_xform_fallback_draws;
            }
        }
        if ((lit || xform) && !light_valid_) {
            prepare_lighting(s.xf, light_);
            light_valid_ = true;
            ++light_gen_;
        }
        bool gpu_lit = false;
        if (lit && g_gpu_light && !xform) {
#ifdef GCRECOMP_PARSER_SSE2
            gpu_lit = compact && g_simd && !tracing_frame() && !diag::g_trigger.capturing();  // the four-vertex block does it; a traced draw does not
#endif
            if (gpu_lit) {
                ++g_stats.gpu_light_draws;
                sink_lighting(light_, light_gen_);
            } else {
                ++g_stats.gpu_light_fallback_draws;
            }
        }
        if (xform) sink_lighting(light_, light_gen_);
        const bool xpm = xform && l.pmidx;
        bool xpal = false;
        uint32_t xsent = 0;
        if (xform) {
            // The constants of the draw: sent when they differ from those of the draw before (a new header gets the next serial), the palette when the XF
            // matrix memory changed since the last one (a new palette gets the next serial and is named in the header).
            if (xpm && pal_dirty_) {
                xpal = true;
                pal_dirty_ = false;
                ++g_pserial;
                ++g_stats.gpu_xform_palettes;
            }
            // The header is a function of the register state (s.gen counts every BP / XF write) and of the palette: while those are those of the
            // last draw's, so is the header, and it is not built.
            const bool unchanged = xlast_valid_ && !xhdr_stale_ && xgen_ == s.gen && xgen_wide_ == wide && xgen_pm_ == xpm && (!xpm || xgen_pserial_ == g_pserial);
            if (!unchanged) {
                const uint32_t hdr = xform_constants(s, base_pos_mtx, base_tex_mtx, xpm ? xform_palette_index(g_pserial) : -1, wide, xhdr_);
                xgen_ = s.gen, xgen_wide_ = wide, xgen_pm_ = xpm, xgen_pserial_ = g_pserial;
                xhdr_stale_ = false;
                if (!xlast_valid_ || xlast_n_ != hdr || std::memcmp(xlast_, xhdr_, size_t(hdr) * 16) != 0) {
                    std::memcpy(xlast_, xhdr_, size_t(hdr) * 16);
                    xlast_n_ = hdr;
                    xlast_valid_ = true;
                    ++g_hserial;
                    ++g_stats.gpu_xform_headers;
                    xsent = hdr;
                }
            }
        }
        const uint32_t xvec4 = xsent + (xpal ? uint32_t(kXformPaletteVec4) : 0u);
        const uint32_t stride = xform ? 6 + (lit ? 3u : 0u) + 2 * xns + (xpm ? 1u : 0u)
                                      : (compact ? uint32_t(kVertexHeadFloats) + 3 * ntexgens : uint32_t(kVertexFloats)) + (gpu_lit ? 6u : 0u);
        const int layout_idx = xform ? 18 + (xpm ? 18 : 0) + (lit ? 9 : 0) + int(xns) : int(compact ? ntexgens : 8u) + (gpu_lit ? 9 : 0);
        float* const vertices = sink_vertex_storage(prim, count, stride, layout_idx, xvec4);
        const float xidx = xform_header_index(g_hserial);
        stress_point();

        // Projection (XF 0x1020..0x1026).
        const bool ortho = s.xf[0x1026] != 0;
        const float p0 = s.xf_float(0x1020) * wide, p1 = s.xf_float(0x1021) * wide, p2 = s.xf_float(0x1022),
                    p3 = s.xf_float(0x1023), p4 = s.xf_float(0x1024), p5 = s.xf_float(0x1025);
        // Viewport depth mapping (XF 0x101C zRange, 0x101F far).
        const float z_range = s.xf_float(0x101C), far_z = s.xf_float(0x101F);

        // The material colours as floats, unpacked again only when the registers change (eight divisions).
        float mat_color[2][4];
        if (mat_words_[0] != s.xf[0x100C] || mat_words_[1] != s.xf[0x100D] || !mat_valid_) {
            mat_words_[0] = s.xf[0x100C];
            mat_words_[1] = s.xf[0x100D];
            unpack_rgba8(mat_words_[0], mat_cache_[0]);
            unpack_rgba8(mat_words_[1], mat_cache_[1]);
            mat_valid_ = true;
        }
        std::memcpy(mat_color, mat_cache_, sizeof mat_color);

        const bool trace_stderr = tracing_frame();
        const bool trace_diag = diag::g_trigger.capturing();
        const bool trace = trace_stderr || trace_diag;
        static int trace_n = 0;
        // Several frames can be traced one after the other (the script command `trace-frame` repeated): the draws are
        // numbered from 1 in each, and trace_ordinal counts the traced frames (0 for the first). A diagnostic bundle
        // numbers its draws the same way but does not take part in the count of traced frames.
        static uint64_t trace_last_frame = ~uint64_t(0), ordinal_last_frame = ~uint64_t(0);
        static int trace_ordinal = -1;
        static std::string last_state;  // the state dump of the previous draw of a bundle: repeated dumps are not written
        static int last_state_draw = 0;
        if (trace && g_frames != trace_last_frame) {
            trace_last_frame = g_frames;
            trace_n = 0;
            last_state.clear();
        }
        if (trace_stderr && g_frames != ordinal_last_frame) {
            ordinal_last_frame = g_frames;
            ++trace_ordinal;
        }
        if (trace) {
            ++trace_n;
            // GP_TRACE_STATE=n[,m...]: full TEV / texture / raster state at those draws of the traced frame.
            if (trace_stderr) {
                if (const char* list = std::getenv("GP_TRACE_STATE")) {
                    for (const char* q = list; *q;) {
                        char* end;
                        const long n = std::strtol(q, &end, 10);
                        if (n == trace_n) dump_state();
                        q = *end ? end + 1 : end;
                    }
                }
            }
            trace_emit(trace_stderr, trace_diag,
                       "[DRAW] #%d prim=%u n=%u vsize=%u vcd=%06X/%04X gen=%06X tev=%u z=%02X blend=%04X acmp=%06X cc0=%06X ca0=%06X tref0=%06X img0=%06X/%06X ntexg=%u proj=%g %g %g %g %g %g o=%u vp=%g %g %g %g\n",
                       trace_n, unsigned(prim), count, l.size, s.vcd_lo, s.vcd_hi, s.bp[0], ((s.bp[0] >> 10) & 0xF) + 1, s.bp[0x40], s.bp[0x41], s.bp[0xF3],
                       s.bp[0xC0], s.bp[0xC1], s.bp[0x28], s.bp[0x88], s.bp[0x94], num_texgens, p0, p1, p2, p3, p4, p5, ortho, s.xf_float(0x101A),
                       s.xf_float(0x101B), s.xf_float(0x101D), s.xf_float(0x101E));
            if (trace_diag) {
                diag::Bundle& b = diag::g_bundle;
                b.count("draws");
                b.count("vertices", count);
                static const char* const kPrimitive[8] = {"draws: quads", "draws: 1?", "draws: triangles", "draws: triangle strips", "draws: triangle fans", "draws: lines",
                                                          "draws: line strips", "draws: points"};
                b.count(kPrimitive[unsigned(prim) & 7]);
                if (s.bp[0x41] & 1) b.count("draws: alpha blended");
                if (((s.bp[0] >> 10) & 0xF) + 1 >= 4) b.count("draws: 4 or more TEV stages");
                diag::note_draw_features(b, s.bp, s.xf);
                // Every draw is followed by the state it ran with, written in full when it differs from the previous draw's.
                std::string state = state_text();
                if (state != last_state) {
                    b.trace += "[DRAW] state of draw #" + std::to_string(trace_n) + ":\n" + state;
                    last_state = std::move(state);
                    last_state_draw = trace_n;
                } else {
                    b.trace += "[DRAW] state of draw #" + std::to_string(trace_n) + " = state of draw #" + std::to_string(last_state_draw) + "\n";
                }
            }
            // GP_TRACE_BT=first-last (or `ortho`): the guest call chain that fed those draws, as `[bt] #N bt: ...`
            // lines for tools/guest-watch.py (which guest code draws the fade quad, the HUD...).
            static int bt_first = -1, bt_last = -1;
            static bool bt_ortho = false;
            static const bool bt_parsed = [] {
                if (const char* e = std::getenv("GP_TRACE_BT")) {
                    if (!std::strcmp(e, "ortho")) bt_ortho = true;
                    else if (std::sscanf(e, "%d-%d", &bt_first, &bt_last) == 1) bt_last = bt_first;
                }
                return true;
            }();
            (void)bt_parsed;
            if (trace_stderr && ((trace_n >= bt_first && trace_n <= bt_last) || (bt_ortho && ortho))) {
                std::fprintf(stderr, "[bt] #%d", trace_n);
                print_call_chain(stderr);
                std::fprintf(stderr, "\n");
            }
        }
        // The normal only matters when one of the four channel controls (XF 0x100E..0x1011) has lighting enabled.
        // Indexed attribute arrays: the host address of each array once per draw (guest RAM is contiguous), not a
        // translation per vertex and attribute.
        const uint8_t* array_ptr[16];
        for (uint32_t k = 0; k < l.narrays; ++k) array_ptr[l.arrays[k]] = g_mem.gp_ptr(s.array_base[l.arrays[k]]);
        // Texture coordinate generators: source row and projectivity of each, decoded once.
        struct TexGen { uint32_t row; bool projective; uint32_t info; };
        TexGen texgens[8];
        for (uint32_t i = 0; i < ntexgens; ++i) {
            const uint32_t info = s.xf[0x1040 + i];
            texgens[i] = {(info >> 7) & 0x1F, bool((info >> 1) & 1), info};
        }
        // What the layout fixes for every vertex of the draw (make_layout): component sizes, which attributes are present.
        const uint32_t pos_csize = l.pos_csize, nrm_csize = l.nrm_csize;
        const uint32_t pos_direct = l.pos_direct, nrm_direct = l.nrm_direct;
        const uint32_t nrm_shift = l.nrm_shift;
        const uint32_t* const tex_csize = l.tex_csize;
        const uint32_t* const tex_comps = l.tex_comps;
        const uint32_t* const tex_direct = l.tex_direct;
        const uint32_t* const tex_used = l.tex_used;
        const uint32_t ntex = l.ntex_used;
        const bool any_texmidx = l.any_texmidx;
        // Absent texture coordinate sets keep (0, 0, 1) (a full vertex; a compact one leaves them out).
        static const float uv_default[8 * 3] = {0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1};
        float pos_one[3] = {0, 0, 0}, nrm_one[3] = {0, 0, 0}, st_one[8][2] = {};
        float color_store[2][4];
        std::memcpy(color_store, mat_color, sizeof color_store);
        // Without lighting each channel component is its material source: the vertex color or the register.
        const float* unlit_source[2][4];  // (the one-vertex path: its colours are color_store)
        for (int c = 0; c < 2; ++c) {
            const uint32_t cc = s.xf[0x100E + c], ac = s.xf[0x1010 + c];
            for (int i = 0; i < 4; ++i) unlit_source[c][i] = ((i < 3 ? cc : ac) & 1) ? &color_store[c][i] : &mat_color[c][i];
        }
        if (xform) {
            // The constants the shader transforms with (see DrawCall::xdata): the position matrix, the normal matrix, the projection and the
            // depth mapping, the generators and their matrices; the same values the CPU path reads, as floats.
            if (xsent) std::memcpy(g_xdata, xhdr_, size_t(xsent) * 16);
            if (xpal) xform_palette(s, g_xdata + 4 * xsent);
        }
        uint32_t tex_mtx_own[8];
#ifdef GCRECOMP_PARSER_SSE2
        const bool fast = !trace && g_simd && !xform;
        BlockCtx bc;
        Block blk;
        int nq = 0;
        if (fast) {
            bc.s = &s;
            bc.ortho = ortho;
            bc.lit = lit;
            bc.pmidx = l.pmidx;
            bc.any_texmidx = any_texmidx;
            bc.compact = compact;
            bc.gpu_light = gpu_lit;
            bc.uv_base = gpu_lit ? 18u : 12u;
            bc.p[0] = p0, bc.p[1] = p1, bc.p[2] = p2, bc.p[3] = p3, bc.p[4] = p4, bc.p[5] = p5;
            bc.far_z = far_z;
            bc.z_range = z_range;
            bc.light = &light_;
            bc.ntexgens = ntexgens;
            bc.base_pos_mtx = base_pos_mtx;
            std::memcpy(bc.base_tex_mtx, base_tex_mtx, sizeof bc.base_tex_mtx);
            for (uint32_t i = 0; i < ntexgens; ++i) bc.row[i] = texgens[i].row, bc.projective[i] = texgens[i].projective;
            for (int c = 0; c < 2; ++c)
                for (int i = 0; i < 4; ++i) bc.unlit_from_vertex[c][i] = (((i < 3 ? s.xf[0x100E + c] : s.xf[0x1010 + c]) & 1) != 0);
            std::memcpy(bc.mat_color, mat_color, sizeof bc.mat_color);
            for (int k = 0; k < 6; ++k) bc.vp[k] = _mm_set1_ps(bc.p[k]);
            bc.vfar = _mm_set1_ps(far_z);
            bc.vrange = _mm_set1_ps(z_range);
            if (!l.pmidx)
                for (uint32_t k = 0; k < 12; ++k) bc.pm_coef[k] = _mm_set1_ps(s.xf_float(base_pos_mtx * 4 + k));
            if (!any_texmidx)
                for (uint32_t i = 0; i < ntexgens; ++i)
                    for (uint32_t k = 0; k < 12; ++k) bc.tm_coef[i][k] = _mm_set1_ps(s.xf_float(base_tex_mtx[i] * 4 + k));
            std::memset(blk.pos, 0, sizeof blk.pos);
            std::memset(blk.nrm, 0, sizeof blk.nrm);
            std::memset(blk.st, 0, sizeof blk.st);
            for (int q = 0; q < 4; ++q) std::memcpy(blk.col[q], mat_color, sizeof mat_color);
        }
#else
        const bool fast = false;
#endif
        const uint8_t* p = data;
        for (uint32_t v = 0; v < count; ++v) {
            float* out = vertices + size_t(v) * stride;
#ifdef GCRECOMP_PARSER_SSE2
            // This vertex's slot in the block (the one-vertex path decodes into its own arrays).
            float* const pos = fast ? blk.pos[nq] : pos_one;
            float* const nrm = fast ? blk.nrm[nq] : nrm_one;
            float (*const st)[2] = fast ? blk.st[nq] : st_one;
            float (*const color)[4] = fast ? blk.col[nq] : color_store;
#else
            float* const pos = pos_one;
            float* const nrm = nrm_one;
            float (*const st)[2] = st_one;
            float (*const color)[4] = color_store;
#endif
            uint32_t pos_mtx = base_pos_mtx;
            const uint32_t* tex_mtx = base_tex_mtx;
            if (l.pmidx) pos_mtx = *p++ & 0x3F;
            if (any_texmidx) {
                std::memcpy(tex_mtx_own, base_tex_mtx, sizeof tex_mtx_own);
                for (int i = 0; i < 8; ++i)
                    if (l.texmidx[i]) tex_mtx_own[i] = *p++ & 0x3F;
                tex_mtx = tex_mtx_own;
            }

            auto fetch = [&](AttrMode mode, uint32_t array, uint32_t direct_size) -> const uint8_t* {
                if (mode == kDirect) {
                    const uint8_t* q = p;
                    p += direct_size;
                    return q;
                }
                uint32_t index;
                if (mode == kIndex8) index = *p++;
                else {
                    index = be16(p);
                    p += 2;
                }
                return array_ptr[array] + size_t(index) * s.array_stride[array];
            };

            if (l.pos != kNone) {
                const uint8_t* q = fetch(l.pos, 0, pos_direct);
                l.pos_dec(q, l.pos_scale, pos);
            }
            // Normal (the first three components; binormal and tangent of NBT are not used).
            if (l.nrm != kNone) {
                const uint8_t* q = fetch(l.nrm, 1, nrm_direct);
                l.nrm_dec(q, l.nrm_scale, nrm);
            }

            // Vertex colors; the material registers stand in where the vertex has none.
            for (int c = 0; c < 2; ++c) {
                if (l.col[c] != kNone) {
                    const uint8_t* q = fetch(l.col[c], 2 + c, color_size(l.col_fmt[c]));
                    read_color(q, l.col_fmt[c], color[c]);
                }
            }

            for (uint32_t k = 0; k < ntex; ++k) {
                const uint32_t t = tex_used[k];
                const uint8_t* q = fetch(l.tex[t], 4 + t, tex_direct[t]);
                l.tex_dec[t](q, l.tex_scale[t], st[t]);
            }

            if (xform) {
                // Raw attributes: the shader does the rest (the slot at 3 is the index of the draw's constants, which the renderer writes).
                out[0] = pos[0], out[1] = pos[1], out[2] = pos[2], out[3] = xidx;
                {
                    uint8_t* const cb = reinterpret_cast<uint8_t*>(out + 4);  // every colour is an 8-bit integer / 255 (read_color, unpack_rgba8)
#ifdef GCRECOMP_PARSER_SSE2
                    const __m128 k255 = _mm_set1_ps(255.0f), half = _mm_set1_ps(0.5f);
                    const __m128i a = _mm_cvttps_epi32(_mm_add_ps(_mm_mul_ps(_mm_loadu_ps(color[0]), k255), half));
                    const __m128i b = _mm_cvttps_epi32(_mm_add_ps(_mm_mul_ps(_mm_loadu_ps(color[1]), k255), half));
                    const __m128i w = _mm_packs_epi32(a, b);
                    _mm_storel_epi64(reinterpret_cast<__m128i*>(cb), _mm_packus_epi16(w, w));
#else
                    for (int c = 0; c < 2; ++c)
                        for (int i = 0; i < 4; ++i) cb[c * 4 + i] = uint8_t(color[c][i] * 255.0f + 0.5f);
#endif
                }
                float* o = out + 6;
                if (lit) {
                    o[0] = nrm[0], o[1] = nrm[1], o[2] = nrm[2];
                    o += 3;
                }
                for (uint32_t t = 0; t < xns; ++t) o[2 * t] = st[t][0], o[2 * t + 1] = st[t][1];
                if (xpm) o[2 * xns] = float(pos_mtx);
                continue;
            }
#ifdef GCRECOMP_PARSER_SSE2
            if (fast) {
                blk.pmtx[nq] = pos_mtx;
                if (any_texmidx) std::memcpy(blk.tmtx[nq], tex_mtx, sizeof blk.tmtx[nq]);
                blk.out[nq] = out;
                if (!compact) std::memcpy(out + 12, uv_default, sizeof uv_default);
                if (++nq == 4) {
                    process_block(bc, blk, 4);
                    nq = 0;
                }
                continue;
            }
#endif
            // Position: model-view (3x4 at XF row index pos_mtx), then projection.
            const uint32_t m = pos_mtx * 4;
            float view[3];
            for (int r = 0; r < 3; ++r) {
                view[r] = s.xf_float(m + r * 4 + 0) * pos[0] + s.xf_float(m + r * 4 + 1) * pos[1] +
                          s.xf_float(m + r * 4 + 2) * pos[2] + s.xf_float(m + r * 4 + 3);
            }
            float cx, cy, cz, cw;
            if (ortho) {
                cx = p0 * view[0] + p1;
                cy = p2 * view[1] + p3;
                cz = p4 * view[2] + p5;
                cw = 1.0f;
            } else {
                cx = p0 * view[0] + p1 * view[2];
                cy = p2 * view[1] + p3 * view[2];
                cz = p4 * view[2] + p5;
                cw = -view[2];
            }
            const float zgc = cw != 0.0f ? cz / cw : 0.0f;
            const float depth = (far_z + zgc * z_range) / 16777215.0f;
            // Channel colors: material and ambient sources, lights (XF color/alpha channels), written straight into the vertex.
            float(*const shaded)[4] = reinterpret_cast<float(*)[4]>(out + 4);
            float view_nrm[3] = {0, 0, 0};
            if (lit || trace) transform_normal(s.xf, pos_mtx, nrm, view_nrm);
            if (lit) {
                light_vertex(light_, color, view, view_nrm, shaded);
            } else {
                for (int c = 0; c < 2; ++c)
                    for (int i = 0; i < 4; ++i) shaded[c][i] = *unlit_source[c][i];
            }
            if (GCRECOMP_PARSER_UNLIKELY(trace)) {  // all the per-vertex traces behind one test
            if (trace_n <= 60 && v == 0) {
                trace_emit(trace_stderr, trace_diag, "[DRAW]   ndc=(%g %g %g) w=%g lit0=(%g %g %g %g) nrm=(%g %g %g) view_nrm=(%g %g %g) ctrl0=%X ctrl1=%X amb0=%08X mat0=%08X L0col=%08X L1col=%08X L0pos=(%g %g %g) L0dir=(%g %g %g) vcol=(%g %g %g %g)\n",
                           cx / cw, cy / cw, zgc, cw, shaded[0][0], shaded[0][1], shaded[0][2], shaded[0][3], nrm[0], nrm[1], nrm[2], view_nrm[0], view_nrm[1], view_nrm[2], s.xf[0x100E], s.xf[0x1010],
                           s.xf[0x100A], s.xf[0x100C], s.xf[0x603 + 0], s.xf[0x603 + 16], s.xf_float(0x60A), s.xf_float(0x60B), s.xf_float(0x60C),
                           s.xf_float(0x60D), s.xf_float(0x60E), s.xf_float(0x60F), color[0][0], color[0][1], color[0][2], color[0][3]);
            }
            if (trace_stderr) {
                // GP_TRACE_VERTS=first-last: every vertex of those draws of the traced frame (position, vertex
                // colour 0, lit channel 0, first texture coordinates).
                static int verts_first = -1, verts_last = -1;
                static bool verts_ortho = false;
                static const bool verts_parsed = [] {
                    if (const char* e = std::getenv("GP_TRACE_VERTS")) {
                        if (!std::strcmp(e, "ortho")) verts_ortho = true;
                        else if (std::sscanf(e, "%d-%d", &verts_first, &verts_last) == 1) verts_last = verts_first;
                    }
                    return true;
                }();
                (void)verts_parsed;
                if ((trace_n >= verts_first && trace_n <= verts_last) || (verts_ortho && ortho))
                    std::fprintf(stderr, "[VERT] #%d v%u pos=(%g %g %g) col0=(%g %g %g %g) lit0=(%g %g %g %g) st0=(%g %g)\n", trace_n, v, pos[0], pos[1], pos[2],
                                 color[0][0], color[0][1], color[0][2], color[0][3], shaded[0][0], shaded[0][1], shaded[0][2], shaded[0][3], st[0][0], st[0][1]);
            }
            // A bundle keeps the vertices of small draws (the quads of screen-space passes and 2D overlays): where they land
            // (normalised device coordinates), their colour and texture coordinates.
            if (trace_diag && count <= 8)
                trace_emit(false, true, "[VERT] #%d v%u pos=(%g %g %g) ndc=(%g %g %g) col0=(%g %g %g %g) lit0=(%g %g %g %g) st0=(%g %g)\n", trace_n, v, pos[0], pos[1], pos[2],
                           cx / cw, cy / cw, zgc, color[0][0], color[0][1], color[0][2], color[0][3], shaded[0][0], shaded[0][1], shaded[0][2], shaded[0][3], st[0][0], st[0][1]);
            if (trace && trace_n <= 3 && v < 4) {
                trace_emit(trace_stderr, trace_diag, "[DRAW]   v%u mtx=%u pos=(%g %g %g) view=(%g %g %g) clip=(%g %g %g %g) rows: %g %g %g %g %g %g %g %g %g %g %g %g\n", v, pos_mtx, pos[0], pos[1], pos[2],
                           view[0], view[1], view[2], cx, cy, cz, cw, s.xf_float(m), s.xf_float(m + 1), s.xf_float(m + 2), s.xf_float(m + 3), s.xf_float(m + 4), s.xf_float(m + 5),
                           s.xf_float(m + 6), s.xf_float(m + 7), s.xf_float(m + 8), s.xf_float(m + 9), s.xf_float(m + 10), s.xf_float(m + 11));
            }
            }
            out[0] = cx;
            out[1] = cy;
            out[2] = (2.0f * depth - 1.0f) * cw;
            out[3] = cw;

            // Texture coordinates: texgen i reads its source row and applies a 2x4 or 3x4 matrix.
            if (!compact) std::memcpy(out + 12, uv_default, sizeof uv_default);
            for (uint32_t i = 0; i < ntexgens; ++i) {
                float* uv = out + 12 + i * 3;
                const uint32_t info = texgens[i].info;
                const bool projective = texgens[i].projective;
                const uint32_t row = texgens[i].row;
                float src[4] = {0, 0, 1, 1};
                if (row == 0) {
                    src[0] = pos[0]; src[1] = pos[1]; src[2] = pos[2]; src[3] = 1;
                } else if (row >= 5 && row < 13) {
                    src[0] = st[row - 5][0]; src[1] = st[row - 5][1]; src[2] = 1; src[3] = 1;
                }
                const uint32_t tm = tex_mtx[i] * 4;
                uv[0] = s.xf_float(tm + 0) * src[0] + s.xf_float(tm + 1) * src[1] + s.xf_float(tm + 2) * src[2] + s.xf_float(tm + 3) * src[3];
                uv[1] = s.xf_float(tm + 4) * src[0] + s.xf_float(tm + 5) * src[1] + s.xf_float(tm + 6) * src[2] + s.xf_float(tm + 7) * src[3];
                // The third row only matters to a projective texgen.
                if (projective)
                    uv[2] = s.xf_float(tm + 8) * src[0] + s.xf_float(tm + 9) * src[1] + s.xf_float(tm + 10) * src[2] + s.xf_float(tm + 11) * src[3];
                else if (compact)
                    uv[2] = 1.0f;
                if (trace && trace_n <= 40 && v < 3 && i == 0)
                    trace_emit(trace_stderr, trace_diag, "[DRAW]   uv0 v%u=(%g %g %g) texgen0=%05X mtx=%u rows %g %g %g %g / %g %g %g %g\n", v, uv[0], uv[1], uv[2], info,
                               tex_mtx[0], s.xf_float(tm), s.xf_float(tm + 1), s.xf_float(tm + 2), s.xf_float(tm + 3), s.xf_float(tm + 4),
                               s.xf_float(tm + 5), s.xf_float(tm + 6), s.xf_float(tm + 7));
            }
        }
#ifdef GCRECOMP_PARSER_SSE2
        if (nq) process_block(bc, blk, nq);
#endif
        // GP_TRACE_DRAWS=first-last[,first-last...]: in the traced frame, only draws numbered first..last (as printed) are
        // rendered, to see what a group of draws contributes. With several ranges, the k-th traced frame (script command
        // `trace-frame` repeated, one `shot` after each) renders the k-th range: one run shows several groups of draws.
        if (trace_stderr) {
            struct Range { unsigned lo, hi; };
            static const std::vector<Range> ranges = [] {
                std::vector<Range> v;
                if (const char* e = std::getenv("GP_TRACE_DRAWS")) {
                    for (const char* q = e; *q;) {
                        Range r;
                        int used = 0;
                        if (std::sscanf(q, "%u-%u%n", &r.lo, &r.hi, &used) != 2) break;
                        v.push_back(r);
                        q += used;
                        if (*q == ',') ++q;
                    }
                }
                return v;
            }();
            if (!ranges.empty()) {
                const Range& r = ranges[std::min(size_t(trace_ordinal), ranges.size() - 1)];
                if (unsigned(trace_n) < r.lo || unsigned(trace_n) > r.hi) return;
            }
        }
        DrawCall call{prim, count, vertices};
        call.stride = stride;
        call.gpu_light = gpu_lit;
        call.xform = xform;
        call.narrow = s.xf[0x1026] != 0 ? wide : 1.0f;
        call.has_nrm = xform && lit;
        call.has_pm = xpm;
        call.new_palette = xpal;
        call.ns = xns;
        call.xvec4 = xvec4;
        call.xsent = xsent;
        call.hserial = g_hserial;
        call.pserial = g_pserial;
        call.xdata = g_xdata;
        if (g_hash_vertices) hash_draw(prim, count, call.vertices, stride, gpu_lit || xform, xform);
        sink_draw(call);
    }
};

Parser g_parser;

}  // namespace

void stress_point() {
    static const uint32_t seed = [] {
        const char* e = std::getenv("GCRECOMP_GP_STRESS");
        return e ? uint32_t(std::atoi(e)) | 1u : 0u;
    }();
    if (!seed) return;
    static std::atomic<uint32_t> streams{0};
    thread_local uint32_t x = seed * 2654435761u + 40503u * (streams.fetch_add(1) + 1);
    x ^= x << 13, x ^= x >> 17, x ^= x << 5;
    if ((x & 7) != 0) return;
    const uint32_t r = x >> 8;
    if (r & 1) std::this_thread::sleep_for(std::chrono::microseconds(r % 400));
    else
        for (volatile uint32_t i = 0; i < r % 3000; i = i + 1) {}
}

void reset() {
    sync_pipeline();  // the render thread is between commands while the state is cleared
    g_snap_full = true;
    std::memset(&g_state, 0, sizeof(g_state));
    g_state.bp[0xFE] = 0xFFFFFF;
    g_stats = Stats{};
    g_frames = 0;
    g_light_sent_gen = ~0u;  // the lighting state is sent again
    g_parser = Parser{};
    g_vertex_hash = 0xcbf29ce484222325ull;
}

void enable_vertex_hash(bool on) { g_hash_vertices = on; }
uint64_t vertex_hash() { return g_vertex_hash; }

// The parser's side of the stream: runs on the render thread when there is one (gp_pipeline.h), else on the caller's.
static void feed_now(const uint8_t* data, size_t n) {
    g_pipe_fed += n;
    record::on_feed(data, n);
    g_parser.feed(data, n);
    record::on_feed_done(g_parser.idle());
}

void feed(const uint8_t* data, size_t n) {
    if (pipeline::active()) pipeline::write(data, n);
    else feed_now(data, n);
}

static bool draw_done_full();

bool start_pipeline(size_t ring_bytes, int stages) {
    pipeline::Hooks hooks{};
    hooks.consume = &feed_now;
    renderer::release_context();  // the caller's thread gives the context to the thread that will draw
    if (stages >= 2) {
        g_gl_state = new State();
        g_snap_full = true;
        g_snap_gen = ~0u;
        queue::Hooks qh{};
        qh.handle = &gl_thread_handle;
        qh.acquire = &renderer::acquire_context;
        qh.release = &renderer::release_context;
        qh.idle = &renderer::idle_tick;
        qh.poll = &renderer::interp_poll;
        if (!queue::start(qh, size_t(32) << 20)) {
            delete g_gl_state;
            g_gl_state = nullptr;
            renderer::acquire_context();
            return false;
        }
        g_two_stage = true;
        sguard::enable(!draw_done_full());
    } else {
        hooks.acquire = &renderer::acquire_context;
        hooks.release = &renderer::release_context;
        hooks.idle = &renderer::idle_tick;
    }
    if (pipeline::start(hooks, ring_bytes)) return true;
    if (g_two_stage) {
        queue::stop();
        g_two_stage = false;
        delete g_gl_state;
        g_gl_state = nullptr;
    }
    renderer::acquire_context();
    return false;
}

void stop_pipeline() {
    if (!pipeline::active()) return;
    sguard::enable(false);
    pipeline::stop();
    if (g_two_stage) {
        queue::stop();
        g_two_stage = false;
        delete g_gl_state;
        g_gl_state = nullptr;
    }
    renderer::acquire_context();  // back to the caller's thread
}

void sync_pipeline() {
    pipeline::sync();
    sink_sync();
}

// GCRECOMP_DRAWDONE=full: GXDrawDone waits for the GL thread (the behaviour of the first versions; the fallback for a picture that looks wrong).
static bool draw_done_full() {
    static const bool full = [] {
        const char* v = std::getenv("GCRECOMP_DRAWDONE");
        return v && std::strcmp(v, "full") == 0;
    }();
    return full;
}

void draw_done_sync() {
    if (!g_two_stage || draw_done_full()) {
        run_on_render_thread([](void*) { renderer::flush_copies(); }, nullptr);
        return;
    }
    // On the console GXDrawDone means the GPU has read everything it was given and written every copy, and the game rewrites its textures and copy targets
    // right after it. Here the guest waits only for the parse thread (which has read everything the guest wrote, vertex arrays and display lists included)
    // and goes on: what the GL thread still has to read or write is guarded (gp_guard.h), a store into those pages waits for it. The record queued here
    // ends the hold of the textures this batch of draws sampled once the GL thread has drawn them.
    pipeline::run_sync(
        [](void*) {
            sink_release_textures(sguard::seal_batch());
            g_batch_registered = false;
        },
        nullptr);
}

void run_on_render_thread(void (*fn)(void*), void* arg) {
    // In order after the commands fed so far (the parse thread gets there first), then on the thread that owns GL.
    struct Call {
        void (*fn)(void*);
        void* arg;
    } call{fn, arg};
    pipeline::run_sync(
        [](void* p) {
            Call* c = static_cast<Call*>(p);
            if (g_two_stage) queue::run_sync(c->fn, c->arg);
            else c->fn(c->arg);
        },
        &call);
}

// Where a write-gather store goes depends on the FIFO registers. The CPU FIFO (PI registers at
// 0xCC00300C base, 0xCC003010 end, 0xCC003014 write pointer) is where the hardware stores the
// gathered data in main memory. When it is the same FIFO the graphics processor reads (CP registers
// 0xCC000020/22 base), the data is executed; otherwise the game is recording a display list and
// the data only goes to memory, to be called later.
void wgp_write(uint32_t size, uint64_t value) {
    uint8_t bytes[8];
    for (uint32_t i = 0; i < size; ++i) bytes[i] = uint8_t(value >> (8 * (size - 1 - i)));

    uint8_t* hw = g_mem.hw_regs;
    auto reg32 = [&](uint32_t addr) { return be32(hw + (addr - Memory::HW_REG_BASE)); };
    const uint32_t pi_base = reg32(0xCC00300C) & 0x1FFFFFFF;
    const uint32_t gp_base = ((uint32_t(be16(hw + 0x22)) << 16) | be16(hw + 0x20)) & 0x1FFFFFFF;
    if (pi_base == 0 || gp_base == 0 || pi_base == gp_base) {
        feed(bytes, size);
        return;
    }

    const uint32_t end = reg32(0xCC003010) & 0x1FFFFFFF;
    uint32_t wr = reg32(0xCC003014);
    uint32_t phys = wr & 0x1BFFFFFF;  // not bit 26: the wrap bit (MEM2 ends below 0x14000000)
    uint8_t* dst = g_mem.translate(0x80000000u | phys);
    std::memcpy(dst, bytes, size);
    g_mem.mark_written(0x80000000u | phys, uint32_t(size));
    phys += size;
    uint32_t wrap = wr & 0x04000000;
    if (phys > end) {  // `end` is the address of the last byte of the FIFO
        phys = pi_base;
        wrap ^= 0x04000000;
    }
    wr = wrap | phys;
    uint8_t* p = hw + (0xCC003014 - Memory::HW_REG_BASE);
    p[0] = uint8_t(wr >> 24);
    p[1] = uint8_t(wr >> 16);
    p[2] = uint8_t(wr >> 8);
    p[3] = uint8_t(wr);
}

uint64_t frames_presented() { return g_frames.load(); }
void request_trace_frame(uint64_t n) { g_trace_request = long(g_frames + (n ? n - 1 : 0)); }
const Stats& stats() { return g_stats; }
const RenderStats& render_stats() { return g_render_stats; }

}  // namespace gcrecomp::gp
