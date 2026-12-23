// =============================================================================
// OS Function Replacements (HLE - High Level Emulation)
//
// The GameCube's Dolphin OS provides system-level services (memory allocation,
// threading, DVD access, timing, etc.) that every game's SDK code invokes.
// In a static recompilation, these functions cannot be recompiled directly
// because they interact with hardware that doesn't exist on the host. Instead,
// we intercept them at the function level and provide native implementations
// that produce equivalent results in the emulated memory space.
//
// This file is game-agnostic. Game-specific parameters (game ID, arena bounds)
// are supplied via the GameConfig struct passed to init_low_memory().
//
// References:
//   - libogc (devkitPro, zlib license):
//       Open-source Dolphin SDK reimplementation. Function signatures, return
//       values, and side effects are derived from libogc headers and source.
//       Key files: ogc/os.h, ogc/dvd.h, ogc/cache.h, ogc/system.h, ogc/pad.h
//
//   - Pureikyubu / Dolwin (CC0 1.0 Universal):
//       GameCube emulator with OS HLE. Low-memory initialization constants,
//       thread management patterns, and interrupt handling semantics are
//       sourced from its HLE/os.cpp module.
//
//   - GameCubeRecompiled (CC0):
//       Static recompilation project. The overall architecture of intercepting
//       SDK calls via a symbol-name lookup table follows this project's design.
// =============================================================================

#include "gcrecomp/bench.h"
#include "gcrecomp/runtime.h"
#include "gcrecomp/hw/hollywood.h"
#include "gcrecomp/interrupts.h"
#include "gcrecomp/hw/gc_hw.h"
#include "gcrecomp/hw/os_defs.h"
#include "gcrecomp/threads.h"
#include "gcrecomp/vi.h"
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>
#include <string>
#include <unordered_map>
#include <vector>
#include <algorithm>
#include <map>

namespace gcrecomp {

// =============================================================================
// Timing
//
// The GameCube's timebase counter runs at bus_clock/4 = 40.5 MHz. OSGetTime
// returns a 64-bit tick count; OSGetTick returns the lower 32 bits. We map
// these to the host's high-resolution clock.
//
// Reference: libogc ogc/lwp_watchdog.h, Pureikyubu HLE timing
// =============================================================================

static auto g_start_time = std::chrono::high_resolution_clock::now();

uint64_t sched::timebase_now() {
    auto now = std::chrono::high_resolution_clock::now();
    auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(now - g_start_time);
    return (uint64_t)(elapsed.count() * (hw::TIMEBASE_FREQ_HZ / 1000000.0));
}
// Interrupts do not preempt recompiled code: pending ones (the AI DMA callback) are delivered where
// the game can be interrupted and polls, if it has interrupts enabled.
static void deliver_interrupts(PPCContext* ctx, Memory* mem);

// OSGetTime: returns 64-bit timebase ticks (40.5 MHz)
// Return convention: high 32 bits in r3, low 32 bits in r4
static void os_get_time(PPCContext* ctx, Memory* mem) {
    uint64_t ticks = sched::timebase_now();
    ctx->r[3] = (uint32_t)(ticks >> 32);
    ctx->r[4] = (uint32_t)ticks;
    deliver_interrupts(ctx, mem);
}

// OSGetTick: returns lower 32-bit of timebase in r3
static void os_get_tick(PPCContext* ctx, Memory* mem) {
    auto now = std::chrono::high_resolution_clock::now();
    auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(now - g_start_time);
    ctx->r[3] = (uint32_t)(elapsed.count() * (hw::TIMEBASE_FREQ_HZ / 1000000.0));
    deliver_interrupts(ctx, mem);
}

// OSTicksToMilliseconds helper (the game may inline this, but provided as fallback)
static void os_ticks_to_ms(PPCContext* ctx, Memory* mem) {
    uint64_t ticks = ((uint64_t)ctx->r[3] << 32) | ctx->r[4];
    uint64_t ms = ticks / (hw::TIMEBASE_FREQ_HZ / 1000);
    ctx->r[3] = (uint32_t)(ms >> 32);
    ctx->r[4] = (uint32_t)ms;
}

// =============================================================================
// Interrupts
//
// The original OS uses these to protect critical sections. Nothing is delivered
// asynchronously here, so the state is only tracked (per guest thread) and the
// previous value returned as the real OS would. A thread with interrupts disabled
// is not interrupted by alarm handlers at the scheduler's switch points.
//
// Reference: libogc ogc/irq.h
// =============================================================================

// The interrupt state belongs to the guest thread: see sched::interrupts_exchange.

static void deliver_interrupts(PPCContext* ctx, Memory* mem) {
    if (!sched::interrupts_enabled()) return;
    sched::poll(ctx, mem);
    ai_poll(ctx, mem);
    dsp_poll(ctx, mem);
    hollywood::ipc_poll(ctx, mem);
}

// __OSSetInterruptHandler(OSInterruptType type, OSInterruptHandler handler) -> previous handler.
// The handlers are kept in g_interrupts, where the DSP device and the scheduler (VI retrace) find them.
static void os_set_interrupt_handler(PPCContext* ctx, Memory*) {
    const uint32_t id = ctx->r[3];
    const uint32_t previous = id < (uint32_t)InterruptScheduler::MAX_INTR_ID ? g_interrupts.handlers[id] : 0;
    g_interrupts.set_handler((int)id, ctx->r[4]);
    if (id == vi::kRetraceInterrupt && ctx->r[4]) sched::retrace_arm();  // the VI timer starts raising it
    ctx->r[3] = previous;
}

// __OSGetInterruptHandler(OSInterruptType type) -> handler
static void os_get_interrupt_handler(PPCContext* ctx, Memory*) {
    const uint32_t id = ctx->r[3];
    ctx->r[3] = id < (uint32_t)InterruptScheduler::MAX_INTR_ID ? g_interrupts.handlers[id] : 0;
}

// OSDisableInterrupts: returns previous state in r3
static void os_disable_interrupts(PPCContext* ctx, Memory* mem) {
    ctx->r[3] = sched::interrupts_exchange(false) ? 1 : 0;
}

// OSEnableInterrupts: returns previous state in r3
static void os_enable_interrupts(PPCContext* ctx, Memory* mem) {
    ctx->r[3] = sched::interrupts_exchange(true) ? 1 : 0;
    deliver_interrupts(ctx, mem);
}

// OSRestoreInterrupts: restore from saved state (r3 = saved state)
static void os_restore_interrupts(PPCContext* ctx, Memory* mem) {
    ctx->r[3] = sched::interrupts_exchange(ctx->r[3] != 0) ? 1 : 0;
    deliver_interrupts(ctx, mem);
}

// =============================================================================
// Memory Allocation (OS Arena)
//
// The GameCube OS uses an arena allocator for the main heap. Arena bounds
// are stored in low memory at OS_ARENA_LO and OS_ARENA_HI. Games typically
// call OSGetArenaLo/Hi during initialization, then create one or more heaps
// within the arena using OSCreateHeap.
//
// Reference: libogc ogc/system.h (OSGetArenaLo, OSSetArenaLo, etc.)
// =============================================================================

static void os_get_arena_lo(PPCContext* ctx, Memory* mem) {
    ctx->r[3] = mem->read32(hw::OS_ARENA_LO);
}

static void os_get_arena_hi(PPCContext* ctx, Memory* mem) {
    ctx->r[3] = mem->read32(hw::OS_ARENA_HI);
}

static void os_set_arena_lo(PPCContext* ctx, Memory* mem) {
    mem->write32(hw::OS_ARENA_LO, ctx->r[3]);
}

static void os_set_arena_hi(PPCContext* ctx, Memory* mem) {
    mem->write32(hw::OS_ARENA_HI, ctx->r[3]);
}

// =============================================================================
// Heap Management (OSAlloc / OSFree)
//
// The SDK provides a simple heap allocator that operates on regions carved
// from the arena. Each heap maintains a sorted free list of blocks. We
// implement a first-fit allocator with coalescing that operates entirely
// within emulated memory, matching the OS's expected behavior.
//
// Block alignment: 32 bytes (GameCube standard, required for DMA).
// Cell header: 16 bytes (prev, next, size) stored at the start of each block.
//
// Reference: libogc ogc/system.h (OSCreateHeap, OSAlloc, OSFree)
// =============================================================================

struct HeapInfo {
    uint32_t start;     // Start address in emulated memory
    uint32_t size;      // Total size of the heap region
    uint32_t free_head; // Address of first free cell (0 = empty list)
    bool     active;    // Whether this heap slot is in use
};

static constexpr int MAX_HEAPS = 16;
static HeapInfo g_heaps[MAX_HEAPS];
static int g_current_heap = -1;

// OSCreateHeap(void* start, void* end) -> heap_id
// Creates a new heap covering [start, end). Returns the heap ID or -1 on failure.
static void os_create_heap(PPCContext* ctx, Memory* mem) {
    uint32_t start = ctx->r[3];
    uint32_t end   = ctx->r[4];
    uint32_t size  = end - start;

    // Find free heap slot
    int heap_id = -1;
    for (int i = 0; i < MAX_HEAPS; i++) {
        if (!g_heaps[i].active) {
            heap_id = i;
            break;
        }
    }

    if (heap_id < 0) {
        printf("[OS] OSCreateHeap: no free heap slots!\n");
        ctx->r[3] = (uint32_t)-1;
        return;
    }

    // Initialize heap: one big free cell covering the entire region
    g_heaps[heap_id].start     = start;
    g_heaps[heap_id].size      = size;
    g_heaps[heap_id].free_head = start;
    g_heaps[heap_id].active    = true;

    // Write free cell header at start of region
    mem->write32(start + 0, 0);      // prev = NULL
    mem->write32(start + 4, 0);      // next = NULL
    mem->write32(start + 8, size);   // size = entire region

    printf("[OS] OSCreateHeap: id=%d start=0x%08X size=%u\n", heap_id, start, size);
    ctx->r[3] = (uint32_t)heap_id;
}

// OSSetCurrentHeap(int heap_id) -> old_heap_id
static void os_set_current_heap(PPCContext* ctx, Memory* mem) {
    int old = g_current_heap;
    g_current_heap = (int)ctx->r[3];
    ctx->r[3] = (uint32_t)old;
}

// OSAlloc(uint32_t size) -> void*
// Allocates from the current heap using first-fit. Returns NULL on failure.
static void os_alloc(PPCContext* ctx, Memory* mem) {
    uint32_t req_size = ctx->r[3];

    // Align to 32 bytes (GameCube standard alignment for DMA compatibility)
    req_size = (req_size + 31) & ~31;
    // Add cell header size
    uint32_t total = req_size + os::OSHeapCell::SIZE;

    if (g_current_heap < 0 || g_current_heap >= MAX_HEAPS || !g_heaps[g_current_heap].active) {
        printf("[OS] OSAlloc: no active heap! (heap=%d, size=%u)\n", g_current_heap, req_size);
        ctx->r[3] = 0;
        return;
    }

    HeapInfo& heap = g_heaps[g_current_heap];

    // First-fit search through free list
    uint32_t cell = heap.free_head;
    while (cell) {
        uint32_t cell_size = mem->read32(cell + 8);
        if (cell_size >= total) {
            // Found a fit
            uint32_t prev = mem->read32(cell + 0);
            uint32_t next = mem->read32(cell + 4);
            uint32_t remaining = cell_size - total;

            if (remaining >= os::OSHeapCell::SIZE + 32) {
                // Split: create a new free cell after the allocated block
                uint32_t new_cell = cell + total;
                mem->write32(new_cell + 0, prev);
                mem->write32(new_cell + 4, next);
                mem->write32(new_cell + 8, remaining);

                // Update links
                if (prev) mem->write32(prev + 4, new_cell);
                else      heap.free_head = new_cell;
                if (next) mem->write32(next + 0, new_cell);

                // Mark allocated cell with its total size
                mem->write32(cell + 8, total);
            } else {
                // Use entire cell (don't split tiny remainder)
                total = cell_size;
                if (prev) mem->write32(prev + 4, next);
                else      heap.free_head = next;
                if (next) mem->write32(next + 0, prev);
            }

            // Return pointer past the header (usable memory starts after cell header)
            ctx->r[3] = cell + os::OSHeapCell::SIZE;
            return;
        }
        cell = mem->read32(cell + 4); // next
    }

    printf("[OS] OSAlloc: out of memory! (heap=%d, requested=%u)\n", g_current_heap, req_size);
    ctx->r[3] = 0;
}

// OSFree(void* ptr)
// Returns the block to the current heap's free list with address-ordered
// insertion and coalescing of adjacent free blocks.
static void os_free(PPCContext* ctx, Memory* mem) {
    uint32_t ptr = ctx->r[3];
    if (!ptr) return;

    if (g_current_heap < 0 || g_current_heap >= MAX_HEAPS || !g_heaps[g_current_heap].active) {
        printf("[OS] OSFree: no active heap!\n");
        return;
    }

    HeapInfo& heap = g_heaps[g_current_heap];

    // The cell header is right before the pointer
    uint32_t cell = ptr - os::OSHeapCell::SIZE;
    uint32_t cell_size = mem->read32(cell + 8);

    // Insert into free list (sorted by address for coalescing)
    uint32_t prev = 0;
    uint32_t cur = heap.free_head;
    while (cur && cur < cell) {
        prev = cur;
        cur = mem->read32(cur + 4);
    }

    mem->write32(cell + 0, prev);
    mem->write32(cell + 4, cur);

    if (prev) mem->write32(prev + 4, cell);
    else      heap.free_head = cell;
    if (cur)  mem->write32(cur + 0, cell);

    // Coalesce with next block
    if (cur && cell + cell_size == cur) {
        uint32_t next_size = mem->read32(cur + 8);
        uint32_t next_next = mem->read32(cur + 4);
        mem->write32(cell + 4, next_next);
        mem->write32(cell + 8, cell_size + next_size);
        if (next_next) mem->write32(next_next + 0, cell);
        cell_size += next_size;
    }

    // Coalesce with previous block
    if (prev) {
        uint32_t prev_size = mem->read32(prev + 8);
        if (prev + prev_size == cell) {
            mem->write32(prev + 4, mem->read32(cell + 4));
            mem->write32(prev + 8, prev_size + cell_size);
            uint32_t cell_next = mem->read32(cell + 4);
            if (cell_next) mem->write32(cell_next + 0, prev);
        }
    }
}

// =============================================================================
// OSCache -- Cache operations (no-ops in recompilation)
//
// The GameCube has separate L1 data and instruction caches. Games flush or
// invalidate cache lines before DMA transfers or after modifying code in
// memory. Since we don't emulate the cache hierarchy, these are no-ops.
//
// Reference: libogc ogc/cache.h
// =============================================================================

static void os_dcache_flush(PPCContext* ctx, Memory* mem) {
    // DCFlushRange(void* addr, uint32_t size) -- no-op in recompilation
}

static void os_dcache_invalidate(PPCContext* ctx, Memory* mem) {
    // DCInvalidateRange(void* addr, uint32_t size) -- no-op
}

static void os_dcache_store(PPCContext* ctx, Memory* mem) {
    // DCStoreRange(void* addr, uint32_t size) -- no-op
}

static void os_icache_invalidate(PPCContext* ctx, Memory* mem) {
    // ICInvalidateRange(void* addr, uint32_t size): no instruction cache to flush, but the guest rewrote the memory:
    // a REL module that was linked there is gone (docs/REL_MODULES.md).
    rel_invalidate_range(ctx->r[3], ctx->r[4]);
}

// =============================================================================
// Console / Debug Output
//
// The SDK provides OSReport for debug printf, OSPanic for assertions, and
// OSFatal for unrecoverable errors. We forward these to the host's stdout/
// stderr so developers can see diagnostic output from the recompiled game.
//
// Reference: libogc ogc/system.h
// =============================================================================

static std::string expand_guest_format(PPCContext* ctx, Memory* mem, const std::string& fmt, int first);

static void os_report(PPCContext* ctx, Memory* mem) {
    // OSReport(const char* fmt, ...): the integer and string arguments are expanded (r4..r10); floating-point
    // conversions stay visible as written.
    uint32_t fmt_addr = ctx->r[3];
    std::string fmt;
    for (int i = 0; i < 511; ++i) {
        char c = (char)mem->read8(fmt_addr + i);
        if (c == 0) break;
        fmt += c;
    }
    printf("[GameCube] %s", expand_guest_format(ctx, mem, fmt, 4).c_str());
}

// Expands the printf-style message of a guest variadic call whose integer arguments start at GPR `first` (the PowerPC ABI
// passes the first eight integer arguments in r3..r10). Handles the conversions the SDK's own messages use (%d %i %u %x %X %c
// %s %%, with width/precision and `l`); floating-point arguments (FPRs) are not expanded.
static std::string expand_guest_format(PPCContext* ctx, Memory* mem, const std::string& fmt, int first) {
    auto read_str = [&](uint32_t addr) {
        std::string s;
        for (int j = 0; j < 256; j++) {
            char c = (char)mem->read8(addr + j);
            if (c == 0) break;
            s += c;
        }
        return s;
    };
    std::string out;
    int arg = first;
    for (size_t i = 0; i < fmt.size(); ++i) {
        if (fmt[i] != '%') {
            out += fmt[i];
            continue;
        }
        std::string spec = "%";
        ++i;
        while (i < fmt.size() && (std::isdigit((unsigned char)fmt[i]) || fmt[i] == '-' || fmt[i] == '.' || fmt[i] == 'l')) {
            if (fmt[i] != 'l') spec += fmt[i];
            ++i;
        }
        if (i >= fmt.size()) break;
        const char conv = fmt[i];
        if (conv == '%') {
            out += '%';
            continue;
        }
        const uint32_t v = arg <= 10 ? ctx->r[arg] : 0;
        char buf[64];
        if (conv == 's') {
            ++arg;
            out += read_str(v);
        } else if (conv == 'd' || conv == 'i') {
            ++arg;
            std::snprintf(buf, sizeof buf, (spec + "d").c_str(), int32_t(v));
            out += buf;
        } else if (conv == 'u' || conv == 'x' || conv == 'X' || conv == 'c') {
            ++arg;
            std::snprintf(buf, sizeof buf, (spec + conv).c_str(), v);
            out += buf;
        } else {
            out += spec + conv;  // unsupported conversion: left visible
        }
    }
    return out;
}

static void os_panic(PPCContext* ctx, Memory* mem) {
    // OSPanic(const char* file, int line, const char* msg, ...)
    uint32_t file_addr = ctx->r[3];
    uint32_t line = ctx->r[4];
    uint32_t msg_addr = ctx->r[5];

    auto read_str = [&](uint32_t addr) -> std::string {
        std::string s;
        for (int j = 0; j < 256; j++) {
            char c = (char)mem->read8(addr + j);
            if (c == 0) break;
            s += c;
        }
        return s;
    };

    std::string file = read_str(file_addr);
    std::string msg = expand_guest_format(ctx, mem, read_str(msg_addr), 6);
    fprintf(stderr, "[GameCube PANIC] %s:%u: %s\n", file.c_str(), line, msg.c_str());
    // A console halts in OSPanic. Carrying on (e.g. after a failed allocation) makes the game read files into guest
    // address 0 and spin in garbage: say what happened and stop (GCRECOMP_PANIC_CONTINUE=1 restores the old behaviour).
    const char* cont = std::getenv("GCRECOMP_PANIC_CONTINUE");
    if (cont && *cont && *cont != '0') return;
    print_guest_backtrace(ctx);
    dump_guest_heaps("at OSPanic", ctx, true);
    fatal_stop("OSPanic: the game halted itself (docs/DEBUGGING.md, \"Failing loudly\"); GCRECOMP_PANIC_CONTINUE=1 to go on");
}

static void os_fatal(PPCContext* ctx, Memory* mem) {
    // OSFatal(const char* msg) -- display fatal error and halt
    uint32_t msg_addr = ctx->r[3];
    char buf[256];
    int i = 0;
    while (i < 255) {
        char c = (char)mem->read8(msg_addr + i);
        if (c == 0) break;
        buf[i++] = c;
    }
    buf[i] = 0;
    fprintf(stderr, "[GameCube FATAL] %s\n", buf);
}

// =============================================================================
// String / Memory Utilities
//
// The Dolphin SDK links against Metrowerks' CRT, which provides standard C
// memory and string functions. We intercept these and forward to the host CRT,
// translating emulated addresses to host pointers.
//
// Reference: ISO C standard library (memset, memcpy, strlen, etc.)
// =============================================================================

static void os_memset(PPCContext* ctx, Memory* mem) {
    uint32_t dst = ctx->r[3];
    uint8_t val = (uint8_t)ctx->r[4];
    uint32_t n = ctx->r[5];
    mem->guard_range(dst, n);
    uint8_t* ptr = mem->translate(dst);
    if (ptr) memset(ptr, val, n);
    mem->mark_written(dst, n);
    ctx->r[3] = dst; // return dst
}

static void os_memcpy(PPCContext* ctx, Memory* mem) {
    uint32_t dst = ctx->r[3];
    uint32_t src = ctx->r[4];
    uint32_t n = ctx->r[5];
    mem->guard_range(dst, n);
    uint8_t* d = mem->translate(dst);
    const uint8_t* s = mem->read_ptr(src);
    if (d && s) memcpy(d, s, n);
    mem->mark_written(dst, n);
    ctx->r[3] = dst;
}

static void os_memmove(PPCContext* ctx, Memory* mem) {
    uint32_t dst = ctx->r[3];
    uint32_t src = ctx->r[4];
    uint32_t n = ctx->r[5];
    mem->guard_range(dst, n);
    uint8_t* d = mem->translate(dst);
    const uint8_t* s = mem->read_ptr(src);
    if (d && s) memmove(d, s, n);
    mem->mark_written(dst, n);
    ctx->r[3] = dst;
}

static void os_memcmp(PPCContext* ctx, Memory* mem) {
    uint32_t a = ctx->r[3];
    uint32_t b = ctx->r[4];
    uint32_t n = ctx->r[5];
    const uint8_t* pa = mem->translate(a);
    const uint8_t* pb = mem->translate(b);
    ctx->r[3] = (uint32_t)memcmp(pa, pb, n);
}

static void os_strlen(PPCContext* ctx, Memory* mem) {
    uint32_t s = ctx->r[3];
    uint32_t len = 0;
    while (mem->read8(s + len) != 0 && len < 0x100000) len++;
    ctx->r[3] = len;
}

static void os_strcmp(PPCContext* ctx, Memory* mem) {
    uint32_t a = ctx->r[3];
    uint32_t b = ctx->r[4];
    const char* pa = (const char*)mem->translate(a);
    const char* pb = (const char*)mem->translate(b);
    ctx->r[3] = (uint32_t)strcmp(pa, pb);
}

static void os_strcpy(PPCContext* ctx, Memory* mem) {
    uint32_t dst = ctx->r[3];
    uint32_t src = ctx->r[4];
    char* d = (char*)mem->translate(dst);
    const char* s = (const char*)mem->read_ptr(src);
    if (d && s) strcpy(d, s);
    if (d) mem->mark_written(dst, (uint32_t)strlen(d) + 1);
    ctx->r[3] = dst;
}

static void os_strncpy(PPCContext* ctx, Memory* mem) {
    uint32_t dst = ctx->r[3];
    uint32_t src = ctx->r[4];
    uint32_t n = ctx->r[5];
    char* d = (char*)mem->translate(dst);
    const char* s = (const char*)mem->read_ptr(src);
    if (d && s) strncpy(d, s, n);
    mem->mark_written(dst, n);
    ctx->r[3] = dst;
}

// =============================================================================
// Math Functions (CRT passthrough)
//
// The SDK's math library (from Metrowerks CRT) provides standard math
// functions. We forward to the host's libm. Arguments and return values
// use the FPR convention: first FP arg in f1, second in f2, result in f1.
//
// Reference: Metrowerks CodeWarrior floating-point ABI
// =============================================================================

static void os_sinf(PPCContext* ctx, Memory* mem) {
    ctx->f[1] = sin(ctx->f[1]);
}

static void os_cosf(PPCContext* ctx, Memory* mem) {
    ctx->f[1] = cos(ctx->f[1]);
}

static void os_tanf(PPCContext* ctx, Memory* mem) {
    ctx->f[1] = tan(ctx->f[1]);
}

static void os_atanf(PPCContext* ctx, Memory* mem) {
    ctx->f[1] = atan(ctx->f[1]);
}

static void os_atan2f(PPCContext* ctx, Memory* mem) {
    ctx->f[1] = atan2(ctx->f[1], ctx->f[2]);
}

static void os_sqrtf(PPCContext* ctx, Memory* mem) {
    ctx->f[1] = sqrt(ctx->f[1]);
}

static void os_floorf(PPCContext* ctx, Memory* mem) {
    ctx->f[1] = floor(ctx->f[1]);
}

static void os_ceilf(PPCContext* ctx, Memory* mem) {
    ctx->f[1] = ceil(ctx->f[1]);
}

static void os_fabsf(PPCContext* ctx, Memory* mem) {
    ctx->f[1] = fabs(ctx->f[1]);
}

static void os_fmodf(PPCContext* ctx, Memory* mem) {
    ctx->f[1] = fmod(ctx->f[1], ctx->f[2]);
}

static void os_powf(PPCContext* ctx, Memory* mem) {
    ctx->f[1] = pow(ctx->f[1], ctx->f[2]);
}

static void os_logf(PPCContext* ctx, Memory* mem) {
    ctx->f[1] = log(ctx->f[1]);
}

static void os_expf(PPCContext* ctx, Memory* mem) {
    ctx->f[1] = exp(ctx->f[1]);
}

// =============================================================================
// DVD File System
//
// Intercepts Dolphin SDK disc-read functions and serves data from extracted
// game files on the host filesystem. DVDOpen translates the game path to a
// host path relative to the configured game root directory, then uses
// standard C file I/O.
//
// DVDReadAsync is implemented synchronously (reads immediately, then calls
// the callback). This is correct for single-threaded recompilation since
// no other code runs between the read request and the callback.
//
// Reference: libogc ogc/dvd.h (DVDOpen, DVDClose, DVDReadPrio)
// =============================================================================

struct DVDFileEntry {
    std::string host_path;
    uint32_t    offset;     // Offset on the virtual disc
    uint32_t    size;
};

static std::string g_game_root;  // Root directory of extracted game files
// disc path -> host path below g_game_root, from `<game root>/../paths.tsv` (written by the disc extractor
// when it has to rename a file that a host cannot hold, e.g. "con" or "a?b" on Windows). Empty when the file
// is missing: the disc names are then the host names.
static std::unordered_map<std::string, std::string> g_path_map;        // exact disc path
static std::unordered_map<std::string, std::string> g_path_map_folded;  // ASCII-lower-cased disc path (first wins)

static std::string disc_key(const std::string& path, bool fold) {
    std::string k;
    for (char c : path) {
        if (c == '\\') c = '/';
        if (fold) c = (char)std::tolower((unsigned char)c);
        if (c == '/' && (k.empty() || k.back() == '/')) continue;  // leading and doubled separators
        k.push_back(c);
    }
    return k;
}

static void load_path_map(const std::string& root) {
    g_path_map.clear();
    g_path_map_folded.clear();
    std::ifstream in(std::filesystem::path(root).parent_path() / "paths.tsv", std::ios::binary);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t tab = line.find('\t');
        if (tab == std::string::npos) continue;
        const std::string disc = line.substr(0, tab), host = line.substr(tab + 1);
        g_path_map.emplace(disc_key(disc, false), host);
        g_path_map_folded.emplace(disc_key(disc, true), host);  // keeps the first of names that differ only by case
    }
}
static std::unordered_map<uint32_t, FILE*> g_open_dvd_files;  // fileinfo addr -> FILE*
static std::unordered_map<uint32_t, std::string> g_open_dvd_names;  // fileinfo addr -> disc path (for the [io] lines)

// GCRECOMP_BENCH=1: a file operation of the guest's thread that took 20 ms or more is logged as
//   [io] t=<s> <op> <ms> ms <file> (<bytes> bytes at <offset>)
// to tell a slow open (path resolution, the host's antivirus) from a slow read (docs/DEBUGGING.md, "Slow file operations").
struct IoTimer {
    const char* op;
    const std::string& file;
    int64_t bytes, offset;
    uint64_t start = bench::g_timing ? bench::now_ns() : 0;
    IoTimer(const char* o, const std::string& f, int64_t b = 0, int64_t off = 0) : op(o), file(f), bytes(b), offset(off) {}
    ~IoTimer() {
        if (!bench::g_timing) return;
        const double ms = double(bench::now_ns() - start) * 1e-6;
        if (ms >= 20) std::fprintf(stderr, "[io] t=%.3f %s %.0f ms %s (%lld bytes at %lld)\n", double(bench::now_ns() - bench::frames::start_ns()) * 1e-9, op, ms, file.c_str(), (long long)bytes, (long long)offset);
    }
};
static std::mutex g_opened_mu;
static std::vector<std::string> g_opened_files;  // paths opened since take_opened_disc_files

void take_opened_disc_files(std::vector<std::string>& out) {
    std::lock_guard<std::mutex> lk(g_opened_mu);
    for (std::string& p : g_opened_files) out.push_back(std::move(p));
    g_opened_files.clear();
}

void note_opened_disc_file(const std::string& path) {
    std::lock_guard<std::mutex> lk(g_opened_mu);
    g_opened_files.push_back(path);
}

// The disc's file system is case-insensitive; the host's usually is not (the game asks for "s/se.snd"
// where the extracted disc has "S/se.snd"). Returns `path` below `root` with each component matched
// ignoring case, or an empty string when there is no such file.
static std::string resolve_disc_path(const std::string& root, const std::string& path) {
    namespace fs = std::filesystem;
    if (!g_path_map.empty()) {  // renamed files: the map is authoritative, an exact disc name wins over a case-folded one
        auto it = g_path_map.find(disc_key(path, false));
        if (it != g_path_map.end()) return (fs::path(root) / it->second).string();
        it = g_path_map_folded.find(disc_key(path, true));
        if (it != g_path_map_folded.end()) return (fs::path(root) / it->second).string();
        // not a file of the map (a directory, or no such file): fall through to the plain lookup
    }
    fs::path current = root;
    size_t pos = 0;
    while (pos < path.size()) {
        size_t end = path.find_first_of("/\\", pos);
        if (end == std::string::npos) end = path.size();
        const std::string part = path.substr(pos, end - pos);
        pos = end + 1;
        if (part.empty() || part == ".") continue;
        std::error_code ec;
        if (fs::exists(current / part, ec)) {
            current /= part;
            continue;
        }
        bool found = false;
        for (const auto& entry : fs::directory_iterator(current, ec)) {
            const std::string name = entry.path().filename().string();
            if (name.size() == part.size() &&
                std::equal(name.begin(), name.end(), part.begin(), [](char a, char b) { return std::tolower((unsigned char)a) == std::tolower((unsigned char)b); })) {
                current /= name;
                found = true;
                break;
            }
        }
        if (!found) return {};
    }
    return current.string();
}

// Opens the disc file `path` for the DVDFileInfo at `info_addr`. Returns false when it does not exist.
static bool open_disc_file(const char* path, uint32_t info_addr, Memory* mem) {
    const std::string io_name = path;
    IoTimer io_timer("open", io_name);
    // Convert game path to host path. Never open root/path first: with renamed files it can be another file
    // (disc "case.bin" and "Case.bin" are told apart by paths.tsv, not by the host).
    std::string host_path = g_game_root + "/" + path;
    for (char& c : host_path) {
        if (c == '\\') c = '/';
    }
    FILE* fp = nullptr;
    const std::string resolved = resolve_disc_path(g_game_root, path);
    if (!resolved.empty()) fp = fopen(resolved.c_str(), "rb");
    if (!fp) {
        printf("[DVD] Open failed: %s (host: %s)\n", path, host_path.c_str());
        return false;
    }
    fseek(fp, 0, SEEK_END);
    uint32_t file_size = (uint32_t)ftell(fp);
    fseek(fp, 0, SEEK_SET);

    // Write file info to emulated memory
    mem->write32(info_addr + os::DVDFileInfo::OFF_START, 0);
    mem->write32(info_addr + os::DVDFileInfo::OFF_LENGTH, file_size);

    // A handle that is opened again (without DVDClose) must not leak its FILE.
    auto it = g_open_dvd_files.find(info_addr);
    if (it != g_open_dvd_files.end()) fclose(it->second);
    g_open_dvd_files[info_addr] = fp;
    g_open_dvd_names[info_addr] = io_name;
    io_timer.bytes = file_size;

    rel_note_open(path);
    printf("[DVD] Open: %s (%u bytes)\n", path, file_size);
    {   // GCRECOMP_TRACE_HEAP=1 (summary) or 2 (with the biggest blocks): the game's heaps at every file open
        // (docs/DEBUGGING.md, "Failing loudly")
        static const int trace_heap = [] {
            const char* v = std::getenv("GCRECOMP_TRACE_HEAP");
            return v && *v ? std::atoi(v) : 0;
        }();
        if (trace_heap) dump_guest_heaps(path, &g_ctx, trace_heap >= 2);
    }
    note_opened_disc_file(path);
    return true;
}

static std::string read_guest_path(Memory* mem, uint32_t addr) {
    std::string path;
    for (int i = 0; i < 255; ++i) {
        char c = (char)mem->read8(addr + i);
        if (c == 0) break;
        path.push_back(c);
    }
    return path;
}

// DVDOpen(const char* path, DVDFileInfo* info) -> BOOL
static void dvd_open(PPCContext* ctx, Memory* mem) {
    ctx->r[3] = open_disc_file(read_guest_path(mem, ctx->r[3]).c_str(), ctx->r[4], mem) ? 1 : 0;
}

// There is no FST in guest memory, so a disc "entry number" is an index into this table of the paths
// DVDConvertPathToEntrynum has returned (entry 0 is the root directory in the real file system).
static std::vector<std::string> g_dvd_entries;

// DVDConvertPathToEntrynum(const char* path) -> s32 (-1 when the path does not exist)
// Games with a movie player (the Hudson HVQM4 one of Tales of Symphonia) open "mov/op.h4m" by entry number.
static void dvd_convert_path_to_entrynum(PPCContext* ctx, Memory* mem) {
    const std::string path = read_guest_path(mem, ctx->r[3]);
    if (resolve_disc_path(g_game_root, path).empty()) {
        ctx->r[3] = (uint32_t)-1;
        return;
    }
    for (size_t i = 0; i < g_dvd_entries.size(); ++i) {
        if (g_dvd_entries[i] == path) {
            ctx->r[3] = (uint32_t)(i + 1);
            return;
        }
    }
    g_dvd_entries.push_back(path);
    ctx->r[3] = (uint32_t)g_dvd_entries.size();
}

// DVDFastOpen(s32 entrynum, DVDFileInfo* info) -> BOOL
static void dvd_fast_open(PPCContext* ctx, Memory* mem) {
    const uint32_t entry = ctx->r[3];
    if (entry == 0 || entry > g_dvd_entries.size()) {
        ctx->r[3] = 0;
        return;
    }
    ctx->r[3] = open_disc_file(g_dvd_entries[entry - 1].c_str(), ctx->r[4], mem) ? 1 : 0;
}

// DVDClose(DVDFileInfo* info)
static void dvd_close(PPCContext* ctx, Memory* mem) {
    uint32_t info_addr = ctx->r[3];
    auto it = g_open_dvd_files.find(info_addr);
    if (it != g_open_dvd_files.end()) {
        fclose(it->second);
        g_open_dvd_files.erase(it);
        g_open_dvd_names.erase(info_addr);
    }
    ctx->r[3] = 1;
}

// DVDReadPrio(DVDFileInfo* info, void* buf, int32_t length, int32_t offset, int32_t prio)
// Synchronous read from disc file. Returns number of bytes read in r3.
static void dvd_read_prio(PPCContext* ctx, Memory* mem) {
    uint32_t info_addr = ctx->r[3];
    uint32_t buf_addr  = ctx->r[4];
    int32_t  length    = (int32_t)ctx->r[5];
    int32_t  offset    = (int32_t)ctx->r[6];

    auto it = g_open_dvd_files.find(info_addr);
    if (it != g_open_dvd_files.end()) {
        FILE* fp = it->second;
        static const std::string unknown = "?";
        const auto name = g_open_dvd_names.find(info_addr);
        IoTimer io_timer("read", name != g_open_dvd_names.end() ? name->second : unknown, length, offset);
        fseek(fp, offset, SEEK_SET);

        mem->guard_range(buf_addr, length > 0 ? (uint32_t)length : 0);
        uint8_t* dst = mem->translate(buf_addr);
        if (dst) {
            size_t read = fread(dst, 1, length, fp);
            // A file occupies whole 32 byte blocks of the disc, and the drive transfers the
            // whole request (and reports its length) when it ends inside the last block. The
            // movie reader asks for 24064 bytes at the end of a 69230062 byte file and treats a
            // shorter transfer as an error. Past the last block the transfer stays short.
            fseek(fp, 0, SEEK_END);
            const int64_t size = ftell(fp);
            const int64_t padded_end = (size + 31) & ~int64_t(31);
            if ((int64_t)read < length && offset >= 0 && (int64_t)offset + length <= padded_end) {
                std::memset(dst + read, 0, length - read);
                read = (size_t)length;
            }
            mem->mark_written(buf_addr, length > 0 ? (uint32_t)length : 0);
            ctx->r[3] = (uint32_t)read;
        } else {
            ctx->r[3] = 0;
        }
    } else {
        printf("[DVD] ReadPrio: invalid file info 0x%08X\n", info_addr);
        ctx->r[3] = 0;
    }
}

// =============================================================================
// Disc Image (ISO) Support
//
// Mounts a GameCube disc image and loads the FST into emulated memory.
// Once mounted, disc_read() can serve raw data from any offset.
// =============================================================================

static FILE* g_disc_image = nullptr;
static uint32_t g_fst_ram_addr = 0;

bool mount_disc_image(const char* iso_path, Memory* mem) {
    if (g_disc_image) {
        fclose(g_disc_image);
        g_disc_image = nullptr;
    }

    FILE* fp = fopen(iso_path, "rb");
    if (!fp) {
        fprintf(stderr, "[DVD] Failed to open disc image: %s\n", iso_path);
        return false;
    }

    // Read disc header (first 0x440 bytes)
    uint8_t header[0x0440];
    if (fread(header, 1, sizeof(header), fp) != sizeof(header)) {
        fprintf(stderr, "[DVD] Failed to read disc header\n");
        fclose(fp);
        return false;
    }

    // Read big-endian 32-bit values from header
    auto be32 = [](const uint8_t* p) -> uint32_t {
        return (p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
    };

    // Game ID (first 6 bytes)
    char game_id[7] = {};
    memcpy(game_id, header, 6);

    // FST location
    uint32_t fst_offset = be32(header + 0x0424);
    uint32_t fst_size   = be32(header + 0x0428);

    printf("[DVD] Disc image: %s\n", iso_path);
    printf("[DVD]   Game ID: %s\n", game_id);
    printf("[DVD]   FST offset: 0x%08X, size: %u bytes\n", fst_offset, fst_size);

    if (fst_size == 0 || fst_size > 0x200000) {  // Sanity: < 2MB
        fprintf(stderr, "[DVD] Invalid FST size\n");
        fclose(fp);
        return false;
    }

    // Read FST
    std::vector<uint8_t> fst_data(fst_size);
    fseek(fp, fst_offset, SEEK_SET);
    if (fread(fst_data.data(), 1, fst_size, fp) != fst_size) {
        fprintf(stderr, "[DVD] Failed to read FST\n");
        fclose(fp);
        return false;
    }

    // Place FST near top of emulated RAM (below arena end)
    g_fst_ram_addr = 0x81600000;
    uint8_t* fst_dst = mem->translate(g_fst_ram_addr);
    memcpy(fst_dst, fst_data.data(), fst_size);
    mem->mark_written(g_fst_ram_addr, (uint32_t)fst_size);

    // Set OS low-memory FST pointers
    mem->write32(hw::OS_FST_ADDR, g_fst_ram_addr);
    mem->write32(hw::OS_FST_MAX_LEN, fst_size);

    uint32_t num_entries = be32(fst_data.data() + 8);
    printf("[DVD]   FST loaded at 0x%08X (%u entries)\n", g_fst_ram_addr, num_entries);

    g_disc_image = fp;
    return true;
}

size_t disc_read(uint32_t disc_offset, void* dst, size_t length) {
    if (!g_disc_image || !dst || length == 0) return 0;
    fseek(g_disc_image, disc_offset, SEEK_SET);
    return fread(dst, 1, length, g_disc_image);
}

bool is_disc_mounted() {
    return g_disc_image != nullptr;
}

static uint32_t g_main_thread_addr = 0;

// Threads, mutexes, message queues and alarms: src/os/threads.cpp (bound through src/os/thread_funcs.cpp).

// =============================================================================
// Low-Memory Initialization
//
// Sets up the values that the Dolphin OS bootloader (BS2/IPL) normally writes
// to low memory during the boot sequence. This must be called before the
// game's OSInit or main entry point, as SDK initialization code reads these
// addresses to determine hardware configuration, memory layout, and game
// identity.
//
// The GameConfig struct provides game-specific values (game ID, company code,
// arena bounds) so this function remains game-agnostic.
//
// Reference:
//   - libogc __lowmem_init (ogc/system.c): boot magic, clock speeds, pads
//   - Pureikyubu HLE/os.cpp: low-memory layout documentation
//   - GameCubeRecompiled: arena and thread initialization pattern
// =============================================================================

uint32_t os_tv_format_for_region(char region) {
    switch (region) {
        case 'P': case 'D': case 'F': case 'I': case 'S': case 'H': case 'U': case 'X': case 'Y': case 'Z': case 'R':
            return hw::OS_TV_FORMAT_PAL;
        default:  // E, J, K, W and anything unknown: NTSC, the state before this was written
            return hw::OS_TV_FORMAT_NTSC;
    }
}

uint32_t arena_hi_for_fst(uint32_t ram_size, uint32_t fst_max_size) {
    return (hw::MEM1_BASE + ram_size - fst_max_size) & ~31u;
}

uint32_t disc_fst_max_size(const char* boot_bin_path) {
    FILE* f = std::fopen(boot_bin_path, "rb");
    if (!f) return 0;
    uint8_t b[4] = {0, 0, 0, 0};
    const bool ok = std::fseek(f, 0x42C, SEEK_SET) == 0 && std::fread(b, 1, 4, f) == 4;
    std::fclose(f);
    return ok ? (uint32_t(b[0]) << 24) | (uint32_t(b[1]) << 16) | (uint32_t(b[2]) << 8) | b[3] : 0;
}

void init_low_memory(Memory* mem, const GameConfig& config) {
    printf("[OS] Initializing low memory (Dolphin OS boot state)...\n");

    // Game ID (4 bytes) and company/maker code (2 bytes) from the disc header
    for (int i = 0; i < 4 && config.game_id[i]; i++) {
        mem->write8(hw::OS_DVD_GAME_ID + i, (uint8_t)config.game_id[i]);
    }
    for (int i = 0; i < 2 && config.company_code[i]; i++) {
        mem->write8(hw::OS_DVD_COMPANY + i, (uint8_t)config.company_code[i]);
    }
    mem->write8(hw::OS_DVD_DISC_NUM, config.disc_number);
    mem->write8(hw::OS_DVD_VERSION, config.disc_version);

    // Console type (configurable: retail GC, devkit, Triforce, etc.)
    mem->write32(hw::OS_CONSOLE_TYPE, config.console_type);

    // Physical memory size (configurable: 24 MB for GC, 48 MB for Triforce, etc.)
    mem->write32(hw::OS_PHYSICAL_MEM_SIZE, config.ram_size);
    mem->write32(hw::OS_SIMULATED_MEM_SIZE, config.ram_size);

    // Clock speeds (the game reads these for timing calculations)
    const bool wii = config.mem2_size != 0;
    mem->write32(hw::OS_BUS_CLOCK, wii ? hw::WII_BUS_CLOCK_HZ : hw::BUS_CLOCK_HZ);
    mem->write32(hw::OS_CPU_CLOCK, wii ? hw::WII_CPU_CLOCK_HZ : hw::CPU_CLOCK_HZ);

    // Arena bounds (initial -- the game's OSInit will adjust these). The high bound is where the FST starts, as on a
    // console; GCRECOMP_ARENA_HI=0xADDR overrides it (experiments, docs/DEBUGGING.md).
    uint32_t arena_hi = config.fst_max_size ? arena_hi_for_fst(config.ram_size, config.fst_max_size) : config.arena_hi;
    if (const char* e = std::getenv("GCRECOMP_ARENA_HI"); e && *e) arena_hi = (uint32_t)std::strtoul(e, nullptr, 0);
    mem->write32(hw::OS_ARENA_LO, config.arena_lo);
    mem->write32(hw::OS_ARENA_HI, arena_hi);

    // GCRECOMP_VI_HZ=60: a PAL game's retrace at the 60 Hz field rate (vi::set_pal_at_60hz); anything else leaves the standard's rate.
    if (const char* e = std::getenv("GCRECOMP_VI_HZ")) vi::set_pal_at_60hz(std::strcmp(e, "60") == 0);
    // Video standard: the IPL of a console sets it from its region and VIInit/VIConfigure read it. Left at 0 (NTSC) a PAL game
    // that asks VIConfigure for a PAL mode trips the SDK's "Tried to change mode from (0) to (1), which is forbidden" panic.
    const uint32_t tv_format = os_tv_format_for_region(config.game_id[3]);
    mem->write32(hw::OS_TV_FORMAT, tv_format);
    // The IPL also leaves the Video Interface enabled in that standard (VI_DISP_CONFIG: bit 0 enable, bits 8-9 format).
    // VIInit treats a disabled VI as a cold start and calls __VIInit(NTSC), which stores NTSC (0) over OSTVFormat again.
    mem->write16(vi::kRegBase + vi::kRegDispConfig, uint16_t(1 | (tv_format << 8)));
    // And with the retrace interrupt running (display interrupt 0 enabled): VIInit then waits for the first retrace to flush
    // its settings, which never comes if nothing enabled the interrupt, as __VIInit did on a cold start.
    mem->write32(vi::kRegBase + vi::kRegDispInt0, vi::kDispIntEnb | (1u << 16) | 1u);

    // Boot magic (libogc writes 0x0D15EA5E at 0x80000020)
    mem->write32(hw::OS_BOOT_MAGIC, 0x0D15EA5E);
    mem->write32(hw::OS_BOOT_VERSION, 1);

    // RAM end address
    mem->write32(hw::OS_DEBUG_MONITOR, hw::MEM1_BASE + config.ram_size);
    mem->write32(hw::OS_DEBUG_FLAG, 0);

    // Production pads and devkit boot value (from libogc __lowmem_init)
    mem->write16(hw::OS_PRODUCTION_PADS, 6);
    mem->write32(hw::OS_DEVKIT_BOOT, 0xC0008000);

    // No BI2 or FST yet (set when DVD filesystem is mounted)
    mem->write32(hw::OS_BI2_ADDR, 0);
    mem->write32(hw::OS_FST_ADDR, 0);
    mem->write32(hw::OS_FST_MAX_LEN, 0);

    // Allocate and set up main thread at a fixed address above the exception table
    g_main_thread_addr = 0x80003800;
    mem->write32(hw::OS_CURRENT_THREAD, g_main_thread_addr);
    mem->write16(g_main_thread_addr + os::thread_off::STATE, os::OSThread::STATE_RUNNING);
    mem->write32(g_main_thread_addr + os::thread_off::PRIORITY, 16);
    mem->write32(g_main_thread_addr + os::thread_off::BASE_PRIORITY, 16);

    // Build a display string for the game ID
    char id_str[8] = {0};
    for (int i = 0; i < 4 && config.game_id[i]; i++) id_str[i] = config.game_id[i];
    for (int i = 0; i < 2 && config.company_code[i]; i++) id_str[4 + i] = config.company_code[i];
    id_str[6] = 0;

    // RAM end (use configured size, not hardcoded MEM1_SIZE)
    mem->write32(hw::OS_RAM_END, hw::MEM1_BASE + config.ram_size);

    if (wii) {
        // What the IOS leaves for a title: MEM1 and MEM2 sizes and arenas, the IOS's own heap at the top of MEM2.
        mem->write32(hw::WII_MEM1_SIZE_INFO, config.ram_size);
        mem->write32(hw::WII_MEM1_SIM_SIZE, config.ram_size);
        mem->write32(hw::WII_MEM1_END, hw::MEM1_BASE + config.ram_size);
        mem->write32(hw::WII_MEM1_ARENA_LO, 0);
        mem->write32(hw::WII_MEM1_ARENA_HI, arena_hi);
        mem->write32(hw::WII_MEM2_SIZE_INFO, config.mem2_size);
        mem->write32(hw::WII_MEM2_SIM_SIZE, config.mem2_size);
        // GCRECOMP_MEM2_ARENA_HI=0xADDR: where the MEM2 arena ends; the IOS heap (IPC buffers, 128 KB) follows it and the usable MEM2 ends
        // after that. 
        uint32_t mem2_hi = hw::WII_MEM2_ARENA_DEFAULT_HI;
        if (const char* e = std::getenv("GCRECOMP_MEM2_ARENA_HI"); e && *e) mem2_hi = (uint32_t)std::strtoul(e, nullptr, 0);
        const uint32_t mem2_end = mem2_hi + (hw::WII_MEM2_USABLE_END - hw::WII_MEM2_ARENA_DEFAULT_HI);
        mem->write32(hw::WII_MEM2_END, mem2_end);
        mem->write32(hw::WII_MEM2_ARENA_LO, hw::WII_MEM2_ARENA_DEFAULT_LO);
        mem->write32(hw::WII_MEM2_ARENA_HI, mem2_hi);
        mem->write32(hw::WII_IOS_HEAP_LO, mem2_hi);
        mem->write32(hw::WII_IOS_HEAP_HI, mem2_end);
        mem->write32(hw::WII_HOLLYWOOD_VERSION, 0x11);
        mem->write32(hw::WII_IOS_VERSION, 0x0009001F);
    }

    printf("[OS] Low memory initialized.\n");
    printf("[OS]   Game ID:     %s\n", id_str);
    printf("[OS]   Console:     0x%08X\n", config.console_type);
    printf("[OS]   RAM:         %u MB\n", config.ram_size / (1024 * 1024));
    printf("[OS]   Bus clock:   %u MHz\n", mem->read32(hw::OS_BUS_CLOCK) / 1000000);
    printf("[OS]   CPU clock:   %u MHz\n", mem->read32(hw::OS_CPU_CLOCK) / 1000000);
    printf("[OS]   Arena:       0x%08X - 0x%08X\n",
           mem->read32(hw::OS_ARENA_LO), mem->read32(hw::OS_ARENA_HI));
}

// =============================================================================
// Video Interface
//
// No VI function is replaced: the game's own VIInit/VIConfigure/VIFlush/VIWaitForRetrace/VIGetRetraceCount run
// on the VI registers, and the retrace they wait for is the interrupt the scheduler raises (see gcrecomp/vi.h and
// gcrecomp/threads.h).
// =============================================================================

// Called at every VI retrace, on the thread that takes the interrupt (window events are pumped here).
void (*g_retrace_hook)() = nullptr;

static std::unordered_map<const char*, uint64_t>& hle_counters() {
    static std::unordered_map<const char*, uint64_t> counters;
    return counters;
}

void hle_count(const char* name) { ++hle_counters()[name]; }

void hle_dump(size_t top) {
    std::map<std::string, uint64_t> by_name;
    for (const auto& [name, n] : hle_counters()) by_name[name] += n;
    std::vector<std::pair<uint64_t, std::string>> sorted;
    for (const auto& [name, n] : by_name) sorted.push_back({n, name});
    std::sort(sorted.rbegin(), sorted.rend());
    for (size_t i = 0; i < sorted.size() && i < top; ++i)
        std::fprintf(stderr, "[hle] %-28s %llu\n", sorted[i].second.c_str(), (unsigned long long)sorted[i].first);
}

// =============================================================================
// Sound mode (OSGetSoundMode / OSSetSoundMode)
//
// The SDK keeps the console's sound setting in the SRAM flags (bit 2 set = stereo), which OSInit loads
// from the real SRAM through the EXI. OSInit does not run here, so that SRAM is all zero and the SDK
// reported mono: games that choose between a stereo and a mono mix or movie audio track by this setting
// (Tales of Symphonia: the intro movie's second audio track is a mono downmix, the software mixer folds
// the music) played everything as mono. A console (and Dolphin) is set to stereo by default.
// GCRECOMP_SOUND_MODE=mono selects the mono setting.
//
// Reference: libogc ogc/system.h (SYS_GetSoundMode / SYS_SetSoundMode: 0 mono, 1 stereo).
// =============================================================================

// The rest of the SRAM-derived settings, pinned to a standard console (English, no progressive scan, no
// EuRGB60, wireless id 0, counter bias 0): the SDK's own getters would return what the zeroed block holds, which
// is the same today, but nothing then guards it. tests/os_sound_mode_test.cpp pins the values.
static uint32_t g_sound_mode = [] {
    const char* v = std::getenv("GCRECOMP_SOUND_MODE");
    return uint32_t(v && std::strcmp(v, "mono") == 0 ? 0 : 1);
}();
static uint32_t g_language = 0;  // OS_LANG_ENGLISH

static void os_get_sound_mode(PPCContext* ctx, Memory*) { ctx->r[3] = g_sound_mode; }
static void os_set_sound_mode(PPCContext* ctx, Memory*) { g_sound_mode = ctx->r[3] == 0 ? 0 : 1; }
static void os_get_language(PPCContext* ctx, Memory*) { ctx->r[3] = g_language; }
static void os_set_language(PPCContext* ctx, Memory*) { g_language = ctx->r[3] & 0xFF; }
static void os_return_zero(PPCContext* ctx, Memory*) { ctx->r[3] = 0; }  // progressive, EuRGB60, wireless id, bias

// =============================================================================
// Init Stubs
//
// These are called during game boot but their real work is either handled
// elsewhere (e.g. runtime_init) or not needed in a recompilation context.
// =============================================================================

static void os_init_stub(PPCContext* ctx, Memory* mem) {
    printf("[OS] OSInit\n");
}

static void dvd_init_stub(PPCContext* ctx, Memory* mem) {
    printf("[DVD] DVDInit\n");
}

static void os_init_system_call_stub(PPCContext* ctx, Memory* mem) {
    printf("[OS] __OSInitSystemCall\n");
}

static void ps_init_stub(PPCContext* ctx, Memory* mem) {
    printf("[OS] PSInit\n");
}

static void dsp_init_stub(PPCContext* ctx, Memory* mem) {
    printf("[DSP] DSPInit\n");
}

// =============================================================================
// OS Function Registration
//
// Maps known SDK symbol names to our native HLE implementations. The
// recompiler's symbol map loader calls lookup_os_func() for each symbol
// to check whether a native replacement exists. If so, the replacement
// is registered in the FuncTable at the symbol's GameCube address.
//
// This table covers the most commonly used SDK functions. Game-specific
// projects can register additional functions in their own code.
//
// Reference: libogc function names (ogc/*.h headers)
// =============================================================================

struct OSFuncEntry {
    const char*    name;  // SDK symbol name (must match the game's symbol map exactly)
    RecompiledFunc func;  // Native replacement function
};

static const OSFuncEntry g_os_func_table[] = {
    // --- Timing ---
    { "OSGetTime",              os_get_time },
    { "OSGetTick",              os_get_tick },

    // --- Interrupts ---
    { "OSDisableInterrupts",    os_disable_interrupts },
    { "OSEnableInterrupts",     os_enable_interrupts },
    { "OSRestoreInterrupts",    os_restore_interrupts },
    { "__OSSetInterruptHandler", os_set_interrupt_handler },
    { "__OSGetInterruptHandler", os_get_interrupt_handler },

    // --- Arena ---
    { "OSGetArenaLo",           os_get_arena_lo },
    { "OSGetArenaHi",           os_get_arena_hi },
    { "OSSetArenaLo",           os_set_arena_lo },
    { "OSSetArenaHi",           os_set_arena_hi },

    // --- Heap ---
    { "OSCreateHeap",           os_create_heap },
    { "OSSetCurrentHeap",       os_set_current_heap },
    { "OSAlloc",                os_alloc },
    { "OSFree",                 os_free },

    // --- Cache (no-ops) ---
    { "DCFlushRange",           os_dcache_flush },
    { "DCInvalidateRange",      os_dcache_invalidate },
    { "DCStoreRange",           os_dcache_store },
    { "ICInvalidateRange",      os_icache_invalidate },

    // --- Debug ---
    { "OSReport",               os_report },
    { "OSPanic",                os_panic },
    { "OSFatal",                os_fatal },

    // --- CRT memory/string ---
    { "memset",                 os_memset },
    { "memcpy",                 os_memcpy },
    { "memmove",                os_memmove },
    { "memcmp",                 os_memcmp },
    { "strlen",                 os_strlen },
    { "strcmp",                  os_strcmp },
    { "strcpy",                 os_strcpy },
    { "strncpy",                os_strncpy },

    // --- Math ---
    { "sinf",                   os_sinf },
    { "cosf",                   os_cosf },
    { "tanf",                   os_tanf },
    { "atanf",                  os_atanf },
    { "atan2f",                 os_atan2f },
    { "sqrtf",                  os_sqrtf },
    { "floorf",                 os_floorf },
    { "ceilf",                  os_ceilf },
    { "fabsf",                  os_fabsf },
    { "fmodf",                  os_fmodf },
    { "powf",                   os_powf },
    { "logf",                   os_logf },
    { "expf",                   os_expf },
    { "sin",                    os_sinf },   // double versions use same impl
    { "cos",                    os_cosf },
    { "sqrt",                   os_sqrtf },
    { "floor",                  os_floorf },
    { "ceil",                   os_ceilf },

    // --- DVD ---
    { "DVDOpen",                dvd_open },
    { "DVDConvertPathToEntrynum", dvd_convert_path_to_entrynum },
    { "DVDFastOpen",            dvd_fast_open },
    { "DVDClose",               dvd_close },
    { "DVDReadPrio",            dvd_read_prio },

    // --- Sound setting ---
    { "OSGetSoundMode",         os_get_sound_mode },
    { "OSSetSoundMode",         os_set_sound_mode },
    { "OSGetLanguage",          os_get_language },
    { "OSSetLanguage",          os_set_language },
    { "OSGetProgressiveMode",   os_return_zero },
    { "OSGetEuRgb60Mode",       os_return_zero },
    { "OSGetWirelessID",        os_return_zero },
    { "OSGetCounterBias",       os_return_zero },

    // --- Init Stubs ---
    { "OSInit",                 os_init_stub },
    { "DVDInit",                dvd_init_stub },
    { "__OSInitSystemCall",     os_init_system_call_stub },
    { "PSInit",                 ps_init_stub },
    { "DSPInit",                dsp_init_stub },


    { nullptr, nullptr }  // Sentinel
};

void register_os_functions() {
    printf("[OS] Registering OS function replacements...\n");

    int count = 0;
    for (const auto* entry = g_os_func_table; entry->name != nullptr; entry++) {
        // Functions will be bound to addresses when the symbol map is loaded.
        // For now, register by name in a name->func lookup that the loader uses.
        count++;
    }

    printf("[OS] %d OS functions registered (will bind to addresses via symbol map)\n", count);
}

RecompiledFunc lookup_ai_func(const char* name);   // src/os/ai_funcs.cpp
RecompiledFunc lookup_ar_func(const char* name);   // src/os/ar_funcs.cpp
RecompiledFunc lookup_card_func(const char* name); // src/os/card_funcs.cpp
RecompiledFunc lookup_dvd_func(const char* name);  // src/os/dvd_funcs.cpp
RecompiledFunc lookup_gx_func(const char* name);   // src/os/gx_funcs.cpp
RecompiledFunc lookup_pad_func(const char* name);  // src/os/pad_funcs.cpp
RecompiledFunc lookup_thread_func(const char* name);  // src/os/thread_funcs.cpp
RecompiledFunc lookup_wpad_func(const char* name);    // src/os/wpad_funcs.cpp

static std::vector<std::pair<std::string, RecompiledFunc>>& game_hle() {
    static std::vector<std::pair<std::string, RecompiledFunc>> v;
    return v;
}

void register_game_hle(const char* name, RecompiledFunc func) { game_hle().emplace_back(name, func); }

// Lookup OS function by name (called during symbol map loading)
RecompiledFunc lookup_os_func(const char* name) {
    for (const auto& [n, f] : game_hle())
        if (n == name) return f;
    for (const auto* entry = g_os_func_table; entry->name != nullptr; entry++) {
        if (strcmp(entry->name, name) == 0) {
            return entry->func;
        }
    }
    if (RecompiledFunc f = lookup_ai_func(name)) return f;
    if (RecompiledFunc f = lookup_card_func(name)) return f;
    if (RecompiledFunc f = lookup_ar_func(name)) return f;
    if (RecompiledFunc f = lookup_dvd_func(name)) return f;
    if (RecompiledFunc f = lookup_gx_func(name)) return f;
    if (RecompiledFunc f = lookup_pad_func(name)) return f;
    if (RecompiledFunc f = lookup_wpad_func(name)) return f;
    return lookup_thread_func(name);
}

// Set the root directory for game file access (DVD HLE)
void set_game_root(const std::string& path) {
    g_game_root = path;
    load_path_map(path);
    printf("[OS] Game root set to: %s\n", path.c_str());
}

} // namespace gcrecomp
