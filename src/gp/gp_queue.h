// SPDX-License-Identifier: MIT
//
// The second stage of the GP render pipeline (docs/GP_THREADING.md): the parse thread (gp_pipeline.h) hands what it decoded to
// the GL thread through this queue of records, in stream order. A record is a header and a payload in one ring buffer; the
// producer reserves room, fills it in place (the vertices of a draw are decoded straight into the ring) and commits it.
#pragma once

#include <cstddef>
#include <cstdint>

namespace gcrecomp::gp::queue {

enum RecordType : uint32_t { kPad = 0, kDraw, kSnapshot, kTlut, kCopy, kFlushCopies, kRequest, kToken, kLight, kReleaseTextures };

struct Header {
    uint32_t type;
    uint32_t size;  // bytes of the whole record, a multiple of 16
};

struct Hooks {
    void (*handle)(const Header* record);  // on the consumer thread, in order (kPad is dealt with here)
    void (*acquire)();                     // the consumer thread starts: make the GL context current
    void (*release)();                     // it ends
    void (*idle)();                        // now and then while there is nothing to do
    int (*poll)();                         // before each record and on every pass of the idle loop: microseconds until it wants to run again, or -1 for never; must be cheap
};

bool start(const Hooks& hooks, size_t ring_bytes);
void stop();  // drains, joins
bool active();
bool on_consumer_thread();

// Room for a record of `bytes` (a multiple of 16, at most a quarter of the ring), contiguous; waits while the ring is full.
// The record is invisible to the consumer until commit(); reserve() again without commit() hands out the same room.
uint8_t* reserve(size_t bytes);
void commit(size_t bytes);

// Consumer thread only, inside the handler: keep the record being handled (and everything after it) in the ring, untouched by
// the producer, after the handler returns, until release(). The renderer uses it to draw straight from the vertices of the draw
// records it has batched, instead of copying them.
void retain_current();
void release();

// Runs fn(arg) on the consumer thread after every record committed so far and waits for it to return.
void run_sync(void (*fn)(void*), void* arg);

struct Counters {
    uint64_t full_ns = 0, sync_ns = 0, records = 0, bytes = 0;  // the producer waited for room; requests; records and bytes committed
};
Counters counters();

}  // namespace gcrecomp::gp::queue
