/** @file
  ResetSystemLib for ResetSystemRuntimeDxe on the PS4.

  A cold restart of the console always lands in Sony's firmware (Orbis), so
  OS-requested resets are turned into a warm re-entry of our own loader:
    - reset (cold/warm/platform) -> loader re-boots UEFI
    - shutdown                   -> loader powers the console off via ICC
  The loader left a pristine copy of itself and a PS4_WARM_RESET_INFO GUID
  HOB (Guid/Ps4WarmReset.h). At reset time we switch to page tables that
  identity-map the low 16 GiB (plus the trampoline's virtual page when in
  OS virtual mode), INIT the other CPUs and jump to the saved loader.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <PiDxe.h>
#include <Guid/EventGroup.h>
#include <Guid/Ps4WarmReset.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CpuLib.h>
#include <Library/DebugLib.h>
#include <Library/HobLib.h>
#include <Library/IoLib.h>
#include <Library/Ps4SbLib.h>
#include <Library/ResetSystemLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeLib.h>
#include <Library/DxeServicesTableLib.h>

#define MAP_GIB         16
#define PTE_P           BIT0
#define PTE_RW          BIT1
#define PTE_PWT         BIT3
#define PTE_PCD         BIT4
#define PTE_PS          BIT7
#define TABLE_PAGES     (1 + 1 + MAP_GIB + 3)   // PML4, PDPT, PDs, VA PDPT/PD/PT

typedef
VOID
(EFIAPI *PS4_WARM_TRAMPOLINE)(
  IN UINT64  Cr3,
  IN UINT64  Entry,
  IN UINT64  BootParams,
  IN UINT64  Action
  );

extern UINT8  Ps4WarmTrampoline[];
extern UINT8  Ps4WarmTrampolineEnd[];

STATIC EFI_GUID             mWarmGuid = PS4_WARM_RESET_HOB_GUID;
STATIC PS4_WARM_RESET_INFO  mInfo;
STATIC BOOLEAN              mReady;
STATIC UINT64               *mTables;       // VA (converted at SetVirtualAddressMap)
STATIC UINT64               mTablesPhys;
STATIC VOID                 *mTramp;        // VA of the trampoline copy
STATIC UINT64               mTrampPhys;
STATIC EFI_EVENT            mVirtualEvent;
STATIC UINTN                mUart = 0xD0340000;   // 8250 THR, MMIO32 (runtime-mapped)
STATIC BOOLEAN              mUartOk = TRUE;       // usable at the current address
STATIC UINT8                mConvStatus;          // bit0 tables, bit1 tramp, bit2 uart converted

/** one-character breadcrumb on the UART, usable at OS runtime too */
STATIC
VOID
Crumb (
  IN CHAR8  C
  )
{
  UINTN  Wait;

  if (!mUartOk) {
    return;
  }

  for (Wait = 0; Wait < 100000; Wait++) {
    if ((MmioRead32 (mUart + 5 * 4) & 0x20) != 0) {
      break;
    }
  }

  MmioWrite32 (mUart, (UINT8)C);
}

#define TABLE(i)       (mTables + (i) * 512)
#define TABLE_PHYS(i)  (mTablesPhys + (UINT64)(i) * EFI_PAGE_SIZE)
#define T_PML4    0
#define T_PDPT    1
#define T_PD0     2
#define T_VPDPT   (2 + MAP_GIB)
#define T_VPD     (3 + MAP_GIB)
#define T_VPT     (4 + MAP_GIB)

STATIC
VOID
EFIAPI
OnVirtualAddressChange (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  mConvStatus = 0;
  if (!EFI_ERROR (EfiConvertPointer (0, (VOID **)&mTables))) {
    mConvStatus |= BIT0;
  }

  mConvStatus |= BIT1;   // trampoline lives in the image: relocated by RuntimeDxe

  if (!EFI_ERROR (EfiConvertPointer (0, (VOID **)&mUart))) {
    mConvStatus |= BIT2;
  } else {
    mUartOk = FALSE;   // the OS did not map it: never touch it from virtual mode
  }
}

STATIC
VOID
BuildIdentityTables (
  VOID
  )
{
  UINT64  G;
  UINT64  J;
  UINT64  Addr;

  ZeroMem (mTables, TABLE_PAGES * EFI_PAGE_SIZE);
  for (G = 0; G < MAP_GIB; G++) {
    for (J = 0; J < 512; J++) {
      Addr                = LShiftU64 (G, 30) | LShiftU64 (J, 21);
      TABLE (T_PD0 + G)[J] = Addr | PTE_P | PTE_RW | PTE_PS |
                            (((Addr >= 0xC0000000ULL) && (Addr < 0x100000000ULL)) ? (PTE_PWT | PTE_PCD) : 0);
    }

    TABLE (T_PDPT)[G] = TABLE_PHYS (T_PD0 + G) | PTE_P | PTE_RW;
  }

  TABLE (T_PML4)[0] = TABLE_PHYS (T_PDPT) | PTE_P | PTE_RW;
}

/**
  In OS virtual mode the trampoline runs at a virtual address; map that page
  (to its physical copy) in our tables too so the CR3 switch is seamless.
**/
STATIC
BOOLEAN
MapTrampolineVa (
  VOID
  )
{
  UINT64  Va;
  UINTN   I4;
  UINTN   I3;
  UINTN   I2;
  UINTN   I1;

  Va = (UINT64)(UINTN)Ps4WarmTrampoline;   // current (possibly virtual) address
  if ((Va & ~0xFFFULL) == (mTrampPhys & ~0xFFFULL)) {
    return TRUE;                 // identity (boot time)
  }

  I4 = (UINTN)((Va >> 39) & 511);
  I3 = (UINTN)((Va >> 30) & 511);
  I2 = (UINTN)((Va >> 21) & 511);
  I1 = (UINTN)((Va >> 12) & 511);
  if ((I4 == 0) && (I3 < MAP_GIB)) {
    return FALSE;                // would collide with the identity map
  }

  ZeroMem (TABLE (T_VPDPT), 3 * EFI_PAGE_SIZE);
  if (I4 == 0) {
    TABLE (T_PDPT)[I3] = TABLE_PHYS (T_VPD) | PTE_P | PTE_RW;
  } else {
    TABLE (T_PML4)[I4]  = TABLE_PHYS (T_VPDPT) | PTE_P | PTE_RW;
    TABLE (T_VPDPT)[I3] = TABLE_PHYS (T_VPD) | PTE_P | PTE_RW;
  }

  TABLE (T_VPD)[I2] = TABLE_PHYS (T_VPT) | PTE_P | PTE_RW;
  TABLE (T_VPT)[I1] = (mTrampPhys & ~0xFFFULL) | PTE_P | PTE_RW;
  if (I1 < 511) {
    TABLE (T_VPT)[I1 + 1] = ((mTrampPhys & ~0xFFFULL) + EFI_PAGE_SIZE) | PTE_P | PTE_RW;
  }
  return TRUE;
}

STATIC
VOID
WarmEnter (
  IN UINT64  Action
  )
{
  PS4_WARM_TRAMPOLINE  Tramp;

  Crumb ('a');
  if (!mReady) {
    return;
  }

  DisableInterrupts ();
  if (!MapTrampolineVa ()) {
    Crumb ('!');
    return;
  }

  Crumb ('b');
  Tramp = (PS4_WARM_TRAMPOLINE)(UINTN)Ps4WarmTrampoline;
  Crumb ('c');
  // conversion status rides in bits 8..15 of Action; the loader ignores them
  Tramp (mTablesPhys, mInfo.EntryPhys, mInfo.BootParamsPhys,
         Action | ((UINT64)mConvStatus << 8) | (EfiAtRuntime () ? PS4_WARM_FROM_OS : 0));
}

STATIC
VOID
Park (
  VOID
  )
{
  DisableInterrupts ();
  for ( ; ;) {
    CpuSleep ();
  }
}

VOID
EFIAPI
ResetCold (
  VOID
  )
{
  {
    UINT32  A, B, C, D;               // hypervisor (if running) dumps the caller's stack
    AsmCpuid (0x4B425350, &A, &B, &C, &D);
  }
  WarmEnter (PS4_WARM_ACTION_REBOOT);
  // no warm path: legacy reset ports, then give up
  IoWrite8 (0xCF9, 0x0E);
  IoWrite8 (0x64, 0xFE);
  Park ();
}

VOID
EFIAPI
ResetWarm (
  VOID
  )
{
  ResetCold ();
}

VOID
EFIAPI
ResetShutdown (
  VOID
  )
{
  WarmEnter (PS4_WARM_ACTION_POWEROFF);
  Park ();
}

VOID
EFIAPI
ResetPlatformSpecific (
  IN UINTN  DataSize,
  IN VOID   *ResetData
  )
{
  ResetCold ();
}

VOID
EFIAPI
ResetSystem (
  IN EFI_RESET_TYPE  ResetType,
  IN EFI_STATUS      ResetStatus,
  IN UINTN           DataSize,
  IN VOID            *ResetData OPTIONAL
  )
{
  if (ResetType == EfiResetShutdown) {
    ResetShutdown ();
  } else {
    ResetCold ();
  }
}

EFI_STATUS
EFIAPI
Ps4WarmResetSystemLibConstructor (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  VOID                  *Hob;
  EFI_PHYSICAL_ADDRESS  Pages;
  EFI_STATUS            Status;

  Hob = GetFirstGuidHob (&mWarmGuid);
  if ((Hob == NULL) || (GET_GUID_HOB_DATA_SIZE (Hob) < sizeof (mInfo))) {
    DEBUG ((DEBUG_WARN, "PS4 warm reset: no hand-off HOB, resets will park the CPU\n"));
    return EFI_SUCCESS;
  }

  CopyMem (&mInfo, GET_GUID_HOB_DATA (Hob), sizeof (mInfo));
  if (mInfo.Signature != PS4_WARM_MAGIC) {
    return EFI_SUCCESS;
  }

  Pages  = 0xFFFFFFFF;
  Status = gBS->AllocatePages (AllocateMaxAddress, EfiRuntimeServicesData, TABLE_PAGES, &Pages);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  mTables     = (UINT64 *)(UINTN)Pages;
  mTablesPhys = Pages;
  BuildIdentityTables ();

  // Run the trampoline from this runtime driver's own image: OSes map
  // image code executable (memory attributes table) but treat stray
  // runtime-code pages as NX. At boot time image address == physical.
  mTramp     = (VOID *)Ps4WarmTrampoline;
  mTrampPhys = (UINT64)(UINTN)Ps4WarmTrampoline;

  Status = gBS->CreateEventEx (EVT_NOTIFY_SIGNAL, TPL_NOTIFY, OnVirtualAddressChange, NULL, &gEfiEventVirtualAddressChangeGuid, &mVirtualEvent);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  // let the OS map the UART for us (breadcrumbs at runtime)
  mUart  = (UINTN)Ps4SbGetUartBase ();
  Status = gDS->SetMemorySpaceAttributes (mUart, SIZE_4KB, EFI_MEMORY_UC | EFI_MEMORY_RUNTIME);
  DEBUG ((DEBUG_INFO, "PS4 warm reset: UART %lx runtime mapping: %r\n", (UINT64)mUart, Status));

  mReady = TRUE;
  DEBUG ((DEBUG_INFO, "PS4 warm reset: loader %lx entry %lx tables %lx trampoline %lx\n", mInfo.LoaderPhys, mInfo.EntryPhys, mTablesPhys, mTrampPhys));
  return EFI_SUCCESS;
}
