# Baikal MTS: observation build (1.0.0.3, M1 preparation)
This is still a read-only hardware probe, not a working network adapter.
**Code 10 is expected.** Use a dedicated test-mode Windows installation or
the existing authorized CKS signing process; this branch does not change signing policy.

## Test
1. Use a fresh copy of the Actions artifact. Install via the packaged
   `ps4gbe/install.cmd` (local test signing, only on a test-mode Windows installation).
2. Confirm DriverVer 1.0.0.3 in Device Manager. Connect Ethernet.
3. Wait a few seconds, run PowerShell as administrator in the extracted
   artifact directory, and run:
   `powershell -NoProfile -ExecutionPolicy Bypass -File .\Collect-MtsProbe.ps1`
4. Return `mts-probe.txt` and `ps4gbe/install.log` if installation failed.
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

The companion collector enumerates present PCI 104D:90D8 and 104D:90DB
functions through Windows PnP. This identifies the glue function's reported
service and state, **not** proof of exclusive ownership. Before M1 completion
we need an authorized interface from the glue function's actual owner (if
there is one), and a supported way to observe its route/gate register.
Do not map an unassigned glue BAR or emulate Linux's module pinning.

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
