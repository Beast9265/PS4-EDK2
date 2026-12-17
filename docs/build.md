# Building PS4-EDK2

## Repository layout

| Path | What |
|---|---|
| `4edk2/` | 42EDK II, the Orbis app (OpenOrbis toolchain) |
| `payload/` | `ps4-uefi.bin`: fork of ps4boot/ps4-linux-loader that boots phase4 instead of Linux ([diff](../payload/PS4UEFI-CHANGES.patch)) |
| `phase4/` | bare-metal loader: HOBs from the e820, GPU/southbridge prep, warm-reset re-entry, jumps into the Universal Payload |
| `Ps4Pkg/` | EDK II package: display (GOP, HDMI), SATA + HDD crypto, image disks, hypervisor I/O, fTPM, Secure Boot, ACPI, fan, Setup app, ... |
| `patches/edk2/` | changes to upstream edk2 (`edk2-stable202611`) |
| `patches/linux/` | changes to the PS4 Linux kernel (EFI-stub PS4 detection, EFI reboot) |
| `windows/` | Windows drivers: `ps4gbe` (LAN), `ps4sdio` (SD/Bluetooth), `ps4wdi` / `ps4wlan` (Wi-Fi, Win10 / Win11), `ps4gpu` (GPU), `installer/`, `tools/` |
| `docs/` | installation guides and release notes |
| `tools/` | font, logo and TPM certificate generation |

## Build on Linux

```bash
sudo apt install build-essential nasm iasl uuid-dev python3 clang lld llvm
git clone --recursive https://github.com/NarYuki/PS4-EDK2.git && cd PS4-EDK2
git clone --depth 1 -b edk2-stable202611 https://github.com/tianocore/edk2.git edk2
(cd edk2 && git submodule update --init --depth 1 && git apply ../patches/edk2/ps4-edk2.patch && make -C BaseTools)
./build-upl.sh                 # EDK II Universal Payload (makes a TPM CA once, tools/mk-tpm-ca.sh)
make -C phase4                 # phase4/build/payload.bin, bzImage
./payload/build.sh             # payload/linux/payloads/ps4-uefi.bin (phase4 embedded)
cp payload/linux/payloads/ps4-uefi.bin 4edk2/assets/
make -C 4edk2 TOOLCHAIN=/path/to/OpenOrbis/PS4Toolchain   # the .pkg
```

The OpenOrbis toolchain's `PkgTool.Core` needs OpenSSL 1.1; the Makefile looks
for it in `tools/oo/ssl11/` (see the [workflow](../.github/workflows/build.yml)).

For Windows drivers, see the [driver build instructions](../windows/README.md).
