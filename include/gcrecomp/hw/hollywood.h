#pragma once
// =============================================================================
// gcrecomp - Wii Hollywood registers
//
// What a Wii adds to the Flipper register block: the IPC registers that carry the requests to the IOS
// (0xCD000000), and the Hollywood system registers (0xCD800000..0xCD8FFFFF: interrupt flag and mask, timers, GPIO,
// memory protection, ...). The Flipper blocks (VI, PI, DSP, EXI, SI, AI at 0xCD00xxxx, offsets >= 0x1000) are the
// same registers as at 0xCC00xxxx: Memory folds that mirror before it gets here.
//
// IPC (WiiBrew "Hardware/IPC", Dolphin's WII_IPC): PPCMSG (+0) holds the physical address of a request, PPCCTRL (+4) has
// X1 (request ready), Y2 (request acknowledged), Y1 (reply ready), X2 (reply acknowledged) and the two interrupt
// enables IY1, IY2; ARMMSG (+8) holds the address of the reply. A request runs at once in ios.cpp; its reply is queued
// and raises the IPC interrupt, which the game's IPC interrupt handler (registered through __OSSetInterruptHandler)
// takes at the next point where interrupts are allowed (ios_poll).
// =============================================================================

#include <cstdint>

namespace gcrecomp {

struct PPCContext;
struct Memory;

namespace hollywood {

constexpr uint32_t kIpcBase = 0xCD000000;
constexpr uint32_t kIpcSize = 0x40;     // PPCMSG, PPCCTRL, ARMMSG, ARMCTRL, HW_PPCIRQFLAG/MASK ...: the same block at both bases
constexpr uint32_t kRegBase = 0xCD800000;
constexpr uint32_t kRegSize = 0x00100000;

constexpr uint32_t kRegPpcIrqFlag = 0x30;  // HW_PPCIRQFLAG: write 1 to clear (bit 30: IPC)
constexpr uint32_t kRegPpcIrqMask = 0x34;
constexpr uint32_t kIrqIpc = 1u << 30;

constexpr uint32_t kPiCauseHw = 0x4000;  // PI_INTSR bit raised while an unmasked Hollywood interrupt is pending

// Addresses of the Hollywood-specific registers; Flipper's mirror (0xCD00xxxx, offset >= 0x1000) is not here. The first
// 0x40 bytes (IPC, interrupt flag and mask) answer at both 0xCD000000 and 0xCD800000.
inline bool owns(uint32_t addr) {
    return (addr - kIpcBase) < kIpcSize || (addr - kRegBase) < kRegSize;
}

uint32_t read(uint32_t addr, uint32_t size);
void write(uint32_t addr, uint32_t value, uint32_t size);

// An unmasked Hollywood interrupt (the IPC one) is pending: PI_INTSR bit kPiCauseHw.
bool interrupt_pending();

// Back to power-on state (the registers; devices are in ios.h).
void reset();

// Delivers a pending IPC interrupt to the handler the game registered for `os_interrupt` (the OS interrupt number of
// the IPC interrupt, set by os_interrupt_id()), if the guest has interrupts enabled. Called where the guest can be
// interrupted, next to dsp_poll.
void ipc_poll(PPCContext* ctx, Memory* mem);

// The same without the guest-interrupts-enabled check, for the scheduler's interrupt context (it returns true while the
// interrupt is still pending). init() installs it as the scheduler's device interrupt; notify() asks the scheduler to
// take it (a reply was queued).
bool ipc_deliver(PPCContext* ctx, Memory* mem);
void init();
void notify();

// The OS interrupt number of the Hollywood IPC interrupt in the game's SDK (27 unless the game says otherwise).
void set_os_interrupt_id(int id);
int os_interrupt_id();

}  // namespace hollywood
}  // namespace gcrecomp
