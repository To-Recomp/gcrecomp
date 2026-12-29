// SPDX-License-Identifier: MIT
// Wii Hollywood registers and the IPC mailbox (gcrecomp/hw/hollywood.h).
#include "gcrecomp/hw/hollywood.h"

#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <unordered_map>

#include "gcrecomp/interrupts.h"
#include "gcrecomp/ios.h"
#include "gcrecomp/runtime.h"
#include "gcrecomp/threads.h"

namespace gcrecomp::hollywood {

namespace {

// IPC register offsets and PPCCTRL bits.
constexpr uint32_t kPpcMsg = 0x00, kPpcCtrl = 0x04, kArmMsg = 0x08, kArmCtrl = 0x0C;
constexpr uint32_t kX1 = 1, kY2 = 2, kY1 = 4, kX2 = 8, kIY1 = 0x10, kIY2 = 0x20;

struct State {
    std::mutex mu;
    uint32_t ppc_msg = 0, arm_msg = 0;
    bool y1 = false, y2 = false, x2 = false, iy1 = false, iy2 = false;
    uint32_t irq_flag = 0, irq_mask = 0;
    std::unordered_map<uint32_t, uint32_t> regs;  // the other Hollywood registers: plain storage, word keyed
    int os_interrupt = 27;
    bool in_handler = false;
};

State& st() {
    static State s;
    return s;
}

// The IPC registers (and the interrupt flag and mask next to them) answer at both 0xCD000000 and 0xCD800000.
constexpr uint32_t kBlockMask = 0x3F;
bool is_ipc_block(uint32_t addr) { return (addr - kIpcBase) < kIpcSize || (addr - kRegBase) < kIpcSize; }

bool trace() {
    static const bool on = std::getenv("GCRECOMP_IPC_TRACE") != nullptr;
    return on;
}

// Hollywood IPC after the reply queue changed: Y1 follows the head of the queue.
void refill_reply_locked(State& s) {
    if (!s.y1) {
        uint32_t addr;
        if (ios::pop_reply(addr)) {
            s.arm_msg = addr;
            s.y1 = true;
        }
    }
}

bool pending_locked(const State& s) { return (s.y1 && s.iy1) || (s.y2 && s.iy2); }

uint32_t ctrl_locked(const State& s) {
    return (s.y2 ? kY2 : 0) | (s.y1 ? kY1 : 0) | (s.x2 ? kX2 : 0) | (s.iy1 ? kIY1 : 0) | (s.iy2 ? kIY2 : 0);
}

}  // namespace

void reset() {
    State& s = st();
    std::lock_guard<std::mutex> lk(s.mu);
    s.ppc_msg = s.arm_msg = 0;
    s.y1 = s.y2 = s.x2 = s.iy1 = s.iy2 = false;
    s.irq_flag = s.irq_mask = 0;
    s.regs.clear();
}

void set_os_interrupt_id(int id) { st().os_interrupt = id; }
int os_interrupt_id() { return st().os_interrupt; }

bool interrupt_pending() {
    State& s = st();
    std::lock_guard<std::mutex> lk(s.mu);
    refill_reply_locked(s);
    return pending_locked(s) && (s.irq_mask & kIrqIpc);
}

uint32_t read(uint32_t addr, uint32_t size) {
    State& s = st();
    std::lock_guard<std::mutex> lk(s.mu);
    uint32_t value = 0;
    const uint32_t off = (addr & kBlockMask) & ~3u;
    if (is_ipc_block(addr)) {
        refill_reply_locked(s);
        if (off == kPpcMsg) value = s.ppc_msg;
        else if (off == kPpcCtrl) value = ctrl_locked(s);
        else if (off == kArmMsg) value = s.arm_msg;
        else if (off == kRegPpcIrqFlag) value = s.irq_flag | (pending_locked(s) ? kIrqIpc : 0);
        else if (off == kRegPpcIrqMask) value = s.irq_mask;
        else {
            auto it = s.regs.find(off);
            value = it == s.regs.end() ? 0 : it->second;
        }
        if (trace() && off != kPpcCtrl) std::fprintf(stderr, "[ipc] read 0x%08X = 0x%08X\n", addr, value);
    } else {
        auto it = s.regs.find(addr - kRegBase);
        value = it == s.regs.end() ? 0 : it->second;
    }
    // Sub-word reads take their bytes of the big endian word.
    if (size == 2) value = (value >> (((addr & 2) ? 0 : 16))) & 0xFFFF;
    else if (size == 1) value = (value >> (24 - 8 * (addr & 3))) & 0xFF;
    return value;
}

void write(uint32_t addr, uint32_t value, uint32_t size) {
    State& s = st();
    if (size != 4) {
        // Sub-word stores merge into the word's current value (the registers are 32 bit).
        const uint32_t shift = size == 2 ? ((addr & 2) ? 0 : 16) : (24 - 8 * (addr & 3));
        const uint32_t mask = (size == 2 ? 0xFFFFu : 0xFFu) << shift;
        value = (read(addr & ~3u, 4) & ~mask) | ((value << shift) & mask);
    }
    std::unique_lock<std::mutex> lk(s.mu);
    bool notify_after = false;
    if (is_ipc_block(addr)) {
        const uint32_t off = (addr & kBlockMask) & ~3u;
        if (trace()) std::fprintf(stderr, "[ipc] write 0x%08X = 0x%08X\n", addr, value);
        if (off == kPpcMsg) {
            s.ppc_msg = value;
        } else if (off == kPpcCtrl) {
            if (value & kY1) s.y1 = false;  // write 1 to acknowledge
            if (value & kY2) s.y2 = false;
            s.x2 = (value & kX2) != 0;
            s.iy1 = (value & kIY1) != 0;
            s.iy2 = (value & kIY2) != 0;
            if (value & kX1) {
                const uint32_t request = s.ppc_msg;
                lk.unlock();
                if (trace()) {
                    Memory& m = g_mem;
                    std::fprintf(stderr, "[ipc] request %08X: cmd %u fd %d ioctl 0x%X cb %08X arg %08X\n", request, m.read32(request), int32_t(m.read32(request + 8)), m.read32(request + 12),
                                 m.read32(request + 0x20), m.read32(request + 0x24));
                }
                ios::execute(request);  // touches guest memory and the reply queue, never these registers
                lk.lock();
                s.y2 = true;  // the request was taken
            }
            refill_reply_locked(s);
            if (pending_locked(s)) notify_after = true;
        } else if (off == kRegPpcIrqFlag) {
            s.irq_flag &= ~value;
        } else if (off == kRegPpcIrqMask) {
            s.irq_mask = value;
            if (pending_locked(s)) notify_after = true;
        } else {
            s.regs[off] = value;
        }
        if (notify_after) { lk.unlock(); notify(); }
        return;
    }
    s.regs[addr - kRegBase] = value & 0xFFFFFFFFu;
}

bool ipc_deliver(PPCContext* ctx, Memory* mem) {
    State& s = st();
    uint32_t handler;
    {
        std::lock_guard<std::mutex> lk(s.mu);
        if (s.in_handler || !ctx || !mem) return false;
        refill_reply_locked(s);
        if (!pending_locked(s) || !(s.irq_mask & kIrqIpc)) return false;
        handler = g_interrupts.handlers[s.os_interrupt];
        if (!handler) return true;  // the game has not registered its IPC handler yet: still pending
        s.in_handler = true;
    }
    // The handler runs as an exception would: all registers are the interrupted code's.
    PPCContext saved = *ctx;
    const bool was_enabled = sched::interrupts_exchange(false);
    ctx->r[3] = uint32_t(s.os_interrupt);
    ctx->r[4] = mem->read32(0x800000D4);  // the interrupted context (OSGetCurrentContext)
    if (trace()) {
        const uint32_t req = s.arm_msg;
        std::fprintf(stderr, "[ipc] interrupt -> handler 0x%08X (reply %08X, cb %08X arg %08X, y1 %d y2 %d)\n", handler, req,
                     mem->read32(req + 0x20), mem->read32(req + 0x24), int(s.y1), int(s.y2));
    }
    g_func_table.call(handler, ctx, mem);
    if (trace()) std::fprintf(stderr, "[ipc] handler returned\n");
    *ctx = saved;
    sched::interrupts_exchange(was_enabled);
    std::lock_guard<std::mutex> lk(s.mu);
    s.in_handler = false;
    refill_reply_locked(s);
    return pending_locked(s);
}

void ipc_poll(PPCContext* ctx, Memory* mem) {
    if (std::getenv("GCRECOMP_IPC_NOPOLL")) return;
    if (!sched::interrupts_enabled()) return;
    ipc_deliver(ctx, mem);
}

void init() { sched::set_device_irq(ipc_deliver); }

void notify() { sched::device_notify(); }

}  // namespace gcrecomp::hollywood
