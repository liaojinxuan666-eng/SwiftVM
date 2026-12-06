#include "fdt.h"

#include <stdio.h>
#include <string.h>

#define FDT_MAGIC      0xd00dfeedU
#define FDT_VERSION    17U
#define FDT_LAST_COMP  16U

#define FDT_BEGIN_NODE 0x00000001U
#define FDT_END_NODE   0x00000002U
#define FDT_PROP       0x00000003U
#define FDT_END        0x00000009U

#define PHANDLE_GIC    1U
#define PHANDLE_CLK    2U

#define FDT_STRUCT_MAX (64 * 1024)
#define FDT_STR_MAX    (8 * 1024)

typedef struct {
    uint8_t st[FDT_STRUCT_MAX];
    size_t st_len;
    char str[FDT_STR_MAX];
    size_t str_len;
    int err;
} FdtBuf;

static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)(v);
}

static void st_u32(FdtBuf *b, uint32_t v) {
    if (b->err || b->st_len + 4 > sizeof(b->st)) {
        b->err = 1;
        return;
    }
    put_be32(b->st + b->st_len, v);
    b->st_len += 4;
}

static void st_bytes(FdtBuf *b, const void *data, size_t len) {
    size_t padded = (len + 3) & ~(size_t)3;
    if (b->err || b->st_len + padded > sizeof(b->st)) {
        b->err = 1;
        return;
    }
    if (len) memcpy(b->st + b->st_len, data, len);
    if (padded > len) memset(b->st + b->st_len + len, 0, padded - len);
    b->st_len += padded;
}

static uint32_t add_str(FdtBuf *b, const char *s) {
    size_t len = strlen(s) + 1;
    /* Deduplicate existing strings */
    for (size_t off = 0; off < b->str_len;) {
        size_t cur = strlen(b->str + off) + 1;
        if (cur == len && memcmp(b->str + off, s, len) == 0) return (uint32_t)off;
        off += cur;
    }
    if (b->err || b->str_len + len > sizeof(b->str)) {
        b->err = 1;
        return 0;
    }
    uint32_t off = (uint32_t)b->str_len;
    memcpy(b->str + off, s, len);
    b->str_len += len;
    return off;
}

static void begin_node(FdtBuf *b, const char *name) {
    st_u32(b, FDT_BEGIN_NODE);
    st_bytes(b, name, strlen(name) + 1);
}

static void end_node(FdtBuf *b) {
    st_u32(b, FDT_END_NODE);
}

static void prop_raw(FdtBuf *b, const char *name, const void *data, size_t len) {
    uint32_t off = add_str(b, name);
    st_u32(b, FDT_PROP);
    st_u32(b, (uint32_t)len);
    st_u32(b, off);
    st_bytes(b, data, len);
}

static void prop_empty(FdtBuf *b, const char *name) {
    prop_raw(b, name, NULL, 0);
}

static void prop_str(FdtBuf *b, const char *name, const char *val) {
    prop_raw(b, name, val, strlen(val) + 1);
}

static void prop_u32(FdtBuf *b, const char *name, uint32_t v) {
    uint8_t tmp[4];
    put_be32(tmp, v);
    prop_raw(b, name, tmp, 4);
}

static void prop_u64(FdtBuf *b, const char *name, uint64_t v) {
    uint8_t tmp[8];
    put_be32(tmp, (uint32_t)(v >> 32));
    put_be32(tmp + 4, (uint32_t)v);
    prop_raw(b, name, tmp, 8);
}

static void prop_cells(FdtBuf *b, const char *name, const uint32_t *cells, size_t count) {
    uint8_t tmp[512];
    if (count * 4 > sizeof(tmp)) {
        b->err = 1;
        return;
    }
    for (size_t i = 0; i < count; i++) put_be32(tmp + i * 4, cells[i]);
    prop_raw(b, name, tmp, count * 4);
}

int svm_fdt_build(uint8_t *buf, size_t cap, const SvmFdtConfig *cfg) {
    if (!buf || !cfg || cfg->ncpus < 1) return -1;

    FdtBuf b;
    memset(&b, 0, sizeof(b));

    /* Root node */
    begin_node(&b, "");
    prop_str(&b, "compatible", "linux,dummy-virt");
    prop_str(&b, "model", "SwiftVM ARM64 Virtual Machine");
    prop_u32(&b, "#address-cells", 2);
    prop_u32(&b, "#size-cells", 2);
    prop_u32(&b, "interrupt-parent", PHANDLE_GIC);

    /* /chosen */
    begin_node(&b, "chosen");
    prop_str(&b, "bootargs", cfg->bootargs ? cfg->bootargs : "console=ttyAMA0 earlycon=pl011,0x09000000");
    char stdout_path[64];
    snprintf(stdout_path, sizeof(stdout_path), "/pl011@%llx", (unsigned long long)cfg->uart_base);
    prop_str(&b, "stdout-path", stdout_path);
    if (cfg->initrd_start && cfg->initrd_end > cfg->initrd_start) {
        prop_u64(&b, "linux,initrd-start", cfg->initrd_start);
        prop_u64(&b, "linux,initrd-end", cfg->initrd_end);
    }
    end_node(&b);

    /* /memory */
    char mem_name[64];
    snprintf(mem_name, sizeof(mem_name), "memory@%llx", (unsigned long long)cfg->ram_base);
    begin_node(&b, mem_name);
    prop_str(&b, "device_type", "memory");
    uint32_t mem_reg[4] = {
        (uint32_t)(cfg->ram_base >> 32), (uint32_t)cfg->ram_base,
        (uint32_t)(cfg->ram_size >> 32), (uint32_t)cfg->ram_size,
    };
    prop_cells(&b, "reg", mem_reg, 4);
    end_node(&b);

    /* /cpus */
    begin_node(&b, "cpus");
    prop_u32(&b, "#address-cells", 1);
    prop_u32(&b, "#size-cells", 0);
    for (int i = 0; i < cfg->ncpus; i++) {
        char cpu_name[32];
        snprintf(cpu_name, sizeof(cpu_name), "cpu@%d", i);
        begin_node(&b, cpu_name);
        prop_str(&b, "device_type", "cpu");
        prop_str(&b, "compatible", "arm,arm-v8");
        prop_str(&b, "enable-method", "psci");
        prop_u32(&b, "reg", (uint32_t)i);
        end_node(&b);
    }
    end_node(&b);

    /* /psci (PSCI 1.0 over HVC, handled by core/exception.c) */
    begin_node(&b, "psci");
    static const char psci_compat[] = "arm,psci-1.0\0arm,psci-0.2";
    prop_raw(&b, "compatible", psci_compat, sizeof(psci_compat));
    prop_str(&b, "method", "hvc");
    end_node(&b);

    /* /timer (ARMv8 Generic Timer: PPI 27 virtual, PPI 30 physical) */
    begin_node(&b, "timer");
    prop_str(&b, "compatible", "arm,armv8-timer");
    prop_empty(&b, "always-on");
    /* GIC_PPI = 1, IRQ_TYPE_LEVEL_HIGH = 4 */
    uint32_t timer_irqs[12] = {
        1, 13, 4, /* secure phys (PPI 29) */
        1, 14, 4, /* non-secure phys (PPI 30) */
        1, 11, 4, /* virtual (PPI 27) */
        1, 10, 4, /* hyp (PPI 26) */
    };
    prop_cells(&b, "interrupts", timer_irqs, 12);
    end_node(&b);

    /* /apb-pclk (24 MHz fixed clock for PL011 and PL031) */
    begin_node(&b, "apb-pclk");
    prop_str(&b, "compatible", "fixed-clock");
    prop_u32(&b, "#clock-cells", 0);
    prop_u32(&b, "clock-frequency", 24000000);
    prop_str(&b, "clock-output-names", "clk24mhz");
    prop_u32(&b, "phandle", PHANDLE_CLK);
    end_node(&b);

    /* /intc (GICv3, no ITS, #address-cells = 0 so interrupt-map needs no parent unit addr) */
    char gic_name[64];
    snprintf(gic_name, sizeof(gic_name), "intc@%llx", (unsigned long long)cfg->gic_dist_base);
    begin_node(&b, gic_name);
    prop_str(&b, "compatible", "arm,gic-v3");
    prop_u32(&b, "#interrupt-cells", 3);
    prop_u32(&b, "#address-cells", 0);
    prop_empty(&b, "interrupt-controller");
    prop_u32(&b, "phandle", PHANDLE_GIC);
    uint32_t gic_reg[8] = {
        (uint32_t)(cfg->gic_dist_base >> 32),   (uint32_t)cfg->gic_dist_base,
        (uint32_t)(cfg->gic_dist_size >> 32),   (uint32_t)cfg->gic_dist_size,
        (uint32_t)(cfg->gic_redist_base >> 32), (uint32_t)cfg->gic_redist_base,
        (uint32_t)(cfg->gic_redist_size >> 32), (uint32_t)cfg->gic_redist_size,
    };
    prop_cells(&b, "reg", gic_reg, 8);
    end_node(&b);

    /* /pl011 UART */
    char uart_name[64];
    snprintf(uart_name, sizeof(uart_name), "pl011@%llx", (unsigned long long)cfg->uart_base);
    begin_node(&b, uart_name);
    static const char pl011_compat[] = "arm,pl011\0arm,primecell";
    prop_raw(&b, "compatible", pl011_compat, sizeof(pl011_compat));
    uint32_t uart_reg[4] = {
        (uint32_t)(cfg->uart_base >> 32), (uint32_t)cfg->uart_base,
        0, 0x1000,
    };
    prop_cells(&b, "reg", uart_reg, 4);
    uint32_t uart_irq[3] = {0, cfg->uart_spi, 4}; /* GIC_SPI = 0, level-high = 4 */
    prop_cells(&b, "interrupts", uart_irq, 3);
    uint32_t uart_clks[2] = {PHANDLE_CLK, PHANDLE_CLK};
    prop_cells(&b, "clocks", uart_clks, 2);
    static const char uart_clk_names[] = "uartclk\0apb_pclk";
    prop_raw(&b, "clock-names", uart_clk_names, sizeof(uart_clk_names));
    end_node(&b);

    /* /pl031 RTC */
    char rtc_name[64];
    snprintf(rtc_name, sizeof(rtc_name), "pl031@%llx", (unsigned long long)cfg->rtc_base);
    begin_node(&b, rtc_name);
    static const char pl031_compat[] = "arm,pl031\0arm,primecell";
    prop_raw(&b, "compatible", pl031_compat, sizeof(pl031_compat));
    uint32_t rtc_reg[4] = {
        (uint32_t)(cfg->rtc_base >> 32), (uint32_t)cfg->rtc_base,
        0, 0x1000,
    };
    prop_cells(&b, "reg", rtc_reg, 4);
    uint32_t rtc_irq[3] = {0, cfg->rtc_spi, 4};
    prop_cells(&b, "interrupts", rtc_irq, 3);
    prop_u32(&b, "clocks", PHANDLE_CLK);
    prop_str(&b, "clock-names", "apb_pclk");
    end_node(&b);

    /* /pcie (Generic ECAM host bridge matching devices/pcie.c) */
    char pcie_name[64];
    snprintf(pcie_name, sizeof(pcie_name), "pcie@%llx", (unsigned long long)cfg->pcie_mmio_base);
    begin_node(&b, pcie_name);
    prop_str(&b, "compatible", "pci-host-ecam-generic");
    prop_str(&b, "device_type", "pci");
    prop_u32(&b, "#address-cells", 3);
    prop_u32(&b, "#size-cells", 2);
    prop_u32(&b, "#interrupt-cells", 1);
    prop_u32(&b, "linux,pci-domain", 0);
    prop_empty(&b, "dma-coherent");
    uint32_t bus_range[2] = {0, 0xff};
    prop_cells(&b, "bus-range", bus_range, 2);
    uint32_t pcie_reg[4] = {
        (uint32_t)(cfg->pcie_ecam_base >> 32), (uint32_t)cfg->pcie_ecam_base,
        (uint32_t)(cfg->pcie_ecam_size >> 32), (uint32_t)cfg->pcie_ecam_size,
    };
    prop_cells(&b, "reg", pcie_reg, 4);
    /* 32-bit non-prefetchable MMIO window (0x02000000) */
    uint32_t pcie_ranges[7] = {
        0x02000000U,
        (uint32_t)(cfg->pcie_mmio_base >> 32), (uint32_t)cfg->pcie_mmio_base,
        (uint32_t)(cfg->pcie_mmio_base >> 32), (uint32_t)cfg->pcie_mmio_base,
        (uint32_t)(cfg->pcie_mmio_size >> 32), (uint32_t)cfg->pcie_mmio_size,
    };
    prop_cells(&b, "ranges", pcie_ranges, 7);
    /* Match devices/pcie.c: slot s INTA -> SPI (pcie_spi_base + s). Map slots 0..15. */
    uint32_t imap_mask[4] = {0xf800U, 0, 0, 7};
    prop_cells(&b, "interrupt-map-mask", imap_mask, 4);
    uint32_t imap[16 * 8];
    for (uint32_t s = 0; s < 16; s++) {
        uint32_t *e = &imap[s * 8];
        e[0] = s << 11;              /* PCI devfn = slot << 3, shifted to bits 15..8 */
        e[1] = 0;
        e[2] = 0;
        e[3] = 1;                    /* INTA */
        e[4] = PHANDLE_GIC;          /* parent phandle */
        e[5] = 0;                    /* GIC_SPI */
        e[6] = cfg->pcie_spi_base + s;
        e[7] = 4;                    /* IRQ_TYPE_LEVEL_HIGH */
    }
    prop_cells(&b, "interrupt-map", imap, 16 * 8);
    end_node(&b);

    end_node(&b); /* root */
    st_u32(&b, FDT_END);

    if (b.err) return -1;

    uint32_t off_rsv = 40;
    uint32_t off_struct = 56; /* 40 + 16 bytes empty mem_rsvmap terminator */
    uint32_t off_strings = off_struct + (uint32_t)b.st_len;
    uint32_t total = (off_strings + (uint32_t)b.str_len + 7U) & ~7U;
    if (total > cap) return -1;

    memset(buf, 0, total);
    put_be32(buf + 0,  FDT_MAGIC);
    put_be32(buf + 4,  total);
    put_be32(buf + 8,  off_struct);
    put_be32(buf + 12, off_strings);
    put_be32(buf + 16, off_rsv);
    put_be32(buf + 20, FDT_VERSION);
    put_be32(buf + 24, FDT_LAST_COMP);
    put_be32(buf + 28, 0); /* boot_cpuid_phys */
    put_be32(buf + 32, (uint32_t)b.str_len);
    put_be32(buf + 36, (uint32_t)b.st_len);

    memcpy(buf + off_struct, b.st, b.st_len);
    memcpy(buf + off_strings, b.str, b.str_len);
    return (int)total;
}
