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

void return_nothing(PPCContext*, Memory*) {}

// KPADRead(s32 chan, KPADStatus* samples, u32 count) -> the number of samples written (0: nothing new)
void kpad_read(PPCContext* ctx, Memory*) { ctx->r[3] = 0; }

// WPADProbe(s32 chan, u32* type) -> WPAD_ERR_NO_CONTROLLER
void wpad_probe(PPCContext* ctx, Memory*) { ctx->r[3] = uint32_t(kWpadErrNoController); }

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
