#ifndef SWIFTVM_FDT_H
#define SWIFTVM_FDT_H

#include <stddef.h>
#include <stdint.h>

/* Minimal self-contained Flattened Device Tree (FDT v17) builder for ARM64 Linux. */
typedef struct SvmFdtConfig {
    uint64_t ram_base;
    uint64_t ram_size;
    int ncpus;

    uint64_t gic_dist_base;
    uint64_t gic_dist_size;
    uint64_t gic_redist_base;
    uint64_t gic_redist_size;

    uint64_t uart_base;
    uint32_t uart_spi;      /* SPI number (INTID - 32) */

    uint64_t rtc_base;
    uint32_t rtc_spi;       /* SPI number (INTID - 32) */

    uint64_t pcie_ecam_base;
    uint64_t pcie_ecam_size;
    uint64_t pcie_mmio_base;
    uint64_t pcie_mmio_size;
    uint32_t pcie_spi_base; /* SPI number for slot 0; slot s uses pcie_spi_base + s */

    uint64_t initrd_start;  /* 0 if none */
    uint64_t initrd_end;    /* 0 if none */
    const char *bootargs;
} SvmFdtConfig;

/* Builds a complete DTB into `buf` (up to `cap` bytes).
   Returns the final DTB size in bytes, or -1 on error / buffer too small. */
int svm_fdt_build(uint8_t *buf, size_t cap, const SvmFdtConfig *cfg);

#endif
