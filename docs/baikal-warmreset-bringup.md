# Baikal warm-reset experiment (fix8)

Owner confirms fix7 boots Windows desktop and cold power cycle followed by GoldHEN and fix7 returns to Windows. Setup Save changes and reset also works. Windows Restart returns to the EFI shell without working USB. This is an OS-runtime reset-specific failure; the exact device state is not yet confirmed.

The runtime library passes an extra action flag using EfiAtRuntime. Only Baikal OS-requested warm reboots use the new phase4 recovery: PCI PM D0 before restoring BARs, stop idle AHCI command/FIS engines (no ATA commands, no HBA/link reset), halt/reset xHCI controllers, bounded polls. Keep IOMMU mappings intact until the engines stop. If a required engine cannot be stopped, halt rather than reuse its DMA buffers. Cold boot, Setup reboot, power-off, and the fix7 USB/NVMe implementation remain unchanged. UART breadcrumbs report PMCSR, BARs and stop/reset results. No bypass of disk validation or write permissions.

Test: first cold boot fix8, verify Storage and USB, boot Windows, perform ordinary Restart after closing applications and waiting for disk activity to finish. Do not test during Windows updates. Confirm USB, disk0.img, Windows Boot Manager. Also test Setup Save changes and reset. If it hangs at warm notice or drops to shell, cold power cycle and return to fix7; report exact symptoms. No hardware or full build validation yet.
