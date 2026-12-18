/** @file
  PS4 (Belize) internal drive: make its AHCI controller visible to the
  standard EDK2 SATA stack.

  On the Belize southbridge the AHCI HBA of the internal HDD/SSD is not a PCI
  function of its own.  It sits behind BAR2 of 00:14.7 (104D:90CF), a
  function with a "system peripheral" class code that also carries the two
  xHCI controllers (BAR0, BAR4) - Linux drives all three from xhci-aeolia.c
  and logs "ata1: SATA max UDMA/133 abar m2097152@0xdc200000".

  SataControllerDxe and AtaAtapiPassThru want a PCI I/O instance with the
  AHCI class code and the ABAR at BAR5.  Rather than patching them, describe
  the HBA as a non-discoverable AHCI device: NonDiscoverablePciDeviceDxe
  then produces exactly that PCI I/O on a handle of its own, and the stock
  drivers bind to it (SataControllerDxe -> AtaAtapiPassThru -> AtaBusDxe ->
  Block I/O -> PartitionDxe for the drive's GPT).

  Write guard: the drive holds Orbis.  As soon as its Block I/O appears,
  its write entry points are replaced by ones that refuse unless
  PS4_DISK_GUARD_PROTOCOL has been opened - which only Ps4HddCryptDxe does,
  around a write into the blocks of a disk image.  Partitions write through
  the drive's Block I/O, so they are covered too.

  DMA: the HBA takes 31-bit addresses only (Linux: board_ahci_31bit_dma).
  All PS4 RAM below 4 GiB lies below 2 GiB, and NonDiscoverablePciDeviceDxe
  bounces anything above 4 GiB, so no buffer can end up out of reach.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <IndustryStandard/Pci.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/NonDiscoverableDeviceRegistrationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Library/DevicePathLib.h>
#include <Library/HobLib.h>
#include <Guid/Ps4HddKey.h>
#include <Protocol/BlockIo.h>
#include <Protocol/BlockIo2.h>
#include <Protocol/Ps4DiskGuard.h>
#include <Protocol/PartitionInfo.h>
#include <Protocol/PciIo.h>

#define PS4_BELIZE_USB_SATA  0x90CF104D      // 00:14.7: xHCI (BAR0), AHCI (BAR2), xHCI (BAR4)
#define PS4_BAIKAL_USB_SATA  0x90DE104D      // 00:14.7: Baikal xHCI (BAR0), AHCI (BAR2), xHCI (BAR4)
#define PS4_ABAR_SIZE        SIZE_2MB        // size of BAR2

STATIC BOOLEAN  mRegistered;
STATIC VOID     *mPciIoRegistration;

// write guard
STATIC EFI_GUID                 mGuardGuid = PS4_DISK_GUARD_PROTOCOL_GUID;
STATIC VOID                     *mBlockIoRegistration;
STATIC EFI_HANDLE               mAhciHandle;         // the non-discoverable HBA
STATIC EFI_BLOCK_IO_PROTOCOL    *mDrive;
STATIC EFI_BLOCK_WRITE          mDriveWrite;
STATIC EFI_BLOCK_IO2_PROTOCOL   *mDrive2;
STATIC EFI_BLOCK_WRITE_EX       mDriveWriteEx;
STATIC BOOLEAN                  mGuardOpen;
STATIC UINTN                    mRefused;

STATIC
VOID
EFIAPI
GuardAllow (
  IN PS4_DISK_GUARD_PROTOCOL  *This,
  IN BOOLEAN                  Allow
  )
{
  mGuardOpen = Allow;
}

STATIC PS4_DISK_GUARD_PROTOCOL  mGuard = { GuardAllow };

STATIC
VOID
Refused (
  IN EFI_LBA  Lba,
  IN UINTN    BufferSize
  )
{
  if (mRefused++ < 16) {
    DEBUG ((DEBUG_ERROR, "PS4SATA: refused a write to the internal drive (LBA %lx, %d bytes)\n", Lba, (UINT32)BufferSize));
  }
}

STATIC
EFI_STATUS
EFIAPI
GuardWriteBlocks (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN UINT32                 MediaId,
  IN EFI_LBA                Lba,
  IN UINTN                  BufferSize,
  IN VOID                   *Buffer
  )
{
  if (!mGuardOpen) {
    Refused (Lba, BufferSize);
    return EFI_WRITE_PROTECTED;
  }

  return mDriveWrite (This, MediaId, Lba, BufferSize, Buffer);
}

STATIC
EFI_STATUS
EFIAPI
GuardWriteBlocksEx (
  IN     EFI_BLOCK_IO2_PROTOCOL  *This,
  IN     UINT32                  MediaId,
  IN     EFI_LBA                 Lba,
  IN OUT EFI_BLOCK_IO2_TOKEN     *Token,
  IN     UINTN                   BufferSize,
  IN     VOID                    *Buffer
  )
{
  if (!mGuardOpen) {
    Refused (Lba, BufferSize);
    return EFI_WRITE_PROTECTED;
  }

  return mDriveWriteEx (This, MediaId, Lba, Token, BufferSize, Buffer);
}

/** TRUE when Path starts with the device path of our HBA and ends in a Sata() node. **/
STATIC
BOOLEAN
IsInternalDrive (
  IN EFI_DEVICE_PATH_PROTOCOL  *Path
  )
{
  EFI_DEVICE_PATH_PROTOCOL  *Hba;
  EFI_DEVICE_PATH_PROTOCOL  *Last = NULL;
  UINTN                     HbaSize;

  if ((mAhciHandle == NULL) || (Path == NULL)) {
    return FALSE;
  }

  Hba = DevicePathFromHandle (mAhciHandle);
  if (Hba == NULL) {
    return FALSE;
  }

  HbaSize = GetDevicePathSize (Hba) - END_DEVICE_PATH_LENGTH;
  if ((GetDevicePathSize (Path) <= HbaSize + END_DEVICE_PATH_LENGTH) || (CompareMem (Path, Hba, HbaSize) != 0)) {
    return FALSE;
  }

  for ( ; !IsDevicePathEnd (Path); Path = NextDevicePathNode (Path)) {
    Last = Path;
  }

  return (DevicePathType (Last) == MESSAGING_DEVICE_PATH) && (DevicePathSubType (Last) == MSG_SATA_DP);
}

/** A Block I/O appeared: if it is the internal drive itself, guard its writes. **/
STATIC
VOID
EFIAPI
OnBlockIo (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EFI_HANDLE              *Handles;
  UINTN                   Count;
  UINTN                   Index;
  EFI_BLOCK_IO_PROTOCOL   *BlockIo;
  EFI_BLOCK_IO2_PROTOCOL  *BlockIo2;

  if ((mDrive != NULL) ||
      EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &Count, &Handles)))
  {
    return;
  }

  for (Index = 0; (Index < Count) && (mDrive == NULL); Index++) {
    if (!IsInternalDrive (DevicePathFromHandle (Handles[Index])) ||
        EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiBlockIoProtocolGuid, (VOID **)&BlockIo)))
    {
      continue;
    }

    mDriveWrite          = BlockIo->WriteBlocks;
    BlockIo->WriteBlocks = GuardWriteBlocks;
    mDrive               = BlockIo;
    if (!EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiBlockIo2ProtocolGuid, (VOID **)&BlockIo2))) {
      mDriveWriteEx           = BlockIo2->WriteBlocksEx;
      BlockIo2->WriteBlocksEx = GuardWriteBlocksEx;
      mDrive2                 = BlockIo2;
    }

    DEBUG ((DEBUG_INFO, "PS4SATA: internal drive is write-guarded (only disk image blocks can be written)\n"));
  }

  FreePool (Handles);
}

/**
  A PCI I/O instance appeared: once 00:14.7 is enumerated, take the ABAR
  from its BAR2 and register the HBA.
**/
STATIC
VOID
EFIAPI
OnPciIo (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EFI_STATUS           Status;
  EFI_HANDLE           *Handles;
  UINTN                Count;
  UINTN                Index;
  EFI_PCI_IO_PROTOCOL  *PciIo;
  UINTN                Seg, Bus, Dev, Fn;
  UINT32               Id;
  UINT32               Bar[2];
  UINT64               Abar;
  EFI_HANDLE           Handle;

  if (mRegistered) {
    return;
  }

  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiPciIoProtocolGuid, NULL, &Count, &Handles);
  if (EFI_ERROR (Status)) {
    return;
  }

  for (Index = 0; (Index < Count) && !mRegistered; Index++) {
    Status = gBS->HandleProtocol (Handles[Index], &gEfiPciIoProtocolGuid, (VOID **)&PciIo);
    if (EFI_ERROR (Status) ||
        EFI_ERROR (PciIo->GetLocation (PciIo, &Seg, &Bus, &Dev, &Fn)) ||
        (Bus != 0) || (Dev != 0x14) || (Fn != 7) ||
        EFI_ERROR (PciIo->Pci.Read (PciIo, EfiPciIoWidthUint32, PCI_VENDOR_ID_OFFSET, 1, &Id)) ||
        ((Id != PS4_BELIZE_USB_SATA) && (Id != PS4_BAIKAL_USB_SATA)))
    {
      continue;
    }

    Status = PciIo->Pci.Read (PciIo, EfiPciIoWidthUint32, PCI_BASE_ADDRESSREG_OFFSET + 2 * 4, 2, Bar);
    if (EFI_ERROR (Status)) {
      continue;
    }

    Abar = (Bar[0] & ~0xFULL) | LShiftU64 (Bar[1], 32);
    if ((Abar == 0) || ((Bar[0] & ~0xFU) == 0xFFFFFFF0)) {
      DEBUG ((DEBUG_ERROR, "PS4SATA: 00:14.7 BAR2 not assigned (%08x %08x)\n", Bar[0], Bar[1]));
      continue;
    }

    // The HBA only answers while the function decodes memory, and only
    // moves data while it may master the bus - whichever driver owns the
    // function (XhciDxe) has not necessarily started yet.
    PciIo->Attributes (
             PciIo,
             EfiPciIoAttributeOperationEnable,
             EFI_PCI_IO_ATTRIBUTE_MEMORY | EFI_PCI_IO_ATTRIBUTE_BUS_MASTER,
             NULL
             );

    Handle = NULL;
    Status = RegisterNonDiscoverableMmioDevice (
               NonDiscoverableDeviceTypeAhci,
               NonDiscoverableDeviceDmaTypeCoherent,
               NULL,
               &Handle,
               1,
               Abar,
               (UINTN)PS4_ABAR_SIZE
               );
    DEBUG ((DEBUG_INFO, "PS4SATA: internal drive AHCI at %lx: %r\n", Abar, Status));
    mRegistered = !EFI_ERROR (Status);
    if (mRegistered) {
      mAhciHandle = Handle;
    }
  }

  FreePool (Handles);
  if (mRegistered) {
    gBS->CloseEvent (Event);
  }
}

/**
  Bring-up aid (to be removed once the .img disks work): list every block
  device the firmware ended up with - the internal drive, its GPT partitions
  and their type GUIDs - when a boot option is about to start.
**/
STATIC
VOID
EFIAPI
OnReadyToBoot (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EFI_HANDLE                   *Handles;
  UINTN                        Count;
  UINTN                        Index;
  EFI_BLOCK_IO_PROTOCOL        *BlockIo;
  EFI_PARTITION_INFO_PROTOCOL  *Part;
  CHAR16                       *Path;

  gBS->CloseEvent (Event);
  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &Count, &Handles))) {
    return;
  }

  for (Index = 0; Index < Count; Index++) {
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiBlockIoProtocolGuid, (VOID **)&BlockIo))) {
      continue;
    }

    Path = ConvertDevicePathToText (DevicePathFromHandle (Handles[Index]), TRUE, TRUE);
    DEBUG ((
      DEBUG_INFO,
      "PS4SATA blk: %s  %ld blocks of %d%a\n",
      (Path != NULL) ? Path : L"?",
      BlockIo->Media->LastBlock + 1,
      BlockIo->Media->BlockSize,
      BlockIo->Media->MediaPresent ? "" : " (no media)"
      ));
    if (Path != NULL) {
      FreePool (Path);
    }

    if (!EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiPartitionInfoProtocolGuid, (VOID **)&Part)) &&
        (Part->Type == PARTITION_TYPE_GPT))
    {
      DEBUG ((
        DEBUG_INFO,
        "PS4SATA      type %g attr %lx name \"%s\"\n",
        &Part->Info.Gpt.PartitionTypeGUID,
        Part->Info.Gpt.Attributes,
        Part->Info.Gpt.PartitionName
        ));
    }
  }

  FreePool (Handles);
}

EFI_STATUS
EFIAPI
Ps4SataDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_EVENT  Event;
  EFI_GUID   KeyGuid = PS4_HDD_KEY_HOB_GUID;

  // the key itself never goes to the console
  DEBUG ((
    DEBUG_INFO,
    "PS4SATA: internal drive key from the loader: %a\n",
    (GetFirstGuidHob (&KeyGuid) != NULL) ? "present" : "not provided"
    ));

  EfiCreateProtocolNotifyEvent (&gEfiPciIoProtocolGuid, TPL_CALLBACK, OnPciIo, NULL, &mPciIoRegistration);
  EfiCreateProtocolNotifyEvent (&gEfiBlockIoProtocolGuid, TPL_CALLBACK, OnBlockIo, NULL, &mBlockIoRegistration);
  gBS->InstallProtocolInterface (&ImageHandle, &mGuardGuid, EFI_NATIVE_INTERFACE, &mGuard);
  EfiCreateEventReadyToBootEx (TPL_CALLBACK, OnReadyToBoot, NULL, &Event);
  return EFI_SUCCESS;
}
