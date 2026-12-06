#!/usr/bin/env python3
"""Generate a minimal ARM64 Linux Image smoke test for SwiftVM.

Boots at EL1, writes 'SWIFTVM_OK\\n' to PL011 UART (0x09000000),
and triggers PSCI 1.0 SYSTEM_OFF (0x84000008) via HVC #0.
"""
import struct
import sys


def movz_w(rd: int, imm16: int) -> int:
    return 0x52800000 | ((imm16 & 0xFFFF) << 5) | (rd & 31)


def movz_x(rd: int, imm16: int, shift: int = 0) -> int:
    hw = shift // 16
    return 0xD2800000 | (hw << 21) | ((imm16 & 0xFFFF) << 5) | (rd & 31)


def movk_x(rd: int, imm16: int, shift: int = 0) -> int:
    hw = shift // 16
    return 0xF2800000 | (hw << 21) | ((imm16 & 0xFFFF) << 5) | (rd & 31)


def str_w_uoff(rt: int, rn: int, uimm12: int = 0) -> int:
    return 0xB9000000 | ((uimm12 & 0xFFF) << 10) | ((rn & 31) << 5) | (rt & 31)


def build_smoke_image(out_path: str) -> None:
    # 64-byte ARM64 Linux Image header
    header = bytearray(64)
    struct.pack_into("<I", header, 0x00, 0x14000010)  # b +0x40 (skip header)
    struct.pack_into("<I", header, 0x04, 0xD503201F)  # nop
    struct.pack_into("<Q", header, 0x08, 0x00080000)  # text_offset
    struct.pack_into("<Q", header, 0x10, 0x00010000)  # image_size (64 KB)
    struct.pack_into("<I", header, 0x38, 0x644D5241)  # magic "ARM\x64"

    code = [
        movz_x(1, 0x0900, 16),  # x1 = 0x09000000 (PL011 UARTDR)
    ]
    for ch in b"SWIFTVM_OK\n":
        code.append(movz_w(2, ch))
        code.append(str_w_uoff(2, 1, 0))

    # PSCI SYSTEM_OFF (0x84000008) over HVC #0
    code.extend([
        movz_x(0, 0x0008, 0),
        movk_x(0, 0x8400, 16),
        0xD4000002,  # hvc #0
        0x14000000,  # b .
    ])

    payload = bytes(header) + b"".join(struct.pack("<I", insn) for insn in code)
    with open(out_path, "wb") as f:
        f.write(payload)


if __name__ == "__main__":
    dest = sys.argv[1] if len(sys.argv) > 1 else "build/smoke_Image"
    build_smoke_image(dest)
    print(f"wrote {dest}")
