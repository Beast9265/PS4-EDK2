# Baikal MTS: M6 receive-only live diagnostic (1.0.0.14)

M5 **passed on hardware** on CUH-2002B, 2026-12-21 01:28 AEDT. The peer
captured a broadcast Ethernet frame of EtherType 0x88b5 with the exact
PS4-MTS-TX-01 payload on wlan0. Stage 34 completed in one poll with
word0 0xb000003c, TX cursor at ring+16. Stage 35 observed both stopped,
pending 0, stable 8, retained 1. Stage 36 confirmed 255 idle TX slots,
intact frame and raw allocation guards. No IVRS was listed. This is
proof of wire TX, not a general DMA teardown guarantee.

M6 retains the exact proven TX mode and adds mutually exclusive RX mode
to the same WDM System-class test driver. NDIS 1.0.0.11 and glue 1.0.0.2
remain unchanged. It is still not an interface visible to ipconfig.
The boot-volatile arm value 2 selects RX, 1 selects TX. Only one
publication per boot, even across normal PnP restart requests.

## RX hardware test
1. After M5, **fully shut down and power off before installing M6**.
   Keep recovery media, previous package and disposable/test Windows.
2. Install M6 ps4mtstxprobe (same service, version 1.0.0.14); leave glue
   1.0.0.2 started. If the inherited link is down after cold boot, M6 reuses the qualified
   M1 PHY sequence and may clear only the known 0x0010 residue. If it
   fails (stage 43), return the report instead of rearming. Do not
   force PnP changes after publication.
3. On the peer network start sending one known broadcast experimental
   EtherType 0x88b6 frame every 200 ms for 45 seconds. Source MAC must
   be the genuine unicast peer MAC; payload PS4-MTS-RX-01, frame 60
   bytes. Use an isolated test LAN or direct link. No real IP data.
4. On the PS4 run
   `powershell -NoProfile -ExecutionPolicy Bypass -File .\ps4mtstxprobe\Arm-RxOnce.ps1`
   while sender is active. This checks the diagnostic version and glue,
   sets a volatile one-shot mode, then restarts only the test device.
5. Collect `mts-probe.txt` from the new artifact root using the normal
   Collect-MtsProbe.ps1 command. Fully shut down before any restart,
   disable, uninstall, or further experiment. No sleep/hibernate.

## RX sequence and diagnostics
- A separate 0x68000 HAL common buffer for the real Ethernet PDO;
  includes 16 KiB aligned ring and 256 contiguous 1536-byte receive
  buffers. Validate 32-bit and non-overlap with inherited rings.
- Preserve inherited TX address and engine; mask then rebase RX only.
  Prepare 256 descriptors CPU-owned; release ownership in the validated
  allocation before RX START and one resume. Never recycle descriptors,
  bounded 1000 polls; finish on marker, ring full, unexpected state or
  timeout. Validate returned descriptor address against CPU slot index,
  COWN, FS/LS, length and CRC/oversize/VLAN flags before reading bytes.
  The marker must be broadcast EtherType 0x88b6 from a unicast sender.
- Stop RX immediately after outcome; stop TX only if unexpectedly
  active. Sample both idle controls, stable pointers and PCIe pending.
  Verify all 256 descriptor buffer addresses, ring padding and raw
  allocation guards. Retain the DMA buffer, adapter and PDO reference
  until boot ends, even on observed stop. Never restore firmware
  addresses, enable/unmask IRQ or free once published. Forced teardown
  and memory corruption remain possible on this experimental platform.
- Stage 43 (only when cold boot link initially down): PHY restore reason,
  ID2/ID3, page, BMCR, MMD before/after. Whitelisted MDIO only; no
  writes unless exact ID/page/control/residue qualified.
- Stage 38 qualified prepublication: ring/pool addresses, size, PCI
  Command, link, gate. Stage 39 reason: 0 marker matched; 1 precondition,
  2 mask, 3 rebase, 4 start, 5 layout, 6 unexpected descriptor address,
  7 timeout, 8 ring full. Seen, Good, Dropped, Matched and match length.
- Stage 40 stop/pending/stable/retain; stage 41 addresses count (256
  expected), ring padding, CPU-owned count, raw guard, matched word0.
  Stage 42 reached state follows TX stage 33 meanings, with 9 live attempt.
- Only host mocks and WDK build qualify the new RX code so far. Once
  RX is verified on wire, build the NDIS send/receive connection with
  explicit DMA lifetime safeguards rather than claiming retail-grade PnP
  teardown from a single observed stop.

---

# Baikal MTS: M5 experimental TX-only probe (1.0.0.13)
The known-good NDIS Ethernet 1.0.0.11 and glue 1.0.0.2 remain unchanged.
M5 adds a separate System-class WDM diagnostic driver bound to the same
exact Ethernet PCI function. It temporarily replaces the NDIS device;
it is **not** an operational network adapter. The first live DMA test
requires a recoverable/disposable Windows installation. It can bugcheck
or corrupt memory/data; back up anything important first.

## M4a hardware result
2026-12-21 01:11 AEDT, CUH-2002B: both devices Code 0. Stage 31 reason
zero, TX cursor 0x10000f00 -> 0x10000000 -> original, RX cursor
0x100044f0 -> 0x10004000 -> original. Stage 32 both phases eight
samples with zero PCIe pending, 0x000b0910 unchanged. Stage 27–30 all
passed again. DeviceGuard available properties {5} (no DMA protection),
VBS status 0, IVRS absent from enumerated ACPI tables, both device
remapping policy values absent. Do not assume IOMMU isolation.
Neither FLR nor supported bus reset types were observed earlier.

## M5 TX diagnostic test instructions
1. Use a disposable/test-mode Windows installation, keep the M4a package
   and recovery media, connect Ethernet to an isolated test network or
   directly to another PC. Leave glue 1.0.0.2 installed and currently
   started; the existing M4a probe qualified PHY and inherited state.
2. Install only the new **ps4mtstxprobe** package (administrator)
   `powershell -NoProfile -ExecutionPolicy Bypass -File .\ps4mtstxprobe\install.ps1`.
   It starts unarmed, with no MMIO or DMA access. Confirm the service
   of the 90d8 device is ps4mtstxprobe, not ps4gbe, and status is OK.
3. Optional packet capture on another isolated PC: Wireshark display
   filter `eth.type == 0x88b5`, or Linux tcpdump ether proto 0x88b5.
   The one synthetic Ethernet broadcast frame has EtherType 0x88b5
   and payload PS4-MTS-TX-01. No IP traffic.
4. Run from administrator PowerShell (once per boot):
   `powershell -NoProfile -ExecutionPolicy Bypass -File .\ps4mtstxprobe\Arm-TxOnce.ps1`
   The script verifies driver identity and glue status, uses an explicitly
   volatile key, restarts the diagnostic and disarms in finally. It does not
   arm the NDIS package. A cold reboot removes the volatile key even if
   Windows crashes before the driver consumes it.
5. Collect the report from the artifact root:
   `powershell -NoProfile -ExecutionPolicy Bypass -File .\Collect-MtsProbe.ps1 -Hours 1`.
   If Windows crashes, reboot only to collect crash/boot report; the volatile arm is
   consumed before all hardware writes, but no firmware reset guarantee
   is supplied. Do not rearm in the same boot.
6. If publication happened (stage 34 Published=1 or stage 37 then crash),
   **do not restart/disable/uninstall the device, sleep or hibernate**.
   Shutdown fully with `shutdown /s /t 0`, wait for PS4 fully off, boot
   again. The diagnostic retains DMA resources even after observed stop;
   ordinary query stop/remove is refused while published. Forced PnP
   removal and surprise removal cannot be prevented. Do not trust a
   warm restart as a hardware reset.
7. To return to NDIS only after a cold boot (unarmed), identify the
   installed ps4mtstxprobe OEM INF from the device property, remove
   **that package only** with `pnputil /delete-driver oemNN.inf /uninstall`,
   then reinstall the known-good M4a ps4gbe package and collect the report.
   If Windows refuses the class change, do not force-delete the working
   driver; report the install log and PnP status.

## M5 implementation and diagnostics
- WDM DMA adapter obtained for the actual Ethernet PDO (not the glue
  function); one 0x9000-byte HAL common buffer with checked low-32-bit
  logical address, 16 KiB aligned ring and independent frame page.
  Exact PCI identity, location, BAR raw/translated resource, link,
  baseline, gate and BME checked without PCI config writes. No
  publication if arm zero, invalid state, no DMA adapter or out-of-range
  DMA address. The volatile one-shot registry value is reset before
  MMIO access. No user-mode IOCTL. No arbitrary data frames.
- All 256 TX descriptors initially CPU-owned. With inherited RX
  untouched, mask and rebase TX only; start TX and make descriptor
  zero device-owned; single doorbell. Bounded completion poll.
  Bounded TX stop even after partial publication/start failure. If RX
  unexpectedly becomes active, issue stop only, never start it. Sample
  both idle controls, pointers, mask and PCIe pending status afterwards.
  Neither idle nor completion is proof of active-DMA drain.
- Keep the published common buffer, DMA adapter and PDO reference
  until boot ends even after a successful stop. Do not unmask interrupts,
  restore firmware pointers, free buffers or attempt another transmission.
  This intentionally violates the normal lifetime model for production
  drivers, hence a separate diagnostic WDM driver on a disposable system.
  No guarantee Windows can retain these resources through forced teardown.
- Stage 33: arm status, armed flag, reached state (0 unarmed; 1 already
  claimed; 2 PCI/BAR validation; 3 glue; 4 MMIO map; 5 baseline link;
  6 DMA adapter; 7 DMA extent; 8 final qualification; 9 live attempt),
  BAR status, gate status, PCI command and link.
- Stage 37: prepublication logical addresses and context. Stage 34:
  result (0 completion, 1 inherited precondition, 2 mask, 3 TX base/readback,
  4 TX start, 5 live layout, 6 completion corruption, 7 timeout), published,
  completed, polls, final TX current and descriptor words 0/2.
- Stage 35: stop reason (0 observed stopped; 1 inaccessible; 2 mask;
  3 TX inaccessible; 4 RX/idle check; 5 TX timeout), TX/RX controls,
  pending count, stable sample count, mask and retained flag.
- Stage 36: guard reason, TX words 1/3, untouched idle descriptors
  (255 expected), frame intact, allocation guards, retained flag.
  The hardware test is pending; host mocks validate the state machine,
  not electrical transmission. Capture from another device to verify
  actual wire traffic.

---

# Baikal MTS: inherited ring register qualification (Ethernet 1.0.0.11, glue 1.0.0.2, M4a)
This remains a diagnostic driver. **Expect Code 0, media disconnected. No live Ethernet traffic or DMA publication.** Use the existing authorized signing workflow or a dedicated test-mode Windows installation. Do not change the working firmware, GPU package or signing configuration.

## Test
1. Keep the previous known-good test package and a recovery path. Extract the new Actions artifact.
2. Keep the known-good glue 1.0.0.2 if already installed and started. Otherwise run `ps4mtsglue/install.cmd` as administrator first; confirm that the glue function starts (Code 0). Do not proceed if Windows crashes or glue cannot start.
3. Run `ps4gbe/install.cmd` as administrator. Confirm Ethernet 1.0.0.11, attach the Ethernet cable, and wait for the adapter to start. If Code 0, restart the Ethernet device once using its exact instance ID:
   `pnputil /restart-device "<Ethernet instance ID>"`
4. From the extracted artifact root, in administrator PowerShell:
   `powershell -NoProfile -ExecutionPolicy Bypass -File .\Collect-MtsProbe.ps1`
5. Return mts-probe.txt and install.log if either installation fails. If the idle-stop probe fails, do not repeatedly restart the adapter; cold power cycle and revert to the known-good package if necessary. Review instance IDs and MAC values before public sharing.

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
- 14 (Ethernet 1.0.0.5): MDIO result, last attempted step, PHY ID2/ID3,
  current page, BMCR, last raw SMI word.
- 15: MDIO result/step, native Clause 45 MMD30:0147 (read, not cleared),
  first/second BMSR, MAC04 after all successful transactions, last SMI.
  Unknown/unread values use 0xffffffff. Steps 1/2 ID, 3 page, 4 BMCR,
  5 MMD address, 6 MMD read/reread, 7/8 BMSR. Nonzero reason aborts
  further SMI commands. Only the exact hardware-backed idle baseline
  (BAR, PCI command/class, clock, MAC/filter/mask, TX/RX controls) allows
  the transaction sequence, with an additional IRQL and control check.
- 16 (Ethernet 1.0.0.6): restore result, last attempted step, MMD before/after,
  data-write attempted, MAC04 after, number of nominal 50 ms waits.
  Step 1 address, 2 data write, 3 readback address, 4 readback data,
  5 carrier wait (maximum twenty sleeps), 6/7 BMSR. Reason 12 unexpected
  MMD value, 13 nonzero readback, 14 invalid BMSR. Restore only after
  successful M1a with expected PHY ID/page/BMCR and idle controls; no retry.
- 17: restore result, BMSR twice, last SMI, TX/RX controls, MAC04.
- 18 (Ethernet 1.0.0.7): unpublished DMA qualification result,
  NDIS registration status, SG-list bytes, system DMA alignment,
  number of allocations/frees and total original allocation bytes.
- 19: each requested TX ring/RX ring/TX pool/RX pool (index 0..3),
  result, original NIC logical address low/high and allocation length,
  32-bit aligned subrange address and usable length.
- 20: result, TX/RX ring base before and after, TX/RX controls afterward.
  DMA reasons: 1 precondition, 2 registration, 3 alignment, 4 allocation,
  5 invalid 32-bit range, 6 aligned range does not fit, 7 overlap,
  8 inherited ring overlap, 9 hardware state changed. All allocations
  are released even on refusal, using the original NDIS parameters.
- 21 (Ethernet 1.0.0.8): descriptor verification result, TX/RX verified
  slot counts, zero/padding bytes checked and aligned TX ring/RX ring/RX
  pool logical addresses. Expected 0, 256, 256, 0xc6000. Reason 10 =
  unpublished descriptor or zero-fill mismatch.
- 22: read-only standard PCI capability chain result, count, PCIe offset,
  capability header, Device Capabilities, Device Control/Status, IRQ
  flags (MSI present/enabled bits 0/1, MSI-X present/enabled bits 2/3).
  Reason 0 = successful PCIe inventory; 1 no list, 2 read failure,
  3 non-type-0 header, 4 malformed/cyclic list, 5 no PCIe capability.
  FLR advertisement and pending-transactions sample are not a shutdown
  guarantee.
- 23 (Ethernet 1.0.0.9): standard bus device-reset interface query NTSTATUS,
  size/version, supported-reset-type mask, reset callback present, reference released.
  No reset call is made.
- 24: NDIS initialization status, private receive MDLs/NBLs allocated,
  NDIS data-buffer access checks (expected 256 each), DMA retained,
  NBL pool allocated, DMA published (always zero).
- 25: pause=1, restart=2, halt=3; paused/halting flags; publication always zero.
- 26: actual MDLs/NBLs freed, unpublished DMA buffers freed, DMA registration
  released, publication always zero. Expected 256/256/4/1 on a full halt.
Registers are sampled individually; this is not an atomic snapshot.
The single qualified PHY restore is the only PHY-data modification.
No MAC control, PCI or glue writes, DMA publication, IRQ registration,
hardcoded glue mapping or Sky2 reset from Baikal. Prior probe-only builds intentionally returned Code 10; M3a starts disconnected only if all qualification passes.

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
The 1.0.0.1 hardware probe code was unchanged. On the PS4, disable/remove the old glue package before
testing the replacement and keep a recovery path. Do not reinstall the
1.0.0.0 image. No change to the firmware, GPU or production signing.

## Hardware result: glue 1.0.0.1 + Ethernet 1.0.0.4
On CUH-2002B, glue 1.0.0.1 started without a crash, PnP problem code 0.
Stages 10/11 confirm identity 104D:90DB, PCI command/status 0x00100546,
BAR2 0xc8800004 upper zero, 7 raw and translated descriptors, gate
physical 0xc8910450, value 0. Latest Ethernet stages 3/8/13 show MAC04
0x00000b18, MAC08 0x0f597c00, filter 0x85, controls zero, mask 0x1018,
valid inherited MAC, baseline issues zero, SMI00 0x79498100. MAC link
bit remains down; speed/duplex fields alone do not establish carrier.
Inherited TX/RX ring bases are unchanged; current pointers vary by boot.
This closes the glue observation milestone, **not** the ownership contract
for DMA. Version 1.0.0.5 qualifies PHY0: read IDs, page and BMCR, and only
if expected (03a2:9441, page 0, BMCR 1040) read MMD30:0147 via native
address/read phases then BMSR twice. No PHY setting writes, no data-plane
publication. No glue reinstall required. Prefer cold boot/cable attached;
if baseline rejected, collect the report rather than forcing writes.

## Hardware result: Ethernet 1.0.0.5, M1a (CUH-2002B)
Stages 14/15: reason 0, step 8; PHY ID 03a2:9441, page 0, BMCR 1040;
MMD30:0147 = 0010; BMSR twice 7969 (autoneg complete, no link);
MAC04 00000b18, SMI 79698100. This matches the tested Linux MTS2 inherited
PHY state and shutdown residue. Version 1.0.0.6 qualifies the same readings
on every start and performs only the Linux native address command
01471e20 followed by the zero data-write command 00001e60 for value 0010;
already zero skips the write, any other value refuses. Read back after
re-addressing. Observe physical carrier for up to twenty nominal 50 ms
sleeps; read BMSR twice again and confirm engine controls remain zero.
Link state is not published to NDIS yet; no descriptors or ring addresses
are changed. A zero readback may coincide with no link (e.g. disconnected
cable); that is not a restore failure. Use a dedicated recoverable test OS.

## Hardware result: Ethernet 1.0.0.6, M1b (CUH-2002B)
Stages 16/17 reason 0; MMD before 0010, after 0000, one write attempted;
MAC04 00000b19, BMSR twice 796d, physical 1000 Mbps full-duplex carrier and
autoneg complete. Both TX/RX controls remain zero. This closes the
physical PHY link milestone, not NDIS media indication or traffic.

## M2a: unpublished NDIS common-buffer qualification
After successful PHY qualification and exact inherited idle ring bases
10000000/10004000, register NDIS bus-master scatter/gather DMA without
64-bit address flag (registration attributes already established).
Query NdisMGetDmaAlignment; require a power of two dividing 0x600.
Allocate four NDIS shared-memory extents (two 0x8000 allocations with
0x4000-aligned 0x4000 usable rings; two 0x61000 allocations with
0x1000-aligned 0x60000 usable pools, 256 x 0x600 byte slots each).
Each entire allocation and the aligned subrange must lie in the 32-bit
NIC logical address range. Validate CPU/cache alignment and disjoint
extents, including inherited ring regions. No CPU initialization, SG-list
requests, MMIO pointer publication or engine activity. Free all original
NDIS allocations in reverse order and deregister DMA before returning
the intentional start failure. Capture ring/control recheck. Allocation
alone does not prove DMA translation on actual silicon or safe teardown.
The next prerequisite for actual DMA is a live glue-owner contract,
descriptor initialization/model tests, and a Windows-safe drain strategy.

## Hardware result: Ethernet 1.0.0.7, M2a (CUH-2002B)
2026-12-20 17:09 AEDT: stages 18/19/20 all reason zero; registration
status zero, SG list size 0x1c0, DMA alignment 1, allocated/freed 4/4,
raw total 0xd2000. All four NIC logical addresses were below 4 GiB
with upper dwords zero and ring alignment satisfied. Original TX/RX
bases 0x10000000/0x10004000 and both zero controls remained unchanged.
PHY BMSR twice 0x796d, MAC04 0xb19; glue 1.0.0.1 still started.
This establishes actual NDIS common-buffer allocation capability,
not that the NIC can safely fetch the buffers.

## M2b: descriptor preparation and PCIe teardown evidence
Initialize all four qualified CPU-accessible aligned extents only after
all four allocations pass. On little-endian AMD64, descriptor layout is
16 bytes (four DWORDs); TX idle COWN and last-slot EOR, word 2 sentinel
0xffff0000; RX length 0x600 plus last-slot EOR, word 1 = RX slot's NIC
logical address, remaining words zero. Read back all 512 descriptors
and every byte of unused ring padding and zero-filled packet pools.
The probe never publishes descriptors; the buffers are freed normally.
The independent read-only PCI standard capability walker is bounded,
validates aligned offsets and cycles, and reports PCIe FLR advertisement,
transaction pending and MSI/MSI-X enable state. Do not initiate reset
or manipulate bus-owned header/capability fields. Next investigate the
Windows device-reset interface and live glue owner contract before any
engine enable. Code 10 still intentional; only update Ethernet.

## Hardware result: Ethernet 1.0.0.8, M2b (CUH-2002B)
2026-12-20 17:17 AEDT: stages 18/19/20/21/22 all reason zero. TX and
RX verified 256 each, zero bytes 0xc6000, all four allocations freed.
Physical 1000 Mbps full-duplex link remains up. PCIe cap at 0x80,
header 0x0002e010, device capabilities 0x00008560 (FLR not advertised),
Device Control/Status 0x000b0910 (pending bit clear on sample), MSI
present and enabled, MSI-X absent. This is not a DMA drain guarantee.

## M3a: disconnected NDIS lifecycle and reset interface inventory
Keep the verified, unpublished NDIS DMA generation through the
adapter lifetime; qualify all 256 separate non-DMA receive MDLs/NBLs
using the NDIS data-buffer accessor. Establish valid general attributes,
report media disconnected, reject all sends without queueing; never
indicate receives. Pause/restart/halt/shutdown branch before legacy
Sky2 callbacks; common buffers are freed in reverse allocation order
at failure/halt, and no MMIO mapping, timer or IRQ handler remains.
Read the inherited MAC through the already-qualified mapped BAR; no
legacy SPM MAC read or offload activation. Query the documented bus
reset interface (version 1), release any returned reference immediately,
and do not call DeviceReset. This tests NDIS code 0 and PnP lifecycle
without pretending actual traffic or that DMA teardown is solved.
The next work is live glue ownership plus a supported drain or reset
mechanism; no publication until that is qualified.

## Hardware result: M3a (Ethernet 1.0.0.9, CUH-2002B)
The returned hardware report confirmed Code 0 and media disconnected, 256 MDLs/NBLs verified, four unpublished coherent DMA buffers retained, and successful pause/halt/restart with 256 MDLs, 256 NBLs and four DMA buffers freed. Fresh initialization restored the generation. Physical PHY link was 1000 Mbps full duplex. The version-1 bus reset interface was returned and dereferenced, but SupportedResetTypes was zero. PCIe FLR was not advertised. No reset can be assumed available.

## M3b: live gate snapshot, idle control and packet models
- Glue 1.0.0.2 publishes a private kernel-only device interface after PnP start and exact identity/resource qualification. Keep only the validated gate DWORD mapped, read it under a spinlock, and revoke access on stop, surprise removal, removal or a non-D0 power request. D0 alone does not requalify it. No writes to glue registers, no user-mode interface access.
- Ethernet queries exactly one enabled glue interface and accepts only version 1, correct PCI identity/location, gate zero, nonzero generation and live flag. A failed query skips idle-stop testing rather than making up an owner. This is a snapshot, not a persistent DMA lease.
- With the existing hardware qualification and a live gate snapshot, verify both engine controls are already idle, ring bases match the observed inherited baseline, pointers are in the inherited rings and the mask is 0x1018. Mask interrupts, issue the stop commands, bound the poll and verify stable pointers and bases before restoring the original mask. No ring-base change, interrupt acknowledgement, start command or doorbell. Failure rejects the new instance; an intermediate mask may remain changed. A successful idle stop does NOT prove in-flight DMA can be drained.
- Implement TX/RX descriptor ownership and validation against the unpublished test allocations: bounded TX length, minimum frame padding, reject tagged frames, full-ring protection, retire completed TX, validate RX addresses/status/length, recycle RX ownership last. Exercise 257 TX submissions/completions including wrap and 128 accepted / 128 CRC-dropped synthetic RX completions. Reinitialize and reverify all descriptors and buffers before retaining them. Still no NDIS sends or receive indications.
- Stage 27: glue interface status, enable, generation, gate mapping.
- Stage 28: Ethernet live snapshot query; status, count, version, PCI ID, raw gate, generation, flags.
- Stage 29: packet self-test result, TX submitted/retired, RX accepted/dropped, full-ring refusal, final revalidation.
- Stage 30: idle stop reason (0 success, 1 precondition, 2 mask readback, 3 TX stop, 4 RX stop, 5 changed state, 6 mask restoration), TX/RX controls, initial/final mask, stable pointer flags. Stage absent if the glue query or prior qualification did not qualify the probe.

Next hardware gate: verify stages 27–30, PnP restart and absence of bugchecks. Before publishing DMA, establish a reliable engine drain and halt/removal contract or equivalent containment. Do not use the Linux permanently retained DMA model as a Windows lifecycle contract.

## Hardware result: M3b (Ethernet 1.0.0.10, glue 1.0.0.2, CUH-2002B)
2026-12-21 01:03 AEDT: both device nodes started with Code 0. Stage 27
interface status 0, enabled 1, generation 1, gate mapped 1. Stage 28
status 0, one interface, version 1, ID 90db104d, gate 0, live flag 1.
Stage 29 reason 0, 257 TX submissions/retirements, 128 RX accepted,
128 synthetic CRC drops, ring-full refusal and revalidation both true.
Stage 30 reason 0, TX/RX controls zero, 0x1018 mask restored, both
inherited pointers stable. No active DMA was started.

## M4a: inherited register sequence and idle transaction inventory
- After the previously qualified glue/PHY/DMA/idle stop gates, locate the
  standard PCIe capability using the bounded existing walker. Sample the
  standard Device Status Transactions Pending bit eight times with 1 ms
  nominal intervals, both before and after the inherited-ring test.
- With both engines stopped, mask interrupts and replay the Linux MTS2
  programming order (TX base/current, RX base/current), using **only the
  already-inherited ring base values**, never an NDIS DMA allocation
  address. Verify the current fields rebase to the same inherited base,
  hold them stable across eight samples, and restore original cursors and
  mask. Refuse on any unexpected state. No inherited RAM dereference,
  no START/RESUME, interrupt ACK, PCI config write or new DMA publication.
- Stage 31 reason 0 success; 1 precondition, 2 mask, 3 TX write/readback,
  4 RX write/readback, 5 instability, 6 restoration, 7 mask restoration.
  Remaining fields: original TX/RX cursor, rebased TX/RX cursor, restored
  flags. Stage 32 phase 1 before / 2 after, reason 0 clear samples, 1
  invalid capability/precondition, 2 failed read, 3 pending observed;
  records PCIe offset, sample count, pending count, first/last status.
  If qualification fails do not repeatedly retry; cold power cycle and
  return to the known-good package. Intermediate mask/cursors can remain
  changed if hardware fails readback.
- Collector now inventories the device's read-only DMA remapping policy,
  DeviceGuard capability and system ACPI table signatures (IVRS).
  Do not alter the firmware, driver-signing, boot, graphics or global
  IOMMU policies. Capability and idle pending observations are NOT an
  active-DMA teardown guarantee.

## References and gates
- https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/ndis/nf-ndis-ndismgetbusdata
- https://learn.microsoft.com/en-us/windows-hardware/drivers/kernel/working-with-guid-device-reset-interface-standard
- https://github.com/meerzulee/linux-psx/blob/HEAD/docs/ETHERNET.md
- https://github.com/meerzulee/linux-psx/blob/HEAD/platforms/ps4/patches/6.18-baikal-mts2/0700-network-mts/0001-net-ps4-add-continuous-polled-baikal-mts.patch
- https://github.com/Gcsman110/ps4-mts-linux-driver/blob/HEAD/docs/baikal-gbe-register-map.md

The GPL-2.0 Windows driver uses documented hardware facts from the GPL-2.0
Linux references above, with attribution. Linux has demonstrated traffic on
its hardware, but its retained DMA model is not a Windows halt contract.
M4a adds mocked cases for register readback, pointer restoration, unexpected progress, PCIe pending and the integrated gated path. M4a hardware results passed as recorded above. No DMA publication, MSI changes, offload activation or reset until the lifecycle safety gates pass.



## M7 — native Ethernet over a split WDM/NDIS driver (experimental)

M6 hardware report collected 2026-12-21 01:50:33 AEDT, owner 1.0.0.14:
stage 39: published 1, seen 51, good 51, dropped 0, marker matched 1
(length 74); stage 40 stop passed, pending 0, stable 8, retained 1;
stage 41 all 256 addresses, ring padding and raw guard intact. Earlier
M5 TX was captured at the remote Linux host. The two tests were isolated.

M7 1.0.0.15 uses the same PCI function owner service `ps4mtstxprobe`
(mode 3, volatile arm only) and a new root-enumerated NDIS 6.30 miniport
`ps4mtsnet`. The network frontend is not a software NAT/vNIC: packets go
via a private kernel-only copy ABI to the physical Ethernet controller.
The boot-owned 32-bit coherent allocation contains disjoint 16 KiB-aligned
TX/RX rings and pools. It is retained even on stop/fault. Only the exact
qualified PCI resources are mapped; firmware and glue are unchanged.
Both engines run masked, polled, single in-flight TX, RX ring recycled
after copying; no interrupt, checksum, LSO, VLAN, or wake support. Only
the inherited 1 Gb/s full duplex link is qualified. Source MAC is the
physical MAC; software packet filtering is applied before indication,
but hardware promiscuous/multicast filter behavior is still unverified.
NDIS pause joins the worker's in-flight send and synchronous RESOURCES RX
indication; NDIS buffers never become hardware DMA targets. Power change
or fault terminally stops the generation. A cold power cycle is needed
between tests. Native Linux MTS2 is the descriptor/doorbell reference.
Stop/drain is still not provable; no IOMMU containment/FLR is known.
This is not suitable for production or a data-bearing Windows install.

Stages 44 (state 9 = both rings started, private interface enabled),
45 (actual TX retire/RX copy counters), 46 (terminal fault/stop),
47 (NDIS initialization status), 48 (start controls and current pointers).

Hardware steps: full shutdown (`shutdown /s /t 0`, no hybrid/sleep);
boot, install the new unarmed owner, arm once with `Arm-Live.ps1`,
install the root frontend with `ps4mtsnet/install.ps1`; inspect
`Get-NetAdapter`, `ipconfig /all`, and attempt DHCP/ARP/ping on the
local wired LAN. Collect the updated `Collect-MtsProbe.ps1 -Hours 1`.
If frontend fails to initialize, do not restart/remove the physical
owner; collect and cold shut down. A subsequent cold boot intentionally
has an unarmed physical owner and the installed frontend may show Code 10
until arm and frontend restart; that is not hardware failure.
Do not re-arm, change glue, suspend, hibernate, hot-remove, restart the
physical device or install another physical driver while DMA is published.



## M8 — performance pass 1: batched native datapath (1.0.0.16)

M7 1.0.0.15 worked on the PS4 Slim: NDIS Ethernet Up 1 Gb/s full
duplex, real DHCP lease 192.168.1.178/24 from the router, IPv6
addresses. Report collected 2026-12-21 03:31:30 AEDT: 325,929,805 RX
bytes, 69,407,578 TX bytes, 226,593 received frames and 151,092 sent
frames, no reported NDIS errors/discards, stage 45 fault 0, active 1.
User reported about 130 Mbps vs ~960 Mbps on their normal PC.
One-shot TX/RX and M7 are known recovery packages. The throughput
comparison's direction and test path are not yet known.

M8 keeps the existing M7 hardware configuration, fixed DMA pool and
boot-lifetime retention, PnP/power/fault policy, PHY, glue and signing.
The versioned kernel-only batch exchange ABI v2 replaces the three
per-packet requests with one bounded TX/RX/status operation. Submit
up to 32 frames and allow a maximum of 128 outstanding TX descriptors
within the same 256-slot ring; retire only the consecutive validated
COWN/writeback prefix. Kick TX once per submitted batch and RX once
per poll. RX examines up to 32 descriptors and returns a compact batch
of copied frames. The NDIS miniport uses 32 independent, preallocated
CPU-side NBL/MDL pairs and one synchronous RESOURCES indication per
batch; none of that memory is a hardware DMA target. The bounded NBL
queue and worker-owned job and frame ledgers preserve multi-NB NBLs,
actual retirement before send completion, pause flush and halt join.
Pause/fault only release NDIS-side CPU ownership. An old generation's
pending copies must retire before a reconnected frontend submits.
Active and short post-activity polls have no sleep; idle polling waits
with a finite empty-poll budget. No checksum/LSO, interrupts, jumbo
frames, VLAN, or additional hardware registers are introduced.

Stage 49 reports exchange count, TX/RX batch counts, TX outstanding
high-water mark, maximum RX batch, full RX budgets and empty polls.
Host tests exercise 2523 TX/600 RX, 128 outstanding full window, FIFO
prefix, ring/counter wrap, padding/length/address/timeout checks and
the actual frontend ledger for multi-NB, partial retire, pause and error.
This is a throughput experiment, not a claim of gigabit payload speed.
Retest both upload and download on the same LAN/test endpoints; record
the M7 baseline and M8 results, preferably wired peer iperf3. Capture
the new collector report. Only install after full cold shutdown from
M7, with the same M7 install/arm/install sequence but both drivers at
1.0.0.16. M7 ABI v1 and M8 ABI v2 intentionally refuse to mix.


### M8 physical hardware acceptance (2026-12-21 AEDT)

**Known-good experimental baseline:** source `d6411d6903f579db07708cca9d5898bb227583e4`,
CI run [50651933124](https://github.com/Beast9265/PS4-EDK2/actions/runs/50651933124),
artifact [17376453292](https://github.com/Beast9265/PS4-EDK2/actions/runs/50651933124/artifacts/17376453292).
Test on CUH-2002B Baikal, Windows 11, owner 1.0.0.16, glue 1.0.0.2.
Operator reported "1gbps now" versus approximately 130 Mbps with M7.
Exact speed-test result, test direction and methodology were not supplied;
this is a user-reported performance milestone, not a certified line-rate
bidirectional benchmark.

Report collected 03:53:31 AEDT, current M8 owner start 03:51:31:
- PCI glue, hardware owner and NDIS root device all started, problem code 0.
- NDIS initialization stage 47 status 0; Ethernet Up at 1 Gbps,
  valid DHCP IPv4 lease and IPv6 address.
- 1,229,740,128 received bytes / 813,866 indicated frames;
  7,414,585 transmitted bytes / 107,469 frames.
- NDIS RX/TX packet error and discard counters all zero.
- Latest stage 45: active 1, fault 0, 98,647 TX submitted and
  98,647 completed, 751,875 RX good, 0 RX descriptor drops.
  These are earlier milestone snapshots, not the final interface counters.
- Latest stage 49: 131,072 exchanges, 37,830 TX batches, 38,581 RX
  batches, TX high water 32, RX high water 32, 16,381 full RX budgets.
  Hardware batching was exercised; full 128-outstanding limit was not
  demonstrated on this run.
- No stage 46 terminal event after current M8 start. The older M7
  shutdown at 03:44:40 logged reason 11 (expected shutdown notification),
  submitted/completed 153,986 and 0 RX drops; this is NOT proof of drain.
  The subsequent unarmed frontend initialization failure before M8
  activation is expected by the explicit opt-in design.

Keep this artifact for rollback. Do not infer measured gigabit upload
from these largely receive-heavy counters. Next qualification: wired
bidirectional throughput, extended duration under load, CPU usage and
shutdown/power state safety. DMA containment (IVRS/functional reset)
remains unproven; do not enable automatic live initialization, free
published DMA, or test sleep/hibernate simply because throughput passed.



## M9 — controlled terminal DMA stop (1.0.0.17)

M8 gigabit throughput is hardware-reported. Preserve its DMA configuration,
batch size, queue and scheduling. M9 adds a deliberately manual test,
not permanent boot activation. Both owner and frontend must be 1.0.0.17,
private ABI v3; old one-shot diagnostic modes remain unchanged.

1. Full shutdown from the old live driver, then cold boot. Use the
   existing test-signing installers for the owner and NDIS frontend;
   arm the new owner once before restarting/installing the frontend.
   Glue, original GPU/firmware/CKS packages do not need updating.
2. Verify DHCP and traffic at normal speed. Stop any speed test, save
   work, stay at the local console, and do not sleep, unplug, restart,
   disable or uninstall devices during the experiment.
3. From the extracted package root run
   `powershell -NoProfile -ExecutionPolicy Bypass -File .\ps4mtsnet\Measure-Stop.ps1`.
   Ethernet intentionally disconnects; no restart within the same boot.
4. Run `powershell -NoProfile -ExecutionPolicy Bypass -File .\Collect-MtsProbe.ps1`
   and save/send the report before a full shutdown (`shutdown /s /t 0`).

The frontend consumes an administrator-set volatile one-shot request at
PASSIVE_LEVEL, stops accepting NBLs, disconnects and returns CPU-owned
jobs. The owner rejects additional exchanges, drains the published TX
prefix (up to one second), writes the proven STOP controls, and polls
for zero controls (up to one second). Eight spaced samples must show
unchanged bases/cursors, zero controls, expected mask and no PCIe
Transactions Pending. All TX descriptors must be idle, all RX buffer
addresses intact, both ring paddings and both raw canaries intact.
A power/PnP invalidation interrupts the measurement. Config reads use
the existing PCI read-config method; the deadlines bound polling, not
lower-stack IRP completion. This is only a controlled local experiment.

Stage 50: reason 0 clean observation; 1 precondition; 2 drain timeout or
invalid descriptor; 3 invalidation/layout failure; 4 stop timeout;
5 invalid config or pending transactions; 6 unstable readback; 7 guard
failure. Stage 51: guard status 0, TXIdle=256, RXAddresses=256,
RingPadding=1, RawGuard=1, Retained=1 expected. Stage 52: TXSubmitted
equals TXCompleted, ring bases and cursors recorded. Stage 53:
frontend IOCTL result zero. Stage 46 Fault=9 and Active=0 indicates
intentional terminal stop; other results require review.
These observations do NOT establish bus-master quiescence or a DMA
fence. No reset, PCI config write, rebase, resume or free is performed;
the original common buffer and references stay retained for the boot.
Automatic startup remains gated pending physical evidence.


### M9 hardware qualification (2026-12-21 AEDT)

Measured stop at 04:21:07 after 209309 TX submissions/completions and
817041 good RX frames, 0 hardware drops. Stage 46 Fault=9 Active=0
(intentional), stage 50 reason=0, no outstanding before or after,
both controls zero, no pending samples, 8/8 stable. Stage 51 all 256
TX descriptors idle, all 256 RX addresses intact, both paddings/raw
guards clean, DMA retained. Stage 52 submitted=completed, stage 53
status=0. NDIS reported Disconnected, zero packet/discard errors;
received 1180372604 bytes and sent 155148696 bytes. This is an idle
TX stop after substantial traffic, not proof of safe drain under
continued TX, DMA isolation, FLR, memory release, or warm reboot.

## M10 — one-shot automatic cold-boot qualification (M9 binaries unchanged)

`net/Schedule-NextColdBoot.ps1` is optional and does not install or
modify any driver, firmware, certificate or boot policy. Download it
to the PS4 via USB if already disconnected. With M9 installed and
the measured stop successfully completed in **this** Windows boot,
run elevated:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\Schedule-NextColdBoot.ps1 -ConfirmColdBoot
shutdown /s /t 0
```

Wait for the PS4 to be completely powered off, then power on manually.
Do not use Restart, sleep or hybrid shutdown. The task cannot prove
a physical cold boot. Windows Task Scheduler starts the one-shot
action 30s after startup under SYSTEM; it disables itself before
consuming the boot request, checks that the OS boot time changed,
requires exact M9 owner/front and glue versions and root Code 10,
then runs the existing volatile one-attempt arm sequence and restarts
only the root NDIS frontend. It will not retry or reinstall anything.

After login:

```powershell
Get-ItemProperty HKLM:\SOFTWARE\PS4MTS\NextBootTest
Get-NetAdapter
powershell -NoProfile -ExecutionPolicy Bypass -File .\Collect-MtsProbe.ps1 -Hours 1
```

Expected status Up, Detail Link: 1 Gbps; report stage 44 state 9 and
stage 47 status 0. If failed, do not manually re-arm in this boot;
collect the report and fully shut down. To cancel a pending test
before shutdown or remove the disabled task afterward:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\Schedule-NextColdBoot.ps1 -Cancel
```

The scheduled payload is embedded, not loaded from a mutable file
under a user directory. Permanent startup, active TX stop, actual
warm reset, power management and DMA release are not qualified.
