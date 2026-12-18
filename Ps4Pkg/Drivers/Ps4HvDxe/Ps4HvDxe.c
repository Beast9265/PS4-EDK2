/** @file
  Ps4HvDxe - minimal AMD SVM hypervisor for Windows on the PS4 (issue #13).

  The PS4 Jaguar reports CPUID Fn0000_0006 EAX.ARAT = 0, so Windows' HAL
  rejects the local APIC timer as its clock source and, with no PIT, CMOS
  RTC or usable HPET on the PS4, bugchecks 0x5C (HalpTimerLastProblem 0x14).
  When Windows Boot Manager is loaded, the BSP is turned into an SVM guest
  of itself; the host only rewrites CPUID (ARAT = 1, SVM hidden) and hides
  EFER.SVME / VM_CR / VM_HSAVE_PA.  No NPT and no interrupt or I/O
  intercepts, so the guest runs natively.

  Host code, VMCB, host save area, stack and identity page tables live in
  EfiReservedMemoryType pages so they survive ExitBootServices.

  Settings: Ps4SetupApp (ps4setup.nv, Ps4ConfigLib) only: off, Windows Boot
  Manager only (default) or every OS loader.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <PiDxe.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/PrintLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/IoLib.h>
#include <Library/Ps4SbLib.h>
#include <Ps4EarlyCon.h>
#include <Library/TimerLib.h>
#include <Protocol/AcpiTable.h>
#include <Protocol/AcpiSystemDescriptionTable.h>
#include <IndustryStandard/Acpi.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/SimpleFileSystem.h>
#include <Library/Ps4ConfigLib.h>
#include <Guid/EventGroup.h>
#include <Guid/Ps4HddKey.h>
#include <Library/HobLib.h>
#include <Protocol/BlockIo.h>
#include "HvDisk.h"
#include "HvTpm.h"
#include <Library/Ps4FanLib.h>
#include <Library/Mn864729Lib.h>
#include "HvFan.h"
#include "HvBaikalUsb.h"
extern UINT8 HvBaikalCfgPtr[], HvBaikalCapStart[], HvBaikalCapEnd[];

UINT64 EFIAPI HvExitC (UINT8 *Vmcb, VOID *G);
extern UINT8  HvApStart[], HvApEnd[], HvApGdtrBase[], HvApPm32Off[], HvApBaseImm[], HvApLm64Off[], HvApLm64Entry[], HvApPm32Entry[], HvApCr3[], HvApTarget[], HvApTable[];
extern UINT8  HvApMain[];
extern UINT8  HvBlobStart[], HvBlobEnd[], HvEnter[], HvHalt[], HvGhostMask[], HvGlueMsi[], HvNoClass[], HvBar147[], HvBar14[], HvBar14Mask[], HvExitCPtr[], HvArmPtr[], HvNvmeCfgPtr[], HvRtcPtr[], HvCfgLog[];
extern UINT32 mHvArmed;
extern UINT8  HvTailPtr[], HvPutcPtr[], HvFlushPtr[], HvLeavePtr[], HvIoCorePtr[], HvIoCoreId[], HvIoCoreIdtr[], HvNmiIret[];

#pragma pack(1)
typedef struct {
  UINT64  Vmcb;
  UINT64  HostStackTop;
  UINT64  HostCr3;
  UINT16  GdtLimit;
  UINT64  GdtBase;
  UINT8   Pad0[6];
  UINT16  IdtLimit;
  UINT64  IdtBase;
} HV_CTX;
#pragma pack()

typedef UINT64 (EFIAPI *HV_ENTER)(HV_CTX *Ctx);

#define HV_BLOB_PAGES 2           // host blob (Hv.nasm), its own allocation
#define HV_PAGES      64          // blob, ctx, gdt, idt, vmcb, hsave, msrpm(2), iopm(3), pml4/pdpt/16 pd, stack
#define MSR_VM_CR     0xC0010114
#define MSR_HSAVE_PA  0xC0010117
#define MSR_EFER      0xC0000080

STATIC VOID     *mImageReg;
STATIC BOOLEAN  mAll;
STATIC BOOLEAN  mNoClass = FALSE, mNoGhost, mKeepMcfg, mOneCpu;
STATIC BOOLEAN  mCfgLog = FALSE;                                          // hv.cfglog
STATIC BOOLEAN  mStats = TRUE, mUartAsync = TRUE, mIoCore = FALSE;          // issue #29
STATIC BOOLEAN  mDiskNmi = FALSE;                                          // issue #31: hv.disknmi
#ifdef PS4_HV_QEMU
STATIC UINT32   mQemuAhciCfg, mQemuAhciMsi;                                // test bed: the AHCI's config address, MSI capability
#else
STATIC UINT64   mGlueMsi;                                                  // Aeolia/Belize glue MSI block
#endif
STATIC BOOLEAN  mRtc = TRUE;                                               // hv.rtc: MC146818 on 0x70-0x73
#define HV_IOCORE_APIC  7                        // the CPU kept from the OS for disk I/O (hv.iocore)
UINT32          mHvGuestAps = 7;
UINT32          mHvBspId;                  // APIC ID of the CPU the host launched on (HvExit.c HvRouteIpi)
extern UINT32   mHvApLate;                 // APs the OS starts (HvExit.c untraps the APIC after them)   // test default: noclass (ps4hv.txt on exFAT is not readable)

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



STATIC
UINT32
Cf8Read (
  UINT8  Dev,
  UINT8  Fn,
  UINT8  Reg
  )
{
  IoWrite32 (0xCF8, 0x80000000u | ((UINT32)Dev << 11) | ((UINT32)Fn << 8) | (Reg & 0xFC));
  return IoRead32 (0xCFC);
}

/**
  PCI config virtualization setup: hide the Sony southbridge's config-space
  aliases on bus 0 (every device slot except 00:14 answers as 104D), and
  remove MCFG so Windows uses CF8/CFC, which the host filters.
**/
STATIC
UINT32
HvPciSetup (
  VOID
  )
{
  UINT32                   Mask;
  UINT8                    Dev, Fn, R;
  EFI_ACPI_SDT_PROTOCOL    *Sdt;
  EFI_ACPI_TABLE_PROTOCOL  *Tbl;
  EFI_ACPI_SDT_HEADER      *Hdr;
  EFI_ACPI_TABLE_VERSION   Ver;
  UINTN                    Key, Index;

  Mask = 0;
  for (Dev = 0; Dev < 32; Dev++) {
    if ((Dev != 0x14) && ((Cf8Read (Dev, 0, 0) & 0xFFFF) == 0x104D)) {
      Mask |= 1u << Dev;
    }
  }

  if (mNoGhost) {
    Mask = 0;
  }

  DEBUG ((DEBUG_INFO, "PS4HV: hiding bus-0 alias devices mask %08x (noclass %d mcfg %d onecpu %d)\n", Mask, mNoClass, mKeepMcfg, mOneCpu));
  for (Fn = 0; Fn < 8; Fn++) {
    if ((Cf8Read (0x14, Fn, 0) & 0xFFFF) == 0xFFFF) {
      continue;
    }

    for (R = 0; R < 0x100; R += 0x20) {
      DEBUG ((DEBUG_INFO, "PS4HV cfg 00:14.%d %02x: %08x %08x %08x %08x %08x %08x %08x %08x\n", Fn, R,
        Cf8Read (0x14, Fn, R), Cf8Read (0x14, Fn, R + 4), Cf8Read (0x14, Fn, R + 8), Cf8Read (0x14, Fn, R + 12),
        Cf8Read (0x14, Fn, R + 16), Cf8Read (0x14, Fn, R + 20), Cf8Read (0x14, Fn, R + 24), Cf8Read (0x14, Fn, R + 28)));
      if (R == 0xE0) {
        break;
      }
    }
  }

  if (!EFI_ERROR (gBS->LocateProtocol (&gEfiAcpiSdtProtocolGuid, NULL, (VOID **)&Sdt)) &&
      !EFI_ERROR (gBS->LocateProtocol (&gEfiAcpiTableProtocolGuid, NULL, (VOID **)&Tbl)))
  {
    for (Index = 0; !EFI_ERROR (Sdt->GetAcpiTable (Index, &Hdr, &Ver, &Key)); Index++) {
      if (mOneCpu && (Hdr->Signature == SIGNATURE_32 ('A', 'P', 'I', 'C'))) {
        // Only the BSP runs under the host (minimal HV): give Windows the
        // BSP alone so every PCI config access goes through the filter.
        UINT8   *T   = (UINT8 *)Hdr;
        UINT32  Off  = 44, N = 0;
        UINT32  Bsp  = MmioRead32 (0xFEE00020) >> 24;   // the CPU running this (BSP bit may be clear after a warm reset)
        UINT8   Sum  = 0;
        UINT32  J;

        while (Off + 2 <= Hdr->Length) {
          if ((T[Off] == 0) && (T[Off + 3] != (UINT8)Bsp) && (T[Off + 4] & 1)) {
            T[Off + 4] &= ~1;   // Processor Local APIC: disable
            N++;
          }

          if (T[Off + 1] == 0) {
            break;
          }

          Off += T[Off + 1];
        }

        T[9] = 0;
        for (J = 0; J < Hdr->Length; J++) {
          Sum += T[J];
        }

        T[9] = (UINT8)(0 - Sum);
        DEBUG ((DEBUG_INFO, "PS4HV: MADT: %d APs hidden (BSP APIC id %d only)\n", N, Bsp));
        continue;
      }

      if (!mOneCpu && mIoCore && (Hdr->Signature == SIGNATURE_32 ('A', 'P', 'I', 'C'))) {
        // hv.iocore: the I/O core's local APIC is not the OS's
        UINT8    *T  = (UINT8 *)Hdr;
        UINT32   Off = 44, J;
        UINT8    Sum = 0;
        BOOLEAN  Hit = FALSE;

        while ((Off + 2 <= Hdr->Length) && (T[Off + 1] != 0)) {
          if ((T[Off] == 0) && (T[Off + 3] == HV_IOCORE_APIC) && ((T[Off + 4] & 1) != 0)) {
            T[Off + 4] &= ~1;
            Hit = TRUE;
          }

          Off += T[Off + 1];
        }

        T[9] = 0;
        for (J = 0; J < Hdr->Length; J++) {
          Sum += T[J];
        }

        T[9] = (UINT8)(0 - Sum);
        if (!Hit) {
          mIoCore = FALSE;                       // no such CPU: synchronous NVMe as before
        }

        DEBUG ((DEBUG_INFO, "PS4HV: MADT: APIC %d %a for the I/O core\n", HV_IOCORE_APIC, Hit ? "hidden" : "NOT FOUND, no I/O core"));
        continue;
      }

      if (!mKeepMcfg && (Hdr->Signature == SIGNATURE_32 ('M', 'C', 'F', 'G'))) {
        EFI_STATUS RemoveStatus = Tbl->UninstallAcpiTable (Tbl, Key);
        DEBUG ((DEBUG_INFO, "PS4HV: MCFG hidden from Windows: %r\n", RemoveStatus));
        if (!EFI_ERROR (RemoveStatus)) {
          Index--;   // list shifted only on success
        }
        continue;
      }

      // The IOMMU belongs to the hypervisor: the guest must not program
      // AMD-Vi itself (Windows' DMA remapping fails 14.7 before its driver
      // ever touches the controller).
      if (Hdr->Signature == SIGNATURE_32 ('I', 'V', 'R', 'S')) {
        EFI_STATUS RemoveStatus = Tbl->UninstallAcpiTable (Tbl, Key);
        DEBUG ((DEBUG_INFO, "PS4HV: IVRS hidden from guest: %r\n", RemoveStatus));
        if (!EFI_ERROR (RemoveStatus)) {
          Index--;
        }
      }
    }
  }

  return Mask;
}

STATIC
VOID
SetSeg (
  UINT8   *Vmcb,
  UINTN   Off,
  UINT16  Sel,
  UINT8   *Gdt
  )
{
  UINT64  D;
  UINT16  Attr;

  D    = (Sel & ~7) ? ReadUnaligned64 ((UINT64 *)(Gdt + (Sel & ~7))) : 0;
  Attr = (UINT16)(((D >> 40) & 0xFF) | ((D >> 44) & 0xF00));
  WriteUnaligned16 ((UINT16 *)(Vmcb + Off), Sel);
  WriteUnaligned16 ((UINT16 *)(Vmcb + Off + 2), Attr);
  WriteUnaligned32 ((UINT32 *)(Vmcb + Off + 4), 0xFFFFFFFF);
  WriteUnaligned64 ((UINT64 *)(Vmcb + Off + 8), 0);
}


/**
  Nested page tables: identity map of 0-16 GiB (RAM, MMIO, VRAM) and
  1008-1024 GiB (64-bit PCI apertures, e.g. 0xFD_xxxx_xxxx) with 2 MiB
  pages, write-back in the nested level so the guest's own PAT/MTRR types
  apply.  The local APIC page (0xFEE00000) is mapped read-only so guest
  writes to it exit (#NPF) until the OS has started its APs and is emulated in HvExit.c - that is
  where INIT/SIPI to the APs are seen.
**/
UINT64  mHvApicPte;
UINT64  mHvApTable;
UINT64  mHvTrampVec;
UINT64  mHvXhcPte;    // its NPT entry: not present until the OS runs the controller, then read-only (HvExit.c)
UINT64  mHvXhcPage;   // physical address of the AP table (HvExit.c)
STATIC UINTN                  mHvTramp;
STATIC BOOLEAN                mHvLaunched;
STATIC BOOLEAN                mBaikalBringup;
STATIC CONST CHAR16           *mDiskPrepStep = L"not attempted";
STATIC EFI_STATUS             mDiskPrepStatus = EFI_NOT_READY;
STATIC UINT32                 mDiskBarLo, mDiskBarHi;
STATIC UINTN                  mDiskImageCount;
STATIC UINT64                 mDiskIoAlign;

// Small cumulative boot-stage indicator for this Baikal bring-up branch.
// Use the already reserved phase4 scanout only, never call GOP after EBS.
// The boot manager may repaint it; absence of a marker is not proof of failure.
STATIC
VOID
HvBringupMark (
  IN UINTN Stage
  )
{
  CONST PS4_EARLY_CON *Con = (CONST PS4_EARLY_CON *)(UINTN)PS4_EARLY_CON_PHYS;
  volatile UINT32 *Fb;
  UINTN X, Y, I, Left, Top;

  if (!mBaikalBringup || Stage > 9 ||
      Con->Signature != PS4_EARLY_CON_SIGNATURE || Con->Version != PS4_EARLY_CON_VERSION ||
      (Con->DisplayUp & PS4_ECON_UP_SURFACE) == 0 ||
      Con->Width < 180 || Con->Width > 4096 || Con->Height < 24 || Con->Height > 2160 ||
      Con->Pitch < Con->Width || Con->Pitch > 4096 ||
      Con->FbCpu < 0x100000000ULL || Con->FbCpu >= 0x200000000ULL ||
      (Con->FbCpu & 3) != 0 ||
      Con->FbCpu + (UINT64)Con->Pitch * Con->Height * 4 > 0x200000000ULL) {
    return;
  }
  Fb = (volatile UINT32 *)(UINTN)Con->FbCpu;
  Left = Con->Width - 9 * 18 - 8;
  Top = Con->Height - 24;
  for (I = 0; I < 9; I++) {
    for (Y = 0; Y < 16; Y++) {
      for (X = 0; X < 16; X++) {
        Fb[(Top + Y) * Con->Pitch + Left + I * 18 + X] =
          (X == 0 || X == 15 || Y == 0 || Y == 15) ? 0x00FFFFFF :
          (I < Stage ? 0x0000FF00 : 0x00202020);
      }
    }
  }
}
STATIC EFI_EXIT_BOOT_SERVICES  mOrigEbs;
   // physical address of the APIC page's nested PTE (HvExit.c)

STATIC
UINT64
HvBuildNpt (
  VOID
  )
{
  EFI_PHYSICAL_ADDRESS  A = SIZE_4GB - 1;
  UINT64                *Pml4, *Pdpt0, *Pdpt1, *Pd, *Pt;
  UINTN                 Gb, I, Page;

  if (EFI_ERROR (gBS->AllocatePages (AllocateMaxAddress, EfiReservedMemoryType, 40, &A))) {
    return 0;
  }

  ZeroMem ((VOID *)(UINTN)A, 40 * EFI_PAGE_SIZE);
  Pml4  = (UINT64 *)(UINTN)A;
  Pdpt0 = Pml4 + 512;
  Pdpt1 = Pdpt0 + 512;
  Pt    = Pdpt1 + 512;
  Pml4[0] = (UINTN)Pdpt0 | 7;
  Pml4[1] = (UINTN)Pdpt1 | 7;
  Page    = 4;
  for (Gb = 0; Gb < 1024; Gb++) {
    if ((Gb >= 16) && (Gb < 1008)) {
      continue;
    }

    Pd = (UINT64 *)(UINTN)(A + Page++ * EFI_PAGE_SIZE);
    for (I = 0; I < 512; I++) {
      Pd[I] = LShiftU64 (Gb, 30) + LShiftU64 (I, 21) + 0x87;   // P RW US PS
    }

    // the firmware TPM's code, heap and NV: not mapped for the guest at all
    for (I = 0; (I < 512) && (gHvTpmHideSize != 0); I++) {
      UINT64  Pa = LShiftU64 (Gb, 30) + LShiftU64 (I, 21);

      if ((Pa >= gHvTpmHideBase) && (Pa < gHvTpmHideBase + gHvTpmHideSize)) {
        Pd[I] = 0;
      }
    }

    if (Gb < 512) {
      Pdpt0[Gb] = (UINTN)Pd | 7;
    } else {
      Pdpt1[Gb - 512] = (UINTN)Pd | 7;
    }

    if (Gb == 3) {
      // 0xFEE00000: 4 KiB table, APIC page not present
      for (I = 0; I < 512; I++) {
        Pt[I] = 0xFEE00000ULL + LShiftU64 (I, 12) + 7;
      }

      Pt[(0xFEE00000ULL >> 12) & 511] = 0xFEE00000ULL | 5;   // read-only: only writes exit
      mHvApicPte = (UINTN)&Pt[(0xFEE00000ULL >> 12) & 511];
      Pd[(0xFEE00000ULL - SIZE_2GB - SIZE_1GB) >> 21] = (UINTN)Pt | 7;

      // xHCI #1's register page exits on every access: HvExit.c hides AC64
      // and clears Interrupt Pending for the guest's MSI-mode driver
      {
        UINT64  Bar0 = Cf8Read (0x14, 7, 0x10) & ~0xFULL;
        UINT64  *Pt2 = (UINT64 *)(UINTN)(A + 37 * EFI_PAGE_SIZE);

#ifdef PS4_HV_QEMU
        Bar0 = 0;                                         // no xHCI #1 on QEMU
#endif
        if ((Bar0 >= SIZE_2GB + SIZE_1GB) && (Bar0 < SIZE_4GB)) {
          UINT64  Blk = Bar0 & ~(UINT64)(SIZE_2MB - 1);

          for (I = 0; I < 512; I++) {
            Pt2[I] = Blk + LShiftU64 (I, 12) + 7;
          }

          Pt2[(Bar0 >> 12) & 511] = Bar0 | 4;               // not present: reads and writes exit
          Pd[(Blk - SIZE_2GB - SIZE_1GB) >> 21] = (UINTN)Pt2 | 7;
          mHvXhcPage = Bar0;
          mHvXhcPte  = (UINTN)&Pt2[(Bar0 >> 12) & 511];
          DEBUG ((DEBUG_INFO, "PS4HV: xHCI #1 register page %lx trapped\n", Bar0));
        }
      }

      // the virtual NVMe controller's BAR0: nothing is mapped there, every
      // access exits (HvNvme.c)
      {
        UINT64  *Pt3 = (UINT64 *)(UINTN)(A + 38 * EFI_PAGE_SIZE);
        UINT64  Blk  = HV_NVME_GPA & ~(UINT64)(SIZE_2MB - 1);

        for (I = 0; I < 512; I++) {
          Pt3[I] = Blk + LShiftU64 (I, 12) + 7;
        }

        for (I = 0; I < HV_NVME_SIZE / EFI_PAGE_SIZE; I++) {
          Pt3[((HV_NVME_GPA >> 12) & 511) + I] = 0;
        }

        Pd[(Blk - SIZE_2GB - SIZE_1GB) >> 21] = (UINTN)Pt3 | 7;
      }

      // the firmware TPM's CRB registers: nothing mapped, every access exits (HvTpm.c)
      if (gHvTpm != NULL) {
        UINT64  *Pt4 = (UINT64 *)(UINTN)(A + 39 * EFI_PAGE_SIZE);
        UINT64  Blk  = HV_TPM_CRB_GPA & ~(UINT64)(SIZE_2MB - 1);

        for (I = 0; I < 512; I++) {
          Pt4[I] = Blk + LShiftU64 (I, 12) + 7;
        }

        for (I = 0; I < HV_TPM_CRB_SIZE / EFI_PAGE_SIZE; I++) {
          Pt4[((HV_TPM_CRB_GPA >> 12) & 511) + I] = 0;
        }

        Pd[(Blk - SIZE_2GB - SIZE_1GB) >> 21] = (UINTN)Pt4 | 7;
      }
    }
  }

  DEBUG ((DEBUG_INFO, "PS4HV: NPT at %lx (%d pages), APIC page trapped\n", A, Page));
  return A;
}


/**
  Prepare everything the APs need after ExitBootServices (no allocations are
  possible then): a real-mode trampoline below 1 MiB, and per AP a host
  stack, a VMCB whose control area matches the BSP's and whose state is the
  architectural post-INIT/SIPI real-mode state, and a host save area.
**/
STATIC
VOID
HvPrepareAps (
  IN UINT8   *BlobPage,
  IN UINT8   *BspVmcb,
  IN UINT64  HostCr3,
  IN HV_CTX  *Ctx
  )
{
  EFI_PHYSICAL_ADDRESS  T = 0x9EFFF, A = SIZE_4GB - 1;
  UINT8                 *Tab, *V;
  UINTN                 Id, Base;

  if (EFI_ERROR (gBS->AllocatePages (AllocateMaxAddress, EfiReservedMemoryType, 1, &T)) ||
      EFI_ERROR (gBS->AllocatePages (AllocateMaxAddress, EfiReservedMemoryType, 1 + 6 + 8 * 6, &A)))
  {
    DEBUG ((DEBUG_ERROR, "PS4HV: AP structures not allocated, APs stay native\n"));
    return;
  }

  ZeroMem ((VOID *)(UINTN)A, (1 + 6 + 8 * 6) * EFI_PAGE_SIZE);
  Tab = (UINT8 *)(UINTN)A;
  {
    // The APs' host IDT (page 2 of the block): the BSP's, with the code
    // selector of the GDT the APs stay on - the trampoline's (HvAp.nasm,
    // 0x18).  With the BSP's selector the first interrupt taken on an AP's
    // host side (the NMI of hv.disknmi / hv.iocore) was a triple fault.
    UINT64  *ApIdt = (UINT64 *)(UINTN)(A + 2 * EFI_PAGE_SIZE);
    UINTN   I;

    CopyMem (ApIdt, (VOID *)(UINTN)Ctx->IdtBase, 256 * 16);
    for (I = 0; I < 256; I++) {
      ApIdt[2 * I] = (ApIdt[2 * I] & ~(0xFFFFULL << 16)) | (0x18ULL << 16);
    }

    *(UINT16 *)(Tab + 256)     = 256 * 16 - 1;
    *(UINT64 *)(Tab + 256 + 2) = (UINTN)ApIdt;
  }

  // Every APIC ID but the BSP's gets an entry: after a Windows bugcheck the
  // warm reset may run on an AP, and then the BSP of this boot is not APIC 0.
  for (Id = 0; Id < 8; Id++) {
    if (Id == mHvBspId) {
      continue;
    }

    Base = (UINTN)A + (1 + 6 + Id * 6) * EFI_PAGE_SIZE;  // 4 stack, VMCB, hsave (pages 1-2: IDTs)
    V    = (UINT8 *)(Base + 4 * EFI_PAGE_SIZE);
    *(UINT64 *)(Tab + Id * 32 + 0)  = Base + 4 * EFI_PAGE_SIZE - 64;
    *(UINT64 *)(Tab + Id * 32 + 8)  = (UINTN)V;
    *(UINT64 *)(Tab + Id * 32 + 16) = (UINTN)V + EFI_PAGE_SIZE;

    CopyMem (V, BspVmcb, 0x100);                         // control area: intercepts, NPT, ASID, maps
    // NMI stays intercepted on the APs too: it is how a CPU leaving for a warm reset reaches them (HvLeave).
    V[0x5C] = 1;                                         // flush TLB on first VMRUN
    // real-mode segments: sel, attr, limit, base
    #define SEG(o, sel, attr) do { *(UINT16 *)(V + (o)) = (sel); *(UINT16 *)(V + (o) + 2) = (attr); \
                                   *(UINT32 *)(V + (o) + 4) = 0xFFFF; *(UINT64 *)(V + (o) + 8) = 0; } while (0)
    SEG (0x400, 0, 0x93);   // ES
    SEG (0x410, 0, 0x9B);   // CS (sel/base set from the SIPI vector)
    SEG (0x420, 0, 0x93);   // SS
    SEG (0x430, 0, 0x93);   // DS
    SEG (0x440, 0, 0x93);   // FS
    SEG (0x450, 0, 0x93);   // GS
    SEG (0x470, 0, 0x82);   // LDTR
    SEG (0x490, 0, 0x8B);   // TR
    #undef SEG
    *(UINT32 *)(V + 0x464) = 0xFFFF;                     // GDTR limit
    *(UINT32 *)(V + 0x484) = 0xFFFF;                     // IDTR limit
    *(UINT64 *)(V + 0x4D0) = BIT12;                      // EFER: SVME only
    *(UINT64 *)(V + 0x558) = 0x60000010;                 // CR0 after INIT
    *(UINT64 *)(V + 0x560) = 0x400;
    *(UINT64 *)(V + 0x568) = 0xFFFF0FF0;
    *(UINT64 *)(V + 0x570) = 2;                          // RFLAGS
    *(UINT64 *)(V + 0x668) = 0x0007040600070406ULL;      // PAT after reset
  }

  CopyMem ((VOID *)(UINTN)T, HvApStart, HvApEnd - HvApStart);
#define TOFF(x)  ((UINTN)(x) - (UINTN)HvApStart)
  *(UINT32 *)(UINTN)(T + TOFF (HvApGdtrBase)) = (UINT32)(T + TOFF (HvApGdtrBase) - 2 - 4 * 8);
  *(UINT32 *)(UINTN)(T + TOFF (HvApPm32Off))  = (UINT32)(T + TOFF (HvApPm32Entry));
  *(UINT32 *)(UINTN)(T + TOFF (HvApBaseImm))  = (UINT32)T;
  *(UINT32 *)(UINTN)(T + TOFF (HvApLm64Off))  = (UINT32)(T + TOFF (HvApLm64Entry));
  *(UINT64 *)(UINTN)(T + TOFF (HvApCr3))      = HostCr3;
  *(UINT64 *)(UINTN)(T + TOFF (HvApTarget))   = (UINTN)BlobPage + ((UINTN)HvApMain - (UINTN)HvBlobStart);
  *(UINT64 *)(UINTN)(T + TOFF (HvApTable))    = (UINTN)Tab;
#undef TOFF
  if (mIoCore) {
    // the I/O core's IDT (page 1 of the table block, unused by AP 0): the
    // host IDT with NMI -> iretq.  Hv.nasm HvApMain loads it.
    UINT64  *Idt = (UINT64 *)(UINTN)(A + EFI_PAGE_SIZE);
    UINT64  H    = (UINTN)BlobPage + ((UINTN)HvNmiIret - (UINTN)HvBlobStart);

    CopyMem (Idt, (VOID *)(UINTN)(A + 2 * EFI_PAGE_SIZE), 256 * 16);   // the APs' IDT (their code selector)
    Idt[2 * 2]     = (H & 0xFFFF) | (0x18ULL << 16) | (0x8E00ULL << 32) | (((H >> 16) & 0xFFFF) << 48);
    Idt[2 * 2 + 1] = H >> 32;
    *(UINT16 *)(BlobPage + (HvIoCoreIdtr - HvBlobStart))     = 256 * 16 - 1;
    *(UINT64 *)(BlobPage + (HvIoCoreIdtr - HvBlobStart) + 2) = (UINTN)Idt;
    *(UINT32 *)(BlobPage + (HvIoCoreId - HvBlobStart))       = HV_IOCORE_APIC;
    *(UINT64 *)(BlobPage + (HvIoCorePtr - HvBlobStart))      = (UINTN)HvIoCoreMain;
    gHvIoCoreApic = HV_IOCORE_APIC;
    mHvGuestAps   = 6;
  }

  mHvTramp    = (UINTN)T;
  mHvTrampVec = (UINTN)T >> 12;
  mHvApTable = (UINTN)Tab;
  DEBUG ((DEBUG_INFO, "PS4HV: AP trampoline %lx, AP table %lx\n", T, A));
}

/**
  After the firmware is gone: start APs 1..7 into the host (they park and
  wait for the OS's start-up IPI, which the BSP host forwards).
**/
STATIC
VOID
HvStartAps (
  VOID
  )
{
  UINTN   Id;
  UINT64  T0;
  UINT32  Vec = (UINT32)(mHvTramp >> 12);

  // No CPU keeps APIC_BASE.BSP while the OS runs.  A CPU with that bit set
  // does not wait for a start-up IPI after an INIT: it runs the reset vector,
  // and on this machine nothing is there.  After a Windows bugcheck the warm
  // reset runs on whichever CPU bugchecked; the hardware boot processor
  // (APIC 0) then got the next firmware's INIT with the bit still set and was
  // gone for good - Windows found it missing, started no AP at all and ran
  // on one CPU without its device interrupts (2026-12-05, resets from CPU 6
  // and CPU 5).  The CPU that leaves for a warm reset sets its own bit
  // again (Hv.nasm .leave), so the next firmware runs on a boot processor.
  AsmWriteMsr64 (0x1B, AsmReadMsr64 (0x1B) & ~(UINT64)BIT8);

  for (Id = 0; Id < 8; Id++) {
    if (Id == mHvBspId) {
      continue;                                          // never INIT ourselves
    }

    MmioWrite32 (0xFEE00310, (UINT32)Id << 24);
    MmioWrite32 (0xFEE00300, 0x00004500);                // INIT
    MicroSecondDelay (10000);
    MmioWrite32 (0xFEE00310, (UINT32)Id << 24);
    MmioWrite32 (0xFEE00300, 0x00004600 | Vec);          // SIPI
    MicroSecondDelay (200);
    MmioWrite32 (0xFEE00310, (UINT32)Id << 24);
    MmioWrite32 (0xFEE00300, 0x00004600 | Vec);
    T0 = AsmReadTsc ();
    while ((*(volatile UINT32 *)(UINTN)(mHvApTable + Id * 32 + 24) == 0) && (AsmReadTsc () - T0 < 1600000000ULL)) {
      CpuPause ();
    }

    if (*(volatile UINT32 *)(UINTN)(mHvApTable + Id * 32 + 24) == 0) {
      HvPuts ("PS4HV AP ");
      HvPutHex (Id, 2);
      HvPuts (" did not reach the host in 1 s (it may still arrive late)\n");
      mHvApLate |= 1U << Id;
    }
  }
}

/**
  Stop every bus master inside 00:14.7 before the OS runs: both xHCIs and
  the AHCI may still be running from Orbis / our firmware, and their DMA into
  memory the OS reuses corrupts it (MEMORY_MANAGEMENT).
**/
STATIC
VOID
HvQuiesce147 (
  VOID
  )
{
  UINT32  Bar[6];
  UINTN   B, T;

  for (B = 0; B < 6; B++) {
    IoWrite32 (0xCF8, 0x8000A710 + (UINT32)B * 4);
    Bar[B] = IoRead32 (0xCFC);
  }

  for (B = 0; B < 6; B += 4) {                   // BAR0 = xHCI #1, BAR4 = xHCI #2
    UINTN  Base = (UINTN)(Bar[B] & ~0xFU) | ((UINTN)Bar[B + 1] << 32);
    UINTN  Op;

    if ((Base == 0) || (Bar[B] == 0xFFFFFFFF)) {
      continue;
    }

    Op = Base + (MmioRead32 (Base) & 0xFF);      // CAPLENGTH
    DEBUG ((DEBUG_INFO, "PS4HV quiesce xHCI %lx: USBCMD %x USBSTS %x\n", Base, MmioRead32 (Op), MmioRead32 (Op + 4)));
    MmioAnd32 (Op, ~(UINT32)1);                  // R/S = 0
    for (T = 0; (T < 20000) && ((MmioRead32 (Op + 4) & 1) == 0); T++) {
      MicroSecondDelay (10);                     // wait HCHalted
    }

    MmioOr32 (Op, 2);                            // HCRST
    for (T = 0; (T < 100000) && ((MmioRead32 (Op) & 2) != 0); T++) {
      MicroSecondDelay (10);
    }
    for (T = 0; (T < 100000) && ((MmioRead32 (Op + 4) & 0x800) != 0); T++) {
      MicroSecondDelay (10);                     // CNR
    }
  }

  if ((Bar[2] != 0) && (Bar[2] != 0xFFFFFFFF)) {  // BAR2 = AHCI (ABAR)
    UINTN  Abar = (UINTN)(Bar[2] & ~0xFU) | ((UINTN)Bar[3] << 32);
    UINT32 Pi   = MmioRead32 (Abar + 0x0C);

    DEBUG ((DEBUG_INFO, "PS4HV quiesce AHCI %lx: GHC %x PI %x\n", Abar, MmioRead32 (Abar + 4), Pi));
    for (B = 0; B < 32; B++) {
      if ((Pi & (1U << B)) != 0) {
        MmioAnd32 (Abar + 0x100 + B * 0x80 + 0x18, ~(UINT32)0x11);   // PxCMD.ST/FRE off
      }
    }
    MicroSecondDelay (500000);
  }
}

/**
  Before the guest starts: if Ps4ImgDiskDxe published an image, copy what the
  host side needs to reach it without the firmware (HvDisk.c) - the extent
  map, the crypto parameters, memory for the AHCI port - into reserved
  memory.  The guest then gets a virtual NVMe controller for it.
**/
STATIC
VOID
HvDiskPrepare (
  VOID
  )
{
  EFI_GUID                ImgGuid = PS4_IMG_DISK_PROTOCOL_GUID;
  EFI_GUID                KeyGuid = PS4_HDD_KEY_HOB_GUID;
  EFI_HANDLE              *Handles;
  UINTN                   Count;
  UINTN                   Index;
  PS4_IMG_DISK_PROTOCOL   *Img;
  EFI_BLOCK_IO_PROTOCOL   *BlockIo;
  VOID                    *Hob;
  EFI_PHYSICAL_ADDRESS    Mem;
  UINTN                   MapPages;
  UINTN                   Pages;

  EFI_STATUS Status;

  ZeroMem (&gHvDisk, sizeof (gHvDisk));
  mDiskPrepStep = L"drive key HOB";
  mDiskPrepStatus = EFI_NOT_FOUND;
  mDiskBarLo = Cf8Read (0x14, 7, 0x18);
  mDiskBarHi = Cf8Read (0x14, 7, 0x1C);
  Hob = GetFirstGuidHob (&KeyGuid);
  if (Hob == NULL || GET_GUID_HOB_DATA_SIZE (Hob) < sizeof (PS4_HDD_KEY_HOB)) {
    return;
  }

  mDiskPrepStep = L"locate image handles";
  Status = gBS->LocateHandleBuffer (ByProtocol, &ImgGuid, NULL, &Count, &Handles);
  mDiskPrepStatus = Status;
  if (EFI_ERROR (Status)) {
    return;
  }
  mDiskImageCount = Count;

  // Pick the first real image; ignore private settings/TPM files.
  mDiskPrepStep = L"usable image protocol";
  mDiskPrepStatus = EFI_NOT_FOUND;
  for (Index = 0; Index < Count; Index++) {
    if (!EFI_ERROR (gBS->HandleProtocol (Handles[Index], &ImgGuid, (VOID **)&Img)) &&
        (AsciiStrCmp (Img->Name, "ps4tpm.nv") != 0) &&
        (AsciiStrCmp (Img->Name, "ps4setup.nv") != 0) &&
        !EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiBlockIoProtocolGuid, (VOID **)&BlockIo)) &&
        Img->Crypt != NULL && Img->Extents != NULL && Img->ExtentCount != 0 &&
        Img->Sectors != 0 && BlockIo->Media != NULL && BlockIo->Media->MediaPresent &&
        BlockIo->Media->BlockSize == HV_DISK_SECTOR)
    {
      break;
    }
  }

  FreePool (Handles);
  if (Index == Count) {
    return;
  }

  gHvDisk.Sectors = Img->Sectors;
  gHvDisk.ExtentCount = Img->ExtentCount;
  gHvDisk.Writable = Img->Writable ? 1 : 0;
  mDiskIoAlign = BlockIo->Media->IoAlign;

  // A 32-bit BAR has no high dword. The old code always concatenated BAR3.
  // Retain the below-4GiB requirement of the existing host MMIO path.
  mDiskPrepStep = L"AHCI BAR2";
  mDiskPrepStatus = EFI_UNSUPPORTED;
  if ((mDiskBarLo & 1) != 0 || mDiskBarLo == 0xFFFFFFFFU) {
    return;
  }
  gHvDisk.Abar = mDiskBarLo & ~0xFULL;
  if ((mDiskBarLo & 6) == 4) {
    gHvDisk.Abar |= LShiftU64 (mDiskBarHi, 32);
  }
  if (gHvDisk.Abar == 0 || gHvDisk.Abar >= SIZE_4GB ||
      gHvDisk.Abar + SIZE_2MB > SIZE_4GB) {
    return;
  }

  // command list, received FIS, command table, bounce buffer and the map:
  // below 2 GiB (the HBA takes 31-bit addresses), away from every OS.
  mDiskPrepStep = L"reserve DMA memory";
  MapPages = EFI_SIZE_TO_PAGES (Img->ExtentCount * sizeof (PS4_IMG_EXTENT));
  Pages    = 3 + EFI_SIZE_TO_PAGES (HV_DISK_MAX_SECTORS * HV_DISK_SECTOR) + MapPages;
  Mem      = SIZE_2GB - 1;
  Status = gBS->AllocatePages (AllocateMaxAddress, EfiReservedMemoryType, Pages, &Mem);
  mDiskPrepStatus = Status;
  if (EFI_ERROR (Status)) {
    return;
  }

  ZeroMem ((VOID *)(UINTN)Mem, EFI_PAGES_TO_SIZE (Pages));
  gHvDisk.Clb     = Mem;
  gHvDisk.Fis     = Mem + EFI_PAGE_SIZE;
  gHvDisk.Tbl     = Mem + 2 * EFI_PAGE_SIZE;
  gHvDisk.Bounce  = Mem + 3 * EFI_PAGE_SIZE;
  gHvDisk.Extents = gHvDisk.Bounce + HV_DISK_MAX_SECTORS * HV_DISK_SECTOR;
  CopyMem ((VOID *)(UINTN)gHvDisk.Extents, Img->Extents, Img->ExtentCount * sizeof (PS4_IMG_EXTENT));
  gHvDisk.PartStart   = Img->Crypt->PartitionStartLba;
  gHvDisk.IvOffset    = Img->Crypt->IvOffset;
  Ps4XtsSetKey (&gHvDisk.Xts, ((PS4_HDD_KEY_HOB *)GET_GUID_HOB_DATA (Hob))->Key);

  // Read the reference into the aligned DMA buffer, not a member of an
  // ordinary static structure. Never expose the disk if the read fails.
  mDiskPrepStep = L"last-sector reference read";
  Status = BlockIo->ReadBlocks (BlockIo, BlockIo->Media->MediaId,
                               Img->Sectors - 1, HV_DISK_SECTOR,
                               (VOID *)(UINTN)gHvDisk.Bounce);
  mDiskPrepStatus = Status;
  if (EFI_ERROR (Status)) {
    ZeroMem (&gHvDisk.Xts, sizeof (gHvDisk.Xts));
    gBS->FreePages (Mem, Pages);
    return;
  }
  CopyMem (gHvDisk.Check, (VOID *)(UINTN)gHvDisk.Bounce, HV_DISK_SECTOR);
  mDiskPrepStep = L"image validated, NVMe enabled";
  mDiskPrepStatus = EFI_SUCCESS;

  gHvDisk.Present = 1;
  DEBUG ((
    DEBUG_INFO,
    "PS4HV: image %a (%ld MiB, %d extents, %a) becomes NVMe 00:%02x.0, BAR0 %lx\n",
    Img->Name,
    RShiftU64 (Img->Sectors, 11),
    (UINT32)Img->ExtentCount,
    Img->Writable ? "writable" : "read-only",
    HV_NVME_DEV,
    HV_NVME_GPA
    ));
}

#ifdef PS4_HV_QEMU
//
// QEMU test bed (tools/qemu-hv): the same hypervisor under OVMF on q35.
// The NVMe disk is a plain raw image on port 0 of the ICH9 AHCI (no XTS,
// one extent); the UART is the 16550 at I/O 0x3F8.  Never built for the PS4.
//
#define HV_QEMU_DISK_SECTORS  (256ULL * 2048)    // 256 MiB test image (run.sh creates it)

STATIC
VOID
HvDiskPrepareQemu (
  VOID
  )
{
  EFI_PHYSICAL_ADDRESS  Mem = SIZE_2GB - 1;
  UINTN                 Pages = 3 + EFI_SIZE_TO_PAGES (HV_DISK_MAX_SECTORS * HV_DISK_SECTOR) + 1;
  PS4_IMG_EXTENT        *Ext;
  UINT8                 Dev, Fn;

  ZeroMem (&gHvDisk, sizeof (gHvDisk));
  for (Dev = 0; Dev < 32; Dev++) {
    for (Fn = 0; Fn < 8; Fn++) {
      if ((Cf8Read (Dev, Fn, 8) >> 8) == 0x010601) {                    // AHCI
        UINT8  Cap;

        gHvDisk.Abar = Cf8Read (Dev, Fn, 0x24) & ~0xFULL;
        mQemuAhciCfg = 0x80000000u | ((UINT32)Dev << 11) | ((UINT32)Fn << 8);
        for (Cap = (UINT8)Cf8Read (Dev, Fn, 0x34); Cap != 0; Cap = (UINT8)(Cf8Read (Dev, Fn, Cap) >> 8)) {
          if ((Cf8Read (Dev, Fn, Cap) & 0xFF) == 0x05) {
            mQemuAhciMsi = Cap;
            break;
          }
        }

        Dev = 32;
        break;
      }
    }
  }

  if ((gHvDisk.Abar == 0) ||
      EFI_ERROR (gBS->AllocatePages (AllocateMaxAddress, EfiReservedMemoryType, Pages, &Mem)))
  {
    return;
  }

  ZeroMem ((VOID *)(UINTN)Mem, EFI_PAGES_TO_SIZE (Pages));
  gHvDisk.Clb         = Mem;
  gHvDisk.Fis         = Mem + EFI_PAGE_SIZE;
  gHvDisk.Tbl         = Mem + 2 * EFI_PAGE_SIZE;
  gHvDisk.Bounce      = Mem + 3 * EFI_PAGE_SIZE;
  gHvDisk.Extents     = gHvDisk.Bounce + HV_DISK_MAX_SECTORS * HV_DISK_SECTOR;
  Ext                 = (PS4_IMG_EXTENT *)(UINTN)gHvDisk.Extents;
  Ext->Start          = 0;
  Ext->Sector         = 0;
  Ext->Count          = HV_QEMU_DISK_SECTORS;
  gHvDisk.ExtentCount = 1;
  gHvDisk.Sectors     = HV_QEMU_DISK_SECTORS;
  gHvDisk.Writable    = 1;
  gHvDisk.Plain       = 1;
  gHvDisk.Present     = 1;
  DEBUG ((DEBUG_INFO, "PS4HV(qemu): AHCI %lx port 0 becomes NVMe 00:%02x.0\n", gHvDisk.Abar, HV_NVME_DEV));
}
#endif

#ifdef PS4_HV_QEMU
/**
  Test bed: the ICH9 AHCI's own MSI, delivery mode NMI, to APIC 0.  The guest
  kernel clears the enable bit when it enumerates the device, so this runs
  again when a command ended without its NMI (HvNvme.c).  Not before every
  command: 0xCF8 is one register for all CPUs, and another CPU's guest may be
  between its address and its data access.
**/
VOID
HvDiskNmiRearm (
  VOID
  )
{
  UINT32  Ctl;
  UINT32  Cf8;

  if ((gHvDiskNmi == 0) || (mQemuAhciMsi == 0)) {
    return;
  }

  Cf8 = IoRead32 (0xCF8);                        // the guest's, should the NMI have come between its two accesses
  IoWrite32 (0xCF8, mQemuAhciCfg | mQemuAhciMsi);
  Ctl = IoRead32 (0xCFC);
  if ((Ctl & BIT16) != 0) {
    IoWrite32 (0xCF8, Cf8);
    return;
  }

  IoWrite32 (0xCF8, mQemuAhciCfg | (mQemuAhciMsi + 4));
  IoWrite32 (0xCFC, 0xFEE00000);
  if ((Ctl & BIT23) != 0) {                      // 64-bit capability
    IoWrite32 (0xCF8, mQemuAhciCfg | (mQemuAhciMsi + 8));
    IoWrite32 (0xCFC, 0);
    IoWrite32 (0xCF8, mQemuAhciCfg | (mQemuAhciMsi + 12));
  } else {
    IoWrite32 (0xCF8, mQemuAhciCfg | (mQemuAhciMsi + 8));
  }

  IoWrite32 (0xCFC, 0x0400);                     // delivery mode 100b: NMI
  IoWrite32 (0xCF8, mQemuAhciCfg | 0x04);
  IoWrite32 (0xCFC, IoRead32 (0xCFC) | 0x406);   // memory, bus master, INTx off
  IoWrite32 (0xCF8, mQemuAhciCfg | mQemuAhciMsi);
  IoWrite32 (0xCFC, Ctl | BIT16);
  IoWrite32 (0xCF8, Cf8);
}
#endif

/**
  hv.disknmi: route the AHCI port's interrupt to APIC 0 as an NMI and switch
  it on.  On the console the path is glue (function 7, sub-function 1: the
  AHCI behind 00:14.7) -> MSI data 22 -> entry 22 of 00:14.4's interrupt
  remapping table, which says "NMI, APIC 0".  Without AMD-Vi interrupt
  remapping there is no way to say NMI: the mode stays off, and the disk is
  run from the doorbell exit as before.
**/
STATIC
BOOLEAN
HvDiskNmiArm (
  VOID
  )
{
#ifdef PS4_HV_QEMU
  if (mQemuAhciMsi == 0) {
    return FALSE;
  }

  gHvDiskNmi = 1;
  HvDiskNmiRearm ();
#else
  volatile UINT64  *Iommu = (volatile UINT64 *)(UINTN)0xFC000000;
  volatile UINT32  *G     = (volatile UINT32 *)(UINTN)mGlueMsi;
  volatile UINT32  *Irt;
  volatile UINT64  *Cmd;
  UINT64           Dte, Tail;
  UINTN            Spin;

  if ((mGlueMsi == 0) || ((Iommu[0x18 / 8] & 1) == 0)) {
    return FALSE;                                // no glue, or IommuEn off
  }

  Dte = ((volatile UINT64 *)(UINTN)(Iommu[0] & 0x000FFFFFFFFFF000ULL))[(0xA4 * 32 + 16) / 8];
  if (((Dte & 1) == 0) || ((1U << ((Dte >> 1) & 0xF)) <= 24)) {
    return FALSE;                                // IV off, or a table without our entry
  }

  Irt     = (volatile UINT32 *)(UINTN)(Dte & 0x000FFFFFFFFFFFC0ULL);
  Irt[22] = 1 | (3 << 2) | (0 << 8) | (2 << 16); // RemapEn, type NMI, APIC 0
  Cmd     = (volatile UINT64 *)(UINTN)(Iommu[0x08 / 8] & 0x000FFFFFFFFFF000ULL);
  Tail    = Iommu[0x2008 / 8] & 0x1FF0;
  Cmd[Tail / 8]     = 0x50000000000000A4ULL;     // INVALIDATE_INTERRUPT_TABLE, device 00A4
  Cmd[Tail / 8 + 1] = 0;
  Tail              = (Tail + 16) & 0x1FF0;
  Iommu[0x2008 / 8] = Tail;
  for (Spin = 0; (Spin < 1000000) && ((Iommu[0x2000 / 8] & 0x1FF0) != Tail); Spin++) {
    CpuPause ();
  }

  // aeolia_config_msi (7, 1, FEE00000, 22); address and data[15:5] are the
  // function's, shared with xHCI #1 (sub-function 0, entry 24: Hv.nasm
  // writes the same values when the OS enables its MSI)
  G[0x00 / 4]            &= ~5U;
  G[0x08 / 4]             = 0xFFFFFFFF;
  G[(0x0C + 7 * 4) / 4]   = 0xB7FFFF00 + 7 * 16;
  G[(0xAC + 7 * 4) / 4]   = 0xFEE00000;
  G[(0xCC + 7 * 4) / 4]   = 0;
  G[(0x8C + 7 * 4) / 4]   = 0;
  G[(0x100 + 0xC4) / 4]   = 22;
  G[(0x4C + 7 * 4) / 4]  |= 0x01000002;          // function + sub-function 1 unmasked
  G[0x00 / 4]            |= 5;
  gHvDiskNmi = 1;
#endif
  HvDiskIrqOn ();
  return TRUE;
}

/**
  Right after ExitBootServices: the firmware's SATA driver has let go of the
  port, take it for the host side and check the path against what the
  firmware read.
**/
STATIC
VOID
HvDiskTakeOver (
  VOID
  )
{
  if (gHvDisk.Present == 0) {
    return;
  }

  if (!HvDiskStart ()) {
    HvPuts ("PS4HV disk: could not take the AHCI port over, the NVMe disk stays dead\n");
    return;
  }

#ifdef PS4_HV_QEMU
  if (HvDiskRw (gHvDisk.Sectors - 1, 1, FALSE)) {
    HvPuts ("PS4HV disk: ready (qemu, no reference read)\n");
    return;
  }
#endif
  if (HvDiskRw (gHvDisk.Sectors - 1, 1, FALSE) &&
      (CompareMem ((VOID *)(UINTN)gHvDisk.Bounce, gHvDisk.Check, HV_DISK_SECTOR) == 0))
  {
    HvPuts ("PS4HV disk: ready, last sector matches the firmware's read\n");
  } else {
    gHvDisk.Ready = 0;
    HvPuts ("PS4HV disk: read check FAILED, the NVMe disk stays dead\n");
  }
}

STATIC
EFI_STATUS
EFIAPI
HvExitBootServices (
  IN EFI_HANDLE  ImageHandle,
  IN UINTN       MapKey
  )
{
  EFI_STATUS  Status;

  HvBringupMark (7);
  Status = mOrigEbs (ImageHandle, MapKey);
  if (!EFI_ERROR (Status)) {
    HvBringupMark (8);
    HvQuiesce147 ();
    HvDiskTakeOver ();
    HvBaikalUsbHandoff ();
    if (mDiskNmi && (gHvDisk.Ready != 0)) {
      HvPuts (HvDiskNmiArm () ? "PS4HV disk: completions arrive as NMIs, no CPU is kept for the disk\n" :
              "PS4HV disk: no interrupt remapping, hv.disknmi stays off (the disk runs in the doorbell exit)\n");
    }
  }

  if (!EFI_ERROR (Status) && mHvLaunched && (mHvApTable != 0)) {
    HvStartAps ();
  }

  if (!EFI_ERROR (Status)) {
    HvBringupMark (9);
  }
  return Status;
}

// Temporary bring-up status before the OS takes the display. No keys or
// sector contents are printed, and no storage is modified.
STATIC
VOID
HvShowDiskPrep (
  VOID
  )
{
  CHAR16 Text[512];
  EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *Out;
  EFI_ACPI_SDT_PROTOCOL *Sdt;
  EFI_ACPI_SDT_HEADER *Hdr;
  EFI_ACPI_TABLE_VERSION Ver;
  UINTN Index, Key;
  BOOLEAN Mcfg = FALSE;

  if (!mBaikalBringup || gST == NULL || gST->ConOut == NULL) {
    return;
  }
  if (!EFI_ERROR (gBS->LocateProtocol (&gEfiAcpiSdtProtocolGuid, NULL, (VOID **)&Sdt))) {
    for (Index = 0; !EFI_ERROR (Sdt->GetAcpiTable (Index, &Hdr, &Ver, &Key)); Index++) {
      if (Hdr->Signature == SIGNATURE_32 ('M', 'C', 'F', 'G')) {
        Mcfg = TRUE;
        break;
      }
    }
  }
  Out = gST->ConOut;
  UnicodeSPrint (Text, sizeof (Text),
    L"\r\nBaikal NVMe fix7\r\n%s\r\nStatus: %r  Present: %d\r\nImage handles: %u  Extents: %Lu\r\nSectors: %Lu  Writable: %d  Align: %Lu\r\nBAR2: %08x BAR3: %08x\r\nABAR: %Lx  MCFG: %s\r\n",
    mDiskPrepStep, mDiskPrepStatus, gHvDisk.Present, mDiskImageCount,
    gHvDisk.ExtentCount, gHvDisk.Sectors, gHvDisk.Writable, mDiskIoAlign,
    mDiskBarLo, mDiskBarHi, gHvDisk.Abar, Mcfg ? L"present" : L"absent");
  Out->OutputString (Out, Text);
  gBS->Stall (8000000);
}

STATIC
VOID
HvLaunch (
  VOID
  )
{
  UINT32                Ebx, Ecx, Edx, Rev;
  UINT64                VmCr;
  EFI_PHYSICAL_ADDRESS  A;
  UINT8                 *P, *Vmcb, *Gdt, *Blob;
  HV_CTX                *Ctx;
  UINT64                *Pml4, *Pdpt, *Pd;
  UINT64                *Idt;
  IA32_DESCRIPTOR       Gdtr, Idtr;
  UINTN                 I;
  UINT64                Ret;

#ifdef PS4_HV_QEMU
  HvDiskPrepareQemu ();
  if (FALSE) {
    HvDiskPrepare ();                            // (kept compiled)
  }
#else
  HvDiskPrepare ();
#endif

  HvBringupMark (3);
  AsmCpuid (0x80000001, NULL, NULL, &Ecx, NULL);
  VmCr = AsmReadMsr64 (MSR_VM_CR);
  AsmCpuid (0x8000000A, &Rev, &Ebx, NULL, &Edx);
  DEBUG ((DEBUG_INFO, "PS4HV: svm %d vm_cr %lx rev %x asids %d features %x (nrips %d npt %d)\n",
    (Ecx >> 2) & 1, VmCr, Rev, Ebx, Edx, (Edx >> 3) & 1, Edx & 1));
  if (!(Ecx & BIT2) || (VmCr & BIT4)) {
    DEBUG ((DEBUG_ERROR, "PS4HV: SVM unavailable, not launching\n"));
    return;
  }

  A = SIZE_4GB - 1;
  if (EFI_ERROR (gBS->AllocatePages (AllocateMaxAddress, EfiReservedMemoryType, HV_PAGES, &A))) {
    return;
  }

  P = (UINT8 *)(UINTN)A;
  ZeroMem (P, HV_PAGES * EFI_PAGE_SIZE);
  // 0 blob, 1 ctx, 2 gdt, 3 idt, 4 vmcb, 5 hsave, 6-7 msrpm, 8-10 iopm,
  // 11 pml4, 12 pdpt, 13-28 pd, 29-63 stack
  // the host blob gets pages of its own (it outgrew page 0 of P with the
  // issue #29 additions; page 0 stays unused)
  {
    EFI_PHYSICAL_ADDRESS  Ba = SIZE_4GB - 1;

    if (((UINTN)(HvBlobEnd - HvBlobStart) > HV_BLOB_PAGES * EFI_PAGE_SIZE) ||
        EFI_ERROR (gBS->AllocatePages (AllocateMaxAddress, EfiReservedMemoryType, HV_BLOB_PAGES, &Ba)))
    {
      DEBUG ((DEBUG_ERROR, "PS4HV: host blob (%d bytes) not placed, not launching\n", (UINT32)(HvBlobEnd - HvBlobStart)));
      return;
    }

    Blob = (UINT8 *)(UINTN)Ba;
    ZeroMem (Blob, HV_BLOB_PAGES * EFI_PAGE_SIZE);
  }

  CopyMem (Blob, HvBlobStart, HvBlobEnd - HvBlobStart);
  *(UINT32 *)(Blob + (HvGhostMask - HvBlobStart)) = HvPciSetup ();
  *(UINT32 *)(Blob + (HvNoClass - HvBlobStart))   = mNoClass;
  for (UINTN F = 0; F < 8; F++) {                // every 00:14.x BAR as left by boot
    for (UINTN B = 0; B < 6; B++) {
      UINT32  Orig;

      IoWrite32 (0xCF8, 0x8000A010 + (UINT32)(F << 8) + (UINT32)B * 4);
      Orig = IoRead32 (0xCFC);
      ((UINT32 *)(Blob + (HvBar14 - HvBlobStart)))[F * 6 + B] = Orig;
      if (F < 7) {                               // size mask, measured once here
        IoWrite32 (0xCFC, 0xFFFFFFFF);
        ((UINT32 *)(Blob + (HvBar14Mask - HvBlobStart)))[F * 6 + B] = IoRead32 (0xCFC);
        IoWrite32 (0xCFC, Orig);
      }
    }
  }

  for (UINTN B = 0; B < 6; B++) {                // 00:14.7 BARs as left by boot
    IoWrite32 (0xCF8, 0x8000A710 + (UINT32)B * 4);
    ((UINT32 *)(Blob + (HvBar147 - HvBlobStart)))[B] = IoRead32 (0xCFC);
  }
  {
    // Baikal BAR4 is not the Aeolia/Belize MSI aperture. Do not let the
    // guest MSI mirroring path write to an unrelated register window.
    // Native Baikal IRQ acknowledgement/delivery still requires a port.
    UINT64 GlueMsi = 0;
    if (!mBaikalBringup) {
      UINT64 Bar4 = Cf8Read (0x14, 4, 0x20) & ~0xFull;
      GlueMsi = Bar4 ? Bar4 + 0x1C8400 : 0;
    }
#ifndef PS4_HV_QEMU
    mGlueMsi = GlueMsi;
#endif
    *(UINT64 *)(Blob + (HvGlueMsi - HvBlobStart)) = GlueMsi;
    DEBUG ((DEBUG_INFO, "PS4HV: legacy glue MSI block %lx (zero on Baikal)\n", GlueMsi));
  }
  HvBringupMark (4);
  if (mBaikalBringup && !mKeepMcfg && HvBaikalUsbInit ()) {
    *(UINT64 *)(Blob + (HvBaikalCfgPtr - HvBlobStart)) = (UINTN)HvBaikalUsbCfg;
    *(UINT32 *)(Blob + (HvBaikalCapStart - HvBlobStart)) = gHvBaikalCap;
    *(UINT32 *)(Blob + (HvBaikalCapEnd - HvBlobStart)) = gHvBaikalCap + gHvBaikalCapSize;
  }
  Ctx  = (HV_CTX *)(P + 1 * EFI_PAGE_SIZE);
  Gdt  = P + 2 * EFI_PAGE_SIZE;
  Idt  = (UINT64 *)(P + 3 * EFI_PAGE_SIZE);
  Vmcb = P + 4 * EFI_PAGE_SIZE;

  // host page tables: identity 16 GiB, 2 MiB pages, 2-4 GiB uncached
  Pml4 = (UINT64 *)(P + 11 * EFI_PAGE_SIZE);
  Pdpt = (UINT64 *)(P + 12 * EFI_PAGE_SIZE);
  Pml4[0] = (UINTN)Pdpt | 3;
  for (I = 0; I < 16; I++) {
    Pd      = (UINT64 *)(P + (13 + I) * EFI_PAGE_SIZE);
    Pdpt[I] = (UINTN)Pd | 3;
  }

  for (I = 0; I < 16 * 512; I++) {
    UINT64  Pa = LShiftU64 (I, 21);

    ((UINT64 *)(P + 13 * EFI_PAGE_SIZE))[I] = Pa | 0x83 | (((Pa >= SIZE_2GB) && (Pa < SIZE_4GB)) ? 0x18 : 0);
  }

  // host GDT: copy of the current one (same selectors); host IDT: all halt
  AsmReadGdtr (&Gdtr);
  AsmReadIdtr (&Idtr);
  CopyMem (Gdt, (VOID *)Gdtr.Base, MIN (Gdtr.Limit + 1, EFI_PAGE_SIZE));
  for (I = 0; I < 256; I++) {
    UINT64  H = (UINTN)Blob + (HvHalt - HvBlobStart);

    Idt[2 * I]     = (H & 0xFFFF) | ((UINT64)AsmReadCs () << 16) | (0x8E00ULL << 32) | (((H >> 16) & 0xFFFF) << 48);
    Idt[2 * I + 1] = H >> 32;
  }

  {
    // The NMI exit opens GIF for an instant to let the pending NMI through
    // (HvExit.c): it must return, on every CPU (the APs use this IDT).  With
    // or without hv.disknmi: every VMCB intercepts NMI (HvLeave, HvStat.c).
    UINT64  H = (UINTN)Blob + (HvNmiIret - HvBlobStart);

    Idt[2 * 2]     = (H & 0xFFFF) | ((UINT64)AsmReadCs () << 16) | (0x8E00ULL << 32) | (((H >> 16) & 0xFFFF) << 48);
    Idt[2 * 2 + 1] = H >> 32;
  }

  Ctx->Vmcb         = (UINTN)Vmcb;
  Ctx->HostStackTop = (UINTN)P + HV_PAGES * EFI_PAGE_SIZE - 64;
  Ctx->HostCr3      = (UINTN)Pml4;
  Ctx->GdtLimit     = Gdtr.Limit;
  Ctx->GdtBase      = (UINTN)Gdt;
  Ctx->IdtLimit     = 256 * 16 - 1;
  Ctx->IdtBase      = (UINTN)Idt;

  // control area
  // CPUID, IOIO_PROT, MSR_PROT, SHUTDOWN; NMI (hv.disknmi, HvLeave); INIT (HvLeave: a CPU that Windows
  // froze in its bugcheck NMI handler blocks further NMIs, an INIT still takes it out of the guest)
  WriteUnaligned32 ((UINT32 *)(Vmcb + 0x0C), BIT18 | BIT27 | BIT28 | BIT31 | BIT1 | BIT3);
  (P + 8 * EFI_PAGE_SIZE)[0xCF8 / 8] = 0xFF;                                    // ports 0xCF8-0xCFF
  WriteUnaligned32 ((UINT32 *)(Vmcb + 0x10), 0x7F);                    // VMRUN..SKINIT
  WriteUnaligned64 ((UINT64 *)(Vmcb + 0x40), (UINTN)P + 8 * EFI_PAGE_SIZE);
  WriteUnaligned64 ((UINT64 *)(Vmcb + 0x48), (UINTN)P + 6 * EFI_PAGE_SIZE);
  WriteUnaligned32 ((UINT32 *)(Vmcb + 0x58), 1);                       // ASID
  Vmcb[0x5C] = 1;                                                      // TLB_CONTROL: flush all on first VMRUN
  {
    UINT64  Npt = HvBuildNpt ();

    if (Npt != 0) {
      WriteUnaligned64 ((UINT64 *)(Vmcb + 0x90), 1);                   // NP_ENABLE
      WriteUnaligned64 ((UINT64 *)(Vmcb + 0xB0), Npt);                 // N_CR3
    }
  }

  *(UINT64 *)(Blob + (HvExitCPtr - HvBlobStart)) = (UINTN)HvExitC;
  *(UINT64 *)(Blob + (HvArmPtr - HvBlobStart))   = (UINTN)&mHvArmed;
  gHvStatOn    = mStats ? 1 : 0;
  *(UINT32 *)(Blob + (HvCfgLog - HvBlobStart)) = mCfgLog ? 1 : 0;
  gHvUartAsync = mUartAsync ? 1 : 0;
  gHvTscPerSec = (mHvFan.TscPerSec != 0) ? mHvFan.TscPerSec : 1600000000ULL;
  *(UINT64 *)(Blob + (HvFlushPtr - HvBlobStart)) = (UINTN)HvUartFlush;
  *(UINT64 *)(Blob + (HvLeavePtr - HvBlobStart)) = (UINTN)HvLeave;
  *(UINT64 *)(Blob + (HvPutcPtr - HvBlobStart))  = (UINTN)HvPutcAsm;   // ring (or synchronous, hv.uartasync=off)
  if (mStats || mUartAsync || mDiskNmi || gHvBaikalCap != 0) {
    *(UINT64 *)(Blob + (HvTailPtr - HvBlobStart)) = (UINTN)HvExitTail;
  }

  DEBUG ((DEBUG_INFO, "PS4HV: stats %d, async UART %d, I/O core %a\n", mStats, mUartAsync, mDiskNmi ? "off (hv.disknmi: disk by NMI)" : (mIoCore ? "on (APIC 7)" : "off")));
  if (gHvDisk.Present != 0) {
    HvNvmeInit ();
    *(UINT64 *)(Blob + (HvNvmeCfgPtr - HvBlobStart)) = (UINTN)HvNvmeCfgIo;
  }

  // The legacy RTC the machine does not have (HvRtc.c).  IOPM bits for 0x70..0x73 only when the clock was read.
  if (mRtc && HvRtcInit ()) {
    *(UINT64 *)(Blob + (HvRtcPtr - HvBlobStart)) = (UINTN)HvRtcIo;
    (P + 8 * EFI_PAGE_SIZE)[0x70 / 8] |= 0x0F;
  }
  {
    UINT8  *Msrpm = P + 6 * EFI_PAGE_SIZE;

    Msrpm[0x800 + 0x20] |= 0x03;   // EFER r/w
    Msrpm[0x1000 + 0x45] |= 0xC3;  // VM_CR (0xC0010114) r/w, VM_HSAVE_PA (0xC0010117) r/w
  }

  // state save area from the current CPU
  SetSeg (Vmcb, 0x400, AsmReadEs (), (UINT8 *)Gdtr.Base);
  SetSeg (Vmcb, 0x410, AsmReadCs (), (UINT8 *)Gdtr.Base);
  SetSeg (Vmcb, 0x420, AsmReadSs (), (UINT8 *)Gdtr.Base);
  SetSeg (Vmcb, 0x430, AsmReadDs (), (UINT8 *)Gdtr.Base);
  WriteUnaligned32 ((UINT32 *)(Vmcb + 0x464), Gdtr.Limit);
  WriteUnaligned64 ((UINT64 *)(Vmcb + 0x468), Gdtr.Base);
  WriteUnaligned32 ((UINT32 *)(Vmcb + 0x484), Idtr.Limit);
  WriteUnaligned64 ((UINT64 *)(Vmcb + 0x488), Idtr.Base);
  Vmcb[0x4CB] = 0;                                                     // CPL
  AsmWriteMsr64 (MSR_EFER, AsmReadMsr64 (MSR_EFER) | BIT12);           // SVME
  WriteUnaligned64 ((UINT64 *)(Vmcb + 0x4D0), AsmReadMsr64 (MSR_EFER));
  WriteUnaligned64 ((UINT64 *)(Vmcb + 0x548), AsmReadCr4 ());
  WriteUnaligned64 ((UINT64 *)(Vmcb + 0x550), AsmReadCr3 ());
  WriteUnaligned64 ((UINT64 *)(Vmcb + 0x558), AsmReadCr0 ());
  WriteUnaligned64 ((UINT64 *)(Vmcb + 0x560), 0x400);                  // DR7
  WriteUnaligned64 ((UINT64 *)(Vmcb + 0x568), 0xFFFF0FF0);             // DR6
  WriteUnaligned64 ((UINT64 *)(Vmcb + 0x640), AsmReadCr2 ());
  WriteUnaligned64 ((UINT64 *)(Vmcb + 0x668), AsmReadMsr64 (0x277));   // PAT
  AsmWriteMsr64 (MSR_HSAVE_PA, (UINTN)P + 5 * EFI_PAGE_SIZE);

  HvPrepareAps (Blob, Vmcb, (UINTN)Pml4, Ctx);
  // The BSP alone gets bounded HLT exits. Set before its first VMRUN,
  // after copying the AP VMCBs, so cached intercepts cannot hide the bit.
  if (gHvBaikalCap != 0 && mHvXhcPage != 0) {
    *(UINT32 *)(Vmcb + 0x0C) |= BIT24;
  }
  DEBUG ((DEBUG_INFO, "PS4HV: host at %p, entering guest mode\n", P));
  HvShowDiskPrep ();
  HvBringupMark (5);
  Ret = ((HV_ENTER)(UINTN)(Blob + (HvEnter - HvBlobStart)))(Ctx);
  mHvLaunched = TRUE;
  HvBringupMark (6);
  {
    // Ps4IommuDxe switches the IOMMU off at ExitBootServices unless the
    // hypervisor runs: the guest's 00:14.7 interrupts need the remapping table
    STATIC EFI_GUID  HvLaunchedGuid = {
      0x5c0e2b7a, 0x91d4, 0x4f3e, { 0x8a, 0x16, 0x3d, 0x70, 0xb2, 0xc5, 0xe9, 0x41 }
    };
    EFI_HANDLE       Handle = NULL;

    gBS->InstallProtocolInterface (&Handle, &HvLaunchedGuid, EFI_NATIVE_INTERFACE, NULL);
  }
  if (mHvApTable != 0) {
    mOrigEbs                  = gBS->ExitBootServices;
    gBS->ExitBootServices     = HvExitBootServices;
    gBS->Hdr.CRC32            = 0;
    gBS->CalculateCrc32 (gBS, gBS->Hdr.HeaderSize, &gBS->Hdr.CRC32);
  }
  {
    UINT32  A6;

    AsmCpuid (6, &A6, NULL, NULL, NULL);
    AsmCpuid (0x80000001, NULL, NULL, &Ecx, NULL);
    DEBUG ((DEBUG_INFO, "PS4HV: running as guest (ret %ld): cpuid6 eax %x (ARAT %d), svm %d, efer %lx\n",
      Ret, A6, (A6 >> 2) & 1, (Ecx >> 2) & 1, AsmReadMsr64 (MSR_EFER)));
  }
}

STATIC
VOID
EFIAPI
HvImageLoaded (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EFI_HANDLE                 *Handles;
  UINTN                      Count, Index;
  EFI_LOADED_IMAGE_PROTOCOL  *Li;

  while (!EFI_ERROR (gBS->LocateHandleBuffer (ByRegisterNotify, NULL, mImageReg, &Count, &Handles))) {
    for (Index = 0; Index < Count; Index++) {
      if (!EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiLoadedImageProtocolGuid, (VOID **)&Li)) &&
          (Li->ImageBase != NULL) && (mAll || Ps4IsWindowsBootApp (Li->ImageBase, Li->ImageSize)))
      {
        DEBUG ((DEBUG_INFO, "PS4HV: OS loader at %p\n", Li->ImageBase));
        // temperature reading (and the fan curve): only for Windows, which leaves the ICC mailbox alone
        mHvFan.On    = (mHvFan.Regs != 0) && Ps4IsWindowsBootApp (Li->ImageBase, Li->ImageSize);
        mHvFan.Curve = mHvFan.On && (mHvFan.Config.FanMode == Ps4FanCurve);
        DEBUG ((DEBUG_INFO, "PS4HV: temperature %a, fan curve %a\n", mHvFan.On ? "on" : "off", mHvFan.Curve ? "on" : "off"));
        if (mHvFan.On) {
          // the HDMI bridge's bring-up, kept for a cable that is pulled and plugged back in (HvFan.c)
          STATIC MN_CQ  Q;
          UINTN         N;

          for (N = 0; N < 3; N++) {
            if (N == 0) {
              MnBuildEnableVideo (&Q, 16 /* CEA VIC 16: 1920x1080p60, the firmware's mode */, FALSE);
            } else if (N == 1) {
              MnBuildAudioInput (&Q);
            } else {
              MnBuildAudioEnable (&Q);
            }

            MnCqFinish (&Q);
            if (Q.Used <= sizeof (mHvFan.Hdmi[N])) {
              CopyMem (mHvFan.Hdmi[N], Q.Buffer, Q.Used);
              mHvFan.HdmiLen[N] = (UINT16)Q.Used;
            }
          }

          DEBUG ((DEBUG_INFO, "PS4HV: HDMI bring-up kept for a re-plug: %d + %d + %d bytes\n", mHvFan.HdmiLen[0], mHvFan.HdmiLen[1], mHvFan.HdmiLen[2]));
        }
        FreePool (Handles);
        gBS->CloseEvent (Event);
        HvBringupMark (2);
        HvLaunch ();
        return;
      }
    }

    FreePool (Handles);
  }
}

STATIC
VOID
EFIAPI
HvReadyToBoot (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  BOOLEAN                          Off = FALSE;
  EFI_EVENT                        Ev;

  gBS->CloseEvent (Event);
  {
    PS4_CONFIG  Cfg;

    // Ps4SetupApp settings (data/4edk2/img/ps4setup.nv) only
    Ps4ConfigLoad (&Cfg);
    Off       = (Cfg.HvMode == Ps4HvOff);
    mAll      = (Cfg.HvMode == Ps4HvAll);
    mNoClass  = mNoClass || Cfg.HvNoClass;
    mNoGhost  = Cfg.HvNoGhost;
    mKeepMcfg = Cfg.HvKeepMcfg;
    mOneCpu   = Cfg.HvOneCpu;
    mStats     = Cfg.HvStats;
    mCfgLog    = Cfg.HvCfgLog;
    mRtc       = Cfg.HvRtc;
    mUartAsync = Cfg.HvUartAsync;
    mIoCore    = Cfg.HvIoCore && !mOneCpu;
    mDiskNmi   = Cfg.HvDiskNmi;
#ifndef PS4_HV_QEMU
    mBaikalBringup = Ps4SbIsBaikal ();
    if (mBaikalBringup) {
      // The NMI path programs the legacy glue interrupt registers.
      // Keep synchronous disk I/O until Baikal routing is implemented.
      mDiskNmi = FALSE;
    }
#endif
    HvBringupMark (1);

    // ICC mailbox for the fan curve (Aeolia / Belize / Baikal) + dynamic UART
    CopyMem (&mHvFan.Config, &Cfg, sizeof (Cfg));
    {
      UINTN  FanRegs = 0;
      UINTN  FanSpm  = 0;

      gHvUartMmio = Ps4SbGetUartBase ();
      if (Ps4SbGetIccBases (&FanRegs, &FanSpm)) {
        mHvFan.Regs = (UINT64)FanRegs;
        mHvFan.Spm  = (UINT64)FanSpm;
      }

      mHvFan.TscPerSec = GetPerformanceCounterProperties (NULL, NULL);
#ifdef PS4_HV_QEMU
      {
        // Against the ACPI PM timer (q35: port 0x608, 3579545 Hz, 24 bits): the DSC's TimerLib assumes a TSC
        // rate, so a delay measured with it says nothing about the real one (the RTC needs the real one).
        UINT32  P0 = IoRead32 (0x608) & 0xFFFFFF;
        UINT64  T0 = AsmReadTsc ();

        while (((IoRead32 (0x608) - P0) & 0xFFFFFF) < 71591) {
        }

        mHvFan.TscPerSec = (AsmReadTsc () - T0) * 50;
        mHvFan.Regs      = 0;                    // no ICC
        gHvUartPort      = 0x3F8;
      }
#endif
    }

    // Firmware TPM 2.0 (sec.tpm): its core runs in the host, the OS sees a CRB TPM
    if (Cfg.Tpm && !Off) {
      HvTpmStart (mHvFan.TscPerSec);
    }
  }

  if (mDiskNmi) {
    mIoCore = FALSE;                             // one or the other: with the disk's NMI no CPU is kept
  }

  // The BSP is the CPU running this driver.  After a warm reset that an OS
  // started on an AP (Windows bugchecks on any CPU) it is not APIC 0.
  // (not IA32_APIC_BASE.BSP: that bit stays on the hardware's boot core, so
  // after such a reset the CPU running the firmware does not have it)
  mHvBspId = (MmioRead32 (0xFEE00020) >> 24) & 7;
  if (mHvBspId != 0) {
    DEBUG ((DEBUG_INFO, "PS4HV: BSP is APIC %d (warm reset from an AP)\n", mHvBspId));
  }

  if (mHvBspId == HV_IOCORE_APIC) {
    mIoCore = FALSE;                             // the I/O core's CPU is the BSP now
  }

  DEBUG ((DEBUG_INFO, "PS4HV: %a\n", Off ? "disabled by settings" : (mAll ? "armed for every OS loader" : "armed for Windows Boot Manager")));
  if (!Off && !EFI_ERROR (gBS->CreateEvent (EVT_NOTIFY_SIGNAL, TPL_CALLBACK, HvImageLoaded, NULL, &Ev))) {
    gBS->RegisterProtocolNotify (&gEfiLoadedImageProtocolGuid, Ev, &mImageReg);
  }
}

EFI_STATUS
EFIAPI
Ps4HvDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_EVENT  Ev;

#ifdef PS4_HV_QEMU
  // loaded from the UEFI shell, after ReadyToBoot: arm right away
  HvReadyToBoot (NULL, NULL);
  return EFI_SUCCESS;
#endif
  return gBS->CreateEventEx (EVT_NOTIFY_SIGNAL, TPL_CALLBACK, HvReadyToBoot, NULL, &gEfiEventReadyToBootGuid, &Ev);
}
