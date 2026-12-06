#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "fdt.h"

static uint32_t rd_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

int main(void) {
    SvmFdtConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.ram_base = 0x80000000ull;
    cfg.ram_size = 1024ull << 20;
    cfg.ncpus = 4;
    cfg.gic_dist_base = 0x08000000ull;
    cfg.gic_dist_size = 0x10000ull;
    cfg.gic_redist_base = 0x080a0000ull;
    cfg.gic_redist_size = 4 * 0x20000ull;
    cfg.uart_base = 0x09000000ull;
    cfg.uart_spi = 1;
    cfg.rtc_base = 0x09010000ull;
    cfg.rtc_spi = 2;
    cfg.pcie_ecam_base = 0x40000000ull;
    cfg.pcie_ecam_size = 0x10000000ull;
    cfg.pcie_mmio_base = 0x10000000ull;
    cfg.pcie_mmio_size = 0x2eff0000ull;
    cfg.pcie_spi_base = 32;
    cfg.initrd_start = 0x84000000ull;
    cfg.initrd_end = 0x85000000ull;
    cfg.bootargs = "console=ttyAMA0 earlycon=pl011,0x09000000";

    uint8_t dtb[65536];
    int sz = svm_fdt_build(dtb, sizeof(dtb), &cfg);
    assert(sz > 64 && sz < (int)sizeof(dtb));
    assert(rd_be32(dtb + 0) == 0xd00dfeedU);
    assert(rd_be32(dtb + 4) == (uint32_t)sz);
    assert(rd_be32(dtb + 20) == 17U);

    uint32_t off_st = rd_be32(dtb + 8);
    uint32_t off_str = rd_be32(dtb + 12);
    uint32_t sz_st = rd_be32(dtb + 36);
    uint32_t sz_str = rd_be32(dtb + 32);
    assert(off_st + sz_st == off_str);
    assert(off_str + sz_str <= (uint32_t)sz);

    /* Walk every FDT token to confirm structural balance and end marker */
    int depth = 0, nodes = 0, props = 0, ended = 0;
    uint32_t pos = off_st;
    while (pos < off_st + sz_st) {
        uint32_t tok = rd_be32(dtb + pos);
        pos += 4;
        if (tok == 1) {
            depth++;
            nodes++;
            size_t len = strlen((const char *)(dtb + pos)) + 1;
            pos += (uint32_t)((len + 3) & ~3u);
        } else if (tok == 2) {
            depth--;
            assert(depth >= 0);
        } else if (tok == 3) {
            uint32_t plen = rd_be32(dtb + pos);
            uint32_t noff = rd_be32(dtb + pos + 4);
            assert(noff < sz_str);
            pos += 8 + ((plen + 3) & ~3u);
            props++;
        } else if (tok == 9) {
            ended = 1;
            break;
        } else {
            assert(0 && "unexpected FDT token");
        }
    }
    assert(ended == 1);
    assert(depth == 0);
    assert(nodes >= 12); /* root, chosen, memory, cpus, 4x cpu, psci, timer, clk, intc, pl011, pl031, pcie */
    assert(props >= 40);

    printf("test_fdt: PASS (dtb=%d bytes, nodes=%d, props=%d)\n", sz, nodes, props);
    return 0;
}
