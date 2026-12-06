#include "svm_runtime.h"

#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

static struct termios saved_tio;
static int raw_enabled;
static _Atomic int stdin_stop;

static void restore_term(void) {
    if (raw_enabled) {
        tcsetattr(STDIN_FILENO, TCSANOW, &saved_tio);
        raw_enabled = 0;
    }
}

static void enable_raw_term(void) {
    if (!isatty(STDIN_FILENO)) return;
    if (tcgetattr(STDIN_FILENO, &saved_tio) != 0) return;
    struct termios raw = saved_tio;
    cfmakeraw(&raw);
    raw.c_oflag |= OPOST | ONLCR;
    if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) == 0) {
        raw_enabled = 1;
        atexit(restore_term);
    }
}

static void uart_tx(void *opaque, uint8_t ch) {
    (void)opaque;
    (void)write(STDOUT_FILENO, &ch, 1);
}

static void *stdin_reader(void *arg) {
    SvmInstance *vm = arg;
    int ctrl_a = 0;
    uint8_t ch;
    while (!atomic_load_explicit(&stdin_stop, memory_order_relaxed)) {
        ssize_t n = read(STDIN_FILENO, &ch, 1);
        if (n <= 0) break;
        if (ctrl_a) {
            ctrl_a = 0;
            if (ch == 'x' || ch == 'X') {
                fprintf(stderr, "\r\n[swiftvm] Ctrl-A X: stopping VM\r\n");
                svm_stop(vm);
                break;
            }
            if (ch == 0x01) {
                svm_uart_send(vm, 0x01);
                continue;
            }
        }
        if (ch == 0x01) {
            ctrl_a = 1;
            continue;
        }
        svm_uart_send(vm, ch);
    }
    return NULL;
}

static void usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s --kernel <Image> [options]\n"
            "  --kernel <path>    Uncompressed ARM64 Linux Image (CONFIG_ARM64_16K_PAGES=y)\n"
            "  --initrd <path>    Optional initramfs cpio(.gz)\n"
            "  --disk <path>      Optional raw VirtIO block disk image\n"
            "  --ro               Mount disk read-only\n"
            "  --ram <MB>         Guest RAM in MB (default: 1024)\n"
            "  --cpus <N>         Number of vCPUs 1..8 (default: 2)\n"
            "  --cmdline <str>    Kernel bootargs\n"
            "  --log              Enable verbose VM logs\n"
            "\nPress Ctrl-A then X to exit.\n",
            prog);
}

int main(int argc, char **argv) {
    SvmConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.ram_mb = 1024;
    cfg.ncpus = 2;
    cfg.uart_tx = uart_tx;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--kernel") && i + 1 < argc) cfg.kernel_path = argv[++i];
        else if (!strcmp(argv[i], "--initrd") && i + 1 < argc) cfg.initrd_path = argv[++i];
        else if (!strcmp(argv[i], "--disk") && i + 1 < argc) cfg.disk_path = argv[++i];
        else if (!strcmp(argv[i], "--ro")) cfg.disk_readonly = 1;
        else if (!strcmp(argv[i], "--ram") && i + 1 < argc) cfg.ram_mb = (uint64_t)strtoull(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--cpus") && i + 1 < argc) cfg.ncpus = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--cmdline") && i + 1 < argc) cfg.cmdline = argv[++i];
        else if (!strcmp(argv[i], "--log")) cfg.log = 1;
        else {
            usage(argv[0]);
            return 1;
        }
    }

    if (!cfg.kernel_path) {
        usage(argv[0]);
        return 1;
    }

    char err[256] = {0};
    SvmInstance *vm = svm_create(&cfg, err, sizeof(err));
    if (!vm) {
        fprintf(stderr, "swiftvm: %s\n", err);
        return 1;
    }

    enable_raw_term();
    if (svm_start(vm) != 0) {
        restore_term();
        fprintf(stderr, "swiftvm: failed to start vCPUs\n");
        svm_destroy(vm);
        return 1;
    }

    pthread_t in_th;
    int has_in = 0;
    if (isatty(STDIN_FILENO)) {
        if (pthread_create(&in_th, NULL, stdin_reader, vm) == 0) has_in = 1;
    }

    int reason = svm_wait(vm);
    atomic_store_explicit(&stdin_stop, 1, memory_order_release);
    restore_term();
    if (has_in) pthread_cancel(in_th);
    fprintf(stderr, "\n[swiftvm] exited (%s)\n", svm_exit_reason_name(reason));
    svm_destroy(vm);
    return 0;
}
