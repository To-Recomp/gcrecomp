// SPDX-License-Identifier: MIT
#pragma once
#include "lighting.h"
#include <string>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "gcrecomp/gp/gp.h"

namespace gcrecomp::gp {

// Register state of the three units that matter for drawing.
struct State {
    // CP (command processor): vertex descriptor and attribute tables, array pointers.
    uint32_t vcd_lo = 0, vcd_hi = 0;
    uint32_t vat[3][8] = {};
    uint32_t array_base[16] = {};
    uint32_t array_stride[16] = {};
    uint32_t matidx_a = 0, matidx_b = 0;

    // XF (transform unit): matrix memory at 0x000-0x0FF (as 3x4 float matrices), registers at 0x1000.
    uint32_t xf[0x1100] = {};


    // TEV color registers (PREV, C0, C1, C2) and constant colors (K0-K3), RGBA as floats. Both are
    // written through BP 0xE0-0xE7; bit 23 of the data selects the bank.
    float tev_reg[4][4] = {};
    float tev_konst[4][4] = {};

    // Texture lookup table memory, indexed as (BP 0x65 offset field) * 512 bytes, loaded by BP 0x64/0x65.
    uint8_t tlut[0x400 * 512] = {};
    uint32_t tlut_gen = 0;  // incremented by every TLUT load: lets the renderer skip re-hashing an unchanged palette
    // BP (raster, TEV, texture, blend, copy): 256 registers of 24 bits.
    uint32_t bp[256] = {};

    // Bumped whenever a BP register, a TEV colour, a TLUT or the XF viewport changes: lets the renderer skip translating
    // an unchanged state for every draw.
    uint32_t gen = 0;

    float xf_float(uint32_t addr) const;
};

enum Primitive : uint32_t { kQuads = 0, kTriangles = 2, kTriangleStrip = 3, kTriangleFan = 4, kLines = 5, kLineStrip = 6, kPoints = 7 };

// Floats per vertex handed to the renderer: clip position (4), two colors (4+4), eight texcoords (3 each).
constexpr int kVertexFloats = 4 + 4 + 4 + 8 * 3;
// A draw that uses fewer texcoord sets than the generators it has (BP genmode) carries only those: its vertices are the first
// 12 + 3 * ntex floats of the full vertex, the sets after them are the defaults (0, 0, 1) (the real renderer's per-layout vertex
// arrays leave them disabled, so GL supplies that constant). 150 000 vertices of 144 bytes a frame were 21 MB written by the parse
// thread, copied and read again; one set is 60 bytes. Off (the full vertex) until the renderer asks for it: g_compact_vertices.
constexpr int kVertexHeadFloats = 4 + 4 + 4;
extern bool g_compact_vertices;
extern bool g_gpu_light;  // GCRECOMP_GPU_LIGHT=1 and the renderer's lighting vertex shader built: lit draws may be lit on the GPU

struct DrawCall {
    Primitive primitive;
    uint32_t vertex_count;
    const float* vertices;  // vertex_count * stride
    bool retain = false;    // the vertices stay valid until the renderer's batch is drawn (the GL thread's queue record): no copy needed
    uint32_t stride = kVertexFloats;  // floats from one vertex to the next: kVertexHeadFloats (+ 6) + 3 * texcoord sets stored
    // GCRECOMP_GPU_LIGHT: the vertex is not lit: the colours are the vertex colours as decoded, and after them come the view-space position
    // and normal (3 + 3 floats); the vertex shader lights it (renderer::set_lighting is the state it uses).
    bool gpu_light = false;
    uint32_t ntex() const { return (stride - kVertexHeadFloats - (gpu_light ? 6u : 0u)) / 3; }
};

struct CopyRequest {
    bool to_xfb;  // copy to the external frame buffer (a frame is complete)
    bool clear;   // clear the EFB afterwards
    int x, y, w, h;
    // The frame timeline (bench.h): the stream position of this copy, when the parse thread began the frame and met the copy.
    uint64_t stream_end = 0, parse_first_ns = 0, parse_end_ns = 0;
    bool diag = false;  // a diagnostic bundle is recording this frame (diag.h): the renderer keeps the EFB picture of the copy
};

// Parser state (gp_parser.cpp). `g_graphics` says whether vertices are decoded and handed to the
// renderer; without it the parser only tracks state and counters.
extern State g_state;
extern Stats g_stats;
extern RenderStats g_render_stats;  // written by the renderer
extern std::atomic<uint64_t> g_frames;
extern bool g_graphics;
extern std::string (*g_timeline_text)();

// The render thread (gp_pipeline.h). start_pipeline() takes the GL context from the calling thread and gives it to the new
// thread; stop_pipeline() waits for the stream to drain and takes it back. While it runs, feed() only queues the bytes and
// everything the parser and the renderer do happens on the render thread: wait with sync_pipeline() before reading the state.
// stages: 1 = one render thread does everything, 2 = a parse thread and a GL thread.
bool start_pipeline(size_t ring_bytes, int stages = 1);
void stop_pipeline();
void sync_pipeline();
// Runs fn(arg) on the render thread after the commands fed so far (at once, on this thread, without a render thread).
void run_on_render_thread(void (*fn)(void*), void* arg);

// Clears the register state, the counters and any half-received command.
void reset();
// Feeds bytes of the command stream; a command may be split across calls.
void feed(const uint8_t* data, size_t n);

// Implemented by gl_renderer.cpp (tests provide a recording one).
namespace renderer {
bool init(int window_w, int window_h, const char* screenshot_dir, int max_screenshots);
void shutdown();
// Room for the vertices of the next draw(): count * `stride` floats (kVertexFloats unless the renderer asked for compact vertices), which the parser fills and passes as DrawCall::vertices.
// The renderer may hand out the tail of the batch it is collecting, so that the vertices are decoded where they stay; the pointer
// is valid until the next call into the renderer, which must be that draw() (or none: the vertices are then dropped).
float* vertex_storage(Primitive primitive, uint32_t count, uint32_t stride, bool gpu_light);
// The XF lighting state the vertex shader uses for the draws with DrawCall::gpu_light that follow (GCRECOMP_GPU_LIGHT).
void set_lighting(const LightingSetup& setup);
void draw(const DrawCall& call, const State& state);
void copy_efb(const CopyRequest& request, const State& state);
// The game synchronised with the GPU (draw-sync token, draw done): copies kept on the GPU are written to guest memory.
void flush_copies();
bool pump_events();
// The render thread's GL context: acquire_context() makes it current on the calling thread, release_context() lets go;
// idle_tick() runs on the render thread now and then while it has nothing to do (settings that need the GL context).
void acquire_context();
void release_context();
void idle_tick();
// Hands the window layer the player's settings: the overlay starts, and fullscreen, vsync, picture shape, volume,
// audio device and stick dead zone follow them from now on.
void attach_settings(settings::Store& store, const char* manifest);
}  // namespace renderer

}  // namespace gcrecomp::gp
