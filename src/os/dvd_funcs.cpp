// SPDX-License-Identifier: MIT
//
// DVD status, asynchronous read and disc change HLE.
//
// The SDK's DVD driver is a state machine driven by DI interrupts. With no DI hardware, recompiled
// driver code never advances. These replacements report an idle drive with a disc inserted, and
// transfer asynchronous reads at once by reusing the synchronous DVDReadPrio replacement and run their callbacks
// afterwards.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>

#include "gcrecomp/bench.h"
#include "gcrecomp/runtime.h"
#include "gcrecomp/threads.h"
#include "gcrecomp/vi.h"

namespace gcrecomp {

namespace {

constexpr uint32_t kStateEnd = 0;  // DVD_STATE_END: idle, last command finished
constexpr uint32_t kDiskIdAddr = 0x80000000;  // the current disc's DVDDiskID, at the start of RAM
constexpr uint32_t kDiskIdBytes = 0x20;       // sizeof(DVDDiskID)
constexpr uint32_t kBlockState = 0x0C;        // DVDCommandBlock.state

// DVDGetDriveStatus(void) -> DVD_STATE_END
// Games spin on it (the disc error handler loop), so it is a point where other threads may run.
void dvd_get_drive_status(PPCContext* ctx, Memory* mem) {
    sched::poll(ctx, mem);
    if (sched::interrupts_enabled()) dvd_run_pending_callbacks(ctx, mem);
    ctx->r[3] = kStateEnd;
}

// DVDGetCommandBlockStatus(DVDCommandBlock*) -> DVD_STATE_END
void dvd_get_command_block_status(PPCContext* ctx, Memory* mem) {
    if (sched::interrupts_enabled()) dvd_run_pending_callbacks(ctx, mem);
    ctx->r[3] = kStateEnd;
}

// DVDCheckDisk(void) -> TRUE
void dvd_check_disk(PPCContext* ctx, Memory*) { ctx->r[3] = 1; }

// Asynchronous reads. The data is transferred at once, but the callback is only queued: on the console the drive
// raises an interrupt long after DVDReadAsyncPrio returned, and the game relies on it. Tales of Symphonia's file
// loader marks its slot "loading" (state 2) after the call returns and its callback marks it "loaded" (state 3):
// a callback run inside the call is overwritten by the caller, the slot stays "loading" forever and the first field
// scene never fades in. The queued callbacks run from the VI retrace interrupt (threads.cpp) and when the game polls
// the drive status, the way a spinning loop learns that the command finished.
struct Pending {
    uint32_t callback;
    int32_t result;
    uint32_t file;
    uint64_t queued_ns = 0;  // GCRECOMP_BENCH: when it was queued, and when the next retrace was due (what the old wait would have lasted)
    uint64_t retrace_ns = 0;
};

std::mutex g_mu;
std::deque<Pending> g_pending;

// GCRECOMP_DVD_LATENCY_MS=N: the drive's interrupt comes N ms after the read was queued (the scheduler runs the callbacks then), instead of at the next
// VI retrace. A game that waits for the callback of a read (its file loader sleeps until it marks the slot loaded) otherwise loses up to a whole field
// for each read, which on a streaming scene is most of a frame. Unset or 0: the callbacks wait for the retrace, as they always did.
int64_t dvd_latency_ns() {
    static const int64_t ns = [] {
        const char* v = std::getenv("GCRECOMP_DVD_LATENCY_MS");
        return v ? int64_t(std::atof(v) * 1e6) : int64_t(0);
    }();
    return ns;
}

// Queues a callback; with a latency set the scheduler is told when it is due.
void queue_callback(uint32_t callback, int32_t result, uint32_t file) {
    Pending p{callback, result, file};
    if (bench::g_timing) {
        p.queued_ns = bench::now_ns();
        const uint64_t next = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(vi::retrace_timer().next().time_since_epoch()).count());
        p.retrace_ns = next > p.queued_ns ? next - p.queued_ns : 0;
    }
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_pending.push_back(p);
    }
    if (dvd_latency_ns() > 0) sched::dvd_notify(dvd_latency_ns());
}

// DVDReadAsyncPrio(DVDFileInfo* file, void* addr, s32 length, s32 offset, DVDCallback cb, s32 prio)
// DVDReadAsync(file, addr, length, offset, cb) is the same with priority 2.
// DVDCallback: void (*)(s32 result, DVDFileInfo* file); result is the number of bytes transferred, -1 on failure.
void read_async(PPCContext* ctx, Memory* mem, uint32_t prio) {
    RecompiledFunc read_prio = lookup_os_func("DVDReadPrio");
    if (!read_prio) {
        std::printf("[DVD] DVDReadAsyncPrio: no DVDReadPrio replacement\n");
        ctx->r[3] = 0;
        return;
    }
    const uint32_t file = ctx->r[3];
    const int32_t length = (int32_t)ctx->r[5];
    const uint32_t callback = ctx->r[7];
    ctx->r[7] = prio;  // DVDReadPrio takes the priority as its fifth argument (r7)
    read_prio(ctx, mem);
    int32_t result = (int32_t)ctx->r[3];
    if (result == 0 && length > 0) result = -1;  // nothing transferred: unknown file or past the end of the disc
    if (callback) queue_callback(callback, result, file);
    ctx->r[3] = 1;  // the request was accepted
}

// DVDChangeDiskAsync(DVDCommandBlock* block, DVDDiskID* id, DVDCBCallback cb) -> TRUE
// The game asks for the other disc of a two-disc game (a save made on disc 2 loaded from disc 1, or the story's disc
// change). Every disc file is in one merged game folder, so there is nothing to swap: the "new disc" is in the drive at
// once. The recompiled driver would queue the command and wait for a drive interrupt, and its queue (initialised by
// DVDInit, which is replaced) is zeroed: pushing on it stores through a null pointer into the first bytes of RAM, which
// holds the disc ID the game then reads back. What the real drive does on success is read the new disc's ID into those
// bytes (the id passed in is the current one with the disc number changed), end the command and run the callback.
void dvd_change_disk_async(PPCContext* ctx, Memory* mem) {
    const uint32_t block = ctx->r[3], id = ctx->r[4], callback = ctx->r[5];
    if (id) {
        for (uint32_t i = 0; i < kDiskIdBytes; ++i) mem->write8(kDiskIdAddr + i, mem->read8(id + i));
    }
    mem->write32(block + kBlockState, kStateEnd);
    if (callback) {
        queue_callback(callback, 0, block);  // DVDCBCallback(s32 result, DVDCommandBlock* block): 0 = DVD_RESULT_GOOD
    }
    ctx->r[3] = 1;
}

void dvd_read_async_prio(PPCContext* ctx, Memory* mem) { read_async(ctx, mem, ctx->r[8]); }
void dvd_read_async(PPCContext* ctx, Memory* mem) { read_async(ctx, mem, 2); }

struct Entry {
    const char* name;
    RecompiledFunc func;
};

const Entry kTable[] = {
    {"DVDGetDriveStatus", dvd_get_drive_status},
    {"DVDGetCommandBlockStatus", dvd_get_command_block_status},
    {"DVDCheckDisk", dvd_check_disk},
    {"DVDChangeDiskAsync", dvd_change_disk_async},
    {"DVDReadAsync", dvd_read_async},
    {"DVDReadAsyncPrio", dvd_read_async_prio},
    {nullptr, nullptr},
};

}  // namespace

void dvd_run_pending_callbacks(PPCContext* ctx, Memory* mem) {
    static thread_local bool running = false;  // a callback that polls must not re-enter
    if (running) return;
    running = true;
    for (;;) {
        Pending p;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            if (g_pending.empty()) break;
            p = g_pending.front();
            g_pending.pop_front();
        }
        if (p.queued_ns && bench::g_timing && bench::frames::dvd_hook) bench::frames::dvd_hook(bench::now_ns() - p.queued_ns, p.retrace_ns);
        PPCContext saved = *ctx;
        ctx->r[3] = (uint32_t)p.result;
        ctx->r[4] = p.file;
        g_func_table.call(p.callback, ctx, mem);
        *ctx = saved;
    }
    running = false;
}

RecompiledFunc lookup_dvd_func(const char* name) {
    for (const Entry* e = kTable; e->name; ++e) {
        if (std::strcmp(e->name, name) == 0) return e->func;
    }
    return nullptr;
}

}  // namespace gcrecomp
