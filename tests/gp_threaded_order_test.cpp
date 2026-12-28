// SPDX-License-Identifier: MIT
//
// What the guest can observe of a slow renderer behind the command queue (docs/GP_THREADING.md), in every mode (synchronous, one
// render thread, parse thread + GL thread): the draw-sync token (PE register 0xCC00100E) shows up only once every draw before it
// was drawn; GXDrawDone's hook (run_on_render_thread) runs after all of them; EFB copies reach the renderer between the draws
// they were issued between. The fake renderer is slow (it sleeps in every draw), so an implementation that publishes early fails.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#include "gcrecomp/runtime.h"
#include "gp_internal.h"

using namespace gcrecomp;
using namespace gcrecomp::gp;

static int g_failures = 0;
#define CHECK(c)                                                              \
    do {                                                                      \
        if (!(c)) {                                                           \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
            ++g_failures;                                                     \
        }                                                                     \
    } while (0)

static std::atomic<int> g_drawn{0};
static std::vector<int> g_copy_after_draws;  // draws done when each copy reached the renderer (renderer thread only)
static std::atomic<int> g_flushes{0};

namespace gcrecomp::gp::renderer {
bool init(int, int, const char*, int) { return true; }
void shutdown() {}
void flush_copies() { g_flushes.fetch_add(1); }
void flush_copies_overlapping(uint32_t, uint32_t) {}
bool copy_destination(const State&, uint32_t, uint32_t*, uint32_t*) { return false; }
void set_lighting(const LightingSetup&) {}
float* vertex_storage(Primitive, uint32_t count, uint32_t stride, int) {
    static std::vector<float> storage;
    storage.resize(size_t(count) * stride);
    return storage.data();
}
void draw(const DrawCall&, const State&) {
    std::this_thread::sleep_for(std::chrono::microseconds(150));
    g_drawn.fetch_add(1);
}
void copy_efb(const CopyRequest&, const State&) { g_copy_after_draws.push_back(g_drawn.load()); }
bool pump_events() { return true; }
void acquire_context() {}
void release_context() {}
void idle_tick() {}
int interp_poll() { return -1; }
}  // namespace gcrecomp::gp::renderer

using Bytes = std::vector<uint8_t>;
static void put32(Bytes& b, uint32_t v) {
    for (int s = 24; s >= 0; s -= 8) b.push_back(uint8_t(v >> s));
}
static void cp(Bytes& b, uint8_t reg, uint32_t v) {
    b.push_back(0x08);
    b.push_back(reg);
    put32(b, v);
}
static void bp(Bytes& b, uint8_t reg, uint32_t data) {
    b.push_back(0x61);
    put32(b, (uint32_t(reg) << 24) | (data & 0xFFFFFF));
}
static void triangle(Bytes& b) {
    b.push_back(0x80 | (kTriangles << 3));
    b.push_back(0);
    b.push_back(3);
    for (int i = 0; i < 9; ++i) put32(b, 0x3F800000u);  // nine floats of 1.0
}
static uint16_t token_register() {
    uint16_t* pe = reinterpret_cast<uint16_t*>(g_mem.hw_regs + (0xCC00100E - Memory::HW_REG_BASE));
    const uint16_t v = std::atomic_ref<uint16_t>(*pe).load(std::memory_order_relaxed);
    return uint16_t(((v & 0xFF) << 8) | (v >> 8));  // big-endian in memory
}

static void run(int stages) {
    g_drawn = 0;
    g_flushes = 0;
    g_copy_after_draws.clear();
    reset();
    g_graphics = true;
    std::memset(g_mem.hw_regs, 0, sizeof(g_mem.hw_regs));
    if (stages > 0) CHECK(start_pipeline(1 << 20, stages));
    Bytes setup;
    cp(setup, 0x50, 1u << 9);      // position direct
    cp(setup, 0x70, 1u | (4u << 1));  // xyz, float
    feed(setup.data(), setup.size());
    const int kRounds = 12, kPerRound = 7;
    int submitted = 0;
    std::vector<int> copy_expect;
    for (int round = 1; round <= kRounds; ++round) {
        Bytes s;
        for (int i = 0; i < kPerRound; ++i) triangle(s);
        submitted += kPerRound;
        bp(s, 0x52, 1u << 14);  // an EFB copy to the XFB after these draws
        copy_expect.push_back(submitted);
        bp(s, 0x48, 0x1000u + round);  // the draw-sync token
        feed(s.data(), s.size());
        // A guest polling for the token sees it only when every draw before it is done.
        const auto t0 = std::chrono::steady_clock::now();
        while (token_register() != 0x1000 + round) {
            if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(10)) {
                std::fprintf(stderr, "FAIL: token %d never appeared\n", round);
                ++g_failures;
                break;
            }
            std::this_thread::yield();
        }
        CHECK(g_drawn.load() >= submitted);
    }
    // GXDrawDone: the hook runs after everything fed so far.
    Bytes s;
    for (int i = 0; i < 5; ++i) triangle(s);
    submitted += 5;
    feed(s.data(), s.size());
    int seen = -1;
    run_on_render_thread([](void* p) { *static_cast<int*>(p) = g_drawn.load(); }, &seen);
    CHECK(seen == submitted);
    sync_pipeline();
    if (stages > 0) stop_pipeline();
    CHECK(g_drawn.load() == submitted);
    CHECK(g_copy_after_draws == copy_expect);
    CHECK(g_flushes.load() >= kRounds);
}

int main() {
    if (!g_mem.init()) return 1;
    g_gpu_light = false, g_gpu_xform = false;  // the CPU path is what this test pins (the GPU modes are the renderer's default, set by its init, which a fake renderer does not run)
    for (int stages = 0; stages <= 2; ++stages) run(stages);
    if (g_failures == 0) std::printf("gp_threaded_order_test: ok\n");
    return g_failures ? 1 : 0;
}
