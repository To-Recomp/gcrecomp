// SPDX-License-Identifier: MIT
#include "gp_pipeline.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>

#if defined(__linux__)
#include <pthread.h>
#endif
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

#if defined(__GNUC__)
#define GCRECOMP_PIPE_UNLIKELY(x) __builtin_expect(!!(x), 0)
#define GCRECOMP_PIPE_LIKELY(x) __builtin_expect(!!(x), 1)
#else
#define GCRECOMP_PIPE_UNLIKELY(x) (x)
#define GCRECOMP_PIPE_LIKELY(x) (x)
#endif

namespace gcrecomp::gp::pipeline {

namespace {

using Clock = std::chrono::steady_clock;

inline void cpu_relax() {
#if defined(__x86_64__) || defined(_M_X64)
    _mm_pause();
#else
    std::this_thread::yield();
#endif
}

struct Request {
    uint64_t pos;  // the stream position after which it runs
    void (*fn)(void*);
    void* arg;
    bool done = false;
};

struct Ring {
    Hooks hooks{};
    std::unique_ptr<uint8_t[]> buf;
    size_t cap = 0, mask = 0;
    std::atomic<uint64_t> head{0};  // bytes written (published by the producer)
    std::atomic<uint64_t> tail{0};  // bytes consumed
    std::atomic<bool> running{false};
    std::atomic<bool> stopping{false};
    std::thread thread;
    std::thread::id thread_id;

    std::mutex rq_mu;
    std::condition_variable rq_cv;  // a request finished
    std::deque<Request*> rq;
    std::atomic<bool> rq_pending{false};
    std::atomic<bool> asleep{false};  // the consumer waits on wake_cv: the producer should notify it
    std::mutex wake_mu;
    std::condition_variable wake_cv;

    std::atomic<uint64_t> full_ns{0}, sync_ns{0}, syncs{0};
} g;

void consumer_loop() {
    if (g.hooks.acquire) g.hooks.acquire();
    int idle_rounds = 0;
    int sleep_us = 100;
    auto last_idle = Clock::now();
    for (;;) {
        const uint64_t head = g.head.load(std::memory_order_acquire);
        uint64_t tail = g.tail.load(std::memory_order_relaxed);
        Request* req = nullptr;
        if (g.rq_pending.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> lock(g.rq_mu);
            if (!g.rq.empty()) req = g.rq.front();
        }
        uint64_t limit = head;
        if (req && req->pos < limit) limit = req->pos;
        if (tail < limit) {
            // A little more to chew on than the few bytes the guest has just stored: wait briefly for it unless something
            // (a request, the end) is waiting for exactly these bytes.
            if (limit - tail < 1024 && !req && !g.stopping.load(std::memory_order_relaxed) && idle_rounds < 8) {
                ++idle_rounds;
                for (int i = 0; i < 64; ++i) cpu_relax();
                continue;
            }
            idle_rounds = 0;
            sleep_us = 100;
            while (tail < limit) {
                const size_t off = size_t(tail & g.mask);
                const size_t n = size_t(std::min<uint64_t>(limit - tail, g.cap - off));
                g.hooks.consume(g.buf.get() + off, n);
                tail += n;
                g.tail.store(tail, std::memory_order_release);
            }
            continue;
        }
        idle_rounds = 0;
        if (req && req->pos <= tail) {
            req->fn(req->arg);
            {
                std::lock_guard<std::mutex> lock(g.rq_mu);
                g.rq.pop_front();
                if (g.rq.empty()) g.rq_pending.store(false, std::memory_order_release);
                req->done = true;
            }
            g.rq_cv.notify_all();
            continue;
        }
        if (g.stopping.load(std::memory_order_acquire) && tail == g.head.load(std::memory_order_acquire) && !g.rq_pending.load()) break;
        // Nothing to do: spin a moment, then sleep until the producer publishes (it notifies when it sees `asleep`; a notification
        // it misses costs at most the timeout). The timeout grows while nothing comes, so an idle game does not poll.
        const auto now = Clock::now();
        if (now - last_idle >= std::chrono::milliseconds(4)) {
            last_idle = now;
            if (g.hooks.idle) g.hooks.idle();
        }
        for (int i = 0; i < 100 && g.head.load(std::memory_order_relaxed) == head && !g.rq_pending.load(std::memory_order_relaxed); ++i) cpu_relax();
        if (g.head.load(std::memory_order_relaxed) == head && !g.rq_pending.load(std::memory_order_relaxed)) {
            // The lock is taken before the flag is set and the queue looked at again: a producer that sees the flag locks too, so
            // its notification cannot fall between the look and the wait.
            std::unique_lock<std::mutex> lock(g.wake_mu);
            g.asleep.store(true, std::memory_order_seq_cst);
            if (g.head.load(std::memory_order_seq_cst) == head && !g.rq_pending.load(std::memory_order_seq_cst)) {
                g.wake_cv.wait_for(lock, std::chrono::microseconds(sleep_us));
                sleep_us = std::min(sleep_us * 2, 1000);
            }
            g.asleep.store(false, std::memory_order_relaxed);
        } else {
            sleep_us = 100;
        }
    }
    if (g.hooks.release) g.hooks.release();
}

}  // namespace

bool start(const Hooks& hooks, size_t ring_bytes) {
    if (g.running.load()) return false;
    size_t cap = 1 << 16;
    while (cap < ring_bytes) cap <<= 1;
    g.hooks = hooks;
    g.buf.reset(new uint8_t[cap]);
    g.cap = cap;
    g.mask = cap - 1;
    g.head.store(0);
    g.tail.store(0);
    g.stopping.store(false);
    g.rq.clear();
    g.rq_pending.store(false);
    g.full_ns = g.sync_ns = g.syncs = 0;
    g.running.store(true);
    g.thread = std::thread([] {
#if defined(__linux__)
        pthread_setname_np(pthread_self(), "gp-render");
#endif
        consumer_loop();
    });
    g.thread_id = g.thread.get_id();  // written here, before anyone could ask, not by the thread itself
    return true;
}

bool active() { return g.running.load(std::memory_order_acquire); }
bool on_render_thread() { return g.running.load(std::memory_order_acquire) && std::this_thread::get_id() == g.thread_id; }

void stop() {
    if (!g.running.load()) return;
    sync();
    g.stopping.store(true, std::memory_order_release);
    g.thread.join();
    g.running.store(false, std::memory_order_release);
    g.buf.reset();
}

void (*g_write_hook)(uint64_t) = nullptr;
void set_write_hook(void (*hook)(uint64_t stream_len)) { g_write_hook = hook; }

void write(const uint8_t* data, size_t n) {
    if (GCRECOMP_PIPE_UNLIKELY(n > g.cap / 2)) {  // more than the ring can hold at once: in pieces
        const size_t piece = g.cap / 2;
        for (size_t pos = 0; pos < n; pos += piece) write(data + pos, std::min(piece, n - pos));
        return;
    }
    const uint64_t h = g.head.load(std::memory_order_relaxed);
    if (GCRECOMP_PIPE_UNLIKELY(h + n - g.tail.load(std::memory_order_acquire) > g.cap)) {
        const auto t0 = Clock::now();
        while (h + n - g.tail.load(std::memory_order_acquire) > g.cap) std::this_thread::sleep_for(std::chrono::microseconds(20));
        g.full_ns.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count()), std::memory_order_relaxed);
    }
    const size_t off = size_t(h & g.mask);
    if (GCRECOMP_PIPE_LIKELY(off + n <= g.cap)) {
        uint8_t* dst = g.buf.get() + off;
        if (n <= 16) {
            for (size_t i = 0; i < n; ++i) dst[i] = data[i];
        } else {
            std::memcpy(dst, data, n);
        }
    } else {
        const size_t first = g.cap - off;
        std::memcpy(g.buf.get() + off, data, first);
        std::memcpy(g.buf.get(), data + first, n - first);
    }
    g.head.store(h + n, std::memory_order_release);
    // The hook (GCRECOMP_BENCH's frame timeline) wants one call per 4 KB of stream, not one per store of a few bytes.
    if (GCRECOMP_PIPE_UNLIKELY(g_write_hook != nullptr) && ((h ^ (h + n)) >> 12) != 0) g_write_hook(h + n);
    if (GCRECOMP_PIPE_UNLIKELY(g.asleep.load(std::memory_order_relaxed)) && g.asleep.exchange(false)) {
        std::lock_guard<std::mutex> lock(g.wake_mu);
        g.wake_cv.notify_one();
    }
}

void run_sync(void (*fn)(void*), void* arg) {
    if (!active() || on_render_thread()) {
        fn(arg);
        return;
    }
    const auto t0 = Clock::now();
    Request r{g.head.load(std::memory_order_relaxed), fn, arg};
    {
        std::lock_guard<std::mutex> lock(g.rq_mu);
        g.rq.push_back(&r);
        g.rq_pending.store(true, std::memory_order_release);
    }
    {
        std::lock_guard<std::mutex> lock(g.wake_mu);
        g.wake_cv.notify_one();
    }
    {
        std::unique_lock<std::mutex> lock(g.rq_mu);
        g.rq_cv.wait(lock, [&] { return r.done; });
    }
    g.sync_ns.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count()), std::memory_order_relaxed);
    g.syncs.fetch_add(1, std::memory_order_relaxed);
}

void sync() {
    run_sync([](void*) {}, nullptr);
}

Counters counters() {
    Counters c;
    c.full_ns = g.full_ns.load(std::memory_order_relaxed);
    c.sync_ns = g.sync_ns.load(std::memory_order_relaxed);
    c.syncs = g.syncs.load(std::memory_order_relaxed);
    c.bytes = g.head.load(std::memory_order_relaxed);
    return c;
}

}  // namespace gcrecomp::gp::pipeline
