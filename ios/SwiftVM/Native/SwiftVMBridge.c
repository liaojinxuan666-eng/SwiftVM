#include "SwiftVMBridge.h"
#include "svm_runtime.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static SvmInstance *g_vm;
static SvmIosUartCallback g_uart_cb;
static SvmIosExitCallback g_exit_cb;
static HengeDualMapping g_jit_map;

static void ios_uart_tx(void *opaque, uint8_t ch) {
    (void)opaque;
    SvmIosUartCallback cb = g_uart_cb;
    if (cb) cb(&ch, 1);
}

static void ios_on_exit(void *opaque, int reason) {
    (void)opaque;
    SvmIosExitCallback cb = g_exit_cb;
    if (cb) cb(reason, svm_exit_reason_name(reason));
}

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
                  size_t err_len) {
    pthread_mutex_lock(&g_mu);
    if (g_vm) {
        pthread_mutex_unlock(&g_mu);
        if (err_buf && err_len) snprintf(err_buf, err_len, "VM is already running");
        return -1;
    }

    size_t want_jit = jit_bytes ? jit_bytes : (256ull << 20);
    if (!g_jit_map.rx_addr || !g_jit_map.rw_addr) {
        g_jit_map = henge_ios_jit_allocate(want_jit);
        if (!g_jit_map.rx_addr || !g_jit_map.rw_addr) {
            pthread_mutex_unlock(&g_mu);
            if (err_buf && err_len)
                snprintf(err_buf, err_len, "JIT is not enabled (attach StikDebug, TrollStore, or jailbreak)");
            return -1;
        }
    }

    g_uart_cb = on_uart;
    g_exit_cb = on_exit;

    SvmConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.kernel_path = kernel_path;
    cfg.initrd_path = initrd_path;
    cfg.disk_path = disk_path;
    cfg.cmdline = cmdline;
    cfg.ram_mb = ram_mb ? ram_mb : 1024;
    cfg.ncpus = ncpus > 0 ? ncpus : 2;
    cfg.jit_rx = g_jit_map.rx_addr;
    cfg.jit_rw = g_jit_map.rw_addr;
    cfg.jit_bytes = g_jit_map.size;
    cfg.uart_tx = ios_uart_tx;
    cfg.on_exit = ios_on_exit;

    SvmInstance *vm = svm_create(&cfg, err_buf, err_len);
    if (!vm) {
        pthread_mutex_unlock(&g_mu);
        return -1;
    }
    if (svm_start(vm) != 0) {
        svm_destroy(vm);
        if (err_buf && err_len) snprintf(err_buf, err_len, "failed to launch vCPU threads");
        pthread_mutex_unlock(&g_mu);
        return -1;
    }

    g_vm = vm;
    pthread_mutex_unlock(&g_mu);
    return 0;
}

void svm_ios_send_uart(const uint8_t *bytes, size_t len) {
    if (!bytes || !len) return;
    pthread_mutex_lock(&g_mu);
    SvmInstance *vm = g_vm;
    pthread_mutex_unlock(&g_mu);
    if (!vm) return;
    for (size_t i = 0; i < len; i++) svm_uart_send(vm, bytes[i]);
}

void svm_ios_stop(void) {
    pthread_mutex_lock(&g_mu);
    SvmInstance *vm = g_vm;
    g_vm = NULL;
    pthread_mutex_unlock(&g_mu);
    if (vm) svm_destroy(vm);
}
