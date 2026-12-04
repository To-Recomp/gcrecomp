// SPDX-License-Identifier: MIT
//
// GCRECOMP_BENCH reporter: see include/gcrecomp/bench.h and docs/BENCHMARK.md.
#include "gcrecomp/bench.h"
#include "gp_pipeline.h"
#include "gp_queue.h"
#include "gcrecomp/vi.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <cstdlib>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "gcrecomp/gp/gp.h"
#include "gcrecomp/runtime.h"
#include "gcrecomp/threads.h"

#if defined(__linux__)
#include <dirent.h>
#include <unistd.h>
#endif

namespace gcrecomp::bench {

namespace {

using Clock = std::chrono::steady_clock;

struct Sample {
    double t = 0;
    uint64_t presented = 0, retraces = 0, dispatch = 0, memops = 0, draws = 0, verts = 0, idle_ns = 0;
    gp::RenderStats render;
    gp::pipeline::Counters pipe;
    gp::queue::Counters queue;
    std::map<std::string, double> cpu;  // CPU seconds per thread name
};

double clock_ticks() {
#if defined(__linux__)
    static const double hz = double(sysconf(_SC_CLK_TCK));
    return hz;
#else
    return 100.0;
#endif
}

// CPU seconds used so far by every thread of the process, summed by thread name (Linux: /proc/self/task/*/stat).
// The guest runs on the thread that called the entry point (named after the executable) and on host threads the
// scheduler creates for guest threads; the SDL audio, GL driver and reporter threads have their own names.
std::map<std::string, double> thread_cpu() {
    std::map<std::string, double> out;
#if defined(__linux__)
    DIR* d = opendir("/proc/self/task");
    if (!d) return out;
    while (dirent* e = readdir(d)) {
        if (e->d_name[0] == '.') continue;
        char path[96];
        std::snprintf(path, sizeof path, "/proc/self/task/%s/stat", e->d_name);
        std::FILE* f = std::fopen(path, "r");
        if (!f) continue;
        char line[1024];
        const bool ok = std::fgets(line, sizeof line, f) != nullptr;
        std::fclose(f);
        if (!ok) continue;
        // pid (comm) state ... : comm may hold blanks and parentheses, so split at the last ')'.
        char* open = std::strchr(line, '(');
        char* close = std::strrchr(line, ')');
        if (!open || !close) continue;
        std::string comm(open + 1, close);
        unsigned long long ut = 0, st = 0;
        // After ") ": state(3) ppid pgrp session tty tpgid flags minflt cminflt majflt cmajflt utime(14) stime(15)
        if (std::sscanf(close + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &ut, &st) != 2) continue;
        out[comm] += double(ut + st) / clock_ticks();
    }
    closedir(d);
#endif
    return out;
}

Sample take(Clock::time_point t0) {
    Sample s;
    s.t = std::chrono::duration<double>(Clock::now() - t0).count();
    s.presented = gp::frames_presented();
    s.retraces = sched::retrace_count();
    s.dispatch = last_dispatch(nullptr, nullptr);
    s.memops = g_mem_ops;
    s.draws = gp::stats().draws;
    s.verts = gp::stats().vertices;
    s.render = gp::render_stats();
    s.pipe = gp::pipeline::counters();
    s.queue = gp::queue::counters();
    s.idle_ns = sched::idle_ns();
    s.cpu = thread_cpu();
    return s;
}

std::string human(double v) {
    char b[32];
    if (v >= 1e9) std::snprintf(b, sizeof b, "%.2fG", v / 1e9);
    else if (v >= 1e6) std::snprintf(b, sizeof b, "%.2fM", v / 1e6);
    else if (v >= 1e3) std::snprintf(b, sizeof b, "%.1fK", v / 1e3);
    else std::snprintf(b, sizeof b, "%.0f", v);
    return b;
}

// The field rate the guest programmed into the VI (what retrace= should read, up to host scheduling).
double vi_hz() { return 1e9 / double(vi::retrace_timer().period().count()); }

// The wall clock (UTC, HH:MM:SS) of the line: the diagnostic bundles (F10) are named with the same clock, so a dip in fps and
// the picture the player saw can be matched.
std::string utc_clock() {
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
#if defined(_WIN32)
    gmtime_s(&tm, &now);
#else
    gmtime_r(&now, &tm);
#endif
    char b[16];
    std::strftime(b, sizeof b, "%H:%M:%S", &tm);
    return b;
}

void report(const Sample& a, const Sample& b) {
    const double dt = b.t - a.t;
    if (dt <= 0) return;
    double cpu_total = 0;
    std::string threads;
    for (const auto& [name, v] : b.cpu) {
        const auto it = a.cpu.find(name);
        const double d = v - (it == a.cpu.end() ? 0.0 : it->second);
        cpu_total += d;
        if (d / dt >= 0.01) {
            char t[64];
            std::snprintf(t, sizeof t, "%s%s:%.0f%%", threads.empty() ? "" : ",", name.c_str(), 100.0 * d / dt);
            threads += t;
        }
    }
    const double idle = double(b.idle_ns - a.idle_ns) * 1e-9;
    std::fprintf(stderr,
                 "[bench] t=%.1f fps=%.2f retrace=%.2f vi_hz=%.2f presented=%llu retraces=%llu dispatch=%s/s memops=%s/s draws=%llu verts=%llu "
                 "texdec=%llu texdec_indexed=%llu textexels=%llu texhash=%llu texhash_bytes=%s efbmem=%llu efbmem_px=%s efbgpu=%llu efbgpu_hits=%llu efbflush=%llu efbguard=%llu "
                 "gldraws=%llu batches=%llu batched=%llu direct=%llu replayed=%llu earlyprog=%llu flush_state=%llu flush_tex=%llu flush_prog=%llu flush_size=%llu flush_overlap=%llu flush_direct=%llu flush_other=%llu "
                 "ez_late=%llu ez_notest=%llu ez_nowrite=%llu ez_noreject=%llu apply_ms=%.0f add_ms=%.0f flush_ms=%.0f "
                 "parse_ms=%.0f draw_ms=%.0f readback_ms=%.0f swap_ms=%.0f pipe_full_ms=%.0f pipe_sync_ms=%.0f pipe_syncs=%llu pipe_mb=%.1f q_full_ms=%.0f q_mb=%.1f cpu=%.0f%% idle=%.0f%% threads=%s blended=%llu tevstages=%llu clock=%s\n",
                 b.t, double(b.presented - a.presented) / dt, double(b.retraces - a.retraces) / dt, vi_hz(), (unsigned long long)b.presented,
                 (unsigned long long)b.retraces, human(double(b.dispatch - a.dispatch) / dt).c_str(),
                 human(double(b.memops - a.memops) / dt).c_str(), (unsigned long long)(b.draws - a.draws),
                 (unsigned long long)(b.verts - a.verts), (unsigned long long)(b.render.tex_decodes - a.render.tex_decodes),
                 (unsigned long long)(b.render.tex_indexed_decodes - a.render.tex_indexed_decodes),
                 (unsigned long long)(b.render.tex_decoded_texels - a.render.tex_decoded_texels),
                 (unsigned long long)(b.render.tex_validations - a.render.tex_validations),
                 human(double(b.render.tex_validated_bytes - a.render.tex_validated_bytes)).c_str(),
                 (unsigned long long)(b.render.efb_copies_memory - a.render.efb_copies_memory),
                 human(double(b.render.efb_copy_pixels - a.render.efb_copy_pixels)).c_str(),
                 (unsigned long long)(b.render.efb_gpu_copies - a.render.efb_gpu_copies), (unsigned long long)(b.render.efb_gpu_hits - a.render.efb_gpu_hits),
                 (unsigned long long)(b.render.efb_flushes - a.render.efb_flushes), (unsigned long long)(b.render.efb_guard_hits - a.render.efb_guard_hits),
                 (unsigned long long)(b.render.gl_draws - a.render.gl_draws), (unsigned long long)(b.render.batches - a.render.batches),
                 (unsigned long long)(b.render.draws_batched - a.render.draws_batched), (unsigned long long)(b.render.draws_direct - a.render.draws_direct),
                 (unsigned long long)(b.render.draws_replayed - a.render.draws_replayed), (unsigned long long)(b.render.draws_early_program - a.render.draws_early_program),
                 (unsigned long long)(b.render.flush_why[0] - a.render.flush_why[0]), (unsigned long long)(b.render.flush_why[1] - a.render.flush_why[1]),
                 (unsigned long long)(b.render.flush_why[2] - a.render.flush_why[2]), (unsigned long long)(b.render.flush_why[3] - a.render.flush_why[3]),
                 (unsigned long long)(b.render.flush_why[4] - a.render.flush_why[4]), (unsigned long long)(b.render.flush_why[5] - a.render.flush_why[5]),
                 (unsigned long long)(b.render.flush_why[6] - a.render.flush_why[6]),
                 (unsigned long long)(b.render.ez_late - a.render.ez_late), (unsigned long long)(b.render.ez_no_depth_test - a.render.ez_no_depth_test),
                 (unsigned long long)(b.render.ez_no_depth_write - a.render.ez_no_depth_write),
                 (unsigned long long)(b.render.ez_alpha_never_rejects - a.render.ez_alpha_never_rejects),
                 double(b.render.apply_ns - a.render.apply_ns) * 1e-6 / dt, double(b.render.add_ns - a.render.add_ns) * 1e-6 / dt,
                 double(b.render.flush_ns - a.render.flush_ns) * 1e-6 / dt,
                 double(b.render.parse_ns - a.render.parse_ns) * 1e-6 / dt, double(b.render.draw_ns - a.render.draw_ns) * 1e-6 / dt,
                 double(b.render.readback_ns - a.render.readback_ns) * 1e-6 / dt, double(b.render.swap_ns - a.render.swap_ns) * 1e-6 / dt,
                 double(b.pipe.full_ns - a.pipe.full_ns) * 1e-6 / dt, double(b.pipe.sync_ns - a.pipe.sync_ns) * 1e-6 / dt,
                 (unsigned long long)(b.pipe.syncs - a.pipe.syncs), double(b.pipe.bytes - a.pipe.bytes) / dt * 1e-6,
                 double(b.queue.full_ns - a.queue.full_ns) * 1e-6 / dt, double(b.queue.bytes - a.queue.bytes) / dt * 1e-6,
                 100.0 * cpu_total / dt,
                 100.0 * idle / dt, threads.c_str(), (unsigned long long)(b.render.draws_blended - a.render.draws_blended),
                 (unsigned long long)(b.render.draw_tev_stages - a.render.draw_tev_stages), utc_clock().c_str());
}

}  // namespace

void start() {
    static bool started = false;
    const char* env = std::getenv("GCRECOMP_BENCH");
    if (started || !env || !*env) return;
    started = true;
    g_timing = true;
    double interval = std::atof(env);
    if (interval <= 0) interval = 1;
    std::thread([interval] {
        const auto t0 = Clock::now();
        Sample prev = take(t0);
        for (;;) {
            std::this_thread::sleep_for(std::chrono::duration<double>(interval));
            Sample cur = take(t0);
            report(prev, cur);
            prev = std::move(cur);
        }
    }).detach();
}

}  // namespace gcrecomp::bench
