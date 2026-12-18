![PS4-EDK2 — UEFI firmware and Windows drivers for PlayStation 4](docs/banner.png)

[日本語](docs/ja/README.md) · [Latest release](https://github.com/NarYuki/PS4-EDK2/releases/latest) · [Installation guide](docs/windows-install.md) · [Build from source](docs/build.md)

# PS4-EDK2

PS4-EDK2 lets you install and boot Windows 10 or 11 on a PlayStation 4 running GoldHEN.
The **42EDK II** app creates a virtual disk on the PS4’s internal drive and starts the UEFI firmware.
Windows sees the disk image as an NVMe drive.

> [!WARNING]
> Our drivers are incomplete and may introduce security vulnerabilities, expose your system to malware, or cause critical damage to the installed operating system.
>
> Given the nature of jailbreaking and this project, we assume no responsibility or liability for any damage, data loss, security issues, or other consequences that may arise. Use this software entirely at your own risk.


> [!IMPORTANT]
> The Windows drivers are unofficial and not signed by Microsoft. Use either the test-signing package
> (**Secure Boot off**, test mode) or the CKS package (**Secure Boot on**, custom kernel signers; unofficial on Windows 10).
> Testing so far is limited to one PS4 Slim (CUH-2100A, system software 12.50).

## Getting started

Prepare a USB keyboard, a Windows installation USB drive and at least 64 GB for the disk image.
Leave another 10 GiB free for the PS4.

1. Download from the [latest release](https://github.com/NarYuki/PS4-EDK2/releases/latest): the **42EDK II** `.pkg` (it includes the firmware), one driver package (`PS4-Windows-Drivers.zip` or `PS4-Windows-Drivers-CKS.zip`) and `42EDK2-Dashboard.exe`.
2. Install the `.pkg` with GoldHEN’s **Package Installer** and enable **BinLoader** on port 9090.
3. Open **42EDK II** and create a disk image under **Disks**.
4. Follow the [Windows installation guide](docs/windows-install.md) to prepare the USB drive, install Windows and set up the drivers with the dashboard.

Choose the signing method: the test-signing package (Secure Boot off, simplest) or the CKS package (Secure Boot on).
At present the CKS package is not recommended in 99% of cases: it is experimental, very unstable and can break Windows. It is only worth it for games whose anti-cheat refuses test mode.
GPU acceleration is off after installing; turn it on with `ps4gpu\set-stage.cmd 8` (two restarts, see the guide).

To open UEFI Setup, select **Boot** in 42EDK II and press **F2**, **Esc** or **↓** when the logo appears.

## Hardware support

| Component | Support |
| --- | --- |
| Networking | Ethernet. Wi-Fi (WPA2 and OWE) and Bluetooth drivers are in the release ZIP but unstable at present: not recommended, use Ethernet |
| Graphics | Direct3D 9/11/12, Vulkan, OpenGL and H.264 decoding with [ps4gpu](windows/ps4gpu/README.md) (in the release ZIPs); the firmware framebuffer without it |
| Peripherals | HDMI video and audio, USB keyboards, mice and storage |
| Firmware | Virtual NVMe disks, fan control, fTPM 2.0 and Secure Boot |

The original PS4 and PS4 Pro are untested. If you try either model, please [submit a hardware report](https://github.com/NarYuki/PS4-EDK2/issues/new?template=hardware-report.yml) with the CUH model number, system software version and last screen you reached.

## App and firmware updates

42EDK II checks for updates at launch. Approve each download separately. App updates use the PS4 system dialog. Firmware updates use the in-app dialog. You can defer either update.

- **App** — Open **Settings → About → 42EDK II → Check for updates**. Reopen the app after installation.
- **Firmware** — Select **Update from network** to check manually. A separately installed firmware takes priority over the bundled copy.
- **USB** — Save [ps4-uefi.bin](https://github.com/NarYuki/PS4-EDK2/releases/latest/download/ps4-uefi.bin) as `4edk2/ps4-uefi.bin` on a USB drive, then select **Update from USB**.

## Source and licenses

See the [build guide](docs/build.md) for the repository layout and Linux build instructions.
[Third-party notices](THIRD-PARTY.md) list the licenses for the firmware, boot payload and drivers.

## Credits

- [TianoCore EDK II](https://github.com/tianocore/edk2)
- PS4 Linux kernel / loader community: fail0verflow (ps4-kexec), ps4boot/ps4-linux-loader, ArabPixel, rmuxnet, ps4-multiboot
- [OpenOrbis PS4 Toolchain](https://github.com/OpenOrbis/OpenOrbis-PS4-Toolchain), [GoldHEN](https://github.com/GoldHEN)
- [PSWloader](https://github.com/mr-Native/PSWloader) for the PS5 UEFI approach
