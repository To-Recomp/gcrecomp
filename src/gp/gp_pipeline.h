// SPDX-License-Identifier: MIT
//
// The GP render thread (docs/GP_THREADING.md). The guest's stores to the write-gather pipe go into a ring buffer; a
// second thread takes them out in order and runs the command parser, the vertex decode, the batching and every GL call.
// The guest thread therefore runs the next stretch of game code while the previous commands are still being drawn.
#pragma once

#include <cstddef>
#include <cstdint>

namespace gcrecomp::gp::pipeline {

struct Hooks {
    void (*consume)(const uint8_t* data, size_t n);  // the parser: called on the render thread, in stream order
    void (*acquire)();                               // the thread starts: make the GL context current here (may be null)
    void (*release)();                               // the thread ends: let go of the GL context (may be null)
    void (*idle)();                                  // now and then while there is nothing to do, a few ms at most (may be null)
};

// Starts the render thread. `ring_bytes` is rounded up to a power of two. False when already running.
bool start(const Hooks& hooks, size_t ring_bytes);
// Waits for everything written so far, stops the thread and joins it.
void stop();
bool active();
bool on_render_thread();

// The producer side (any guest thread, one at a time): appends to the stream. Blocks while the ring is full.
void write(const uint8_t* data, size_t n);
// Called by the producer after each write with the new length of the stream (GCRECOMP_BENCH's frame timeline); null: none.
void set_write_hook(void (*hook)(uint64_t stream_len));
// Waits until every byte written so far has been consumed.
void sync();
// Runs fn(arg) on the render thread once every byte written so far has been consumed, and waits for it to return.
void run_sync(void (*fn)(void*), void* arg);

// Counters for GCRECOMP_BENCH: nanoseconds the producer waited for room in the ring, and for sync() / run_sync(), and the
// number of those waits.
struct Counters {
    uint64_t full_ns = 0, sync_ns = 0, syncs = 0, bytes = 0;
};
Counters counters();

}  // namespace gcrecomp::gp::pipeline
