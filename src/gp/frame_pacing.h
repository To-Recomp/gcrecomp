// SPDX-License-Identifier: MIT
//
// Where the time of one frame goes (GCRECOMP_BENCH, the `[pace]` line).
//
// A GameCube game ends a frame with GXCopyDisp, GXDrawDone, VISetNextFrameBuffer, VIFlush and VIWaitForRetrace. The wait for the retrace
// is what keeps it at the video rate: a frame that is finished before the next retrace is shown at once, one that is not waits for the
// retrace after, so a frame that overruns its period by a little costs a whole period (50 images/s become 25).
//
// The frame's work is therefore measured from the retrace that released the guest from VIWaitForRetrace, which is the first retrace
// after the previous frame ended, to the end of the frame's commands. The part of it the guest spent waiting in GXDrawDone is the time the
// renderer was behind; the rest is the guest's own time (the recompiled game and its command writing).
//
// Pure arithmetic on timestamps, so that it can be tested: the callers keep the rings of retraces and GXDrawDone calls.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace gcrecomp::bench::pacing {

struct Wait {
    uint64_t enter, exit;  // one GXDrawDone call (ns)
};

struct Frame {
    bool ok = false;
    uint64_t interval = 0;  // from the end of the previous frame's commands to the end of this one's
    uint64_t work = 0;      // from the retrace that released the guest to the end of this frame's commands
    uint64_t wait = 0;      // of which the guest waited in GXDrawDone
    uint64_t idle = 0;      // of which every guest thread was blocked (the guest had nothing to run: it waited for a retrace or an alarm)
    uint64_t lag = 0;       // from the end of the commands to the frame being presented
};

// `retraces` ascending (the retrace interrupts the guest took), `waits` ascending by `enter` (the GXDrawDone calls), `idles` the periods when every
// guest thread was blocked (what is left of `work` is the guest running: work - wait - idle). `ok` is false when the frame cannot be
// placed: no previous frame, no retrace between the two frames, or the frame ended before the first retrace that followed the previous one.
// The part of the intervals inside [from, to].
inline uint64_t inside(const Wait* v, size_t n, uint64_t from, uint64_t to) {
    uint64_t sum = 0;
    for (size_t i = 0; i < n; ++i) {
        if (v[i].exit <= from || v[i].enter >= to) continue;
        sum += std::min(v[i].exit, to) - std::max(v[i].enter, from);  // only the part inside
    }
    return sum;
}

inline Frame frame(uint64_t prev_end, uint64_t end, uint64_t presented, const uint64_t* retraces, size_t n_retraces, const Wait* waits, size_t n_waits,
                   const Wait* idles = nullptr, size_t n_idles = 0) {
    Frame f;
    if (!prev_end || end <= prev_end) return f;
    const uint64_t* r = std::upper_bound(retraces, retraces + n_retraces, prev_end);  // strictly after: a retrace at the very end does not count
    if (r == retraces + n_retraces || *r > end) return f;
    const uint64_t released = *r;
    f.interval = end - prev_end;
    f.work = end - released;
    f.wait = inside(waits, n_waits, released, end);
    f.idle = inside(idles, n_idles, released, end);
    f.lag = presented > end ? presented - end : 0;
    f.ok = true;
    return f;
}

}  // namespace gcrecomp::bench::pacing
