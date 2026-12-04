// SPDX-License-Identifier: MIT
//
// The GP render thread's queue (src/gp/gp_pipeline.cpp): the bytes arrive in order and complete whatever the sizes of the
// writes and of the ring, run_sync() runs after exactly the bytes written before it, the producer is held back by a full
// ring, and the thread starts and stops cleanly. No GL: the hooks are counters.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

#include "gp_pipeline.h"

using namespace gcrecomp::gp;

static int g_failures = 0;
#define CHECK(c)                                                              \
    do {                                                                      \
        if (!(c)) {                                                           \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
            ++g_failures;                                                     \
        }                                                                     \
    } while (0)

static uint64_t g_seen = 0;        // bytes consumed (render thread only, read by others after a sync)
static uint64_t g_bad = 0;         // bytes that were not the expected value
static int g_acquired = 0, g_released = 0;
static std::atomic<int> g_idle{0};
static std::atomic<bool> g_slow{false};

static uint8_t pattern(uint64_t i) { return uint8_t((i * 2654435761u) >> 13); }

static void consume(const uint8_t* d, size_t n) {
    for (size_t i = 0; i < n; ++i)
        if (d[i] != pattern(g_seen + i)) ++g_bad;
    g_seen += n;
    if (g_slow.load(std::memory_order_relaxed)) std::this_thread::sleep_for(std::chrono::microseconds(30));
}

static pipeline::Hooks hooks() {
    pipeline::Hooks h;
    h.consume = &consume;
    h.acquire = [] { ++g_acquired; };
    h.release = [] { ++g_released; };
    h.idle = [] { g_idle.fetch_add(1); };
    return h;
}

struct Rng {
    uint32_t s = 12345;
    uint32_t next() {
        s = s * 1664525u + 1013904223u;
        return s >> 8;
    }
};

static void run(size_t ring, bool slow, bool from_threads) {
    g_seen = g_bad = 0;
    g_slow = slow;
    CHECK(pipeline::start(hooks(), ring));
    CHECK(pipeline::active());
    Rng rng;
    uint64_t written = 0;
    std::vector<uint8_t> buf(300000);
    auto produce = [&](int rounds) {
        for (int r = 0; r < rounds; ++r) {
            // Mostly the few bytes of a store, now and then more than a ring holds.
            size_t n = rng.next() % 10 < 8 ? 1 + rng.next() % 8 : (rng.next() % 40 == 0 ? 100000 + rng.next() % 150000 : 1 + rng.next() % 3000);
            for (size_t i = 0; i < n; ++i) buf[i] = pattern(written + i);
            pipeline::write(buf.data(), n);
            written += n;
            if (r % 97 == 0) {
                // A request runs after exactly the bytes written before it.
                struct Arg {
                    uint64_t expect;
                    bool ok = false;
                    bool on_render_thread = false;
                } arg{written};
                pipeline::run_sync(
                    [](void* p) {
                        Arg* a = static_cast<Arg*>(p);
                        a->ok = g_seen == a->expect;
                        a->on_render_thread = pipeline::on_render_thread();
                    },
                    &arg);
                CHECK(arg.ok);
                CHECK(arg.on_render_thread);
            }
        }
    };
    if (from_threads) {
        // The guest's threads take turns (one runs at a time): each does a stretch, then hands over.
        for (int t = 0; t < 4; ++t) std::thread([&] { produce(700); }).join();
    } else {
        produce(2800);
    }
    pipeline::sync();
    CHECK(g_seen == written);
    CHECK(g_bad == 0);
    pipeline::stop();
    CHECK(!pipeline::active());
    CHECK(g_seen == written);
    pipeline::Counters c = pipeline::counters();
    (void)c;
}

int main() {
    const size_t rings[] = {1 << 16, 1 << 20};
    for (size_t ring : rings)
        for (int slow = 0; slow < 2; ++slow)
            for (int threads = 0; threads < 2; ++threads) run(ring, slow, threads);
    CHECK(g_acquired == g_released && g_acquired == 8);
    // A stop with nothing written, and run_sync without a thread runs at once on the caller.
    CHECK(pipeline::start(hooks(), 1 << 16));
    pipeline::stop();
    int ran = 0;
    pipeline::run_sync([](void* p) { ++*static_cast<int*>(p); }, &ran);
    CHECK(ran == 1);
    if (g_failures == 0) std::printf("gp_pipeline_test: ok\n");
    return g_failures ? 1 : 0;
}
