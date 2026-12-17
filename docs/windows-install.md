# Windows on the PS4: installation

Tested: PS4 Slim CUH-2100A (system software 12.50), Windows 10 IoT Enterprise LTSC 2021 (19044) and
Windows 11 IoT Enterprise LTSC 2024 (26100).

> [!IMPORTANT]
> The drivers are community drivers, not signed by Microsoft. There are two packages:
>
> | Package | Signing | Secure Boot |
> |---|---|---|
> | `PS4-Windows-Drivers.zip` | Signed at install time with a certificate made on your console (`CN=PS4 UEFI Test`); Windows runs in **test-signing mode** ("Test Mode" on the desktop) | **Off** |
> | `PS4-Windows-Drivers-CKS.zip` | Signed with this project's certificate, trusted through a Windows signing policy (custom kernel signers, unofficial on Windows 10) | **On** |
>
> The drivers in both are the same.

> [!WARNING]
> **At present, the CKS package is not recommended in 99% of cases.** It is experimental: very unstable, and it can break Windows (leave it unable to start). Its use is
> games whose anti-cheat refuses to run in test mode; otherwise use the test-signing package.

## What you need

- A PS4 with GoldHEN and **42EDK II** installed (see the main README)
- A USB keyboard (and mouse) on the PS4
- A USB stick (8 GB+) with Windows 10 or 11 setup on it (Rufus or the Media Creation Tool; GPT / UEFI)
- One of the two driver zips and `42EDK2-Dashboard.exe` from the [latest release](https://github.com/NarYuki/PS4-EDK2/releases/latest), on the same stick
- Free space on the PS4's internal drive for the Windows disk image (64 GB or more)

## Package contents

| Folder | Contents |
|---|---|
| `installer` | `autounattend.xml` for Windows Setup |
| `ps4gbe` | Wired LAN (Marvell GbE) |
| `ps4sdio` | SD host and Bluetooth, carrier for Wi-Fi; `sd8897_uapsta.bin` (Marvell firmware) |
| `ps4wdi` | Wi-Fi for **Windows 10** (WPA2 and OWE) |
| `ps4wlan` | Wi-Fi for **Windows 11** (WiFiCx) |
| `ps4gpu` | GPU (Direct3D 9/11/12, Vulkan, OpenGL, H.264 decoding) and HDMI audio (`ps4hda.inf`); `uninstall.cmd` |
| `tools` | `Check-PS4SDIO.ps1`, `wu-pause.cmd` / `wu-resume.cmd`; `testsign.cmd` (standard package only) |
| `cks` | CKS package only: `SiPolicy.p7b`, `Install-Ps4SiPolicy.ps1`, `Recover-Ps4Cks.cmd` |
| `ps4cks` | CKS package only: `Enable-Ps4Cks.ps1` and the `ps4cks` driver that keeps custom kernel signers on |

The GPU microcode is not in the package: the firmware passes it to the driver at boot (ACPI table `PS4F`).

## 1. Make the disk for Windows

In 42EDK II → **Disks**, create a disk image (`/data/4edk2/img/diskN.img`).
Every block is written once, so this takes a while. 10 GiB always stay free for the PS4.
UEFI shows the image to Windows as an NVMe disk.

## 2. Prepare the stick

Optional: copy `installer\autounattend.xml` from the zip to the root of the stick. Windows installs without it; use it when
Windows 11 Setup stops at its hardware checks or to get through OOBE without a network. Setup stays interactive; it only:

| | Standard package | CKS package |
|---|---|---|
| Skips the CPU (Jaguar), RAM and storage checks | yes | yes |
| Skips the TPM and Secure Boot checks | yes | no: the firmware TPM and Secure Boot are on |
| Lets OOBE go on without a network (`BypassNRO`) | yes | yes |

There is no network until `ps4gbe` is installed, so keep the zip (or its unpacked folder) and
`42EDK2-Dashboard.exe` on the stick.

## 3. Install Windows

1. Plug the stick into the PS4, start 42EDK II → **Boot**.
2. At the logo press **F2 / Esc / Down** for UEFI Setup.
   - Standard package: turn **Secure Boot off**.
   - CKS package: leave **Secure Boot on**.
3. Boot the USB stick and install Windows onto the disk image (it shows up as an empty NVMe disk).
4. Windows boots from the image from now on (42EDK II → **Boot** each time the PS4 was in its system software).

## 4. Drivers with the dashboard

Run `42EDK2-Dashboard.exe` and open **Setup**. It checks the current state and offers one step at a time;
steps that are done are not offered again, and after a restart it opens again by itself.

1. **Driver package**: choose the zip or folder on the stick (or, once online, download the latest release).
2. Signing:
   - Standard package: **Secure Boot off** → **Test-signing** (`bcdedit /set testsigning on`) → restart.
   - CKS package: **Secure Boot on** → **Signing policy** (`SiPolicy.p7b` onto the EFI system partition, restart)
     → **Custom kernel signers** (Windows 10: Windows starts once in setup mode to set it, then restarts twice)
     → **Keep CKS on** (`ps4cks`, restart).
3. **Drivers**: graphics, Ethernet, SD and Bluetooth, Wi-Fi in one go.

> [!WARNING]
> `ps4sdio`, `ps4wdi` and `ps4wlan` (SD host, Bluetooth, Wi-Fi) are unstable at present and can stop Windows
> (`MEMORY_MANAGEMENT` and others). Installing them is not recommended; use wired Ethernet (`ps4gbe`) for now.

## 4 (alternative). Drivers by hand

- Standard package: run `tools\testsign.cmd` first (asks for administrator rights and restarts).
- CKS package, with Secure Boot on: run `cks\Install-Ps4SiPolicy.ps1` as administrator and restart; then `ps4cks\enable.cmd`
  (Windows 10: turns on custom kernel signers through setup mode and installs `ps4cks`; two restarts follow).

Then double-click `install.cmd` in each folder (administrator rights are asked for). Each writes `install.log`
next to it. Order: `ps4gbe`, `ps4sdio`, then `ps4wdi` (Windows 10) or `ps4wlan` (Windows 11), then `ps4gpu`.

Recommended: `tools\wu-pause.cmd` turns Windows Update's driver updates off; `wu-resume.cmd` undoes it.

## 5. Turn on GPU acceleration

Right after the drivers are installed, **GPU acceleration is off**: `ps4gpu` starts at stage 0 (display only, no
GPU register written). Turn it on from an Administrator command prompt in the package's `ps4gpu` folder:

```bat
set-stage.cmd 8
```

8 is the full WDDM driver and takes **two restarts** (the first start arms it, the second uses it). `set-stage.cmd 0`
and one restart go back to display only; 1–7 are bring-up steps for narrowing down a problem. If a level hangs or
crashes, the next start falls back to stage 0 until `set-stage.cmd` is run again. Log: `set-stage.log`.

## When something goes wrong

- **No picture after installing ps4gpu**: start Windows in Safe Mode (Automatic Repair → *Advanced options →
  Startup Settings → Safe Mode*). It uses Basic Display; run `ps4gpu\uninstall.cmd` there.
- **Automatic Repair loop with the CKS package** (`SrtTrail.txt`: `c:\sipolicy.p7b is corrupt` or similar):
  in Automatic Repair open *Advanced options → Troubleshoot → Command Prompt* and run `cks\Recover-Ps4Cks.cmd`
  from the stick. It moves the policy aside and disables `ps4cks`.

## Removing

`pnputil /enum-drivers` lists the packages (`ps4*.inf`); `pnputil /delete-driver oemNN.inf /uninstall`
removes one. The GPU driver: `ps4gpu\uninstall.cmd`. Test mode: `bcdedit /set testsigning off` and a restart.
