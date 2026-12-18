# Baikal Windows USB bring-up (experimental)

This branch starts from the confirmed Windows Setup booting build. The installer requests a driver and neither keyboard input nor Caps Lock works. The current candidate is missing Baikal xHCI interrupts.

Baikal's MSI differs from the older glue. The fallback here uses the guest's MSI capability (one vector), shadows the configuration, polls xHCI interrupter 0 after ExitBootServices, clears IP and sends an xAPIC IPI. The BSP receives bounded HLT exits from guest entry so polling can make progress even while Windows is idle; the xHCI poll itself is enabled only after successful ExitBootServices. No attempt is made to port Ethernet/SD or native Baikal MSI acknowledgement. Existing legacy glue paths remain unchanged for other revisions. Keep MCFG off. This is a hardware experiment, not a validated interrupt controller; HLT polling increases CPU use.

Reference: https://github.com/blue0x1/WinFour/blob/main/loader/hv.c (independently implemented polling concept).
Test on the known console with Windows only hypervisor, secure boot and TPM off, single CPU on initially, automatic fan, VRAM 256 MiB. If keyboard works, press Shift+F10 and use diskpart/list disk/list volume. If it doesn't, note Caps Lock, installer prompt, and any visible diagnostic marks. Stop if the console gets unusually hot. Preserve the installer-booting branch for recovery.
