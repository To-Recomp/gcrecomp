// =============================================================================
// Memory System Implementation
//
// Emulates Gekko-based system RAM with big-endian byte-order access.
// The Gekko CPU is big-endian, so all multi-byte reads and writes store
// bytes in network (big-endian) order within the backing buffer.
//
// Virtual address translation:
//   0x80000000 - 0x80xxxxxx  -> physical offset (cached)
//   0xC0000000 - 0xC0xxxxxx  -> physical offset (uncached, same memory)
//
// The RAM size is configurable at init() time:
//   - GameCube:  24 MB (default)
//   - Triforce:  48 MB
//
// Out-of-range accesses log an error and return the buffer base to avoid
// segfaults during debugging.
//
// References:
//   - libogc memory map (ogc/system.h)
//   - Pureikyubu / Dolwin memory subsystem
// =============================================================================

#include "gcrecomp/runtime.h"
#include "gcrecomp/bench.h"
#if defined(__linux__)
#include <dlfcn.h>
#include <execinfo.h>
#endif
#include "gcrecomp/interrupts.h"
#include "gcrecomp/hw/dsp.h"
#include "gcrecomp/hw/hollywood.h"
#include "gcrecomp/threads.h"
#include "gcrecomp/vi.h"
#include <algorithm>
#include <utility>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>

namespace gcrecomp {

Memory g_mem;

namespace bench { uint64_t g_mem_ops = 0; }

static inline bool is_dsp_reg(uint32_t addr) {
    return addr - DspInterface::kBase < DspInterface::kSize;
}

// Wii: the Flipper register blocks also answer at 0xCD00xxxx (VI 0xCD002000, PI 0xCD003000, DSP 0xCD005000, SI 0xCD006400,
// EXI 0xCD006800, AI 0xCD006C00): folded onto the 0xCC00xxxx registers the rest of the runtime knows. Offsets below 0x1000 are
// the IPC registers (hollywood.h), which do not fold.
static inline uint32_t hw_fold(uint32_t addr) {
    return (addr & 0xFFFF0000u) == 0xCD000000u && (addr & 0xFFFFu) >= 0x1000u ? 0xCC000000u | (addr & 0xFFFFu) : addr;
}

static constexpr uint32_t kPhysMask = 0x1FFFFFFF;  // cached and uncached mirrors of the same RAM compare equal

// GCRECOMP_WATCH=0xADDR:LEN[,0xADDR:LEN...]; GCRECOMP_WATCH_MAX=N limits the lines printed (default 64).
static void parse_watch(Memory& m) {
    const char* env = getenv("GCRECOMP_WATCH");
    if (!env || !*env) return;
    const char* p = env;
    while (*p && m.watch_count < 8) {
        char* end = nullptr;
        const unsigned long addr = strtoul(p, &end, 0);
        unsigned long len = 4;
        if (*end == ':') {
            len = strtoul(end + 1, &end, 0);
        }
        if (end == p) break;
        m.watch_lo[m.watch_count] = static_cast<uint32_t>(addr) & kPhysMask;
        m.watch_hi[m.watch_count] = (static_cast<uint32_t>(addr) & kPhysMask) + static_cast<uint32_t>(len ? len : 1);
        std::fprintf(stderr, "[watch] 0x%08lX..0x%08lX\n", addr, addr + (len ? len : 1));
        ++m.watch_count;
        p = *end == ',' ? end + 1 : end;
        if (*end != ',') break;
    }
}

// Any function of the executable: dladdr() on it gives the load address the call-chain offsets are relative to.
static void watch_anchor() {}

void print_call_chain(std::FILE* out) {
#if defined(__linux__)
    // The host call chain as offsets in the executable: tools/guest-watch.py turns them into func_XXXXXXXX names.
    void* frames[16];
    const int n = backtrace(frames, 16);
    Dl_info info;
    if (n > 0 && dladdr(reinterpret_cast<void*>(&watch_anchor), &info)) {
        std::fprintf(out, " bt:");
        for (int i = 1; i < n; ++i)
            std::fprintf(out, " %llX", (unsigned long long)((char*)frames[i] - (char*)info.dli_fbase));
    }
#else
    (void)out;
#endif
}

void Memory::watch_hit(uint32_t addr, uint32_t len, uint64_t value) {
    const uint32_t lo = addr & kPhysMask, hi = lo + len;
    bool hit = false;
    for (uint32_t i = 0; i < watch_count; ++i) hit |= lo < watch_hi[i] && hi > watch_lo[i];
    if (!hit || !debug_armed()) return;
    static const unsigned long limit = [] {
        const char* v = getenv("GCRECOMP_WATCH_MAX");
        return v && *v ? strtoul(v, nullptr, 0) : 64ul;
    }();
    static unsigned long hits = 0;
    if (hits++ >= limit) return;
    std::fprintf(stderr, "[watch] #%lu write%u 0x%08X = 0x%llX", hits, len * 8, addr, (unsigned long long)value);
    print_call_chain(stderr);
    std::fprintf(stderr, "\n");
}

bool Memory::init(uint32_t size, uint32_t mem2) {
    mem1_size = size;
    mem2_size = mem2;
    ram_size = mem2 ? MEM2_OFFSET + mem2 : size;
    ram_end = MAIN_RAM_BASE + ram_size;

    free(page_stamp);
    page_stamp = (uint32_t*)calloc((ram_size >> PAGE_SHIFT) + 1, sizeof(uint32_t));
    ram = (uint8_t*)calloc(1, ram_size);
    if (!ram || !page_stamp) {
        fprintf(stderr, "[Memory] Failed to allocate %u MB\n", ram_size / (1024 * 1024));
        return false;
    }
    if (mem2) printf("[Memory] Allocated %u MB MEM1 + %u MB MEM2\n", mem1_size / (1024 * 1024), mem2_size / (1024 * 1024));
    else printf("[Memory] Allocated %u MB main RAM\n", ram_size / (1024 * 1024));
    parse_watch(*this);
    return true;
}

void Memory::shutdown() {
    if (ram) {
        free(ram);
        ram = nullptr;
    }
    free(page_stamp);
    page_stamp = nullptr;
}

// Maps a guest address of RAM (cached, uncached or physical) to its offset; false when it is not RAM.
static bool ram_offset(const Memory& m, uint32_t addr, uint32_t& off) {
    if (addr >= Memory::MAIN_RAM_BASE && m.ram_valid(addr - Memory::MAIN_RAM_BASE)) off = addr - Memory::MAIN_RAM_BASE;
    else if (addr >= Memory::UNCACHED_BASE && m.ram_valid(addr - Memory::UNCACHED_BASE)) off = addr - Memory::UNCACHED_BASE;
    else if (m.ram_valid(addr)) off = addr;
    else return false;
    return true;
}

void Memory::mark_written(uint32_t addr, uint32_t len) {
    uint32_t off;
    if (len == 0 || !page_stamp || !ram_offset(*this, addr, off)) return;
    const uint32_t last = std::min<uint64_t>(uint64_t(off) + len - 1, ram_size - 1);
    for (uint32_t pg = off >> PAGE_SHIFT; pg <= last >> PAGE_SHIFT; ++pg) stamp_page(pg);
}

bool Memory::written_since(uint32_t addr, uint32_t len, uint32_t clock) const {
    uint32_t off;
    if (len == 0) return false;
    if (!page_stamp || !ram_offset(*this, addr, off) || uint64_t(off) + len > ram_size) return true;
    for (uint32_t pg = off >> PAGE_SHIFT; pg <= (off + len - 1) >> PAGE_SHIFT; ++pg)
        if (std::atomic_ref<uint32_t>(page_stamp[pg]).load(std::memory_order_relaxed) >= clock) return true;
    return false;
}

void Memory::tick_slow(uint32_t addr) const {
    // Heartbeat (GCRECOMP_HEARTBEAT=1): prove the recompiled CPU is making forward progress. Fires every 16M memory ops (~once per second for typical code).
    // Off by default: the line and its fflush are a write to the log file made by whichever guest thread is running, and on Windows that write blocks for
    // milliseconds now and then (the sampler of GCRECOMP_BENCH_RIP found the guest's main thread in WriteFile in most of the frames that ran long).
    const uint64_t op_count = bench::g_mem_ops;
    static const bool heartbeat = [] {
        const char* v = std::getenv("GCRECOMP_HEARTBEAT");
        return v && *v && *v != '0';
    }();
    if (heartbeat && (op_count & 0xFFFFFF) == 0) {
        printf("[HB] %llu mem ops, last addr 0x%08X\n",
               (unsigned long long)op_count, addr);
        fflush(stdout);
    }

    // Interrupt delivery: every 256K memory operations the running guest thread takes the interrupts that
    // have come due (alarms, the VI retrace, the DSP and the AI DMA), as a game spinning on a flag one of
    // their handlers sets never reaches an OS call. All of them are cheap when nothing is due.
    if ((op_count & 0x3FFFF) == 0) {
        Memory* self = const_cast<Memory*>(this);
        sched::poll(nullptr, self);
        // The handlers run on the context of the guest thread that is running, not on the main thread's.
        PPCContext* ctx = sched::current_context();
        if (!ctx) ctx = &g_ctx;
        if (sched::interrupts_enabled()) ai_poll(ctx, self);
        dsp_poll(ctx, self);
    }
}

void Memory::guard_read_slow(uint32_t off, uint32_t len) const {
    if (!read_guard_hook) return;
    // The page bits first, without the lock: translate_impl() comes here for every host pointer while a copy is pending.
    {
        const uint32_t pg = guard_page(off), last = guard_page(off + len - 1);
        if (!guard_overflow.load(std::memory_order_relaxed) && last < GUARD_PAGES &&
            !((guard_pages[pg >> 6].load(std::memory_order_relaxed) >> (pg & 63)) & 1) &&
            !(last != pg && ((guard_pages[last >> 6].load(std::memory_order_relaxed) >> (last & 63)) & 1)))
            return;
    }
    bool hit = false;
    {
        auto& lock = const_cast<std::atomic_flag&>(guard_lock);
        while (lock.test_and_set(std::memory_order_acquire)) {
        }
        const uint32_t n = guard_count.load(std::memory_order_relaxed);
        for (uint32_t i = 0; i < n && !hit; ++i) hit = uint64_t(off) < guard_hi[i] && uint64_t(off) + len > guard_lo[i];
        lock.clear(std::memory_order_release);
    }
    if (hit) read_guard_hook(off, len);  // updates the ranges
}

void Memory::guard_store_slow(uint32_t off, uint32_t len) {
    if (store_guard_hook && off < ram_size) store_guard_hook(off, len);
}

uint8_t* Memory::translate_impl(uint32_t addr, bool count) {
    addr = hw_fold(addr);
    if (count) tick(addr);
    if (guard_count.load(std::memory_order_relaxed)) {
        // Any of the RAM mirrors: one byte at the address (a host pointer's reader may read on, which the hook cannot know).
        if (addr >= MAIN_RAM_BASE && ram_valid(addr - MAIN_RAM_BASE)) guard_read_slow(addr - MAIN_RAM_BASE, 1);
        else if (addr >= UNCACHED_BASE && ram_valid(addr - UNCACHED_BASE)) guard_read_slow(addr - UNCACHED_BASE, 1);
        else if (ram_valid(addr)) guard_read_slow(addr, 1);
    }
    // Cached region: 0x80000000 - 0x80000000+ram_size
    if (addr >= MAIN_RAM_BASE && ram_valid(addr - MAIN_RAM_BASE)) {
        return ram + (addr - MAIN_RAM_BASE);
    }
    // Uncached region: 0xC0000000 + the physical offset (same memory; MEM2 at 0xD0000000)
    if (addr >= UNCACHED_BASE && ram_valid(addr - UNCACHED_BASE)) {
        return ram + (addr - UNCACHED_BASE);
    }
    // Physical address: MEM1 at 0, MEM2 at 0x10000000 (some init code uses physical addrs)
    if (ram_valid(addr)) {
        return ram + addr;
    }
    // Hardware registers: 0xCC000000 - 0xCC00FFFF
    if (addr >= HW_REG_BASE && addr < HW_REG_BASE + HW_REG_SIZE) {
        return hw_regs + (addr - HW_REG_BASE);
    }
    // The locked cache, used as a 16 KB scratchpad: 0xE0000000 - 0xE0003FFF
    if (in_locked_cache(addr)) return const_cast<uint8_t*>(locked_cache) + (addr & (LOCKED_CACHE_SIZE - 1));
    // Out of range - rate-limit warnings
    static uint32_t bad_count = 0;
    if (bad_count < 10) {
        bad_count++;
        fprintf(stderr, "[Memory] Bad address: 0x%08X (occurrence #%u) LR=0x%08X", addr, bad_count, g_ctx.lr);
        print_call_chain(stderr);
        fprintf(stderr, "\n");
        if (bad_count == 1) {  // the guest registers of the faulting function
            fprintf(stderr, "[Memory] registers:");
            for (int i = 0; i < 32; ++i) fprintf(stderr, "%s r%d=%08X", i % 8 ? "" : "\n  ", i, g_ctx.r[i]);
            fprintf(stderr, "\n  lr=%08X ctr=%08X\n", g_ctx.lr, g_ctx.ctr);
            sched::dump_threads();
        }
        if (bad_count == 1 && g_trace_enabled.load()) trace_dump_recent(1500);  // a recompile with --trace: the way to the first bad address
    }
    return ram; // Don't crash, return base (will produce wrong results but won't segfault)
}

uint8_t* Memory::translate(uint32_t addr) {
    uint8_t* p = translate_impl(addr);
    mark_host(p);
    return p;
}

const uint8_t* Memory::translate(uint32_t addr) const {
    return const_cast<Memory*>(this)->translate_impl(addr);
}

// The beam position registers (VI_VERT_COUNT / VI_HORIZ_COUNT) follow the retrace clock; refreshed when read.
static void vi_beam_read(const uint8_t* hw_regs, uint32_t addr) {
    if (addr >= vi::kRegBase + vi::kRegVertCount && addr < vi::kRegBase + vi::kRegVertCount + 4)
        vi::refresh_beam(const_cast<uint8_t*>(hw_regs + (vi::kRegBase - Memory::HW_REG_BASE)));
}

// Big-endian reads (GameCube byte order)
uint8_t Memory::read8_slow(uint32_t addr) const {
    if (GCRECOMP_LIKELY(in_locked_cache(addr))) {
        tick(addr);
        return locked_cache[addr & (LOCKED_CACHE_SIZE - 1)];
    }
    addr = hw_fold(addr);
    if (hollywood::owns(addr)) return uint8_t(hollywood::read(addr, 1));
    return *translate(addr);
}

uint16_t Memory::read16_slow(uint32_t addr) const {
    if (GCRECOMP_LIKELY(in_locked_cache(addr)) && (addr & (LOCKED_CACHE_SIZE - 1)) <= LOCKED_CACHE_SIZE - 2) {
        tick(addr);
        uint16_t v;
        std::memcpy(&v, locked_cache + (addr & (LOCKED_CACHE_SIZE - 1)), 2);
        return big16(v);
    }
    addr = hw_fold(addr);
    if (hollywood::owns(addr)) return uint16_t(hollywood::read(addr, 2));
    // Spin-detection: when a HW reg is read >100K times in a row from
    // the same address, the game is polling for something. Print the
    // value so we can identify which bits it expects to change.
    if (addr >= HW_REG_BASE && addr < HW_REG_BASE + HW_REG_SIZE) {
        static uint32_t last_addr = 0;
        static uint64_t same_count = 0;
        if (addr == last_addr) {
            same_count++;
            if (same_count == 100000 || (same_count > 100000 && (same_count & 0xFFFFFF) == 0)) {
                const uint8_t* p = hw_regs + (addr - HW_REG_BASE);
                uint16_t v = ((uint16_t)p[0] << 8) | p[1];
                printf("[Poll] Read16 0x%08X (count %llu) = 0x%04X  LR=0x%08X\n",
                       addr, (unsigned long long)same_count, v, g_ctx.lr);
                fflush(stdout);
            }
        } else {
            last_addr = addr;
            same_count = 1;
        }
    }

    if (is_dsp_reg(addr)) return (uint16_t)g_dsp.read(addr - DspInterface::kBase, 2);
    vi_beam_read(hw_regs, addr);

    const uint8_t* p = translate(addr);
    return ((uint16_t)p[0] << 8) | p[1];
}

uint32_t Memory::read32_slow(uint32_t addr) const {
    if (GCRECOMP_LIKELY(in_locked_cache(addr)) && (addr & (LOCKED_CACHE_SIZE - 1)) <= LOCKED_CACHE_SIZE - 4) {
        tick(addr);
        uint32_t v;
        std::memcpy(&v, locked_cache + (addr & (LOCKED_CACHE_SIZE - 1)), 4);
        return big32(v);
    }
    addr = hw_fold(addr);
    if (hollywood::owns(addr)) return hollywood::read(addr, 4);
    if (is_dsp_reg(addr)) return g_dsp.read(addr - DspInterface::kBase, 4);
    vi_beam_read(hw_regs, addr);
    // HW register HLE for reads
    if (addr >= HW_REG_BASE && addr < HW_REG_BASE + HW_REG_SIZE) {
        static std::unordered_map<uint32_t, int> hw_read_count;
        int& count = hw_read_count[addr];
        if (count < 3) {
            const uint8_t* p = hw_regs + (addr - HW_REG_BASE);
            uint32_t val = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                           ((uint32_t)p[2] << 8) | p[3];
            printf("[HW] Read32 0x%08X = 0x%08X\n", addr, val);
            fflush(stdout);
        }
        count++;
        if (count == 100) {
            printf("[HW] Read32 0x%08X spinning (100 reads)!\n", addr);
            fflush(stdout);
        }

        // PI Interrupt Cause @ 0xCC003000: the VI bit is the real one (see threads.cpp); the DI bit stands in for
        // the DVD interface, which has no device: emit a pending pulse once every N reads.
        if (addr == 0xCC003000) {
            uint8_t* p = const_cast<uint8_t*>(hw_regs + (addr - HW_REG_BASE));
            static uint32_t pi_pulse_tick = 0;
            if (++pi_pulse_tick % 64 == 1) p[3] |= 0x04;
            else p[3] &= ~0x04;
            // Wii: the Hollywood (IPC) interrupt.
            if (hollywood::interrupt_pending()) p[2] |= 0x40;
            else p[2] &= ~0x40;
        }

        // SI: Report TCINT (transfer complete) for SI poll commands.
        // 0xCC006434 = SI Ch0 Status — bit 31 = TCINT (transfer complete)
        if (addr == 0xCC006434) {
            uint8_t* p = const_cast<uint8_t*>(hw_regs + (addr - HW_REG_BASE));
            p[0] |= 0x80;  // Set TCINT (transfer complete)
        }

        // DI (DVD Interface) registers
        // 0xCC006000 = DISR — DVD Status (bit 0 = TCINT, bit 2 = BRKINT, bit 4 = DEINT)
        // 0xCC006004 = DICVR — DVD Cover (bit 0 = CVRINT, bit 2 = CVR state)
        // 0xCC006024 = DICVR alias or DVD Cover Register
        if (addr == 0xCC006000 || addr == 0xCC006024) {
            uint8_t* p = const_cast<uint8_t*>(hw_regs + (addr - HW_REG_BASE));
            p[3] |= 0x01;  // TCINT = transfer complete
        }
        // DI Cover register — report disc inserted (CVR = 0 means closed)
        if (addr == 0xCC006004) {
            uint8_t* p = const_cast<uint8_t*>(hw_regs + (addr - HW_REG_BASE));
            p[3] &= ~0x04;  // CVR bit 2 = 0 means cover closed / disc present
        }
    }
    const uint8_t* p = translate(addr);
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

// ---- Hardware Register HLE ----
// When the game writes to certain HW registers, we need to simulate
// the hardware's response. Otherwise the game busy-waits forever.

// EXI (External Interface) registers - 3 channels, 0x14 bytes each
// Channel 0: 0xCC006800, Channel 1: 0xCC006814, Channel 2: 0xCC006828
static constexpr uint32_t EXI_BASE = 0xCC006800;
static constexpr uint32_t EXI_CH_SIZE = 0x14;
// Offsets within each channel:
//   +0x00 = CSR (Channel Status)
//   +0x04 = MAR (DMA Memory Address)
//   +0x08 = LENGTH (DMA Transfer Length)
//   +0x0C = CR (Control Register) — bit 0 = TSTART
//   +0x10 = DATA (Immediate data)

// A store to VI_DISP_CONFIG changes the video mode, hence the retrace period.
static void vi_mode_write(Memory* mem, uint32_t addr, uint32_t len) {
    if (!vi::note_register_write(mem->hw_regs + (vi::kRegBase - Memory::HW_REG_BASE), addr, len)) return;
    sched::retrace_period_changed();
    printf("[vi] video mode programmed: %.2f Hz fields\n", 1e9 / double(vi::retrace_timer().period().count()));
    fflush(stdout);
}

static void hw_write32_hle(Memory* mem, uint32_t addr, uint32_t val) {
    // Log HW register accesses (rate-limited)
    static std::unordered_map<uint32_t, int> hw_access_count;
    int& count = hw_access_count[addr];
    if (count < 3) {
        printf("[HW] Write32 0x%08X = 0x%08X\n", addr, val);
        fflush(stdout);
    }
    count++;
    if (count == 100 || count == 1000 || count == 10000) {
        printf("[HW] Write32 0x%08X hit %d times\n", addr, count);
        fflush(stdout);
    }

    // EXI DMA Control Register: when TSTART (bit 0) is set, immediately
    // complete the transfer by clearing it. On real hardware the EXI
    // controller does the DMA and clears TSTART when done.
    for (int ch = 0; ch < 3; ch++) {
        uint32_t cr_addr = EXI_BASE + ch * EXI_CH_SIZE + 0x0C;
        if (addr == cr_addr && (val & 1)) {
            val &= ~1u; // Clear TSTART — transfer "complete"
            break;
        }
    }

    // PI (Processor Interface) Interrupt Cause: 0xCC003000
    // Writing 1 bits clears them (write-to-clear register)
    if (addr == 0xCC003000) {
        uint32_t old = mem->read32(addr);
        val = old & ~val; // Clear the bits that were written as 1
    }

    // Store the value
    uint8_t* p = mem->hw_regs + (addr - Memory::HW_REG_BASE);
    p[0] = (uint8_t)(val >> 24);
    p[1] = (uint8_t)(val >> 16);
    p[2] = (uint8_t)(val >> 8);
    p[3] = (uint8_t)val;
    vi_mode_write(mem, addr, 4);
}

// 16-bit HW register stores: the DSP block has a device; the rest is plain storage.
static void hw_write16_hle(Memory* mem, uint32_t addr, uint16_t val) {
    static std::unordered_map<uint32_t, int> hw_w16_count;
    int& count = hw_w16_count[addr];
    if (count < 3) {
        printf("[HW] Write16 0x%08X = 0x%04X\n", addr, val);
        fflush(stdout);
    }
    count++;

    uint8_t* p = mem->hw_regs + (addr - Memory::HW_REG_BASE);
    p[0] = (uint8_t)(val >> 8);
    p[1] = (uint8_t)val;
    vi_mode_write(mem, addr, 2);
}

// Big-endian writes
void (*g_wgp_write)(uint32_t size, uint64_t value) = nullptr;
void (*g_gp_sync)() = nullptr;

static constexpr uint32_t kWgpAddr = 0xCC008000;

void Memory::write8_slow(uint32_t addr, uint8_t val) {
    if (GCRECOMP_LIKELY(in_locked_cache(addr)) && watch_count == 0) {
        tick(addr);
        locked_cache[addr & (LOCKED_CACHE_SIZE - 1)] = val;
        return;
    }
    addr = hw_fold(addr);
    guard_range(addr, 1);
    watch_check(addr, 1, val);
    if (addr == kWgpAddr && g_wgp_write) {
        g_wgp_write(1, val);
        return;
    }
    if (hollywood::owns(addr)) {
        hollywood::write(addr, val, 1);
        return;
    }
    *translate(addr) = val;
}

void Memory::write16_slow(uint32_t addr, uint16_t val) {
    if (GCRECOMP_LIKELY(in_locked_cache(addr)) && (addr & (LOCKED_CACHE_SIZE - 1)) <= LOCKED_CACHE_SIZE - 2 && watch_count == 0) {
        tick(addr);
        const uint16_t v = big16(val);
        std::memcpy(locked_cache + (addr & (LOCKED_CACHE_SIZE - 1)), &v, 2);
        return;
    }
    addr = hw_fold(addr);
    guard_range(addr, 2);
    watch_check(addr, 2, val);
    if (addr == kWgpAddr && g_wgp_write) {
        g_wgp_write(2, val);
        return;
    }
    if (hollywood::owns(addr)) {
        hollywood::write(addr, val, 2);
        return;
    }
    if (is_dsp_reg(addr)) {
        g_dsp.write(addr - DspInterface::kBase, val, 2, ram, ram_size);
        if (g_dsp.ram_write_len) mark_written(g_dsp.ram_write_off, std::exchange(g_dsp.ram_write_len, 0));
        return;
    }
    if (addr >= HW_REG_BASE && addr < HW_REG_BASE + HW_REG_SIZE) {
        hw_write16_hle(this, addr, val);
        return;
    }
    uint8_t* p = translate(addr);
    if ((addr & 0xFFF) == 0xFFF) mark_host(p + 1);  // straddles a page
    p[0] = (uint8_t)(val >> 8);
    p[1] = (uint8_t)val;
}

void Memory::write32_slow(uint32_t addr, uint32_t val) {
    if (GCRECOMP_LIKELY(in_locked_cache(addr)) && (addr & (LOCKED_CACHE_SIZE - 1)) <= LOCKED_CACHE_SIZE - 4 && watch_count == 0) {
        tick(addr);
        const uint32_t v = big32(val);
        std::memcpy(locked_cache + (addr & (LOCKED_CACHE_SIZE - 1)), &v, 4);
        return;
    }
    addr = hw_fold(addr);
    guard_range(addr, 4);
    watch_check(addr, 4, val);
    if (addr == kWgpAddr && g_wgp_write) {
        g_wgp_write(4, val);
        return;
    }
    if (hollywood::owns(addr)) {
        hollywood::write(addr, val, 4);
        return;
    }
    if (is_dsp_reg(addr)) {
        g_dsp.write(addr - DspInterface::kBase, val, 4, ram, ram_size);
        if (g_dsp.ram_write_len) mark_written(g_dsp.ram_write_off, std::exchange(g_dsp.ram_write_len, 0));
        return;
    }
    // Intercept HW register writes for HLE
    if (addr >= HW_REG_BASE && addr < HW_REG_BASE + HW_REG_SIZE) {
        hw_write32_hle(this, addr, val);
        return;
    }
    uint8_t* p = translate(addr);
    if ((addr & 0xFFF) > 0xFFC) mark_host(p + 3);  // straddles a page
    p[0] = (uint8_t)(val >> 24);
    p[1] = (uint8_t)(val >> 16);
    p[2] = (uint8_t)(val >> 8);
    p[3] = (uint8_t)val;
}

void Memory::write64_slow(uint32_t addr, uint64_t val) {
    guard_range(addr, 8);
    if (addr == kWgpAddr && g_wgp_write) {
        g_wgp_write(8, val);
        return;
    }
    write32(addr, (uint32_t)(val >> 32));
    write32(addr + 4, (uint32_t)val);
}

} // namespace gcrecomp
