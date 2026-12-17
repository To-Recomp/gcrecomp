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
extern bool g_gpu_xform;  // GCRECOMP_GPU_XFORM=1 and the renderer can do it (it implies g_gpu_light)
// The matrix palette a draw with per-vertex matrix indices reads: XF words 0..263 (66 rows: 64 position matrices of 3 rows, the last ones
// reach past the memory like the CPU path's read) and the normal matrices, XF 0x400.. (104 words).
constexpr int kXformPaletteVec4 = 66 + 26;
constexpr int kXformHeaderMaxVec4 = 9 + 4 * 8;  // a header has 9 vec4s + 4 per texgen (at most 8)
// A slot is a whole number of 64-byte cache lines: a GPU that has read a slot's neighbour holds the line they share, and a texture cache is not
// coherent with the CPU writes that follow (the slot would then read as it was before it was written: zero matrices on Intel).
constexpr int kXformHeaderSlotVec4 = 44;
static_assert(kXformHeaderSlotVec4 >= kXformHeaderMaxVec4 && kXformHeaderSlotVec4 * 16 % 64 == 0 && kXformPaletteVec4 * 16 % 64 == 0, "slots are cache-line multiples");
constexpr int kXformMaxVec4 = kXformHeaderMaxVec4 + kXformPaletteVec4;  // the most vec4s a draw sends
// Slots of the two rings (multiples of 16: a ring is 16 fenced segments); GCRECOMP_GP_XFORM_SLOTS=N (a test) makes them few, so that they wrap.
extern uint32_t g_xform_slots, g_xform_palette_slots;
// The slot (in vec4s) a vertex names for header number `hserial`, and where the palette `pserial` is.
inline float xform_header_index(uint32_t hserial) { return float((hserial % g_xform_slots) * kXformHeaderSlotVec4); }
inline int xform_palette_index(uint32_t pserial) { return int((pserial % g_xform_palette_slots) * kXformPaletteVec4); }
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
    // GCRECOMP_GPU_XFORM: the vertex shader also transforms. The vertex is the decoded position (xyz) and the slot of its draw's constants (w), the two
    // vertex colours as 8-bit integers (every colour format widens to 8 bits, so nothing is lost: 4 bytes each), the normal when there is one (`has_nrm`),
    // and `ns` texture coordinate sets as decoded (2 floats each): 6 (+3) + 2 * ns (+1 for a matrix index) floats.
    // The constants of the draw (the position and normal matrices, the projection, the depth mapping, the texgens and their matrices) are
    // `xvec4` vec4s at `xdata`; the renderer puts them where the shader reads them and writes their index into the vertices.
    // A vertex with a matrix index of its own (`has_pm`, GX_VA_PNMTXIDX; the 6 bits as a float after the texcoords) takes its position and normal
    // matrices from the palette: the first `kXformPaletteVec4` vec4s after the header of the constants when `new_palette` (it is sent when
    // the XF matrix memory changed since the last one), else the renderer's last one.
    // The constants live in two rings the renderer writes and the shader reads, in slots the parser names (kXformHeaderSlotVec4 / kXformPaletteVec4 vec4s
    // each): header number `hserial` is at slot hserial % g_xform_slots, and the vertices carry that slot's first vec4 (the w of the position); a draw
    // whose constants equal those of the draw before it sends none (`xsent` 0) and names the same slot. `xdata` is the `xsent` vec4s of header, then
    // (`new_palette`) the palette `pserial` goes to its slot of the palette ring; a vertex with a matrix index reads the palette the header names.
    bool xform = false, has_nrm = false, has_pm = false, new_palette = false;
    uint32_t ns = 0, xvec4 = 0, xsent = 0, hserial = 0, pserial = 0;
    const float* xdata = nullptr;
    // Widescreen: the x scale a 2D layer was narrowed by (1 = it was not, or it is a 3D scene). The game's scissor box is in the pixels of its own picture, so for a narrowed
    // layer it is narrowed too, about the centre: the world map's minimap is clipped by one.
    float narrow = 1.0f;
    // Which vertex array the draw needs: the texcoord sets (0..8), +9 when the shader lights it, 18 + (matrix index ? 18 : 0) + (normal ? 9 : 0) + sets
    // for a transformed one (54 in all).
    int layout() const { return xform ? 18 + (has_pm ? 18 : 0) + (has_nrm ? 9 : 0) + int(ns) : int(ntex()) + (gpu_light ? 9 : 0); }
};

struct CopyRequest {
    bool to_xfb;  // copy to the external frame buffer (a frame is complete)
    bool clear;   // clear the EFB afterwards
    int x, y, w, h;
    // The frame timeline (bench.h): the stream position of this copy, when the parse thread began the frame and met the copy.
    uint64_t stream_end = 0, parse_first_ns = 0, parse_end_ns = 0;
    int64_t stamp_ns = 0;  // when the parse thread met a copy to the XFB (steady clock): the game's own frame timing, for the frame interpolation
    bool diag = false;  // a diagnostic bundle is recording this frame (diag.h): the renderer keeps the EFB picture of the copy
};

// Parser state (gp_parser.cpp). `g_graphics` says whether vertices are decoded and handed to the
// renderer; without it the parser only tracks state and counters.
extern State g_state;
extern Stats g_stats;
extern RenderStats g_render_stats;  // written by the renderer
extern std::atomic<uint64_t> g_frames;
// The player's "widen the view" option: the x scale of every perspective projection (1 = the game's own), set by the renderer from the aspect.
extern std::atomic<float> g_projection_x_scale;
// The player's "remove the depth blur" option: the draws of the field maps' depth-of-field pass are dropped (gp_parser.cpp, is_depth_blur_pass).
extern std::atomic<bool> g_remove_depth_blur;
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
// GXDrawDone. With a parse thread and a GL thread it waits for the parse thread only (the game's promise to itself is that the GPU has read what
// it wrote, so it may rewrite the data it pointed at: that is the parse stage, which reads guest memory) and queues the copy flush behind the draws;
// GCRECOMP_DRAWDONE=full waits for the GL thread too, as before. With one render thread, or none, it is the old synchronous flush.
void draw_done_sync();

// GCRECOMP_GP_STRESS=seed (a test): randomised pauses and spins at the draws of the parse thread and of the GL thread (different streams), to move the
// threads against each other; the pictures and the vertex hash must not change.
void stress_point();

// Clears the register state, the counters and any half-received command.
void reset();
// Feeds bytes of the command stream; a command may be split across calls.
void feed(const uint8_t* data, size_t n);

// Implemented by gl_renderer.cpp (tests provide a recording one).
// The constants of a transformed draw (DrawCall::xdata) from the XF and BP state: [0..2] the position matrix of `base_pos_mtx` (3 rows), [3..5] its
// normal matrix, [6] p0..p3, [7] p4, p5, the far depth and the depth range of the viewport, [8] orthographic, the number of texgens, 16777215, and
// where the palette is (`palette_index`, -1 for a draw without matrix indices, whose position and normal matrices are then in [0..5]; with indices they are
// zero, so that draws of one object send one header); then per texgen 4 vec4s: row and projective, and the 3 rows of its matrix. Returns the vec4s written.
uint32_t xform_constants(const State& s, uint32_t base_pos_mtx, const uint32_t base_tex_mtx[8], int palette_index, float wide, float* d);
// The matrix palette (kXformPaletteVec4 vec4s): XF words 0..263 and the normal matrices from 0x400.
void xform_palette(const State& s, float* d);

namespace renderer {
// The refresh rates (Hz) the overlay offers for the frame interpolation: the usual ones from 90 to 360, a fixed list.
std::vector<int> display_refresh_rates();
// What the overlay's detailed statistics show of the renderer. A figure that cannot be measured is negative (a size or a count, zero).
struct Snapshot {
    double game_fps = 0.0;          // the game's own frames a second
    int internal_w = 0, internal_h = 0;  // what is drawn
    int window_w = 0, window_h = 0;      // the part of the window the picture fills
    double gpu_busy = -1.0;         // the share of the time the graphics card spent on the game's frames (0..1)
    double gpu_ms_per_frame = -1.0; // its time for one of the game's frames
    double draws_per_frame = -1.0;  // draw calls given to GL for one of the game's frames
    size_t textures = 0;            // the textures kept
    double interp_rate = 1.0;       // pictures shown for one of the game's frames (1 = no interpolation)
    int target_hz = 0;
    int64_t vram_total_mb = -1, vram_free_mb = -1;
};
// From the GL thread only.
Snapshot stats_snapshot();
// The GL thread's timed work (the pictures the frame interpolation shows between the game's frames): called before each record and while idle; returns the microseconds until it is next due, or -1.
int interp_poll();
bool init(int window_w, int window_h, const char* screenshot_dir, int max_screenshots);
void shutdown();
// Room for the vertices of the next draw(): count * `stride` floats (kVertexFloats unless the renderer asked for compact vertices), which the parser fills and passes as DrawCall::vertices.
// The renderer may hand out the tail of the batch it is collecting, so that the vertices are decoded where they stay; the pointer
// is valid until the next call into the renderer, which must be that draw() (or none: the vertices are then dropped).
float* vertex_storage(Primitive primitive, uint32_t count, uint32_t stride, int layout);
// The XF lighting state the vertex shader uses for the draws with DrawCall::gpu_light that follow (GCRECOMP_GPU_LIGHT).
void set_lighting(const LightingSetup& setup);
void draw(const DrawCall& call, const State& state);
void copy_efb(const CopyRequest& request, const State& state);
// The game synchronised with the GPU (draw-sync token, draw done): copies kept on the GPU are written to guest memory.
void flush_copies();
// Writes the copies kept on the GPU that overlap [addr, addr+len) (physical) into guest memory, ahead of a store to it (the store guard, gp_guard.h).
void flush_copies_overlapping(uint32_t addr, uint32_t len);
// Where an EFB copy to a texture (the copy command in `cmd`) writes: false when it writes nothing (empty, or outside RAM).
bool copy_destination(const State& state, uint32_t cmd, uint32_t* addr, uint32_t* bytes);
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
