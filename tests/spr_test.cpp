// SPDX-License-Identifier: MIT
// The hardware SPRs the recompiled code reaches (runtime.h, ppc_mfspr / ppc_mtspr): HID2 and the locked-cache DMA between memory
// and the 16 KB scratchpad at 0xE0000000.
#include <cstdio>
#include <cstring>

#include "gcrecomp/runtime.h"

using namespace gcrecomp;

static int g_failures = 0;
#define CHECK(c)                                                              \
    do {                                                                      \
        if (!(c)) {                                                           \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
            ++g_failures;                                                     \
        }                                                                     \
    } while (0)

// What LCLoadBlocks / LCStoreBlocks do: DMA_U = memory address | (blocks >> 2), DMA_L = cache address | blocks bits | LD | T.
static void dma(PPCContext* ctx, Memory* m, uint32_t mem_phys, uint32_t lc, uint32_t blocks, bool load) {
    ppc_mtspr(ctx, m, 922, (mem_phys & ~0x1Fu) | ((blocks >> 2) & 0x1F));
    ppc_mtspr(ctx, m, 923, (lc & ~0x1Fu) | ((blocks & 3) << 2) | (load ? 0x10 : 0) | 0x2);
}

int main() {
    Memory m;
    CHECK(m.init(0x100000));
    PPCContext ctx{};

    // HID2: the locked cache is enabled at start; the DMA queue length bits are read-only.
    CHECK((ppc_mfspr(&ctx, &m, 920) & 0x10000000) != 0);
    ppc_mtspr(&ctx, &m, 920, 0x00F00000);
    CHECK((ppc_mfspr(&ctx, &m, 920) & 0x10000000) == 0);
    CHECK((ppc_mfspr(&ctx, &m, 920) & 0x00F00000) == 0);
    ppc_mtspr(&ctx, &m, 920, 0x10000000);

    // The scratchpad is plain memory.
    m.write32(0xE0000010, 0xCAFEBABE);
    CHECK(m.read32(0xE0000010) == 0xCAFEBABE);

    // Memory to cache: 3 blocks of 32 bytes from physical 0x2000.
    for (uint32_t i = 0; i < 96; ++i) m.write8(Memory::MAIN_RAM_BASE + 0x2000 + i, uint8_t(i + 1));
    dma(&ctx, &m, 0x2000, 0xE0000400, 3, true);
    CHECK(m.read8(0xE0000400) == 1);
    CHECK(m.read8(0xE0000400 + 95) == 96);
    CHECK(m.read8(0xE0000400 + 96) == 0);  // only 3 blocks

    // Cache to memory: 33 blocks (the length spans DMA_U and DMA_L), and the destination reads back through the cached mirror.
    for (uint32_t i = 0; i < 33 * 32; ++i) m.write8(0xE0001000 + i, uint8_t(i * 7));
    dma(&ctx, &m, 0x4000, 0xE0001000, 33, false);
    CHECK(m.read8(Memory::MAIN_RAM_BASE + 0x4000) == 0);
    CHECK(m.read8(Memory::MAIN_RAM_BASE + 0x4000 + 33 * 32 - 1) == uint8_t((33 * 32 - 1) * 7));
    CHECK(m.read8(Memory::MAIN_RAM_BASE + 0x4000 + 33 * 32) == 0);

    // A length of 0 blocks is 128 (4 KB).
    for (uint32_t i = 0; i < 4096; ++i) m.write8(0xE0001000 + (i % 0x1000), uint8_t(0xA5));
    dma(&ctx, &m, 0x6000, 0xE0001000, 0, false);
    CHECK(m.read8(Memory::MAIN_RAM_BASE + 0x6000 + 4095) == 0xA5);

    // Writing DMA_L without the trigger bit moves nothing; reading it back never shows the trigger.
    m.write8(Memory::MAIN_RAM_BASE + 0x8000, 0x11);
    ppc_mtspr(&ctx, &m, 922, 0x8000 | 1);
    ppc_mtspr(&ctx, &m, 923, 0xE0000000);
    CHECK(m.read8(0xE0000000) != 0x11);
    CHECK((ppc_mfspr(&ctx, &m, 923) & 0x2) == 0);

    if (g_failures) return 1;
    std::puts("spr_test: ok");
    return 0;
}
