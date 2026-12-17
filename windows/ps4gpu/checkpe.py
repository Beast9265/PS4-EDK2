#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Check that an lld-link kernel driver image is one Windows will load.

Everything here is a way ps4gbe.sys once failed with Code 39 on the PS4, or a
property the upstream driver's own PE gate asks for: a base relocation
directory, the native subsystem, a valid checksum, no section without
attributes, nothing discardable or pageable by accident, no writable code,
and imports only from modules that exist in every Windows 11 kernel.
"""
import struct
import sys

ALLOWED_IMPORTS = {"ntoskrnl.exe", "hal.dll", "cng.sys"}
DISCARDABLE, NOT_PAGED, EXECUTE, READ, WRITE = 0x02000000, 0x08000000, 0x20000000, 0x40000000, 0x80000000


def main(path):
    data = open(path, "rb").read()
    errors = []
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    if data[:2] != b"MZ" or data[pe:pe + 4] != b"PE\0\0":
        sys.exit(f"{path}: not a PE image")
    machine, nsections, _, _, _, optsize, _ = struct.unpack_from("<HHIIIHH", data, pe + 4)
    opt = pe + 24
    if machine != 0x8664 or struct.unpack_from("<H", data, opt)[0] != 0x20B:
        errors.append("not an x64 PE32+ image")
    stored_sum = struct.unpack_from("<I", data, opt + 64)[0]
    subsystem = struct.unpack_from("<H", data, opt + 68)[0]
    if subsystem != 1:
        errors.append(f"subsystem {subsystem}, not native (1)")
    dirs = [struct.unpack_from("<II", data, opt + 112 + 8 * i) for i in range(16)]
    if dirs[5][0] == 0 or dirs[5][1] == 0:
        errors.append("no base relocation directory")

    # The checksum the kernel verifies: 16-bit one's complement sum with the field as zero, plus the length.
    body = bytearray(data)
    body[opt + 64:opt + 68] = b"\0\0\0\0"
    if len(body) % 2:
        body.append(0)
    total = sum(struct.unpack_from(f"<{len(body) // 2}H", body))
    while total >> 16:
        total = (total & 0xFFFF) + (total >> 16)
    if stored_sum != total + len(data):
        errors.append(f"checksum 0x{stored_sum:X}, computed 0x{total + len(data):X}")

    sections = []
    for i in range(nsections):
        at = opt + optsize + 40 * i
        name = data[at:at + 8].rstrip(b"\0").decode()
        vsize, va, rsize, raw = struct.unpack_from("<IIII", data, at + 8)
        flags = struct.unpack_from("<I", data, at + 36)[0]
        sections.append((name, va, vsize, raw, rsize, flags))
        attrs = "".join(c for c, bit in (("R", READ), ("W", WRITE), ("X", EXECUTE)) if flags & bit)
        attrs += " discardable" if flags & DISCARDABLE else ""
        attrs += "" if flags & NOT_PAGED else " pageable"
        print(f"  {name:8} rva 0x{va:06X} size 0x{vsize:06X} {attrs}")
        if not flags & READ:
            errors.append(f"section {name} has no read attribute (0x{flags:08X})")
        if flags & WRITE and flags & EXECUTE:
            errors.append(f"section {name} is writable and executable")
        if flags & DISCARDABLE and name not in (".reloc", "INIT"):
            errors.append(f"section {name} is discardable")
        if not flags & NOT_PAGED and not flags & DISCARDABLE and not name.startswith("PAGE"):
            errors.append(f"section {name} is pageable")

    def offset(rva):
        for _, va, vsize, raw, rsize, _ in sections:
            if va <= rva < va + max(vsize, rsize):
                return raw + rva - va
        raise ValueError(f"rva 0x{rva:X} is in no section")

    def text(rva):
        at = offset(rva)
        return data[at:data.index(b"\0", at)].decode()

    imports = {}
    at = offset(dirs[1][0]) if dirs[1][0] else None
    while at is not None:
        lookup, _, _, name, thunk = struct.unpack_from("<IIIII", data, at)
        if not name:
            break
        entry, names = offset(lookup or thunk), []
        while True:
            value = struct.unpack_from("<Q", data, entry)[0]
            if not value:
                break
            names.append(f"#{value & 0xFFFF}" if value >> 63 else text((value & 0x7FFFFFFF) + 2))
            entry += 8
        imports[text(name)] = names
        at += 20
    for dll, names in sorted(imports.items()):
        print(f"  imports {dll}: {len(names)}")
        if dll.lower() not in ALLOWED_IMPORTS:
            errors.append(f"imports from {dll}: {', '.join(names)}")
        if dll.lower() != "ntoskrnl.exe":
            print(f"    {' '.join(names)}")
    for bad in ("memset", "memcpy", "memmove", "memcmp"):
        if any(bad in names for names in imports.values()):
            errors.append(f"{bad} is imported, crt.c must supply it")

    for error in errors:
        print(f"checkpe: {path}: {error}", file=sys.stderr)
    print(f"  {'FAILED' if errors else 'ok'}: native x64, relocations 0x{dirs[5][1]:X} bytes, checksum 0x{stored_sum:X}")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1]))
