# Licences by component

Each component below is built into its own binary. They talk to each other only through
the platform's interfaces (ACPI tables and the UEFI memory map, NDIS, WDDM escapes), so
their licences do not mix. Code under one licence is never linked into a binary of another
incompatible licence: in particular, no GPL code goes into the PolyForm-Noncommercial GPU
driver, and no PolyForm-Noncommercial code goes into the UEFI or the network driver.

| Component | Output | Contents | Licence |
|---|---|---|---|
| UEFI firmware (`Ps4Pkg/`, `phase4/`, `patches/edk2/`) | `phase4/build/bzImage`, embedded in `ps4-uefi.bin` | EDK2 (TianoCore) and our own code. Hardware facts taken from ps4-linux are re-implemented, not copied. | BSD-2-Clause-Patent |
| ATOM BIOS interpreter (`Ps4Pkg/Library/AtomBiosLib`, `Ps4Pkg/Include/AtomBios`) | part of the UEFI | Port of the Linux amdgpu `atom.c` (Copyright Advanced Micro Devices) | MIT, notice kept in the files |
| Network driver (`windows/ps4gbe/`) | `ps4gbe.sys` | Follows the Linux `sky2` driver with the ps4-linux changes | GPL-2.0 |
| GPU driver (`windows/ps4gpu/`) | `ps4gpu.sys` | A patch against [amdgpu-wddm](https://github.com/D-Ogi/amdgpu-wddm) (no upstream sources in this repository). Our own files (build scripts, `crt.c`, tests, the Liverpool chip layer `liverpool_*`) are MIT; the built driver as a whole follows upstream's licence. | PolyForm Noncommercial 1.0.0 (Required Notices in `windows/ps4gpu/README.md` and the package's `NOTICE.txt`) |
| Vulkan driver (`windows/ps4gpu/umd/`) | `vulkan_radeon.dll` | Patches against Mesa (MIT) and upstream amdgpu-wddm's WDDM2 winsys | Mesa: MIT; the winsys part follows amdgpu-wddm (PolyForm Noncommercial 1.0.0) |
| Wi-Fi/BT module firmware | `sd8897_uapsta.bin` in `PS4-Windows-Drivers.zip` | Marvell firmware from linux-firmware, unmodified | Marvell licence (`LICENCE.Marvell`, shipped next to it) |
| GPU microcode | Provided at boot via ACPI PS4F | From the console's system software, with optional local files as a fallback | not ours to licence |
| 42EDK II (`4edk2/`) | `.pkg` for Orbis | Our own code, built with the OpenOrbis toolchain | ours (bundled fonts keep their own licence, see `4edk2/`) |
| Boot payload (`payload/`) | `ps4-uefi.bin` | Fork of [ps4boot/ps4-linux-loader](https://github.com/ps4boot/ps4-linux-loader) @9acef9f (changes: `payload/PS4UEFI-CHANGES.patch`); its kexec core is fail0verflow ps4-kexec. Only the BSD-2-Clause parts are used. phase4 + EDK II are embedded as data. | BSD-2-Clause |

Ideas taken from [PSWloader](https://github.com/mr-Native/PSWloader) (PS5) are re-implemented
in our own code and say so in comments ("as PSWloader ..."); no PSWloader source is included.

### SHA-256 in 42EDK II

`4edk2/src/vendor/sha256.*` is Brad Conte's [public domain SHA-256 implementation](https://github.com/B-Con/crypto-algorithms/tree/cfbde48414baacf51fc7c74f275190881f037d32), with an unsigned shift and a portable string header.

The 42EDK II updater uses the verification subset of [orlp/ed25519](https://github.com/orlp/ed25519/tree/b1f19fab4aebe607805620d25a5e42566ce46a0e). See [license](4edk2/src/vendor/ed25519/license.txt).
