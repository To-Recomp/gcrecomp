// The Gekko's hardware-specific SPRs the recompiled code reads and writes directly: HID2 (920), WPAR (921) and the
// locked-cache DMA registers DMA_U (922) and DMA_L (923). The recompiler emits ppc_mfspr / ppc_mtspr for them.
//
// HID2 bit 3 (0x10000000) is LCE, the locked cache enable; the cache is the 16 KB at 0xE0000000 (Memory maps it). The DMA moves
// 32-byte blocks between it and memory; here it is done at once, so the queue length (HID2 bits 8-11) is always 0.
#include <cstdint>
#include <cstring>

#include "gcrecomp/runtime.h"

namespace gcrecomp {
namespace {
uint32_t g_hid2 = 0x10000000;
uint32_t g_wpar = 0;
uint32_t g_dma_u = 0;
uint32_t g_dma_l = 0;

constexpr uint32_t kDmaLoad = 0x10;     // DMA_LD: memory to the locked cache; clear: the cache to memory
constexpr uint32_t kDmaTrigger = 0x02;  // DMA_T: start the transfer
constexpr uint32_t kDmaFlush = 0x01;    // DMA_F: flush the queue

void run_dma(Memory* mem) {
    uint32_t blocks = ((g_dma_u & 0x1F) << 2) | ((g_dma_l >> 2) & 3);
    if (blocks == 0) blocks = 128;
    const uint32_t size = blocks * 32, lc = g_dma_l & 0xFFFFFFE0u, ram = g_dma_u & 0xFFFFFFE0u;
    uint8_t* lc_ptr = mem->translate(lc);
    uint8_t* ram_ptr = mem->translate(ram);
    if (g_dma_l & kDmaLoad) {
        std::memcpy(lc_ptr, ram_ptr, size);
    } else {
        std::memcpy(ram_ptr, lc_ptr, size);
        mem->mark_written(ram, size);
    }
}
}  // namespace

uint32_t ppc_mfspr(PPCContext*, Memory*, uint32_t spr) {
    switch (spr) {
        case 920: return g_hid2;
        case 921: return g_wpar;
        case 922: return g_dma_u;
        case 923: return g_dma_l & ~(kDmaTrigger | kDmaFlush);
        default: return 0;
    }
}

void ppc_mtspr(PPCContext*, Memory* mem, uint32_t spr, uint32_t value) {
    switch (spr) {
        case 920: g_hid2 = value & ~0x00F00000u; break;  // the queue length bits are read-only
        case 921: g_wpar = value; break;
        case 922: g_dma_u = value; break;
        case 923:
            g_dma_l = value;
            if (value & kDmaTrigger) run_dma(mem);
            break;
        default: break;
    }
}

}  // namespace gcrecomp
