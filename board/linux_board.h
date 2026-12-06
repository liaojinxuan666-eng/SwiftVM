#ifndef SWIFTVM_LINUX_BOARD_H
#define SWIFTVM_LINUX_BOARD_H

#include <stdint.h>

#include "disk.h"
#include "gicv3.h"
#include "machine.h"
#include "pcie.h"
#include "pl011.h"
#include "pl031.h"
#include "virtio_balloon.h"
#include "virtio_blk.h"
#include "virtio_net.h"

/* SwiftVM ARM64 Linux virt memory map (16KB page aligned). */
#define SVM_GIC_DIST_BASE    0x08000000ull
#define SVM_GIC_DIST_SIZE    0x00010000ull
#define SVM_GIC_REDIST_BASE  0x080a0000ull
#define SVM_GIC_REDIST_STRIDE 0x00020000ull

#define SVM_UART_BASE        0x09000000ull
#define SVM_RTC_BASE         0x09010000ull

#define SVM_PCIE_MMIO_BASE   0x10000000ull
#define SVM_PCIE_MMIO_SIZE   0x2eff0000ull
#define SVM_PCIE_ECAM_BASE   0x40000000ull
#define SVM_PCIE_ECAM_SIZE   0x10000000ull

#define SVM_RAM_BASE         0x80000000ull

/* SPI numbers (GIC INTID = 32 + SPI). */
#define SVM_SPI_UART         1
#define SVM_SPI_RTC          2
#define SVM_SPI_PCIE_BASE    32

typedef struct SvmLinuxBoard {
    HvMachine *m;
    HvCpu *cpus;
    int ncpus;

    uint8_t *ram;
    uint64_t ram_size;
    int ram_fd;

    HvGic *gic;
    HvPl011 *uart;
    HvPl031 *rtc;
    HvPcie *pcie;
    HvVirtioBlk *blk;
    HvVirtioNet *net;
    HvVirtioBalloon *balloon;

    uint64_t kernel_entry_pa;
    uint64_t dtb_pa;

    void (*poll)(void *opaque);
    void *poll_opaque;
} SvmLinuxBoard;

typedef struct SvmLinuxLoadParams {
    const char *kernel_path;   /* Uncompressed ARM64 Linux Image */
    const char *initrd_path;   /* Optional initramfs cpio(.gz) */
    const char *cmdline;       /* Kernel bootargs */
} SvmLinuxLoadParams;

/* Creates the ARM64 Linux virt board and attaches RAM, GICv3, PL011, PL031, PCIe, and VirtIO. */
int svm_linux_board_create(SvmLinuxBoard *b, HvMachine *m, HvCpu *cpus, int ncpus,
                           uint64_t ram_size, HvDisk *root_disk, const uint8_t *mac);

/* Loads ARM64 Linux Image + optional initrd + generated FDT into guest RAM. */
int svm_linux_board_load(SvmLinuxBoard *b, const SvmLinuxLoadParams *p, char *err, size_t errlen);

/* Resets all vCPUs for ARM64 Linux boot protocol (CPU 0 in EL1h, x0 = dtb_pa, PC = kernel_entry_pa). */
void svm_linux_board_reset_cpus(SvmLinuxBoard *b);

void svm_linux_board_destroy(SvmLinuxBoard *b);

#endif
