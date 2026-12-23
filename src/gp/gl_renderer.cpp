// SPDX-License-Identifier: MIT
//
// OpenGL 3.3 renderer behind the GP command stream, using SDL3 for the window and context.
//
// One fragment shader implements the TEV (texture environment) pipeline with the stage
// configuration passed as uniforms. The EFB is a 640x528 framebuffer object; a copy to the
// external frame buffer blits it to the window.
#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <mutex>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "gcrecomp/bench.h"
#include "gcrecomp/gx/gx.h"
#include "gcrecomp/runtime.h"
#include "efb_copy.h"
#include "gcrecomp/vi.h"
#include "movie_filter.h"
#include "efb_gpu_copy.h"
#include "gl_loader.h"
#include "gp_decode.h"
#include "gp_internal.h"
#include "gpu_mode.h"
#include "gp_pipeline.h"
#include "gp_queue.h"
#include "texture_variants.h"
#include "input.h"
#include "diag.h"
#include "gcrecomp/audio/audio_sink.h"
#include "gcrecomp/gp/bindings.h"
#include "gp_guard.h"
#include "runtime_features.h"
#include "overlay_glue.h"
#include "window_thread.h"
#include "card_image.h"
#include "gcrecomp/settings.h"

namespace gcrecomp::gx {
// Defined in src/gx/gx_texture.cpp.
std::vector<uint8_t> decode_texture(const uint8_t* src, uint32_t width, uint32_t height, GXTexFmt fmt);
}  // namespace gcrecomp::gx

namespace gcrecomp::gp::renderer {

namespace {

constexpr int kEfbWidth = 640;
constexpr int kEfbHeight = 528;

SDL_Window* g_window = nullptr;
// The thread that owns the window and pulls its events (window_thread.h): the window must keep answering the operating system
// whatever the game's threads are doing. pump_events() hands those events to the game's input and to the overlay.
WindowThread g_win;
SDL_GLContext g_context = nullptr;
int g_window_w = 0, g_window_h = 0;
// GPU time of the frame's draws (GCRECOMP_BENCH): one GL_TIME_ELAPSED query from the frame's first draw to its presentation, read back a
// few frames later so that it never waits. `gpu_ms` in the bench line; tells a GPU-bound frame from a CPU-bound one on a machine
// where the GPU is the weak part (an integrated one).
struct GpuTimer {
    static constexpr int kQueries = 6;
    GLuint q[kQueries] = {};
    bool pending[kQueries] = {};
    int open = -1;
    bool inited = false;
    void begin() {
        if (open >= 0) return;
        if (!inited) {
            glGenQueries(kQueries, q);
            inited = true;
        }
        for (int i = 0; i < kQueries; ++i)
            if (!pending[i]) {
                glBeginQuery(GL_TIME_ELAPSED, q[i]);
                open = i;
                return;
            }
    }
    void end() {
        if (open < 0) return;
        glEndQuery(GL_TIME_ELAPSED);
        pending[open] = true;
        open = -1;
    }
    void poll() {
        for (int i = 0; i < kQueries; ++i) {
            if (!pending[i]) continue;
            GLint ready = 0;
            glGetQueryObjectiv(q[i], GL_QUERY_RESULT_AVAILABLE, &ready);
            if (!ready) continue;
            GLuint64 ns = 0;
            glGetQueryObjectui64v(q[i], GL_QUERY_RESULT, &ns);
            g_render_stats.gpu_ns += ns;
            ++g_render_stats.gpu_frames;
            pending[i] = false;
        }
    }
} g_gpu_timer;
uint64_t g_frame_gl_first_ns = 0;  // the first draw of the frame in progress (GCRECOMP_BENCH timeline)
uint64_t g_presented = 0;  // frames presented, counted by the thread that draws (the parser's g_frames may be ahead of it)
bool g_closed = false;
std::mutex g_overlay_mutex;                 // the overlay (Dear ImGui) is fed events by the window thread and drawn by the render thread
std::atomic<bool> g_free_running{false};   // fast-forward: V-Sync would hold the game back to the refresh rate
std::atomic<bool> g_speed_muted{false};    // another speed with the sound off (settings speed/audio)
std::atomic<int> g_want_swap{-1};           // the swap interval the settings ask for (applied by whoever owns the GL context)
int g_have_swap = 0;                        // the one set
settings::Store* g_store = nullptr;
settings::Values g_applied;                 // the settings last applied to the window and the sink
bool g_applied_valid = false;
bool g_applied_muted = false;
audio::AudioSink* g_audio_target = nullptr;  // the sink the audio settings were last applied to
std::atomic<settings::TextureFilter> g_texture_filter{settings::TextureFilter::Game};  // the `[graphics]` options, set by apply_settings()
std::atomic<int> g_anisotropy{1};
std::atomic<settings::Scaling> g_scaling{settings::Scaling::Smooth};
std::atomic<bool> g_integer_scale{false};
std::atomic<int> g_scale_wanted{1};  // `[graphics] internal_scale`; g_scale follows it between two frames
std::atomic<settings::AntiAliasing> g_anti_aliasing{settings::AntiAliasing::Off};
std::atomic<float> g_sharpen{0.0f};
std::atomic<bool> g_movie_deinterlace{true};
std::atomic<bool> g_movie_upscale{false};
std::atomic<int> g_target_hz{0};
std::atomic<bool> g_gpu_stats{false};  // the detailed statistics are shown: the GPU time of each game frame is measured (a timer query)
float g_max_anisotropy = 1.0f;  // what the driver offers (GL_EXT_texture_filter_anisotropic); 1: none
std::atomic<settings::Aspect> g_aspect{settings::Aspect::Stretch};  // without settings (tests, tools) the picture fills the window, as it always did
bool g_overlay_was_visible = false;
std::chrono::steady_clock::time_point g_last_reload = std::chrono::steady_clock::now();
double g_fps = 0.0;  // pictures presented per second (the interpolated ones included), measured over half a second
int g_fps_frames = 0;
std::chrono::steady_clock::time_point g_fps_since = std::chrono::steady_clock::now();

// The frame rate shown is the pictures put on the screen a second, those the frame interpolation makes included (not the game's own frames).
static void count_presented_picture() {
    ++g_fps_frames;
    if (const double dt = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_fps_since).count(); dt >= 0.5) {
        g_fps = g_fps_frames / dt;
        g_fps_frames = 0;
        g_fps_since = std::chrono::steady_clock::now();
    }
}

// Where the picture goes in the window: the largest box of the chosen shape that fits, centred, or all of the window.
struct PresentRect {
    int x, y, w, h;
};
PresentRect g_present_rect = {0, 0, 0, 0};

PresentRect present_rect_for(settings::Aspect aspect, int window_w, int window_h) {
    const double shape = settings::aspect_shape(aspect);  // width / height of the box; 0 = the whole window
    if (shape == 0.0 || window_w <= 0 || window_h <= 0) return {0, 0, window_w, window_h};
    int w = window_w, h = int(std::lround(window_w / shape));
    if (h > window_h) {
        h = window_h;
        w = int(std::lround(window_h * shape));
    }
    return {(window_w - w) / 2, (window_h - h) / 2, w, h};
}
// The largest whole multiple of the picture (w x h pixels, shown in a box of the aspect's shape) that fits the box `box`, centred in it.
// A box smaller than the picture is kept as it is.
PresentRect whole_multiple(const PresentRect& box, int w, int h, settings::Aspect aspect) {
    if (w <= 0 || h <= 0) return box;
    // A picture shown wider than its own shape (16:9) is a multiple of its width, stretched: the height step stays that of the box.
    const bool wide = aspect != settings::Aspect::Fit && aspect != settings::Aspect::Stretch;
    const double shape = wide ? settings::aspect_shape(aspect) : double(w) / h;
    const int step_w = wide ? int(std::lround(h * shape)) : w;
    const int n = std::min(box.w / step_w, box.h / h);
    if (n < 1) return box;
    const int nw = step_w * n, nh = h * n;
    return {box.x + (box.w - nw) / 2, box.y + (box.h - nh) / 2, nw, nh};
}
const char* g_shot_dir = nullptr;
int g_shot_max = 0;
int g_shot_count = 0;

GLuint g_fbo = 0, g_color = 0, g_depth = 0;
GLuint g_vao = 0, g_vbo = 0, g_program = 0;
GLuint g_vao_layout[54] = {};  // vertex arrays by the number of texcoord sets a vertex carries (DrawCall::ntex); g_vao is the full one
int g_layout = 8;             // the one bound: texcoord sets, plus 9 for a vertex with the view position and normal of GCRECOMP_GPU_LIGHT
bool g_gpu_light_wanted = false;
bool g_gpu_xform_wanted = false;  // GCRECOMP_GPU_XFORM=1 and the renderer can do it (see init)
// The same shader with early fragment tests (GL_ARB_shader_image_load_store): the depth test AND the depth write happen before the shader, so a
// fragment it discards has written its depth: GX's "Z compare before texturing" with an alpha test, in one pass (0: not available, the draw is
// replayed depth-only instead, see flush_batch). g_active is the program in use.
GLuint g_program_early = 0, g_active = 0;
GLuint g_white = 0;
GLuint g_present_program = 0, g_present_vao = 0;  // the pass that presents an EFB copy through the vertical copy filter
struct PresentLocations {
    GLint rect = -1, misc = -1, weights = -1, view = -1;
} g_present_loc;
constexpr int kEfbUnit = 7;  // texture unit the EFB's colour texture is bound to while that pass samples it
bool g_ring_valid = false;  // the vertex buffer holds the ring (an oversized draw replaced it)

// A buffer mapped for good (GL_ARB_buffer_storage, GCRECOMP_GL_PERSISTENT=0 turns it off) that the batches' vertices and indices are
// written into: no glBufferData / glMapBufferRange / glUnmapBuffer per batch, which on some drivers (Mesa iris) cost more than the
// copy. The buffer is a ring in segments; a fence is put behind the draws that read a segment when the write position leaves it, and
// the writer waits for it when it comes round to the segment again (the GPU is nearly always long done by then: a ring of 32 MB is
// about 1.5 frames of a heavy scene).
struct MappedRing {
    static constexpr int kMaxSegments = 32;
    uint8_t* ptr = nullptr;
    size_t size = 0, seg_bytes = 0, pos = 0;
    int nseg = 0;
    GLsync fence[kMaxSegments] = {};
    bool dirty[kMaxSegments] = {};
    bool ok() const { return ptr != nullptr; }
    // `buffer` is bound to `target`; its storage is created here (immutable) and mapped.
    bool init(GLenum target, size_t bytes, size_t seg) {
        glBufferStorage(target, GLsizeiptr(bytes), nullptr, GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT);
        void* m = glMapBufferRange(target, 0, GLsizeiptr(bytes), GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT);
        if (!m) return false;
        ptr = static_cast<uint8_t*>(m);
        size = bytes;
        seg_bytes = seg;
        nseg = int(bytes / seg);
        pos = 0;
        return nseg <= kMaxSegments;
    }
    int seg_of(size_t p) const { return int(p / seg_bytes); }
    void put_fence(int s) {
        if (!dirty[s] || fence[s]) return;
        fence[s] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    }
    // `n` bytes (a multiple of `align`, at most half the ring) the GPU is not reading: their offset.
    size_t alloc(size_t n, size_t align) {
        if (pos % align) pos += align - pos % align;
        if (pos + n > size) {  // wrap: what was written before is behind draws already issued
            for (int s = seg_of(pos ? pos - 1 : 0); s < nseg; ++s) put_fence(s);
            pos = 0;
        }
        for (int s = seg_of(pos); s <= seg_of(pos + n - 1); ++s) {
            if (fence[s]) {
                const GLenum r = glClientWaitSync(fence[s], 0, 0);
                if (r != GL_ALREADY_SIGNALED && r != GL_CONDITION_SATISFIED) {
                    ++g_render_stats.ring_waits;
                    bench::ScopedNs timer(g_render_stats.ring_wait_ns);
                    glClientWaitSync(fence[s], GL_SYNC_FLUSH_COMMANDS_BIT, 2000000000ull);
                }
                glDeleteSync(fence[s]);
                fence[s] = nullptr;
            }
            dirty[s] = false;
        }
        const size_t off = pos;
        pos += n;
        return off;
    }
    // The draws that read [from, from + n) are issued: segments the position has left get their fences.
    void issued(size_t from, size_t n) {
        const int last = seg_of(from + n - 1), cur = seg_of(pos < size ? pos : size - 1);
        for (int s = seg_of(from); s <= last; ++s) dirty[s] = true;
        for (int s = seg_of(from); s < cur && s <= last; ++s) put_fence(s);
    }
};
MappedRing g_vring, g_iring;
bool g_xform_written = false;  // headers or palettes were written since the last draw call: the GPU's texture cache must not keep what it read before
// GCRECOMP_GPU_XFORM: the constants of the draws (headers) and the matrix palettes are written once, into the slot the parser named for them
// (xform_header_index), and read by the vertex shader as buffer textures: nothing is patched into the vertices. The slots follow one another
// (serial % slots), so a segment is entered, never allocated; entering one waits for the fence of the draws that read it a lap ago.
struct SlotRing {
    static constexpr int kMaxSegments = 32;
    uint8_t* ptr = nullptr;
    size_t slot_bytes = 0;
    uint32_t nslots = 0, seg_slots = 0;
    int nseg = 0, cur = -1;
    GLsync fence[kMaxSegments] = {};
    bool pending[kMaxSegments] = {};  // left since the last draws: a fence goes behind the next ones
    bool ok() const { return ptr != nullptr; }
    bool init(GLenum target, size_t slot, uint32_t slots, uint32_t seg) {
        const size_t bytes = slot * slots;
        glBufferStorage(target, GLsizeiptr(bytes), nullptr, GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT);
        void* m = glMapBufferRange(target, 0, GLsizeiptr(bytes), GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT);
        if (!m) return false;
        ptr = static_cast<uint8_t*>(m);
        slot_bytes = slot;
        nslots = slots;
        seg_slots = seg;
        nseg = int(slots / seg);
        return nseg <= kMaxSegments;
    }
    void write(uint32_t serial, const float* data, uint32_t vec4) {
        const uint32_t slot = serial % nslots;
        const int seg = int(slot / seg_slots);
        if (seg != cur) {
            if (cur >= 0) pending[cur] = true;
            if (fence[seg]) {
                const GLenum r = glClientWaitSync(fence[seg], 0, 0);
                if (r != GL_ALREADY_SIGNALED && r != GL_CONDITION_SATISFIED) {
                    ++g_render_stats.ring_waits;
                    bench::ScopedNs timer(g_render_stats.ring_wait_ns);
                    glClientWaitSync(fence[seg], GL_SYNC_FLUSH_COMMANDS_BIT, 2000000000ull);
                }
                glDeleteSync(fence[seg]);
                fence[seg] = nullptr;
            }
            pending[seg] = false;
            cur = seg;
        }
        std::memcpy(ptr + size_t(slot) * slot_bytes, data, size_t(vec4) * 16);
    }
    // Draws that read what was written are issued: the segments that were left get their fences.
    void issued() {
        for (int i = 0; i < nseg; ++i)
            if (pending[i] && !fence[i]) {
                fence[i] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
                pending[i] = false;
            }
    }
};
SlotRing g_dring, g_pring;
GLuint g_dbuf = 0, g_dtex = 0, g_pbuf = 0, g_ptex = 0;
bool g_efb_bound = false;  // GL_FRAMEBUFFER is the EFB framebuffer (draw() binds it lazily; EFB copies unbind it)
uint64_t g_indirect_draws = 0;
// How often the game used the features that are only visible on screen, reported at shutdown.
struct FeatureUse {
    uint64_t c14x2_textures = 0, mip_textures = 0, fog_draws = 0, const_alpha_draws = 0, logic_op_draws = 0, early_z_passes = 0, tev_compare_draws = 0, filtered_copies = 0, fog_range_draws = 0, indirect_draws = 0;
} g_use;

const char* kVertexShader = R"(#version 330 core
layout(location = 0) in vec4 a_pos;
layout(location = 1) in vec4 a_c0;
layout(location = 2) in vec4 a_c1;
layout(location = 3) in vec3 a_uv0;
layout(location = 4) in vec3 a_uv1;
layout(location = 5) in vec3 a_uv2;
layout(location = 6) in vec3 a_uv3;
layout(location = 7) in vec3 a_uv4;
layout(location = 8) in vec3 a_uv5;
layout(location = 9) in vec3 a_uv6;
layout(location = 10) in vec3 a_uv7;
out vec4 v_c0;
out vec4 v_c1;
out vec3 v_uv[8];
void main() {
    gl_Position = a_pos;
    gl_ClipDistance[0] = 1.0;
    gl_ClipDistance[1] = 1.0;
    v_c0 = a_c0;
    v_c1 = a_c1;
    v_uv[0] = a_uv0; v_uv[1] = a_uv1; v_uv[2] = a_uv2; v_uv[3] = a_uv3;
    v_uv[4] = a_uv4; v_uv[5] = a_uv5; v_uv[6] = a_uv6; v_uv[7] = a_uv7;
}
)";

// GCRECOMP_GPU_LIGHT: the vertex shader lights the vertex (the XF color/alpha channels), from the uniforms pack_lighting() makes, with
// the arithmetic of light_vertex() in the same order (lighting.cpp). The vertex carries the vertex colours as they were decoded, the
// view-space position and normal.
const char* kVertexShaderLit = R"(#version 330 core
#extension GL_ARB_gpu_shader5 : enable
layout(location = 0) in vec4 a_pos;
layout(location = 1) in vec4 a_c0;
layout(location = 2) in vec4 a_c1;
layout(location = 3) in vec3 a_uv0;
layout(location = 4) in vec3 a_uv1;
layout(location = 5) in vec3 a_uv2;
layout(location = 6) in vec3 a_uv3;
layout(location = 7) in vec3 a_uv4;
layout(location = 8) in vec3 a_uv5;
layout(location = 9) in vec3 a_uv6;
layout(location = 10) in vec3 a_uv7;
layout(location = 11) in vec3 a_view;
layout(location = 12) in vec3 a_nrm;
layout(location = 13) in float a_pmidx;
layout(location = 14) in uvec4 a_ic0;  // GCRECOMP_GPU_XFORM: the vertex colours, 8 bits a component
layout(location = 15) in uvec4 a_ic1;  // GCRECOMP_GPU_XFORM: the vertex's own matrix index (a draw with a palette)
uniform int u_gpu_light;   // 0: the colours are the vertex's, 1: lit here, 2: transformed and lit here (GCRECOMP_GPU_XFORM)
uniform samplerBuffer u_dtex;  // the headers of constants of the draws (DrawCall::xdata)
uniform samplerBuffer u_ptex;  // the matrix palettes
uniform int u_nfactors;
uniform vec4 u_fa[128];
uniform vec4 u_lcolor[8];
uniform ivec4 u_cmeta[4];
uniform vec4 u_cmat[4];
uniform vec4 u_camb[4];
uniform ivec4 u_clf[32];
out vec4 v_c0;
out vec4 v_c1;
out vec3 v_uv[8];
float g_factor[32];
float dot3(vec3 a, vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
// a / b rounded as the CPU's division is (radeonsi divides by multiplying with a hardware reciprocal, which is up to an ulp off: depth values
// then differ from the CPU path's by a step in most pixels). The residual of the driver's quotient is exact (fma) and corrects it.
float xdiv(float a, float b) {
    precise float q = a / b;
    precise float r = fma(-q, b, a);
    return fma(r, 1.0 / b, q);
}
vec4 ucolor(uvec4 c) { return vec4(xdiv(float(c.x), 255.0), xdiv(float(c.y), 255.0), xdiv(float(c.z), 255.0), xdiv(float(c.w), 255.0)); }
float dword(int at, int k) { return texelFetch(u_ptex, at + (k >> 2))[k & 3]; }  // word k of the vec4s from `at`
float clamp01(float v) { return min(max(v, 0.0), 1.0); }
float light_factor(int f, vec3 pos, vec3 nrm) {
    vec4 A = u_fa[4 * f], K = u_fa[4 * f + 1];
    vec3 fpos = u_fa[4 * f + 2].xyz, fdir = u_fa[4 * f + 3].xyz;
    int attn_fn = int(A.w), diffuse = int(K.w);
    vec3 tl = fpos - pos;
    float dist2 = tl.x * tl.x + tl.y * tl.y + tl.z * tl.z;
    float dist = sqrt(dist2);
    if (dist > 0.0) { tl.x /= dist; tl.y /= dist; tl.z /= dist; }
    float attn = 1.0;
    if (attn_fn == 1) {
        float n_l = dot3(tl, nrm);
        float x = n_l >= 0.0 ? max(0.0, dot3(fdir, nrm)) : 0.0;
        float num = A.x + A.y * x + A.z * x * x;
        float den = K.x + K.y * x + K.z * x * x;
        attn = den != 0.0 ? num / den : 0.0;
    } else if (attn_fn == 3) {
        float cos_angle = max(0.0, dot3(tl, fdir));
        float cos_att = A.x + A.y * cos_angle + A.z * cos_angle * cos_angle;
        float dist_att = K.x + K.y * dist + K.z * dist2;
        attn = dist_att != 0.0 ? max(0.0, cos_att) / dist_att : 0.0;
    } else if (dist == 0.0) {
        tl = nrm;
    }
    if (diffuse == 0) return attn;
    float ndl = dot3(tl, nrm);
    return attn * (diffuse == 2 ? max(0.0, ndl) : ndl);
}
vec4 lit_channel(int ch, vec4 vc) {
    vec4 result = vec4(0.0);
    for (int part = 0; part < 2; ++part) {
        int comp = ch * 2 + part;
        ivec4 m = u_cmeta[comp];
        for (int j = 0; j < m.w; ++j) {
            int k = m.z + j;
            float mat = (m.x & 2) != 0 ? vc[k] : u_cmat[comp][k];
            float value = mat;
            if ((m.x & 1) != 0) {
                float sum = (m.x & 4) != 0 ? vc[k] : u_camb[comp][k];
                for (int n = 0; n < m.y; ++n) {
                    ivec4 lf = u_clf[comp * 8 + n];
                    sum += u_lcolor[lf.x][k] * g_factor[lf.y];
                }
                value = clamp01(mat * clamp01(sum));
            }
            result[k] = value;
        }
    }
    return result;
}
void main() {
    if (u_gpu_light == 2) {
        // What the parser does to a vertex (Parser::draw): model-view, projection, the depth mapping, the normal, the texgens; the
        // operations in the same order.
        int d = int(a_pos.w + 0.5);
        vec3 p = a_pos.xyz;
        vec4 P0 = texelFetch(u_dtex, d + 6), P1 = texelFetch(u_dtex, d + 7), F = texelFetch(u_dtex, d + 8);
        bool pm = F.w >= 0.0;  // the matrices are the vertex's own from the palette (F.w: where the palette is)
        int pal = int(F.w + 0.5), pi = int(a_pmidx + 0.5);
        vec4 m0, m1, m2;
        if (pm) { m0 = texelFetch(u_ptex, pal + pi); m1 = texelFetch(u_ptex, pal + pi + 1); m2 = texelFetch(u_ptex, pal + pi + 2); }
        else { m0 = texelFetch(u_dtex, d); m1 = texelFetch(u_dtex, d + 1); m2 = texelFetch(u_dtex, d + 2); }
        precise vec3 view = vec3(m0.x * p.x + m0.y * p.y + m0.z * p.z + m0.w,
                         m1.x * p.x + m1.y * p.y + m1.z * p.z + m1.w,
                         m2.x * p.x + m2.y * p.y + m2.z * p.z + m2.w);
        precise float cx, cy, cz, cw;
        if (F.x != 0.0) {
            cx = P0.x * view.x + P0.y;
            cy = P0.z * view.y + P0.w;
            cz = P1.x * view.z + P1.y;
            cw = 1.0;
        } else {
            cx = P0.x * view.x + P0.y * view.z;
            cy = P0.z * view.y + P0.w * view.z;
            cz = P1.x * view.z + P1.y;
            cw = -view.z;
        }
        precise float zgc = 0.0;
        if (cw != 0.0) zgc = xdiv(cz, cw);
        precise float depth = xdiv(P1.z + zgc * P1.w, F.z);
        precise float zc = (2.0 * depth - 1.0) * cw;
        gl_Position = vec4(cx, cy, zc, cw);
        // widescreen: a narrowed 2D layer (F.x = 2 + the narrowing, see xform_constants) keeps the clipping of the guest's own picture: what lies outside its 640 pixels is cut.
        float lim = F.x > 1.5 ? F.x - 2.0 : 1.0;
        gl_ClipDistance[0] = lim * cw - cx;
        gl_ClipDistance[1] = cx + lim * cw;
        if (u_nfactors > 0) {
            vec3 r0, r1, r2;  // the rows of the normal matrix
            if (pm) {
                int w = (pi & 31) * 3;  // XF 0x400 + w: three rows of three words
                r0 = vec3(dword(pal + 66, w), dword(pal + 66, w + 1), dword(pal + 66, w + 2));
                r1 = vec3(dword(pal + 66, w + 3), dword(pal + 66, w + 4), dword(pal + 66, w + 5));
                r2 = vec3(dword(pal + 66, w + 6), dword(pal + 66, w + 7), dword(pal + 66, w + 8));
            } else {
                r0 = texelFetch(u_dtex, d + 3).xyz; r1 = texelFetch(u_dtex, d + 4).xyz; r2 = texelFetch(u_dtex, d + 5).xyz;
            }
            vec3 t = vec3(r0.x * a_nrm.x + r0.y * a_nrm.y + r0.z * a_nrm.z,
                          r1.x * a_nrm.x + r1.y * a_nrm.y + r1.z * a_nrm.z,
                          r2.x * a_nrm.x + r2.y * a_nrm.y + r2.z * a_nrm.z);
            float len = sqrt(dot3(t, t));
            if (len > 0.0) { t.x /= len; t.y /= len; t.z /= len; }
            for (int f = 0; f < u_nfactors; ++f) g_factor[f] = light_factor(f, view, t);
        }
        v_c0 = lit_channel(0, ucolor(a_ic0));
        v_c1 = lit_channel(1, ucolor(a_ic1));
        vec2 st[8] = vec2[8](a_uv0.xy, a_uv1.xy, a_uv2.xy, a_uv3.xy, a_uv4.xy, a_uv5.xy, a_uv6.xy, a_uv7.xy);
        int nt = int(F.y + 0.5);
        for (int i = 0; i < 8; ++i) {
            if (i >= nt) { v_uv[i] = vec3(0.0, 0.0, 1.0); continue; }
            int g = d + 9 + 4 * i;
            vec4 desc = texelFetch(u_dtex, g);
            vec4 r0 = texelFetch(u_dtex, g + 1), r1 = texelFetch(u_dtex, g + 2), r2 = texelFetch(u_dtex, g + 3);
            int row = int(desc.x + 0.5);
            vec4 src = vec4(0.0, 0.0, 1.0, 1.0);
            if (row == 0) src = vec4(p, 1.0);
            else if (row >= 5 && row < 13) src = vec4(st[row - 5], 1.0, 1.0);
            float u = r0.x * src.x + r0.y * src.y + r0.z * src.z + r0.w * src.w;
            float v = r1.x * src.x + r1.y * src.y + r1.z * src.z + r1.w * src.w;
            float w = desc.y != 0.0 ? r2.x * src.x + r2.y * src.y + r2.z * src.z + r2.w * src.w : 1.0;
            v_uv[i] = vec3(u, v, w);
        }
        return;
    }
    gl_Position = a_pos;
    gl_ClipDistance[0] = 1.0;
    gl_ClipDistance[1] = 1.0;
    if (u_gpu_light != 0) {
        for (int f = 0; f < u_nfactors; ++f) g_factor[f] = light_factor(f, a_view, a_nrm);
        v_c0 = lit_channel(0, a_c0);
        v_c1 = lit_channel(1, a_c1);
    } else {
        v_c0 = a_c0;
        v_c1 = a_c1;
    }
    v_uv[0] = a_uv0; v_uv[1] = a_uv1; v_uv[2] = a_uv2; v_uv[3] = a_uv3;
    v_uv[4] = a_uv4; v_uv[5] = a_uv5; v_uv[6] = a_uv6; v_uv[7] = a_uv7;
}
)";

const char* kFragmentShader = R"(#version 330 core
in vec4 v_c0;
in vec4 v_c1;
in vec3 v_uv[8];
layout(location = 0, index = 0) out vec4 o_color;
layout(location = 0, index = 1) out vec4 o_src1;   // TEV alpha, for blend factors when a constant alpha replaces o_color.a

uniform sampler2D u_tex0; uniform sampler2D u_tex1; uniform sampler2D u_tex2; uniform sampler2D u_tex3;
uniform sampler2D u_tex4; uniform sampler2D u_tex5; uniform sampler2D u_tex6; uniform sampler2D u_tex7;
uniform int u_nstages;
uniform uvec4 u_stage[16];   // color env, alpha env, tref (map | coord << 3 | enable << 6 | chan << 7), ksel
uniform ivec4 u_swap[4];     // component selectors r, g, b, a of each swap table
uniform uvec4 u_ind_stage[16]; // per TEV stage: x IND_CMD (0 = direct), y indirect map | coord << 3 | scale s << 6 | scale t << 10
uniform vec4 u_ind_mtx[6];   // per indirect matrix n: [2n] row S (m00 m01 m02, 2^scale_exp), [2n+1] row T (m10 m11 m12, 0)
uniform vec4 u_reg[4];       // PREV, C0, C1, C2
uniform vec4 u_konst[4];
uniform vec4 u_fog_f;        // x: A, y: C
uniform ivec4 u_fog_i;       // x: B magnitude, y: B shift, z: orthographic, w: type (0 off, 2 linear, 4-7 exp)
uniform vec3 u_fog_color;
uniform float u_const_alpha; // alpha written to the EFB when >= 0 (GXSetDstAlpha), else the TEV alpha
uniform uvec2 u_alpha_cmp;   // x: comparison codes (c0 | c1 << 3 | logic << 6), y: refs (ref0 | ref1 << 8)

vec4 sample_map(int map, vec2 uv) {
    if (map == 0) return texture(u_tex0, uv);
    if (map == 1) return texture(u_tex1, uv);
    if (map == 2) return texture(u_tex2, uv);
    if (map == 3) return texture(u_tex3, uv);
    if (map == 4) return texture(u_tex4, uv);
    if (map == 5) return texture(u_tex5, uv);
    if (map == 6) return texture(u_tex6, uv);
    return texture(u_tex7, uv);
}

vec2 map_size(int map) {
    if (map == 0) return vec2(textureSize(u_tex0, 0));
    if (map == 1) return vec2(textureSize(u_tex1, 0));
    if (map == 2) return vec2(textureSize(u_tex2, 0));
    if (map == 3) return vec2(textureSize(u_tex3, 0));
    if (map == 4) return vec2(textureSize(u_tex4, 0));
    if (map == 5) return vec2(textureSize(u_tex5, 0));
    if (map == 6) return vec2(textureSize(u_tex6, 0));
    return vec2(textureSize(u_tex7, 0));
}

// Mirrors indirect_wrap in gp_decode.cpp.
float ind_wrap(uint field, float c) {
    if (field == 0u) return c;
    if (field >= 6u) return 0.0;
    float size = float(256u >> (field - 1u));
    return c - size * floor(c / size);
}

// The offset, in texels, that the indirect stage of TEV stage i adds to its coordinates. Mirrors indirect_offset in gp_decode.cpp.
vec2 ind_offset(int i) {
    uint ic = u_ind_stage[i].x, io = u_ind_stage[i].y;
    vec3 iuv = v_uv[(io >> 3) & 7u];
    vec2 ist = iuv.z != 0.0 ? iuv.xy / iuv.z : iuv.xy;
    ist *= vec2(exp2(-float((io >> 6) & 15u)), exp2(-float((io >> 10) & 15u)));
    vec4 it = sample_map(int(io & 7u), ist);
    ivec3 stu = ivec3(floor(vec3(it.a, it.b, it.g) * 255.0 + 0.5));
    uint fmt = (ic >> 2) & 3u;
    int masks[4] = int[4](255, 31, 15, 7);
    stu &= masks[fmt];
    uint bias = (ic >> 4) & 7u;
    int add = fmt == 0u ? -128 : 1;
    if ((bias & 1u) != 0u) stu.x += add;
    if ((bias & 2u) != 0u) stu.y += add;
    if ((bias & 4u) != 0u) stu.z += add;
    uint msel = (ic >> 9) & 15u;
    if (msel < 1u || msel > 3u) return vec2(0.0);
    vec3 v = vec3(stu);
    int n = int(msel) - 1;
    return vec2(dot(u_ind_mtx[2 * n].xyz, v), dot(u_ind_mtx[2 * n + 1].xyz, v)) * u_ind_mtx[2 * n].w;
}

vec4 swizzle(vec4 v, int table) {
    ivec4 s = u_swap[table];
    float c[4] = float[4](v.r, v.g, v.b, v.a);
    return vec4(c[s.x], c[s.y], c[s.z], c[s.w]);
}


float frac8(uint sel) {
    float f[8] = float[8](1.0, 0.875, 0.75, 0.625, 0.5, 0.375, 0.25, 0.125);
    return f[sel & 7u];
}

vec3 kcolor_sel(uint sel) {
    if (sel < 8u) return vec3(frac8(sel));
    if (sel >= 12u && sel < 16u) return u_konst[sel - 12u].rgb;
    if (sel >= 16u && sel < 20u) return vec3(u_konst[sel - 16u].r);
    if (sel >= 20u && sel < 24u) return vec3(u_konst[sel - 20u].g);
    if (sel >= 24u && sel < 28u) return vec3(u_konst[sel - 24u].b);
    if (sel >= 28u && sel < 32u) return vec3(u_konst[sel - 28u].a);
    return vec3(1.0);
}

float kalpha_sel(uint sel) {
    if (sel < 8u) return frac8(sel);
    if (sel >= 16u && sel < 20u) return u_konst[sel - 16u].r;
    if (sel >= 20u && sel < 24u) return u_konst[sel - 20u].g;
    if (sel >= 24u && sel < 28u) return u_konst[sel - 24u].b;
    if (sel >= 28u && sel < 32u) return u_konst[sel - 28u].a;
    return 1.0;
}

bool compare(uint func, float a, float ref) {
    if (func == 0u) return false;
    if (func == 1u) return a < ref;
    if (func == 2u) return a == ref;
    if (func == 3u) return a <= ref;
    if (func == 4u) return a > ref;
    if (func == 5u) return a != ref;
    if (func == 6u) return a >= ref;
    return true;
}

// Mirrors fog_factor in gp_decode.cpp.
float fog_amount() {
    int type = u_fog_i.w;
    if (type == 0) return 0.0;
    int z24 = int(gl_FragCoord.z * 16777215.0 + 0.5);
    float ze;
    if (u_fog_i.z != 0) {
        ze = u_fog_f.x * float(z24) / 16777216.0;
    } else {
        int denom = u_fog_i.x - (z24 >> u_fog_i.y);
        ze = denom != 0 ? u_fog_f.x * 16777216.0 / float(denom) : 1e30;
    }
    float f = clamp(ze - u_fog_f.y, 0.0, 1.0);
    if (type == 4) return 1.0 - exp2(-8.0 * f);
    if (type == 5) return 1.0 - exp2(-8.0 * f * f);
    if (type == 6) return exp2(-8.0 * (1.0 - f));
    if (type == 7) return exp2(-8.0 * (1.0 - f) * (1.0 - f));
    return f;
}

// TEV compare mode (bias field 3): out = d + (a OP b ? c : 0) instead of the linear blend. OP is > (sub bit 0) or ==
// (sub bit 1); the scale field picks what is compared: 0 the red byte (R8), 1 green:red as 16 bits (GR16), 2 blue:green:red
// as 24 bits (BGR24), 3 each component alone (RGB8). Bytes are the inputs rounded to 8 bits.
vec3 tev_compare_color(vec3 a, vec3 b, vec3 c, vec3 d, uint mode, bool eq) {
    ivec3 ia = ivec3(floor(clamp(a, 0.0, 1.0) * 255.0 + 0.5));
    ivec3 ib = ivec3(floor(clamp(b, 0.0, 1.0) * 255.0 + 0.5));
    bvec3 hit;
    if (mode == 3u) {
        hit = eq ? equal(ia, ib) : greaterThan(ia, ib);
    } else {
        int va, vb;
        if (mode == 0u) { va = ia.r; vb = ib.r; }
        else if (mode == 1u) { va = ia.g * 256 + ia.r; vb = ib.g * 256 + ib.r; }
        else { va = (ia.b * 256 + ia.g) * 256 + ia.r; vb = (ib.b * 256 + ib.g) * 256 + ib.r; }
        hit = bvec3(eq ? va == vb : va > vb);
    }
    return d + vec3(hit.x ? c.x : 0.0, hit.y ? c.y : 0.0, hit.z ? c.z : 0.0);
}

// The alpha environment has one value per input: every mode compares the alpha bytes (the multi-byte modes of the
// colour environment have no extra channels to read).
float tev_compare_alpha(float a, float b, float c, float d, bool eq) {
    int ia = int(floor(clamp(a, 0.0, 1.0) * 255.0 + 0.5)), ib = int(floor(clamp(b, 0.0, 1.0) * 255.0 + 0.5));
    return d + ((eq ? ia == ib : ia > ib) ? c : 0.0);
}

void main() {
    vec4 reg[4] = vec4[4](u_reg[0], u_reg[1], u_reg[2], u_reg[3]);
    vec2 prev_tc = vec2(0.0);   // the previous TEV stage's final coordinates, in texels, for an indirect stage that adds them
    for (int i = 0; i < u_nstages; ++i) {
        uint ce = u_stage[i].x, ae = u_stage[i].y, tr = u_stage[i].z, ks = u_stage[i].w;
        int texmap = int(tr & 7u);
        int texcoord = int((tr >> 3) & 7u);
        bool texen = ((tr >> 6) & 1u) != 0u;
        uint chan = (tr >> 7) & 7u;

        vec4 tex = vec4(1.0);
        if (texen) {
            vec3 uv = v_uv[texcoord];
            vec2 st = uv.z != 0.0 ? uv.xy / uv.z : uv.xy;
            uint ic = u_ind_stage[i].x;
            if (ic != 0u) {
                vec2 size = map_size(texmap);
                vec2 tc = st * size;
                tc = vec2(ind_wrap((ic >> 13) & 7u, tc.x), ind_wrap((ic >> 16) & 7u, tc.y));
                if (((ic >> 20) & 1u) != 0u) tc += prev_tc;
                tc += ind_offset(i);
                prev_tc = tc;
                st = tc / size;
            }
            tex = swizzle(sample_map(texmap, st), int((ae >> 2) & 3u));
        }
        vec4 ras = vec4(0.0);
        if (chan == 0u) ras = v_c0;
        else if (chan == 1u) ras = v_c1;
        ras = swizzle(ras, int(ae & 3u));

        vec3 kc = kcolor_sel(ks & 31u);
        float ka = kalpha_sel((ks >> 5) & 31u);

        vec3 cin[16] = vec3[16](
            reg[0].rgb, vec3(reg[0].a), reg[1].rgb, vec3(reg[1].a),
            reg[2].rgb, vec3(reg[2].a), reg[3].rgb, vec3(reg[3].a),
            tex.rgb, vec3(tex.a), ras.rgb, vec3(ras.a),
            vec3(1.0), vec3(0.5), kc, vec3(0.0));
        vec3 ca = cin[(ce >> 12) & 15u], cb = cin[(ce >> 8) & 15u], cc = cin[(ce >> 4) & 15u], cd = cin[ce & 15u];
        float bias_c[4] = float[4](0.0, 0.5, -0.5, 0.0);
        float scale[4] = float[4](1.0, 2.0, 4.0, 0.5);
        float sign_c = ((ce >> 18) & 1u) != 0u ? -1.0 : 1.0;
        vec3 color = ((ce >> 16) & 3u) == 3u
            ? tev_compare_color(ca, cb, cc, cd, (ce >> 20) & 3u, ((ce >> 18) & 1u) != 0u)
            : (cd + sign_c * mix(ca, cb, cc) + bias_c[(ce >> 16) & 3u]) * scale[(ce >> 20) & 3u];
        if (((ce >> 19) & 1u) != 0u) color = clamp(color, 0.0, 1.0);

        float ain[8] = float[8](reg[0].a, reg[1].a, reg[2].a, reg[3].a, tex.a, ras.a, ka, 0.0);
        float aa = ain[(ae >> 13) & 7u], ab = ain[(ae >> 10) & 7u], ac = ain[(ae >> 7) & 7u], ad = ain[(ae >> 4) & 7u];
        float sign_a = ((ae >> 18) & 1u) != 0u ? -1.0 : 1.0;
        float alpha = ((ae >> 16) & 3u) == 3u
            ? tev_compare_alpha(aa, ab, ac, ad, ((ae >> 18) & 1u) != 0u)
            : (ad + sign_a * mix(aa, ab, ac) + bias_c[(ae >> 16) & 3u]) * scale[(ae >> 20) & 3u];
        if (((ae >> 19) & 1u) != 0u) alpha = clamp(alpha, 0.0, 1.0);

        uint cdest = (ce >> 22) & 3u, adest = (ae >> 22) & 3u;
        reg[cdest].rgb = color;
        reg[adest].a = alpha;
    }
    vec4 result = vec4(reg[0].rgb, reg[0].a);
    result.rgb = mix(result.rgb, u_fog_color, fog_amount());

    uint c0 = u_alpha_cmp.x & 7u, c1 = (u_alpha_cmp.x >> 3) & 7u, logic = (u_alpha_cmp.x >> 6) & 3u;
    float r0 = float(u_alpha_cmp.y & 255u) / 255.0, r1 = float((u_alpha_cmp.y >> 8) & 255u) / 255.0;
    bool p0 = compare(c0, result.a, r0), p1 = compare(c1, result.a, r1);
    bool pass = logic == 0u ? (p0 && p1) : logic == 1u ? (p0 || p1) : logic == 2u ? (p0 != p1) : (p0 == p1);
    if (!pass) discard;
    o_src1 = vec4(vec3(result.a), result.a);
    if (u_const_alpha >= 0.0) result.a = u_const_alpha;
    o_color = result;
}
)";

// Presents an EFB copy through the vertical copy filter (efb_copy.h): one full-screen triangle that samples the EFB's colour
// texture three times, one EFB line apart, and weighs the samples. The bilinear stretch to the window is the plain blit's.
const char* kPresentVertexShader = R"(#version 330 core
void main() {
    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
    gl_ClipDistance[0] = 1.0;
    gl_ClipDistance[1] = 1.0;
}
)";

const char* kPresentFragmentShader = R"(#version 330 core
uniform sampler2D u_efb;
uniform vec4 u_rect;     // the copied rectangle in EFB texels: x, y of its lowest line (GL rows), width, height
uniform vec4 u_misc;     // picture width and height in the window; lines the filter may read above and below the rectangle (0 or 1)
uniform vec4 u_view;     // x, y of the picture's lower-left corner in the window
uniform vec4 u_weights;  // line above, line itself, line below, each over 64
out vec4 o_color;
void main() {
    vec2 p = u_rect.xy + (gl_FragCoord.xy - u_view.xy) / u_misc.xy * u_rect.zw;
    vec2 inv = 1.0 / vec2(textureSize(u_efb, 0));
    float x = clamp(p.x, u_rect.x + 0.5, u_rect.x + u_rect.z - 0.5);
    float lo = u_rect.y + 0.5, hi = u_rect.y + u_rect.w - 0.5;
    // GL rows run bottom to top: the line above on the screen is the next row up.
    vec4 c = u_weights.y * texture(u_efb, vec2(x, clamp(p.y, lo, hi)) * inv);
    c += u_weights.x * texture(u_efb, vec2(x, clamp(p.y + 1.0, lo, hi + u_misc.z)) * inv);
    c += u_weights.z * texture(u_efb, vec2(x, clamp(p.y - 1.0, lo - u_misc.w, hi)) * inv);
    o_color = vec4(c.rgb, 1.0);
}
)";

// The copy to a GPU-resident texture (docs/BENCHMARK.md, "EFB copies on the GPU"): one full-screen triangle that writes the copied
// EFB rectangle as the RGB565 format keeps it (5-6-5 bits, expanded back to 8 the way gx::decode_texture does), top row first.
const char* kCopyFragmentShader = R"(#version 330 core
uniform sampler2D u_efb;
uniform ivec2 u_origin;  // EFB texel (GL rows) of the copy's top-left pixel; rows of the copy go down from there
uniform ivec2 u_size;    // the copied rectangle in texels
uniform ivec2 u_mode;    // x: 1 when the copy is half scaled (2x2 box filter); y: 0 RGB565, 1 RGBA8
uniform int u_scale;     // the EFB texture is this many times the native size: the copy reads the native pixel's central sample
out vec4 o_color;
uvec4 texel(int x, int y) {
    return uvec4(round(texelFetch(u_efb, ivec2(u_origin.x + min(x, u_size.x - 1), u_origin.y - min(y, u_size.y - 1)) * u_scale + u_scale / 2, 0) * 255.0));
}
void main() {
    ivec2 f = ivec2(gl_FragCoord.xy);
    uvec4 c;
    if (u_mode.x != 0) {
        c = (texel(f.x * 2, f.y * 2) + texel(f.x * 2 + 1, f.y * 2) + texel(f.x * 2, f.y * 2 + 1) + texel(f.x * 2 + 1, f.y * 2 + 1)) >> 2;
    } else {
        c = texel(f.x, f.y);
    }
    if (u_mode.y == 0) {
        c = uvec4((c.r >> 3) * 255u / 31u, (c.g >> 2) * 255u / 63u, (c.b >> 3) * 255u / 31u, 255u);
    }
    o_color = vec4(c) / 255.0;
}
)";

// Presents the copied EFB region with a scaling filter the blit does not have. Pixel positions are in texels of the (scaled) EFB, GL rows.
//   mode 1, sharp bilinear: the texels stay whole except for a one-output-pixel ramp at their edges (crisp, no uneven pixels, no blur);
//   mode 2, bicubic (Catmull-Rom): smoother than bilinear, keeps edges.
const char* kScaleFragmentShader = R"(#version 330 core
uniform sampler2D u_efb;
uniform vec4 u_rect;   // the copied rectangle in EFB texels: x, y of its lowest line, width, height
uniform vec4 u_dst;    // picture width and height in the output
uniform vec4 u_view;   // x, y of the picture's lower-left corner in the output
uniform int u_mode;
out vec4 o_color;
void main() {
    vec2 p = u_rect.xy + (gl_FragCoord.xy - u_view.xy) / u_dst.xy * u_rect.zw;
    vec2 inv = 1.0 / vec2(textureSize(u_efb, 0));
    vec2 lo = u_rect.xy, hi = u_rect.xy + u_rect.zw;
    if (u_mode == 1) {
        vec2 scale = max(u_dst.xy / u_rect.zw, vec2(1.0));
        vec2 fl = floor(p), cd = fract(p) - 0.5;
        vec2 range = 0.5 - 0.5 / scale;
        vec2 q = fl + (cd - clamp(cd, -range, range)) * scale + 0.5;
        o_color = vec4(texture(u_efb, clamp(q, lo + 0.5, hi - 0.5) * inv).rgb, 1.0);
        return;
    }
    vec2 pos = p - 0.5;
    vec2 ip = floor(pos), f = pos - ip;
    vec2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    vec2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    vec2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    vec2 w3 = f * f * (-0.5 + 0.5 * f);
    float wx[4] = float[4](w0.x, w1.x, w2.x, w3.x);
    float wy[4] = float[4](w0.y, w1.y, w2.y, w3.y);
    ivec2 imin = ivec2(lo), imax = ivec2(hi) - 1;
    vec3 c = vec3(0.0);
    for (int j = 0; j < 4; ++j)
        for (int i = 0; i < 4; ++i)
            c += wx[i] * wy[j] * texelFetch(u_efb, clamp(ivec2(ip) + ivec2(i - 1, j - 1), imin, imax), 0).rgb;
    o_color = vec4(clamp(c, 0.0, 1.0), 1.0);
}
)";

// The finished picture's last pass: FXAA (the short luma-edge version of FXAA 3.11) and a contrast-adaptive sharpening (AMD CAS' formula).
const char* kPostFragmentShader = R"(#version 330 core
uniform sampler2D u_pic;
uniform vec4 u_params;  // x: 1 when the anti-aliasing is on; y: sharpening, 0..1; z, w: where the picture's corner is in the output
out vec4 o_color;
float luma(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }
void main() {
    vec2 size = vec2(textureSize(u_pic, 0));
    vec2 inv = 1.0 / size;
    vec2 uv = (gl_FragCoord.xy - u_params.zw) * inv;
    vec3 m = texture(u_pic, uv).rgb;
    vec3 c = m;
    if (u_params.x > 0.5) {
        vec3 nw = texture(u_pic, uv + vec2(-1.0, -1.0) * inv).rgb, ne = texture(u_pic, uv + vec2(1.0, -1.0) * inv).rgb;
        vec3 sw = texture(u_pic, uv + vec2(-1.0, 1.0) * inv).rgb, se = texture(u_pic, uv + vec2(1.0, 1.0) * inv).rgb;
        float lnw = luma(nw), lne = luma(ne), lsw = luma(sw), lse = luma(se), lm = luma(m);
        float lmin = min(lm, min(min(lnw, lne), min(lsw, lse))), lmax = max(lm, max(max(lnw, lne), max(lsw, lse)));
        vec2 dir = vec2(-((lnw + lne) - (lsw + lse)), (lnw + lsw) - (lne + lse));
        float reduce = max((lnw + lne + lsw + lse) * (0.25 / 8.0), 1.0 / 128.0);
        dir = clamp(dir / (min(abs(dir.x), abs(dir.y)) + reduce), -8.0, 8.0) * inv;
        vec3 a = 0.5 * (texture(u_pic, uv + dir * (1.0 / 3.0 - 0.5)).rgb + texture(u_pic, uv + dir * (2.0 / 3.0 - 0.5)).rgb);
        vec3 b = a * 0.5 + 0.25 * (texture(u_pic, uv + dir * -0.5).rgb + texture(u_pic, uv + dir * 0.5).rgb);
        float lb = luma(b);
        c = (lb < lmin || lb > lmax) ? a : b;
    }
    if (u_params.y > 0.0) {
        vec3 n = texture(u_pic, uv + vec2(0.0, 1.0) * inv).rgb, s = texture(u_pic, uv + vec2(0.0, -1.0) * inv).rgb;
        vec3 e = texture(u_pic, uv + vec2(1.0, 0.0) * inv).rgb, w = texture(u_pic, uv + vec2(-1.0, 0.0) * inv).rgb;
        vec3 mn = min(min(min(n, s), min(e, w)), c), mx = max(max(max(n, s), max(e, w)), c);
        vec3 amp = sqrt(clamp(min(mn, 1.0 - mx) / max(mx, 1e-4), 0.0, 1.0));
        vec3 k = amp * mix(-0.125, -0.2, u_params.y);
        c = clamp((k * (n + s + e + w) + c) / (1.0 + 4.0 * k), 0.0, 1.0);
    }
    o_color = vec4(c, 1.0);
}
)";

GLuint compile(GLenum type, const char* source) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048];
        glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
        std::fprintf(stderr, "[GL] shader compile failed:\n%s\n", log);
        return 0;
    }
    return shader;
}

// Sampler state last applied to a cached texture object: glTexParameter calls are skipped while it is unchanged.
struct SamplerParams {
    GLint wrap_s = 0, wrap_t = 0, mag = 0, min = 0;
    float lod_bias = 0, min_lod = 0, max_lod = 0;
    float aniso = 1;
    bool operator==(const SamplerParams& o) const {
        return wrap_s == o.wrap_s && wrap_t == o.wrap_t && mag == o.mag && min == o.min && lod_bias == o.lod_bias &&
               min_lod == o.min_lod && max_lod == o.max_lod && aniso == o.aniso;
    }
};

// One decoded picture of a guest texture: the RGBA8 GL texture made from the guest bytes `data` and the palette `tlut`
// (0 for a texture without one). A palette texture keeps one picture per palette in use (texture_variants.h).
struct TexturePicture {
    uint64_t data = 0, tlut = 0, used = 0;
    bool filled = false;
    GLuint id = 0;
    SamplerParams params;  // applied to the GL texture object, so it belongs to the picture
    bool params_valid = false;
};

struct CachedTexture {
    uint64_t data_hash = 0;  // hash of the guest bytes, as of the last time they were read
    uint32_t clock = 0;      // Memory write clock at that time: no store to the texture's pages since means data_hash holds
    uint64_t hash_frame = 0;
    uint32_t tlut_gen = ~0u, settlut = 0;  // the palette (State::tlut_gen, the TLUT offset register) tlut_hash is of
    uint64_t tlut_hash = 0;
    bool decoded = false;
    uint64_t decoded_data = 0, decoded_tlut = 0;  // data_hash / tlut_hash of the last decode (GP_TRACE_TEX says which one changed)
    VariantSet<TexturePicture> pictures;
};
std::unordered_map<uint64_t, CachedTexture> g_textures;

// EFB copies kept on the GPU. A copy to memory in a simple format is drawn into a GL texture (g_copy_gl[slot]) and read back
// asynchronously (PBO + fence); draws that sample its guest address take the texture, and the guest bytes are written
// when the game synchronises with the GPU (draw-sync token, draw done), before any texture decode that reads them, or
// before a later copy overlaps them. GP_EFB_COPY_SYNC=1 reads every copy back at once, as before.
CopyTracker g_copy_tracker;
struct GpuCopyGl {
    GLuint tex = 0;
    int tw = 0, th = 0;
    SamplerParams params;
    bool params_valid = false;
};
GpuCopyGl g_copy_gl[CopyTracker::kSlots];
struct PendingReadback {
    GLuint pbo;
    GLsync fence;
    EfbCopyParams p;
    uint32_t addr;
    int slot;
    uint64_t frame;  // frames presented when the copy was made
};
std::vector<PendingReadback> g_pending;
std::vector<GLuint> g_pbo_free;
GLuint g_copy_program = 0, g_copy_fbo = 0;
GLint g_copy_origin_loc = -1, g_copy_size_loc = -1, g_copy_mode_loc = -1, g_copy_scale_loc = -1;
// Internal resolution: g_color and g_depth are kEfbWidth x kEfbHeight times g_scale. What the game reads back (EFB copies to memory, the
// diagnostics) is the native-size picture: read_efb_region shrinks the part asked for into g_native_fbo first.
int g_scale = 1;
GLuint g_native_fbo = 0, g_native_color = 0, g_native_depth = 0;
// The finished picture goes through a texture of the picture's size when the anti-aliasing or the sharpening is on, then to the window.
GLuint g_post_fbo = 0, g_post_tex = 0;
int g_post_w = 0, g_post_h = 0;
GLuint g_scale_program = 0, g_post_program = 0;
struct ScaleLocations {
    GLint rect = -1, dst = -1, view = -1, mode = -1;
} g_scale_loc;
struct PostLocations {
    GLint params = -1;
} g_post_loc;
int g_present_dst_x = 0, g_present_dst_y = 0;  // where the present pass draws: the window's picture rectangle, or the origin of the post texture
bool g_copy_sync = std::getenv("GP_EFB_COPY_SYNC") != nullptr;
std::atomic<std::thread::id> g_gl_thread;  // the thread that made the GL context current: only it may call GL

// The texture bound to each unit and the active unit, so that a draw that uses what the previous one used issues no GL
// call. ~0u / -1: unknown.
GLuint g_bound[8] = {~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u};
int g_active_unit = -1;

// Binds `id` to `unit` for sampling; the active unit is left alone when the texture is already bound there.
// Why a batch was drawn (RenderStats::flush_why).
enum FlushWhy { kWhyState, kWhyTexture, kWhyProgram, kWhySize, kWhyOverlap, kWhyDirect, kWhyOther };
void flush_batch(int why = kWhyOther);  // draws the batched triangles (see "Draw batching" below); before any change of GL state they depend on

void bind_unit_texture(int unit, GLuint id) {
    if (g_bound[unit] == id) return;
    flush_batch(kWhyTexture);
    if (g_active_unit != unit) {
        glActiveTexture(GL_TEXTURE0 + unit);
        g_active_unit = unit;
    }
    glBindTexture(GL_TEXTURE_2D, id);
    g_bound[unit] = id;
}

// The same, and makes `unit` the active one: for the calls that modify the bound texture (glTexImage2D, glTexParameter).
void edit_unit_texture(int unit, GLuint id) {
    if (g_active_unit != unit) {
        glActiveTexture(GL_TEXTURE0 + unit);
        g_active_unit = unit;
    }
    if (g_bound[unit] != id) {
        flush_batch(kWhyTexture);
        glBindTexture(GL_TEXTURE_2D, id);
        g_bound[unit] = id;
    }
}

// Change detection of the guest bytes behind a texture: eight independent multiply-xor lanes (a single FNV chain
// is latency bound, ~1 GB/s; this one runs at memory speed). Only equality over time matters, not the value.
uint64_t hash_bytes(const uint8_t* p, size_t n) {
    constexpr uint64_t kPrime = 1099511628211ull;
    uint64_t h[8] = {1469598103934665603ull, 0x9E3779B97F4A7C15ull, 0xC2B2AE3D27D4EB4Full, 0x165667B19E3779F9ull,
                     0x27D4EB2F165667C5ull, 0xD6E8FEB86659FD93ull, 0xFF51AFD7ED558CCDull, 0xC4CEB9FE1A85EC53ull};
    size_t i = 0;
    for (; i + 64 <= n; i += 64) {
        uint64_t w[8];
        std::memcpy(w, p + i, 64);
        for (int k = 0; k < 8; ++k) h[k] = (h[k] ^ w[k]) * kPrime;
    }
    uint64_t r = n;
    for (int k = 0; k < 8; ++k) r = (r ^ (h[k] >> 29) ^ h[k]) * kPrime;
    for (; i < n; ++i) r = (r ^ p[i]) * kPrime;
    return r;
}

// The guest ranges of the pending copies are what a CPU read must not see before the copy is written.
void update_read_guard() {
    uint32_t lo[8], hi[8], n = 0;
    for (const PendingReadback& pr : g_pending) {
        if (n == 8) break;
        lo[n] = pr.addr;
        hi[n] = pr.addr + g_copy_tracker.at(pr.slot).extent;
        ++n;
    }
    g_mem.set_read_guard(lo, hi, n);
}

void flush_overlapping(uint32_t addr, uint32_t len);

// Memory::read_guard_hook: the CPU (or the host on its behalf) reads bytes of a copy the GPU has not delivered yet.
void flush_overlapping_on_render_thread(void* arg) {
    const uint32_t* a = static_cast<const uint32_t*>(arg);
    ++g_render_stats.efb_guard_hits;
    flush_overlapping(a[0], a[1]);
}

void read_guard_hit(uint32_t off, uint32_t len) {
    if (std::this_thread::get_id() != g_gl_thread && gcrecomp::gp::pipeline::active()) {
        // Another thread (the guest's) reads bytes of a copy the render thread has not written yet: it writes them, in order
        // after the commands that made the copy.
        uint32_t a[2] = {off, len};
        gcrecomp::gp::run_on_render_thread(&flush_overlapping_on_render_thread, a);
        return;
    }
    if (std::this_thread::get_id() != g_gl_thread) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            std::fprintf(stderr, "[GL] a thread other than the renderer's read an EFB copy that is not written yet (GP_EFB_COPY_SYNC=1 avoids this)\n");
        }
        return;
    }
    ++g_render_stats.efb_guard_hits;
    flush_overlapping(off, len);
}

// Writes the guest bytes of the pending copy at g_pending[i]: waits for the GPU, reads the PBO, encodes. A store by the CPU
// into the range since the copy was made wins on its pages (the copy came first on the console), and the GPU copy is dropped.
void flush_pending_at(size_t i) {
    const PendingReadback pr = g_pending[i];
    g_pending.erase(g_pending.begin() + std::ptrdiff_t(i));
    update_read_guard();  // before the bytes are touched: this copy's own range must not trap
    const size_t w = size_t(pr.p.w), h = size_t(pr.p.h);
    static std::vector<uint8_t> rgba, tmp;
    rgba.resize(w * h * 4);
    {
        bench::ScopedNs timer(g_render_stats.readback_ns);
        for (;;) {
            const GLenum r = glClientWaitSync(pr.fence, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull);
            if (r != GL_TIMEOUT_EXPIRED) break;  // signaled, or an error (nothing better to do): go on
        }
        glDeleteSync(pr.fence);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, pr.pbo);
        const uint8_t* mapped = static_cast<const uint8_t*>(glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, GLsizeiptr(rgba.size()), GL_MAP_READ_BIT));
        if (mapped) {
            for (size_t r = 0; r < h; ++r) std::memcpy(&rgba[r * w * 4], mapped + (h - 1 - r) * w * 4, w * 4);  // GL rows run bottom to top
            glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
        }
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    }
    g_pbo_free.push_back(pr.pbo);
    GpuCopy& c = g_copy_tracker.at(pr.slot);
    const uint32_t extent = c.extent;
    const bool stale = g_mem.written_since(pr.addr, extent, c.clock);
    uint8_t* dst = const_cast<uint8_t*>(g_mem.gp_ptr(pr.addr));  // stamped as a whole below, after the decision
    if (!stale) {
        encode_efb_copy(pr.p, rgba.data(), nullptr, dst);
    } else {
        tmp.assign(extent, 0);
        encode_efb_copy(pr.p, rgba.data(), nullptr, tmp.data());
        for (uint32_t a = pr.addr; a < pr.addr + extent;) {
            const uint32_t end = std::min((a | 0xFFFu) + 1, pr.addr + extent);
            if (!g_mem.written_since(a, end - a, c.clock)) std::memcpy(dst + (a - pr.addr), tmp.data() + (a - pr.addr), end - a);
            a = end;
        }
    }
    // GP_EFB_COPY_VERIFY=1: the GPU copy must equal what the texture decoder makes of the bytes just written (any difference is
    // reported once per kind of copy, with its largest channel error).
    static const bool verify = std::getenv("GP_EFB_COPY_VERIFY") != nullptr;
    if (verify && !stale) {
        int ow, oh;
        efb_copy_output_size(pr.p, &ow, &oh);
        const GpuCopyGl& gl = g_copy_gl[pr.slot];
        const std::vector<uint8_t> want = gx::decode_texture(dst, uint32_t(ow), uint32_t(oh), gx::GXTexFmt(pr.p.format));
        std::vector<uint8_t> got(size_t(ow) * oh * 4);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, g_copy_fbo);
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, gl.tex, 0);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(0, 0, ow, oh, GL_RGBA, GL_UNSIGNED_BYTE, got.data());
        glBindFramebuffer(GL_READ_FRAMEBUFFER, g_fbo);
        int worst = 0;
        size_t bad = 0;
        for (size_t k = 0; k < got.size(); ++k) {
            const int d = std::abs(int(got[k]) - int(want[k]));
            worst = std::max(worst, d);
            bad += d != 0;
        }
        static uint64_t checked = 0, mismatched = 0;
        ++checked;
        if (bad) ++mismatched;
        if (bad && mismatched <= 5)
            std::fprintf(stderr, "[GL] EFB copy VERIFY: format %u %dx%d half=%d at 0x%06X: %zu of %zu bytes differ, largest %d\n", pr.p.format, ow, oh,
                         pr.p.half_scale, pr.addr, bad, got.size(), worst);
        if (checked % 600 == 0) std::fprintf(stderr, "[GL] EFB copy VERIFY: %llu copies checked, %llu differ\n", (unsigned long long)checked, (unsigned long long)mismatched);
    }
    g_mem.mark_written(pr.addr | Memory::MAIN_RAM_BASE, extent);  // the cached textures made from this memory are stale
    g_copy_tracker.mark_written(pr.slot, g_mem.advance_clock());
    gcrecomp::gp::sguard::release_copy(pr.addr, extent);
    if (stale) g_copy_tracker.invalidate(pr.slot);
    ++g_render_stats.efb_flushes;
}

void flush_slot(int slot) {
    for (size_t i = 0; i < g_pending.size(); ++i)
        if (g_pending[i].slot == slot) {
            flush_pending_at(i);
            return;
        }
}

// Before guest bytes of [addr, addr + len) are read or overwritten by anything but the CPU.
void flush_overlapping(uint32_t addr, uint32_t len) {
    int slots[CopyTracker::kSlots];
    const int n = g_copy_tracker.pending_overlapping(addr, len, slots);
    for (int i = 0; i < n; ++i) flush_slot(slots[i]);
}

void flush_all_copies() {
    while (!g_pending.empty()) flush_pending_at(0);
}

SamplerParams wanted_sampler(uint32_t mode0, uint32_t mode1, uint32_t levels) {
    static const GLint wrap[3] = {GL_CLAMP_TO_EDGE, GL_REPEAT, GL_MIRRORED_REPEAT};
    static const GLint min_filters[6] = {GL_NEAREST, GL_NEAREST_MIPMAP_NEAREST, GL_NEAREST_MIPMAP_LINEAR,
                                         GL_LINEAR,  GL_LINEAR_MIPMAP_NEAREST,  GL_LINEAR_MIPMAP_LINEAR};
    SamplerParams want;
    want.wrap_s = wrap[(mode0 & 3) % 3];
    want.wrap_t = wrap[((mode0 >> 2) & 3) % 3];
    want.mag = (mode0 & 0x10) ? GL_LINEAR : GL_NEAREST;
    want.min = min_filters[uint32_t(effective_min_filter(mode0, levels))];
    want.lod_bias = lod_bias_of(mode0);
    want.min_lod = min_lod_of(mode1);
    want.max_lod = max_lod_of(mode1);
    // The player's graphics options (settings `[graphics]`): one filter for every texture, and anisotropic filtering.
    switch (g_texture_filter.load(std::memory_order_relaxed)) {
        case settings::TextureFilter::Linear:
            want.mag = GL_LINEAR;
            if (want.min == GL_NEAREST) want.min = GL_LINEAR;
            else if (want.min == GL_NEAREST_MIPMAP_NEAREST || want.min == GL_NEAREST_MIPMAP_LINEAR) want.min = GL_LINEAR_MIPMAP_LINEAR;
            break;
        case settings::TextureFilter::Nearest:
            want.mag = GL_NEAREST;
            if (want.min == GL_LINEAR) want.min = GL_NEAREST;
            else if (want.min != GL_NEAREST) want.min = GL_NEAREST_MIPMAP_NEAREST;
            break;
        case settings::TextureFilter::Game: break;
    }
    want.aniso = float(g_anisotropy.load(std::memory_order_relaxed));
    return want;
}

void apply_sampler(int map, GLuint id, SamplerParams& cache, bool& valid, const SamplerParams& want) {
    if (valid && cache == want) return;
    flush_batch(kWhyTexture);
    edit_unit_texture(map, id);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, want.wrap_s);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, want.wrap_t);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, want.mag);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, want.min);
    glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_LOD_BIAS, want.lod_bias);
    glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MIN_LOD, want.min_lod);
    glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAX_LOD, want.max_lod);
    if (g_max_anisotropy > 1.0f) glTexParameterf(GL_TEXTURE_2D, 0x84FE /* GL_TEXTURE_MAX_ANISOTROPY */, std::min(want.aniso, g_max_anisotropy));
    cache = want;
    valid = true;
}

GLuint texture_for_map(const State& s, int map) {
    const uint32_t img0 = s.bp[map < 4 ? 0x88 + map : 0xA8 + (map - 4)];
    const uint32_t img3 = s.bp[map < 4 ? 0x94 + map : 0xB4 + (map - 4)];
    const uint32_t mode0 = s.bp[map < 4 ? 0x80 + map : 0xA0 + (map - 4)];
    const uint32_t mode1 = s.bp[map < 4 ? 0x84 + map : 0xA4 + (map - 4)];
    const uint32_t w = (img0 & 0x3FF) + 1, h = ((img0 >> 10) & 0x3FF) + 1, fmt = (img0 >> 20) & 0xF;
    const uint32_t addr = (img3 & 0xFFFFFF) << 5;
    const bool indexed = fmt == kTexC4 || fmt == kTexC8 || fmt == kTexC14X2;
    const uint32_t settlut = indexed ? s.bp[map < 4 ? 0x98 + map : 0xB8 + (map - 4)] : 0;
    const uint32_t levels = mip_level_count(w, h, mode0, mode1);
    const size_t bytes = mip_chain_bytes(w, h, fmt, levels);
    if (!g_copy_sync && levels == 1 && !indexed) {
        const int slot = g_copy_tracker.find(addr, w, h, uint8_t(fmt));
        if (slot >= 0) {
            GpuCopy& c = g_copy_tracker.at(slot);
            if (g_mem.written_since(addr, c.extent, c.clock)) {
                // The CPU stored into the copy's bytes: guest memory is the truth from now on.
                if (c.pending) flush_slot(slot);
                g_copy_tracker.invalidate(slot);
            } else {
                GpuCopyGl& gl = g_copy_gl[slot];
                ++g_render_stats.efb_gpu_hits;
                bind_unit_texture(map, gl.tex);
                apply_sampler(map, gl.tex, gl.params, gl.params_valid, wanted_sampler(mode0, mode1, levels));
                return gl.tex;
            }
        }
    }
    if (!g_pending.empty()) flush_overlapping(addr, uint32_t(bytes));
    const uint8_t* src = g_mem.gp_ptr(addr);
    const uint64_t key = (uint64_t(addr) << 24) ^ (uint64_t(w) << 12) ^ (uint64_t(h) << 4) ^ fmt ^ (uint64_t(levels) << 56);
    CachedTexture& t = g_textures[key];
    // The guest bytes are hashed to notice that the game rewrote the texture. Reading them all on every use dominated a
    // frame (thousands of draws per frame use the same few textures), so the hash is kept while the Memory write stamps
    // (runtime.h) say that no store touched the texture's pages since it was taken. A texture is still re-read every
    // kRevalidateFrames presented frames, a safety net against a writer that does not stamp, and always with
    // GP_TEX_VALIDATE=always.
    static const bool always = [] {
        const char* v = std::getenv("GP_TEX_VALIDATE");
        return v && !std::strcmp(v, "always");
    }();
    constexpr uint64_t kRevalidateFrames = 120;
    if (always || t.pictures.size() == 0 || t.clock == 0 || g_presented - t.hash_frame >= kRevalidateFrames ||
        g_mem.written_since(addr, uint32_t(bytes), t.clock)) {
        t.data_hash = hash_bytes(src, bytes);
        ++g_render_stats.tex_validations;
        g_render_stats.tex_validated_bytes += bytes;
        t.hash_frame = g_presented;
    }
    t.clock = g_mem.advance_clock();
    if (indexed) {
        // Hash the part of the TLUT the format can reach: 16, 256 or 16384 entries of 2 bytes.
        if (t.tlut_gen != s.tlut_gen || t.settlut != settlut) {
            const size_t entries = fmt == kTexC4 ? 16 : fmt == kTexC8 ? 256 : 16384;
            const size_t base = size_t(settlut & 0x3FF) * 512;
            const size_t len = std::min(entries * 2, sizeof(s.tlut) - base);
            t.tlut_hash = hash_bytes(s.tlut + base, len) * 31 + settlut;
            t.tlut_gen = s.tlut_gen;
            t.settlut = settlut;
        }
    }
    // The game samples one palette texture with several palettes in a frame: each (bytes, palette) pair is decoded once.
    const uint64_t tlut = indexed ? t.tlut_hash : 0;
    TexturePicture* pic = t.pictures.find(t.data_hash, tlut);
    if (!pic) {
        pic = &t.pictures.claim(t.data_hash);
        auto decode_level = [&](uint32_t level) {
            const uint32_t lw = mip_dim(w, level), lh = mip_dim(h, level);
            const uint8_t* lsrc = src + mip_level_offset(w, h, fmt, level);
            return indexed ? decode_indexed(s.tlut, sizeof(s.tlut), lsrc, lw, lh, fmt, settlut)
                           : gx::decode_texture(lsrc, lw, lh, gx::GXTexFmt(fmt));
        };
        static const bool trace_tex = std::getenv("GP_TRACE_TEX") != nullptr;
        if (trace_tex)
            std::fprintf(stderr, "[TEX] frame %llu decode map=%d addr=%06X fmt=%X %ux%u levels=%u %s data=%08X palette=%08X\n", (unsigned long long)g_presented, map, addr, fmt, w, h,
                         levels, !t.decoded ? "new" : t.decoded_data != t.data_hash ? "data changed" : "palette changed", unsigned(t.data_hash), unsigned(tlut));
        flush_batch(kWhyTexture);  // queued draws may sample the picture this replaces
        t.decoded = true;
        t.decoded_data = t.data_hash;
        t.decoded_tlut = tlut;
        std::vector<uint8_t> rgba = decode_level(0);
        // The pictures of a movie (one big RGBA8 texture the game rewrites for every frame) go through the player's movie options first.
        uint32_t tex_w = w, tex_h = h;
        std::vector<uint8_t> enlarged;
        if (movie::is_movie_texture(fmt, w, h, levels, indexed)) {
            if (g_movie_deinterlace.load(std::memory_order_relaxed)) movie::deinterlace(rgba, w, h);
            if (g_movie_upscale.load(std::memory_order_relaxed)) {
                movie::upscale2x(rgba, w, h, enlarged);
                tex_w = w * 2, tex_h = h * 2;
            }
        }
        ++g_render_stats.tex_decodes;
        g_render_stats.tex_decoded_texels += size_t(w) * h;
        if (indexed) ++g_render_stats.tex_indexed_decodes;
        if (const char* dir = std::getenv("GP_DUMP_TEX")) {
            // GP_DUMP_TEX_MAX: how many textures to write (default 24); GP_DUMP_TEX_AFTER: only once this many
            // frames have been presented (skips the textures of earlier scenes, such as a movie).
            static int dumped = 0;
            static const int max_dump = std::getenv("GP_DUMP_TEX_MAX") ? std::atoi(std::getenv("GP_DUMP_TEX_MAX")) : 24;
            static const long after = std::getenv("GP_DUMP_TEX_AFTER") ? std::atol(std::getenv("GP_DUMP_TEX_AFTER")) : 0;
            // A texture is written once per (address, format, size): a movie re-uploading into one buffer is dumped once.
            static std::unordered_map<uint64_t, bool> seen;
            const uint64_t key = (uint64_t(addr) << 32) ^ (uint64_t(fmt) << 28) ^ (uint64_t(w) << 14) ^ h;
            if (dumped < max_dump && long(g_presented) >= after && seen.emplace(key, true).second) {
                char path[512];
                std::snprintf(path, sizeof(path), "%s/tex_%02d_fmt%X_%ux%u_%06X.ppm", dir, dumped++, fmt, w, h, addr);
                if (FILE* f = std::fopen(path, "wb")) {
                    std::fprintf(f, "P6\n%u %u\n255\n", w, h);
                    for (size_t i = 0; i < size_t(w) * h; ++i) {
                        const uint8_t a = rgba[i * 4 + 3];
                        const uint8_t px[3] = {uint8_t(rgba[i * 4] * a / 255 + 64 * (255 - a) / 255),
                                               uint8_t(rgba[i * 4 + 1] * a / 255 + 64 * (255 - a) / 255),
                                               uint8_t(rgba[i * 4 + 2] * a / 255 + 64 * (255 - a) / 255)};
                        std::fwrite(px, 1, 3, f);
                    }
                    std::fclose(f);
                }
            }
        }
        if (pic->id == 0) glGenTextures(1, &pic->id);
        edit_unit_texture(map, pic->id);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, tex_w, tex_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, enlarged.empty() ? rgba.data() : enlarged.data());
        for (uint32_t level = 1; level < levels; ++level) {
            const std::vector<uint8_t> mip = decode_level(level);
            glTexImage2D(GL_TEXTURE_2D, level, GL_RGBA8, mip_dim(w, level), mip_dim(h, level), 0, GL_RGBA,
                         GL_UNSIGNED_BYTE, mip.data());
        }
        if (fmt == kTexC14X2) ++g_use.c14x2_textures;
        if (levels > 1) ++g_use.mip_textures;
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, GLint(levels - 1));
        pic->data = t.data_hash;
        pic->tlut = tlut;
        pic->filled = true;
        pic->params_valid = false;
    }
    bind_unit_texture(map, pic->id);
    apply_sampler(map, pic->id, pic->params, pic->params_valid, wanted_sampler(mode0, mode1, levels));
    return pic->id;
}

GLenum blend_factor(uint32_t f, bool is_src) {
    switch (f) {
        case 0: return GL_ZERO;
        case 1: return GL_ONE;
        case 2: return is_src ? GL_DST_COLOR : GL_SRC_COLOR;
        case 3: return is_src ? GL_ONE_MINUS_DST_COLOR : GL_ONE_MINUS_SRC_COLOR;
        case 4: return GL_SRC_ALPHA;
        case 5: return GL_ONE_MINUS_SRC_ALPHA;
        case 6: return GL_DST_ALPHA;
        default: return GL_ONE_MINUS_DST_ALPHA;
    }
}

GLenum compare_func(uint32_t f) {
    static const GLenum table[8] = {GL_NEVER, GL_LESS, GL_EQUAL, GL_LEQUAL, GL_GREATER, GL_NOTEQUAL, GL_GEQUAL, GL_ALWAYS};
    return table[f & 7];
}

// Uniform locations, looked up once after the link (glGetUniformLocation by name per draw was a large share of a frame).
struct UniformLocations {
    GLint nstages = -1, stage = -1, ind_stage = -1, ind_mtx = -1, swap = -1, reg = -1, konst = -1, alpha_cmp = -1, fog_f = -1, fog_i = -1, fog_color = -1,
          const_alpha = -1, gpu = -1, nfactors = -1, fa = -1, lcolor = -1, cmeta = -1, cmat = -1, camb = -1, clf = -1;
} g_loc;  // the locations in the program in use (g_active)
UniformLocations g_locs[2];  // [0] g_program, [1] g_program_early

// A uniform's last uploaded words: the upload is skipped when the new value is bit-identical.
template <size_t N>
struct UniformShadow {
    bool valid = false;
    uint32_t w[N] = {};
    // Records `p` (N words); true when it differs from what the GL program holds.
    bool changed(const void* p) {
        if (valid && std::memcmp(w, p, N * sizeof(uint32_t)) == 0) return false;
        flush_batch(kWhyState);  // the queued draws were made with the value the program holds
        std::memcpy(w, p, N * sizeof(uint32_t));
        valid = true;
        return true;
    }
};

// What apply_state last told GL, so that a draw whose state equals the previous one's issues no GL call for it. Anything
// else that changes this state (EFB copies, the early-Z replay) must reset it: invalidate_shadow(). -1 / false: unknown.
struct Shadow {
    int scissor_on = -1;
    float scissor_narrow = 1.0f;  // the narrowing the applied scissor was made with
    bool scissor_valid = false, viewport_valid = false, blend_func_valid = false, blend_eq_valid = false, logic_valid = false;
    GLint scissor[4] = {}, viewport[4] = {};
    int cull = -1;  // 0: culling off, else the GL face mode
    int depth_test = -1, depth_mask = -1;
    GLenum depth_func = 0;
    int blend_on = -1;
    GLenum blend_func[4] = {}, blend_eq[2] = {};
    int logic_on = -1;
    GLenum logic_op = 0;
    int color_mask = -1;
    UniformShadow<1> const_alpha, nstages;
    UniformShadow<64> stage, ind_stage;
    UniformShadow<24> ind_mtx;
    UniformShadow<16> swap, reg, konst;
    UniformShadow<2> alpha_cmp;
    UniformShadow<4> fog_f, fog_i;
    UniformShadow<3> fog_color;
} g_sh;

// State::gen the last apply_state sent to GL (~0u: unknown). The register state applied to GL is a function of the BP
// registers, the TEV colours and the XF viewport, all of which bump State::gen when they change (gp_parser.cpp), so
// a draw that follows another with nothing written in between skips the whole translation; the textures are still
// validated per draw, the guest may have rewritten one.
uint32_t g_applied_gen = ~0u;
bool g_used_maps[8] = {};  // maps the applied TEV stages sample

void invalidate_shadow() {
    g_sh = Shadow();
    g_applied_gen = ~0u;
}

// Leaves GL_READ_FRAMEBUFFER on a framebuffer where the native-size EFB region (x, gl_y of its lowest row, w, h; GL rows) can be read with
// glReadPixels: the EFB itself, or at an internal scale above 1 a native-size copy of that region (nearest, the central sample of each pixel).
// GL_DRAW_FRAMEBUFFER stays the EFB. `mask` is GL_COLOR_BUFFER_BIT or GL_DEPTH_BUFFER_BIT.
void read_efb_region(int x, int gl_y, int w, int h, GLbitfield mask) {
    if (g_scale == 1) {
        glBindFramebuffer(GL_READ_FRAMEBUFFER, g_fbo);
        return;
    }
    if (!g_native_fbo) {
        glGenFramebuffers(1, &g_native_fbo);
        glGenRenderbuffers(1, &g_native_color);
        glGenRenderbuffers(1, &g_native_depth);
        glBindRenderbuffer(GL_RENDERBUFFER, g_native_color);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, kEfbWidth, kEfbHeight);
        glBindRenderbuffer(GL_RENDERBUFFER, g_native_depth);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, kEfbWidth, kEfbHeight);
        glBindFramebuffer(GL_FRAMEBUFFER, g_native_fbo);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, g_native_color);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, g_native_depth);
    }
    const int S = g_scale;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, g_fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_native_fbo);
    glDisable(GL_SCISSOR_TEST);  // the callers have invalidated the shadow: apply_state sets the scissor again
    glBlitFramebuffer(x * S, gl_y * S, (x + w) * S, (gl_y + h) * S, x, gl_y, x + w, gl_y + h, mask, GL_NEAREST);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_fbo);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, g_native_fbo);
}

// Gives the EFB `scale` times its native size (a frame boundary: the contents are cleared, the game draws the next frame whole).
void resize_efb(int scale) {
    edit_unit_texture(kEfbUnit, g_color);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, kEfbWidth * scale, kEfbHeight * scale, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    bind_unit_texture(kEfbUnit, g_white);
    glBindRenderbuffer(GL_RENDERBUFFER, g_depth);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, kEfbWidth * scale, kEfbHeight * scale);
    glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        std::fprintf(stderr, "[GL] a %dx internal resolution does not fit this GPU: back to 1x\n", scale);
        g_scale_wanted = 1;
        if (scale != 1) resize_efb(1);
        return;
    }
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDepthMask(GL_TRUE);
    glClearColor(0, 0, 0, 1);
    glClearDepth(1.0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    g_scale = scale;
    g_efb_bound = true;
    invalidate_shadow();
    std::fprintf(stderr, "[GL] internal resolution %dx (%dx%d)\n", scale, kEfbWidth * scale, kEfbHeight * scale);
}

// The texture (and its framebuffer) the finished picture is drawn into before the post pass; w x h = the picture's rectangle in the window.
bool ensure_post_target(int w, int h) {
    if (!g_post_program || w <= 0 || h <= 0) return false;
    if (!g_post_fbo) glGenFramebuffers(1, &g_post_fbo);
    if (!g_post_tex) glGenTextures(1, &g_post_tex);
    if (g_post_w != w || g_post_h != h) {
        edit_unit_texture(kEfbUnit, g_post_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        bind_unit_texture(kEfbUnit, g_white);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_post_fbo);
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_post_tex, 0);
        g_post_w = w;
        g_post_h = h;
    }
    return true;
}

template <size_t N>
bool same(const GLint (&a)[N], const GLint (&b)[N]) {
    return std::memcmp(a, b, sizeof a) == 0;
}

void apply_register_state(const State& s);

// The game's scissor box, narrowed about the centre of its 640 pixels like the layer it clips (DrawCall::narrow).
float g_cur_narrow = 1.0f;
void apply_scissor(const State& s) {
    const uint32_t tl = s.bp[0x20], br = s.bp[0x21];
    int sx = int((tl >> 12) & 0x7FF) - 342, sy = int(tl & 0x7FF) - 342;
    int sx2 = int((br >> 12) & 0x7FF) - 342, sy2 = int(br & 0x7FF) - 342;
    if (g_cur_narrow != 1.0f) {
        const float c = float(kEfbWidth) / 2.0f;
        sx = int(std::floor(c + (float(sx) - c) * g_cur_narrow));
        sx2 = int(std::ceil(c + (float(sx2 + 1) - c) * g_cur_narrow)) - 1;
    }
    const int sw = sx2 - sx + 1, sh = sy2 - sy + 1;
    if (g_sh.scissor_on != 1) {
        flush_batch(kWhyState);
        glEnable(GL_SCISSOR_TEST);
        g_sh.scissor_on = 1;
    }
    if (sw > 0 && sh > 0) {
        const GLint sc[4] = {sx * g_scale, (kEfbHeight - (sy + sh)) * g_scale, sw * g_scale, sh * g_scale};
        if (!g_sh.scissor_valid || !same(g_sh.scissor, sc)) {
            flush_batch(kWhyState);
            glScissor(sc[0], sc[1], sc[2], sc[3]);
            std::memcpy(g_sh.scissor, sc, sizeof sc);
            g_sh.scissor_valid = true;
        }
    }
}

void apply_state(const State& s) {
    // GP_APPLY_ALWAYS=1: translate the register state for every draw (to compare pictures with and without the skip).
    static const bool always = std::getenv("GP_APPLY_ALWAYS") != nullptr;
    if (always || s.gen != g_applied_gen) apply_register_state(s);
    else if (g_sh.scissor_narrow != g_cur_narrow) apply_scissor(s);  // the same registers, another layer's narrowing
    g_sh.scissor_narrow = g_cur_narrow;
    // Textures: bind the maps the stages use; the others get the white texture. (The samplers u_tex0..7 are set to
    // their units once, in init.)
    for (int m = 0; m < 8; ++m) {
        if (g_used_maps[m]) texture_for_map(s, m);
        else bind_unit_texture(m, g_white);
    }
}

// The draw's alpha-tested pixels that pass the depth test write depth even where the test rejects them, and this build has no early
// fragment tests: draw the draw again, depth only (flush_batch, draw_direct).
bool needs_replay(const State& s) { return !g_program_early && early_z_writes_rejected_pixels(s.bp); }

void apply_register_state(const State& s) {
    // The program: with early fragment tests for the draws that need them (see g_program_early).
    {
        const bool early = g_program_early && early_z_writes_rejected_pixels(s.bp);
        const GLuint want = early ? g_program_early : g_program;
        if (want != g_active) {
            flush_batch(kWhyProgram);  // queued draws belong to the other program
            g_active = want;
            glUseProgram(want);
            g_loc = g_locs[early ? 1 : 0];
            // The new program holds none of the uniform values sent to the other one.
            g_sh.const_alpha.valid = g_sh.nstages.valid = g_sh.stage.valid = g_sh.ind_stage.valid = g_sh.ind_mtx.valid = g_sh.swap.valid = g_sh.reg.valid = g_sh.konst.valid = false;
            g_sh.alpha_cmp.valid = g_sh.fog_f.valid = g_sh.fog_i.valid = g_sh.fog_color.valid = false;
        }
    }
    // Viewport and scissor, in EFB coordinates (origin top-left) converted to GL (origin bottom-left).
    const float wd = s.xf_float(0x101A), ht = s.xf_float(0x101B), xo = s.xf_float(0x101D), yo = s.xf_float(0x101E);
    const float x_off = float((s.bp[0x59] & 0x3FF) * 2), y_off = float(((s.bp[0x59] >> 10) & 0x3FF) * 2);
    const float vx = xo - wd - x_off, vy = yo + ht - y_off, vw = 2.0f * wd, vh = -2.0f * ht;
    if (vw > 0 && vh > 0) {
        const int S = g_scale;
        const GLint vp[4] = {int(vx) * S, int(kEfbHeight - (vy + vh)) * S, int(vw) * S, int(vh) * S};
        if (!g_sh.viewport_valid || !same(g_sh.viewport, vp)) {
            flush_batch(kWhyState);
            glViewport(vp[0], vp[1], vp[2], vp[3]);
            std::memcpy(g_sh.viewport, vp, sizeof vp);
            g_sh.viewport_valid = true;
        }
    }

    apply_scissor(s);

    // GP_CULL=none: debugging aid, disables face culling.
    static const bool no_cull = std::getenv("GP_CULL") && !std::strcmp(std::getenv("GP_CULL"), "none");
    const uint32_t cull = no_cull ? 0 : (s.bp[0x00] >> 14) & 3;
    // GenMode cull field: 1 culls the faces GX calls back, 2 the front ones. GX's screen space has y down, OpenGL's
    // clip space y up, so a triangle GX sees counter-clockwise is clockwise here: the faces swap.
    const int cull_mode = cull == 0 ? 0 : int(cull == 1 ? GL_FRONT : cull == 2 ? GL_BACK : GL_FRONT_AND_BACK);
    if (g_sh.cull != cull_mode) {
        flush_batch(kWhyState);
        if (cull_mode == 0) {
            glDisable(GL_CULL_FACE);
        } else {
            if (g_sh.cull <= 0) glEnable(GL_CULL_FACE);
            glCullFace(GLenum(cull_mode));
        }
        g_sh.cull = cull_mode;
    }

    const uint32_t zmode = s.bp[0x40];
    const int depth_test = zmode & 1;
    if (g_sh.depth_test != depth_test) {
        flush_batch(kWhyState);
        if (depth_test) glEnable(GL_DEPTH_TEST);
        else glDisable(GL_DEPTH_TEST);
        g_sh.depth_test = depth_test;
    }
    if (depth_test) {
        const GLenum func = compare_func((zmode >> 1) & 7);
        if (g_sh.depth_func != func) {
            flush_batch(kWhyState);
            glDepthFunc(func);
            g_sh.depth_func = func;
        }
    }
    const int depth_mask = (zmode & 0x10) ? 1 : 0;
    if (g_sh.depth_mask != depth_mask) {
        flush_batch(kWhyState);
        glDepthMask(depth_mask ? GL_TRUE : GL_FALSE);
        g_sh.depth_mask = depth_mask;
    }

    const BlendState blend = decode_blend(s.bp[0x41], s.bp[0x42]);
    // Constant alpha: o_color.a carries the constant, so the blend factors that use the source alpha read
    // the TEV alpha from the second shader output, and the alpha channel is written as it comes.
    const bool const_alpha = blend.const_alpha;
    auto factor = [&](uint32_t f, bool is_src) {
        if (const_alpha && f == 4) return GLenum(GL_SRC1_COLOR);
        if (const_alpha && f == 5) return GLenum(GL_ONE_MINUS_SRC1_COLOR);
        return blend_factor(f, is_src);
    };
    if (blend.blend) {
        if (g_sh.blend_on != 1) {
            flush_batch(kWhyState);
            glEnable(GL_BLEND);
            g_sh.blend_on = 1;
        }
        const GLenum src = factor(blend.src_factor, true), dst = factor(blend.dst_factor, false);
        const GLenum func[4] = {src, dst, const_alpha ? GLenum(GL_ONE) : src, const_alpha ? GLenum(GL_ZERO) : dst};
        if (!g_sh.blend_func_valid || std::memcmp(g_sh.blend_func, func, sizeof func) != 0) {
            flush_batch(kWhyState);
            glBlendFuncSeparate(func[0], func[1], func[2], func[3]);
            std::memcpy(g_sh.blend_func, func, sizeof func);
            g_sh.blend_func_valid = true;
        }
        const GLenum rgb_eq = blend.subtract ? GL_FUNC_REVERSE_SUBTRACT : GL_FUNC_ADD;
        const GLenum eq[2] = {rgb_eq, const_alpha ? GLenum(GL_FUNC_ADD) : rgb_eq};
        if (!g_sh.blend_eq_valid || std::memcmp(g_sh.blend_eq, eq, sizeof eq) != 0) {
            flush_batch(kWhyState);
            glBlendEquationSeparate(eq[0], eq[1]);
            std::memcpy(g_sh.blend_eq, eq, sizeof eq);
            g_sh.blend_eq_valid = true;
        }
    } else if (g_sh.blend_on != 0) {
        flush_batch(kWhyState);
        glDisable(GL_BLEND);
        g_sh.blend_on = 0;
    }
    if (const_alpha) ++g_use.const_alpha_draws;
    if (blend.logic_op) {
        ++g_use.logic_op_draws;
        if (g_sh.logic_on != 1) {
            flush_batch(kWhyState);
            glEnable(GL_COLOR_LOGIC_OP);
            g_sh.logic_on = 1;
        }
        const GLenum op = GL_CLEAR + blend.logic_mode;  // GX_LO_* follows the GL enum order
        if (!g_sh.logic_valid || g_sh.logic_op != op) {
            flush_batch(kWhyState);
            glLogicOp(op);
            g_sh.logic_op = op;
            g_sh.logic_valid = true;
        }
    } else if (g_sh.logic_on != 0) {
        flush_batch(kWhyState);
        glDisable(GL_COLOR_LOGIC_OP);
        g_sh.logic_on = 0;
    }
    const float const_alpha_value = const_alpha ? float(blend.const_alpha_value) / 255.0f : -1.0f;
    if (g_sh.const_alpha.changed(&const_alpha_value)) glUniform1f(g_loc.const_alpha, const_alpha_value);
    const int color_mask = (blend.color_update ? 7 : 0) | (blend.alpha_update ? 8 : 0);
    if (g_sh.color_mask != color_mask) {
        flush_batch(kWhyState);
        glColorMask(blend.color_update, blend.color_update, blend.color_update, blend.alpha_update);
        g_sh.color_mask = color_mask;
    }

    // TEV stages.
    const int nstages = int(((s.bp[0x00] >> 10) & 0xF) + 1);
    uint32_t stage[16][4] = {};
    for (int i = 0; i < 16; ++i) {
        const uint32_t tref = s.bp[0x28 + i / 2];
        const uint32_t bits = (i & 1) ? (tref >> 12) : tref;
        const uint32_t map = bits & 7, coord = (bits >> 3) & 7, enable = (bits >> 6) & 1, chan = (bits >> 7) & 7;
        const uint32_t ksel = s.bp[0xF6 + i / 2];
        const uint32_t kc = (i & 1) ? (ksel >> 14) & 31 : (ksel >> 4) & 31;
        const uint32_t ka = (i & 1) ? (ksel >> 19) & 31 : (ksel >> 9) & 31;
        stage[i][0] = s.bp[0xC0 + 2 * i];
        stage[i][1] = s.bp[0xC1 + 2 * i];
        stage[i][2] = map | (coord << 3) | (enable << 6) | (chan << 7);
        stage[i][3] = kc | (ka << 5);
    }
    for (int i = 0; i < nstages; ++i) {
        if (((stage[i][0] >> 16) & 3) == 3 || ((stage[i][1] >> 16) & 3) == 3) {
            ++g_use.tev_compare_draws;
            break;
        }
    }
    if (g_sh.nstages.changed(&nstages)) glUniform1i(g_loc.nstages, nstages);
    if (g_sh.stage.changed(stage)) glUniform4uiv(g_loc.stage, 16, &stage[0][0]);

    // Indirect stages: the register of every TEV stage that looks up an indirect texture, with the map, coordinate and scale of the
    // indirect stage it names; the matrices only when some stage uses one.
    uint32_t ind_stage[16][4] = {};
    float ind_mtx[6][4] = {};
    const uint32_t ind_mask = indirect_tev_stages(s.bp);
    for (int i = 0; i < nstages; ++i) {
        if (!((ind_mask >> i) & 1)) continue;
        const IndirectStage st = decode_indirect_stage(s.bp, i);
        const IndirectOrder o = decode_indirect_order(s.bp, int(st.ind_stage));
        ind_stage[i][0] = s.bp[0x10 + i] & 0x1FFFFF;
        ind_stage[i][1] = o.map | (o.coord << 3) | (o.scale_s << 6) | (o.scale_t << 10);
    }
    if (ind_mask) {
        if (g_use.indirect_draws++ == 0) std::fprintf(stderr, "[GL] indirect texturing used (TEV stages 0x%04X)\n", ind_mask);
        for (int n = 0; n < 3; ++n) {
            const IndirectMatrix m = decode_indirect_matrix(s.bp, n);
            for (int r = 0; r < 2; ++r)
                for (int c = 0; c < 3; ++c) ind_mtx[2 * n + r][c] = m.m[r][c];
            ind_mtx[2 * n][3] = std::ldexp(1.0f, m.scale_exp);
        }
    }
    if (g_sh.ind_stage.changed(ind_stage)) glUniform4uiv(g_loc.ind_stage, 16, &ind_stage[0][0]);
    if (g_sh.ind_mtx.changed(ind_mtx)) glUniform4fv(g_loc.ind_mtx, 6, &ind_mtx[0][0]);

    int swap[4][4];
    for (int t = 0; t < 4; ++t) {
        const uint32_t lo = s.bp[0xF6 + 2 * t], hi = s.bp[0xF7 + 2 * t];
        swap[t][0] = int(lo & 3);
        swap[t][1] = int((lo >> 2) & 3);
        swap[t][2] = int(hi & 3);
        swap[t][3] = int((hi >> 2) & 3);
    }
    if (g_sh.swap.changed(swap)) glUniform4iv(g_loc.swap, 4, &swap[0][0]);
    if (g_sh.reg.changed(s.tev_reg)) glUniform4fv(g_loc.reg, 4, &s.tev_reg[0][0]);
    if (g_sh.konst.changed(s.tev_konst)) glUniform4fv(g_loc.konst, 4, &s.tev_konst[0][0]);

    const uint32_t ac = s.bp[0xF3];
    const uint32_t alpha_cmp[2] = {((ac >> 16) & 7) | (((ac >> 19) & 7) << 3) | (((ac >> 22) & 3) << 6),
                                   (ac & 0xFF) | (((ac >> 8) & 0xFF) << 8)};
    if (g_sh.alpha_cmp.changed(alpha_cmp)) glUniform2ui(g_loc.alpha_cmp, alpha_cmp[0], alpha_cmp[1]);

    const FogParams fog = decode_fog(s.bp);
    if (fog.type != kFogOff) {
        ++g_use.fog_draws;
        if ((s.bp[0xE8] >> 10) & 1 && g_use.fog_range_draws++ == 0)
            std::fprintf(stderr, "[GL] fog range adjustment enabled (not implemented, drawn as plain fog)\n");
    }
    const float fog_f[4] = {fog.a, fog.c, 0.0f, 0.0f};
    if (g_sh.fog_f.changed(fog_f)) glUniform4f(g_loc.fog_f, fog_f[0], fog_f[1], fog_f[2], fog_f[3]);
    const int fog_i[4] = {GLint(fog.b_mag), GLint(fog.b_shift), fog.ortho ? 1 : 0, GLint(fog.type)};
    if (g_sh.fog_i.changed(fog_i)) glUniform4i(g_loc.fog_i, fog_i[0], fog_i[1], fog_i[2], fog_i[3]);
    if (g_sh.fog_color.changed(fog.color)) glUniform3fv(g_loc.fog_color, 1, fog.color);

    for (int m = 0; m < 8; ++m) g_used_maps[m] = false;
    for (int i = 0; i < nstages; ++i)
        if ((stage[i][2] >> 6) & 1) {
            g_used_maps[stage[i][2] & 7] = true;
            if (ind_stage[i][0]) g_used_maps[ind_stage[i][1] & 7] = true;  // the indirect texture
        }
    g_applied_gen = s.gen;
}

void print_feature_use() {
    if (g_use.filtered_copies) std::fprintf(stderr, "[GL] %llu EFB copies went through the vertical copy filter (GP_COPY_FILTER=on)\n", (unsigned long long)g_use.filtered_copies);
    std::fprintf(stderr, "[GL] feature use: C14X2 textures %llu, mipmapped textures %llu, fog draws %llu, indirect draws %llu, constant-alpha draws %llu, logic-op draws %llu, early-Z passes %llu, TEV compare-mode draws %llu\n",
                 (unsigned long long)g_use.c14x2_textures, (unsigned long long)g_use.mip_textures, (unsigned long long)g_use.fog_draws,
                 (unsigned long long)g_use.indirect_draws, (unsigned long long)g_use.const_alpha_draws, (unsigned long long)g_use.logic_op_draws, (unsigned long long)g_use.early_z_passes, (unsigned long long)g_use.tev_compare_draws);
    if (g_use.fog_range_draws) std::fprintf(stderr, "[GL] %llu fogged draw(s) enabled fog range adjustment (not implemented)\n", (unsigned long long)g_use.fog_range_draws);
    if (g_indirect_draws) std::fprintf(stderr, "[GL] %llu draw(s) used indirect texturing features that are not implemented\n", (unsigned long long)g_indirect_draws);
}

// Reads the window back (the blit that precedes leaves the EFB bound for reading: read the window).
std::vector<uint8_t> read_window_rgb() {
    std::vector<uint8_t> px(size_t(g_window_w) * g_window_h * 3);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    glReadBuffer(GL_BACK);
    glReadPixels(0, 0, g_window_w, g_window_h, GL_RGB, GL_UNSIGNED_BYTE, px.data());
    // GL rows run bottom to top; the file and the signature want the top row first.
    for (int a = 0, b = g_window_h - 1; a < b; ++a, --b)
        std::swap_ranges(px.begin() + size_t(a) * g_window_w * 3, px.begin() + size_t(a + 1) * g_window_w * 3, px.begin() + size_t(b) * g_window_w * 3);
    return px;
}

void write_ppm(const char* path, const std::vector<uint8_t>& px) {
    if (FILE* f = std::fopen(path, "wb")) {
        std::fprintf(f, "P6\n%d %d\n255\n", g_window_w, g_window_h);
        std::fwrite(px.data(), 1, px.size(), f);
        std::fclose(f);
    }
}

// A diagnostic bundle's picture of the EFB (colour, and alpha apart) over the source rectangle of the copy that is about to
// run: the stage of a screen-space effect built from copies. The XFB copy's picture is always kept, the texture copies' up
// to diag::kMaxEfbImages.
void diag_capture_efb(const CopyRequest& r, const State& s) {
    diag::Bundle& b = diag::g_bundle;
    if (!r.to_xfb && int(b.efb.size()) >= diag::kMaxEfbImages) {
        ++b.efb_dropped;
        return;
    }
    const int x = std::clamp(r.x, 0, kEfbWidth - 1), y = std::clamp(r.y, 0, kEfbHeight - 1);
    const int w = std::min(r.w, kEfbWidth - x), h = std::min(r.h, kEfbHeight - y);
    if (w <= 0 || h <= 0) return;
    std::vector<uint8_t> rgba(size_t(w) * h * 4);
    read_efb_region(x, kEfbHeight - (y + h), w, h, GL_COLOR_BUFFER_BIT);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(x, kEfbHeight - (y + h), w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    diag::Image im;
    im.w = w;
    im.h = h;
    im.rgb.resize(size_t(w) * h * 3);
    im.alpha.resize(size_t(w) * h);
    for (int row = 0; row < h; ++row) {  // GL rows run bottom to top
        const uint8_t* src = &rgba[size_t(h - 1 - row) * w * 4];
        for (int col = 0; col < w; ++col) {
            uint8_t* rgb = &im.rgb[(size_t(row) * w + col) * 3];
            rgb[0] = src[col * 4];
            rgb[1] = src[col * 4 + 1];
            rgb[2] = src[col * 4 + 2];
            im.alpha[size_t(row) * w + col] = src[col * 4 + 3];
        }
    }
    if (r.to_xfb) {
        im.label = "xfb";
    } else {
        char label[64];
        std::snprintf(label, sizeof label, "copy%02llu-dest%06X-fmt%X", (unsigned long long)b.counts["efb copies to a texture"], (s.bp[0x4B] & 0xFFFFFF) << 5,
                      ((s.bp[0x52] >> 4) & 7) | (((s.bp[0x52] >> 3) & 1) << 3));
        im.label = label;
    }
    b.efb.push_back(std::move(im));
}

// Called after the frame is drawn and before it is swapped: periodic screenshots, the shots a script
// asked for, and the picture signature a script waits on.
void write_screenshot() {
    static uint64_t presented = 0;
    static const int every = [] {
        const char* v = std::getenv("GP_SHOT_EVERY");
        return v ? std::max(1, std::atoi(v)) : 1;
    }();
    const std::vector<std::string> requested = input::take_shot_requests();
    const bool periodic = presented++ % every == 0 && g_shot_dir && g_shot_max >= 0 && !(g_shot_max > 0 && g_shot_count >= g_shot_max);
    const bool sig = input::wants_signature();
    const bool capture = features::wants_frame();  // a screenshot or a recording of the player's (features.h)
    // GP_FRAME_HASH=1: one `[framehash] <n> <hash>` line per presented frame (FNV-1a of the window's pixels), to tell whether two
    // builds draw the same pictures (the same movie frames, say) without keeping screenshots. Costs a read-back of every frame.
    static const bool log_hash = [] {
        const char* v = std::getenv("GP_FRAME_HASH");
        return v && *v && *v != '0';
    }();
    if (!periodic && requested.empty() && !sig && !capture && !log_hash) {
        input::notify_frame(nullptr);
        return;
    }
    const std::vector<uint8_t> px = read_window_rgb();
    if (log_hash) {
        uint64_t h = 1469598103934665603ull;
        for (uint8_t b : px) h = (h ^ b) * 1099511628211ull;
        std::fprintf(stderr, "[framehash] %llu %016llx\n", (unsigned long long)(presented - 1), (unsigned long long)h);
    }
    if (capture) features::on_frame(px.data(), g_window_w, g_window_h);
    if (sig) {
        const input::FrameSignature s = input::frame_signature(px.data(), g_window_w, g_window_h);
        input::notify_frame(&s);
    } else {
        input::notify_frame(nullptr);
    }
    char path[1024];
    for (const std::string& name : requested) {
        if (!g_shot_dir) {
            std::fprintf(stderr, "[script] shot %s: no screenshot directory (TOS_SCREENSHOT_DIR)\n", name.c_str());
            continue;
        }
        std::snprintf(path, sizeof(path), "%s/%s.ppm", g_shot_dir, name.c_str());
        write_ppm(path, px);
    }
    if (periodic) {
        std::snprintf(path, sizeof(path), "%s/frame_%04d.ppm", g_shot_dir, g_shot_count);
        write_ppm(path, px);
        // GP_SHOT_DEPTH=1: the EFB's depth buffer (24 bits a pixel, bottom row first) next to the picture: frame_NNNN.depth, "D24 w h\n" then
        // w * h little-endian uint32. tools/frames-diff.py compares them (the depth the draws left, before the copy clears it).
        static const bool shot_depth = std::getenv("GP_SHOT_DEPTH") != nullptr && std::atoi(std::getenv("GP_SHOT_DEPTH")) != 0;
        if (shot_depth) {
            std::vector<uint32_t> depth(size_t(kEfbWidth) * kEfbHeight);
            glPixelStorei(GL_PACK_ALIGNMENT, 4);
            read_efb_region(0, 0, kEfbWidth, kEfbHeight, GL_DEPTH_BUFFER_BIT);
            glReadPixels(0, 0, kEfbWidth, kEfbHeight, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, depth.data());
            for (uint32_t& d : depth) d >>= 8;
            std::snprintf(path, sizeof(path), "%s/frame_%04d.depth", g_shot_dir, g_shot_count);
            if (FILE* f = std::fopen(path, "wb")) {
                std::fprintf(f, "D24 %d %d\n", kEfbWidth, kEfbHeight);
                std::fwrite(depth.data(), sizeof(uint32_t), depth.size(), f);
                std::fclose(f);
            }
        }
        ++g_shot_count;
    }
}

}  // namespace

static bool init_window_and_gl(int window_w, int window_h, const char* screenshot_dir, int max_screenshots) {
    // A close request the game has not answered after three seconds (see WindowThread::on_close_unanswered) ends the process from the
    // window thread, between two memory card writes: the card image is rewritten in place and must not be cut in half.
    g_win.on_close_unanswered(std::chrono::seconds(3), [] {
        std::fprintf(stderr, "[gp] the close request was not handled by the game within 3 s: leaving\n");
        card::run_between_writes([] {
            std::fflush(nullptr);
            std::_Exit(0);
        });
    });
    // The window thread initialises SDL's video subsystem, creates the window and keeps pulling its events from now on.
    g_window = g_win.start("tos-recomp", window_w, window_h, SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE, [] {
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
        SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    });
    if (!g_window) {
        std::fprintf(stderr, "[GL] cannot create a window: %s\n", g_win.error().c_str());
        return false;
    }
    g_context = SDL_GL_CreateContext(g_window);
    g_gl_thread = std::this_thread::get_id();
    g_mem.read_guard_hook = &read_guard_hit;
    if (!g_context) {
        std::fprintf(stderr, "[GL] cannot create an OpenGL 3.3 context: %s\n", SDL_GetError());
        return false;
    }
    if (!gl_load_functions()) {
        std::fprintf(stderr, "[GL] the driver does not expose the required OpenGL 3.3 entry points\n");
        return false;
    }
    SDL_GL_SetSwapInterval(0);
    g_have_swap = 0;
    SDL_GetWindowSizeInPixels(g_window, &g_window_w, &g_window_h);
    g_shot_dir = screenshot_dir;
    g_shot_max = max_screenshots;
    diag::set_default_dir(screenshot_dir);
    std::fprintf(stderr, "[GL] %s, %s\n", reinterpret_cast<const char*>(glGetString(GL_RENDERER)),
                 reinterpret_cast<const char*>(glGetString(GL_VERSION)));
    if (SDL_GL_ExtensionSupported("GL_EXT_texture_filter_anisotropic") || SDL_GL_ExtensionSupported("GL_ARB_texture_filter_anisotropic")) {
        { GLint n = 1; glGetIntegerv(0x84FF /* GL_MAX_TEXTURE_MAX_ANISOTROPY */, &n); g_max_anisotropy = float(n); }
        std::fprintf(stderr, "[GL] anisotropic filtering up to x%g\n", g_max_anisotropy);
    }

    glGenFramebuffers(1, &g_fbo);
    glGenTextures(1, &g_color);
    glBindTexture(GL_TEXTURE_2D, g_color);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, kEfbWidth, kEfbHeight, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    // The EFB colour texture is also sampled, by the pass that presents a filtered copy (copy_filter in present).
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenRenderbuffers(1, &g_depth);
    glBindRenderbuffer(GL_RENDERBUFFER, g_depth);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, kEfbWidth, kEfbHeight);
    glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_color, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, g_depth);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        std::fprintf(stderr, "[GL] EFB framebuffer is incomplete\n");
        return false;
    }
    glClearColor(0, 0, 0, 1);
    glClearDepth(1.0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    const GpuMode mode = gpu_mode_from_env(std::getenv("GCRECOMP_GPU_XFORM"), std::getenv("GCRECOMP_GPU_LIGHT"));
    g_gpu_xform_wanted = mode.xform;
    g_gpu_light_wanted = mode.light;
    GLuint vs = compile(GL_VERTEX_SHADER, g_gpu_light_wanted ? kVertexShaderLit : kVertexShader);
    if (!vs && g_gpu_light_wanted) {
        // No GL_ARB_gpu_shader5 (`precise`, fma): the same shader with ordinary arithmetic; the compiler may then fuse the multiplications and
        // additions of the transform (depth values a step or two off, see docs/BENCHMARK.md). The lighting is as exact as before; the transform is
        // left to the CPU unless GCRECOMP_GPU_XFORM=1 was asked for.
        std::string src = kVertexShaderLit;
        auto drop = [&src](const char* what, const char* with) {
            for (size_t at; (at = src.find(what)) != std::string::npos;) src.replace(at, std::strlen(what), with);
        };
        drop("#extension GL_ARB_gpu_shader5 : enable\n", "");
        drop("precise ", "");
        drop("fma(-q, b, a)", "0.0");
        drop("fma(r, 1.0 / b, q)", "q");
        vs = compile(GL_VERTEX_SHADER, src.c_str());
        if (vs) {
            if (g_gpu_xform_wanted && !mode.xform_explicit) {
                g_gpu_xform_wanted = false;
                std::fprintf(stderr, "[GL] no GL_ARB_gpu_shader5: vertices are transformed by the CPU (the shader's depth would be a step or two off); GCRECOMP_GPU_XFORM=1 keeps the shader's transform\n");
            } else if (g_gpu_xform_wanted) {
                std::fprintf(stderr, "[GL] the transform shader without GL_ARB_gpu_shader5 (GCRECOMP_GPU_XFORM=1): depth may be a step or two off the CPU path's\n");
            }
        }
    }
    if (!vs && g_gpu_light_wanted) {
        std::fprintf(stderr, "[GL] the lighting vertex shader did not build: GCRECOMP_GPU_LIGHT and GCRECOMP_GPU_XFORM off\n");
        g_gpu_light_wanted = g_gpu_xform_wanted = false;
        vs = compile(GL_VERTEX_SHADER, kVertexShader);
    }
    const GLuint fs = compile(GL_FRAGMENT_SHADER, kFragmentShader);
    if (!vs || !fs) return false;
    g_program = glCreateProgram();
    glAttachShader(g_program, vs);
    glAttachShader(g_program, fs);
    glLinkProgram(g_program);
    GLint linked = 0;
    glGetProgramiv(g_program, GL_LINK_STATUS, &linked);
    if (!linked) {
        char log[2048];
        glGetProgramInfoLog(g_program, sizeof(log), nullptr, log);
        std::fprintf(stderr, "[GL] link failed:\n%s\n", log);
        return false;
    }
    auto locate = [](GLuint prog, UniformLocations& l) {
        glUseProgram(prog);
        l.nstages = glGetUniformLocation(prog, "u_nstages");
        l.stage = glGetUniformLocation(prog, "u_stage");
        l.swap = glGetUniformLocation(prog, "u_swap");
        l.ind_stage = glGetUniformLocation(prog, "u_ind_stage");
        l.ind_mtx = glGetUniformLocation(prog, "u_ind_mtx");
        l.reg = glGetUniformLocation(prog, "u_reg");
        l.konst = glGetUniformLocation(prog, "u_konst");
        l.alpha_cmp = glGetUniformLocation(prog, "u_alpha_cmp");
        l.fog_f = glGetUniformLocation(prog, "u_fog_f");
        l.fog_i = glGetUniformLocation(prog, "u_fog_i");
        l.fog_color = glGetUniformLocation(prog, "u_fog_color");
        l.const_alpha = glGetUniformLocation(prog, "u_const_alpha");
        if (g_gpu_light_wanted) {
            l.gpu = glGetUniformLocation(prog, "u_gpu_light");
            l.nfactors = glGetUniformLocation(prog, "u_nfactors");
            l.fa = glGetUniformLocation(prog, "u_fa");
            l.lcolor = glGetUniformLocation(prog, "u_lcolor");
            l.cmeta = glGetUniformLocation(prog, "u_cmeta");
            l.cmat = glGetUniformLocation(prog, "u_cmat");
            l.camb = glGetUniformLocation(prog, "u_camb");
            l.clf = glGetUniformLocation(prog, "u_clf");
            glUniform1i(glGetUniformLocation(prog, "u_dtex"), 15);
            glUniform1i(glGetUniformLocation(prog, "u_ptex"), 14);
        }
        for (int m = 0; m < 8; ++m) {
            char name[16];
            std::snprintf(name, sizeof(name), "u_tex%d", m);
            glUniform1i(glGetUniformLocation(prog, name), m);
        }
    };
    locate(g_program, g_locs[0]);
    // The early-fragment-test variant. GP_EARLY_TESTS=0 leaves it out (the depth replay is used then).
    const char* early_env = std::getenv("GP_EARLY_TESTS");
    const char* early_state = "disabled by GP_EARLY_TESTS=0";
    if (!early_env || std::atoi(early_env) != 0) {
        early_state = "not available (the program did not build)";
        std::string src = kFragmentShader;
        const size_t eol = src.find('\n');
        src.insert(eol + 1, "#extension GL_ARB_shader_image_load_store : require\nlayout(early_fragment_tests) in;\n");
        // A compile failure here only means the extension is missing: the log is not an error.
        const GLuint efs = compile(GL_FRAGMENT_SHADER, src.c_str());
        GLuint prog = efs ? glCreateProgram() : 0;
        GLint ok = 0;
        if (prog) {
            glAttachShader(prog, vs);
            glAttachShader(prog, efs);
            glLinkProgram(prog);
            glGetProgramiv(prog, GL_LINK_STATUS, &ok);
        }
        if (ok) {
            g_program_early = prog;
            locate(prog, g_locs[1]);
            early_state = "active";
        } else {
            std::fprintf(stderr, "[GL] early fragment tests are not available: alpha-tested draws that write depth are drawn twice\n");
        }
    }
    g_active = g_program;
    g_loc = g_locs[0];
    glUseProgram(g_active);
    {
        bool ext = false;
        GLint n = 0;
        glGetIntegerv(GL_NUM_EXTENSIONS, &n);
        for (GLint i = 0; i < n && !ext; ++i) {
            const char* e = reinterpret_cast<const char*>(glGetStringi(GL_EXTENSIONS, GLuint(i)));
            ext = e && !std::strcmp(e, "GL_ARB_shader_image_load_store");
        }
        const char* merge_env = std::getenv("GP_DRAW_MERGE");
        std::fprintf(stderr, "[GL] draw batching %s; early fragment tests %s (GL_ARB_shader_image_load_store %s)\n",
                     !merge_env || std::atoi(merge_env) != 0 ? "on" : "off (GP_DRAW_MERGE=0)", early_state, ext ? "listed" : "not listed");
    }

    // The pass that presents an EFB copy through the vertical filter (a plain blit when the filter is the identity).
    {
        const GLuint pvs = compile(GL_VERTEX_SHADER, kPresentVertexShader);
        const GLuint pfs = compile(GL_FRAGMENT_SHADER, kPresentFragmentShader);
        GLint ok = 0;
        if (pvs && pfs) {
            g_present_program = glCreateProgram();
            glAttachShader(g_present_program, pvs);
            glAttachShader(g_present_program, pfs);
            glLinkProgram(g_present_program);
            glGetProgramiv(g_present_program, GL_LINK_STATUS, &ok);
        }
        if (!ok) {
            std::fprintf(stderr, "[GL] the copy filter pass did not build: presented frames are not filtered\n");
            g_present_program = 0;
        } else {
            g_present_loc.rect = glGetUniformLocation(g_present_program, "u_rect");
            g_present_loc.misc = glGetUniformLocation(g_present_program, "u_misc");
            g_present_loc.view = glGetUniformLocation(g_present_program, "u_view");
            g_present_loc.weights = glGetUniformLocation(g_present_program, "u_weights");
            glUseProgram(g_present_program);
            glUniform1i(glGetUniformLocation(g_present_program, "u_efb"), kEfbUnit);
            glUseProgram(g_active);
        }
        glGenVertexArrays(1, &g_present_vao);
    }

    // The pass that keeps an EFB copy as a texture.
    {
        const GLuint cfs = compile(GL_FRAGMENT_SHADER, kCopyFragmentShader);
        const GLuint cvs = compile(GL_VERTEX_SHADER, kPresentVertexShader);
        GLint ok = 0;
        if (cvs && cfs) {
            g_copy_program = glCreateProgram();
            glAttachShader(g_copy_program, cvs);
            glAttachShader(g_copy_program, cfs);
            glLinkProgram(g_copy_program);
            glGetProgramiv(g_copy_program, GL_LINK_STATUS, &ok);
        }
        if (!ok) {
            std::fprintf(stderr, "[GL] the EFB copy pass did not build: copies are read back at once\n");
            g_copy_program = 0;
        } else {
            g_copy_origin_loc = glGetUniformLocation(g_copy_program, "u_origin");
            g_copy_size_loc = glGetUniformLocation(g_copy_program, "u_size");
            g_copy_mode_loc = glGetUniformLocation(g_copy_program, "u_mode");
            g_copy_scale_loc = glGetUniformLocation(g_copy_program, "u_scale");
            glUseProgram(g_copy_program);
            glUniform1i(glGetUniformLocation(g_copy_program, "u_efb"), kEfbUnit);
            glUseProgram(g_active);
            glGenFramebuffers(1, &g_copy_fbo);
        }
    }

    // The scaling and post passes of the present (sharp bilinear, bicubic; anti-aliasing, sharpening): when one does not build, its option does nothing.
    {
        const GLuint vs2 = compile(GL_VERTEX_SHADER, kPresentVertexShader);
        auto build = [&](const char* source) -> GLuint {
            const GLuint fs2 = compile(GL_FRAGMENT_SHADER, source);
            if (!vs2 || !fs2) return 0;
            const GLuint prog = glCreateProgram();
            glAttachShader(prog, vs2);
            glAttachShader(prog, fs2);
            glLinkProgram(prog);
            GLint ok = 0;
            glGetProgramiv(prog, GL_LINK_STATUS, &ok);
            if (!ok) {
                return 0;
            }
            return prog;
        };
        g_scale_program = build(kScaleFragmentShader);
        if (g_scale_program) {
            g_scale_loc.rect = glGetUniformLocation(g_scale_program, "u_rect");
            g_scale_loc.dst = glGetUniformLocation(g_scale_program, "u_dst");
            g_scale_loc.view = glGetUniformLocation(g_scale_program, "u_view");
            g_scale_loc.mode = glGetUniformLocation(g_scale_program, "u_mode");
            glUseProgram(g_scale_program);
            glUniform1i(glGetUniformLocation(g_scale_program, "u_efb"), kEfbUnit);
        } else {
            std::fprintf(stderr, "[GL] the sharp bilinear and bicubic scaling did not build: those options act as smooth\n");
        }
        g_post_program = build(kPostFragmentShader);
        if (g_post_program) {
            g_post_loc.params = glGetUniformLocation(g_post_program, "u_params");
            glUseProgram(g_post_program);
            glUniform1i(glGetUniformLocation(g_post_program, "u_pic"), kEfbUnit);
        } else {
            std::fprintf(stderr, "[GL] the anti-aliasing and sharpening pass did not build: those options do nothing\n");
        }
        glUseProgram(g_active);
    }

    glEnable(0x3000);  // GL_CLIP_DISTANCE0 and 1: every vertex shader writes them (the transformed 2D layers of the widescreen shapes use them)
    glEnable(0x3001);
    glGenVertexArrays(1, &g_vao);
    glGenBuffers(1, &g_vbo);
    glBindVertexArray(g_vao);
    glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
    GLuint ibo = 0;
    glGenBuffers(1, &ibo);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);  // part of the VAO: the index list of a batch
    {
        // Persistent mapped vertex and index rings (MappedRing) when the driver has GL_ARB_buffer_storage.
        const char* env = std::getenv("GCRECOMP_GL_PERSISTENT");
        bool want = (!env || std::atoi(env) != 0) && glBufferStorage != nullptr;
        if (want) {
            bool listed = false;
            GLint n = 0;
            glGetIntegerv(GL_NUM_EXTENSIONS, &n);
            for (GLint i = 0; i < n && !listed; ++i) {
                const char* e = reinterpret_cast<const char*>(glGetStringi(GL_EXTENSIONS, GLuint(i)));
                listed = e && !std::strcmp(e, "GL_ARB_buffer_storage");
            }
            want = listed;
        }
        if (want) {
            constexpr size_t kVertexBytes = kVertexFloats * sizeof(float);
            const bool ok = g_vring.init(GL_ARRAY_BUFFER, kVertexBytes * 29127 * 8, kVertexBytes * 29127) &&
                            g_iring.init(GL_ELEMENT_ARRAY_BUFFER, size_t(8) << 20, size_t(1) << 20);
            if (!ok) {
                // A buffer whose storage was fixed cannot be used the old way: new ones.
                g_vring = MappedRing();
                g_iring = MappedRing();
                glBindVertexArray(g_vao);
                glDeleteBuffers(1, &g_vbo);
                glGenBuffers(1, &g_vbo);
                glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
                glDeleteBuffers(1, &ibo);
                glGenBuffers(1, &ibo);
                glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
            }
        }
        std::fprintf(stderr, "[GL] vertex and index upload: %s\n", g_vring.ok() ? "persistent mapped rings (GL_ARB_buffer_storage)" : "glMapBufferRange per batch");
    }
    // One vertex array per number of texcoord sets in a vertex: the vertex is the clip position, two colours and that many sets
    // (DrawCall::stride); the attributes of the sets that are not there stay disabled, and GL gives them the constant (0, 0, 1) the full
    // vertex held. g_vao_layout[8] is the full vertex (and g_vao).
    // GCRECOMP_GPU_XFORM: the buffer texture the vertex shader reads the constants of the draws from. It needs the persistent rings (the
    // vertices get the index of their constants when they are copied), the early-fragment-test program (an early-Z group needs the
    // vertices' clip boxes), glTexBuffer and batching.
    if (g_gpu_xform_wanted) {
        const char* merge_env = std::getenv("GP_DRAW_MERGE");
        const char* why = nullptr;
        if (!g_vring.ok()) why = "no persistent mapped rings";
        else if (!g_program_early) why = "no early fragment tests";
        else if (!glTexBuffer || !glMemoryBarrier) why = "no glTexBuffer / glMemoryBarrier";
        else if (merge_env && std::atoi(merge_env) == 0) why = "draw batching is off";
        else {
            GLint max_texels = 0;
            glGetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &max_texels);
            if (const char* e = std::getenv("GCRECOMP_GP_XFORM_SLOTS")) {  // a test: few slots, so that the rings wrap often
                const uint32_t n = uint32_t(std::atoi(e)) / 16 * 16;
                if (n >= 32) g_xform_slots = n, g_xform_palette_slots = std::max<uint32_t>(32, n / 8 / 16 * 16);
            }
            if (size_t(max_texels) < size_t(kXformHeaderSlotVec4) * g_xform_slots) why = "the buffer texture is too small";
        }
        if (!why) {
            glGenBuffers(1, &g_dbuf);
            glBindBuffer(GL_TEXTURE_BUFFER, g_dbuf);
            if (!g_dring.init(GL_TEXTURE_BUFFER, kXformHeaderSlotVec4 * 16, g_xform_slots, g_xform_slots / 16)) why = "the constants buffer did not map";
            glGenBuffers(1, &g_pbuf);
            glBindBuffer(GL_TEXTURE_BUFFER, g_pbuf);
            if (!why && !g_pring.init(GL_TEXTURE_BUFFER, kXformPaletteVec4 * 16, g_xform_palette_slots, g_xform_palette_slots / 16)) why = "the palette buffer did not map";
        }
        if (!why) {
            glActiveTexture(GL_TEXTURE15);
            glGenTextures(1, &g_dtex);
            glBindTexture(GL_TEXTURE_BUFFER, g_dtex);
            glTexBuffer(GL_TEXTURE_BUFFER, GL_RGBA32F, g_dbuf);
            glActiveTexture(GL_TEXTURE14);
            glGenTextures(1, &g_ptex);
            glBindTexture(GL_TEXTURE_BUFFER, g_ptex);
            glTexBuffer(GL_TEXTURE_BUFFER, GL_RGBA32F, g_pbuf);
            glActiveTexture(GL_TEXTURE0);
            std::fprintf(stderr, "[GL] vertices transformed by the vertex shader (default; GCRECOMP_GPU_XFORM=0 turns it off)\n");
        } else {
            std::fprintf(stderr, "[GL] GCRECOMP_GPU_XFORM off: %s\n", why);
            g_gpu_xform_wanted = false;
        }
    }
    g_vao_layout[8] = g_vao;
    for (int idx = 0; idx < (g_gpu_xform_wanted ? 54 : g_gpu_light_wanted ? 18 : 9); ++idx) {
        const int nt = idx % 9;
        const bool gpu = idx >= 9 && idx < 18;  // with the view position and the normal after the colours (GCRECOMP_GPU_LIGHT)
        const bool xf = idx >= 18;              // decoded positions and attributes (GCRECOMP_GPU_XFORM)
        if (idx != 8) {
            glGenVertexArrays(1, &g_vao_layout[idx]);
            glBindVertexArray(g_vao_layout[idx]);
            glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
        } else {
            glBindVertexArray(g_vao_layout[idx]);
        }
        if (xf) {
            const bool has_pm = idx >= 36;
            const int rest = idx - 18 - (has_pm ? 18 : 0);
            const bool has_nrm = rest >= 9;
            const int ns = rest - (has_nrm ? 9 : 0);
            const int head = 6 + (has_nrm ? 3 : 0);
            const GLsizei xstride = GLsizei((head + 2 * ns + (has_pm ? 1 : 0)) * sizeof(float));
            glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, xstride, (void*)0);
            glVertexAttribIPointer(14, 4, GL_UNSIGNED_BYTE, xstride, (void*)(4 * sizeof(float)));
            glVertexAttribIPointer(15, 4, GL_UNSIGNED_BYTE, xstride, (void*)(5 * sizeof(float)));
            glEnableVertexAttribArray(0);
            glEnableVertexAttribArray(14);
            glEnableVertexAttribArray(15);
            for (int i = 0; i < ns; ++i) {
                glVertexAttribPointer(3 + i, 2, GL_FLOAT, GL_FALSE, xstride, (void*)((head + 2 * i) * sizeof(float)));
                glEnableVertexAttribArray(3 + i);
            }
            if (has_nrm) {
                glVertexAttribPointer(12, 3, GL_FLOAT, GL_FALSE, xstride, (void*)(6 * sizeof(float)));
                glEnableVertexAttribArray(12);
            }
            if (has_pm) {
                glVertexAttribPointer(13, 1, GL_FLOAT, GL_FALSE, xstride, (void*)((head + 2 * ns) * sizeof(float)));
                glEnableVertexAttribArray(13);
            }
            continue;
        }
        const int head = kVertexHeadFloats + (gpu ? 6 : 0);
        const GLsizei stride = GLsizei((head + 3 * nt) * sizeof(float));
        glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, stride, (void*)0);
        glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, stride, (void*)(4 * sizeof(float)));
        glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, stride, (void*)(8 * sizeof(float)));
        for (int i = 0; i < nt; ++i) glVertexAttribPointer(3 + i, 3, GL_FLOAT, GL_FALSE, stride, (void*)((head + 3 * i) * sizeof(float)));
        for (int i = 0; i < 3 + nt; ++i) glEnableVertexAttribArray(i);
        if (gpu) {
            glVertexAttribPointer(11, 3, GL_FLOAT, GL_FALSE, stride, (void*)(12 * sizeof(float)));
            glVertexAttribPointer(12, 3, GL_FLOAT, GL_FALSE, stride, (void*)(15 * sizeof(float)));
            glEnableVertexAttribArray(11);
            glEnableVertexAttribArray(12);
        }
    }
    for (int i = 0; i < 8; ++i) glVertexAttrib3f(3 + i, 0.0f, 0.0f, 1.0f);  // what a disabled texcoord attribute reads
    glBindVertexArray(g_vao_layout[8]);
    g_layout = 8;
    {
        const char* env = std::getenv("GCRECOMP_GP_COMPACT");
        gcrecomp::gp::g_compact_vertices = !env || std::atoi(env) != 0;
        gcrecomp::gp::g_gpu_light = g_gpu_light_wanted;
        gcrecomp::gp::g_gpu_xform = g_gpu_xform_wanted;
        if (g_gpu_light_wanted) std::fprintf(stderr, "[GL] lit vertices: lit by the vertex shader (default; GCRECOMP_GPU_LIGHT=0 turns lighting and transform off: the CPU path)\n");
        std::fprintf(stderr, "[GL] vertices: %s\n", gcrecomp::gp::g_compact_vertices ? "compact (the texcoord sets the draw uses)" : "full (8 texcoord sets, GCRECOMP_GP_COMPACT=0)");
    }

    const uint8_t white[4] = {255, 255, 255, 255};
    glGenTextures(1, &g_white);
    glBindTexture(GL_TEXTURE_2D, g_white);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
    return true;
}

bool init(int window_w, int window_h, const char* screenshot_dir, int max_screenshots) {
    if (init_window_and_gl(window_w, window_h, screenshot_dir, max_screenshots)) return true;
    // A renderer that did not come up is never shut down (gp::init reports no graphics): give back the window thread and the context.
    if (g_context) SDL_GL_DestroyContext(g_context);
    g_context = nullptr;
    g_window = nullptr;
    g_win.stop();
    return false;
}

void flush_copies_overlapping(uint32_t addr, uint32_t len) { flush_overlapping(addr, len); }

bool copy_destination(const State& s, uint32_t cmd, uint32_t* addr, uint32_t* bytes) {
    EfbCopyParams p = make_efb_copy_params(cmd, s.bp[0x49], s.bp[0x4A], s.bp[0x4D], s.bp[0x4E], (s.bp[0x43] & 7) == 3);
    p.w = std::min(p.w, kEfbWidth - p.x);
    p.h = std::min(p.h, kEfbHeight - p.y);
    if (p.w <= 0 || p.h <= 0) return false;
    *addr = (s.bp[0x4B] & 0xFFFFFF) << 5;
    *bytes = uint32_t(efb_copy_extent(p));
    return uint64_t(*addr) + *bytes <= g_mem.ram_size;
}

void flush_copies() {
    // A sync point: write the copies the GPU has finished, and any that is two frames old. The others stay pending: a read of their
    // bytes by the CPU is caught by the read guard (Memory::read_guard_hook) and writes them then.
    for (size_t i = 0; i < g_pending.size();) {
        const GLenum r = g_presented - g_pending[i].frame >= 2 ? GL_ALREADY_SIGNALED : glClientWaitSync(g_pending[i].fence, 0, 0);
        if (r == GL_ALREADY_SIGNALED || r == GL_CONDITION_SATISFIED) flush_pending_at(i);
        else ++i;
    }
}

void shutdown() {
    flush_batch();
    flush_all_copies();
    g_mem.read_guard_hook = nullptr;
    g_mem.guard_count = 0;
    print_feature_use();
    features::stop();
    overlay_glue::stop();
    if (g_context) SDL_GL_DestroyContext(g_context);
    g_context = nullptr;
    g_window = nullptr;
    g_win.stop();  // destroys the window and shuts SDL down on the thread that made them
}

namespace {

// ---- Draw batching --------------------------------------------------------------------------------------------------
// The vertices are transformed on the CPU, so consecutive draws that share all GL state (State::gen unchanged, the same
// textures bound: nothing below is called in between that changes GL state without flush_batch()) can be one GL draw: their
// vertices are collected and drawn through an index list. A strip or fan becomes the triangles GL would make of it, a quad
// two triangles (0 1 2) (0 2 3). Nothing here reorders anything: the triangles are drawn in the order they came.
// The vertices of a batch: floats in one block that grows by doubling and is never zero-filled (the parser writes the
// vertices of a draw straight into its tail, see vertex_storage()).
struct VertexBuffer {
    std::unique_ptr<float[]> block;
    size_t used = 0, capacity = 0;  // floats
    float* data() { return block.get(); }
    float* tail() { return block.get() + used; }
    size_t size() const { return used; }
    void clear() { used = 0; }
    // Room for `floats` more after the used part, kept as they are.
    void reserve_more(size_t floats) {
        if (used + floats <= capacity) return;
        size_t cap = capacity ? capacity : size_t(1) << 16;
        while (cap < used + floats) cap *= 2;
        std::unique_ptr<float[]> grown(new float[cap]);
        if (used) std::memcpy(grown.get(), block.get(), used * sizeof(float));
        block = std::move(grown);
        capacity = cap;
    }
    bool holds(const float* p) const { return block && p >= block.get() && p < block.get() + capacity; }
};
struct Batch {
    bool open = false;
    uint32_t ndraws = 0;   // draws collected
    bool early_z = false;  // each draw needs the depth replay (below): the group must be pixel-disjoint
    std::vector<std::array<float, 4>> boxes;  // clip-space boxes of the draws of an early-Z group
    VertexBuffer verts;
    std::vector<uint32_t> idx;
    // With a GL thread behind the parser's queue the draws' vertices are drawn from the queue's records (DrawCall::retain): the
    // batch lists them and the queue is told to keep them until the batch is drawn; `verts` is then only a gathering area.
    std::vector<std::pair<const float*, uint32_t>> segs;  // vertices, count
    bool retained = false;
    size_t floats = 0;  // floats of all the draws collected
    uint32_t stride = kVertexFloats;  // floats a vertex of the batch has (all draws of a batch have the same layout)
    int layout = 8;                   // ... and the same vertex array (DrawCall::layout(): lit by the shader or not, transformed or not)
    uint32_t xheaders = 0;  // headers written for the draws of the batch (it is drawn before the rings could lap)
} g_batch;
size_t g_ring_used = 0;
bool g_in_draw = false;
bool g_draw_sampled = false;  // this draw is one of those the per-draw timers measure

void bind_layout(int layout) {
    if (g_layout == layout) return;
    glBindVertexArray(g_vao_layout[layout]);
    g_layout = layout;
}

// ---- Lighting on the GPU (GCRECOMP_GPU_LIGHT) -------------------------------------------------------------------------------------
LightingUniforms g_lighting;     // the lighting state of the draws that follow (set_lighting)
bool g_light_uploaded[2] = {};   // per program (g_program, g_program_early): g_lighting is in its uniforms
int g_gpu_uniform[2] = {-1, -1}; // u_gpu_light as last set, per program
int active_program_index() { return g_active == g_program ? 0 : 1; }

// Before a draw call whose vertices are lit by the shader (or are not): the program's uniforms say so and hold the lighting state.
void prepare_gpu_light(int layout) {
    if (!g_gpu_light_wanted) return;
    const int mode = layout >= 18 ? 2 : layout >= 9 ? 1 : 0;
    const bool gpu = mode != 0;
    const int pi = active_program_index();
    if (g_gpu_uniform[pi] != mode) {
        glUniform1i(g_loc.gpu, mode);
        g_gpu_uniform[pi] = mode;
    }
    if (gpu && !g_light_uploaded[pi]) {
        const LightingUniforms& u = g_lighting;
        glUniform1i(g_loc.nfactors, u.nfactors);
        if (u.nfactors > 0) glUniform4fv(g_loc.fa, u.nfactors * 4, &u.fa[0][0]);
        glUniform4fv(g_loc.lcolor, 8, &u.lcolor[0][0]);
        glUniform4iv(g_loc.cmeta, 4, &u.cmeta[0][0]);
        glUniform4fv(g_loc.cmat, 4, &u.cmat[0][0]);
        glUniform4fv(g_loc.camb, 4, &u.camb[0][0]);
        glUniform4iv(g_loc.clf, 32, &u.clf[0][0]);
        g_light_uploaded[pi] = true;
    }
}

// What a batch drew is done with: forget its vertices, and let the queue have the records back.
static void batch_forget() {
    g_batch.verts.clear();
    g_batch.segs.clear();
    g_batch.xheaders = 0;
    g_batch.floats = 0;
    if (g_batch.retained) {
        g_batch.retained = false;
        gcrecomp::gp::queue::release();
    }
}

// The vertices of the batch in one block (a retained batch gathers them).
static const float* batch_contiguous() {
    if (!g_batch.retained) return g_batch.verts.data();
    g_batch.verts.clear();
    g_batch.verts.reserve_more(g_batch.floats);
    for (const auto& seg : g_batch.segs) {
        std::memcpy(g_batch.verts.tail(), seg.first, size_t(seg.second) * g_batch.stride * sizeof(float));
        g_batch.verts.used += size_t(seg.second) * g_batch.stride;
    }
    return g_batch.verts.data();
}

void flush_batch(int why) {
    if (!g_batch.open) return;
    g_batch.open = false;
    if (g_batch.idx.empty()) {
        batch_forget();
        g_batch.ndraws = 0;
        return;
    }
    bench::ScopedNs flush_timer(g_render_stats.flush_ns);
    ++g_render_stats.batches;
    ++g_render_stats.flush_why[why];
    static uint64_t nested_ns = 0;  // renderer::draw's own timer already counts a flush it makes
    bench::ScopedNs timer(g_in_draw ? nested_ns : g_render_stats.draw_ns);
    const size_t kVertexBytes = size_t(g_batch.stride) * sizeof(float);
    const size_t kRingBytes = (16u << 20) / kVertexBytes * kVertexBytes;
    const size_t bytes = g_batch.floats * sizeof(float);
    bind_layout(g_batch.layout);
    prepare_gpu_light(g_batch.layout);
    GLint first = 0;
    size_t vring_off = 0, iring_off = 0;
    const size_t idx_bytes = g_batch.idx.size() * sizeof(uint32_t);
    if (g_vring.ok()) {
        vring_off = g_vring.alloc(bytes, kVertexBytes);
        if (g_batch.retained) {
            uint8_t* out = g_vring.ptr + vring_off;
            for (const auto& seg : g_batch.segs) {  // the queue's vertices go to the GL buffer: the one copy
                const size_t n = size_t(seg.second) * g_batch.stride * sizeof(float);
                std::memcpy(out, seg.first, n);
                out += n;
            }
        } else {
            std::memcpy(g_vring.ptr + vring_off, g_batch.verts.data(), bytes);
        }
        first = GLint(vring_off / kVertexBytes);
        iring_off = g_iring.alloc(idx_bytes, sizeof(uint32_t));
        std::memcpy(g_iring.ptr + iring_off, g_batch.idx.data(), idx_bytes);
    } else if (bytes > kRingBytes) {
        glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(bytes), batch_contiguous(), GL_STREAM_DRAW);
        g_ring_valid = false;
    } else {
        if (g_ring_used % kVertexBytes) g_ring_used += kVertexBytes - g_ring_used % kVertexBytes;  // a whole number of this layout's vertices in
        if (!g_ring_valid || g_ring_used + bytes > kRingBytes) {
            glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(kRingBytes), nullptr, GL_STREAM_DRAW);
            g_ring_valid = true;
            g_ring_used = 0;
        }
        // Unsynchronized: the range written is never one a queued draw still reads (the ring only moves forward).
        void* dst = glMapBufferRange(GL_ARRAY_BUFFER, GLsizeiptr(g_ring_used), GLsizeiptr(bytes),
                                     GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_RANGE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
        if (dst && g_batch.retained) {
            uint8_t* out = static_cast<uint8_t*>(dst);
            for (const auto& seg : g_batch.segs) {  // the queue's vertices go to the GL buffer: the one copy
                const size_t n = size_t(seg.second) * g_batch.stride * sizeof(float);
                std::memcpy(out, seg.first, n);
                out += n;
            }
            glUnmapBuffer(GL_ARRAY_BUFFER);
        } else if (dst) {
            std::memcpy(dst, g_batch.verts.data(), bytes);
            glUnmapBuffer(GL_ARRAY_BUFFER);
        } else {
            glBufferSubData(GL_ARRAY_BUFFER, GLsizeiptr(g_ring_used), GLsizeiptr(bytes), batch_contiguous());
        }
        first = GLint(g_ring_used / kVertexBytes);
        g_ring_used += bytes;
    }
    if (!g_vring.ok()) glBufferData(GL_ELEMENT_ARRAY_BUFFER, GLsizeiptr(idx_bytes), g_batch.idx.data(), GL_STREAM_DRAW);
    const void* const index_at = reinterpret_cast<const void*>(iring_off);  // a byte offset into the element buffer
    if (g_xform_written || g_batch.layout >= 18) {
        // The constants and the vertices were written by the CPU into mapped memory that earlier draws of this command stream read: a texture or
        // vertex cache that kept a line they share with this batch's data (Intel's do not snoop the CPU's writes) would hand out the old bytes.
        glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT | GL_VERTEX_ATTRIB_ARRAY_BARRIER_BIT | GL_ELEMENT_ARRAY_BARRIER_BIT | GL_CLIENT_MAPPED_BUFFER_BARRIER_BIT);
        g_xform_written = false;
    }
    glDrawElementsBaseVertex(GL_TRIANGLES, GLsizei(g_batch.idx.size()), GL_UNSIGNED_INT, index_at, first);
    ++g_render_stats.gl_draws;
    if (g_batch.early_z) {
        // Z compare before texturing: pixels the alpha test rejected still update depth. Replay the group without colour and
        // without the alpha test; pixels that passed already wrote their depth and fail the depth test against themselves, the
        // rejected ones write it now. The draws of the group touch no common pixel (batch_add), so replaying them together
        // is replaying each after its own draw. The colour mask and the alpha test uniform are put back.
        ++g_use.early_z_passes;
        g_render_stats.draws_replayed += g_batch.ndraws;
        const int mask = g_sh.color_mask;
        const uint32_t cmp0 = g_sh.alpha_cmp.w[0], cmp1 = g_sh.alpha_cmp.w[1];
        glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
        glUniform2ui(g_loc.alpha_cmp, 7u | (7u << 3), 0u);
        glDrawElementsBaseVertex(GL_TRIANGLES, GLsizei(g_batch.idx.size()), GL_UNSIGNED_INT, index_at, first);
        if (mask >= 0) glColorMask((mask & 7) != 0, (mask & 7) != 0, (mask & 7) != 0, (mask & 8) != 0);
        else g_applied_gen = ~0u;
        glUniform2ui(g_loc.alpha_cmp, cmp0, cmp1);
        if (!g_sh.alpha_cmp.valid) g_applied_gen = ~0u;
    }
    if (g_vring.ok()) {
        g_vring.issued(vring_off, bytes);
        g_iring.issued(iring_off, idx_bytes);
        if (g_dring.ok()) g_dring.issued(), g_pring.issued();
    }
    batch_forget();
    g_batch.idx.clear();
    g_batch.boxes.clear();
    g_batch.ndraws = 0;
}

void batch_add(const DrawCall& call, const State& s) {
    bench::ScopedNs add_timer(g_render_stats.add_ns, g_draw_sampled);
    ++g_render_stats.draws_batched;
    VertexBuffer& verts = g_batch.verts;
    std::vector<uint32_t>& idx = g_batch.idx;
    const int layout = call.layout();
    if (g_batch.open && g_batch.floats && g_batch.layout != layout) flush_batch(kWhySize);  // another vertex layout
    if (!g_batch.floats) {
        g_batch.stride = call.stride;
        g_batch.layout = layout;
    }
    if (g_batch.open && (g_batch.floats * sizeof(float) > (8u << 20) || g_batch.xheaders > 2000 || (g_batch.early_z && g_batch.boxes.size() >= 64) ||
                         (g_batch.floats && g_batch.retained != call.retain)))
        flush_batch(kWhySize);
    const bool early_z = needs_replay(s);
    if (g_batch.open && g_batch.ndraws && g_batch.early_z != early_z) flush_batch(kWhyState);  // the replay is of the whole batch
    if (early_z) {
        // The box of the draw in clip space (a vertex at or behind the eye plane: the whole screen), a little widened.
        float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
        for (uint32_t v = 0; v < call.vertex_count; ++v) {
            const float* f = call.vertices + size_t(v) * call.stride;
            if (!(f[3] > 0.0f)) {
                x0 = y0 = -1e30f;
                x1 = y1 = 1e30f;
                break;
            }
            const float nx = f[0] / f[3], ny = f[1] / f[3];
            x0 = std::min(x0, nx); x1 = std::max(x1, nx); y0 = std::min(y0, ny); y1 = std::max(y1, ny);
        }
        x0 -= 0.01f; y0 -= 0.01f; x1 += 0.01f; y1 += 0.01f;
        if (g_batch.open)
            for (const auto& b : g_batch.boxes)
                if (!(x1 < b[0] || x0 > b[2] || y1 < b[1] || y0 > b[3])) {
                    flush_batch(kWhyOverlap);  // pixels in common: the replay of the first must come before the second's draw
                    break;
                }
        if (!g_batch.open) {
            g_batch.open = true;
        }
        g_batch.boxes.push_back({x0, y0, x1, y1});
    }
    if (!g_batch.open) {
        g_batch.open = true;
    }
    g_batch.early_z = early_z;
    ++g_batch.ndraws;
    const uint32_t base = uint32_t(g_batch.floats / g_batch.stride), n = call.vertex_count;
    {
        const size_t floats = size_t(n) * call.stride;
        if (call.retain) {
            // The vertices stay in the queue's record until the batch is drawn.
            gcrecomp::gp::queue::retain_current();
            g_batch.retained = true;
            g_batch.segs.emplace_back(call.vertices, n);
        } else {
            // The parser decoded the vertices into the tail of the batch (vertex_storage()). Where the tail is now is another place
            // when the batch was drawn since (a state change, an overlap): move them down to where the batch starts again.
            if (call.vertices != verts.tail()) {
                if (verts.holds(call.vertices)) {
                    std::memmove(verts.tail(), call.vertices, floats * sizeof(float));  // room was made for it by vertex_storage()
                } else {
                    verts.reserve_more(floats);
                    std::memcpy(verts.tail(), call.vertices, floats * sizeof(float));
                }
            }
            verts.used += floats;
        }
        if (call.xform) {
            if (call.xsent) {
                g_dring.write(call.hserial, call.xdata, call.xsent);
                ++g_batch.xheaders;
            }
            if (call.new_palette) g_pring.write(call.pserial, call.xdata + size_t(call.xsent) * 4, kXformPaletteVec4);
            if (call.xsent || call.new_palette) g_xform_written = true;
        }
        g_batch.floats += floats;
    }
    // The triangle list of the draw, written straight into the index array (no push_back per index).
    const size_t old_size = idx.size();
    switch (call.primitive) {
        case kTriangles: {
            idx.resize(old_size + size_t(n / 3) * 3);
            uint32_t* o = idx.data() + old_size;
            for (uint32_t i = 0; i + 2 < n; i += 3, o += 3) {
                o[0] = base + i;
                o[1] = base + i + 1;
                o[2] = base + i + 2;
            }
            break;
        }
        case kQuads: {
            idx.resize(old_size + size_t(n / 4) * 6);
            uint32_t* o = idx.data() + old_size;
            for (uint32_t q = 0; q + 3 < n; q += 4, o += 6) {
                const uint32_t b = base + q;
                o[0] = b, o[1] = b + 1, o[2] = b + 2, o[3] = b, o[4] = b + 2, o[5] = b + 3;
            }
            break;
        }
        case kTriangleStrip: {
            idx.resize(old_size + (n >= 2 ? size_t(n - 2) * 3 : 0));
            uint32_t* o = idx.data() + old_size;
            for (uint32_t i = 0; i + 2 < n; ++i, o += 3) {
                // GL's own decomposition: every odd triangle swaps its first two vertices to keep the winding.
                o[0] = base + i + (i & 1);
                o[1] = base + i + 1 - (i & 1);
                o[2] = base + i + 2;
            }
            break;
        }
        default: {  // kTriangleFan
            idx.resize(old_size + (n >= 2 ? size_t(n - 2) * 3 : 0));
            uint32_t* o = idx.data() + old_size;
            for (uint32_t i = 0; i + 2 < n; ++i, o += 3) {
                o[0] = base;
                o[1] = base + i + 1;
                o[2] = base + i + 2;
            }
            break;
        }
    }
}

}  // namespace

// One draw at once, as GL's own primitive: lines, points, and the draws whose state needs a depth replay after each draw.
static void draw_direct(const DrawCall& call, const State& s) {
    const float* data = call.vertices;
    GLenum mode = GL_TRIANGLES;
    uint32_t count = call.vertex_count;
    const bool quads = call.primitive == kQuads;
    switch (call.primitive) {
        case kQuads: count = count / 4 * 6; break;  // two triangles per quad, written straight into the buffer below
        case kTriangles: mode = GL_TRIANGLES; break;
        case kTriangleStrip: mode = GL_TRIANGLE_STRIP; break;
        case kTriangleFan: mode = GL_TRIANGLE_FAN; break;
        case kLines: mode = GL_LINES; break;
        case kLineStrip: mode = GL_LINE_STRIP; break;
        case kPoints: mode = GL_POINTS; break;
        default: return;
    }
    if (count == 0) return;
    // Vertices go to the next free part of one big buffer (glBufferData per draw allocated a new buffer each time);
    // when it is full the buffer is orphaned and filling starts over.
    const size_t kVertexBytes = size_t(call.stride) * sizeof(float);
    const size_t kRingBytes = (16u << 20) / kVertexBytes * kVertexBytes;  // a whole number of vertices
    bind_layout(call.layout());
    prepare_gpu_light(call.layout());
    size_t& ring_used = g_ring_used;
    static std::vector<uint8_t> oversized;  // only for a draw larger than the ring
    const size_t bytes = size_t(count) * kVertexBytes;
    // Copies the vertices to `dst`; quads become the triangles (0 1 2) (0 2 3), one vertex copy each.
    auto fill = [&](uint8_t* dst) {
        if (!quads) {
            std::memcpy(dst, data, bytes);
            return;
        }
        static const int order[6] = {0, 1, 2, 0, 2, 3};
        for (uint32_t q = 0; q + 3 < call.vertex_count; q += 4)
            for (int k : order) {
                std::memcpy(dst, data + size_t(q + k) * call.stride, kVertexBytes);
                dst += kVertexBytes;
            }
    };
    GLint first = 0;
    size_t vring_off = 0;
    if (g_vring.ok()) {
        vring_off = g_vring.alloc(bytes, kVertexBytes);
        fill(g_vring.ptr + vring_off);
        first = GLint(vring_off / kVertexBytes);
    } else if (bytes > kRingBytes) {
        oversized.resize(bytes);
        fill(oversized.data());
        glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(bytes), oversized.data(), GL_STREAM_DRAW);
        g_ring_valid = false;
    } else {
        if (ring_used % kVertexBytes) ring_used += kVertexBytes - ring_used % kVertexBytes;
        if (!g_ring_valid || ring_used + bytes > kRingBytes) {
            glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(kRingBytes), nullptr, GL_STREAM_DRAW);
            g_ring_valid = true;
            ring_used = 0;
        }
        // Unsynchronized: the range written is never one a queued draw still reads (the ring only moves forward).
        void* dst = glMapBufferRange(GL_ARRAY_BUFFER, GLsizeiptr(ring_used), GLsizeiptr(bytes),
                                     GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_RANGE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
        if (dst) {
            fill(static_cast<uint8_t*>(dst));
            glUnmapBuffer(GL_ARRAY_BUFFER);
        } else {
            oversized.resize(bytes);
            fill(oversized.data());
            glBufferSubData(GL_ARRAY_BUFFER, GLsizeiptr(ring_used), GLsizeiptr(bytes), oversized.data());
        }
        first = GLint(ring_used / kVertexBytes);
        ring_used += bytes;
    }
    static const bool xhist = std::getenv("GP_XHIST") != nullptr;
    if (xhist) {
        static float minx = 1e9f, maxx = -1e9f, miny = 1e9f, maxy = -1e9f;
        static int frame_draws = 0;
        for (uint32_t v = 0; v < call.vertex_count; ++v) {
            const float w = data[size_t(v) * call.stride + 3];
            const float cx = data[size_t(v) * call.stride] / w, cy = data[size_t(v) * call.stride + 1] / w;
            minx = std::min(minx, cx); maxx = std::max(maxx, cx); miny = std::min(miny, cy); maxy = std::max(maxy, cy);
        }
        ++frame_draws;
        if (frame_draws == 60) {
            std::fprintf(stderr, "[GL] clip bbox over 60 draws: x %g..%g y %g..%g\n", minx, maxx, miny, maxy);
            frame_draws = 0; minx = miny = 1e9f; maxx = maxy = -1e9f;
        }
    }
    glDrawArrays(mode, first, GLsizei(count));
    if (needs_replay(s)) {
        // Z compare before texturing: pixels the alpha test rejected still update depth. Replay the
        // draw without color and without the alpha test; pixels that passed already wrote their depth
        // and fail the depth test against themselves, the rejected ones write it now. apply_state
        // restores the color mask and the alpha test uniform for the next draw.
        ++g_use.early_z_passes;
        ++g_render_stats.draws_replayed;
        // The state this draw ran with, put back after the replay (a full translation of the state for every such draw was 3% of a boss frame).
        const int mask = g_sh.color_mask;
        const uint32_t cmp0 = g_sh.alpha_cmp.w[0], cmp1 = g_sh.alpha_cmp.w[1];
        glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
        glUniform2ui(g_loc.alpha_cmp, 7u | (7u << 3), 0u);
        glDrawArrays(mode, first, GLsizei(count));
        if (mask >= 0) glColorMask((mask & 7) != 0, (mask & 7) != 0, (mask & 7) != 0, (mask & 8) != 0);
        else g_applied_gen = ~0u;
        glUniform2ui(g_loc.alpha_cmp, cmp0, cmp1);
        if (!g_sh.alpha_cmp.valid) g_applied_gen = ~0u;
    }
    if (g_vring.ok()) g_vring.issued(vring_off, bytes);
}

void set_lighting(const LightingSetup& setup) {
    if (!g_gpu_light_wanted) return;
    static LightingUniforms next;
    pack_lighting(setup, next);
    // The same lighting again (the parser sends it when the registers were written, which often repeats the values): nothing to do. Only
    // the part pack_lighting() fills is compared (the rest is zero in both).
    if (std::memcmp(&next, &g_lighting, sizeof next) == 0) return;
    if (g_batch.open && g_batch.layout >= 9) flush_batch(kWhyState);  // its draws were made with the lighting it holds
    g_lighting = next;
    g_light_uploaded[0] = g_light_uploaded[1] = false;
}

float* vertex_storage(Primitive primitive, uint32_t count, uint32_t stride, int layout) {
    static const bool merge = std::getenv("GP_DRAW_MERGE") == nullptr || std::atoi(std::getenv("GP_DRAW_MERGE")) != 0;
    if (merge && (primitive == kQuads || primitive == kTriangles || primitive == kTriangleStrip || primitive == kTriangleFan)) {
        // The vertices are decoded into the tail of the batch: a draw with another layout starts a new batch (drawn now, with the
        // state its draws were made under: nothing has changed since).
        if (g_batch.open && g_batch.floats && g_batch.layout != layout) flush_batch(kWhySize);
        g_batch.verts.reserve_more(size_t(count) * stride);
        return g_batch.verts.tail();
    }
    static std::vector<float> scratch;  // drawn at once: lines, points, batching off
    if (scratch.size() < size_t(count) * stride) scratch.resize(size_t(count) * stride);
    return scratch.data();
}

void draw(const DrawCall& call, const State& s) {
    g_cur_narrow = call.narrow;
    // GP_SKIP_DRAW=1: the draws are parsed and decoded but not given to GL (isolates the cost of the renderer and the GPU).
    static const bool skip_draw = std::getenv("GP_SKIP_DRAW") != nullptr;
    if (skip_draw) return;
    if ((bench::g_timing || g_gpu_stats.load(std::memory_order_relaxed)) && !g_frame_gl_first_ns) {
        g_frame_gl_first_ns = bench::now_ns();
        g_gpu_timer.begin();
    }
    // The per-draw timers (draw, apply, add) time one draw in eight and count it eight times: eight clock reads a draw were a tenth of the
    // GL thread's cycles. (The flush timers, one per batch, are exact.)
    static uint32_t sample_counter = 0;
    g_draw_sampled = (++sample_counter & (bench::ScopedNs::kSample - 1)) == 0;
    bench::ScopedNs timer(g_render_stats.draw_ns, g_draw_sampled);
    struct InDraw {
        InDraw() { g_in_draw = true; }
        ~InDraw() { g_in_draw = false; }
    } in_draw;
    static uint64_t calls = 0;
    ++calls;
    static const bool gp_trace = std::getenv("GP_TRACE") != nullptr;
    if ((calls == 1 || calls == 5000 || calls == 30000 || calls == 100000) && gp_trace) {
        std::fprintf(stderr, "[GL] ---- draw #%llu\n", (unsigned long long)calls);
        const int nst = int(((s.bp[0x00] >> 10) & 0xF) + 1);
        std::fprintf(stderr, "[GL] draw prim=%u n=%u genmode=%06X ntev=%d zmode=%02X blend=%04X acmp=%06X\n", unsigned(call.primitive),
                     call.vertex_count, s.bp[0], nst, s.bp[0x40], s.bp[0x41], s.bp[0xF3]);
        std::fprintf(stderr, "[GL]   viewport wd=%g ht=%g xo=%g yo=%g zr=%g far=%g proj=%g %g %g %g %g %g ortho=%u\n",
                     s.xf_float(0x101A), s.xf_float(0x101B), s.xf_float(0x101D), s.xf_float(0x101E), s.xf_float(0x101C),
                     s.xf_float(0x101F), s.xf_float(0x1020), s.xf_float(0x1021), s.xf_float(0x1022), s.xf_float(0x1023),
                     s.xf_float(0x1024), s.xf_float(0x1025), s.xf[0x1026]);
        for (int i = 0; i < nst && i < 4; ++i)
            std::fprintf(stderr, "[GL]   stage %d: color=%06X alpha=%06X tref=%06X ksel=%06X\n", i, s.bp[0xC0 + 2 * i], s.bp[0xC1 + 2 * i],
                         s.bp[0x28 + i / 2], s.bp[0xF6 + i / 2]);
        for (uint32_t v = 0; v < call.vertex_count && v < 4; ++v) {
            const float* f = call.vertices + size_t(v) * call.stride;
            std::fprintf(stderr, "[GL]   v%u clip=(%g %g %g %g) c0=(%g %g %g %g) uv0=(%g %g %g)\n", v, f[0], f[1], f[2], f[3], f[4], f[5],
                         f[6], f[7], call.ntex() ? f[12] : 0.0f, call.ntex() ? f[13] : 0.0f, call.ntex() ? f[14] : 1.0f);
        }
        std::fprintf(stderr, "[GL]   tex0 img0=%06X img3=%06X mode0=%06X\n", s.bp[0x88], s.bp[0x94], s.bp[0x80]);
    }
    if (const uint32_t unsupported = indirect_unsupported(s.bp)) {
        // Bump alpha and the S / T-type matrices of the indirect stages are not implemented: say which games need them, once.
        ++g_indirect_draws;
        static bool said = false;
        if (!said) {
            said = true;
            std::fprintf(stderr, "[GL] indirect texturing with %s used (draw #%llu): not implemented, that part is ignored\n",
                         unsupported == 1 ? "bump alpha" : unsupported == 2 ? "an S/T-type matrix" : "bump alpha and an S/T-type matrix", (unsigned long long)calls);
        }
    }
    if (!g_efb_bound) {
        glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
        g_efb_bound = true;
    }
    {
        static uint32_t last_gen = ~0u;
        if (s.gen == last_gen) ++g_render_stats.draws_same_state;
        last_gen = s.gen;
    }
    // The queued draws stay queued while the registers change but GL does not: every GL state change below (apply_state,
    // texture binds and uploads) draws the batch first.
    // GCRECOMP_GL_EAGER_FLUSH=1: the old behaviour, a change of the register state ends the batch whether GL sees a change or not (A/B).
    static const bool eager = std::getenv("GCRECOMP_GL_EAGER_FLUSH") && std::atoi(std::getenv("GCRECOMP_GL_EAGER_FLUSH")) != 0;
    if (eager) {
        static uint32_t batch_gen = ~0u;
        if (g_batch.open && batch_gen != s.gen) flush_batch(kWhyState);
        batch_gen = s.gen;
    }
    {
        bench::ScopedNs apply_timer(g_render_stats.apply_ns, g_draw_sampled);
        apply_state(s);
    }
    if (s.bp[0x41] & 1) ++g_render_stats.draws_blended;
    g_render_stats.draw_tev_stages += ((s.bp[0x00] >> 10) & 0xF) + 1;
    // Why this draw does, or does not, need the depth write of alpha-rejected pixels (the first reason that applies).
    if (!((s.bp[0x43] >> 6) & 1)) ++g_render_stats.ez_late;
    else if (!(s.bp[0x40] & 1)) ++g_render_stats.ez_no_depth_test;
    else if (!((s.bp[0x40] >> 4) & 1)) ++g_render_stats.ez_no_depth_write;
    else if (!alpha_test_can_reject(s.bp[0xF3])) ++g_render_stats.ez_alpha_never_rejects;
    else if (g_program_early) ++g_render_stats.draws_early_program;

    // Triangles, quads, strips and fans of one state are collected and drawn as one indexed triangle list.
    static const bool merge = std::getenv("GP_DRAW_MERGE") == nullptr || std::atoi(std::getenv("GP_DRAW_MERGE")) != 0;
    const bool mergeable = merge && (call.primitive == kQuads || call.primitive == kTriangles || call.primitive == kTriangleStrip ||
                                     call.primitive == kTriangleFan);
    if (mergeable) {
        batch_add(call, s);
        return;
    }
    flush_batch(kWhyDirect);
    ++g_render_stats.draws_direct;
    draw_direct(call, s);
}

// The vertical copy filter (BP 0x53 / 0x54, efb_copy.h) of a copy; the identity unless GP_COPY_FILTER=on, and for depth.
static CopyFilter copy_filter_of(const State& s, bool depth) {
    static const bool on = [] {
        const char* v = std::getenv("GP_COPY_FILTER");
        return v && (!std::strcmp(v, "on") || !std::strcmp(v, "1"));
    }();
    return (depth || !on) ? CopyFilter() : make_copy_filter(s.bp[0x53], s.bp[0x54]);
}

// Presents the copied EFB region through the copy filter: each window pixel shows
//   (above * line(y-1) + centre * line(y) + below * line(y+1)) / 64
// of the EFB lines under it. The lines beyond the rectangle's first and last repeat those where the clamp bits (command bits 0
// and 1) say so, and are read from the EFB otherwise (copy_filter_margins).
static void present_filtered(const CopyRequest& r, const State& s, const CopyFilter& f) {
    EfbCopyParams p;
    p.y = r.y;
    p.h = r.h;
    p.clamp_top = s.bp[0x52] & 1;
    p.clamp_bottom = (s.bp[0x52] >> 1) & 1;
    int above = 0, below = 0;
    copy_filter_margins(p, kEfbHeight, &above, &below);
    glUseProgram(g_present_program);
    glBindVertexArray(g_present_vao);
    bind_unit_texture(kEfbUnit, g_color);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_COLOR_LOGIC_OP);
    glUniform4f(g_present_loc.rect, float(r.x), float(kEfbHeight - (r.y + r.h)), float(r.w), float(r.h));
    glUniform4f(g_present_loc.misc, float(g_present_rect.w), float(g_present_rect.h), float(above), float(below));
    glUniform4f(g_present_loc.view, float(g_present_dst_x), float(g_present_dst_y), 0.0f, 0.0f);
    glUniform4f(g_present_loc.weights, float(f.above) / 64.0f, float(f.centre) / 64.0f, float(f.below) / 64.0f, 0.0f);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    bind_unit_texture(kEfbUnit, g_white);  // the draws' sampler for this unit must not read the texture they render to
    glBindVertexArray(g_vao_layout[g_layout]);
    glUseProgram(g_active);
}

// Copy a region of the EFB to main memory in the console's tiled layout (BP 0x52 with the XFB bit
// clear). Reads back from the GPU. The texture cache keys on a hash of the guest bytes, so entries
// overlapping the destination are re-decoded on their next use without explicit invalidation.
// True when the destination rows follow each other without a gap: the texture decoder reads the copy as one packed image.
static bool copy_is_packed(const EfbCopyParams& p) {
    int ow, oh, tw, th, tb;
    efb_copy_output_size(p, &ow, &oh);
    efb_copy_tile_geometry(p, &tw, &th, &tb);
    return p.stride == uint32_t((ow + tw - 1) / tw) * uint32_t(tb);
}

// Keeps the copy as a GL texture and starts its read-back; false when there is no slot or buffer to do it (the caller reads back
// at once).
static bool copy_to_gpu(const EfbCopyParams& p, uint32_t addr, uint32_t extent) {
    if (g_copy_tracker.pending_count() >= 6) flush_all_copies();
    GpuCopy fresh;
    fresh.addr = addr;
    fresh.extent = extent;
    int ow, oh;
    efb_copy_output_size(p, &ow, &oh);
    fresh.w = uint32_t(ow);
    fresh.h = uint32_t(oh);
    fresh.fmt = p.format;
    fresh.clock = g_mem.advance_clock();
    const int slot = g_copy_tracker.begin(fresh);
    if (slot < 0) return false;
    GpuCopyGl& gl = g_copy_gl[slot];
    if (!gl.tex) glGenTextures(1, &gl.tex);
    if (gl.tw != ow || gl.th != oh) {
        edit_unit_texture(kEfbUnit, gl.tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, ow, oh, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
        gl.tw = ow;
        gl.th = oh;
        gl.params_valid = false;
        bind_unit_texture(kEfbUnit, g_white);
    }
    // The copy as a texture.
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_copy_fbo);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, gl.tex, 0);
    glViewport(0, 0, ow, oh);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_COLOR_LOGIC_OP);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glUseProgram(g_copy_program);
    glBindVertexArray(g_present_vao);
    bind_unit_texture(kEfbUnit, g_color);
    glUniform2i(g_copy_origin_loc, p.x, kEfbHeight - 1 - p.y);
    glUniform2i(g_copy_size_loc, p.w, p.h);
    glUniform2i(g_copy_mode_loc, p.half_scale ? 1 : 0, p.format == uint8_t(EfbCopyFormat::RGBA8) ? 1 : 0);
    glUniform1i(g_copy_scale_loc, g_scale);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    bind_unit_texture(kEfbUnit, g_white);
    glBindVertexArray(g_vao_layout[g_layout]);
    glUseProgram(g_active);
    glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
    invalidate_shadow();  // viewport, scissor, blend, depth, cull and colour mask were changed here
    g_efb_bound = true;
    // The bytes: read back through a buffer, written when the game synchronises.
    GLuint pbo;
    if (!g_pbo_free.empty()) {
        pbo = g_pbo_free.back();
        g_pbo_free.pop_back();
    } else {
        glGenBuffers(1, &pbo);
    }
    read_efb_region(p.x, kEfbHeight - (p.y + p.h), p.w, p.h, GL_COLOR_BUFFER_BIT);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo);
    glBufferData(GL_PIXEL_PACK_BUFFER, GLsizeiptr(size_t(p.w) * p.h * 4), nullptr, GL_STREAM_READ);
    glReadPixels(p.x, kEfbHeight - (p.y + p.h), p.w, p.h, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    g_pending.push_back({pbo, glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0), p, addr, slot, g_presented});
    update_read_guard();
    ++g_render_stats.efb_gpu_copies;
    return true;
}

// A pending copy (its guest bytes not written yet) that the new copy replaces whole, same destination and same geometry, is dropped without reading it back:
// nobody read it (a CPU read would have written it, the read guard), and its bytes are about to be overwritten. A menu or a transition that copies the
// screen into the same buffer every frame made the GL thread wait for the GPU to finish every one of them.
static void drop_superseded_copies(const EfbCopyParams& p, uint32_t addr, uint32_t extent) {
    static const bool off = std::getenv("GP_EFB_COPY_NODROP") != nullptr;
    if (off) return;
    bool any = false;
    for (size_t i = 0; i < g_pending.size();) {
        const PendingReadback& pr = g_pending[i];
        const EfbCopyParams& o = pr.p;
        const GpuCopy& c = g_copy_tracker.at(pr.slot);
        const bool same = pr.addr == addr && c.extent == extent && o.format == p.format && o.w == p.w && o.h == p.h && o.stride == p.stride &&
                          o.half_scale == p.half_scale && o.y_scale == p.y_scale && o.y_scale_reg == p.y_scale_reg && o.depth == p.depth && o.intensity == p.intensity;
        if (!same) {
            ++i;
            continue;
        }
        glDeleteSync(pr.fence);
        g_pbo_free.push_back(pr.pbo);
        gcrecomp::gp::sguard::release_copy(pr.addr, c.extent);
        g_copy_tracker.discard(pr.slot);
        g_pending.erase(g_pending.begin() + std::ptrdiff_t(i));
        ++g_render_stats.efb_dropped;
        any = true;
    }
    if (any) update_read_guard();
}

// True when the copy stays on the GPU (flush_pending_at writes it later and releases its destination); false when its bytes are in guest memory (or it wrote nothing).
static bool copy_efb_to_memory(const State& s, uint32_t copy_cmd) {
    EfbCopyParams p = make_efb_copy_params(copy_cmd, s.bp[0x49], s.bp[0x4A], s.bp[0x4D], s.bp[0x4E],
                                           (s.bp[0x43] & 7) == 3);
    p.w = std::min(p.w, kEfbWidth - p.x);
    p.h = std::min(p.h, kEfbHeight - p.y);
    const uint32_t addr = (s.bp[0x4B] & 0xFFFFFF) << 5;
    if (p.w <= 0 || p.h <= 0) return false;
    ++g_render_stats.efb_copies_memory;
    g_render_stats.efb_copy_pixels += size_t(p.w) * p.h;
    if (uint64_t(addr) + efb_copy_extent(p) > g_mem.ram_size) {
        std::fprintf(stderr, "[GL] EFB copy to 0x%06X (+%zu) is outside RAM, ignored\n", addr, efb_copy_extent(p));
        return false;
    }
    // A filtered copy also reads the line above and below the rectangle (where the clamp bits and the EFB's edge allow), so
    // the readback covers `rows` lines and the rectangle's own are the middle ones.
    const CopyFilter filter = copy_filter_of(s, p.depth);
    int above = 0, below = 0;
    if (!filter.identity()) {
        copy_filter_margins(p, kEfbHeight, &above, &below);
        ++g_use.filtered_copies;
    }
    // GP_TRACE_COPY=1: every distinct kind of copy to memory, once (format, size, stride, scaling), and whether it stays on the GPU.
    static const bool trace_copy = std::getenv("GP_TRACE_COPY") != nullptr;
    if (trace_copy) {
        static std::vector<uint64_t> seen;
        const uint64_t sig = uint64_t(p.format) | uint64_t(p.half_scale) << 4 | uint64_t(p.y_scale) << 5 | uint64_t(p.depth) << 6 |
                             uint64_t(filter.identity()) << 7 | uint64_t(p.w) << 8 | uint64_t(p.h) << 20 | uint64_t(p.stride) << 32;
        if (std::find(seen.begin(), seen.end(), sig) == seen.end()) {
            seen.push_back(sig);
            std::fprintf(stderr, "[COPY] to memory: format %u %dx%d stride %u half=%d yscale=%d (reg %u) depth=%d filter identity=%d dest=0x%06X\n", p.format, p.w, p.h,
                         p.stride, p.half_scale, p.y_scale, p.y_scale_reg, p.depth, filter.identity(), addr);
        }
    }
    // What this copy overwrites must not be written later by an older pending copy, nor sampled from a GPU copy any more.
    const uint32_t extent = uint32_t(efb_copy_extent(p));
    drop_superseded_copies(p, addr, extent);
    flush_overlapping(addr, extent);
    g_copy_tracker.invalidate_overlapping(addr, extent);
    // The RGB565 and RGBA8 colour copies (full size or half scaled) written as the texture decoder reads them, stay on the GPU.
    if (!g_copy_sync && g_copy_program && !p.depth && (p.format == uint8_t(EfbCopyFormat::RGB565) || p.format == uint8_t(EfbCopyFormat::RGBA8)) &&
        !(p.y_scale && p.y_scale_reg != 0) && filter.identity() && copy_is_packed(p) && copy_to_gpu(p, addr, extent))
        return true;
    const int rows = p.h + above + below;
    const int gl_y = kEfbHeight - (p.y + p.h + below);
    read_efb_region(p.x, gl_y, p.w, p.depth ? p.h : rows, p.depth ? GL_DEPTH_BUFFER_BIT : GL_COLOR_BUFFER_BIT);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    // Read-back buffers kept between copies (a frame makes several): no allocation and no zero fill per copy.
    static std::vector<uint8_t> rgba;
    static std::vector<uint32_t> depth;
    if (p.depth) {
        depth.resize(size_t(p.w) * p.h);
        {
            bench::ScopedNs timer(g_render_stats.readback_ns);
            glReadPixels(p.x, gl_y, p.w, p.h, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, depth.data());
        }
        for (uint32_t& d : depth) d >>= 8;
    } else {
        rgba.resize(size_t(p.w) * rows * 4);
        bench::ScopedNs timer(g_render_stats.readback_ns);
        glReadPixels(p.x, gl_y, p.w, rows, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    }
    // GL rows run bottom to top.
    auto flip = [&](auto& v, size_t row_elems) {
        for (int a = 0, b = rows - 1; a < b; ++a, --b)
            std::swap_ranges(v.begin() + a * row_elems, v.begin() + (a + 1) * row_elems, v.begin() + b * row_elems);
    };
    if (p.depth) flip(depth, size_t(p.w)); else flip(rgba, size_t(p.w) * 4);
    uint8_t* image = rgba.data() + size_t(above) * p.w * 4;
    if (!filter.identity())
        apply_copy_filter(filter, image, p.w, p.h, above ? rgba.data() : nullptr, below ? image + size_t(p.h) * p.w * 4 : nullptr);
    encode_efb_copy(p, p.depth ? nullptr : image, p.depth ? depth.data() : nullptr, const_cast<uint8_t*>(g_mem.gp_ptr(addr)));
    g_mem.mark_written(addr | Memory::MAIN_RAM_BASE, uint32_t(efb_copy_extent(p)));  // the cached textures made from this memory are stale
    return false;
}

static void apply_swap_interval();

// ---- Frame interpolation (docs/FEATURES.md, "Frame interpolation") ----
// With `refresh_target = "N Hz"` the pictures shown fill the refresh rate of the display: the game makes about 60 a second, so N / 60 pictures are shown per frame
// of the game (2.4 for 144 Hz: two or three, in turn), each at its time between the frame and the one before, made from both. A picture in between comes
// from a motion search on the finished pictures (the window's, after the post pass): the pictures are reduced to a quarter of their size, each block of
// 3 x 3 texels of the new one is looked for in the old one within 3 texels (a motion vector per texel of the reduced picture), and the picture at fraction t is
// drawn from both frames, each moved by its part of the vector. Where the two disagree after the move (something that appears, a cut) the nearer frame is
// shown unchanged: no ghosts. The real picture is never shown by itself, the last of the pictures of a frame is the one nearest to it: one frame of latency.
const char* kInterpDownFragmentShader = R"(#version 330 core
uniform sampler2D u_pic;
out vec4 o_color;
void main() {
    vec2 inv = 1.0 / vec2(textureSize(u_pic, 0));
    vec2 c = floor(gl_FragCoord.xy) * 4.0 + 2.0;  // the 4 x 4 block of the picture this texel stands for, by four bilinear taps of 2 x 2
    o_color = 0.25 * (texture(u_pic, (c + vec2(-1.0, -1.0)) * inv) + texture(u_pic, (c + vec2(1.0, -1.0)) * inv) +
                      texture(u_pic, (c + vec2(-1.0, 1.0)) * inv) + texture(u_pic, (c + vec2(1.0, 1.0)) * inv));
}
)";

const char* kInterpSearchFragmentShader = R"(#version 330 core
uniform sampler2D u_new;   // the reduced newer picture
uniform sampler2D u_old;   // the reduced older one
out vec4 o_color;
const int R = 3;
void main() {
    ivec2 size = textureSize(u_new, 0);
    ivec2 p = ivec2(gl_FragCoord.xy);
    float best = 1e9;
    ivec2 bd = ivec2(0);
    for (int dy = -R; dy <= R; ++dy) {
        for (int dx = -R; dx <= R; ++dx) {
            float sad = 0.0;
            for (int by = -1; by <= 1; ++by) {
                for (int bx = -1; bx <= 1; ++bx) {
                    ivec2 q = clamp(p + ivec2(bx, by), ivec2(0), size - 1);
                    ivec2 o = clamp(q - ivec2(dx, dy), ivec2(0), size - 1);
                    vec3 a = texelFetch(u_new, q, 0).rgb, b = texelFetch(u_old, o, 0).rgb;
                    sad += abs(a.r - b.r) + abs(a.g - b.g) + abs(a.b - b.b);
                }
            }
            sad += 0.02 * float(abs(dx) + abs(dy));  // a still picture stays still
            if (sad < best) { best = sad; bd = ivec2(dx, dy); }
        }
    }
    o_color = vec4(vec2(bd + R) / float(2 * R), clamp(best / 27.0 * 4.0, 0.0, 1.0), 1.0);
}
)";

const char* kInterpMixFragmentShader = R"(#version 330 core
uniform sampler2D u_old;   // the older full picture
uniform sampler2D u_new;   // the newer one
uniform sampler2D u_mv;    // the motion vectors, one per 4 x 4 texels
uniform vec4 u_params;     // x: t, the fraction between the two; z, w: where the picture's corner is in the output
out vec4 o_color;
const int R = 3;
vec2 motion(ivec2 t, ivec2 msize) {
    return (texelFetch(u_mv, clamp(t, ivec2(0), msize - 1), 0).rg * float(2 * R)) - float(R);
}
void main() {
    ivec2 psize = textureSize(u_new, 0), msize = textureSize(u_mv, 0);
    vec2 uv = (gl_FragCoord.xy - u_params.zw) / vec2(psize);
    // The vector at this point, from the four nearest texels of the reduced picture (bilinear), in texels of the reduced picture.
    vec2 lp = (gl_FragCoord.xy - u_params.zw) / 4.0 - 0.5;
    ivec2 i0 = ivec2(floor(lp));
    vec2 f = lp - vec2(i0);
    vec2 d = mix(mix(motion(i0, msize), motion(i0 + ivec2(1, 0), msize), f.x), mix(motion(i0 + ivec2(0, 1), msize), motion(i0 + ivec2(1, 1), msize), f.x), f.y);
    vec2 duv = d * 4.0 / vec2(psize);
    float t = u_params.x;
    vec3 a = texture(u_old, uv - duv * t).rgb;
    vec3 b = texture(u_new, uv + duv * (1.0 - t)).rgb;
    float err = dot(abs(a - b), vec3(1.0 / 3.0));
    vec3 plain = t < 0.5 ? texture(u_old, uv).rgb : texture(u_new, uv).rgb;
    o_color = vec4(mix(mix(a, b, t), plain, smoothstep(0.06, 0.2, err)), 1.0);
}
)";

constexpr int kInterpSlots = 3;  // the newest picture, the one before, and the one the next frame will be copied into (pictures between the last two may still be waiting)

struct Interp {
    GLuint down = 0, search = 0, mix = 0;
    GLuint pic[kInterpSlots] = {}, pic_fbo[kInterpSlots] = {}, low[kInterpSlots] = {}, low_fbo[kInterpSlots] = {}, mv[kInterpSlots] = {}, mv_fbo[kInterpSlots] = {};
    int w = 0, h = 0, lw = 0, lh = 0;
    int newest = -1;        // the slot of the newest picture
    bool have_old = false;  // the slot before it holds the frame before
    double carry = 0.0;     // the part of a display refresh already elapsed when the frame began (0..1)
    struct Pending {
        int old, cur;  // the slots of the two frames the picture is made from
        float t;       // its time between them
    } pend[16];
    int npend = 0, ipend = 0;  // the pictures waiting to be shown: pend[ipend..npend)
    PresentRect rect{0, 0, 0, 0};  // where they go in the window
    std::chrono::steady_clock::time_point next_due{}, last_swap{};
    double tick = 1.0 / 144.0;  // seconds between two pictures
    bool tried = false, usable = false;
    GLint mix_params = -1;
    double period = 1.0 / 60.0;  // seconds this frame of the game spans
} g_interp;

static void interp_texture(GLuint tex, int w, int h) {
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

static bool interp_init() {
    Interp& I = g_interp;
    if (I.tried) return I.usable;
    I.tried = true;
    const GLuint vs = compile(GL_VERTEX_SHADER, kPresentVertexShader);
    auto build = [&](const char* source) -> GLuint {
        const GLuint fs = compile(GL_FRAGMENT_SHADER, source);
        if (!vs || !fs) return 0;
        const GLuint prog = glCreateProgram();
        glAttachShader(prog, vs);
        glAttachShader(prog, fs);
        glLinkProgram(prog);
        GLint ok = 0;
        glGetProgramiv(prog, GL_LINK_STATUS, &ok);
        return ok ? prog : 0;
    };
    I.down = build(kInterpDownFragmentShader);
    I.search = build(kInterpSearchFragmentShader);
    I.mix = build(kInterpMixFragmentShader);
    if (!I.down || !I.search || !I.mix || !g_present_vao) {
        std::fprintf(stderr, "[GL] the frame interpolation passes did not build: the option does nothing\n");
        glUseProgram(g_active);
        return false;
    }
    glUseProgram(I.down);
    glUniform1i(glGetUniformLocation(I.down, "u_pic"), 0);
    glUseProgram(I.search);
    glUniform1i(glGetUniformLocation(I.search, "u_new"), 0);
    glUniform1i(glGetUniformLocation(I.search, "u_old"), 1);
    glUseProgram(I.mix);
    glUniform1i(glGetUniformLocation(I.mix, "u_old"), 0);
    glUniform1i(glGetUniformLocation(I.mix, "u_new"), 1);
    glUniform1i(glGetUniformLocation(I.mix, "u_mv"), 2);
    I.mix_params = glGetUniformLocation(I.mix, "u_params");
    glUseProgram(g_active);
    glGenTextures(kInterpSlots, I.pic);
    glGenTextures(kInterpSlots, I.low);
    glGenTextures(kInterpSlots, I.mv);
    glGenFramebuffers(kInterpSlots, I.pic_fbo);
    glGenFramebuffers(kInterpSlots, I.low_fbo);
    glGenFramebuffers(kInterpSlots, I.mv_fbo);
    I.usable = true;
    return true;
}

// (Re)creates the pictures for a rectangle of w x h; false when the GPU cannot make them.
static bool interp_size(int w, int h) {
    Interp& I = g_interp;
    if (I.w == w && I.h == h) return true;
    const int lw = (w + 3) / 4, lh = (h + 3) / 4;
    for (int i = 0; i < kInterpSlots; ++i) {
        interp_texture(I.pic[i], w, h);
        interp_texture(I.low[i], lw, lh);
        interp_texture(I.mv[i], lw, lh);
    }
    bool ok = true;
    for (int i = 0; i < kInterpSlots; ++i) {
        const GLuint targets[3][2] = {{I.pic_fbo[i], I.pic[i]}, {I.low_fbo[i], I.low[i]}, {I.mv_fbo[i], I.mv[i]}};
        for (const auto& t : targets) {
            glBindFramebuffer(GL_FRAMEBUFFER, t[0]);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t[1], 0);
            ok = ok && glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        }
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    I.w = w, I.h = h, I.lw = lw, I.lh = lh;
    I.have_old = false;  // the older pictures are of another size
    I.npend = I.ipend = 0;
    if (!ok) {
        std::fprintf(stderr, "[GL] the frame interpolation targets do not fit this GPU: the option does nothing\n");
        I.w = I.h = 0;
    }
    return ok;
}

static void interp_pass_state() {
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_COLOR_LOGIC_OP);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glBindVertexArray(g_present_vao);
}

static void interp_bind(int unit, GLuint tex) {
    glActiveTexture(GL_TEXTURE0 + unit);
    glBindTexture(GL_TEXTURE_2D, tex);
}

// The refresh rates (Hz) the overlay offers for the interpolation: the usual ones of gaming displays from 90 up to 360. A fixed list: the display's own modes are not
// reliable (SDL reports only the desktop's current rate under Wayland). With V-Sync on the pictures are held to the display's current rate (see interp_hz).
std::vector<int> display_refresh_rates() { return {90, 100, 120, 144, 165, 180, 200, 240, 280, 300, 360}; }

// The rate (Hz) the pictures are shown at: the target, held to the display's current refresh rate with V-Sync on (a swap then waits for the refresh).
static double interp_hz() {
    double hz = g_target_hz.load();
    if (g_have_swap != 0) {
        const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(g_window));
        if (mode && mode->refresh_rate > 1.0f) hz = std::min<double>(hz, mode->refresh_rate);
    }
    return hz;
}

// How many pictures to show per frame of the game: the display's rate over the game's. 1 = nothing is added (the option is off, the target is below 1.5 times the
// game's rate, the game is fast-forwarded or slowed, or the queue is not the two-stage one that can show pictures in between).
static double interp_rate() {
    if (g_target_hz.load() < 90 || g_free_running.load() || g_present_rect.w < 16 || g_present_rect.h < 16 || !gcrecomp::gp::queue::active()) return 1.0;
    const double n = std::min(interp_hz() * g_interp.period, 8.0);
    return n < 1.5 ? 1.0 : n;
}

// The figures the overlay's detailed statistics show, from the GL thread (the overlay is drawn there). Rates are measured between two calls.
Snapshot stats_snapshot() {
    Snapshot out;
    static auto last = std::chrono::steady_clock::now();
    static uint64_t last_frames = g_presented, last_draws = g_render_stats.gl_draws, last_gpu_ns = g_render_stats.gpu_ns, last_gpu_frames = g_render_stats.gpu_frames;
    static Snapshot kept;  // what the previous call measured, kept when the two calls are too close for a rate
    const auto now = std::chrono::steady_clock::now();
    const double wall = std::chrono::duration<double>(now - last).count();
    if (wall >= 0.2) {
        const uint64_t frames = g_presented - last_frames;
        kept.game_fps = double(frames) / wall;
        kept.draws_per_frame = frames ? double(g_render_stats.gl_draws - last_draws) / double(frames) : -1.0;
        const uint64_t gpu_frames = g_render_stats.gpu_frames - last_gpu_frames;
        const uint64_t gpu_ns = g_render_stats.gpu_ns - last_gpu_ns;
        kept.gpu_ms_per_frame = gpu_frames ? double(gpu_ns) * 1e-6 / double(gpu_frames) : -1.0;
        kept.gpu_busy = gpu_frames ? std::min(double(gpu_ns) * 1e-9 / wall, 1.0) : -1.0;
        last = now, last_frames = g_presented, last_draws = g_render_stats.gl_draws, last_gpu_ns = g_render_stats.gpu_ns, last_gpu_frames = g_render_stats.gpu_frames;
    }
    out = kept;
    out.internal_w = kEfbWidth * g_scale, out.internal_h = kEfbHeight * g_scale;
    out.window_w = g_present_rect.w, out.window_h = g_present_rect.h;
    out.textures = g_textures.size();
    out.interp_rate = interp_rate();
    out.target_hz = g_target_hz.load();
    // Video memory, in KB: the dedicated memory's size from NVX_gpu_memory_info (NVIDIA's driver, and Mesa's), and what is free of it from AMD's ATI_meminfo when
    // the driver has it (Mesa: the device memory only) or else from NVX's "current available" (on NVIDIA's driver; Mesa counts the system memory the card can use
    // in it, which would make the figure meaningless). The figures are those of the whole card, not of this program alone.
    static int vram_ext = -1;  // bit 0: NVX_gpu_memory_info, bit 1: ATI_meminfo
    if (vram_ext < 0) {
        vram_ext = 0;
        GLint n = 0;
        glGetIntegerv(GL_NUM_EXTENSIONS, &n);
        for (GLint i = 0; i < n; ++i) {
            const char* e = reinterpret_cast<const char*>(glGetStringi(GL_EXTENSIONS, GLuint(i)));
            if (e && !std::strcmp(e, "GL_NVX_gpu_memory_info")) vram_ext |= 1;
            else if (e && !std::strcmp(e, "GL_ATI_meminfo")) vram_ext |= 2;
        }
    }
    GLint total = 0, free_kb = -1;
    if (vram_ext & 1) {
        glGetIntegerv(0x9047 /* GPU_MEMORY_INFO_DEDICATED_VIDMEM_NVX */, &total);
        if (!(vram_ext & 2)) {
            GLint avail = 0;
            glGetIntegerv(0x9049 /* GPU_MEMORY_INFO_CURRENT_AVAILABLE_VIDMEM_NVX */, &avail);
            free_kb = avail;
        }
    }
    if (vram_ext & 2) {
        GLint v[4] = {};
        glGetIntegerv(0x87FC /* TEXTURE_FREE_MEMORY_ATI */, v);
        if (v[0] > 0) free_kb = v[0];
    }
    if (total > 0) out.vram_total_mb = total / 1024;
    if (free_kb >= 0) out.vram_free_mb = free_kb / 1024;
    while (glGetError() != GL_NO_ERROR) {}  // a driver that lies about an extension must not leave an error for the renderer's own checks
    return out;
}

static const char* const dump_dir = std::getenv("GCRECOMP_INTERP_DUMP");  // GCRECOMP_INTERP_DUMP=dir (docs/DEBUGGING.md): the pictures made, as PPM files
static const long dump_after = std::getenv("GCRECOMP_INTERP_DUMP_AFTER") ? std::atol(std::getenv("GCRECOMP_INTERP_DUMP_AFTER")) : 0;

// Shows one waiting picture: made from its two frames at its time, then the overlay, then the swap. Called on the GL thread between two records of the stream,
// so what the renderer remembers about the framebuffer, the program and the units is forgotten afterwards.
static void interp_show(const Interp::Pending& p) {
    Interp& I = g_interp;
    flush_batch(kWhyOther);  // the draws queued so far use the state this changes
    interp_pass_state();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glViewport(I.rect.x, I.rect.y, I.rect.w, I.rect.h);
    glUseProgram(I.mix);
    interp_bind(0, I.pic[p.old]);
    interp_bind(1, I.pic[p.cur]);
    interp_bind(2, I.mv[p.cur]);
    glUniform4f(I.mix_params, p.t, 0.0f, float(I.rect.x), float(I.rect.y));
    glDrawArrays(GL_TRIANGLES, 0, 3);
    if (dump_dir && *dump_dir && long(g_presented) >= dump_after) {
        static int dumped = 0;
        if (dumped < 90) {
            const std::vector<uint8_t> px = read_window_rgb();
            char path[512];
            std::snprintf(path, sizeof path, "%s/interp_%03d_t%03d.ppm", dump_dir, dumped++, int(p.t * 100 + 0.5f));
            if (FILE* f = std::fopen(path, "wb")) {
                std::fprintf(f, "P6\n%d %d\n255\n", g_window_w, g_window_h);
                std::fwrite(px.data(), 1, px.size(), f);
                std::fclose(f);
            }
        }
    }
    count_presented_picture();
    {
        std::lock_guard<std::mutex> overlay_lock(g_overlay_mutex);
        glActiveTexture(GL_TEXTURE0);
        overlay_glue::draw(g_window_w, g_window_h, g_fps);
    }
    apply_swap_interval();
    SDL_GL_SwapWindow(g_window);
    I.last_swap = std::chrono::steady_clock::now();
    SDL_GetWindowSizeInPixels(g_window, &g_window_w, &g_window_h);
    // What the renderer remembers is no longer true.
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    for (int u = 0; u < 3; ++u) g_bound[u] = ~0u;
    g_active_unit = -1;
    g_efb_bound = false;
    invalidate_shadow();
    glUseProgram(g_active);
    glBindVertexArray(g_vao_layout[g_layout]);
}

int interp_poll() {
    Interp& I = g_interp;
    if (I.ipend >= I.npend) return -1;
    auto now = std::chrono::steady_clock::now();
    if (now < I.next_due) return int(std::chrono::duration_cast<std::chrono::microseconds>(I.next_due - now).count());
    interp_show(I.pend[I.ipend++]);
    now = std::chrono::steady_clock::now();
    const auto tick = std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(I.tick));
    if (g_have_swap != 0) {
        // The swap came back at a refresh: the next picture is due one refresh later, a little early so that its swap waits only a moment.
        I.next_due = now + tick - std::chrono::microseconds(700);
    } else {
        I.next_due = std::max(I.next_due + tick, now - tick);  // no V-Sync: a steady grid, catching up a little when late
    }
    if (I.ipend >= I.npend) return -1;
    return std::max(0, int(std::chrono::duration_cast<std::chrono::microseconds>(I.next_due - now).count()));
}

// Called with the real picture drawn in the window's back buffer. Keeps it as the newest frame and, with the previous one, makes the pictures between them that
// interp_poll shows over the next frame. Returns true when the real picture is not to be shown by the caller (the pictures replace it).
static bool interp_present(const PresentRect& rect, int64_t stamp_ns) {
    Interp& I = g_interp;
    // The time this frame of the game spans, from when the game made it (the parse thread's stamp), rounded to whole fields. Taken at the XFB copy, it does not
    // depend on how long this thread takes: the pictures are shown between the records, so the game is not made to wait for them.
    const auto now = std::chrono::steady_clock::now();
    const double field = std::chrono::duration<double>(vi::retrace_timer().base_period()).count();
    {
        static int64_t last_stamp = 0;
        const double gap = last_stamp != 0 && stamp_ns > last_stamp ? double(stamp_ns - last_stamp) * 1e-9 : field;
        I.period = field * std::clamp(std::round(gap / field), 1.0, 4.0);
        last_stamp = stamp_ns;
    }
    // How long ago the game made this frame: more than three frames means this thread is far behind, and what is waiting is dropped.
    const double lag = stamp_ns != 0 ? double(now.time_since_epoch().count() - stamp_ns) * 1e-9 : 0.0;
    const bool behind = lag > 3.0 * I.period;
    const double n = interp_rate();
    const bool on = n > 1.0;
    {
        // GCRECOMP_INTERP_TRACE=1: once a second, the frames of the game reaching here, how often this thread was behind, the mean lag and period, the rate.
        static const bool trace = std::getenv("GCRECOMP_INTERP_TRACE") != nullptr;
        static auto since = now;
        static int frames = 0, behinds = 0, shown = 0;
        static double lag_sum = 0, period_sum = 0;
        if (trace) {
            static bool listed = false;
            if (!listed) {
                listed = true;
                const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(g_window));
                std::fprintf(stderr, "[interp] display now %dx%d at %.2f Hz", mode ? mode->w : 0, mode ? mode->h : 0, mode ? mode->refresh_rate : 0.0f);
            }
            ++frames, behinds += behind ? 1 : 0, lag_sum += lag, period_sum += I.period;
            if (now - since >= std::chrono::seconds(1)) {
                std::fprintf(stderr, "[interp] %d game frames/s, behind %d, lag %.1f ms, period %.1f ms, rate x%.2f, waiting %d\n", frames, behinds, lag_sum / frames * 1e3,
                             period_sum / frames * 1e3, n, I.npend - I.ipend);
                since = now, frames = behinds = shown = 0, lag_sum = period_sum = 0;
            }
        }
    }
    if (!on) {
        I.have_old = false;
        I.npend = I.ipend = 0;
        I.carry = 0.0;
        return false;
    }
    if (!interp_init() || !interp_size(rect.w, rect.h)) {
        g_interp.npend = g_interp.ipend = 0;
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        for (int u = 0; u < 3; ++u) g_bound[u] = ~0u;
        g_active_unit = -1;
        glUseProgram(g_active);
        glBindVertexArray(g_vao_layout[g_layout]);
        return false;
    }
    const int cur = (I.newest + 1) % kInterpSlots;  // the slot for this frame: the one the oldest pictures were made from
    // The real picture, copied from the back buffer, and its reduced copy.
    interp_pass_state();
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    glReadBuffer(GL_BACK);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, I.pic_fbo[cur]);
    glBlitFramebuffer(rect.x, rect.y, rect.x + rect.w, rect.y + rect.h, 0, 0, rect.w, rect.h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, I.low_fbo[cur]);
    glViewport(0, 0, I.lw, I.lh);
    glUseProgram(I.down);
    interp_bind(0, I.pic[cur]);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    bool deferred = false;
    if (I.have_old) {
        const int old = I.newest;
        // The motion from the older frame to this one.
        glBindFramebuffer(GL_FRAMEBUFFER, I.mv_fbo[cur]);
        glViewport(0, 0, I.lw, I.lh);
        glUseProgram(I.search);
        interp_bind(0, I.low[cur]);
        interp_bind(1, I.low[old]);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        // What waits from before: pictures made from the slot this frame overwrites are dropped (the thread is far behind), the others are shown first.
        int kept = 0;
        for (int i = I.ipend; i < I.npend; ++i)
            if (!behind && I.pend[i].old != cur && I.pend[i].cur != cur) I.pend[kept++] = I.pend[i];
        // At most one picture may be left waiting: more would be a lag (this phase would last for ever) that the oldest ones, skipped, give back.
        const int drop = std::max(0, kept - 1);
        for (int i = drop; i < kept; ++i) I.pend[i - drop] = I.pend[i];
        I.npend = kept - drop, I.ipend = 0;
        // The refreshes of the display that fall between the previous frame (time 0) and this one (time 1): the j-th is at (j - carry) / n, `carry` being the part
        // of a refresh already elapsed when the frame before ended.
        const int p = behind ? 1 : std::max(1, int(I.carry + n + 1e-6));
        for (int j = 1; j <= p && I.npend < 16; ++j)
            I.pend[I.npend++] = {old, cur, float(behind ? 1.0 : std::min(1.0, (double(j) - I.carry) / n))};
        I.carry = behind ? 0.0 : std::clamp(I.carry + n - double(p), 0.0, 0.999999);
        I.rect = rect;
        I.tick = 1.0 / interp_hz();
        if (I.next_due < now) I.next_due = now;
        deferred = true;
    }
    I.newest = cur;
    I.have_old = true;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    for (int u = 0; u < 3; ++u) g_bound[u] = ~0u;
    g_active_unit = -1;
    glUseProgram(g_active);
    glBindVertexArray(g_vao_layout[g_layout]);
    glViewport(rect.x, rect.y, rect.w, rect.h);
    return deferred;
}

void copy_efb(const CopyRequest& r, const State& s) {
    flush_batch();  // the copy reads what the queued draws make
    if (r.diag) diag_capture_efb(r, s);
    // An EFB copy changes framebuffer bindings, viewport, scissor, color and depth masks: forget what apply_state set.
    g_efb_bound = false;
    invalidate_shadow();
    static int traced = 0;
    static const bool gp_trace = std::getenv("GP_TRACE") != nullptr;
    if (traced < 6 && gp_trace) {
        ++traced;
        std::fprintf(stderr, "[GL] copy to_xfb=%d clear=%d src=(%d,%d) %dx%d bp4D=%06X bp4E=%06X window=%dx%d\n", r.to_xfb, r.clear, r.x, r.y,
                     r.w, r.h, s.bp[0x4D], s.bp[0x4E], g_window_w, g_window_h);
    }
    if (r.to_xfb) {
        static uint64_t presented = 0;
        ++g_render_stats.efb_copies_xfb;
        if (++presented % 600 == 0 && gp_trace) print_feature_use();
        if (bench::g_timing) {
            bench::frames::Stamp st;
            st.stream_end = r.stream_end, st.parse_first = r.parse_first_ns, st.parse_end = r.parse_end_ns, st.gl_first = g_frame_gl_first_ns;
            bench::frames::present(st, gcrecomp::gp::pipeline::counters().sync_ns);
            g_frame_gl_first_ns = 0;
            g_gpu_timer.end();
            g_gpu_timer.poll();
        }
        else if (g_gpu_stats.load(std::memory_order_relaxed)) {
            g_frame_gl_first_ns = 0;
            g_gpu_timer.end();
            g_gpu_timer.poll();
        }
        // Blit the copied EFB region to the window and present.
        bench::ScopedNs timer(g_render_stats.swap_ns);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, g_fbo);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glViewport(0, 0, g_window_w, g_window_h);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        g_present_rect = present_rect_for(g_aspect, g_window_w, g_window_h);
        if (g_integer_scale.load()) g_present_rect = whole_multiple(g_present_rect, r.w, r.h, g_aspect);
        const int S = g_scale;
        const int sy0 = (kEfbHeight - (r.y + r.h)) * S, sy1 = (kEfbHeight - r.y) * S;
        const CopyFilter filter = copy_filter_of(s, (s.bp[0x43] & 7) == 3);
        // The picture goes to the window, or first to a texture of its size when the post pass (anti-aliasing, sharpening) follows.
        const bool post = g_post_program && (g_anti_aliasing.load() != settings::AntiAliasing::Off || g_sharpen.load() > 0.0f) &&
                          ensure_post_target(g_present_rect.w, g_present_rect.h);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, g_fbo);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, post ? g_post_fbo : 0);
        g_present_dst_x = post ? 0 : g_present_rect.x;
        g_present_dst_y = post ? 0 : g_present_rect.y;
        glViewport(g_present_dst_x, g_present_dst_y, g_present_rect.w, g_present_rect.h);
        const settings::Scaling scaling = g_scaling.load();
        const bool shader_scaling = g_scale_program && (scaling == settings::Scaling::SharpBilinear || scaling == settings::Scaling::Bicubic);
        if (filter.identity() || !g_present_program || S > 1) {  // (the copy filter, a debugging option, is only for the native size)
            if (shader_scaling) {
                glUseProgram(g_scale_program);
                glBindVertexArray(g_present_vao);
                bind_unit_texture(kEfbUnit, g_color);
                glDisable(GL_BLEND);
                glDisable(GL_DEPTH_TEST);
                glDisable(GL_CULL_FACE);
                glDisable(GL_COLOR_LOGIC_OP);
                glUniform4f(g_scale_loc.rect, float(r.x * S), float(sy0), float(r.w * S), float(r.h * S));
                glUniform4f(g_scale_loc.dst, float(g_present_rect.w), float(g_present_rect.h), 0.0f, 0.0f);
                glUniform4f(g_scale_loc.view, float(g_present_dst_x), float(g_present_dst_y), 0.0f, 0.0f);
                glUniform1i(g_scale_loc.mode, scaling == settings::Scaling::SharpBilinear ? 1 : 2);
                glDrawArrays(GL_TRIANGLES, 0, 3);
                bind_unit_texture(kEfbUnit, g_white);
                glBindVertexArray(g_vao_layout[g_layout]);
                glUseProgram(g_active);
            } else {
                glBlitFramebuffer(r.x * S, sy0, (r.x + r.w) * S, sy1, g_present_dst_x, g_present_dst_y, g_present_dst_x + g_present_rect.w,
                                  g_present_dst_y + g_present_rect.h, GL_COLOR_BUFFER_BIT, scaling == settings::Scaling::Sharp ? GL_NEAREST : GL_LINEAR);
            }
        } else {
            ++g_use.filtered_copies;
            present_filtered(r, s, filter);
        }
        if (post) {
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
            glViewport(g_present_rect.x, g_present_rect.y, g_present_rect.w, g_present_rect.h);
            glUseProgram(g_post_program);
            glBindVertexArray(g_present_vao);
            bind_unit_texture(kEfbUnit, g_post_tex);
            glDisable(GL_BLEND);
            glDisable(GL_DEPTH_TEST);
            glDisable(GL_CULL_FACE);
            glDisable(GL_COLOR_LOGIC_OP);
            glUniform4f(g_post_loc.params, g_anti_aliasing.load() != settings::AntiAliasing::Off ? 1.0f : 0.0f, g_sharpen.load(), float(g_present_rect.x), float(g_present_rect.y));
            glDrawArrays(GL_TRIANGLES, 0, 3);
            bind_unit_texture(kEfbUnit, g_white);
            glBindVertexArray(g_vao_layout[g_layout]);
            glUseProgram(g_active);
        }
        write_screenshot();
        if (r.diag) {
            diag::Image& win = diag::g_bundle.window;
            win.w = g_window_w;
            win.h = g_window_h;
            win.rgb = read_window_rgb();
        }
        const bool deferred = interp_present(g_present_rect, r.stamp_ns);
        // The overlay (settings, frame rate) goes over the picture, after the screenshot and the diagnostic capture so
        // that those show the game alone. It restores the GL state it touches; the renderer's own state is
        // re-established by the next draw (the shadow was invalidated above).
        if (!deferred) {  // (with the frame interpolation the pictures, shown by interp_poll, replace it)
            count_presented_picture();
            {
                std::lock_guard<std::mutex> overlay_lock(g_overlay_mutex);
                overlay_glue::draw(g_window_w, g_window_h, g_fps);
            }
            apply_swap_interval();
            SDL_GL_SwapWindow(g_window);
            if (bench::g_timing) bench::frames::swapped();
            SDL_GetWindowSizeInPixels(g_window, &g_window_w, &g_window_h);
        }
    }
    if (!r.to_xfb && !copy_efb_to_memory(s, s.bp[0x52])) {
        uint32_t dest, bytes;  // written now: the store guard's hold on the destination ends
        if (copy_destination(s, s.bp[0x52], &dest, &bytes)) gcrecomp::gp::sguard::release_copy(dest, bytes);
    }
    if (r.clear) {
        const uint32_t ar = s.bp[0x4F], gb = s.bp[0x50], z = s.bp[0x51];
        glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
        glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glDepthMask(GL_TRUE);
        glClearColor(((ar >> 8) & 255) / 255.0f, ((gb >> 8) & 255) / 255.0f, (gb & 255) / 255.0f, (ar & 255) / 255.0f);
        glClearDepth((z & 0xFFFFFF) / 16777215.0);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    }
    if (r.to_xfb) {
        ++g_presented;
        if (const int want = g_scale_wanted.load(); want != g_scale) resize_efb(want);  // the frame is done: the next one is drawn at the new size
    }
}

// Applies what the settings say to the window, the swap interval, the stick dead zone and, once the game has
// opened its audio output, the volume and the device.
static void apply_settings() {
    const settings::Values v = g_store->values();
    if (!g_applied_valid || v.video.fullscreen != g_applied.video.fullscreen) SDL_SetWindowFullscreen(g_window, v.video.fullscreen);
    // A benchmark run (GCRECOMP_BENCH) measures the renderer, not the display: it never waits for the refresh, unless
    // GCRECOMP_BENCH_VSYNC=1 asks for the player's setting (a frame that misses a refresh then costs a whole one).
    static const bool bench_vsync = std::getenv("GCRECOMP_BENCH_VSYNC") != nullptr;
    if (!g_applied_valid || v.video.vsync != g_applied.video.vsync)
        g_want_swap.store(v.video.vsync && (!bench::g_timing || bench_vsync) ? 1 : 0);  // applied where the GL context is (apply_swap_interval)
    g_aspect = v.video.aspect;
    g_texture_filter = v.graphics.texture_filter;
    g_anisotropy = v.graphics.anisotropy;
    g_scaling = v.graphics.scaling;
    g_scale_wanted = v.graphics.internal_scale;
    g_anti_aliasing = v.graphics.anti_aliasing;
    g_sharpen = v.graphics.sharpen;
    // The widescreen choices of the picture shape: a wide window shows more at the sides of the 3D scenes (the perspective projections are narrowed by 4:3 over
    // the window's shape) instead of stretching the 4:3 picture.
    g_projection_x_scale = settings::aspect_widens(v.video.aspect) ? (4.0f / 3.0f) / float(settings::aspect_shape(v.video.aspect)) : 1.0f;
    g_remove_depth_blur = v.graphics.remove_depth_blur;
    g_movie_deinterlace = v.graphics.movie_deinterlace;
    g_movie_upscale = v.graphics.movie_upscale;
    g_target_hz = v.graphics.target_hz;
    g_gpu_stats = v.video.stats == settings::Stats::Detailed;
    g_integer_scale = v.graphics.integer_scale;
    input::set_stick_deadzone(v.input.stick_deadzone);
    input::set_overlay_pad(input::parse_pad_names(v.overlay.pad));
    audio::AudioSink* sink = ai_hle_sink();
    const bool muted = g_speed_muted.load();
    if (sink && (sink != g_audio_target || !g_applied_valid || v.audio != g_applied.audio || muted != g_applied_muted)) {
        sink->set_volume(muted ? 0.0f : v.audio.volume * v.audio.volume);  // the slider is perceptual: the gain is its square
        if (sink != g_audio_target || !g_applied_valid || v.audio.device != g_applied.audio.device) sink->set_device(v.audio.device);
        g_audio_target = sink;
    }
    g_applied = v;
    g_applied_muted = muted;
    g_applied_valid = true;
}

// The swap interval the settings ask for, set by the thread that owns the GL context.
static void apply_swap_interval() {
    const int want = g_free_running.load() ? 0 : g_want_swap.load();
    if (want >= 0 && want != g_have_swap) {
        SDL_GL_SetSwapInterval(want);
        g_have_swap = want;
    }
}

void acquire_context() {
    SDL_GL_MakeCurrent(g_window, g_context);
    g_gl_thread = std::this_thread::get_id();
}

void release_context() { SDL_GL_MakeCurrent(g_window, nullptr); }

void idle_tick() {
    apply_swap_interval();
    // A batch that keeps the queue's records waits for the next state change or copy to be drawn; nothing is coming: draw it, so
    // the parse thread is never held up for room by records this thread is holding.
    if (g_batch.retained) flush_batch(kWhyOther);
}

void attach_settings(settings::Store& store, const char* manifest) {
    g_store = &store;
    overlay_glue::start(g_window, store, manifest ? manifest : "");
    features::start(store);
    apply_settings();
}

bool pump_events() {
    g_win.drain([](SDL_Event& e) {
        if (e.type == SDL_EVENT_QUIT || e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) g_closed = true;
        bool taken;
        {
            std::lock_guard<std::mutex> overlay_lock(g_overlay_mutex);
            taken = overlay_glue::process_event(e);
        }
        if (taken) return;  // the overlay is open: the game's input does not see it
        features::handle_event(e);
        input::handle_event(e);
    });
    input::update();
    if (g_store) {
        const auto now = std::chrono::steady_clock::now();
        bool visible, quit;
        {
            std::lock_guard<std::mutex> overlay_lock(g_overlay_mutex);
            visible = overlay_glue::visible();
            quit = overlay_glue::quit_requested();
        }
        // The launcher may edit the files while the game runs: look again once a second, and when the overlay opens.
        if (now - g_last_reload >= std::chrono::seconds(1) || (visible && !g_overlay_was_visible)) {
            g_last_reload = now;
            g_store->reload();
            if (visible && !g_overlay_was_visible) input::reload_bindings();
        }
        g_overlay_was_visible = visible;
        // Speed keys, cheats; the sound and the V-Sync follow the speed.
        const features::Effects fx = features::tick(g_store->values(), visible);
        g_free_running = fx.free_running;
        const bool was_muted = g_speed_muted.exchange(fx.muted);
        // The audio sink appears when the game first uses it: apply its settings then, not only when they change.
        if (g_store->values() != g_applied || (ai_hle_sink() && ai_hle_sink() != g_audio_target) || was_muted != fx.muted) apply_settings();
        if (quit) g_closed = true;
    }
    return !g_closed;
}

}  // namespace gcrecomp::gp::renderer
