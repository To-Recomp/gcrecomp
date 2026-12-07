// SPDX-License-Identifier: MIT
// The arithmetic of the `[pace]` line (src/gp/frame_pacing.h): which retrace released the guest for a frame, how much of the frame's work was
// spent waiting in GXDrawDone, and when a frame cannot be placed. Times in ms (as ns) for a 20 ms retrace period.
#include <cstdio>
#include <vector>

#include "frame_pacing.h"

using namespace gcrecomp::bench::pacing;

static int g_failures = 0;
#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                                 \
        }                                                                                 \
    } while (0)

static constexpr uint64_t ms(uint64_t v) { return v * 1000000ull; }

static Frame place(uint64_t prev_end, uint64_t end, uint64_t presented, const std::vector<uint64_t>& retraces, const std::vector<Wait>& waits = {}) {
    return frame(prev_end, end, presented, retraces.data(), retraces.size(), waits.data(), waits.size());
}

int main() {
    // A frame that fits: the previous frame ended at 105, the retrace at 120 released the guest, the commands ended at 133 (work 13 ms < 20).
    {
        const Frame f = place(ms(105), ms(133), ms(136), {ms(100), ms(120), ms(140)});
        CHECK(f.ok);
        CHECK(f.interval == ms(28));
        CHECK(f.work == ms(13));
        CHECK(f.wait == 0);
        CHECK(f.lag == ms(3));
    }
    // A frame that overruns the period: released at 120, ended at 151 (work 31 ms): the retrace at 140 did not release it, it was still working.
    {
        const Frame f = place(ms(105), ms(151), ms(155), {ms(100), ms(120), ms(140), ms(160)});
        CHECK(f.ok);
        CHECK(f.work == ms(31));
        CHECK(f.interval == ms(46));
    }
    // The frame after an overrun is released by the first retrace after the previous frame's end (151 -> 160), not by an earlier one.
    {
        const Frame f = place(ms(151), ms(172), ms(173), {ms(120), ms(140), ms(160), ms(180)});
        CHECK(f.ok);
        CHECK(f.work == ms(12));
    }
    // A retrace at the very instant the previous frame ended does not release the next one: only a later one does.
    {
        const Frame f = place(ms(120), ms(150), ms(150), {ms(100), ms(120), ms(140)});
        CHECK(f.ok);
        CHECK(f.work == ms(10));
    }
    // GXDrawDone waits count only inside the frame's work: one that began before the release is cut at the release, one that ended after
    // the commands is cut at the end, one entirely outside (the previous frame's, the next one's) is ignored.
    {
        const std::vector<Wait> waits = {{ms(90), ms(95)}, {ms(110), ms(123)}, {ms(130), ms(134)}, {ms(138), ms(150)}, {ms(150), ms(160)}};
        const Frame f = place(ms(105), ms(142), ms(145), {ms(100), ms(120), ms(140)}, waits);
        CHECK(f.ok);
        CHECK(f.work == ms(22));
        CHECK(f.wait == ms(3) + ms(4) + ms(4));  // 120..123, 130..134, 138..142
    }
    // Idle periods (every guest thread blocked) count only inside the frame's work, like the GXDrawDone waits: work 22 ms, idle 5 + 6 (clipped) ms.
    {
        const std::vector<Wait> idles = {{ms(100), ms(112)}, {ms(125), ms(130)}, {ms(136), ms(150)}};
        const std::vector<uint64_t> retraces = {ms(100), ms(120), ms(140)};
        const Frame f = frame(ms(105), ms(142), ms(145), retraces.data(), retraces.size(), nullptr, 0, idles.data(), idles.size());
        CHECK(f.ok);
        CHECK(f.work == ms(22));
        CHECK(f.idle == ms(5) + ms(6));  // 125..130 and 136..142 (the end of the frame); 100..112 is before the release
        CHECK(f.wait == 0);
    }
    // A frame cannot be placed without a previous frame, without a retrace after the previous frame, or when its commands end before that retrace.
    CHECK(!place(0, ms(133), ms(135), {ms(120)}).ok);
    CHECK(!place(ms(105), ms(133), ms(135), {ms(100)}).ok);
    CHECK(!place(ms(105), ms(115), ms(116), {ms(100), ms(120)}).ok);
    CHECK(!place(ms(133), ms(133), ms(134), {ms(120), ms(140)}).ok);
    // A frame presented before its end (clock skew between threads) has no lag rather than a huge unsigned one.
    {
        const Frame f = place(ms(105), ms(133), ms(130), {ms(120)});
        CHECK(f.ok && f.lag == 0);
    }

    if (g_failures == 0) std::printf("frame_pacing_test: all passed\n");
    return g_failures == 0 ? 0 : 1;
}
