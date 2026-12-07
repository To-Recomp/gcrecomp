// SPDX-License-Identifier: MIT
//
// OSTVFormat (0x800000CC): the IPL of a console writes the video standard of its region there, VIInit/VIConfigure read it.
// Left at zero, a PAL game that configures a PAL video mode trips the SDK's "Tried to change mode from (0) to (1), which is
// forbidden" panic (Tales of Symphonia PAL, three times a session).
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "gcrecomp/hw/gc_hw.h"
#include "gcrecomp/runtime.h"
#include "gcrecomp/vi.h"

#ifdef _WIN32
// The CRT has no setenv/unsetenv; an empty value removes the variable there.
static void set_env(const char* name, const char* value) { _putenv_s(name, value); }
static void unset_env(const char* name) { _putenv_s(name, ""); }
#else
static void set_env(const char* name, const char* value) { setenv(name, value, 1); }
static void unset_env(const char* name) { unsetenv(name); }
#endif

using namespace gcrecomp;

static int g_failures = 0;
#define CHECK_EQ(a, b)                                                                                \
    do {                                                                                              \
        if ((long long)(a) != (long long)(b)) {                                                       \
            std::printf("%s:%d: %s = %lld, expected %lld\n", __FILE__, __LINE__, #a, (long long)(a),  \
                        (long long)(b));                                                              \
            ++g_failures;                                                                             \
        }                                                                                             \
    } while (0)

static uint32_t tv_format_after_init(const char* id) {
    GameConfig config;
    std::memcpy(config.game_id, id, 4);
    init_low_memory(&g_mem, config);
    return g_mem.read32(hw::OS_TV_FORMAT);
}
#define CHECK(cond)                                                                                   \
    do {                                                                                              \
        if (!(cond)) {                                                                                \
            std::printf("%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);                      \
            ++g_failures;                                                                             \
        }                                                                                             \
    } while (0)

int main() {
    if (!g_mem.init()) {
        std::printf("memory init failed\n");
        return 1;
    }
    for (char r : {'E', 'J', 'K', 'W'}) CHECK_EQ(os_tv_format_for_region(r), hw::OS_TV_FORMAT_NTSC);
    for (char r : {'P', 'D', 'F', 'I', 'S', 'H', 'U', 'X', 'Y', 'Z', 'R'}) CHECK_EQ(os_tv_format_for_region(r), hw::OS_TV_FORMAT_PAL);
    CHECK_EQ(os_tv_format_for_region('?'), hw::OS_TV_FORMAT_NTSC);
    CHECK_EQ(tv_format_after_init("GQSF"), hw::OS_TV_FORMAT_PAL);  // Tales of Symphonia, PAL French
    CHECK_EQ(g_mem.read16(vi::kRegBase + vi::kRegDispConfig), 0x0101);  // VI enabled (else VIInit resets to NTSC), format PAL
    CHECK_EQ(tv_format_after_init("GQSE"), hw::OS_TV_FORMAT_NTSC);
    CHECK_EQ(g_mem.read16(vi::kRegBase + vi::kRegDispConfig), 0x0001);

    // The retrace clock follows the standard (PAL 50 Hz, NTSC 59.94 Hz), and GCRECOMP_VI_HZ=60 puts a PAL game on the NTSC field rate.
    constexpr long long kPal = 20000000, kNtsc = 16683333;
    unsetenv("GCRECOMP_VI_HZ");
    tv_format_after_init("GQSF");
    CHECK_EQ(vi::retrace_timer().period().count(), kPal);
    setenv("GCRECOMP_VI_HZ", "60", 1);
    tv_format_after_init("GQSF");
    CHECK_EQ(vi::retrace_timer().period().count(), kNtsc);
    CHECK(vi::pal_at_60hz());
    tv_format_after_init("GQSE");   // an NTSC game is not touched
    CHECK_EQ(vi::retrace_timer().period().count(), kNtsc);
    setenv("GCRECOMP_VI_HZ", "50", 1);   // anything but 60 leaves the standard's rate
    tv_format_after_init("GQSF");
    CHECK_EQ(vi::retrace_timer().period().count(), kPal);
    CHECK(!vi::pal_at_60hz());
    if (g_failures) return 1;
    std::printf("os tv format: ok\n");
    return 0;
}
