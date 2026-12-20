# Baikal MTS: observation build (Ethernet 1.0.0.4, glue 1.0.0.1, M1 preparation)
These are still read-only hardware probes, not a working network adapter.
**Code 10 is expected.** Use a dedicated test-mode Windows installation or
the existing authorized CKS signing process; this branch does not change signing policy.

## Test
1. Use a fresh copy of the Actions artifact. Install via the packaged
   `ps4gbe/install.cmd` (local test signing, only on a test-mode Windows installation).
2. Test the separate glue driver first via packaged `ps4mtsglue/install.cmd`.
   Verify that the system stays responsive and read its PnP status before
   installing the Ethernet package via `ps4gbe/install.cmd`. (The glue is
   a newly implemented system function driver, so keep a recovery path.)
   Confirm Ethernet DriverVer 1.0.0.4 and connect the cable.
3. Wait a few seconds, run PowerShell as administrator in the extracted
   artifact directory, and run:
   `powershell -NoProfile -ExecutionPolicy Bypass -File .\Collect-MtsProbe.ps1`
4. Return `mts-probe.txt` and the appropriate `install.log` if installation failed.
   The report includes device instance IDs and inherited MAC words; review
   these before sharing publicly. Prefer a cold boot with the cable connected.

## NDIS diagnostic format
Each record begins with marker 0x4D545330 and a stage number. Existing M0
stages 1–4 retain their formats. 1.0.0.2 adds:
- 5: if BAR matching fails, assigned memory resource index, low/high address,
  length and flags (up to 16 descriptors).
- 6: TX/RX current pointers, TX/RX ring bases, IRQ status, and reference clock.
- 7: PCI read-valid mask (bits 0 BAR, 1 command/status, 2 class/revision),
  bit 3 upper BAR read if 64-bit; BAR0, command/status, class/revision and descriptor count.
- 8: inherited MAC high/low and comparison flags (1 all-ones read,
  2 nonzero TX/RX control, 4 MAC config/status/filter mismatch,
  8 unfamiliar IRQ mask, 16 invalid inherited MAC). Zero only indicates
  a matching observed MAC baseline, not safe DMA or glue ownership.
- 9 (1.0.0.3): BAR0 raw low/high dwords, decoded low/high physical address,
  and decode-valid flag. Both dwords must be read for a 64-bit BAR; compare
  the *full* decoded address to the assigned 4 KiB resource.
- 10 (glue): config-read status, PCI identity, command/status, BAR2/3,
  bus number and packed device/function location.
- 11 (glue): reason, NTSTATUS, raw/translated resource counts, translated
  gate physical address low/high, gate register value. Reason 0 is a
  successful read; other reasons reject the device without writing to it.
- 12 (glue): failed PnP start NTSTATUS.
- 13 (Ethernet 1.0.0.4): raw SMI port and MAC/control words 0c,30,74,78,9c,ac.
  The SMI port is read only, without issuing MDIO commands.
Registers are sampled individually; this is not an atomic snapshot.
No new state is published. No MMIO/PCI writes, MDIO transactions, DMA allocation,
IRQ registration, hardcoded glue mapping, or Sky2 reset from the Baikal path.

## Hardware result: CUH-2002B, 2026-12-20
Version 1.0.0.2 installed and returned Code 10. NDIS stages 7 and 1 showed
BAR0 0xc2000004, command/status 0x00100546, class/revision 0x08800100,
3 resources and all three PCI reads successful. No MMIO reads occurred:
the probe incorrectly rejected the 64-bit memory BAR type. Version 1.0.0.3
reads the upper dword, decodes the address and retains exact resource
matching. The upper dword and MAC register values are still unobserved.
PnP enumerated 90DB at 00:14.4 with Code 28 and no service. This is not
permission to access that function's resources.

Version 1.0.0.3 hardware: BAR0 upper 0, decode valid, MAC04 0 (unlike
Linux's inherited fixed bits), MAC08 0x0f597c00, filter10 0x85, controls
34/38 zero, mask54 0x1018, 25 MHz clock and valid inherited MAC. Ring
bases 0x10000000 and 0x10004000, current pointers 0x10000f00 and
0x10004a20; these are inherited and must never be reused as Windows DMA.
Glue 90DB resources: 8 KiB at 0xc8000000; 2 MiB at 0xc8800000;
2 MiB at 0xc9000000. These values justify a separate diagnostic PnP
function driver, not arbitrary physical mapping by the Ethernet driver.

The companion collector enumerates present PCI 104D:90D8 and 104D:90DB
functions through Windows PnP. This identifies the glue function's reported
service and state, **not** proof of exclusive ownership. A new separate WDM driver `ps4mtsglue` binds only to 104D:90DB. It starts
its lower PCI stack, checks PCI ID/bus/slot/command, decodes BAR2 and matches
raw and translated PnP resources. It maps only the route/gate DWORD at
BAR2+0x110450 with read-only protection and unmaps immediately. It publishes
no service interface or IOCTL, modifies no registers and retains no mapping.
Before M1 completion, qualify this start on the actual PS4 and design an
explicit kernel interface for live glue ownership; an event snapshot is
not proof of safe DMA. Do not map an unassigned glue BAR or emulate Linux's
module pinning.

## Glue 1.0.0.0 crash / loader recovery (CUH-2002B)
The first glue installation bugchecked 0x1A, parameter 1 = 0x101B.
The hardware triage dump's loaded image timestamp, entry RVA 0x6030
and image size 0x9000 match Actions run 50586073770. Parameter 2 was
the driver's base + 0x7000, which matches its malformed `memset_` PE
section with characteristics 0. Raw stack words include the image base,
PE section limits and kernel addresses; without kernel symbols the
exact loader routine is not confirmed. The existing miniport CRT source
documents the same LLVM/MSVC function-override metadata problem.
Glue 1.0.0.1 reuses that local CRT, removes libcntpr from its link, retains
/GS and GsDriverEntry, and validates both final native PE images in CI.
The original hardware probe code is unchanged; the gate has not been
measured yet. On the PS4, disable/remove the old glue package before
testing the replacement and keep a recovery path. Do not reinstall the
1.0.0.0 image. No change to the firmware, GPU or production signing.

## References and gates
- https://github.com/meerzulee/linux-psx/blob/HEAD/docs/ETHERNET.md
- https://github.com/meerzulee/linux-psx/blob/HEAD/platforms/ps4/patches/6.18-baikal-mts2/0700-network-mts/0001-net-ps4-add-continuous-polled-baikal-mts.patch
- https://github.com/Gcsman110/ps4-mts-linux-driver/blob/HEAD/docs/baikal-gbe-register-map.md

The GPL-2.0 Windows driver uses documented hardware facts from the GPL-2.0
Linux references above, with attribution. Linux has demonstrated traffic on
its hardware, but its retained DMA model is not a Windows halt contract.
The new MTS probe has mocked host tests; the physical observations are pending.
Do not enable DMA until address translation, descriptor/ownership tests and
a safe halt/removal strategy are established. M2 will model that ownership
offline before any actual descriptor publication. MSI, offloads, PHY tuning,
power transitions and reset remain outside this build.
