// SPDX-License-Identifier: MIT
// The /proc line readers of the detailed statistics.
#include <cstdio>
#include <string>

#include "sysstats.h"

using namespace gcrecomp::gp::sysstats;

static int g_failed = 0;
#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failed;                                                   \
        }                                                                 \
    } while (0)

int main() {
    std::string comm;
    uint64_t ut = 0, st = 0;
    // The name holds spaces and brackets: the fields are counted from the last ')'.
    CHECK(parse_stat_line("123 (my (odd) name) S 1 2 3 4 5 6 7 8 9 10 250 40 0 0 20 0 1", comm, ut, st));
    CHECK(comm == "my (odd) name");
    CHECK(ut == 250 && st == 40);
    CHECK(!parse_stat_line("garbage", comm, ut, st));
    CHECK(!parse_stat_line("1 (x) S 1 2 3", comm, ut, st));  // too short

    uint64_t total = 0, idle = 0;
    CHECK(parse_cpu_line("cpu  100 5 50 800 20 3 2 0 0 0", total, idle));
    CHECK(total == 980 && idle == 820);
    CHECK(!parse_cpu_line("cpu0 1 2 3 4 5", total, idle));  // one processor's line, not the total
    CHECK(!parse_cpu_line("cpu  1 2 3", total, idle));      // no idle time

    // The sampler gives nothing the first time, and a plausible figure the second.
    sample();
    volatile double sink = 0;
    for (int i = 0; i < 60000000; ++i) sink += i * 0.5;
    const Usage u = sample();
    CHECK(u.valid);
    CHECK(u.process >= 0.0 && u.process < 64.0);
    CHECK(u.rss_bytes > 0);
    CHECK(u.cores >= 1);

    if (g_failed == 0) std::puts("sysstats_test: ok");
    return g_failed ? 1 : 0;
}
