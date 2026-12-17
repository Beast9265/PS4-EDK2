/** @file
  Hand the GPU's VBIOS to the OS in an ACPI VFCT table.

  An OS GPU driver (AMD's Windows driver, Linux amdgpu) looks for the VBIOS
  in VFCT first on UEFI systems, which have no legacy option ROM shadow.
  The layout is AMD's (atombios.h: UEFI_ACPI_VFCT, VFCT_IMAGE_HEADER).

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include "Ps4Display.h"
#include <IndustryStandard/Acpi.h>
#include <Protocol/AcpiTable.h>
#include <Library/UefiLib.h>

#pragma pack(1)
typedef struct {
  EFI_ACPI_DESCRIPTION_HEADER    Header;
  UINT8                          TableUuid[16];
  UINT32                         VbiosImageOffset;
  UINT32                         Lib1ImageOffset;
  UINT32                         Reserved[4];
} VFCT_TABLE;

typedef struct {
  UINT32    PciBus;
  UINT32    PciDevice;
  UINT32    PciFunction;
  UINT16    VendorId;
  UINT16    DeviceId;
  UINT16    SsVid;
  UINT16    Ssid;
  UINT32    Revision;
  UINT32    ImageLength;
} VFCT_IMAGE_HEADER;
#pragma pack()

STATIC VOID   *mVfct;
STATIC UINTN  mVfctLen;

STATIC
VOID
EFIAPI
VfctInstall (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EFI_ACPI_TABLE_PROTOCOL  *Acpi;
  UINTN                    Key;
  EFI_STATUS               Status;

  gBS->CloseEvent (Event);
  Status = gBS->LocateProtocol (&gEfiAcpiTableProtocolGuid, NULL, (VOID **)&Acpi);
  if (!EFI_ERROR (Status)) {
    Status = Acpi->InstallAcpiTable (Acpi, mVfct, mVfctLen, &Key);
  }

  DEBUG ((DEBUG_INFO, "PS4 ATOM: VFCT (%d bytes of VBIOS) installed: %r\n", mVfctLen - sizeof (VFCT_TABLE) - sizeof (VFCT_IMAGE_HEADER), Status));
}

/**
  Build the VFCT for the GPU at 00:01.0 with Bios and install it at
  ReadyToBoot (the ACPI table protocol is there by then).
**/
VOID
Ps4InstallVfct (
  IN PS4_DISPLAY_DEV  *Dev,
  IN CONST UINT8      *Bios,
  IN UINTN            Size
  )
{
  VFCT_TABLE         *T;
  VFCT_IMAGE_HEADER  *I;
  UINT32             Id = 0, Sub = 0, Class = 0;
  UINTN              Seg, Bus, Device, Function;
  EFI_EVENT          Ev;

  if (mVfct != NULL) {
    return;
  }

  Dev->PciIo->Pci.Read (Dev->PciIo, EfiPciIoWidthUint32, 0x00, 1, &Id);
  Dev->PciIo->Pci.Read (Dev->PciIo, EfiPciIoWidthUint32, 0x08, 1, &Class);
  Dev->PciIo->Pci.Read (Dev->PciIo, EfiPciIoWidthUint32, 0x2C, 1, &Sub);
  Dev->PciIo->GetLocation (Dev->PciIo, &Seg, &Bus, &Device, &Function);

  mVfctLen = sizeof (VFCT_TABLE) + sizeof (VFCT_IMAGE_HEADER) + ALIGN_VALUE (Size, 4);
  mVfct    = AllocateZeroPool (mVfctLen);
  if (mVfct == NULL) {
    return;
  }

  T = mVfct;
  T->Header.Signature       = SIGNATURE_32 ('V', 'F', 'C', 'T');
  T->Header.Length          = (UINT32)mVfctLen;
  T->Header.Revision        = 1;
  CopyMem (T->Header.OemId, "PS4UEF", 6);
  T->Header.OemTableId      = SIGNATURE_64 ('P', 'S', '4', 'V', 'B', 'I', 'O', 'S');
  T->Header.OemRevision     = 1;
  T->Header.CreatorId       = SIGNATURE_32 ('P', 'S', '4', ' ');
  T->Header.CreatorRevision = 1;
  T->VbiosImageOffset       = sizeof (VFCT_TABLE);
  T->Lib1ImageOffset        = 0;

  I = (VFCT_IMAGE_HEADER *)(T + 1);
  I->PciBus      = (UINT32)Bus;
  I->PciDevice   = (UINT32)Device;
  I->PciFunction = (UINT32)Function;
  I->VendorId    = (UINT16)Id;
  I->DeviceId    = (UINT16)(Id >> 16);
  I->SsVid       = (UINT16)Sub;
  I->Ssid        = (UINT16)(Sub >> 16);
  I->Revision    = Class & 0xFF;
  I->ImageLength = (UINT32)Size;
  CopyMem (I + 1, Bios, Size);

  DEBUG ((DEBUG_INFO, "PS4 ATOM: VFCT for %02x:%02x.%x %04x:%04x sub %08x rev %x, %d bytes\n",
    Bus, Device, Function, (UINT16)Id, (UINT16)(Id >> 16), Sub, Class & 0xFF, Size));
  EfiCreateEventReadyToBootEx (TPL_CALLBACK, VfctInstall, NULL, &Ev);
}
