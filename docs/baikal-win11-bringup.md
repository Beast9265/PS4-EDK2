# Baikal Windows 11 bring-up, test 1

Target: PS4 Slim, firmware 13.52, detected Baikal. Known baseline: UEFI setup and USB keyboard work, release firmware starts in about 10 s. Windows 11 IoT LTSC 2024 freezes from both Rufus and Ventoy. Hypervisor off gets slightly further, but is not a supported installation configuration.

Changes in this test:
- Fix the EDK2 patch's old-side debug mask (the local sed changed both sides), preserving the reduced new-side mask and release build.
- Skip the optional ReadyToBoot LED transaction on Baikal, matching the rationale of the earlier phase4 fix.
- Prevent infinite ACPI table iteration if uninstall fails.
- Never use the Aeolia/Belize BAR4 MSI block on Baikal; disable the optional disk NMI path there. This is a safety/bring-up correction, **not** a working Baikal interrupt implementation. Native USB under Windows and disk handoff still need testing.
- Nine small diagnostic squares in the bottom-right, visible only if the saved phase4 framebuffer remains scanned out. Green squares indicate the last completed/entered stage. They may be overwritten by the Windows logo; absence is not conclusive.

| Green squares | Stage |
|---|---|
| 1 | Hypervisor ReadyToBoot settings loaded |
| 2 | Windows boot image selected for hypervisor launch |
| 3 | Disk preparation returned |
| 4 | PCI/ACPI setup and BAR snapshot returned |
| 5 | About to enter SVM guest |
| 6 | Returned from initial guest entry |
| 7 | ExitBootServices requested |
| 8 | ExitBootServices succeeded, beginning hardware handoff |
| 9 | Firmware handoff and AP startup returned |

Test with Hypervisor Windows only, Secure Boot off, TPM off initially, Single CPU off, fan automatic and 256 MiB VRAM. Use the conventional Windows 11 IoT LTSC USB. Keep the previous known-good payload. Do not install or format an unexpected disk. If it hangs, send a photo including the bottom-right corner and whether Caps Lock still responds. If the first attempt fails, try Single CPU on separately, then hypervisor off for diagnosis only.

References:
- https://github.com/NarYuki/PS4-EDK2/releases/tag/v1.0.1 (ICC LED fault)
- https://github.com/blue0x1/WinFour/blob/main/loader/hv.c (Baikal uses a different interrupt path; polling fallback, 4 MiB USB aperture)
- https://github.com/odiecay/android-tv-ps4/blob/main/releases/release-1.0/kernel/baikal/0001-baikal-southbridge-support.patch (Baikal PCI MSI and acknowledgement differences)

No hardware validation or Windows boot claim is made by this commit. Do not merge until tested.
