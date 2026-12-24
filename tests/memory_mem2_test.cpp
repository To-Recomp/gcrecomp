// SPDX-License-Identifier: MIT
// Wii MEM2 (gcrecomp/runtime.h): the second RAM block at 0x90000000, its uncached and physical mirrors, and the Wii low memory.
#include <cstdio>
#include <cstring>

#include "gcrecomp/runtime.h"
#include "gcrecomp/hw/gc_hw.h"

using namespace gcrecomp;

static int g_failures = 0;
#define CHECK(c)                                                              \
    do {                                                                      \
        if (!(c)) {                                                           \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
            ++g_failures;                                                     \
        }                                                                     \
    } while (0)

int main() {
    Memory m;
    CHECK(m.init(hw::MEM1_SIZE, hw::WII_MEM2_SIZE));
    CHECK(m.mem1_size == hw::MEM1_SIZE && m.mem2_size == hw::WII_MEM2_SIZE);

    // MEM2 through the cached mirror (inline path), read back through the uncached and the physical one.
    m.write32(0x90000040, 0xCAFEBABE);
    CHECK(m.read32(0x90000040) == 0xCAFEBABE);
    CHECK(m.read32(0xD0000040) == 0xCAFEBABE);
    CHECK(m.read32(0x10000040) == 0xCAFEBABE);
    m.write32(0xD3FFFFFC, 0x01020304);  // last word of MEM2, written uncached
    CHECK(m.read32(0x93FFFFFC) == 0x01020304);
    CHECK(m.read8(0x93FFFFFF) == 0x04);

    // MEM1 and MEM2 are separate memories: the same low offset in each does not alias.
    m.write32(0x80000040, 0x11111111);
    CHECK(m.read32(0x90000040) == 0xCAFEBABE);
    CHECK(m.read32(0xC0000040) == 0x11111111);

    // MEM1's uncached mirror ends at MEM1 (the hole to MEM2 is not RAM on the slow path); the hardware registers stay reachable.
    CHECK(m.ram_valid(0x017FFFFF) && !m.ram_valid(0x01800000) && !m.ram_valid(0x0FFFFFFF));
    CHECK(m.ram_valid(0x10000000) && m.ram_valid(0x13FFFFFF) && !m.ram_valid(0x14000000));
    m.write32(Memory::HW_REG_BASE + 0x100, 0x55667788);
    CHECK(m.read32(Memory::HW_REG_BASE + 0x100) == 0x55667788);

    // Write stamps cover MEM2 pages.
    const uint32_t clock = m.advance_clock();
    CHECK(!m.written_since(0x90100000, 0x2000, clock));
    m.write32(0x90101000, 1);
    CHECK(m.written_since(0x90100000, 0x2000, clock));
    CHECK(m.written_since(0xD0100000, 0x2000, clock));  // the uncached mirror names the same pages
    CHECK(!m.written_since(0x90200000, 0x2000, clock));

    // The locked cache (16 KB scratchpad at 0xE0000000): big-endian at every width, the first and last bytes, kept apart from RAM.
    m.write32(0xE0000000, 0x01020304);
    CHECK(m.read8(0xE0000000) == 0x01 && m.read8(0xE0000003) == 0x04 && m.read16(0xE0000002) == 0x0304);
    m.write16(0xE0003FFE, 0xA1B2);
    m.write8(0xE0003FFD, 0x7F);
    CHECK(m.read32(0xE0003FFC) == 0x007FA1B2);
    CHECK(*m.translate(0xE0003FFF) == 0xB2 && m.locked_cache[0x3FFF] == 0xB2);  // translate() and the accessors see one buffer
    m.write32(0xE0001234, 0xDEADBEEF);
    CHECK(m.readf32(0xE0001234) != 0.0f && m.read32(0xE0001234) == 0xDEADBEEF);

    // The read guard on both RAM blocks: a read inside a guarded range calls the hook, one outside it does not.
    static int hook_calls;
    m.read_guard_hook = [](uint32_t, uint32_t) { ++hook_calls; };
    const uint32_t lo[2] = {0x00100000, 0x10100000}, hi[2] = {0x00102000, 0x10102000};
    m.set_read_guard(lo, hi, 2);
    for (const uint32_t a : {0x80100000u, 0x80101FFCu, 0x90100000u, 0x90101FFCu, 0xD0100800u}) {
        hook_calls = 0;
        (void)m.read32(a);
        CHECK(hook_calls == 1);
    }
    for (const uint32_t a : {0x800FFFFCu, 0x80102000u, 0x900FFFFCu, 0x90102000u, 0x93FFFFFCu, 0x80000040u}) {
        hook_calls = 0;
        (void)m.read32(a);
        CHECK(hook_calls == 0);
    }
    m.set_read_guard(lo, hi, 0);
    m.read_guard_hook = nullptr;
    m.shutdown();

    // A GameCube allocates no MEM2: MEM1 only, 0x90000000 is not RAM.
    Memory gc;
    CHECK(gc.init());
    CHECK(gc.mem2_size == 0 && gc.ram_size == hw::MEM1_SIZE);
    CHECK(!gc.ram_valid(0x10000000));
    gc.shutdown();

    // The Wii low memory the SDK's OSInit reads.
    CHECK(runtime_init(hw::WII_MEM2_SIZE));
    GameConfig config;
    std::memcpy(config.game_id, "RT4E", 4);
    std::memcpy(config.company_code, "AF", 2);
    config.console_type = hw::OS_CONSOLE_WII_RETAIL;
    config.mem2_size = hw::WII_MEM2_SIZE;
    config.fst_max_size = 0x20000;
    init_low_memory(&g_mem, config);
    CHECK(g_mem.read32(hw::OS_PHYSICAL_MEM_SIZE) == hw::MEM1_SIZE);
    CHECK(g_mem.read32(hw::WII_MEM2_SIZE_INFO) == hw::WII_MEM2_SIZE);
    CHECK(g_mem.read32(hw::WII_MEM2_ARENA_LO) == 0x90002000 && g_mem.read32(hw::WII_MEM2_ARENA_HI) == hw::WII_MEM2_ARENA_DEFAULT_HI);
    CHECK(g_mem.read32(hw::WII_IOS_HEAP_LO) == g_mem.read32(hw::WII_MEM2_ARENA_HI));
    CHECK(g_mem.read32(hw::OS_CPU_CLOCK) == hw::WII_CPU_CLOCK_HZ && g_mem.read32(hw::OS_BUS_CLOCK) == hw::WII_BUS_CLOCK_HZ);
    CHECK(g_mem.read32(hw::OS_ARENA_HI) == ((0x80000000u + hw::MEM1_SIZE - 0x20000) & ~31u));  // MEM1's arena stops under the FST
    CHECK(g_ctx.r[1] < 0x81800000 && g_ctx.r[1] >= 0x817FFF00);                                 // stack in MEM1, not at the top of MEM2
    runtime_shutdown();

    if (g_failures) return 1;
    std::printf("memory_mem2_test: ok\n");
    return 0;
}
