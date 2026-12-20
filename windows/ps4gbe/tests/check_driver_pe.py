#!/usr/bin/env python3
"""Reject malformed kernel PE sections before a driver test package is made.

The Baikal glue 1.0.0.0 image had a memset_ function-override metadata
section (RVA 0x7000, characteristics 0), precisely where the PS4 crashed
with bugcheck 1a/101b. Do not treat successful linking as loadability.
"""
import struct
import sys
from pathlib import Path

READ = 0x40000000
WRITE = 0x80000000
EXEC = 0x20000000
CODE = 0x20
MEM = READ | WRITE | EXEC

def check_image(data):
    if len(data) < 0x40 or data[:2] != b'MZ':
        raise ValueError("not an MZ image")
    pe = struct.unpack_from('<I', data, 0x3c)[0]
    if pe + 24 > len(data) or data[pe:pe+4] != b'PE\0\0':
        raise ValueError("invalid PE header")
    machine, count = struct.unpack_from('<HH', data, pe+4)
    opt_size = struct.unpack_from('<H', data, pe+20)[0]
    opt = pe + 24
    table = opt + opt_size
    if (machine != 0x8664 or not 1 <= count <= 96 or opt_size < 112
            or table + count * 40 > len(data)
            or struct.unpack_from('<H', data, opt)[0] != 0x20b):
        raise ValueError("not a complete AMD64 PE32+ image")
    entry = struct.unpack_from('<I', data, opt+16)[0]
    image_size = struct.unpack_from('<I', data, opt+56)[0]
    subsystem = struct.unpack_from('<H', data, opt+68)[0]
    if subsystem != 1 or not entry or entry >= image_size:
        raise ValueError("invalid native kernel image or entry point")
    errors = []
    entry_ok = False
    for i in range(count):
        off = table + i * 40
        name = data[off:off+8].rstrip(b'\0').decode('ascii', 'replace')
        size, rva, raw_size, raw = struct.unpack_from('<IIII', data, off+8)
        flags = struct.unpack_from('<I', data, off+36)[0]
        print(f"  {name:8s} RVA={rva:08x} size={size:08x} flags={flags:08x}")
        if (size or raw_size) and not (flags & MEM):
            errors.append(f"{name}: no memory protection flags")
        if flags & WRITE and flags & EXEC:
            errors.append(f"{name}: writable executable section")
        if size and (rva >= image_size or size > image_size-rva):
            errors.append(f"{name}: section exceeds image")
        if raw_size and (raw > len(data) or raw_size > len(data)-raw):
            errors.append(f"{name}: raw section exceeds file")
        if name.startswith(('memset_', 'memcpy_', 'memmove_')):
            errors.append(f"{name}: unexpected CRT function-override metadata")
        if rva <= entry < rva + size and flags & EXEC and flags & CODE:
            entry_ok = True
    if not entry_ok:
        errors.append("entry point is not in executable code")
    if errors:
        raise ValueError("; ".join(errors))

def self_test():
    def sample(name=b'.text', flags=READ|EXEC|CODE, entry=0x1000):
        data = bytearray(0x400)
        data[:2] = b'MZ'
        struct.pack_into('<I', data, 0x3c, 0x80)
        data[0x80:0x84] = b'PE\0\0'
        struct.pack_into('<HH', data, 0x84, 0x8664, 1)
        struct.pack_into('<H', data, 0x94, 0xf0)
        opt = 0x98
        struct.pack_into('<H', data, opt, 0x20b)
        struct.pack_into('<I', data, opt+16, entry)
        struct.pack_into('<I', data, opt+56, 0x2000)
        struct.pack_into('<H', data, opt+68, 1)
        section = opt + 0xf0
        data[section:section+len(name)] = name
        struct.pack_into('<IIII', data, section+8, 0x100, 0x1000, 0x200, 0x200)
        struct.pack_into('<I', data, section+36, flags)
        return data
    check_image(sample())
    for image, message in [
        (sample(b'memset_', 0), 'no memory protection flags'),
        (sample(b'memset_', READ|EXEC|CODE), 'function-override'),
        (sample(flags=READ|WRITE|EXEC|CODE), 'writable executable'),
        (sample(entry=0x1800), 'entry point'),
        (sample()[:0x100], 'complete AMD64'),
    ]:
        try:
            check_image(image)
        except ValueError as exc:
            assert message in str(exc), str(exc)
        else:
            raise AssertionError("invalid test image accepted")
    print("PE image checks: 6 passed")

if __name__ == '__main__':
    if sys.argv[1:] == ['--self-test']:
        self_test()
    elif len(sys.argv) > 1:
        for path in sys.argv[1:]:
            print(f"Checking {path}")
            try:
                check_image(Path(path).read_bytes())
            except (ValueError, OSError) as exc:
                sys.exit(f"Unsafe driver image: {exc}")
        print("PE image checks passed")
    else:
        sys.exit("usage: check_driver_pe.py --self-test | DRIVER.sys [...]")
