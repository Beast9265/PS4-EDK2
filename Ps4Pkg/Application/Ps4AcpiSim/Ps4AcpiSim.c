/** @file
  QEMU test harness: reshape QEMU's ACPI tables into the PS4 profile
  (hardware-reduced FADT without PM timer / SCI, MADT without IOAPIC
  and legacy PIC) and chain-load the Windows boot manager.  Lets the
  Windows-on-PS4 ACPI questions be answered on a PC with a working
  screen and serial port.

  Options are read from \ps4acpi.cfg (space separated tokens):
    hwreduced   replace FADT with an ACPI 6.5 hardware-reduced one
    noioapic    drop IOAPIC / interrupt source override entries, clear PCAT_COMPAT
    nohpet      drop the HPET table
    noboot      do not chain-load bootmgfw (just patch and return)

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <IndustryStandard/Acpi.h>
#include <Guid/Acpi.h>
#include <Guid/FileInfo.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/SimpleFileSystem.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DevicePathLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>

STATIC BOOLEAN  mHwReduced, mNoIoApic, mNoHpet, mNoBoot, mPs4Dsdt, mNoIso, mPs4Hpet;
STATIC EFI_FILE_PROTOCOL  *mRoot;

STATIC
VOID
FixSum (
  IN EFI_ACPI_DESCRIPTION_HEADER  *H
  )
{
  H->Checksum = 0;
  H->Checksum = CalculateCheckSum8 ((UINT8 *)H, H->Length);
}

STATIC
VOID *
AllocAcpi (
  IN UINTN  Size
  )
{
  EFI_PHYSICAL_ADDRESS  A = 0xFFFFFFFF;

  if (EFI_ERROR (gBS->AllocatePages (AllocateMaxAddress, EfiACPIReclaimMemory, EFI_SIZE_TO_PAGES (Size), &A))) {
    return NULL;
  }

  ZeroMem ((VOID *)(UINTN)A, Size);
  return (VOID *)(UINTN)A;
}

STATIC
VOID
ReadConfig (
  IN EFI_HANDLE  ImageHandle
  )
{
  EFI_LOADED_IMAGE_PROTOCOL        *Li;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_FILE_PROTOCOL                *Root, *F;
  CHAR8                            Buf[256];
  UINTN                            Len;

  if (EFI_ERROR (gBS->HandleProtocol (ImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&Li)) ||
      EFI_ERROR (gBS->HandleProtocol (Li->DeviceHandle, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs)) ||
      EFI_ERROR (Fs->OpenVolume (Fs, &Root)) ||
      ((mRoot = Root) == NULL) ||
      EFI_ERROR (Root->Open (Root, &F, L"\\ps4acpi.cfg", EFI_FILE_MODE_READ, 0)))
  {
    Print (L"Ps4AcpiSim: no \\ps4acpi.cfg, defaults (no changes)\n");
    return;
  }

  Len = sizeof (Buf) - 1;
  F->Read (F, &Len, Buf);
  Buf[Len] = 0;
  F->Close (F);
  mHwReduced = AsciiStrStr (Buf, "hwreduced") != NULL;
  mNoIoApic  = AsciiStrStr (Buf, "noioapic") != NULL;
  mNoHpet    = AsciiStrStr (Buf, "nohpet") != NULL;
  mNoBoot    = AsciiStrStr (Buf, "noboot") != NULL;
  mPs4Dsdt   = AsciiStrStr (Buf, "ps4dsdt") != NULL;
  mNoIso     = AsciiStrStr (Buf, "noiso") != NULL;
  mPs4Hpet   = AsciiStrStr (Buf, "ps4hpet") != NULL;
}

STATIC
EFI_ACPI_DESCRIPTION_HEADER *
NewFadt (
  IN EFI_ACPI_DESCRIPTION_HEADER  *Old
  )
{
  EFI_ACPI_6_5_FIXED_ACPI_DESCRIPTION_TABLE  *N;
  EFI_ACPI_3_0_FIXED_ACPI_DESCRIPTION_TABLE  *O = (VOID *)Old;

  N = AllocAcpi (sizeof (*N));
  CopyMem (&N->Header, Old, sizeof (EFI_ACPI_DESCRIPTION_HEADER));
  N->Header.Length     = sizeof (*N);
  N->Header.Revision   = EFI_ACPI_6_5_FIXED_ACPI_DESCRIPTION_TABLE_REVISION;
  N->MinorVersion      = EFI_ACPI_6_5_FIXED_ACPI_DESCRIPTION_TABLE_MINOR_REVISION;
  N->FirmwareCtrl      = O->FirmwareCtrl;
  N->Dsdt              = O->Dsdt;
  N->XFirmwareCtrl     = O->XFirmwareCtrl;
  N->XDsdt             = (O->XDsdt != 0) ? O->XDsdt : O->Dsdt;
  if (mPs4Dsdt && (mRoot != NULL)) {
    EFI_FILE_PROTOCOL  *F;
    UINTN              Len = SIZE_64KB;
    VOID               *D  = AllocAcpi (Len);

    if (!EFI_ERROR (mRoot->Open (mRoot, &F, L"\\ps4dsdt.aml", EFI_FILE_MODE_READ, 0))) {
      F->Read (F, &Len, D);
      F->Close (F);
      N->Dsdt  = (UINT32)(UINTN)D;
      N->XDsdt = (UINT64)(UINTN)D;
      Print (L"  DSDT <- \\ps4dsdt.aml (%d bytes)\n", Len);
    }
  }

  N->PreferredPmProfile = EFI_ACPI_6_5_PM_PROFILE_DESKTOP;
  N->IaPcBootArch      = EFI_ACPI_6_5_VGA_NOT_PRESENT | EFI_ACPI_6_5_PCIE_ASPM_CONTROLS | EFI_ACPI_6_5_CMOS_RTC_NOT_PRESENT;
  N->Flags             = EFI_ACPI_6_5_HW_REDUCED_ACPI | EFI_ACPI_6_5_TMR_VAL_EXT | EFI_ACPI_6_5_PWR_BUTTON | EFI_ACPI_6_5_SLP_BUTTON;
  FixSum (&N->Header);
  return &N->Header;
}

STATIC
EFI_ACPI_DESCRIPTION_HEADER *
NewMadt (
  IN EFI_ACPI_DESCRIPTION_HEADER  *Old
  )
{
  EFI_ACPI_DESCRIPTION_HEADER  *N;
  UINT8                        *S, *D, *End;

  N = AllocAcpi (Old->Length);
  CopyMem (N, Old, sizeof (EFI_ACPI_6_5_MULTIPLE_APIC_DESCRIPTION_TABLE_HEADER));
  ((EFI_ACPI_6_5_MULTIPLE_APIC_DESCRIPTION_TABLE_HEADER *)N)->Flags = 0;   // no PCAT_COMPAT (no 8259)
  S   = (UINT8 *)Old + sizeof (EFI_ACPI_6_5_MULTIPLE_APIC_DESCRIPTION_TABLE_HEADER);
  End = (UINT8 *)Old + Old->Length;
  D   = (UINT8 *)N + sizeof (EFI_ACPI_6_5_MULTIPLE_APIC_DESCRIPTION_TABLE_HEADER);
  while ((S + 2 <= End) && (S[1] != 0)) {
    if (!((mNoIoApic && (S[0] == EFI_ACPI_6_5_IO_APIC)) || (S[0] == EFI_ACPI_6_5_INTERRUPT_SOURCE_OVERRIDE))) {
      CopyMem (D, S, S[1]);
      D += S[1];
    }

    S += S[1];
  }

  N->Length = (UINT32)(D - (UINT8 *)N);
  FixSum (N);
  return N;
}

EFI_STATUS
EFIAPI
UefiMain (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER  *Rsdp = NULL;
  EFI_ACPI_DESCRIPTION_HEADER                   *Xsdt, *Rsdt, *T, *R;
  UINT64                                        *XEnt;
  UINT32                                        *REnt;
  UINTN                                         N, I, J, Out;
  EFI_LOADED_IMAGE_PROTOCOL                     *Li;
  EFI_DEVICE_PATH_PROTOCOL                      *Dp;
  EFI_HANDLE                                    Child;
  EFI_STATUS                                    Status;

  ReadConfig (ImageHandle);
  Print (L"Ps4AcpiSim: hwreduced=%d noioapic=%d nohpet=%d\n", mHwReduced, mNoIoApic, mNoHpet);

  EfiGetSystemConfigurationTable (&gEfiAcpi20TableGuid, (VOID **)&Rsdp);
  if (Rsdp == NULL) {
    Print (L"Ps4AcpiSim: no ACPI 2.0 RSDP\n");
    return EFI_NOT_FOUND;
  }

  Xsdt = (VOID *)(UINTN)Rsdp->XsdtAddress;
  Rsdt = (VOID *)(UINTN)Rsdp->RsdtAddress;
  XEnt = (UINT64 *)((UINT8 *)Xsdt + sizeof (*Xsdt));
  N    = (Xsdt->Length - sizeof (*Xsdt)) / 8;
  Out  = 0;
  for (I = 0; I < N; I++) {
    T = (VOID *)(UINTN)ReadUnaligned64 (&XEnt[I]);
    R = T;
    if (mHwReduced && (T->Signature == EFI_ACPI_6_5_FIXED_ACPI_DESCRIPTION_TABLE_SIGNATURE)) {
      R = NewFadt (T);
    } else if ((mNoIoApic || mNoIso) && (T->Signature == EFI_ACPI_6_5_MULTIPLE_APIC_DESCRIPTION_TABLE_SIGNATURE)) {
      R = NewMadt (T);
    } else if (mNoHpet && (T->Signature == SIGNATURE_32 ('H', 'P', 'E', 'T'))) {
      R = NULL;
    } else if (mPs4Hpet && (T->Signature == SIGNATURE_32 ('H', 'P', 'E', 'T'))) {
      // PS4 table contents: block id from Belize GCAP (no legacy route), QWORD access
      UINT8  *H = (UINT8 *)T;

      Print (L"  HPET id %08x gas access %d min tick %d\n", *(UINT32 *)(H + 36), H[43], *(UINT16 *)(H + 53));
      *(UINT32 *)(H + 36) = 0x00002301;
      H[43]               = 4;
      *(UINT16 *)(H + 53) = 0x80;
      FixSum (T);
    }

    Print (L"  %c%c%c%c %a\n", T->Signature & 0xFF, (T->Signature >> 8) & 0xFF, (T->Signature >> 16) & 0xFF, T->Signature >> 24, R == NULL ? "dropped" : (R != T ? "replaced" : "kept"));
    if (R != NULL) {
      WriteUnaligned64 (&XEnt[Out++], (UINT64)(UINTN)R);
    }
  }

  Xsdt->Length = (UINT32)(sizeof (*Xsdt) + Out * 8);
  FixSum (Xsdt);

  // keep the RSDT consistent (same order)
  if (Rsdt != NULL) {
    REnt = (UINT32 *)((UINT8 *)Rsdt + sizeof (*Rsdt));
    for (J = 0; J < Out && J < (Rsdt->Length - sizeof (*Rsdt)) / 4; J++) {
      REnt[J] = (UINT32)ReadUnaligned64 (&XEnt[J]);
    }

    Rsdt->Length = (UINT32)(sizeof (*Rsdt) + J * 4);
    FixSum (Rsdt);
  }

  if (mNoBoot) {
    return EFI_SUCCESS;
  }

  gBS->HandleProtocol (ImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&Li);
  Dp     = FileDevicePath (Li->DeviceHandle, L"\\EFI\\Microsoft\\Boot\\bootmgfw.efi");
  Status = gBS->LoadImage (FALSE, ImageHandle, Dp, NULL, 0, &Child);
  Print (L"Ps4AcpiSim: load bootmgfw: %r\n", Status);
  if (!EFI_ERROR (Status)) {
    Status = gBS->StartImage (Child, NULL, NULL);
  }

  return Status;
}
