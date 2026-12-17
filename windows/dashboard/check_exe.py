import pefile, sys, struct, pathlib

pe = pefile.PE(sys.argv[1])
assert pe.FILE_HEADER.Machine == 0x8664 and pe.OPTIONAL_HEADER.Subsystem == 2
resources = {r.id: r.directory.entries for r in pe.DIRECTORY_ENTRY_RESOURCE.entries}


def data(entry):
    d = entry.directory.entries[0].data.struct
    return pe.get_data(d.OffsetToData, d.Size)


ico = pathlib.Path("res/app.ico").read_bytes()
images = []
for i in range(8):
    n, off = struct.unpack_from("<II", ico, 6 + 16 * i + 8)
    images.append(ico[off : off + n])
assert sorted(images) == sorted(map(data, resources[3]))
assert 14 in resources and b"asInvoker" in data(resources[24][0])
assert "42EDK II Dashboard".encode("utf-16le") in data(resources[16][0])
print("x64 GUI, 8 icons, manifest and version OK")
print([x.dll.decode() for x in pe.DIRECTORY_ENTRY_IMPORT])
