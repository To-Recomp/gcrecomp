#pragma once
// SPDX-License-Identifier: MIT
// =============================================================================
// Run-time benchmark counters (docs/BENCHMARK.md).
//
// GCRECOMP_BENCH=S (seconds, default 1 when set to 1 or empty-ish) makes the GP module start a reporter thread that
// prints one line per interval on stderr:
//
//   [bench] t=12.0 fps=59.8 retrace=59.9 vi_hz=59.94 presented=718 retraces=719 dispatch=1.2M/s memops=96M/s draws=412 verts=21K
//           cpu=87% guest=84% idle=3% gl=2% threads=...
//
// Everything is cumulative-safe (the tool takes deltas) and costs nothing when the variable is unset.
// =============================================================================
#if defined(_MSC_VER)
#include <intrin.h>
#endif
#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>

namespace gcrecomp::bench {

// Memory operations (every access that goes through Memory::translate, the unit the 256K-op interrupt poll counts).
extern uint64_t g_mem_ops;

// True once timing was enabled (enable_timing()): the renderer then times its calls (RenderStats::*_ns).
inline bool g_timing = false;

// True while every guest thread is blocked (the scheduler's idle wait), when timing is on: the RIP sampler (bench_rip.cpp) skips those moments.
inline std::atomic<bool> g_idle_now{false};

// GCRECOMP_BENCH_RIP=ms (Windows): sample what the guest's main thread is doing while a frame runs longer than `ms` (src/gp/bench_rip.cpp).
void rip_note_thread();   // called on the thread that runs GXDrawDone: the one to sample
void rip_start(double threshold_ms);
// The scheduler (src/os/threads.cpp) tells the sampler which guest thread holds the baton: it samples that thread's host thread, not only the one
// that runs GXDrawDone (a load runs on other guest threads). rip_self_handle() is a handle of the calling host thread (nullptr when not sampling).
// They are inline over two hooks that bench_rip.cpp (the GP library) installs when the sampler starts: the runtime library calls them and must link
// without the GP library.
struct RipHooks {
    void* (*self_handle)() = nullptr;
    void (*current)(void*, uint32_t) = nullptr;
};
inline RipHooks g_rip_hooks;
inline void* rip_self_handle() { return g_rip_hooks.self_handle ? g_rip_hooks.self_handle() : nullptr; }
inline void rip_current(void* host_thread, uint32_t guest_thread) { if (g_rip_hooks.current) g_rip_hooks.current(host_thread, guest_thread); }

inline uint64_t now_ns() {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

// The scopes below are entered several times per draw (8 clock reads a draw cost a quarter of the GL thread's instructions with
// clock_gettime): on x86 they read the time stamp counter (a few cycles) and convert with a factor measured once.
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#define GCRECOMP_BENCH_TSC 1
inline uint64_t ticks() { return __rdtsc(); }
#elif defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#define GCRECOMP_BENCH_TSC 1
inline uint64_t ticks() { return __builtin_ia32_rdtsc(); }
#else
inline uint64_t ticks() { return now_ns(); }
#endif
// Nanoseconds per tick as a 32.32 fixed-point factor (1.0 when the ticks are nanoseconds).
inline uint64_t g_tick_scale = uint64_t(1) << 32;

// Turns timing on (and measures the tick rate, 10 ms, once). Called by whoever starts a measured run, before the threads that time.
inline void enable_timing() {
    if (g_timing) return;
#ifdef GCRECOMP_BENCH_TSC
    const uint64_t n0 = now_ns(), t0 = ticks();
    uint64_t n1 = n0, t1 = t0;
    while (n1 - n0 < 10000000) {
        n1 = now_ns();
        t1 = ticks();
    }
    if (t1 > t0) g_tick_scale = uint64_t(double(n1 - n0) / double(t1 - t0) * 4294967296.0);
#endif
    g_timing = true;
}

// Adds the wall time of its scope to `acc` while g_timing is set (two counter reads per scope, none otherwise).
class ScopedNs {
public:
    explicit ScopedNs(uint64_t& acc) : acc_(g_timing ? &acc : nullptr) {
        if (acc_) t0_ = ticks();
    }
    // A scope that is timed only when `sampled` (one draw in kSample): what it measures counts kSample times.
    ScopedNs(uint64_t& acc, bool sampled) : acc_(g_timing && sampled ? &acc : nullptr), weight_(kSample) {
        if (acc_) t0_ = ticks();
    }
    ~ScopedNs() {
        if (acc_) *acc_ += (((ticks() - t0_) * g_tick_scale) >> 32) * weight_;
    }
    static constexpr uint64_t kSample = 8;
    ScopedNs(const ScopedNs&) = delete;
    ScopedNs& operator=(const ScopedNs&) = delete;

private:
    uint64_t* acc_;
    uint64_t weight_ = 1;
    uint64_t t0_ = 0;
};


// The timeline of a frame across the three stages (guest, parse thread, GL thread), measured only while g_timing is set. The
// stages are matched by position in the command stream: the guest's side keeps the time at which it had written every 4 KB of
// the stream; the parse thread notes the stream position of the XFB copy that ends a frame; the GL thread, which presents the
// frame, looks the guest's time of that position up. Per frame (all in ms, averaged per second in the bench line):
//   crit_guest_ms  the guest's time between the end of the previous frame's commands and the end of this one's
//   crit_wait_ms   of which the guest waited in GXDrawDone and the other syncs
//   crit_parse_ms  after the guest wrote the last command of the frame, the parse thread was still busy this long
//   crit_gl_ms     and after the parse thread, the GL thread submitting the rest of the frame this long (not the swap)
//   overlap_ms     time the parse and GL threads worked on the same frame at once
//   ahead_ms       time the parse thread worked on the frame before the guest finished writing it
//   crit_swap_ms   the swap (vsync wait included) and the frame's end to end latency: crit_lat_ms
namespace frames {
struct Stamp {
    uint64_t stream_end = 0;   // the position in the stream of the XFB copy command's end (0: unknown)
    uint64_t parse_first = 0;  // the parse thread started on the frame
    uint64_t parse_end = 0;    // ... and met the copy
    uint64_t gl_first = 0;     // the GL thread's first draw of the frame
};
// The guest's side: called by the stream's writer after every write with the new length of the stream.
void write_mark(uint64_t stream_len);
// The GL thread, when it has submitted a frame and is about to blit and swap it; `sync_ns` is the guest's total wait so far.
void present(const Stamp& s, uint64_t sync_ns);
void swapped();  // after the swap
void on_retrace(uint64_t at_ns);                         // retrace_hook
void on_draw_done(uint64_t from_ns, uint64_t to_ns);       // draw_done_hook
void on_idle(uint64_t from_ns, uint64_t to_ns);            // idle_hook
void on_dvd(uint64_t actual_ns, uint64_t old_ns);          // dvd_hook
void on_sleep(uint32_t queue, uint32_t caller, uint64_t from_ns, uint64_t to_ns);  // sleep_hook
std::string waits_text(size_t top);  // the sleeps of the last interval, longest first, `queue<caller:count x ms`, and forget them
struct IdleSite {
    uint32_t queue, lr, up;   // a guest thread asleep on `queue`: the return address of its call into the scheduler (lr) and the one above it (up)
};
void on_idle_sites(const IdleSite* sites, int n, uint64_t ns);   // idle_sites_hook
std::string idle_text(size_t top);  // where the guest threads were asleep while every one was: `queue<lr<up:intervals x ms`, the longest first, and forget them
void pace_snapshot(uint64_t* out13);  // frames, interval, work, wait, over, late, lag, idle (ns / counts, cumulative), the DVD callbacks (count, actual latency, latency to the next retrace: ns), then the work and interval maxima since the last call (ns)
void snapshot(uint64_t* out9);  // the sums behind the bench line: frames, guest, wait, parse, gl, overlap, ahead, swap, lat (ns)
// The last frames, one line each (relative times in ms), for a diagnostic bundle.
std::string text();
uint64_t last_retrace_ns();    // the latest retrace the guest took, and the end of the latest GXDrawDone, and when the reporter started (0: none yet)
uint64_t last_draw_done_ns();
// bench::now_ns() at start(): the `t` of the [frame] lines and of every other line that has one (the runtime library prints some too).
inline uint64_t g_start_ns = 0;
inline uint64_t start_ns() { return g_start_ns; }
}  // namespace frames

// Frame pacing (the `[pace]` line, src/gp/frame_pacing.h): the runtime reports the events it alone sees, while timing is on.
//   retrace_hook(at)           a VI retrace interrupt was taken by the guest (it is released from VIWaitForRetrace)
//   draw_done_hook(from, to)   the guest waited in GXDrawDone from `from` to `to` (ns): the renderer was behind by that much
namespace frames {
inline void (*retrace_hook)(uint64_t at_ns) = nullptr;
inline void (*draw_done_hook)(uint64_t from_ns, uint64_t to_ns) = nullptr;
inline void (*idle_hook)(uint64_t from_ns, uint64_t to_ns) = nullptr;
//   dvd_hook(actual, old)      a queued DVD callback ran `actual` ns after its read was queued; `old` is what the wait to the next retrace would have been
inline void (*dvd_hook)(uint64_t actual_ns, uint64_t old_ns) = nullptr;
//   sleep_hook(queue, caller, from, to)   a guest thread slept on `queue` (OSSleepThread) from `from` to `to` ns; `caller` is the return address of the function that slept
inline void (*sleep_hook)(uint32_t queue, uint32_t caller, uint64_t from_ns, uint64_t to_ns) = nullptr;  // every guest thread was blocked from `from` to `to`
//   idle_sites_hook(sites, n, ns)   every guest thread was blocked for `ns`; these are the places `n` of them were asleep at (each is charged the whole interval)
inline void (*idle_sites_hook)(const IdleSite* sites, int n, uint64_t ns) = nullptr;
}  // namespace frames

// Frame pacing (the `[pace]` line, src/gp/frame_pacing.h): the runtime reports the events it alone sees, while timing is on.
//   retrace_hook(at)           a VI retrace interrupt was taken by the guest (it is released from VIWaitForRetrace)
//   draw_done_hook(from, to)   the guest waited in GXDrawDone from `from` to `to` (ns): the renderer was behind by that much
namespace frames {
inline void (*retrace_hook)(uint64_t at_ns) = nullptr;
inline void (*draw_done_hook)(uint64_t from_ns, uint64_t to_ns) = nullptr;
inline void (*idle_hook)(uint64_t from_ns, uint64_t to_ns) = nullptr;
//   dvd_hook(actual, old)      a queued DVD callback ran `actual` ns after its read was queued; `old` is what the wait to the next retrace would have been
inline void (*dvd_hook)(uint64_t actual_ns, uint64_t old_ns) = nullptr;
//   sleep_hook(queue, caller, from, to)   a guest thread slept on `queue` (OSSleepThread) from `from` to `to` ns; `caller` is the return address of the function that slept
inline void (*sleep_hook)(uint32_t queue, uint32_t caller, uint64_t from_ns, uint64_t to_ns) = nullptr;  // every guest thread was blocked from `from` to `to`
//   idle_sites_hook(sites, n, ns)   every guest thread was blocked for `ns`; these are the places `n` of them were asleep at (each is charged the whole interval)
inline void (*idle_sites_hook)(const IdleSite* sites, int n, uint64_t ns) = nullptr;
}  // namespace frames

// Starts the reporter if GCRECOMP_BENCH is set. Called by gp::init. Safe to call twice.
void start();

}  // namespace gcrecomp::bench
