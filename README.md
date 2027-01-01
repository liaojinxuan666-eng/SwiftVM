# SwiftVM

面向 iOS 与 Apple Silicon macOS 的轻量级全系统 ARM64 Linux 虚拟机，基于 **ARM64→ARM64 原生 1:1 动态二进制翻译（DBT）+ 16KB 内联软件 TLB**（核心翻译引擎与外设基础剥离自 [Henge](https://github.com/Leviidev/Henge)，GPL-2.0-or-later），无需 Hypervisor.framework、无需 QEMU。

## 目录结构

- `core/` — ARM64→ARM64 1:1 翻译器、16KB 内联软件 TLB、访存分组（Group）、Hot/Cold 块分离、PSCI 1.0 (HVC)、异常与系统寄存器模拟
- `devices/` — 标准 ARM64 Linux `virt` 外设：GICv3、ARM Generic Timer、PL011 UART、PL031 RTC、PCIe ECAM、VirtIO Block / Net / Balloon
- `board/` — **SwiftVM 新增**：零依赖 FDT v17 设备树构造器（`fdt.c`）与 ARM64 Linux `Image` 引导主板（`linux_board.c`），包含 iOS `LEDGER_NO_FOOTPRINT` 绕过 Jetsam 内存限制逻辑
- `host/` — 汇编上下文切换（`enter.S`）、双映射 JIT 区域管理（`jit_region.c`）、磁盘后端（`disk.c`）、多线程运行时（`svm_runtime.c`）与 macOS CLI（`main.c`）
- `ios/` — iOS 应用工程（`project.yml`、`scripts/package_ipa.sh`）、静态库 C 桥接与 JIT 管理（`SwiftVM/SwiftVMBridge.h`、`SwiftVM/Native/`）及 SwiftUI + SwiftTerm 终端界面（`SwiftVM/`）
- `tests/` — FDT 构造器单元测试（`test_fdt.c`）

## 物理内存与中断映射

| 物理地址 | 大小 | 设备 | 中断 |
| :--- | :--- | :--- | :--- |
| `0x08000000` | 64 KB | GICv3 Distributor | — |
| `0x080a0000` | 128 KB × vCPU | GICv3 Redistributors | SGI 0–15, PPI 27(vtimer)/30(ptimer) |
| `0x09000000` | 4 KB | PL011 UART (`ttyAMA0`) | SPI 1 (INTID 33) |
| `0x09010000` | 4 KB | PL031 RTC | SPI 2 (INTID 34) |
| `0x10000000` | ~752 MB | PCIe 32-bit MMIO 窗口 | SPI 32 + slot |
| `0x40000000` | 256 MB | PCIe ECAM 配置空间 | — |
| `0x80000000` | 可配（默认 1 GB） | Guest RAM（内核 / initrd / FDT） | — |

## 编译与运行

### 1. 准备 16KB 页 ARM64 Linux 内核

由于第一阶段复用 16KB 软件 TLB（与 iOS 宿主页一致，速度最快），内核需开启 `CONFIG_ARM64_16K_PAGES=y`（Alpine / Debian / Ubuntu 的标准 ARM64 用户态 rootfs 均可直接运行，无需重编译用户态）：

```bash
# 在 Linux 或 Docker 交叉编译环境下：
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- defconfig
./scripts/config --enable CONFIG_ARM64_16K_PAGES \
                 --enable CONFIG_SERIAL_AMBA_PL011 \
                 --enable CONFIG_SERIAL_AMBA_PL011_CONSOLE \
                 --enable CONFIG_PCI_HOST_GENERIC \
                 --enable CONFIG_VIRTIO_PCI \
                 --enable CONFIG_VIRTIO_BLK \
                 --enable CONFIG_VIRTIO_NET
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- olddefconfig
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- -j$(nproc) Image
```

### 2. 在 Apple Silicon macOS 上编译并试跑

```bash
make test-fdt
make
./build/swiftvm \
  --kernel ./Image \
  --initrd ./initramfs.cpio.gz \
  --disk ./rootfs.img \
  --ram 1024 \
  --cpus 2 \
  --cmdline "console=ttyAMA0 earlycon=pl011,0x09000000 root=/dev/vda rw"
```

按 `Ctrl-A` 再按 `X` 退出虚拟机。

### 3. 编译 iOS 静态库与 IPA / TIPA

```bash
make ios-lib
# 产物: build/ios/libswiftvm.a

# 使用 XcodeGen 打包 IPA 或 TrollStore TIPA：
./ios/scripts/package_ipa.sh
./ios/scripts/package_ipa.sh --trollstore
```

在 Xcode 工程中链接 `build/ios/libswiftvm.a`，将 `ios/SwiftVM/SwiftVMBridge.h` 设为 Bridging Header，由 `ios/SwiftVM/Native/henge-ios-jit.c` 通过 StikDebug / TrollStore / 越狱环境分配双映射 JIT 区域并调用 `svm_ios_start()` 启动。

## 开源协议

GPL-2.0-or-later（继承自 Henge，详见 `LICENSE`）。
