/** @file
  AP watcher for OS bring-up on the PS4.

  At ExitBootServices (after MpInitLib parked the APs) the BSP wakes one AP
  (APIC id 7) with INIT-SIPI-SIPI into X64/Watch.nasm, copied to a reserved
  page below 1 MiB.  The AP switches to long mode on its own identity page
  tables (0-8 GiB, 2 MiB pages, uncached above 2 GiB) in reserved memory and
  prints a list of MMIO registers plus a VRAM checksum to the Belize UART
  every ~3 s while the OS runs on the BSP.  Boot the OS with one CPU
  (Windows: BCD onecpu) so it never touches this AP.

  Always armed: it only costs one AP, and only after ExitBootServices.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <PiDxe.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Guid/EventGroup.h>
#include <Protocol/Cpu.h>
#include <Protocol/LoadedImage.h>
#include <Library/MemoryAllocationLib.h>

extern UINT8  WatchStart[], WatchEnd[], WatchGdtrBase[], WatchPm32Off[], WatchBaseImm[];
extern UINT8  WatchLm64Off[], WatchCr3[], WatchStack[], WatchCfg[], WatchRanges[], WatchKern[], WatchNmi[], WatchBm[], WatchBspId[];

#define WATCH_APIC_ID  7
#define LAPIC          0xFEE00000ULL
#define GPU            0xE4800000ULL
#define VRAM_FB        0x100000000ULL

// offsets of the 32/64-bit entry points inside Watch.nasm (found by scanning
// for their known first bytes is fragile; the asm exports them instead)
extern UINT8  WatchPm32Entry[], WatchLm64Entry[];

STATIC UINT8      *mPage;      // < 1 MiB trampoline page
STATIC UINT8      *mArea;      // page tables + stack

#define OFF(sym)  ((UINTN)(sym) - (UINTN)WatchStart)

STATIC CONST UINT64  mRegs[] = {
  GPU + 0x1A00 * 4,     // GRPH_ENABLE
  GPU + 0x1A01 * 4,     // GRPH_CONTROL
  GPU + 0x1A04 * 4,     // GRPH_PRIMARY_SURFACE_ADDRESS
  GPU + 0x1A07 * 4,     // GRPH_PRIMARY_SURFACE_ADDRESS_HIGH
  GPU + 0x1A06 * 4,     // GRPH_PITCH
  GPU + 0x1B9C * 4,     // CRTC_CONTROL
  GPU + 0x1B9D * 4,     // CRTC_BLANK_CONTROL
  GPU + 0x1BA6 * 4,     // CRTC_STATUS_FRAME_COUNT (display alive?)
  GPU + 0x1BA3 * 4,     // CRTC_STATUS_POSITION
  GPU + 0x0809 * 4,     // MC_VM_FB_LOCATION
  GPU + 0x081A * 4,     // MC_VM_FB_OFFSET
  GPU + 0x2024,         // MC_VM_FB_LOCATION (CIK byte offset used by the loader)
  GPU + 0x2068,         // MC_VM_FB_OFFSET   (idem)
  0xF8008004ULL,        // ECAM 00:01.0 command/status
  0xF8008010ULL,        // ECAM 00:01.0 BAR0
  0xFC000018ULL,        // IOMMU control
  0xD0382010ULL,        // HPET general config (bit0 = counter running)
  0xD03820F0ULL,        // HPET main counter (low)
  VRAM_FB,              // first framebuffer pixel
  VRAM_FB + (96 / 2) * 4 * 1920 + 48 * 4   // inside the EBS white square
};

STATIC EFI_EXIT_BOOT_SERVICES  mOrigExitBootServices;

STATIC
VOID
WatchStartAp (
  VOID
  )
{
  UINT32  Vec;

  Vec = (UINT32)((UINTN)mPage >> 12);
  MmioWrite32 ((UINTN)LAPIC + 0x310, (UINT32)WATCH_APIC_ID << 24);
  MmioWrite32 ((UINTN)LAPIC + 0x300, 0x0000C500);   // INIT assert, level
  MicroSecondDelay (200);
  MmioWrite32 ((UINTN)LAPIC + 0x310, (UINT32)WATCH_APIC_ID << 24);
  MmioWrite32 ((UINTN)LAPIC + 0x300, 0x00008500);   // INIT de-assert
  MicroSecondDelay (10000);
  MmioWrite32 ((UINTN)LAPIC + 0x310, (UINT32)WATCH_APIC_ID << 24);
  MmioWrite32 ((UINTN)LAPIC + 0x300, 0x00004600 | Vec);
  MicroSecondDelay (200);
  MmioWrite32 ((UINTN)LAPIC + 0x310, (UINT32)WATCH_APIC_ID << 24);
  MmioWrite32 ((UINTN)LAPIC + 0x300, 0x00004600 | Vec);
}

// [0] = #DB count, [1] = bootmgr instructions, [2..11] = ring of the last bootmgr RIPs
STATIC volatile UINT64  mNmiSample[12];

STATIC
VOID
EFIAPI
WatchNmiNop (
  IN EFI_EXCEPTION_TYPE  Type,
  IN EFI_SYSTEM_CONTEXT  Ctx
  )
{
}

/**
  Issue #1 instruction tracer: DR0 execute breakpoint on the Windows Boot
  Manager entry point, then single-step (RFLAGS.TF) every instruction,
  logging RIP into mNmiSample.  The watcher AP prints the ring, so the last
  instruction before the BSP dies is visible on the UART.
**/
STATIC UINT64  mBmBase;
STATIC UINT64  mBmSize;

STATIC
VOID
EFIAPI
WatchDebugHandler (
  IN EFI_EXCEPTION_TYPE  Type,
  IN EFI_SYSTEM_CONTEXT  Ctx
  )
{
  UINT64  Dr6;
  UINT64  N;
  UINT64  Rip;
  UINT64  Ret;

  Dr6 = AsmReadDr6 ();
  Rip = Ctx.SystemContextX64->Rip;
  mNmiSample[0]++;                                  // #DB count
  if ((Rip - mBmBase) < mBmSize) {
    // in bootmgr (entry / return breakpoint, or a step): log and keep stepping
    if (Dr6 & BIT0) {
      AsmWriteDr7 (0);
    }

    N                        = ++mNmiSample[1];     // bootmgr instructions
    mNmiSample[2 + (N % 10)] = Rip;
    Ctx.SystemContextX64->Rflags |= BIT8 | BIT16;   // TF, RF
  } else {
    // stepped out of bootmgr (call into firmware): run firmware at full
    // speed and catch the return address with DR0
    Ret = *(UINT64 *)(UINTN)Ctx.SystemContextX64->Rsp;
    if ((Ret - mBmBase) < mBmSize) {
      AsmWriteDr0 ((UINTN)Ret);
      AsmWriteDr7 (BIT0);
      Ctx.SystemContextX64->Rflags &= ~(UINT64)BIT8;
    } else {
      Ctx.SystemContextX64->Rflags |= BIT8;
    }
  }

  AsmWriteDr6 (0);
}

/**
  TRUE if the loaded PE image's CodeView record names bootmgfw.pdb or
  bootmgr.pdb (Windows Boot Manager).  Only the debug directory is read.
**/
STATIC
BOOLEAN
Ps4IsWindowsBootApp (
  IN CONST UINT8  *P,
  IN UINT64       Size
  )
{
  UINT32       Pe, DirRva, DirSize, Rva, Len, I;
  UINT16       Magic;
  CONST UINT8  *Cv;
  CONST CHAR8  *Name;
  CONST CHAR8  *Base;

  if ((Size < 0x200) || (P[0] != 'M') || (P[1] != 'Z')) {
    return FALSE;
  }

  Pe = ReadUnaligned32 ((CONST UINT32 *)(P + 0x3C));
  if ((Pe > Size - 0x108) || (ReadUnaligned32 ((CONST UINT32 *)(P + Pe)) != 0x4550)) {
    return FALSE;
  }

  Magic = ReadUnaligned16 ((CONST UINT16 *)(P + Pe + 24));
  if (Magic != 0x20B) {
    return FALSE;
  }

  DirRva  = ReadUnaligned32 ((CONST UINT32 *)(P + Pe + 24 + 112 + 6 * 8));
  DirSize = ReadUnaligned32 ((CONST UINT32 *)(P + Pe + 24 + 112 + 6 * 8 + 4));
  if ((DirRva == 0) || ((UINT64)DirRva + DirSize > Size)) {
    return FALSE;
  }

  for (I = 0; I + 28 <= DirSize; I += 28) {
    if (ReadUnaligned32 ((CONST UINT32 *)(P + DirRva + I + 12)) != 2) {   // IMAGE_DEBUG_TYPE_CODEVIEW
      continue;
    }

    Len = ReadUnaligned32 ((CONST UINT32 *)(P + DirRva + I + 16));
    Rva = ReadUnaligned32 ((CONST UINT32 *)(P + DirRva + I + 20));
    if ((Rva == 0) || (Len < 25) || ((UINT64)Rva + Len > Size)) {
      continue;
    }

    Cv = P + Rva;
    if (ReadUnaligned32 ((CONST UINT32 *)Cv) != SIGNATURE_32 ('R', 'S', 'D', 'S')) {
      continue;
    }

    Name = (CONST CHAR8 *)(Cv + 24);
    Base = Name;
    for (Len -= 24; Len > 0 && *Name != 0; Len--, Name++) {
      if ((*Name == '\\') || (*Name == '/')) {
        Base = Name + 1;
      }
    }

    if ((AsciiStriCmp (Base, "bootmgfw.pdb") == 0) || (AsciiStriCmp (Base, "bootmgr.pdb") == 0)) {
      return TRUE;
    }
  }

  return FALSE;
}

STATIC VOID  *mWatchImageReg;

STATIC
VOID
EFIAPI
WatchImageLoaded (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EFI_HANDLE                 *Handles;
  UINTN                      Count, Index;
  EFI_LOADED_IMAGE_PROTOCOL  *Li;
  CONST UINT8                *P;
  UINT32                     Pe;
  UINT64                     Entry;

  while (!EFI_ERROR (gBS->LocateHandleBuffer (ByRegisterNotify, NULL, mWatchImageReg, &Count, &Handles))) {
    for (Index = 0; Index < Count; Index++) {
      if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiLoadedImageProtocolGuid, (VOID **)&Li)) ||
          (Li->ImageBase == NULL) || !Ps4IsWindowsBootApp (Li->ImageBase, Li->ImageSize))
      {
        continue;
      }

      P     = Li->ImageBase;
      Pe    = ReadUnaligned32 ((CONST UINT32 *)(P + 0x3C));
      Entry = (UINTN)P + ReadUnaligned32 ((CONST UINT32 *)(P + Pe + 24 + 16));
      mBmBase = (UINTN)Li->ImageBase;
      mBmSize = Li->ImageSize;
      ((volatile UINT64 *)(UINTN)0x99F80)[0] = mBmBase;   // timer arms TF after bootres.dll
      ((volatile UINT64 *)(UINTN)0x99F80)[1] = mBmSize;
      ((volatile UINT64 *)(UINTN)0x99F80)[2] = 0;
      DEBUG ((DEBUG_INFO, "PS4 WATCH: bootmgr at %p, trace armed for bootres.dll (entry %lx)\n", Li->ImageBase, Entry));
      FreePool (Handles);
      gBS->CloseEvent (Event);
      return;
    }

    FreePool (Handles);
  }
}

/**
  Low-level checks before the OS loader runs (issue #1):
  - log CR0/CR4, MTRRs, TOM/TOM2, SYSCFG/HWCR and the machine-check banks;
  - arm machine-check reporting (MCG_CTL, MCi_CTL, CR4.MCE) on the BSP so
    a machine check raises #MC (CpuDxe dumps it) instead of putting the
    core into shutdown silently;
  - write/read-test the first and last qword of every free 4 KiB page in
    the UEFI memory map.
**/
STATIC
VOID
WatchLowLevelCheck (
  VOID
  )
{
  UINT64                 Cap, N, I;
  UINTN                  MapSize, Key, DescSize;
  UINT32                 DescVer;
  EFI_MEMORY_DESCRIPTOR  *Map, *D;
  UINT64                 Pages, Bad;

  DEBUG ((DEBUG_INFO, "PS4 LOWLEVEL cr0 %lx cr4 %lx efer %lx syscfg %lx hwcr %lx tom %lx tom2 %lx\n",
    AsmReadCr0 (), AsmReadCr4 (), AsmReadMsr64 (0xC0000080), AsmReadMsr64 (0xC0010010),
    AsmReadMsr64 (0xC0010015), AsmReadMsr64 (0xC001001A), AsmReadMsr64 (0xC001001D)));
  {
    UINT32  A, B, C, D;

    AsmCpuid (6, &A, &B, &C, &D);
    DEBUG ((DEBUG_INFO, "PS4 LOWLEVEL cpuid6 eax %08x (ARAT %d) ebx %08x ecx %08x\n", A, (A >> 2) & 1, B, C));
  }
  DEBUG ((DEBUG_INFO, "PS4 LOWLEVEL mtrrcap %lx deftype %lx fix64k %lx\n",
    AsmReadMsr64 (0xFE), AsmReadMsr64 (0x2FF), AsmReadMsr64 (0x250)));
  for (I = 0; I < (AsmReadMsr64 (0xFE) & 0xFF); I++) {
    UINT64  B = AsmReadMsr64 ((UINT32)(0x200 + 2 * I));
    UINT64  M = AsmReadMsr64 ((UINT32)(0x201 + 2 * I));

    if (M & BIT11) {
      DEBUG ((DEBUG_INFO, "PS4 LOWLEVEL mtrr%ld base %lx mask %lx\n", I, B, M));
    }
  }

  Cap = AsmReadMsr64 (0x179);
  N   = Cap & 0xFF;
  DEBUG ((DEBUG_INFO, "PS4 LOWLEVEL mcg_cap %lx mcg_status %lx\n", Cap, AsmReadMsr64 (0x17A)));
  for (I = 0; I < N; I++) {
    UINT64  St = AsmReadMsr64 ((UINT32)(0x401 + 4 * I));

    if (St & BIT63) {
      DEBUG ((DEBUG_INFO, "PS4 LOWLEVEL mc%ld status %lx addr %lx misc %lx\n", I, St,
        AsmReadMsr64 ((UINT32)(0x402 + 4 * I)), AsmReadMsr64 ((UINT32)(0x403 + 4 * I))));
    }

    AsmWriteMsr64 ((UINT32)(0x401 + 4 * I), 0);
    AsmWriteMsr64 ((UINT32)(0x400 + 4 * I), MAX_UINT64);
  }

  if (Cap & BIT8) {
    AsmWriteMsr64 (0x17B, MAX_UINT64);   // MCG_CTL
  }

  AsmWriteCr4 (AsmReadCr4 () | BIT6);    // CR4.MCE
  DEBUG ((DEBUG_INFO, "PS4 LOWLEVEL machine check armed (%ld banks), cr4 %lx\n", N, AsmReadCr4 ()));

  {
    // PSWloader's WindowsTimeContract: the early bootmgr calibration shape,
    // with GetTime also called at TPL_HIGH_LEVEL
    EFI_TIME    T0, T1, T2;
    EFI_STATUS  S0, S1, S2;
    EFI_TPL     Old;
    UINT64      C0, C1;

    S0  = gRT->GetTime (&T0, NULL);
    Old = gBS->RaiseTPL (TPL_HIGH_LEVEL);
    C0  = AsmReadTsc ();
    S1  = gRT->GetTime (&T1, NULL);
    gBS->Stall (1);
    gBS->Stall (1000);
    gBS->Stall (9000);
    C1  = AsmReadTsc ();
    S2  = gRT->GetTime (&T2, NULL);
    gBS->RestoreTPL (Old);
    DEBUG ((DEBUG_INFO, "PS4 TIMECONTRACT %r %02d:%02d:%02d.%09d | high %r %02d.%09d -> %r %02d.%09d | 10ms = %ld tsc\n",
      S0, T0.Hour, T0.Minute, T0.Second, T0.Nanosecond, S1, T1.Second, T1.Nanosecond, S2, T2.Second, T2.Nanosecond, C1 - C0));
  }

  MapSize = 0;
  Map     = NULL;
  gBS->GetMemoryMap (&MapSize, Map, &Key, &DescSize, &DescVer);
  MapSize += 16 * DescSize;
  Map      = AllocatePool (MapSize);
  if ((Map == NULL) || EFI_ERROR (gBS->GetMemoryMap (&MapSize, Map, &Key, &DescSize, &DescVer))) {
    return;
  }

  Pages = 0;
  Bad   = 0;
  for (D = Map; (UINT8 *)D < (UINT8 *)Map + MapSize; D = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)D + DescSize)) {
    DEBUG ((DEBUG_INFO, "PS4 MEMMAP %2d %016lx-%016lx attr %lx\n", D->Type, D->PhysicalStart,
      D->PhysicalStart + EFI_PAGES_TO_SIZE (D->NumberOfPages) - 1, D->Attribute));
    if (D->Type != EfiConventionalMemory) {
      continue;
    }

    DEBUG ((DEBUG_INFO, "PS4 MEMTEST %lx +%lx pages ...\n", D->PhysicalStart, D->NumberOfPages));
    for (I = 0; I < D->NumberOfPages; I++) {
      volatile UINT64  *P = (volatile UINT64 *)(UINTN)(D->PhysicalStart + EFI_PAGES_TO_SIZE (I));
      UINT64           Pat = 0x5A5A000000000000ULL | (UINTN)P;

      P[0]   = Pat;
      P[511] = ~Pat;
      if ((P[0] != Pat) || (P[511] != ~Pat)) {
        if (Bad++ < 16) {
          DEBUG ((DEBUG_INFO, "PS4 MEMTEST BAD %p\n", P));
        }
      }

      Pages++;
    }
  }

  DEBUG ((DEBUG_INFO, "PS4 MEMTEST done: %ld pages, %ld bad\n", Pages, Bad));
  FreePool (Map);
}

/**
  ReadyToBoot: start the watcher early with an NMI to the BSP after ~150 s,
  so a loader hung with interrupts off (Win11 bootmgr after bootres.dll)
  dumps its RIP through the CpuDxe exception handler.
**/
STATIC
VOID
EFIAPI
WatchReadyToBoot (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  STATIC BOOLEAN  Done;

  if (Done) {
    return;
  }

  Done = TRUE;
  if (TRUE) {
    // bisect (issue #1): bootmgr now dies right after StartImage; run with no
    // ReadyToBoot watcher / #DB / NMI / image-notify hooks at all
    DEBUG ((DEBUG_INFO, "PS4 WATCH: ReadyToBoot hooks disabled\n"));
    WatchLowLevelCheck ();
    return;
  }
  *(volatile UINT64 *)(mPage + OFF (WatchNmi)) = 60ULL * 1594000000ULL;
  {
    EFI_CPU_ARCH_PROTOCOL  *Cpu;

    if (!EFI_ERROR (gBS->LocateProtocol (&gEfiCpuArchProtocolGuid, NULL, (VOID **)&Cpu))) {
      EFI_EVENT  Ev;

      Cpu->RegisterInterruptHandler (Cpu, 2, NULL);
      Cpu->RegisterInterruptHandler (Cpu, 2, WatchNmiNop);
      Cpu->RegisterInterruptHandler (Cpu, 1, NULL);
      DEBUG ((DEBUG_INFO, "PS4 WATCH: #DB tracer %r, ring at %p\n",
        Cpu->RegisterInterruptHandler (Cpu, 1, WatchDebugHandler), mNmiSample));
      if (!EFI_ERROR (gBS->CreateEvent (EVT_NOTIFY_SIGNAL, TPL_CALLBACK, WatchImageLoaded, NULL, &Ev))) {
        gBS->RegisterProtocolNotify (&gEfiLoadedImageProtocolGuid, Ev, &mWatchImageReg);
      }
    }
  }

  *(volatile UINT64 *)(mPage + OFF (WatchBm))  = (UINTN)mNmiSample;
  *(volatile UINT64 *)(mPage + OFF (WatchBspId)) = MmioRead32 ((UINTN)LAPIC + 0x20) >> 24;
  DEBUG ((DEBUG_INFO, "PS4 WATCH: BSP APIC id %d\n", MmioRead32 ((UINTN)LAPIC + 0x20) >> 24));   // bootmgfw load address seen last boot
  {
    UINT64  Base = AsmReadMsr64 (0x1B);
    UINT32  Id   = (Base & BIT10) ? (UINT32)AsmReadMsr64 (0x802) : (MmioRead32 ((UINTN)LAPIC + 0x20) >> 24);
    *(volatile UINT64 *)(mPage + OFF (WatchBspId)) = Id;
    if (Base & BIT10) {
      AsmWriteMsr64 (0x830, LShiftU64 (Id, 32) | 0x4400);
    } else {
      MmioWrite32 ((UINTN)LAPIC + 0x310, Id << 24);
      MmioWrite32 ((UINTN)LAPIC + 0x300, 0x4400);
    }
    MicroSecondDelay (1000);
    DEBUG ((DEBUG_INFO, "PS4 WATCH: APICBASE %lx id %x self-NMI count %ld rip %lx\n", Base, Id, mNmiSample[0], mNmiSample[1]));
    mNmiSample[0] = 0;
  }
  WatchStartAp ();
  DEBUG ((DEBUG_INFO, "PS4 WATCH: early start, NMI to BSP in 150 s unless ExitBootServices\n"));
}

/**
  Wrapper around ExitBootServices: start the watcher AP only after every
  ExitBootServices notification ran (MpInitLib re-parks all APs in its own
  handler, which would otherwise kill the watcher).
**/
STATIC
EFI_STATUS
EFIAPI
WatchExitBootServices (
  IN EFI_HANDLE  ImageHandle,
  IN UINTN       MapKey
  )
{
  EFI_STATUS  Status;

  Status = mOrigExitBootServices (ImageHandle, MapKey);
  if (!EFI_ERROR (Status)) {
    *(volatile UINT64 *)(mPage + OFF (WatchNmi)) = 0;
    // AP 7 now belongs to Ps4HvDxe (all APs run under the hypervisor);
    // the post-ExitBootServices watcher is no longer started.
  }

  return Status;
}

EFI_STATUS
EFIAPI
Ps4WatchDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_PHYSICAL_ADDRESS  A;
  UINT64                *Pml4, *Pdpt, *Pd;
  UINTN                 I;
  UINTN                 Base;
  UINT32                *Cfg32;
  UINT64                *Cfg64;
  EFI_STATUS            Status;

  if ((UINTN)(WatchEnd - WatchStart) > EFI_PAGE_SIZE) {
    return EFI_BUFFER_TOO_SMALL;
  }

  A      = 0x9FFFF;
  Status = gBS->AllocatePages (AllocateMaxAddress, EfiReservedMemoryType, 1, &A);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "PS4 WATCH: no page below 640K: %r\n", Status));
    return Status;
  }

  mPage = (UINT8 *)(UINTN)A;

  A      = 0xFFFFFFFF;
  Status = gBS->AllocatePages (AllocateMaxAddress, EfiReservedMemoryType, 32, &A);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  mArea = (UINT8 *)(UINTN)A;
  ZeroMem (mArea, 32 * EFI_PAGE_SIZE);

  // identity map 0-8 GiB with 2 MiB pages; >= 2 GiB uncached (MMIO, VRAM)
  Pml4 = (UINT64 *)mArea;
  Pdpt = (UINT64 *)(mArea + 0x1000);
  Pml4[0] = (UINTN)Pdpt | 0x3;
  for (I = 0; I < 16; I++) {             // identity map 16 GiB (RAM ends ~10 GiB)
    Pd      = (UINT64 *)(mArea + 0x2000 + I * 0x1000);
    Pdpt[I] = (UINTN)Pd | 0x3;
  }

  for (I = 0; I < 16 * 512; I++) {
    UINT64  Pa = (UINT64)I << 21;

    ((UINT64 *)(mArea + 0x2000))[I] = Pa | 0x83 | ((Pa >= SIZE_2GB) ? 0x18 : 0);
  }

  // trampoline + patches
  Base = (UINTN)mPage;
  CopyMem (mPage, WatchStart, WatchEnd - WatchStart);
  *(UINT32 *)(mPage + OFF (WatchGdtrBase)) = (UINT32)(Base + OFF (WatchGdtrBase) - 2 - 4 * 8);
  *(UINT32 *)(mPage + OFF (WatchPm32Off))  = (UINT32)(Base + OFF (WatchPm32Entry));
  *(UINT32 *)(mPage + OFF (WatchBaseImm))  = (UINT32)Base;
  *(UINT32 *)(mPage + OFF (WatchLm64Off))  = (UINT32)(Base + OFF (WatchLm64Entry));
  *(UINT64 *)(mPage + OFF (WatchCr3))      = (UINTN)Pml4;
  *(UINT64 *)(mPage + OFF (WatchStack))    = (UINTN)mArea + 32 * EFI_PAGE_SIZE - 64;

  Cfg32    = (UINT32 *)(mPage + OFF (WatchCfg));
  Cfg32[0] = ARRAY_SIZE (mRegs);
  Cfg64    = (UINT64 *)(Cfg32 + 2);
  CopyMem (Cfg64, mRegs, sizeof (mRegs));
  Cfg64[ARRAY_SIZE (mRegs)]     = VRAM_FB;            // checksum the whole 1080p framebuffer
  Cfg64[ARRAY_SIZE (mRegs) + 1] = 1920 * 1080 * 4;

  // ranges printed as diffs: display block, DMIF, NB functions D18F0-5, D0F0
  {
    STATIC CONST struct { UINT64 Base; UINT64 Count; } Ranges[] = {
      { GPU + 0x1A00 * 4, 0x200 },               // CRTC0 graphics/scaler/CRTC block
      { GPU + 0x0000 * 4, 0x400 },               // BIF/VGA/DCCG low block (D1VGA_CONTROL 0xCC, VGA_RENDER_CONTROL 0xC0)
      { GPU + 0x1800 * 4, 0x200 },               // DIG / UNIPHY / DP blocks
      { 0xF80C0000ULL, 64 },                     // D18F0
      { 0xF80C1000ULL, 64 },                     // D18F1
      { 0xF80C2000ULL, 64 },                     // D18F2 DCT
      { 0xF80C3000ULL, 64 },                     // D18F3 misc (C1E etc)
      { 0xF80C4000ULL, 64 },                     // D18F4
      { 0xF80C5000ULL, 96 },                     // D18F5 NB P-state
      { 0xF8000000ULL, 64 },                     // D0F0 root complex
    };
    UINT32  *R32 = (UINT32 *)(mPage + OFF (WatchRanges));
    UINT64  *R64 = (UINT64 *)(R32 + 2);
    UINT8   *Snap = mArea + 0xA000;              // after the page tables
    UINTN   J;

    R32[0] = ARRAY_SIZE (Ranges);
    for (J = 0; J < ARRAY_SIZE (Ranges); J++) {
      R64[J * 3]     = Ranges[J].Base;
      R64[J * 3 + 1] = Ranges[J].Count;
      R64[J * 3 + 2] = (UINTN)Snap;
      Snap          += Ranges[J].Count * 4;
    }
  }

  // Win11 26100 ntoskrnl (PE timestamp d98db6a6): KiBugCheckData[0..4],
  // HalpTimerLastProblem, KiBugCheckData+0x28
  {
    UINT32  *K = (UINT32 *)(mPage + OFF (WatchKern));

    K[0] = 0xd98db6a6;
    K[1] = 7;
    K[4] = 0xf21620;
    K[5] = 0xf21628;
    K[6] = 0xf21630;
    K[7] = 0xf21638;
    K[8] = 0xf21640;
    K[9] = 0xe0fd50;
    K[10] = 0xfc2278;
  }

  DEBUG ((DEBUG_INFO, "PS4 WATCH: trampoline %p area %p, AP %d armed for ExitBootServices\n", mPage, mArea, WATCH_APIC_ID));

  {
    EFI_EVENT  Ev;

    gBS->CreateEventEx (EVT_NOTIFY_SIGNAL, TPL_CALLBACK, WatchReadyToBoot, NULL, &gEfiEventReadyToBootGuid, &Ev);
  }

  mOrigExitBootServices = gBS->ExitBootServices;
  gBS->ExitBootServices  = WatchExitBootServices;
  gBS->Hdr.CRC32         = 0;
  gBS->CalculateCrc32 (gBS, gBS->Hdr.HeaderSize, &gBS->Hdr.CRC32);
  return EFI_SUCCESS;
}
