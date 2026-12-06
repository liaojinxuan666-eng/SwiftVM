#include "svm_runtime.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifdef __APPLE__
#include <pthread/qos.h>
#endif

#include "dispatch.h"
#include "disk.h"
#include "linux_board.h"
#include "machine.h"
#include "net_nat.h"

struct SvmInstance {
    HvMachine m;
    HvCpu cpus[HV_MAX_CPUS];
    SvmLinuxBoard board;
    HvDisk disk;
    SvmNetNat *nat;
    int has_disk;
    int ncpus;

    SvmExitCb on_exit;
    void *exit_opaque;

    pthread_t cpu_threads[HV_MAX_CPUS];
    int cpu_started[HV_MAX_CPUS];
    pthread_t kicker_thread;
    int kicker_started;
    _Atomic int kicker_stop;

    int exit_reason;
};

typedef struct {
    SvmInstance *vm;
    int index;
} CpuThreadArg;

static void *kicker_main(void *arg) {
    SvmInstance *vm = arg;
    struct timespec ts = {.tv_sec = 0, .tv_nsec = 1000000L}; /* 1 ms */
    while (!atomic_load_explicit(&vm->kicker_stop, memory_order_relaxed)) {
        nanosleep(&ts, NULL);
        if (atomic_load_explicit(&vm->kicker_stop, memory_order_relaxed)) break;
        hv_machine_kick_all(&vm->m);
    }
    return NULL;
}

static void *cpu_main(void *arg) {
    CpuThreadArg a = *(CpuThreadArg *)arg;
    free(arg);
    SvmInstance *vm = a.vm;
    HvCpu *cpu = &vm->cpus[a.index];

#ifdef __APPLE__
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif

    hv_fp_enter(cpu);
    int reason = hv_run(cpu);
    hv_fp_leave(cpu);

    if (a.index == 0) {
        vm->exit_reason = reason;
        hv_machine_halt(&vm->m, HV_HALT_HOST);
        atomic_store_explicit(&vm->kicker_stop, 1, memory_order_release);
        if (vm->has_disk) hv_disk_flush(&vm->disk);
        if (vm->on_exit) vm->on_exit(vm->exit_opaque, reason);
    }
    return NULL;
}

SvmInstance *svm_create(const SvmConfig *cfg, char *err, size_t errlen) {
    if (!cfg || !cfg->kernel_path) {
        if (err && errlen) snprintf(err, errlen, "kernel_path is required");
        return NULL;
    }

    SvmInstance *vm = calloc(1, sizeof(*vm));
    if (!vm) {
        if (err && errlen) snprintf(err, errlen, "out of memory");
        return NULL;
    }
    vm->disk.fd = -1;
    vm->disk.wfd = -1;
    vm->on_exit = cfg->on_exit;
    vm->exit_opaque = cfg->exit_opaque;

    size_t jit_bytes = cfg->jit_bytes ? cfg->jit_bytes : (256ull << 20);
    int rc;
    if (cfg->jit_rx && cfg->jit_rw)
        rc = hv_machine_init_jit(&vm->m, cfg->jit_rx, cfg->jit_rw, jit_bytes);
    else
        rc = hv_machine_init(&vm->m, jit_bytes);

    if (rc != 0) {
        if (err && errlen) snprintf(err, errlen, "failed to initialize JIT region (%zu MB)", jit_bytes >> 20);
        free(vm);
        return NULL;
    }
    vm->m.log = cfg->log;

    if (cfg->disk_path && *cfg->disk_path) {
        if (hv_disk_open(&vm->disk, cfg->disk_path, 0, cfg->disk_readonly) != 0) {
            if (err && errlen) snprintf(err, errlen, "failed to open disk '%s'", cfg->disk_path);
            hv_machine_free(&vm->m);
            free(vm);
            return NULL;
        }
        vm->has_disk = 1;
    }

    int ncpus = cfg->ncpus > 0 ? cfg->ncpus : 2;
    if (ncpus > HV_MAX_CPUS) ncpus = HV_MAX_CPUS;
    vm->ncpus = ncpus;

    uint64_t ram_mb = cfg->ram_mb ? cfg->ram_mb : 1024;
    static const uint8_t guest_mac[6] = {0x52, 0x54, 0x00, 0x12, 0x34, 0x56};
    if (svm_linux_board_create(&vm->board, &vm->m, vm->cpus, ncpus, ram_mb << 20,
                               vm->has_disk ? &vm->disk : NULL, guest_mac) != 0) {
        if (err && errlen) snprintf(err, errlen, "failed to create Linux virt board (%llu MB RAM)",
                                    (unsigned long long)ram_mb);
        if (vm->has_disk) hv_disk_close(&vm->disk);
        hv_machine_free(&vm->m);
        free(vm);
        return NULL;
    }

    if (vm->board.net) {
        vm->nat = svm_net_nat_create(&vm->m, vm->board.net);
        vm->board.poll = svm_net_nat_deliver;
        vm->board.poll_opaque = vm->nat;
    }

    if (cfg->uart_tx && vm->board.uart) {
        vm->board.uart->output = cfg->uart_tx;
        vm->board.uart->output_opaque = cfg->uart_opaque;
    }

    SvmLinuxLoadParams lp = {
        .kernel_path = cfg->kernel_path,
        .initrd_path = cfg->initrd_path,
        .cmdline = cfg->cmdline,
    };
    if (svm_linux_board_load(&vm->board, &lp, err, errlen) != 0) {
        svm_net_nat_destroy(vm->nat);
        svm_linux_board_destroy(&vm->board);
        if (vm->has_disk) hv_disk_close(&vm->disk);
        hv_machine_free(&vm->m);
        free(vm);
        return NULL;
    }

    svm_linux_board_reset_cpus(&vm->board);
    return vm;
}

int svm_start(SvmInstance *vm) {
    if (!vm) return -1;

    atomic_store_explicit(&vm->kicker_stop, 0, memory_order_release);
    if (pthread_create(&vm->kicker_thread, NULL, kicker_main, vm) == 0)
        vm->kicker_started = 1;

    for (int i = vm->ncpus - 1; i >= 0; i--) {
        CpuThreadArg *a = malloc(sizeof(*a));
        if (!a) return -1;
        a->vm = vm;
        a->index = i;
        if (pthread_create(&vm->cpu_threads[i], NULL, cpu_main, a) != 0) {
            free(a);
            svm_stop(vm);
            return -1;
        }
        vm->cpu_started[i] = 1;
    }
    return 0;
}

void svm_uart_send(SvmInstance *vm, uint8_t ch) {
    if (!vm || !vm->board.uart) return;
    hv_dev_lock(&vm->m);
    hv_pl011_receive(vm->board.uart, ch);
    hv_dev_unlock(&vm->m);
    hv_machine_wake(&vm->m);
}

int svm_wait(SvmInstance *vm) {
    if (!vm) return -1;
    if (vm->cpu_started[0]) {
        pthread_join(vm->cpu_threads[0], NULL);
        vm->cpu_started[0] = 0;
    }
    svm_stop(vm);
    return vm->exit_reason;
}

void svm_stop(SvmInstance *vm) {
    if (!vm) return;
    hv_machine_halt(&vm->m, HV_HALT_HOST);
    atomic_store_explicit(&vm->kicker_stop, 1, memory_order_release);
    for (int i = 0; i < vm->ncpus; i++) {
        if (vm->cpu_started[i]) {
            pthread_join(vm->cpu_threads[i], NULL);
            vm->cpu_started[i] = 0;
        }
    }
    if (vm->kicker_started) {
        pthread_join(vm->kicker_thread, NULL);
        vm->kicker_started = 0;
    }
}

void svm_destroy(SvmInstance *vm) {
    if (!vm) return;
    svm_stop(vm);
    svm_net_nat_destroy(vm->nat);
    vm->nat = NULL;
    svm_linux_board_destroy(&vm->board);
    if (vm->has_disk) hv_disk_close(&vm->disk);
    hv_machine_free(&vm->m);
    free(vm);
}

const char *svm_exit_reason_name(int reason) {
    switch (reason) {
    case HV_EXIT_HALT: return "halt";
    case HV_EXIT_WFI: return "wfi";
    case HV_EXIT_UNSUPPORTED: return "unsupported";
    case HV_EXIT_FAULT_LOOP: return "fault-loop";
    default: return "other";
    }
}
