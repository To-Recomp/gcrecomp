#pragma once
// SPDX-License-Identifier: MIT
// =============================================================================
// Video Interface timing and display-interrupt registers.
//
// The VI raises one interrupt per field (OS interrupt 24, PI cause bit 8) when the beam reaches the line
// programmed into one of the four display interrupt registers (VI_DISP_INT0..3 at 0xCC002030, 0x34, 0x38,
// 0x3C) and that register is enabled. The SDK's retrace handler (__VIRetraceHandler) reads the registers,
// clears the status bit of those that are set, then runs the pre/post retrace callbacks, counts the retrace and
// wakes the threads blocked in VIWaitForRetrace. The handler is the game's own recompiled code: this module only
// supplies the clock and the register bits it reads.
//
// Register layout (32 bits, big-endian; the SDK accesses the high half-word):
//     bit 31 INT   status, set by the hardware, cleared by writing 0
//     bit 28 ENB   enable
//     bits 16..26  VCT vertical match position
//     bits 0..10   HCT horizontal match position
// The matching position is not modelled: an enabled register raises its interrupt once per retrace.
// Registers 0 and 1 are the ones the SDK uses for the retrace; 2 and 3 serve the light-pen position callback
// and stay untouched.
// =============================================================================

#include <atomic>
#include <chrono>
#include <cstdint>

namespace gcrecomp::vi {

constexpr uint32_t kRegBase = 0xCC002000;  // VI register block
constexpr uint32_t kRegDispConfig = 0x02;  // VI_DISP_CONFIG (16 bit): bit 0 enable, bits 8-9 video format (0 NTSC, 1 PAL, 2 MPAL)
constexpr uint32_t kRegVertCount = 0x2C;   // VI_VERT_COUNT (16 bit); VI_HORIZ_COUNT follows at 0x2E
constexpr uint32_t kRegDispInt0 = 0x30;
constexpr uint32_t kDispIntCount = 4;
constexpr uint32_t kDispIntInt = 0x80000000;  // status
constexpr uint32_t kDispIntEnb = 0x10000000;  // enable
constexpr uint32_t kRetraceInterrupt = 24;    // OS_INTR_PI_VI
constexpr uint32_t kPiCauseVi = 0x100;        // PI_INTERRUPT_CAUSE bit
constexpr uint32_t kPiRegCause = 0xCC003000;
constexpr uint32_t kPiRegMask = 0xCC003004;

// Field periods. The VI runs from the 27 MHz video clock: NTSC (and EURGB60, the PAL console's 60 Hz mode) has 525
// lines of 858 clocks per frame, two fields: 60000/1001 Hz; PAL has 625 lines of 864 clocks: 50 Hz.
constexpr std::chrono::nanoseconds kFieldPeriodNtsc{16683333};
constexpr std::chrono::nanoseconds kFieldPeriodPal{20000000};
constexpr uint32_t kDispConfigFormatShift = 8;  // VI_DISP_CONFIG bits 8-9
constexpr uint32_t kDispConfigFormatMask = 3;
constexpr uint32_t kFormatPal = 1;

// The field period of the mode programmed in VI_DISP_CONFIG (the 16-bit register at kRegDispConfig). The SDK writes
// the format field from the VIConfigure mode: 0 for NTSC and EURGB60 (the 60 Hz timings), 1 for PAL (50 Hz), 2 for MPAL
// (60 Hz timings). A disabled VI keeps the last period.
constexpr std::chrono::nanoseconds field_period(uint16_t disp_config) {
    return ((disp_config >> kDispConfigFormatShift) & kDispConfigFormatMask) == kFormatPal ? kFieldPeriodPal
                                                                                            : kFieldPeriodNtsc;
}
constexpr uint32_t kLinesPerField = 263;     // NTSC: 262.5
constexpr uint32_t kLinesPerFieldPal = 313;  // 312.5
constexpr uint32_t kHalfLinesPerLine = 858;  // the horizontal counter runs 1..858 per line

// The wall-clock source of the retrace. It free-runs from start(); each period boundary is one retrace.
class RetraceTimer {
public:
    using Clock = std::chrono::steady_clock;

    explicit RetraceTimer(std::chrono::nanoseconds period = kFieldPeriodNtsc) : period_(period.count()) {}

    // The field length the game sees: the video mode's, shortened or stretched by the speed (set_speed).
    std::chrono::nanoseconds period() const {
        return std::chrono::nanoseconds(int64_t(double(period_.load(std::memory_order_relaxed)) / speed_.load(std::memory_order_relaxed)));
    }
    // The video mode's field length, whatever the speed.
    std::chrono::nanoseconds base_period() const { return std::chrono::nanoseconds(period_.load(std::memory_order_relaxed)); }
    // Changes the field length from the current field on (the field in progress keeps its start).
    void set_period(std::chrono::nanoseconds p) { period_.store(p.count(), std::memory_order_relaxed); }
    // 2.0: retraces come twice as often (the game runs twice as fast); 0.5: half as often. Applies from the field in progress.
    void set_speed(double factor) { speed_.store(factor > 0.0 ? factor : 1.0, std::memory_order_relaxed); }
    double speed() const { return speed_.load(std::memory_order_relaxed); }

    // Begins the first field at `now` (the first retrace is one period later). Idempotent.
    void start(Clock::time_point now) {
        if (started_) return;
        started_ = true;
        field_start_ = now;
    }
    bool started() const { return started_; }
    void reset() {
        started_ = false;
        field_start_ = {};
        count_ = 0;
    }

    // When the next retrace happens (meaningful once started).
    Clock::time_point next() const { return field_start_ + period(); }
    bool due(Clock::time_point now) const { return started_ && now >= next(); }

    // Consumes the retrace that is due. Returns false if none is. A host that fell behind loses the retraces it
    // missed, as the hardware cannot queue them: the field restarts on the period boundary before `now`.
    bool take(Clock::time_point now) {
        if (!due(now)) return false;
        const auto p = period();
        auto behind = (now - field_start_) / p;  // whole periods elapsed (>= 1)
        field_start_ += p * behind;
        ++count_;
        return true;
    }
    uint64_t count() const { return count_; }

    // Beam position at `now`: the line within the field (1..kLinesPerField) and the position within the line
    // (1..kHalfLinesPerLine). The field starts at line 1 on each retrace.
    struct Beam {
        uint16_t vcount;
        uint16_t hcount;
    };
    Beam beam(Clock::time_point now) const {
        if (!started_ || now < field_start_) return {1, 1};
        double phase = std::chrono::duration<double>(now - field_start_) / period();
        if (phase >= 1.0) phase = 0.999999;
        const double lines = base_period() == kFieldPeriodPal ? kLinesPerFieldPal : kLinesPerField;
        double line = phase * lines;
        uint32_t v = 1 + uint32_t(line);
        uint32_t h = 1 + uint32_t((line - uint32_t(line)) * kHalfLinesPerLine);
        return {uint16_t(v), uint16_t(h)};
    }

private:
    std::atomic<int64_t> period_;  // ns, the video mode's
    std::atomic<double> speed_{1.0};
    bool started_ = false;
    Clock::time_point field_start_{};
    uint64_t count_ = 0;
};

// The retrace clock shared by the scheduler (interrupt delivery) and the register reads (beam position).
RetraceTimer& retrace_timer();

// ---- Register bits. `regs` points at the VI block (host address of 0xCC002000), big-endian. ----

// Sets the status bit of the enabled display interrupt registers 0 and 1. Returns true if one is pending
// (status and enable both set) afterwards.
bool raise_display_interrupts(uint8_t* regs);

// True if a display interrupt register has both its status and enable bits set.
bool display_interrupt_pending(const uint8_t* regs);

// Writes the beam position into VI_VERT_COUNT / VI_HORIZ_COUNT.
void write_beam(uint8_t* regs, RetraceTimer::Beam beam);

// To call after the guest stored `len` bytes at `addr` in the VI block: a write to VI_DISP_CONFIG switches the retrace
// clock to the programmed mode's field period. `block` is the host address of 0xCC002000. Returns true if the period changed.
bool note_register_write(const uint8_t* block, uint32_t addr, uint32_t len);

// Makes a PAL program's retrace run at the 60 Hz field rate (NTSC / EuRGB60 timing) instead of 50 Hz. Only the clock that raises the
// retrace changes: the game still programs its PAL mode (VIConfigure, 640x528), the host shows the picture it renders as before. A
// game that counts retraces for its logic then runs 20% faster, as its NTSC release does. GCRECOMP_VI_HZ=60 turns it on at start-up
// (init_low_memory). It takes effect the next time the game writes VI_DISP_CONFIG, which VIInit/VIConfigure do at start-up.
void set_pal_at_60hz(bool on);
bool pal_at_60hz();

// Refreshes the position registers from the retrace clock. `block` is the host address of 0xCC002000. Called on
// reads of those registers.
void refresh_beam(uint8_t* block);

}  // namespace gcrecomp::vi
