// SPDX-License-Identifier: MIT
//
// Wii Remote library (WUD, WPAD, KPAD) HLE.
//
// The SDK's WPAD drives a Bluetooth controller through the IOS (HCI commands, L2CAP, HID reports), a stack that needs a
// paired remote on the other end. These replacements bind the API the games use instead: WUDInit and WPADInit return at
// once (the Bluetooth stack never starts), KPADRead has no samples and WPADProbe reports no controller, until the host
// input layer provides remotes.
#include <cstring>

#include "gcrecomp/runtime.h"

namespace gcrecomp {

namespace {

constexpr int32_t kWpadErrNoController = -1;

}  // namespace

uint16_t g_pad_inject = 0;

namespace {

void return_nothing(PPCContext*, Memory*) {}

// Wii Remote 1 is the host's first pad: the GameCube pad state the window layer keeps (g_pad[0]) mapped onto a Wii Remote held
// sideways. D-pad to D-pad, A to A, B to B, X to 1, Y to 2, Start to +, Z to -, L to Home. The sensor bar pointer and the
// accelerometer are not provided (dpd_valid_fg 0, the acceleration of a remote lying still).
constexpr uint32_t kBtnLeft = 0x0001, kBtnRight = 0x0002, kBtnDown = 0x0004, kBtnUp = 0x0008, kBtnPlus = 0x0010, kBtn2 = 0x0100,
                   kBtn1 = 0x0200, kBtnB = 0x0400, kBtnA = 0x0800, kBtnMinus = 0x1000, kBtnHome = 0x8000;

uint32_t remote_buttons(const PadState& p) {
    struct { uint16_t gc; uint32_t wii; } map[] = {{0x0001, kBtnLeft}, {0x0002, kBtnRight}, {0x0004, kBtnDown}, {0x0008, kBtnUp},
                                                    {0x0100, kBtnA}, {0x0200, kBtnB}, {0x0400, kBtn1}, {0x0800, kBtn2},
                                                    {0x1000, kBtnPlus}, {0x0010, kBtnMinus}, {0x0040, kBtnHome}};
    uint32_t held = 0;
    for (const auto& m : map)
        if ((p.buttons | g_pad_inject) & m.gc) held |= m.wii;
    return held;
}

// KPADRead(s32 chan, KPADStatus* samples, u32 count) -> the number of samples written. KPADStatus is 0xF0 bytes: hold, trig,
// release (u32), acc (3 floats at 0xC), acc_value, acc_speed, pos... dev_type (u8 at 0x5C), wpad_err (s8), dpd_valid_fg (s8),
// data_format (u8). One sample per call, with the edges since the previous call.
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
    mem->write8(out + 0x5C, 0);        // dev_type: the Wii Remote itself
    mem->write8(out + 0x5D, 0);        // wpad_err: none
    mem->write8(out + 0x5E, 0);        // dpd_valid_fg: no pointer
    mem->write8(out + 0x5F, 1);        // data_format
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
