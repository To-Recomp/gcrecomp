// SPDX-License-Identifier: MIT
//
// GP (graphics processor) emulation for recompiled GameCube code.
//
// The Dolphin SDK's GX functions only encode commands: they write CP, XF and BP register loads and
// vertex data to the write-gather pipe at 0xCC008000. Instead of replacing every GX function, the
// recompiled SDK code runs unchanged and this module consumes the command stream it produces,
// then draws it with OpenGL through SDL3.
#pragma once

#include <cstddef>
#include <cstdint>

#include "gcrecomp/settings.h"

namespace gcrecomp::gp {

struct Config {
    int window_width = 1280;
    int window_height = 960;
    // When set, every presented frame is also written as <dir>/frame_NNNN.ppm (for tests).
    const char* screenshot_dir = nullptr;
    // Stop writing screenshots after this many frames (0 = unlimited; negative = none of the periodic ones: only the shots a script asks for, and the diagnostic
    // bundles, are written). A frame is 3 to 4 MB, so a program for players must not leave this at 0.
    int max_screenshots = 0;
    // TOML file with the keyboard mapping (see src/gp/input.h); null or missing = defaults.
    const char* input_config = nullptr;
    // The instance's data folder (the launcher's `{data}`): settings.toml and input.toml are read from it (the settings
    // overlay and the launcher edit them). Null or empty: RECOMPLAUNCHER_DATA, else nothing is read and the defaults
    // apply. `input_config`, when set, overrides the path of input.toml.
    const char* data_dir = nullptr;
    // The game's recomplauncher.json: the settings overlay (To-Recomp/overlay) reads it to know what to show and edit.
    // Null or empty: the TOREC_MANIFEST environment variable, else no overlay.
    const char* manifest = nullptr;
    // The disc's game id (6 characters, e.g. "GQSFAF"): the cheats are looked up by it. Needed only when the game does not
    // copy the disc header to the start of RAM; null or empty otherwise.
    const char* game_id = nullptr;
    // The cheats that come with the game: INI texts (Dolphin's format) by game id, 4 or 6 characters (`game_id` of an entry matches the disc's id or its first 4).
    // Their codes are listed first, marked built in, and cannot be deleted. Null / 0: none.
    struct BuiltinCheats {
        const char* game_id;
        const char* ini;
    };
    const BuiltinCheats* builtin_cheats = nullptr;
    size_t builtin_cheat_count = 0;
};

// Creates the window and GL context and installs the write-gather pipe sink. Returns false when no
// window can be created; the runtime then keeps running without graphics.
bool init(const Config& config);
void shutdown();

// A store to the write-gather pipe: `size` is 1, 2, 4 or 8 bytes, `value` holds them big-endian.
void wgp_write(uint32_t size, uint64_t value);

// The settings the window layer, the overlay and the audio output share; null before init() or without graphics.
settings::Store* settings_store();

// Processes window events. Returns false once the window was closed.
bool pump_events();

// Number of frames presented so far (copies to the external frame buffer).
uint64_t frames_presented();
// Traces the draws of the frame `frames_presented() + n` as GP_TRACE_FRAME does (n >= 1; 1 is the frame in
// progress). Used by the script command `trace-frame` to look at a frame reached by events.
void request_trace_frame(uint64_t n);

// Counters for diagnosing what the game submits.
struct Stats {
    uint64_t commands = 0;
    uint64_t draws = 0;
    uint64_t vertices = 0;
    uint64_t bp_writes = 0;
    uint64_t xf_writes = 0;
    uint64_t cp_writes = 0;
    uint64_t unknown_commands = 0;
    uint64_t gpu_light_draws = 0;           // lit draws whose vertices the GPU lights (GCRECOMP_GPU_LIGHT)
    uint64_t gpu_xform_draws = 0;           // draws whose vertices the GPU transforms (GCRECOMP_GPU_XFORM)
    uint64_t snapshots = 0;  // register snapshots sent to the GL thread (threaded pipeline)
    uint64_t gpu_xform_headers = 0, gpu_xform_palettes = 0;  // constants headers and matrix palettes sent (the rest of the draws reused the last header)
    uint64_t gpu_xform_fallback_draws = 0;  // draws that stayed on the CPU path with the flag on ...
    uint64_t gpu_xform_fb_matrix_index = 0, gpu_xform_fb_tex_matrix_index = 0, gpu_xform_fb_primitive = 0, gpu_xform_fb_other = 0;  // ... and why
    uint64_t gpu_light_fallback_draws = 0;  // lit draws that stayed on the CPU path with the flag on (a traced draw, one-vertex path)
};
const Stats& stats();

// Checksum of the vertices handed to the renderer (clip position, colors, texcoords: the bits of every float, per draw), for
// comparing two builds on a recording (tools/gp_replay --hash). Off by default; on it costs a pass over the vertices of each draw.
// reset() clears the checksum.
void enable_vertex_hash(bool on);
uint64_t vertex_hash();

// What the renderer did with the draws (counters only, for GCRECOMP_BENCH and profiling; all zero without graphics).
struct RenderStats {
    uint64_t tex_validations = 0;      // texture uses that read the guest bytes again to see whether they changed
    uint64_t tex_validated_bytes = 0;
    uint64_t tex_decodes = 0;          // textures decoded and uploaded to the GPU
    uint64_t tex_decoded_texels = 0;
    uint64_t tex_indexed_decodes = 0;  // of which palette formats (C4, C8, C14X2)
    uint64_t efb_copies_memory = 0;    // EFB-to-memory copies (read back and encoded)
    uint64_t efb_copy_pixels = 0;
    uint64_t efb_copies_xfb = 0;       // frames presented
    uint64_t efb_gpu_copies = 0;       // of the memory copies, those kept on the GPU (read back asynchronously)
    uint64_t efb_gpu_hits = 0;         // texture uses served by such a copy instead of decoding guest memory
    uint64_t efb_guard_hits = 0;       // CPU reads that found a copy not written yet and made the GP module write it
    uint64_t gl_draws = 0;             // glDrawElements calls (a batch of the draws above is one)
    uint64_t batches = 0;              // batches drawn (one glDrawElements, two with the depth replay)
    uint64_t draws_batched = 0;        // draws collected into batches
    uint64_t draws_direct = 0;         // draws made at once: lines, points, or batching off
    uint64_t draws_replayed = 0;       // draws that were drawn a second time, depth only (no early fragment tests)
    uint64_t draws_early_program = 0;  // draws that needed the early-Z depth write and got it from the early-fragment-test program
    uint64_t flush_why[7] = {};        // batches drawn because: the register state changed, a texture binding/contents/sampler changed, the
                                       // program changed, the batch was full, pixels overlapped (replay fallback), a direct draw came, other (EFB copy)
    uint64_t ez_late = 0, ez_no_depth_test = 0, ez_no_depth_write = 0, ez_alpha_never_rejects = 0;  // draws that need no early-Z depth write, by the first reason
    uint64_t draws_blended = 0;        // draws with alpha blending on (effects, fades, translucent layers: fill-rate cost on the GPU)
    uint64_t draw_tev_stages = 0;      // TEV stages of all draws (the fragment shader's length, summed)
    uint64_t draws_same_state = 0;     // draws whose GL register state equals the previous draw's (candidates for merging)
    uint64_t efb_flushes = 0;          // GPU copies whose bytes were written to guest memory
    uint64_t efb_dropped = 0;          // GPU copies replaced by a later one to the same place before anyone read them: never read back
    uint64_t ring_waits = 0;           // times the GL thread found the GPU still reading the part of the persistent vertex/index buffer it wanted
    // Wall nanoseconds spent in the renderer, measured only while GCRECOMP_BENCH is set (docs/BENCHMARK.md).
    uint64_t parse_ns = 0;             // Parser::draw: vertex decode, transform, lighting, then renderer::draw
    uint64_t draw_ns = 0;              // renderer::draw: state, vertex upload, glDrawArrays
    uint64_t readback_ns = 0;          // glReadPixels of EFB-to-memory copies (the wait for the GPU)
    uint64_t apply_ns = 0;             // the part of renderer::draw that translates state and validates textures (apply_state)
    uint64_t gpu_ns = 0, gpu_frames = 0;  // GPU time of the frames' draws (GL timer queries, GCRECOMP_BENCH only) and the frames measured
    uint64_t ring_wait_ns = 0;         // ... and the time it waited
    uint64_t add_ns = 0;               // collecting a draw into the batch
    uint64_t flush_ns = 0;             // drawing a batch (vertex upload, glDrawElements)
    uint64_t swap_ns = 0;              // blit and buffer swap of a presented frame
};
const RenderStats& render_stats();

}  // namespace gcrecomp::gp
