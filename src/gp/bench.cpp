// SPDX-License-Identifier: MIT
//
// GCRECOMP_BENCH reporter: see include/gcrecomp/bench.h and docs/BENCHMARK.md.
#include "gcrecomp/bench.h"
#include "gp_pipeline.h"
#include "gp_queue.h"
#include "gp_internal.h"
#include "gcrecomp/vi.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "frame_pacing.h"
#include "gcrecomp/gp/gp.h"
#include "gcrecomp/runtime.h"
#include "gcrecomp/threads.h"
#include "gp_guard.h"

#if defined(__linux__)
#include <dirent.h>
#include <unistd.h>
#endif

namespace gcrecomp::bench {

namespace frames {
namespace {

constexpr size_t kMarks = 1 << 14;  // 4 KB steps: 64 MB of stream, far more than the ring holds
std::atomic<uint64_t> g_mark_len[kMarks], g_mark_ns[kMarks];
std::atomic<uint64_t> g_marks{0};

struct Rec {
    uint64_t t_prev_end = 0, t_end = 0, parse_first = 0, parse_end = 0, gl_first = 0, gl_end = 0, swap_end = 0, wait_ns = 0;
};
constexpr int kRecs = 256;
Rec g_recs[kRecs];
uint64_t g_n = 0;
uint64_t g_prev_end = 0, g_prev_sync = 0;
std::mutex g_recs_mu;  // present()/swapped() on the GL thread, text() on whichever thread finishes a diagnostic bundle

struct Sums {
    std::atomic<uint64_t> frames{0}, guest{0}, wait{0}, parse{0}, gl{0}, overlap{0}, ahead{0}, swap{0}, lat{0};
} g_sums;

// When the guest had written the stream up to `len` (the first mark at or after it); 0 when the mark is gone or not yet there.
uint64_t time_of(uint64_t len) {
    const uint64_t n = g_marks.load(std::memory_order_acquire);
    uint64_t lo = n > kMarks ? n - kMarks : 0, hi = n;  // first index in [lo, n) whose length >= len
    while (lo < hi) {
        const uint64_t mid = lo + (hi - lo) / 2;
        if (g_mark_len[mid % kMarks].load(std::memory_order_relaxed) >= len) hi = mid;
        else lo = mid + 1;
    }
    return lo < n ? g_mark_ns[lo % kMarks].load(std::memory_order_relaxed) : 0;
}

}  // namespace

// ---- Frame pacing (frame_pacing.h): rings of the events, and the sums the `[pace]` line reports.
namespace {
constexpr size_t kRetraces = 512, kWaits = 2048;
std::atomic<uint64_t> g_retrace_at[kRetraces];
std::atomic<uint64_t> g_retrace_n{0};
std::atomic<uint64_t> g_wait_from[kWaits], g_wait_to[kWaits];
std::atomic<uint64_t> g_wait_n{0};
std::atomic<uint64_t> g_retrace_ops[kRetraces], g_wait_ops[kWaits];   // the guest's memory-operation counter (g_mem_ops) at each retrace / end of a GXDrawDone call
std::atomic<uint64_t> g_retrace_sync[kRetraces], g_wait_sync[kWaits]; // the same for the time the guest spent waiting for the render pipeline (pipeline counters().sync_ns)
uint64_t g_start_ns = 0;                                              // bench::now_ns() at start(): the `t` of the [frame] lines
constexpr size_t kIdles = 2048;
std::atomic<uint64_t> g_idle_from[kIdles], g_idle_to[kIdles];
std::atomic<uint64_t> g_idle_n{0};
std::atomic<uint64_t> g_dvd_n{0}, g_dvd_actual{0}, g_dvd_old{0};
uint64_t g_pace_prev_end = 0;  // the end of the previous frame's commands: touched by the GL thread only
// Written by the GL thread; the reporter reads them (maxima are taken and cleared by the reporter).
struct PaceSums {
    std::atomic<uint64_t> frames{0}, interval{0}, work{0}, wait{0}, over{0}, late{0}, lag{0}, idle{0}, work_max{0}, interval_max{0};
} g_pace;

void add(std::atomic<uint64_t>& a, uint64_t v) { a.store(a.load(std::memory_order_relaxed) + v, std::memory_order_relaxed); }

// Copies the last `max` entries of a ring in the order they were written (oldest first).
template <typename F>
size_t last_entries(uint64_t written, size_t ring, size_t max, F&& get) {
    const size_t n = size_t(std::min<uint64_t>(written, std::min(ring, max)));
    for (size_t i = 0; i < n; ++i) get(i, written - n + i);
    return n;
}

void pace(uint64_t end_ns, uint64_t presented_ns) {
    if (!end_ns) return;
    const uint64_t prev = g_pace_prev_end;
    g_pace_prev_end = end_ns;
    uint64_t r_ops[kRetraces], w_ops[kWaits], r_sync[kRetraces], w_sync[kWaits];
    uint64_t retraces[kRetraces];
    pacing::Wait waits[kWaits];
    const size_t nr = last_entries(g_retrace_n.load(std::memory_order_acquire), kRetraces, kRetraces, [&](size_t i, uint64_t k) {
        retraces[i] = g_retrace_at[k % kRetraces].load(std::memory_order_relaxed);
        r_ops[i] = g_retrace_ops[k % kRetraces].load(std::memory_order_relaxed);
        r_sync[i] = g_retrace_sync[k % kRetraces].load(std::memory_order_relaxed);
    });
    const size_t nw = last_entries(g_wait_n.load(std::memory_order_acquire), kWaits, kWaits, [&](size_t i, uint64_t k) {
        waits[i] = {g_wait_from[k % kWaits].load(std::memory_order_relaxed), g_wait_to[k % kWaits].load(std::memory_order_relaxed)};
        w_ops[i] = g_wait_ops[k % kWaits].load(std::memory_order_relaxed);
        w_sync[i] = g_wait_sync[k % kWaits].load(std::memory_order_relaxed);
    });
    pacing::Wait idles[kIdles];
    const size_t ni = last_entries(g_idle_n.load(std::memory_order_acquire), kIdles, kIdles, [&](size_t i, uint64_t k) {
        idles[i] = {g_idle_from[k % kIdles].load(std::memory_order_relaxed), g_idle_to[k % kIdles].load(std::memory_order_relaxed)};
    });
    const pacing::Frame f = pacing::frame(prev, end_ns, presented_ns, retraces, nr, waits, nw, idles, ni);
    if (!f.ok) return;
    const uint64_t period = uint64_t(vi::retrace_timer().period().count());
    add(g_pace.frames, 1);
    add(g_pace.interval, f.interval);
    add(g_pace.work, f.work);
    add(g_pace.wait, f.wait);
    add(g_pace.lag, f.lag);
    add(g_pace.idle, f.idle);
    if (f.work > period) add(g_pace.over, 1);                // the frame's work did not fit in one retrace period
    if (f.interval * 2 >= period * 3) add(g_pace.late, 1);  // a frame that took at least one and a half periods: it was shown a retrace late
    if (f.work > g_pace.work_max.load(std::memory_order_relaxed)) g_pace.work_max.store(f.work, std::memory_order_relaxed);
    if (f.interval > g_pace.interval_max.load(std::memory_order_relaxed)) g_pace.interval_max.store(f.interval, std::memory_order_relaxed);
    // [frame]: the late frames (work over a period), and one ordinary frame a second, with what the guest did in them: `busy` is the guest's wall time (work - wait - idle) and
    // `ops` the memory operations it executed between the retrace that released it and the end of the frame's commands (a measure of the guest's own work). A late frame whose
    // busy time per operation is much longer than an ordinary one's lost time to something other than the game's code (the host or the system).
    {
        static uint64_t second = ~0ull, late_printed = 0;
        static bool baseline_printed = false;
        const uint64_t sec = (end_ns - g_start_ns) / 1000000000ull;
        if (sec != second) { second = sec; late_printed = 0; baseline_printed = false; }
        const bool late_frame = f.work > period;
        if ((late_frame && late_printed < 6) || (!late_frame && !baseline_printed)) {
            const size_t ri = size_t(std::upper_bound(retraces, retraces + nr, prev) - retraces);
            size_t wi = 0;
            uint64_t best = ~0ull;
            for (size_t i = 0; i < nw; ++i) {
                const uint64_t d = waits[i].enter > end_ns ? waits[i].enter - end_ns : end_ns - waits[i].enter;
                if (d < best) { best = d; wi = i; }
            }
            if (ri < nr && nw && best < 2000000ull) {
                std::fprintf(stderr, "[frame] t=%.3f %s work=%.2f busy=%.2f wait=%.2f idle=%.2f iv=%.2f ops=%llu sync=%.2f\n", double(end_ns - g_start_ns) * 1e-9,
                             late_frame ? "late" : "ok", double(f.work) * 1e-6, double(f.work - f.wait - f.idle) * 1e-6, double(f.wait) * 1e-6, double(f.idle) * 1e-6,
                             double(f.interval) * 1e-6, (unsigned long long)(w_ops[wi] - r_ops[ri]), double(w_sync[wi] - r_sync[ri]) * 1e-6);
                if (late_frame) ++late_printed; else baseline_printed = true;
            }
        }
    }
}
}  // namespace

void on_retrace(uint64_t at_ns) {
    const uint64_t i = g_retrace_n.load(std::memory_order_relaxed);
    g_retrace_at[i % kRetraces].store(at_ns, std::memory_order_relaxed);
    g_retrace_ops[i % kRetraces].store(g_mem_ops, std::memory_order_relaxed);
    g_retrace_sync[i % kRetraces].store(gcrecomp::gp::pipeline::counters().sync_ns, std::memory_order_relaxed);
    g_retrace_n.store(i + 1, std::memory_order_release);
}

void on_draw_done(uint64_t from_ns, uint64_t to_ns) {
    const uint64_t i = g_wait_n.load(std::memory_order_relaxed);
    g_wait_from[i % kWaits].store(from_ns, std::memory_order_relaxed);
    g_wait_to[i % kWaits].store(to_ns, std::memory_order_relaxed);
    g_wait_ops[i % kWaits].store(g_mem_ops, std::memory_order_relaxed);
    g_wait_sync[i % kWaits].store(gcrecomp::gp::pipeline::counters().sync_ns, std::memory_order_relaxed);
    g_wait_n.store(i + 1, std::memory_order_release);
    rip_note_thread();
}


uint64_t last_retrace_ns() {
    const uint64_t n = g_retrace_n.load(std::memory_order_acquire);
    return n ? g_retrace_at[(n - 1) % kRetraces].load(std::memory_order_relaxed) : 0;
}

uint64_t last_draw_done_ns() {
    const uint64_t n = g_wait_n.load(std::memory_order_acquire);
    return n ? g_wait_to[(n - 1) % kWaits].load(std::memory_order_relaxed) : 0;
}

uint64_t start_ns() { return g_start_ns; }
void on_idle(uint64_t from_ns, uint64_t to_ns) {
    const uint64_t i = g_idle_n.load(std::memory_order_relaxed);
    g_idle_from[i % kIdles].store(from_ns, std::memory_order_relaxed);
    g_idle_to[i % kIdles].store(to_ns, std::memory_order_relaxed);
    g_idle_n.store(i + 1, std::memory_order_release);
}

namespace {
struct SleepTotal {
    uint64_t count = 0, ns = 0;
};
std::mutex g_sleep_mu;
std::map<uint64_t, SleepTotal> g_sleeps;  // key: queue << 32 | caller
}  // namespace

void on_sleep(uint32_t queue, uint32_t caller, uint64_t from_ns, uint64_t to_ns) {
    std::lock_guard<std::mutex> lk(g_sleep_mu);
    SleepTotal& t = g_sleeps[(uint64_t(queue) << 32) | caller];
    ++t.count;
    t.ns += to_ns > from_ns ? to_ns - from_ns : 0;
}

std::string waits_text(size_t top) {
    std::vector<std::pair<uint64_t, SleepTotal>> v;
    {
        std::lock_guard<std::mutex> lk(g_sleep_mu);
        v.assign(g_sleeps.begin(), g_sleeps.end());
        g_sleeps.clear();
    }
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second.ns > b.second.ns; });
    std::string out;
    char b[96];
    for (size_t i = 0; i < v.size() && i < top; ++i) {
        std::snprintf(b, sizeof b, "%s%08X<%08X:%llux%.1f", i ? " " : "", unsigned(v[i].first >> 32), unsigned(v[i].first & 0xFFFFFFFFu),
                      (unsigned long long)v[i].second.count, double(v[i].second.ns) * 1e-6);
        out += b;
    }
    return out;
}

namespace {
std::mutex g_idle_mu;
std::map<std::array<uint32_t, 3>, SleepTotal> g_idle_sites;
}  // namespace

void on_idle_sites(const IdleSite* sites, int n, uint64_t ns) {
    std::lock_guard<std::mutex> lk(g_idle_mu);
    for (int i = 0; i < n; ++i) {
        SleepTotal& t = g_idle_sites[{sites[i].queue, sites[i].lr, sites[i].up}];
        ++t.count;
        t.ns += ns;
    }
}

std::string idle_text(size_t top) {
    std::vector<std::pair<std::array<uint32_t, 3>, SleepTotal>> v;
    {
        std::lock_guard<std::mutex> lk(g_idle_mu);
        v.assign(g_idle_sites.begin(), g_idle_sites.end());
        g_idle_sites.clear();
    }
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second.ns > b.second.ns; });
    std::string out;
    char b[112];
    for (size_t i = 0; i < v.size() && i < top; ++i) {
        std::snprintf(b, sizeof b, "%s%08X<%08X<%08X:%llux%.1f", i ? " " : "", unsigned(v[i].first[0]), unsigned(v[i].first[1]), unsigned(v[i].first[2]),
                      (unsigned long long)v[i].second.count, double(v[i].second.ns) * 1e-6);
        out += b;
    }
    return out;
}

void on_dvd(uint64_t actual_ns, uint64_t old_ns) {
    g_dvd_n.fetch_add(1, std::memory_order_relaxed);
    g_dvd_actual.fetch_add(actual_ns, std::memory_order_relaxed);
    g_dvd_old.fetch_add(old_ns, std::memory_order_relaxed);
}

void pace_snapshot(uint64_t* out13) {
    const std::atomic<uint64_t>* a[8] = {&g_pace.frames, &g_pace.interval, &g_pace.work, &g_pace.wait, &g_pace.over, &g_pace.late, &g_pace.lag, &g_pace.idle};
    for (int i = 0; i < 8; ++i) out13[i] = a[i]->load(std::memory_order_relaxed);
    out13[8] = g_pace.work_max.exchange(0, std::memory_order_relaxed);
    out13[9] = g_pace.interval_max.exchange(0, std::memory_order_relaxed);
    out13[10] = g_dvd_n.load(std::memory_order_relaxed);
    out13[11] = g_dvd_actual.load(std::memory_order_relaxed);
    out13[12] = g_dvd_old.load(std::memory_order_relaxed);
}

void write_mark(uint64_t len) {
    const uint64_t i = g_marks.load(std::memory_order_relaxed);
    g_mark_len[i % kMarks].store(len, std::memory_order_relaxed);
    g_mark_ns[i % kMarks].store(now_ns(), std::memory_order_relaxed);
    g_marks.store(i + 1, std::memory_order_release);
}

void present(const Stamp& s, uint64_t sync_ns) {
    const uint64_t gl_end = now_ns();
    std::lock_guard<std::mutex> lock(g_recs_mu);
    Rec r;
    r.t_end = s.stream_end ? time_of(s.stream_end) : 0;
    r.parse_first = s.parse_first, r.parse_end = s.parse_end, r.gl_first = s.gl_first, r.gl_end = gl_end;
    r.t_prev_end = g_prev_end;
    r.wait_ns = sync_ns - g_prev_sync;
    g_prev_sync = sync_ns;
    if (r.t_end) g_prev_end = r.t_end;
    // The guest's mark is made just after the bytes are published, so a parse thread that was waiting for them can have the copy
    // a little before the mark's time: that is no lag (clamped to 0).
    if (r.t_end && r.t_prev_end && r.parse_end && r.gl_first) {
        auto add = [](std::atomic<uint64_t>& a, uint64_t v) { a.store(a.load(std::memory_order_relaxed) + v, std::memory_order_relaxed); };
        auto pos = [](uint64_t a, uint64_t b) { return a > b ? a - b : uint64_t(0); };  // a - b, not below 0
        add(g_sums.frames, 1);
        add(g_sums.guest, std::min<uint64_t>(pos(r.t_end, r.t_prev_end), 1000000000ull));  // a load or a pause is not a frame: capped at 1 s
        add(g_sums.wait, r.wait_ns);
        add(g_sums.parse, pos(r.parse_end, r.t_end));
        add(g_sums.gl, pos(gl_end, r.parse_end));
        const uint64_t p_span = pos(r.parse_end, r.parse_first), g_span = pos(gl_end, r.gl_first);
        const uint64_t union_span = pos(std::max(gl_end, r.parse_end), std::min(r.parse_first, r.gl_first));
        add(g_sums.overlap, pos(p_span + g_span, union_span));
        add(g_sums.ahead, pos(r.t_end, r.parse_first));
        add(g_sums.lat, pos(gl_end, r.t_end));
    }
    pace(r.parse_end, gl_end);
    g_recs[g_n++ % kRecs] = r;
}

void swapped() {
    std::lock_guard<std::mutex> lock(g_recs_mu);
    if (g_n == 0) return;
    Rec& r = g_recs[(g_n - 1) % kRecs];
    r.swap_end = now_ns();
    const uint64_t d = r.swap_end - r.gl_end;
    g_sums.swap.store(g_sums.swap.load(std::memory_order_relaxed) + d, std::memory_order_relaxed);
}

void snapshot(uint64_t* out) {
    const std::atomic<uint64_t>* a[9] = {&g_sums.frames, &g_sums.guest, &g_sums.wait, &g_sums.parse, &g_sums.gl, &g_sums.overlap, &g_sums.ahead,
                                         &g_sums.swap, &g_sums.lat};
    for (int i = 0; i < 9; ++i) out[i] = a[i]->load(std::memory_order_relaxed);
}

std::string text() {
    std::lock_guard<std::mutex> lock(g_recs_mu);
    std::string out = "[TIMELINE] the last frames; times in ms from the end of the previous frame's commands (guest), g=guest wrote the frame's last command, "
                      "p0/p1 = the parse thread's first and last command of the frame, l0/l1 = the GL thread's first draw and its submit before the swap, "
                      "s = swap returned, wait = the guest's wait in syncs\n";
    const uint64_t n = g_n, first = n > 128 ? n - 128 : 0;
    char b[256];
    for (uint64_t i = first; i < n; ++i) {
        const Rec& r = g_recs[i % kRecs];
        if (!r.t_end || !r.t_prev_end) continue;
        const double o = double(r.t_prev_end);
        auto ms = [&](uint64_t t) { return t ? (double(t) - o) * 1e-6 : 0.0; };
        std::snprintf(b, sizeof b, "[TIMELINE] g=%.2f p0=%.2f p1=%.2f l0=%.2f l1=%.2f s=%.2f wait=%.2f\n", ms(r.t_end), ms(r.parse_first), ms(r.parse_end),
                      ms(r.gl_first), ms(r.gl_end), ms(r.swap_end), double(r.wait_ns) * 1e-6);
        out += b;
    }
    return out;
}

}  // namespace frames

namespace {

using Clock = std::chrono::steady_clock;

struct Sample {
    double t = 0;
    uint64_t presented = 0, retraces = 0, dispatch = 0, memops = 0, draws = 0, verts = 0, idle_ns = 0, gpulight = 0, gpulight_fb = 0, xf[6] = {};
    gp::RenderStats render;
    gp::pipeline::Counters pipe;
    gp::queue::Counters queue;
    uint64_t fr[9] = {};  // frames::g_sums
    uint64_t pace[13] = {};  // frames::g_pace (the two maxima are for the interval since the last sample)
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
    s.gpulight = gp::stats().gpu_light_draws;
    s.gpulight_fb = gp::stats().gpu_light_fallback_draws;
    {
        const gp::Stats& st = gp::stats();
        const uint64_t v[6] = {st.gpu_xform_draws, st.gpu_xform_fallback_draws, st.gpu_xform_fb_matrix_index, st.gpu_xform_fb_tex_matrix_index, st.gpu_xform_fb_primitive, st.gpu_xform_fb_other};
        for (int i = 0; i < 6; ++i) s.xf[i] = v[i];
    }
    s.render = gp::render_stats();
    s.pipe = gp::pipeline::counters();
    s.queue = gp::queue::counters();
    frames::snapshot(s.fr);
    frames::pace_snapshot(s.pace);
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
    // Per-frame averages of the timeline (bench.h, frames::): milliseconds per presented frame.
    auto crit = [&](int i) { return b.fr[0] > a.fr[0] ? double(b.fr[i] - a.fr[i]) * 1e-6 / double(b.fr[0] - a.fr[0]) : 0.0; };
    std::fprintf(stderr,
                 "[bench] t=%.1f fps=%.2f retrace=%.2f vi_hz=%.2f presented=%llu retraces=%llu dispatch=%s/s memops=%s/s draws=%llu verts=%llu "
                 "texdec=%llu texdec_indexed=%llu textexels=%llu texhash=%llu texhash_bytes=%s efbmem=%llu efbmem_px=%s efbgpu=%llu efbgpu_hits=%llu efbflush=%llu efbguard=%llu "
                 "gldraws=%llu batches=%llu batched=%llu direct=%llu replayed=%llu earlyprog=%llu flush_state=%llu flush_tex=%llu flush_prog=%llu flush_size=%llu flush_overlap=%llu flush_direct=%llu flush_other=%llu "
                 "ez_late=%llu ez_notest=%llu ez_nowrite=%llu ez_noreject=%llu apply_ms=%.0f add_ms=%.0f flush_ms=%.0f "
                 "parse_ms=%.0f draw_ms=%.0f readback_ms=%.0f swap_ms=%.0f pipe_full_ms=%.0f pipe_sync_ms=%.0f pipe_syncs=%llu pipe_mb=%.1f q_full_ms=%.0f q_mb=%.1f cpu=%.0f%% idle=%.0f%% threads=%s blended=%llu tevstages=%llu gpulight_draws=%llu gpulight_fallback_draws=%llu gpuxform_draws=%llu gpuxform_fallback_draws=%llu gpuxform_fb_matrix_index=%llu gpuxform_fb_tex_matrix_index=%llu gpuxform_fb_primitive=%llu gpuxform_fb_other=%llu gpu_ms=%.2f ring_waits=%llu ringwait_ms=%.1f crit_frames=%llu crit_guest_ms=%.2f crit_wait_ms=%.2f crit_parse_ms=%.2f crit_gl_ms=%.2f overlap_ms=%.2f ahead_ms=%.2f crit_swap_ms=%.2f crit_lat_ms=%.2f clock=%s\n",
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
                 (unsigned long long)(b.render.draw_tev_stages - a.render.draw_tev_stages), (unsigned long long)(b.gpulight - a.gpulight), (unsigned long long)(b.gpulight_fb - a.gpulight_fb),
                 (unsigned long long)(b.xf[0] - a.xf[0]), (unsigned long long)(b.xf[1] - a.xf[1]), (unsigned long long)(b.xf[2] - a.xf[2]), (unsigned long long)(b.xf[3] - a.xf[3]), (unsigned long long)(b.xf[4] - a.xf[4]), (unsigned long long)(b.xf[5] - a.xf[5]),
                 (b.render.gpu_frames > a.render.gpu_frames ? double(b.render.gpu_ns - a.render.gpu_ns) * 1e-6 / double(b.render.gpu_frames - a.render.gpu_frames) : 0.0),
                 (unsigned long long)(b.render.ring_waits - a.render.ring_waits), double(b.render.ring_wait_ns - a.render.ring_wait_ns) * 1e-6 / dt, (unsigned long long)(b.fr[0] - a.fr[0]), crit(1), crit(2), crit(3),
                 crit(4), crit(5), crit(6), crit(7), crit(8), utc_clock().c_str());
    // Where the time of a frame goes (frame_pacing.h), per frame in ms: iv = from the end of the previous frame's commands to this one's, work = from the
    // retrace that released the guest to the end of the commands, wait = of which in GXDrawDone (the renderer behind), idle = of which every guest thread was blocked (waiting for a retrace or an alarm), busy = the
    // rest (the guest running, or blocked inside the host: syncs, memory-card reads), lag = from the end of the commands to the frame being presented; over = frames whose work exceeded one retrace period, late = frames
    // that took 1.5 periods or more; wmax and ivmax are the longest work and interval of the second; dvd = the DVD callbacks that ran in the second, dvd_ms their mean time from the read being queued, dvd_old_ms what
    // it would have been had they waited for the next retrace (the old behaviour).
    // Who slept on which queue, and for how long (os_sleep_thread): `queue<caller:sleeps x total ms`, the longest first. For the VI retrace queue the caller
    // is the place in the game that called VIWaitForRetrace.
    if (const std::string w = frames::waits_text(8); !w.empty()) std::fprintf(stderr, "[wait] t=%.1f %s\n", b.t, w.c_str());
    // Where the guest threads were asleep while every one was (the scheduler's idle wait): `queue<lr<up:intervals x ms`, the longest first.
    if (const std::string w = frames::idle_text(8); !w.empty()) std::fprintf(stderr, "[idle] t=%.1f %s\n", b.t, w.c_str());
    const uint64_t pn = b.pace[0] - a.pace[0];
    if (pn) {
        auto per = [&](int i) { return double(b.pace[i] - a.pace[i]) * 1e-6 / double(pn); };
        std::fprintf(stderr, "[pace] t=%.1f period=%.2f frames=%llu iv=%.2f work=%.2f wait=%.2f idle=%.2f busy=%.2f lag=%.2f over=%llu late=%llu wmax=%.2f ivmax=%.2f dvd=%llu dvd_ms=%.2f dvd_old_ms=%.2f\n", b.t,
                     1e3 / vi_hz(), (unsigned long long)pn, per(1), per(2), per(3), per(7), per(2) - per(3) - per(7), per(6), (unsigned long long)(b.pace[4] - a.pace[4]),
                     (unsigned long long)(b.pace[5] - a.pace[5]), double(b.pace[8]) * 1e-6, double(b.pace[9]) * 1e-6,
                     (unsigned long long)(b.pace[10] - a.pace[10]), b.pace[10] > a.pace[10] ? double(b.pace[11] - a.pace[11]) * 1e-6 / double(b.pace[10] - a.pace[10]) : 0.0,
                     b.pace[10] > a.pace[10] ? double(b.pace[12] - a.pace[12]) * 1e-6 / double(b.pace[10] - a.pace[10]) : 0.0);
    }
}

}  // namespace

void start() {
    static bool started = false;
    const char* env = std::getenv("GCRECOMP_BENCH");
    if (started || !env || !*env) return;
    started = true;
    enable_timing();
    frames::g_start_ns = now_ns();
    gp::pipeline::set_write_hook(&frames::write_mark);
    frames::retrace_hook = &frames::on_retrace;
    frames::draw_done_hook = &frames::on_draw_done;
    frames::idle_hook = &frames::on_idle;
    frames::dvd_hook = &frames::on_dvd;
    frames::sleep_hook = &frames::on_sleep;
    frames::idle_sites_hook = &frames::on_idle_sites;
    if (const char* rip = std::getenv("GCRECOMP_BENCH_RIP"); rip && *rip) rip_start(std::atof(rip));
    gp::g_timeline_text = &frames::text;
    double interval = std::atof(env);
    if (interval <= 0) interval = 1;
    std::thread([interval] {
        const auto t0 = Clock::now();
        Sample prev = take(t0);
        for (;;) {
            std::this_thread::sleep_for(std::chrono::duration<double>(interval));
            Sample cur = take(t0);
            report(prev, cur);
            static uint64_t guard_hits = 0;   // stores that waited for the GL thread (gp_guard.h), per interval
            const uint64_t hits = gp::sguard::hits();
            std::fprintf(stderr, "[sguard] t=%.1f stalls=%llu dropped=%llu\n", cur.t, (unsigned long long)(hits - guard_hits), (unsigned long long)(cur.render.efb_dropped - prev.render.efb_dropped));
            guard_hits = hits;
            prev = std::move(cur);
        }
    }).detach();
}

}  // namespace gcrecomp::bench
