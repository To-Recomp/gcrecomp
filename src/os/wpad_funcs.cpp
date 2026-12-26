// SPDX-License-Identifier: MIT
//
// Wii Remote library (WUD, WPAD, KPAD) HLE.
//
// The SDK's WPAD drives a Bluetooth controller through the IOS (HCI commands, L2CAP, HID reports), a stack that needs a
// paired remote on the other end. These replacements bind the API the games use instead: WUDInit and WPADInit return at
// once (the Bluetooth stack never starts), KPADRead has no samples and WPADProbe reports no controller, until the host
// input layer provides remotes.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "gcrecomp/runtime.h"

namespace gcrecomp {

namespace {

constexpr int32_t kWpadErrNoController = -1;

}  // namespace

uint16_t g_pad_inject = 0;

namespace {

void return_nothing(PPCContext*, Memory*) {}

// Wii Remote 1 is the host's first pad: the GameCube pad state the window layer keeps (g_pad[0]) mapped onto a Wii Remote
// with a Nunchuk. D-pad to D-pad, A to A, B to B, X to 1, Y to 2, Start to +, Z to -, left stick to the Nunchuk stick, R to the
// Nunchuk Z button, L to its C button (the HOME button has no key: the game's HOME menu is not reachable). The sensor bar pointer
// is the right stick (C stick), which a Remote with a Nunchuk leaves free: it moves a cursor that stays where it was left, and
// the game sees the Remote pointing at the screen while the stick moves, for kPointerIdle samples after, and as long as Z is
// held. The accelerometers are not provided (the acceleration of a remote lying still). Some games refuse to go on without the
// Nunchuk ("Please connect the Nunchuk to the Wii Remote."), so it is attached by default; GCRECOMP_WII_EXTENSION=none attaches
// nothing.
constexpr uint32_t kBtnLeft = 0x0001, kBtnRight = 0x0002, kBtnDown = 0x0004, kBtnUp = 0x0008, kBtnPlus = 0x0010, kBtn2 = 0x0100,
                   kBtn1 = 0x0200, kBtnB = 0x0400, kBtnA = 0x0800, kBtnMinus = 0x1000, kBtnNunchukZ = 0x2000,
                   kBtnNunchukC = 0x4000;

uint32_t remote_buttons(const PadState& p) {
    struct { uint16_t gc; uint32_t wii; } map[] = {{0x0001, kBtnLeft}, {0x0002, kBtnRight}, {0x0004, kBtnDown}, {0x0008, kBtnUp},
                                                    {0x0100, kBtnA}, {0x0200, kBtnB}, {0x0400, kBtn1}, {0x0800, kBtn2},
                                                    {0x1000, kBtnPlus}, {0x0010, kBtnMinus}, {0x0020, kBtnNunchukZ}, {0x0040, kBtnNunchukC}};
    uint32_t held = 0;
    for (const auto& m : map)
        if ((p.buttons | g_pad_inject) & m.gc) held |= m.wii;
    return held;
}

// The pointer the right stick drives, in KPAD's screen coordinates (-1..1, x to the right, y down). One step per KPADRead,
// so a script replays it exactly.
constexpr float kPointerSpeed = 1.6f / 60.0f;  // at full deflection: the screen's width in 1.25 s at 60 samples a second
constexpr int kPointerDeadZone = 15;           // of the stick's 80 or so
constexpr int kPointerIdle = 300;              // samples the pointer stays on screen after the stick is let go

struct Pointer {
    float x = 0, y = 0;
    int left = 0;  // samples it stays valid for; 0: the Remote is not pointing at the screen
    bool step(const PadState& p, bool z) {
        auto axis = [](int v) { return std::abs(v) < kPointerDeadZone ? 0.0f : std::fmax(-1.0f, std::fmin(1.0f, float(v) / 80.0f)); };
        const float dx = axis(p.substick_x), dy = axis(p.substick_y);
        x = std::fmax(-1.0f, std::fmin(1.0f, x + dx * kPointerSpeed));
        y = std::fmax(-1.0f, std::fmin(1.0f, y - dy * kPointerSpeed));
        if (dx != 0 || dy != 0 || (z && left > 0)) left = kPointerIdle;
        else if (z) left = 1;
        else if (left > 0) --left;
        return left > 0;
    }
};

// KPADRead(s32 chan, KPADStatus* samples, u32 count) -> the number of samples written. KPADStatus is 0xF0 bytes: hold, trig,
// release (u32), acc (3 floats at 0xC), acc_value, acc_speed, pos (2 floats at 0x20), vec, speed, horizon (at 0x34), hori_vec,
// hori_speed, dist (at 0x48)... dev_type (u8 at 0x5C), wpad_err (s8), dpd_valid_fg (s8), data_format (u8). One sample per call,
// with the edges since the previous call.
void kpad_read(PPCContext* ctx, Memory* mem) {
    const uint32_t chan = ctx->r[3], out = ctx->r[4];
    static uint32_t last[4] = {};
    if (chan > 0 || ctx->r[5] == 0 || !g_pad[0].connected) {
        ctx->r[3] = 0;
        return;
    }
    const uint32_t hold = remote_buttons(g_pad[0]);
    for (uint32_t i = 0; i < 0xF0; i += 4) mem->write32(out + i, 0);
    mem->write32(out + 0, hold);
    mem->write32(out + 4, hold & ~last[chan]);
    mem->write32(out + 8, last[chan] & ~hold);
    mem->writef32(out + 0x14, 1.0f);   // acc.z: 1 g
    mem->writef32(out + 0x18, 1.0f);   // acc_value
    static const bool nunchuk = [] {
        const char* e = std::getenv("GCRECOMP_WII_EXTENSION");
        return !(e && std::strcmp(e, "none") == 0);
    }();
    mem->write8(out + 0x5C, nunchuk ? 1 : 0);  // dev_type: WPAD_DEV_FREESTYLE (the Nunchuk) or the Wii Remote itself
    if (nunchuk) {  // the extension data: stick (-1..1), acceleration, its magnitude and its change
        const PadState& p = g_pad[0];
        auto axis = [](int8_t v) { return std::fmax(-1.0f, std::fmin(1.0f, float(v) / 80.0f)); };
        mem->writef32(out + 0x60, axis(p.stick_x));
        mem->writef32(out + 0x64, axis(p.stick_y));
        mem->writef32(out + 0x70, 1.0f);  // acc.z
        mem->writef32(out + 0x74, 1.0f);  // acc_value
    }
    static Pointer pointer;
    const bool pointing = pointer.step(g_pad[0], (hold & kBtnNunchukZ) != 0);
    if (pointing) {
        mem->writef32(out + 0x20, pointer.x);
        mem->writef32(out + 0x24, pointer.y);
        mem->writef32(out + 0x34, 1.0f);  // horizon: the Remote is level
        mem->writef32(out + 0x48, 2.0f);  // dist: 2 m from the sensor bar
    }
    mem->write8(out + 0x5D, 0);                 // wpad_err: none
    mem->write8(out + 0x5E, pointing ? 2 : 0);  // dpd_valid_fg: 2, both of the sensor bar's ends seen
    mem->write8(out + 0x5F, 1);        // data_format
    static const bool trace = std::getenv("GCRECOMP_KPAD_TRACE") != nullptr;  // every change of the buttons the game is shown
    if (trace && hold != last[chan]) std::fprintf(stderr, "[kpad] hold %04X trig %04X release %04X (count %u)\n", hold, hold & ~last[chan], last[chan] & ~hold, ctx->r[5]);
    last[chan] = hold;
    ctx->r[3] = 1;
}

// WPADProbe(s32 chan, u32* type) -> 0 for the first remote, WPAD_ERR_NO_CONTROLLER for the others
void wpad_probe(PPCContext* ctx, Memory* mem) {
    if (ctx->r[3] == 0 && g_pad[0].connected) {
        if (ctx->r[4]) mem->write32(ctx->r[4], 0);  // WPAD_DEV_CORE
        ctx->r[3] = 0;
    } else {
        ctx->r[3] = uint32_t(kWpadErrNoController);
    }
}

struct Entry {
    const char* name;
    RecompiledFunc func;
};

const Entry kTable[] = {
    {"WUDInit", return_nothing},
    {"WPADInit", return_nothing},
    {"WPADShutdown", return_nothing},
    {"KPADInit", return_nothing},
    {"KPADRead", kpad_read},
    {"WPADProbe", wpad_probe},
    {nullptr, nullptr},
};

}  // namespace

RecompiledFunc lookup_wpad_func(const char* name) {
    for (const Entry* e = kTable; e->name; ++e) {
        if (std::strcmp(e->name, name) == 0) return e->func;
    }
    return nullptr;
}

}  // namespace gcrecomp
