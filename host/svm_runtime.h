#ifndef SWIFTVM_RUNTIME_H
#define SWIFTVM_RUNTIME_H

#include <stddef.h>
#include <stdint.h>

typedef void (*SvmUartTxCb)(void *opaque, uint8_t ch);
typedef void (*SvmExitCb)(void *opaque, int reason);

typedef struct SvmConfig {
    const char *kernel_path;   /* Required: uncompressed ARM64 Linux Image */
    const char *initrd_path;   /* Optional: initramfs.cpio.gz */
    const char *disk_path;     /* Optional: raw VirtIO block disk image */
    int disk_readonly;
    const char *cmdline;       /* Optional: defaults to console=ttyAMA0 earlycon=... */
    uint64_t ram_mb;           /* Defaults to 1024 MB */
    int ncpus;                 /* 1..HV_MAX_CPUS, defaults to 2 */
    int log;                   /* Verbose machine logging */

    /* Optional pre-allocated split JIT region (for iOS StikJIT / StikDebug / TrollStore). */
    void *jit_rx;
    void *jit_rw;
    size_t jit_bytes;          /* Defaults to 256 MB */

    SvmUartTxCb uart_tx;
    void *uart_opaque;
    SvmExitCb on_exit;
    void *exit_opaque;
} SvmConfig;

typedef struct SvmInstance SvmInstance;

/* Creates and boots a SwiftVM Linux instance. Returns NULL on error (reason in err). */
SvmInstance *svm_create(const SvmConfig *cfg, char *err, size_t errlen);

/* Starts all vCPU threads and the 1ms timer kicker. Returns 0 on success. */
int svm_start(SvmInstance *vm);

/* Feeds one byte from host terminal/UI into guest PL011 UART RX FIFO. */
void svm_uart_send(SvmInstance *vm, uint8_t ch);

/* Requests clean stop and joins all worker threads. */
void svm_stop(SvmInstance *vm);

/* Releases all resources (borrowed iOS JIT memory is not unmapped). */
void svm_destroy(SvmInstance *vm);

/* Blocks until CPU 0 exits (useful for CLI runners). Returns HV_EXIT_* reason. */
int svm_wait(SvmInstance *vm);

const char *svm_exit_reason_name(int reason);

#endif
