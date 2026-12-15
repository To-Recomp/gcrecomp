// SPDX-License-Identifier: MIT
#include "gp_queue.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>

#if defined(__linux__)
#include <pthread.h>
#endif
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

namespace gcrecomp::gp::queue {

namespace {

using Clock = std::chrono::steady_clock;

inline void cpu_relax() {
#if defined(__x86_64__) || defined(_M_X64)
    _mm_pause();
#else
    std::this_thread::yield();
#endif
}

struct RequestRecord {
    Header h;
    void (*fn)(void*);
    void* arg;
    std::atomic<bool>* done;
};

struct Ring {
    Hooks hooks{};
    std::unique_ptr<uint8_t[]> buf;
    size_t cap = 0, mask = 0;
    std::atomic<uint64_t> head{0}, tail{0};
    std::atomic<bool> running{false}, stopping{false};
    std::thread thread;
    std::thread::id thread_id;
    std::atomic<bool> asleep{false};
    std::mutex wake_mu;
    std::condition_variable wake_cv;
    std::mutex done_mu;
    std::condition_variable done_cv;
    std::atomic<uint64_t> full_ns{0}, sync_ns{0}, records{0}, bytes{0};
    // Consumer thread only: where the record being handled starts, and the oldest position retain_current() holds.
    uint64_t cur_start = 0, hold = ~uint64_t(0), processed = 0;
} g;

void publish(uint64_t processed) { g.tail.store(std::min(processed, g.hold), std::memory_order_release); }

void consumer_loop() {
    if (g.hooks.acquire) g.hooks.acquire();
    auto last_idle = Clock::now();
    int sleep_us = 100;
    for (;;) {
        const uint64_t head = g.head.load(std::memory_order_acquire);
        uint64_t tail = g.processed;  // not g.tail: that one stays behind a held record
        if (tail < head) {
            sleep_us = 100;
            while (tail < head) {
                const Header* rec = reinterpret_cast<const Header*>(g.buf.get() + size_t(tail & g.mask));
                const uint32_t size = rec->size;
                g.cur_start = tail;
                if (rec->type == kRequest) {
                    const RequestRecord* r = reinterpret_cast<const RequestRecord*>(rec);
                    r->fn(r->arg);
                    std::atomic<bool>* done = r->done;
                    {
                        std::lock_guard<std::mutex> lock(g.done_mu);
                        done->store(true, std::memory_order_release);
                    }
                    g.done_cv.notify_all();
                } else if (rec->type != kPad) {
                    if (g.hooks.poll) g.hooks.poll();
                    g.hooks.handle(rec);
                }
                tail += size;
                g.processed = tail;
                publish(tail);
            }
            continue;
        }
        if (g.stopping.load(std::memory_order_acquire) && tail == g.head.load(std::memory_order_acquire)) break;
        const auto now = Clock::now();
        if (now - last_idle >= std::chrono::milliseconds(4)) {
            last_idle = now;
            if (g.hooks.idle) g.hooks.idle();
        }
        const int wanted_us = g.hooks.poll ? g.hooks.poll() : -1;  // something timed (the interpolated pictures) is waiting: do not sleep past it
        if (wanted_us >= 0) sleep_us = std::clamp(wanted_us, 20, sleep_us);
        for (int i = 0; i < 100 && g.head.load(std::memory_order_relaxed) == head; ++i) cpu_relax();
        if (g.head.load(std::memory_order_relaxed) == head) {
            // The lock is taken before the flag is set and the queue looked at again: a producer that sees the flag locks too, so
            // its notification cannot fall between the look and the wait.
            std::unique_lock<std::mutex> lock(g.wake_mu);
            g.asleep.store(true, std::memory_order_seq_cst);
            if (g.head.load(std::memory_order_seq_cst) == head) {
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

// Producer side: the position the next record starts at, and the free room.
uint64_t head_now() { return g.head.load(std::memory_order_relaxed); }
void wait_for_room(uint64_t need_until) {
    // need_until: the head position that must fit, i.e. need_until - tail <= cap.
    if (need_until - g.tail.load(std::memory_order_acquire) <= g.cap) return;
    const auto t0 = Clock::now();
    while (need_until - g.tail.load(std::memory_order_acquire) > g.cap) std::this_thread::sleep_for(std::chrono::microseconds(20));
    g.full_ns.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count()), std::memory_order_relaxed);
}

}  // namespace

bool start(const Hooks& hooks, size_t ring_bytes) {
    if (g.running.load()) return false;
    size_t cap = 1 << 20;
    while (cap < ring_bytes) cap <<= 1;
    g.hooks = hooks;
    g.buf.reset(new uint8_t[cap]);
    g.cap = cap;
    g.mask = cap - 1;
    g.head.store(0);
    g.tail.store(0);
    g.processed = 0;
    g.hold = ~uint64_t(0);
    g.cur_start = 0;
    g.stopping.store(false);
    g.full_ns = g.sync_ns = g.records = g.bytes = 0;
    g.running.store(true);
    g.thread = std::thread([] {
#if defined(__linux__)
        pthread_setname_np(pthread_self(), "gp-gl");
#endif
        consumer_loop();
    });
    g.thread_id = g.thread.get_id();
    return true;
}

void retain_current() {
    if (g.hold == ~uint64_t(0)) g.hold = g.cur_start;
}

void release() {
    g.hold = ~uint64_t(0);
    publish(g.cur_start);  // the record being handled is not finished: everything before it is
}

bool active() { return g.running.load(std::memory_order_acquire); }
bool on_consumer_thread() { return active() && std::this_thread::get_id() == g.thread_id; }

void stop() {
    if (!active()) return;
    run_sync([](void*) {}, nullptr);
    g.stopping.store(true, std::memory_order_release);
    g.thread.join();
    g.running.store(false, std::memory_order_release);
    g.buf.reset();
}

uint8_t* reserve(size_t bytes) {
    uint64_t h = head_now();
    size_t off = size_t(h & g.mask);
    if (off + bytes > g.cap) {
        // The record would straddle the end: fill the rest of the ring with a pad record and start at the beginning.
        const size_t pad = g.cap - off;
        wait_for_room(h + pad);
        Header* p = reinterpret_cast<Header*>(g.buf.get() + off);
        p->type = kPad;
        p->size = uint32_t(pad);
        g.head.store(h + pad, std::memory_order_release);
        h += pad;
        off = 0;
    }
    wait_for_room(h + bytes);
    return g.buf.get() + off;
}

void commit(size_t bytes) {
    g.records.store(g.records.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    g.bytes.store(g.bytes.load(std::memory_order_relaxed) + bytes, std::memory_order_relaxed);  // one producer: no atomic read-modify-write
    g.head.store(head_now() + bytes, std::memory_order_release);
    if (g.asleep.load(std::memory_order_relaxed) && g.asleep.exchange(false)) {  // one notification per sleep
        std::lock_guard<std::mutex> lock(g.wake_mu);
        g.wake_cv.notify_one();
    }
}

void run_sync(void (*fn)(void*), void* arg) {
    if (!active() || on_consumer_thread()) {
        fn(arg);
        return;
    }
    const auto t0 = Clock::now();
    std::atomic<bool> done{false};
    RequestRecord* r = reinterpret_cast<RequestRecord*>(reserve(sizeof(RequestRecord) <= 32 ? 32 : 48));
    r->h.type = kRequest;
    r->h.size = uint32_t(sizeof(RequestRecord) <= 32 ? 32 : 48);
    r->fn = fn;
    r->arg = arg;
    r->done = &done;
    commit(r->h.size);
    {
        std::unique_lock<std::mutex> lock(g.done_mu);
        g.done_cv.wait(lock, [&] { return done.load(std::memory_order_acquire); });
    }
    g.sync_ns.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count()), std::memory_order_relaxed);
}

Counters counters() {
    Counters c;
    c.full_ns = g.full_ns.load(std::memory_order_relaxed);
    c.sync_ns = g.sync_ns.load(std::memory_order_relaxed);
    c.records = g.records.load(std::memory_order_relaxed);
    c.bytes = g.bytes.load(std::memory_order_relaxed);
    return c;
}

}  // namespace gcrecomp::gp::queue
