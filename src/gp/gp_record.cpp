// SPDX-License-Identifier: MIT
#include "gp_record.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "gcrecomp/bench.h"
#include "gcrecomp/gp/gp.h"
#include "gcrecomp/runtime.h"
#include "gcrecomp/threads.h"
#include "gp_internal.h"
#include "gp_pipeline.h"
#include "gp_queue.h"
#include <ctime>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace gcrecomp::gp::record {

namespace {

constexpr char kMagic[8] = {'G', 'P', 'R', 'E', 'C', '0', '0', '1'};
constexpr uint32_t kFrameMark = 0xFFFFFFFFu;

enum class Mode { Off, Armed, StartPending, Recording };

struct Recorder {
    Mode mode = Mode::Off;
    std::string path;
    int frames = 30, recorded = 0;
    uint64_t min_draws = 8500;
    double after_s = 0;
    bool slow_only = true;
    std::FILE* file = nullptr;
    std::vector<uint8_t> pending;  // records not written yet
    uint64_t last_draws = 0, last_retraces = 0;
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
} g_rec;
std::mutex g_request_mutex;
std::string g_request_path;
int g_request_frames = 0;
std::atomic<bool> g_request_pending{false};

void put32(std::vector<uint8_t>& v, uint32_t x) {
    uint8_t b[4];
    std::memcpy(b, &x, 4);
    v.insert(v.end(), b, b + 4);
}

void flush_pending() {
    if (g_rec.file && !g_rec.pending.empty()) std::fwrite(g_rec.pending.data(), 1, g_rec.pending.size(), g_rec.file);
    g_rec.pending.clear();
}

}  // namespace

void configure_from_env() {
    const char* env = std::getenv("GP_RECORD");
    if (!env || !*env) return;
    std::string spec = env;
    const size_t colon = spec.rfind(':');
    // FILE[:FRAMES]; a colon that is a drive letter ("C:\...") is not a separator.
    if (colon != std::string::npos && colon + 1 < spec.size() && spec.find_first_not_of("0123456789", colon + 1) == std::string::npos) {
        g_rec.frames = std::max(1, std::atoi(spec.c_str() + colon + 1));
        spec.resize(colon);
    }
    g_rec.path = spec;
    if (const char* v = std::getenv("GP_RECORD_MIN_DRAWS")) g_rec.min_draws = uint64_t(std::strtoull(v, nullptr, 10));
    if (const char* v = std::getenv("GP_RECORD_AFTER")) g_rec.after_s = std::atof(v);
    if (const char* v = std::getenv("GP_RECORD_SLOW")) g_rec.slow_only = std::atoi(v) != 0;
    g_rec.t0 = std::chrono::steady_clock::now();
    g_rec.mode = Mode::Armed;
    std::fprintf(stderr, "[record] armed: %s, %d frames, from a frame of at least %llu draws%s after %g s\n", g_rec.path.c_str(), g_rec.frames,
                 (unsigned long long)g_rec.min_draws, g_rec.slow_only ? " that took two retraces or more" : "", g_rec.after_s);
}

bool request(const char* path, int frames) {
    std::lock_guard<std::mutex> lock(g_request_mutex);
    if (g_request_pending.load() || g_rec.mode == Mode::Recording || g_rec.mode == Mode::StartPending) return false;
    g_request_path = path;
    g_request_frames = std::max(1, frames);
    g_request_pending.store(true);
    return true;
}

void on_feed(const uint8_t* data, size_t n) {
    if (g_rec.mode != Mode::Recording || n == 0) return;
    put32(g_rec.pending, uint32_t(n));
    g_rec.pending.insert(g_rec.pending.end(), data, data + n);
    if (g_rec.pending.size() > (8u << 20)) flush_pending();
}

void on_frame_end() {
    if (g_request_pending.load() && (g_rec.mode == Mode::Off || g_rec.mode == Mode::Armed)) {
        std::lock_guard<std::mutex> lock(g_request_mutex);
        g_rec.path = g_request_path;
        g_rec.frames = g_request_frames;
        g_rec.mode = Mode::StartPending;  // the snapshot is taken once the parser sits between two commands
        g_request_pending.store(false);
        return;
    }
    if (g_rec.mode == Mode::Off) return;
    const uint64_t draws = g_stats.draws - g_rec.last_draws;
    g_rec.last_draws = g_stats.draws;
    const uint64_t retraces = sched::retrace_count();
    const uint64_t took = retraces - g_rec.last_retraces;
    g_rec.last_retraces = retraces;
    if (g_rec.mode == Mode::Recording) {
        put32(g_rec.pending, kFrameMark);
        flush_pending();
        if (++g_rec.recorded >= g_rec.frames) {
            std::fclose(g_rec.file);
            g_rec.file = nullptr;
            g_rec.mode = Mode::Off;
            std::fprintf(stderr, "[record] done: %d frames in %s\n", g_rec.recorded, g_rec.path.c_str());
        }
        return;
    }
    if (g_rec.mode == Mode::Armed && draws >= g_rec.min_draws && (!g_rec.slow_only || took >= 2) &&
        std::chrono::duration<double>(std::chrono::steady_clock::now() - g_rec.t0).count() >= g_rec.after_s)
        g_rec.mode = Mode::StartPending;  // the snapshot is taken once the parser sits between two commands
}

void on_feed_done(bool idle) {
    if (g_rec.mode != Mode::StartPending || !idle) return;
    g_rec.file = std::fopen(g_rec.path.c_str(), "wb");
    if (!g_rec.file) {
        std::fprintf(stderr, "[record] cannot write %s\n", g_rec.path.c_str());
        g_rec.mode = Mode::Off;
        return;
    }
    const uint32_t header[3] = {g_mem.ram_size, uint32_t(sizeof(State)), 0};
    std::fwrite(kMagic, 1, sizeof kMagic, g_rec.file);
    std::fwrite(header, sizeof(uint32_t), 3, g_rec.file);
    std::fwrite(g_mem.ram, 1, g_mem.ram_size, g_rec.file);
    std::fwrite(&g_state, 1, sizeof(State), g_rec.file);
    g_rec.recorded = 0;
    g_rec.mode = Mode::Recording;
    std::fprintf(stderr, "[record] recording %d frames to %s\n", g_rec.frames, g_rec.path.c_str());
}

#if defined(_WIN32)
static double filetime_seconds(const FILETIME& a, const FILETIME& b) {
    ULARGE_INTEGER k, u;
    k.LowPart = a.dwLowDateTime, k.HighPart = a.dwHighDateTime;
    u.LowPart = b.dwLowDateTime, u.HighPart = b.dwHighDateTime;
    return double(k.QuadPart + u.QuadPart) * 1e-7;  // 100 ns units, kernel + user time
}
static double thread_cpu_seconds() {
    FILETIME creation, exit_time, kernel, user;
    GetThreadTimes(GetCurrentThread(), &creation, &exit_time, &kernel, &user);
    return filetime_seconds(kernel, user);
}
static double process_cpu_seconds() {
    FILETIME creation, exit_time, kernel, user;
    GetProcessTimes(GetCurrentProcess(), &creation, &exit_time, &kernel, &user);
    return filetime_seconds(kernel, user);
}
#else
static double thread_cpu_seconds() {
    timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return double(ts.tv_sec) + double(ts.tv_nsec) * 1e-9;
}
static double process_cpu_seconds() {
    timespec ts;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    return double(ts.tv_sec) + double(ts.tv_nsec) * 1e-9;
}
#endif

bool replay(const char* path, int loops, bool hash, bool verify) {
    std::FILE* f = std::fopen(path, "rb");
    if (!f) {
        std::fprintf(stderr, "cannot open %s\n", path);
        return false;
    }
    char magic[8];
    uint32_t header[3];
    if (std::fread(magic, 1, 8, f) != 8 || std::memcmp(magic, kMagic, 8) != 0 || std::fread(header, sizeof(uint32_t), 3, f) != 3 ||
        header[1] != sizeof(State)) {
        std::fprintf(stderr, "%s is not a recording of this build\n", path);
        std::fclose(f);
        return false;
    }
    std::vector<uint8_t> ram(header[0]), state(header[1]);
    if (std::fread(ram.data(), 1, ram.size(), f) != ram.size() || std::fread(state.data(), 1, state.size(), f) != state.size()) {
        std::fprintf(stderr, "%s is truncated\n", path);
        std::fclose(f);
        return false;
    }
    // The stream: chunks and frame marks, read whole.
    std::vector<uint8_t> stream;
    {
        uint8_t buf[1 << 16];
        size_t n;
        while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) stream.insert(stream.end(), buf, buf + n);
    }
    std::fclose(f);
    if (!g_mem.ram && !g_mem.init(header[0])) {
        std::fprintf(stderr, "cannot allocate %u bytes of guest RAM\n", header[0]);
        return false;
    }
    if (g_mem.ram_size != header[0]) {
        std::fprintf(stderr, "guest RAM is %u bytes, the recording's is %u\n", g_mem.ram_size, header[0]);
        return false;
    }
    bench::enable_timing();
    enable_vertex_hash(hash || verify);
    // --verify: the first loop runs on this thread (the synchronous path), the others on the render thread, and every loop must
    // produce the vertex checksum of the first.
    const bool was_threaded = pipeline::active();
    const int stages = queue::active() ? 2 : 1;
    uint64_t reference = 0;
    int mismatches = 0;
    if (verify && was_threaded) stop_pipeline();
    for (int loop = 0; loop < loops; ++loop) {
        reset();
        std::memcpy(g_mem.ram, ram.data(), ram.size());
        g_mem.mark_written(Memory::MAIN_RAM_BASE, g_mem.ram_size);  // every cached texture revalidates
        std::memcpy(&g_state, state.data(), state.size());
        g_state.gen += 1000003u * uint32_t(loop + 1);  // the renderer's applied state is another one now
        const RenderStats before = render_stats();
        const auto t0 = std::chrono::steady_clock::now();
        const double cpu0 = thread_cpu_seconds();
        const double proc0 = process_cpu_seconds();
        int frames = 0;
        size_t pos = 0;
        while (pos + 4 <= stream.size()) {
            uint32_t n;
            std::memcpy(&n, &stream[pos], 4);
            pos += 4;
            if (n == kFrameMark) {
                ++frames;
                continue;
            }
            if (pos + n > stream.size()) break;
            feed(&stream[pos], n);
            pos += n;
        }
        sync_pipeline();  // the render thread, if any, has drawn everything
        const double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        const double main_cpu = thread_cpu_seconds() - cpu0;
        const RenderStats after = render_stats();
        const double fr = frames ? frames : 1;
        const double proc_cpu = process_cpu_seconds() - proc0;
        std::printf("loop %d: %d frames, %.2f ms/frame, %.0f draws/frame, parse %.2f ms/frame (renderer %.2f: apply %.2f, collect %.2f, draw %.2f; read-back wait %.2f), %.0f vertices/frame\n", loop + 1,
                    frames, wall * 1e3 / fr, double(stats().draws) / fr, double(after.parse_ns - before.parse_ns) * 1e-6 / fr,
                    double(after.draw_ns - before.draw_ns) * 1e-6 / fr, double(after.apply_ns - before.apply_ns) * 1e-6 / fr,
                    double(after.add_ns - before.add_ns) * 1e-6 / fr, double(after.flush_ns - before.flush_ns) * 1e-6 / fr,
                    double(after.readback_ns - before.readback_ns) * 1e-6 / fr, double(stats().vertices) / fr);
        auto per = [&](uint64_t RenderStats::*m) { return double(after.*m - before.*m) / fr; };
        std::printf("        cpu per frame: feeding thread %.2f ms, whole process %.2f ms (%s)\n", main_cpu * 1e3 / fr, proc_cpu * 1e3 / fr, queue::active() ? "parse thread + GL thread" : pipeline::active() ? "render thread" : "one thread");
        if (stats().gpu_xform_draws || stats().gpu_xform_fallback_draws)
            std::printf("        GPU transform: %.0f draws/frame transformed by the shader, %.0f on the CPU path (per-vertex matrix index %.0f, per-vertex texture matrix index %.0f, primitive %.0f, other %.0f)\n",
                        double(stats().gpu_xform_draws) / fr, double(stats().gpu_xform_fallback_draws) / fr, double(stats().gpu_xform_fb_matrix_index) / fr,
                        double(stats().gpu_xform_fb_tex_matrix_index) / fr, double(stats().gpu_xform_fb_primitive) / fr, double(stats().gpu_xform_fb_other) / fr);
        if (stats().gpu_xform_draws)
            std::printf("        GPU transform constants: %.0f headers/frame, %.0f palettes/frame (%.1f%% of the draws sent a header)\n", double(stats().gpu_xform_headers) / fr,
                        double(stats().gpu_xform_palettes) / fr, 100.0 * double(stats().gpu_xform_headers) / double(stats().gpu_xform_draws));
        if (stats().snapshots) std::printf("        %.0f register snapshots/frame (%.2f per draw, %.1f KB/frame)\n", double(stats().snapshots) / fr, double(stats().snapshots) / std::max<double>(1, stats().draws), double(stats().snapshots) * sizeof(uint32_t) * 570 / 1024 / fr);
        if (hash || verify) std::printf("        vertex hash %016llx\n", (unsigned long long)vertex_hash());
        if (verify) {
            if (loop == 0) {
                reference = vertex_hash();
                if (was_threaded) start_pipeline(size_t(8) << 20, stages);
            } else if (vertex_hash() != reference) {
                std::printf("        MISMATCH: loop %d differs from the synchronous loop\n", loop + 1);
                ++mismatches;
            }
        }
        std::printf("        per frame: %.0f GL draw calls, %.0f batches (%.0f draws batched, %.0f direct, %.0f replayed, %.0f on the early-fragment-test program); batches ended by state %.0f, texture %.0f, program %.0f, size %.0f, overlap %.0f, direct draw %.0f, other %.0f\n",
                    per(&RenderStats::gl_draws), per(&RenderStats::batches), per(&RenderStats::draws_batched), per(&RenderStats::draws_direct),
                    per(&RenderStats::draws_replayed), per(&RenderStats::draws_early_program), double(after.flush_why[0] - before.flush_why[0]) / fr,
                    double(after.flush_why[1] - before.flush_why[1]) / fr, double(after.flush_why[2] - before.flush_why[2]) / fr,
                    double(after.flush_why[3] - before.flush_why[3]) / fr, double(after.flush_why[4] - before.flush_why[4]) / fr,
                    double(after.flush_why[5] - before.flush_why[5]) / fr, double(after.flush_why[6] - before.flush_why[6]) / fr);
        std::printf("        draws without the early-Z depth write: late Z %.0f, no depth test %.0f, no depth write %.0f, alpha test never rejects %.0f\n",
                    per(&RenderStats::ez_late), per(&RenderStats::ez_no_depth_test), per(&RenderStats::ez_no_depth_write), per(&RenderStats::ez_alpha_never_rejects));
        std::fflush(stdout);
    }
    if (verify) std::printf("verify: %s (%d of %d loops differ from the first)\n", mismatches ? "FAILED" : "ok", mismatches, loops - 1);
    return mismatches == 0;
}

}  // namespace gcrecomp::gp::record
