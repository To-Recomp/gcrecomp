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
#include <chrono>
#include <cstdint>
#include <string>

namespace gcrecomp::bench {

// Memory operations (every access that goes through Memory::translate, the unit the 256K-op interrupt poll counts).
extern uint64_t g_mem_ops;

// True once start() found GCRECOMP_BENCH: the renderer then times its calls (RenderStats::*_ns).
inline bool g_timing = false;

// Adds the wall time of its scope to `acc` while g_timing is set (two clock reads per scope, none otherwise).
class ScopedNs {
public:
    explicit ScopedNs(uint64_t& acc) : acc_(g_timing ? &acc : nullptr) {
        if (acc_) t0_ = now();
    }
    ~ScopedNs() {
        if (acc_) *acc_ += now() - t0_;
    }
    ScopedNs(const ScopedNs&) = delete;
    ScopedNs& operator=(const ScopedNs&) = delete;

private:
    static uint64_t now() {
        return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    }
    uint64_t* acc_;
    uint64_t t0_ = 0;
};

inline uint64_t now_ns() {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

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
void snapshot(uint64_t* out9);  // the sums behind the bench line: frames, guest, wait, parse, gl, overlap, ahead, swap, lat (ns)
// The last frames, one line each (relative times in ms), for a diagnostic bundle.
std::string text();
}  // namespace frames

// Starts the reporter if GCRECOMP_BENCH is set. Called by gp::init. Safe to call twice.
void start();

}  // namespace gcrecomp::bench
