// Guest loads and stores outside cached RAM (recomp.h): the locked cache, the hardware
// registers, the uncached mirror, physical addresses and a page table's window.
#include "recomp.h"

extern "C" {
uint32_t gcn_ld32_other(uint32_t a) {
    if (IS_MMIO(a)) return mmio_read32(a);
    uint32_t v; memcpy(&v, HOST(a), 4); return GCN_BSWAP32(v);
}
uint32_t gcn_ld16_other(uint32_t a) {
    if (IS_MMIO(a)) return mmio_read16(a);
    uint16_t v; memcpy(&v, HOST(a), 2); return GCN_BSWAP16(v);
}
uint32_t gcn_ld8_other(uint32_t a) {
    if (IS_MMIO(a)) return mmio_read8(a);
    return *HOST(a);
}
uint64_t gcn_ld64_other(uint32_t a) {
    if (IS_MMIO(a)) { const uint64_t hi = mmio_read32(a); return hi << 32 | mmio_read32(a + 4); }
    uint64_t v; memcpy(&v, HOST(a), 8); return GCN_BSWAP64(v);
}
void gcn_st32_other(uint32_t a, uint32_t v) {
    if (IS_MMIO(a)) { mmio_write32(a, v); return; }
    v = GCN_BSWAP32(v); memcpy(HOST_W(a), &v, 4);
}
void gcn_st16_other(uint32_t a, uint32_t v) {
    if (IS_MMIO(a)) { mmio_write16(a, (uint16_t)v); return; }
    const uint16_t h = GCN_BSWAP16((uint16_t)v); memcpy(HOST_W(a), &h, 2);
}
void gcn_st8_other(uint32_t a, uint32_t v) {
    if (IS_MMIO(a)) { mmio_write8(a, (uint8_t)v); return; }
    *HOST_W(a) = (uint8_t)v;
}
void gcn_st64_other(uint32_t a, uint64_t v) {
    if (IS_MMIO(a)) { mmio_write32(a, (uint32_t)(v >> 32)); mmio_write32(a + 4, (uint32_t)v); return; }
    v = GCN_BSWAP64(v); memcpy(HOST_W(a), &v, 8);
}
}
