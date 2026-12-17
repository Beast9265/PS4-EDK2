#!/usr/bin/env python3
"""Wrap a flat 64-bit binary (entry at +0x200) into a minimal bzImage.

Only the fields a kexec-style loader reads are filled in; there is no
real-mode setup code, so this image cannot be booted by a BIOS/QEMU -kernel.

Usage: mkbzimage.py <payload.bin> <bss_end> <out bzImage>
"""
import struct
import sys

SETUP_SECTS = 1  # boot sector + 1 setup sector = 1024 bytes


def main() -> int:
    src, bss_end, out = sys.argv[1], int(sys.argv[2], 0), sys.argv[3]
    pm = open(src, "rb").read()
    pm += b"\0" * (-len(pm) % 16)

    setup = bytearray((SETUP_SECTS + 1) * 512)

    def put(off, fmt, val):
        struct.pack_into("<" + fmt, setup, off, val)

    init_size = (max(bss_end, len(pm)) + 0xFFFF) & ~0xFFF

    put(0x1F1, "B", SETUP_SECTS)       # setup_sects
    put(0x1F4, "I", len(pm) // 16)     # syssize (16-byte paragraphs)
    put(0x1FE, "H", 0xAA55)            # boot_flag
    setup[0x200:0x202] = b"\xeb\x66"   # jump (unused)
    setup[0x202:0x206] = b"HdrS"       # header magic
    put(0x206, "H", 0x020F)            # boot protocol 2.15
    put(0x211, "B", 0x01)              # loadflags: LOADED_HIGH
    put(0x214, "I", 0x100000)          # code32_start
    put(0x230, "I", 0x200000)          # kernel_alignment
    put(0x234, "B", 1)                 # relocatable_kernel
    put(0x235, "B", 21)                # min_alignment (2 MiB)
    put(0x236, "H", 0x0001)            # xloadflags: XLF_KERNEL_64
    put(0x238, "I", 2047)              # cmdline_size
    put(0x258, "Q", 0x1000000)         # pref_address
    put(0x260, "I", init_size)         # init_size

    with open(out, "wb") as f:
        f.write(setup)
        f.write(pm)
    print(f"{out}: setup {len(setup)} + pm {len(pm)} bytes, init_size {init_size:#x}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
