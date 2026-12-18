# Baikal storage bring-up (fix7)

Hardware confirmed by owner: Windows 11 IoT Setup boots with working keyboard and USB storage on fix6. UEFI Storage lists the internal ADATA SSD and disk0.img (128 GiB, read/write). Windows PnP does not list the virtual Sony NVMe device (104D:4E56).

This test preserves fix6 USB code. The disk preparation path now reports each early return, validates the image and AHCI BAR type, and reads the reference sector into reserved page-aligned memory. It keeps the existing below-4-GiB ABAR restriction, extent map, write permissions, encryption and post-handoff read comparison. It does not change the actual disk image or relax write safeguards. A temporary 8-second console message reports preparation status, raw BAR2/BAR3, decoded ABAR, image handle count, sector count, and whether MCFG remains. No secrets are displayed.

Test with the same settings as fix6 (Windows only, MCFG off, single CPU on, Secure Boot and TPM off). Photograph the diagnostic message before Windows starts if visible. In Setup, check diskpart list disk and pnputil /enum-devices /deviceid "PCI\\VEN_104D&DEV_4E56". Do not format a physical or unexpected disk. Only install to the expected 128 GiB virtual disk if present.

If Present=1 but Windows cannot enumerate the device, investigate the PCI config emulation next; if Present=0 use the printed failure step. Firmware compilation and physical operation remain to be tested.
