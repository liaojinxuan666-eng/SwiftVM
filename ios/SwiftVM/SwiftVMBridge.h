#ifndef SWIFTVM_BRIDGE_H
#define SWIFTVM_BRIDGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "Native/henge-ios-jit.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*SvmIosUartCallback)(const uint8_t *bytes, size_t len);
typedef void (*SvmIosExitCallback)(int reason, const char *reason_name);

/* Starts the ARM64 Linux VM using the prewarmed dual-mapped JIT region (from henge-ios-jit). */
int svm_ios_start(const char *kernel_path,
                  const char *initrd_path,
                  const char *disk_path,
                  const char *cmdline,
                  uint64_t ram_mb,
                  int ncpus,
                  size_t jit_bytes,
                  SvmIosUartCallback on_uart,
                  SvmIosExitCallback on_exit,
                  char *err_buf,
                  size_t err_len);

/* Sends UTF-8 bytes from the iOS console UI into guest PL011 UART. */
void svm_ios_send_uart(const uint8_t *bytes, size_t len);

/* Stops and destroys the active VM (keeps the prewarmed JIT mapping alive for reuse). */
void svm_ios_stop(void);

#ifdef __cplusplus
}
#endif

#endif
