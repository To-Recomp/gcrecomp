// SPDX-License-Identifier: MIT
//
// GX synchronization HLE.
//
// The GP module consumes the command stream synchronously as the game writes it, so by the time a
// GX call returns the GPU has finished. The SDK waits for the "draw done" interrupt by putting the
// thread to sleep, which never wakes without interrupt delivery; these replacements return at once.
#include <cstring>

#include "gcrecomp/bench.h"
#include "gcrecomp/runtime.h"

namespace gcrecomp {

namespace {

// GXDrawDone(void)
void gx_draw_done(PPCContext*, Memory*) {
    if (!g_gp_sync) return;
    if (bench::g_timing && bench::frames::draw_done_hook) {
        const uint64_t from = bench::now_ns();
        g_gp_sync();
        bench::frames::draw_done_hook(from, bench::now_ns());
        return;
    }
    g_gp_sync();
}

struct Entry {
    const char* name;
    RecompiledFunc func;
};

const Entry kTable[] = {
    {"GXDrawDone", gx_draw_done},
    {"GXWaitDrawDone", gx_draw_done},  // the Revolution SDK splits GXDrawDone into GXSetDrawDone and this: the GP has finished when the caller waits
    {nullptr, nullptr},
};

}  // namespace

RecompiledFunc lookup_gx_func(const char* name) {
    for (const Entry* e = kTable; e->name; ++e) {
        if (std::strcmp(e->name, name) == 0) return e->func;
    }
    return nullptr;
}

}  // namespace gcrecomp
