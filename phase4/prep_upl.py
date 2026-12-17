#!/usr/bin/env python3
"""Pre-load an EDK2 Universal Payload ELF for a fixed physical base.

Lays out the PT_LOAD segments as a flat image, applies the R_X86_64_RELATIVE
entries from the `.rela` section for BASE, and extracts the `.upld.*` FV
sections, so the PS4-side loader only has to memcpy blobs into place.

Usage: prep_upl.py <UniversalPayload.elf> <base> <outdir>
Writes: upl.bin, uefi_fv.bin, bds_fv.bin, upl.h
"""
import os
import struct
import sys

R_X86_64_RELATIVE = 8


def main() -> int:
    path, base, outdir = sys.argv[1], int(sys.argv[2], 0), sys.argv[3]
    d = open(path, "rb").read()
    assert d[:4] == b"\x7fELF" and d[4] == 2, "not ELF64"
    e_entry, e_phoff, e_shoff = struct.unpack_from("<QQQ", d, 0x18)
    e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHHHH", d, 0x36)

    # PT_LOAD segments -> flat image starting at vaddr 0
    loads = []
    for i in range(e_phnum):
        p_type, _flags, p_off, p_vaddr, _pa, p_filesz, p_memsz, _al = struct.unpack_from(
            "<IIQQQQQQ", d, e_phoff + i * e_phentsize)
        if p_type == 1:
            loads.append((p_vaddr, p_off, p_filesz, p_memsz))
    size = max(v + m for v, _, _, m in loads)
    size = (size + 0xFFF) & ~0xFFF
    img = bytearray(size)
    for v, o, fs, _ in loads:
        img[v:v + fs] = d[o:o + fs]

    # sections
    shdrs = []
    for i in range(e_shnum):
        shdrs.append(struct.unpack_from("<IIQQQQIIQQ", d, e_shoff + i * e_shentsize))
    stro = shdrs[e_shstrndx][4]

    def name(sh):
        n = sh[0]
        return d[stro + n:d.index(b"\0", stro + n)].decode()

    nrel = 0
    blobs = {}
    for sh in shdrs:
        n = name(sh)
        off, sz, entsize = sh[4], sh[5], sh[9]
        if n == ".rela":
            for k in range(sz // entsize):
                r_off, r_info, r_add = struct.unpack_from("<QQq", d, off + k * entsize)
                if (r_info & 0xFFFFFFFF) != R_X86_64_RELATIVE:
                    raise SystemExit(f"unsupported reloc type {r_info & 0xffffffff}")
                struct.pack_into("<Q", img, r_off, base + r_add)
                nrel += 1
        elif n.startswith(".upld.") and n != ".upld_info":
            blobs[n[len(".upld."):]] = d[off:off + sz]

    os.makedirs(outdir, exist_ok=True)
    open(os.path.join(outdir, "upl.bin"), "wb").write(img)
    for k, v in blobs.items():
        open(os.path.join(outdir, f"{k}.bin"), "wb").write(v)
    with open(os.path.join(outdir, "upl.h"), "w") as f:
        f.write(f"#define UPL_BASE 0x{base:x}ULL\n")
        f.write(f"#define UPL_ENTRY_OFF 0x{e_entry:x}ULL\n")
        f.write(f"#define UPL_IMAGE_SIZE 0x{size:x}ULL\n")
        cs = 0
        for b in img:
            cs = (cs * 31 + b) & 0xFFFFFFFFFFFFFFFF
        f.write(f"#define UPL_CHECKSUM 0x{cs:x}ULL\n")
    print(f"image {size:#x} bytes, entry +{e_entry:#x}, {nrel} relocs, "
          + ", ".join(f"{k}={len(v):#x}" for k, v in blobs.items()))
    return 0


if __name__ == "__main__":
    sys.exit(main())
