/** @file
  PS4 southbridge IOMMU (AMD-Vi at 0xFC000000) bring-up.

  The kexec loader turns the IOMMU off.  The Aeolia/Belize southbridge only
  gets its interrupts to the CPUs through AMD-Vi interrupt remapping: the
  glue (00:14.4) sends every 00:14.x MSI with its own requester ID and the
  index of an interrupt remapping table entry as data.  This driver puts the
  IOMMU back into the state Linux runs it in (traces/iommu-linux.txt):

    - DMA: every device passes through untranslated (V, TV, mode 0, IR, IW)
    - interrupts: 00:14.4 owns a 512-entry remapping table, the other
      00:14.x functions send none of their own
    - control register as Linux (coherent table walks), minus the IOMMU's
      own event interrupt, which nobody handles here

  It runs from the entry point, before any bus driver starts DMA, so a wrong
  table shows up at once in the firmware (USB stops working) instead of only
  under an OS.  The remapping table entries are filled in by whoever routes
  an interrupt (Ps4HvDxe for Windows); an OS with its own AMD-Vi driver
  (Linux) gets the IOMMU handed over switched off, as the loader left it.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>

#define IOMMU_BASE      0xFC000000ULL       // IVRS (IVHD 00:00.2)
#define R_DEVTBL        0x0000
#define R_CMDBUF        0x0008
#define R_EVTLOG        0x0010
#define R_CONTROL       0x0018
#define R_EXTFEAT       0x0030
#define R_CMD_HEAD      0x2000
#define R_CMD_TAIL      0x2008
#define R_EVT_HEAD      0x2010
#define R_EVT_TAIL      0x2018
#define R_STATUS        0x2020

#define CTL_IOMMU_EN    BIT0
#define CTL_EVTLOG_EN   BIT2
#define CTL_CMDBUF_EN   BIT12
// Linux runs 0x1C8D: IommuEn, EventLogEn, EventIntEn, InvTimeOut = 100b,
// Coherent, Isoc, CmdBufEn.  EventIntEn (bit 3) is left out.
#define CTL_LINUX       0x1C85ULL

#define DTE_PASSTHROUGH 0x6000000000000003ULL   // V, TV, mode 0, IR, IW
#define DEVID_SB(Fn)    (0xA0 + (Fn))           // 00:14.fn
#define IRT_ENTRIES_LOG 9                       // 512 entries, as Linux
#define RING_PAGES      2                       // 512 entries of 16 bytes
#define RING_LEN_FIELD  (9ULL << 56)
#define RING_BYTES      (RING_PAGES * EFI_PAGE_SIZE)

// Installed by Ps4HvDxe when it launches: the hypervisor keeps the IOMMU.
STATIC EFI_GUID  mPs4HvLaunchedGuid = {
  0x5c0e2b7a, 0x91d4, 0x4f3e, { 0x8a, 0x16, 0x3d, 0x70, 0xb2, 0xc5, 0xe9, 0x41 }
};

STATIC EFI_PHYSICAL_ADDRESS  mTables;      // device table, command buffer, event log, interrupt table
STATIC UINT64                mEvtSeen;     // event log tail already printed

STATIC
UINT64
IoRd (
  IN UINTN  Reg
  )
{
  return MmioRead64 (IOMMU_BASE + Reg);
}

STATIC
VOID
IoWr (
  IN UINTN   Reg,
  IN UINT64  Value
  )
{
  MmioWrite64 (IOMMU_BASE + Reg, Value);
}

/** print what the IOMMU logged since the last call **/
STATIC
VOID
DumpEvents (
  VOID
  )
{
  UINT64  *Ev   = (UINT64 *)(UINTN)(mTables + 4 * EFI_PAGE_SIZE);
  UINT64  Tail  = IoRd (R_EVT_TAIL) & (RING_BYTES - 1);

  while (mEvtSeen != Tail) {
    UINT64  Lo = Ev[mEvtSeen / 8];

    DEBUG ((
      DEBUG_ERROR,
      "PS4IOMMU: event code %x dev %04x flags %03x addr %lx\n",
      (UINT32)(Lo >> 60),
      (UINT32)(Lo & 0xFFFF),
      (UINT32)((Lo >> 48) & 0xFFF),
      Ev[mEvtSeen / 8 + 1]
      ));
    mEvtSeen = (mEvtSeen + 16) & (RING_BYTES - 1);
  }

  IoWr (R_EVT_HEAD, Tail);
}

STATIC
VOID
EFIAPI
EventTimer (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  DumpEvents ();
}

/**
  Leaving the firmware.  Under the hypervisor (Windows) the IOMMU stays on:
  Ps4HvDxe routes the guest's interrupts through the remapping table.  Any
  other OS brings its own AMD-Vi driver and expects what the kexec loader
  hands to Linux: the IOMMU off.
**/
STATIC
VOID
EFIAPI
OnExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  VOID  *Hv;

  DumpEvents ();
  if (EFI_ERROR (gBS->LocateProtocol (&mPs4HvLaunchedGuid, NULL, &Hv))) {
    IoWr (R_CONTROL, IoRd (R_CONTROL) & ~(UINT64)(CTL_IOMMU_EN | CTL_EVTLOG_EN | CTL_CMDBUF_EN));
  }
}

EFI_STATUS
EFIAPI
Ps4IommuDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;
  EFI_EVENT   Event;
  UINT64      *Dte;
  UINT64      Cmd, Evt, Irt;
  UINTN       Id, T;

  // Sony southbridge glue present?
  IoWrite32 (0xCF8, 0x8000A400);
  if ((IoRead32 (0xCFC) & 0xFFFF) != 0x104D) {
    return EFI_UNSUPPORTED;
  }

  DEBUG ((
    DEBUG_INFO,
    "PS4IOMMU: before: control %lx devtbl %lx extfeat %lx status %lx\n",
    IoRd (R_CONTROL),
    IoRd (R_DEVTBL),
    IoRd (R_EXTFEAT),
    IoRd (R_STATUS)
    ));

  // device table (2 pages, bus 0), command buffer (2), event log (2),
  // 00:14.4 interrupt table (1): below 4 GiB, kept away from every OS
  mTables = 0xFFFFFFFF;
  Status  = gBS->AllocatePages (AllocateMaxAddress, EfiReservedMemoryType, 7, &mTables);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  ZeroMem ((VOID *)(UINTN)mTables, 7 * EFI_PAGE_SIZE);
  Dte = (UINT64 *)(UINTN)mTables;
  Cmd = mTables + 2 * EFI_PAGE_SIZE;
  Evt = mTables + 4 * EFI_PAGE_SIZE;
  Irt = mTables + 6 * EFI_PAGE_SIZE;

  for (Id = 0; Id < 256; Id++) {
    Dte[Id * 4 + 0] = DTE_PASSTHROUGH;
    Dte[Id * 4 + 1] = 1;                               // domain 1
  }

  for (Id = DEVID_SB (0); Id <= DEVID_SB (7); Id++) {
    Dte[Id * 4 + 2] = BIT0;                            // IV, no table: sends no interrupts of its own
  }

  Dte[DEVID_SB (0) * 4 + 1] |= 3ULL << 40;             // SysMgt, IVRS setting 0x30 for 00:14.0
  Dte[DEVID_SB (4) * 4 + 2]  = Irt | (IRT_ENTRIES_LOG << 1) | BIT0 | (2ULL << 60);   // IntCtl: remap

  AsmWbinvd ();                                        // tables in DRAM before the IOMMU walks them

  IoWr (R_CONTROL, IoRd (R_CONTROL) & ~(UINT64)(CTL_IOMMU_EN | CTL_EVTLOG_EN | CTL_CMDBUF_EN));
  IoWr (R_DEVTBL, mTables | 1);                        // 2 pages
  IoWr (R_CMDBUF, Cmd | RING_LEN_FIELD);
  IoWr (R_EVTLOG, Evt | RING_LEN_FIELD);
  IoWr (R_CMD_HEAD, 0);
  IoWr (R_CMD_TAIL, 0);
  IoWr (R_EVT_HEAD, 0);
  IoWr (R_EVT_TAIL, 0);
  IoWr (R_CONTROL, CTL_LINUX & ~(UINT64)CTL_IOMMU_EN);
  IoWr (R_CONTROL, CTL_LINUX);

  // INVALIDATE_IOMMU_ALL (the extended features advertise IASup): nothing
  // Orbis left cached may survive
  ((UINT64 *)(UINTN)Cmd)[0] = 8ULL << 60;
  ((UINT64 *)(UINTN)Cmd)[1] = 0;
  IoWr (R_CMD_TAIL, 16);
  for (T = 0; (T < 100000) && (IoRd (R_CMD_HEAD) != 16); T++) {
    MicroSecondDelay (10);
  }

  DEBUG ((
    DEBUG_INFO,
    "PS4IOMMU: on: tables %lx control %lx cmd head %lx status %lx\n",
    mTables,
    IoRd (R_CONTROL),
    IoRd (R_CMD_HEAD),
    IoRd (R_STATUS)
    ));
  DumpEvents ();

  // faults (an aborted DMA) show up on the console while the firmware runs
  if (!EFI_ERROR (gBS->CreateEvent (EVT_TIMER | EVT_NOTIFY_SIGNAL, TPL_CALLBACK, EventTimer, NULL, &Event))) {
    gBS->SetTimer (Event, TimerPeriodic, 5000000);     // 500 ms
  }

  return gBS->CreateEventEx (
                EVT_NOTIFY_SIGNAL,
                TPL_CALLBACK,
                OnExitBootServices,
                NULL,
                &gEfiEventExitBootServicesGuid,
                &Event
                );
}
