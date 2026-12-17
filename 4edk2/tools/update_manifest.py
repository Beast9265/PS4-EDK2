"""Emit the small update index consumed by 42EDK II on startup."""
import hashlib
import pathlib
import re
import sys

tag, version, directory = sys.argv[1:4]
title = sys.argv[4] if len(sys.argv) > 4 else "PS4-EDK2 " + tag
if not 0 < len(title.encode()) <= 128 or not title.isprintable():
    sys.exit("invalid release title")
if not re.fullmatch(r'v[0-9][A-Za-z0-9.+-]{0,61}', tag):
    sys.exit('invalid release tag')
if not re.fullmatch(r'[1-9][0-9]?\.[0-9]{2}', version):
    sys.exit('invalid APP_VER')
root = pathlib.Path(directory)
fields = ['42EDK2-1', tag, version]
for name in ('ps4-uefi.bin', 'IV0000-UEFI00004_00-4EDK2MANAGER0000.pkg'):
    data = (root / name).read_bytes()
    if not 0 < len(data) <= 128 * 1024 * 1024:
        sys.exit('invalid update size')
    fields.extend([str(len(data)), hashlib.sha256(data).hexdigest()])
(root / '42edk2-update.txt').write_text(' '.join(fields) + '\n', encoding='ascii')
fields[0] = '42EDK2-2'
(root / '42edk2-update-v2.txt').write_text(' '.join(fields) + '\n' + title + '\n', encoding='utf-8')
