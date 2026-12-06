#ifndef SWIFTVM_IOS_BRIDGE_H
#define SWIFTVM_IOS_BRIDGE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*SvmIosUartCallback)(const uint8_t *bytes, size_t len);
typedef void (*SvmIosExitCallback)(int reason, const char *reason_name);

/* Starts the ARM64 Linux VM inside an iOS app.
   jit_rx / jit_rw: split-mapped JIT region provided by StikJIT, StikDebug, TrollStore, or jailbreak.
   Returns 0 on success, -1 on failure (with error written to err_buf). */
int svm_ios_start(const char *kernel_path,
                  const char *initrd_path,
                  const char *disk_path,
                  const char *cmdline,
                  uint64_t ram_mb,
                  int ncpus,
                  void *jit_rx,
                  void *jit_rw,
                  size_t jit_bytes,
                  SvmIosUartCallback on_uart,
                  SvmIosExitCallback on_exit,
                  char *err_buf,
                  size_t err_len);

/* Sends UTF-8 bytes from the iOS terminal UI to guest PL011 UART. */
void svm_ios_send_uart(const uint8_t *bytes, size_t len);

/* Stops and destroys the running VM. */
void svm_ios_stop(void);

#ifdef __cplusplus
}
#endif

#endif
