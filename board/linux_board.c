#include "linux_board.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/mach_error.h>
#include <mach/vm_map.h>
#endif

#include "fdt.h"
#include "sysreg.h"
#include "timer.h"

#define ALIGN_UP(x, a) (((x) + ((a) - 1)) & ~((a) - 1))
#define ARM64_IMAGE_MAGIC 0x644d5241u /* "ARM\x64" */

#ifdef __APPLE__
/* On iOS with a debugger attached (StikDebug/StikJIT/TrollStore), LEDGER_NO_FOOTPRINT
   keeps guest RAM outside the app's Jetsam footprint limit. */
extern kern_return_t mach_memory_entry_ownership(mach_port_t entry, task_t owner, int ledger_tag, int ledger_flags);

static uint8_t *alloc_no_footprint(uint64_t size) {
    enum {
        CHUNK = 128u << 20,
        MAP_MEM_LEDGER_TAGGED_ = 0x002000,
        MAP_MEM_NAMED_CREATE_ = 0x020000,
        LEDGER_TAG_DEFAULT = 1,
        LEDGER_NO_FOOTPRINT = 1
    };
    vm_address_t base = 0;
    if (vm_allocate(mach_task_self(), &base, size, VM_FLAGS_ANYWHERE) != KERN_SUCCESS) return NULL;
    for (uint64_t off = 0; off < size; off += CHUNK) {
        uint64_t len = size - off < CHUNK ? size - off : CHUNK;
        memory_object_size_t got = len;
        mach_port_t entry = MACH_PORT_NULL;
        kern_return_t kr = mach_make_memory_entry_64(
            mach_task_self(), &got, 0,
            MAP_MEM_NAMED_CREATE_ | MAP_MEM_LEDGER_TAGGED_ | VM_PROT_READ | VM_PROT_WRITE,
            &entry, MACH_PORT_NULL);
        if (kr == KERN_SUCCESS)
            kr = mach_memory_entry_ownership(entry, TASK_NULL, LEDGER_TAG_DEFAULT, LEDGER_NO_FOOTPRINT);
        if (kr == KERN_SUCCESS) {
            vm_address_t to = base + off;
            kr = vm_map(mach_task_self(), &to, len, 0, VM_FLAGS_OVERWRITE, entry, 0, FALSE,
                        VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE);
        }
        if (entry != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), entry);
        if (kr != KERN_SUCCESS) {
            vm_deallocate(mach_task_self(), base, size);
            return NULL;
        }
    }
    return (uint8_t *)base;
}
#endif

static uint64_t board_tick(HvMachine *m, HvCpu *cpu) {
    SvmLinuxBoard *b = m->tick_opaque;
    if (cpu->index != 0) return hv_timer_update(b->gic, cpu);

    hv_dev_lock(m);
    uint64_t deadline = hv_timer_update(b->gic, cpu);
    hv_pl031_tick(b->rtc);
    if (b->blk) hv_virtio_blk_poll(b->blk);
    if (b->balloon) hv_virtio_balloon_poll(b->balloon);
    if (b->poll) b->poll(b->poll_opaque);
    hv_dev_unlock(m);
    return deadline;
}

int svm_linux_board_create(SvmLinuxBoard *b, HvMachine *m, HvCpu *cpus, int ncpus,
                           uint64_t ram_size, HvDisk *root_disk, const uint8_t *mac) {
    memset(b, 0, sizeof(*b));
    b->ram_fd = -1;
    b->m = m;
    b->cpus = cpus;
    b->ncpus = ncpus < 1 ? 1 : (ncpus > HV_MAX_CPUS ? HV_MAX_CPUS : ncpus);
    b->ram_size = ALIGN_UP(ram_size, 0x200000ull); /* 2 MB aligned */

    b->ram = MAP_FAILED;
#ifdef __APPLE__
    if (!getenv("SVM_RAM_NO_LEDGER")) {
        uint8_t *p = alloc_no_footprint(b->ram_size);
        if (p) b->ram = p;
    }
#endif
    const char *ram_file = getenv("SVM_RAM_FILE");
    if (b->ram == MAP_FAILED && ram_file && *ram_file) {
        int fd = open(ram_file, O_RDWR | O_CREAT | O_TRUNC, 0600);
        if (fd >= 0) {
            unlink(ram_file);
            if (ftruncate(fd, (off_t)b->ram_size) == 0)
                b->ram = mmap(NULL, b->ram_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (b->ram != MAP_FAILED) b->ram_fd = fd;
            else close(fd);
        }
    }
    if (b->ram == MAP_FAILED)
        b->ram = mmap(NULL, b->ram_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (b->ram == MAP_FAILED) return -1;

    hv_machine_add_ram(m, SVM_RAM_BASE, b->ram_size, b->ram, 0);

    b->gic = hv_gicv3_create(m, SVM_GIC_DIST_BASE, SVM_GIC_REDIST_BASE);
    b->uart = hv_pl011_create(m, b->gic, SVM_UART_BASE, 32 + SVM_SPI_UART);
    b->rtc = hv_pl031_create(m, b->gic, SVM_RTC_BASE, 32 + SVM_SPI_RTC);
    b->pcie = hv_pcie_create(m, b->gic, SVM_PCIE_ECAM_BASE, SVM_PCIE_ECAM_SIZE,
                             SVM_PCIE_MMIO_BASE, SVM_PCIE_MMIO_SIZE, 32 + SVM_SPI_PCIE_BASE);

    if (root_disk) {
        b->blk = hv_virtio_blk_create(m, b->pcie, root_disk, HV_VBLK_PLAIN);
        if (!b->blk) return -1;
    }
    if (mac) {
        b->net = hv_virtio_net_create(m, b->pcie, mac);
    }

    m->tick = board_tick;
    m->tick_opaque = b;
    cpus[0].m = m;
    return 0;
}

static int read_file_into(const char *path, uint8_t *dst, size_t max_len, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return -1;
    }
    long sz = ftell(f);
    if (sz <= 0 || (size_t)sz > max_len) {
        fclose(f);
        return -1;
    }
    rewind(f);
    if (fread(dst, 1, (size_t)sz, f) != (size_t)sz) {
        fclose(f);
        return -1;
    }
    fclose(f);
    *out_len = (size_t)sz;
    return 0;
}

static uint32_t rd32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64_le(const uint8_t *p) {
    return (uint64_t)rd32_le(p) | ((uint64_t)rd32_le(p + 4) << 32);
}

int svm_linux_board_load(SvmLinuxBoard *b, const SvmLinuxLoadParams *p, char *err, size_t errlen) {
    if (!p || !p->kernel_path) {
        if (err && errlen) snprintf(err, errlen, "kernel path is required");
        return -1;
    }

    /* Peek ARM64 Linux Image 64-byte header */
    uint8_t hdr[64];
    FILE *kf = fopen(p->kernel_path, "rb");
    if (!kf) {
        if (err && errlen) snprintf(err, errlen, "cannot open kernel '%s': %s", p->kernel_path, strerror(errno));
        return -1;
    }
    if (fread(hdr, 1, sizeof(hdr), kf) != sizeof(hdr)) {
        fclose(kf);
        if (err && errlen) snprintf(err, errlen, "kernel image too small");
        return -1;
    }
    fclose(kf);

    uint64_t text_offset = 0x80000ull;
    uint64_t image_size = 0;
    if (rd32_le(hdr + 56) == ARM64_IMAGE_MAGIC) {
        text_offset = rd64_le(hdr + 8);
        image_size = rd64_le(hdr + 16);
        if (text_offset == 0) text_offset = 0x80000ull;
    }

    if (text_offset >= b->ram_size) {
        if (err && errlen) snprintf(err, errlen, "kernel text_offset exceeds RAM size");
        return -1;
    }

    size_t klen = 0;
    if (read_file_into(p->kernel_path, b->ram + text_offset, b->ram_size - text_offset, &klen) != 0) {
        if (err && errlen) snprintf(err, errlen, "failed to load kernel into guest RAM");
        return -1;
    }
    if (image_size < klen) image_size = klen;
    b->kernel_entry_pa = SVM_RAM_BASE + text_offset;

    /* Place initrd safely past kernel effective image_size, 16KB-aligned */
    uint64_t cursor = ALIGN_UP(text_offset + image_size + 0x200000ull, 0x200000ull);
    uint64_t initrd_start = 0, initrd_end = 0;
    if (p->initrd_path && *p->initrd_path) {
        if (cursor >= b->ram_size) {
            if (err && errlen) snprintf(err, errlen, "not enough RAM for initrd");
            return -1;
        }
        size_t rlen = 0;
        if (read_file_into(p->initrd_path, b->ram + cursor, b->ram_size - cursor, &rlen) != 0) {
            if (err && errlen) snprintf(err, errlen, "failed to load initrd '%s'", p->initrd_path);
            return -1;
        }
        initrd_start = SVM_RAM_BASE + cursor;
        initrd_end = initrd_start + rlen;
        cursor = ALIGN_UP(cursor + rlen + 0x10000ull, 0x200000ull);
    }

    /* Place FDT at a 2MB-aligned offset (ARM64 boot protocol recommends <= 2MB blob, 8-byte aligned) */
    uint64_t dtb_off = cursor;
    if (dtb_off + 0x20000ull > b->ram_size) {
        if (err && errlen) snprintf(err, errlen, "not enough RAM for FDT");
        return -1;
    }

    SvmFdtConfig fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    fcfg.ram_base = SVM_RAM_BASE;
    fcfg.ram_size = b->ram_size;
    fcfg.ncpus = b->ncpus;
    fcfg.gic_dist_base = SVM_GIC_DIST_BASE;
    fcfg.gic_dist_size = SVM_GIC_DIST_SIZE;
    fcfg.gic_redist_base = SVM_GIC_REDIST_BASE;
    fcfg.gic_redist_size = (uint64_t)b->ncpus * SVM_GIC_REDIST_STRIDE;
    fcfg.uart_base = SVM_UART_BASE;
    fcfg.uart_spi = SVM_SPI_UART;
    fcfg.rtc_base = SVM_RTC_BASE;
    fcfg.rtc_spi = SVM_SPI_RTC;
    fcfg.pcie_ecam_base = SVM_PCIE_ECAM_BASE;
    fcfg.pcie_ecam_size = SVM_PCIE_ECAM_SIZE;
    fcfg.pcie_mmio_base = SVM_PCIE_MMIO_BASE;
    fcfg.pcie_mmio_size = SVM_PCIE_MMIO_SIZE;
    fcfg.pcie_spi_base = SVM_SPI_PCIE_BASE;
    fcfg.initrd_start = initrd_start;
    fcfg.initrd_end = initrd_end;
    fcfg.bootargs = (p->cmdline && *p->cmdline) ? p->cmdline : "console=ttyAMA0 earlycon=pl011,0x09000000";

    int dtb_size = svm_fdt_build(b->ram + dtb_off, 0x20000u, &fcfg);
    if (dtb_size < 0) {
        if (err && errlen) snprintf(err, errlen, "failed to build FDT");
        return -1;
    }
    b->dtb_pa = SVM_RAM_BASE + dtb_off;
    return 0;
}

void svm_linux_board_reset_cpus(SvmLinuxBoard *b) {
    b->m->cntvoff = hv_counter();
    for (int i = 0; i < b->ncpus; i++) {
        HvCpu *c = &b->cpus[i];
        hv_cpu_reset_index(c, b->m, (uint32_t)i);
        c->mpidr = 0x80000000u | (uint32_t)i;
        c->el = 1;
        c->spsel = 1;
        c->daif = 0x3c0; /* D, A, I, F masked */
        if (i == 0) {
            c->pc = b->kernel_entry_pa;
            c->x[0] = b->dtb_pa;
            c->x[1] = 0;
            c->x[2] = 0;
            c->x[3] = 0;
            c->off = 0;
        } else {
            c->pc = 0;
            c->off = 1; /* Secondary CPUs boot via PSCI CPU_ON */
        }
    }
}

void svm_linux_board_destroy(SvmLinuxBoard *b) {
    if (!b) return;
    hv_virtio_blk_destroy(b->blk);
    free(b->balloon);
    free(b->net);
    free(b->pcie);
    free(b->rtc);
    free(b->uart);
    if (b->gic) {
        pthread_mutex_destroy(&b->gic->mu);
        free(b->gic);
    }
    if (b->ram && b->ram != MAP_FAILED) munmap(b->ram, b->ram_size);
    if (b->ram_fd >= 0) close(b->ram_fd);
    memset(b, 0, sizeof(*b));
    b->ram_fd = -1;
}
