// SPDX-License-Identifier: MIT
// Wii Remote HLE (src/os/wpad_funcs.cpp): KPADRead shows the host pad as a Wii Remote with a Nunchuk (buttons, stick, extension
// type) whose pointer the right stick drives, and the Nunchuk can be left out; WPADProbe sees the remote.
#include <cstdio>
#include <cstdlib>

#include "gcrecomp/runtime.h"

namespace gcrecomp {
RecompiledFunc lookup_wpad_func(const char* name);
}
using namespace gcrecomp;

#ifdef _WIN32
static void set_env(const char* name, const char* value) { _putenv_s(name, value); }
#else
static void set_env(const char* name, const char* value) { setenv(name, value, 1); }
#endif

static int g_failures = 0;
#define CHECK(c)                                                              \
    do {                                                                      \
        if (!(c)) {                                                           \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
            ++g_failures;                                                     \
        }                                                                     \
    } while (0)

static uint32_t read_remote(Memory& m, uint32_t out) {
    PPCContext ctx{};
    ctx.r[3] = 0;
    ctx.r[4] = out;
    ctx.r[5] = 16;
    lookup_wpad_func("KPADRead")(&ctx, &m);
    return ctx.r[3];
}

int main(int argc, char** argv) {
    Memory m;
    CHECK(m.init(0x01800000, 0x04000000));
    const uint32_t out = 0x80100000;

    g_pad[0].connected = true;
    if (argc > 1) {  // `none`: GCRECOMP_WII_EXTENSION is read once, on the first KPADRead, so it gets a process of its own
        set_env("GCRECOMP_WII_EXTENSION", argv[1]);
        CHECK(read_remote(m, out) == 1);
        CHECK(m.read8(out + 0x5C) == 0);  // the Wii Remote alone
        if (g_failures == 0) std::printf("wpad_test %s: ok\n", argv[1]);
        return g_failures ? 1 : 0;
    }
    g_pad[0].buttons = 0x0100 | 0x0200 | 0x0020;  // A, B and R: Wii A, B and the Nunchuk Z
    g_pad[0].stick_x = 80;
    g_pad[0].stick_y = -40;
    CHECK(read_remote(m, out) == 1);
    CHECK(m.read32(out) == (0x0800u | 0x0400u | 0x2000u));  // hold
    CHECK(m.read32(out + 4) == m.read32(out));                // trig: all new
    CHECK(m.read8(out + 0x5C) == 1);                          // dev_type: the Nunchuk
    CHECK(m.readf32(out + 0x60) == 1.0f);                     // stick x, full right
    CHECK(m.readf32(out + 0x64) == -0.5f);                    // stick y
    g_pad[0].buttons = 0x0040;                                // L: the Nunchuk C button; the others are released
    CHECK(read_remote(m, out) == 1);
    CHECK(m.read32(out) == 0x4000u && m.read32(out + 4) == 0x4000u && m.read32(out + 8) == (0x0800u | 0x0400u | 0x2000u));

    // The pointer: off screen until the right stick (or Z) is used, moved by the stick (up is -y), kept where it was left,
    // inside the screen, and gone again after a while.
    g_pad[0].buttons = 0;
    g_pad[0].substick_x = 10;  // inside the dead zone
    CHECK(read_remote(m, out) == 1);
    CHECK(m.read8(out + 0x5E) == 0);
    g_pad[0].substick_x = 80;
    g_pad[0].substick_y = 40;
    for (int i = 0; i < 6; ++i) read_remote(m, out);
    CHECK(m.read8(out + 0x5E) == 2);
    const float x = m.readf32(out + 0x20), y = m.readf32(out + 0x24);
    CHECK(x > 0.15f && x < 0.17f);
    CHECK(y < -0.07f && y > -0.09f);
    g_pad[0].substick_x = g_pad[0].substick_y = 0;
    for (int i = 0; i < 60; ++i) read_remote(m, out);
    CHECK(m.read8(out + 0x5E) == 2 && m.readf32(out + 0x20) == x && m.readf32(out + 0x24) == y);
    for (int i = 0; i < 400; ++i) read_remote(m, out);
    CHECK(m.read8(out + 0x5E) == 0);
    g_pad[0].buttons = 0x0020;  // Z alone shows it, where it was left
    read_remote(m, out);
    CHECK(m.read8(out + 0x5E) == 2 && m.readf32(out + 0x20) == x);
    g_pad[0].substick_x = -80;
    for (int i = 0; i < 300; ++i) read_remote(m, out);
    CHECK(m.readf32(out + 0x20) == -1.0f);

    PPCContext ctx{};
    ctx.r[3] = 0;
    ctx.r[4] = 0x80100100;
    lookup_wpad_func("WPADProbe")(&ctx, &m);
    CHECK(ctx.r[3] == 0);

    if (g_failures == 0) std::printf("wpad_test: ok\n");
    return g_failures ? 1 : 0;
}
