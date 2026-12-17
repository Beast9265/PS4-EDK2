/** @file
  PS4 internal drive: the decrypted view of the user partition.

  The user partition (GPT type C638477A-E002-4B57-A454-A27FB63A33A8, number
  27, "/user" in Orbis) is AES-128-XTS encrypted with the per-console EAP HDD
  key the loader hands over (Guid/Ps4HddKey.h).  This driver binds to that
  partition and produces a child handle whose Block I/O returns plaintext:
  the UFS2 filesystem that holds the .img disks.

  Same parameters as the PS4 Linux initramfs:
    cryptsetup --cipher aes-xts-plain64 -s 256 --offset 0 --skip <iv offset>
  The tweak of a sector is <iv offset> + its number inside the partition.
  Belize and Baikal consoles mix the partition position into the offset
  ((27 - 1) << 32), Aeolia uses 0, and some consoles do not follow their
  southbridge's rule - so, like the initramfs, both are tried and the one
  under which the UFS2 superblock shows its magic is taken.

  The child's Block I/O is read-only: no generic consumer can write to
  Orbis' filesystem.  PS4_HDD_CRYPT_PROTOCOL on the same handle is the one
  way to write, for the driver that owns the blocks of an image file.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <PiDxe.h>
#include <Guid/Ps4HddKey.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/HobLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>
#include <Protocol/DiskIo.h>
#include <Protocol/PartitionInfo.h>
#include <Protocol/Ps4HddCrypt.h>
#include <Protocol/Ps4DiskGuard.h>
#include <Library/Ps4XtsLib.h>

#define PS4_USER_PARTITION_TYPE_GUID \
  { 0xC638477A, 0xE002, 0x4B57, { 0xA4, 0x54, 0xA2, 0x7F, 0xB6, 0x3A, 0x33, 0xA8 } }

// device path node of the decrypted view, below the partition's HD() node
#define PS4_HDD_CRYPT_NODE_GUID \
  { 0x71d3b0c6, 0x52e8, 0x4a9f, { 0xb3, 0x14, 0x0c, 0x6e, 0x95, 0xa2, 0x7d, 0x18 } }

// UFS2: superblock at byte 65536 of the filesystem, fs_magic at offset 1372
#define UFS2_SBLOCK_OFFSET  65536
#define UFS2_MAGIC_OFFSET   1372
#define UFS2_MAGIC          0x19540119

#define CRYPT_DEV_SIGNATURE  SIGNATURE_32 ('P', '4', 'C', 'R')

typedef struct {
  UINT32                      Signature;
  EFI_HANDLE                  Handle;
  EFI_BLOCK_IO_PROTOCOL       BlockIo;
  EFI_BLOCK_IO_MEDIA          Media;
  PS4_HDD_CRYPT_PROTOCOL      Crypt;
  EFI_BLOCK_IO_PROTOCOL       *ParentBlockIo;
  EFI_DEVICE_PATH_PROTOCOL    *DevicePath;
  UINT64                      IvOffset;
  UINT8                       *Bounce;          // ciphertext on its way to the drive
} CRYPT_DEV;

#define BOUNCE_PAGES    256                                         // 1 MiB
#define BOUNCE_SECTORS  (EFI_PAGES_TO_SIZE (BOUNCE_PAGES) / PS4_XTS_SECTOR)

#define CRYPT_DEV_FROM_BLOCK_IO(a)  CR (a, CRYPT_DEV, BlockIo, CRYPT_DEV_SIGNATURE)
#define CRYPT_DEV_FROM_CRYPT(a)     CR (a, CRYPT_DEV, Crypt, CRYPT_DEV_SIGNATURE)

STATIC PS4_XTS_CTX  mXts;
STATIC EFI_GUID     mUserPartitionType = PS4_USER_PARTITION_TYPE_GUID;
STATIC EFI_GUID     mCryptProtocolGuid = PS4_HDD_CRYPT_PROTOCOL_GUID;
STATIC EFI_GUID     mGuardGuid         = PS4_DISK_GUARD_PROTOCOL_GUID;

#pragma pack(1)
STATIC CONST struct {
  VENDOR_DEVICE_PATH    Vendor;
} mCryptNode = {
  {
    { HARDWARE_DEVICE_PATH, HW_VENDOR_DP, { sizeof (VENDOR_DEVICE_PATH), 0 }
    },
    PS4_HDD_CRYPT_NODE_GUID
  }
};
#pragma pack()

//
// Block I/O of the decrypted view
//

STATIC
EFI_STATUS
EFIAPI
CryptReset (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN BOOLEAN                ExtendedVerification
  )
{
  CRYPT_DEV  *Dev = CRYPT_DEV_FROM_BLOCK_IO (This);

  return Dev->ParentBlockIo->Reset (Dev->ParentBlockIo, ExtendedVerification);
}

STATIC
EFI_STATUS
EFIAPI
CryptReadBlocks (
  IN  EFI_BLOCK_IO_PROTOCOL  *This,
  IN  UINT32                 MediaId,
  IN  EFI_LBA                Lba,
  IN  UINTN                  BufferSize,
  OUT VOID                   *Buffer
  )
{
  CRYPT_DEV   *Dev = CRYPT_DEV_FROM_BLOCK_IO (This);
  EFI_STATUS  Status;
  UINTN       Index;
  UINTN       Count = BufferSize / PS4_XTS_SECTOR;

  if (MediaId != Dev->Media.MediaId) {
    return EFI_MEDIA_CHANGED;
  }

  if ((Buffer == NULL) || ((BufferSize % PS4_XTS_SECTOR) != 0)) {
    return (Buffer == NULL) ? EFI_INVALID_PARAMETER : EFI_BAD_BUFFER_SIZE;
  }

  if ((Lba > Dev->Media.LastBlock) || (Count > Dev->Media.LastBlock - Lba + 1)) {
    return EFI_INVALID_PARAMETER;
  }

  if (Count == 0) {
    return EFI_SUCCESS;
  }

  Status = Dev->ParentBlockIo->ReadBlocks (Dev->ParentBlockIo, Dev->ParentBlockIo->Media->MediaId, Lba, BufferSize, Buffer);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  for (Index = 0; Index < Count; Index++) {
    Ps4XtsSector (&mXts, Dev->IvOffset + Lba + Index, (UINT8 *)Buffer + Index * PS4_XTS_SECTOR, FALSE);
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
CryptWriteBlocks (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN UINT32                 MediaId,
  IN EFI_LBA                Lba,
  IN UINTN                  BufferSize,
  IN VOID                   *Buffer
  )
{
  return EFI_WRITE_PROTECTED;                    // Orbis' filesystem is never written here
}

STATIC
EFI_STATUS
EFIAPI
CryptFlushBlocks (
  IN EFI_BLOCK_IO_PROTOCOL  *This
  )
{
  CRYPT_DEV  *Dev = CRYPT_DEV_FROM_BLOCK_IO (This);

  return Dev->ParentBlockIo->FlushBlocks (Dev->ParentBlockIo);
}

/**
  PS4_HDD_CRYPT_PROTOCOL.WriteSectors(): the only way to write through this
  driver.  The caller answers for which sectors it writes.
**/
STATIC
EFI_STATUS
EFIAPI
CryptWriteSectors (
  IN PS4_HDD_CRYPT_PROTOCOL  *This,
  IN EFI_LBA                 Lba,
  IN UINTN                   BufferSize,
  IN CONST VOID              *Buffer
  )
{
  CRYPT_DEV                *Dev  = CRYPT_DEV_FROM_CRYPT (This);
  UINT64                   Count = BufferSize / PS4_XTS_SECTOR;
  CONST UINT8              *In   = Buffer;
  PS4_DISK_GUARD_PROTOCOL  *Guard;
  EFI_STATUS               Status;
  UINTN                    Run;
  UINTN                    Index;

  if ((Buffer == NULL) || ((BufferSize % PS4_XTS_SECTOR) != 0)) {
    return (Buffer == NULL) ? EFI_INVALID_PARAMETER : EFI_BAD_BUFFER_SIZE;
  }

  if ((Lba > Dev->Media.LastBlock) || (Count > Dev->Media.LastBlock - Lba + 1)) {
    return EFI_INVALID_PARAMETER;
  }

  while (Count > 0) {
    Run = (UINTN)MIN (Count, (UINT64)BOUNCE_SECTORS);
    CopyMem (Dev->Bounce, In, Run * PS4_XTS_SECTOR);
    for (Index = 0; Index < Run; Index++) {
      Ps4XtsSector (&mXts, Dev->IvOffset + Lba + Index, Dev->Bounce + Index * PS4_XTS_SECTOR, TRUE);
    }

    // Ps4SataDxe refuses writes to the internal drive; this one is ours.
    if (EFI_ERROR (gBS->LocateProtocol (&mGuardGuid, NULL, (VOID **)&Guard))) {
      Guard = NULL;
    }

    if (Guard != NULL) {
      Guard->Allow (Guard, TRUE);
    }

    Status = Dev->ParentBlockIo->WriteBlocks (
                                   Dev->ParentBlockIo,
                                   Dev->ParentBlockIo->Media->MediaId,
                                   Lba,
                                   Run * PS4_XTS_SECTOR,
                                   Dev->Bounce
                                   );
    if (Guard != NULL) {
      Guard->Allow (Guard, FALSE);
    }

    if (EFI_ERROR (Status)) {
      return Status;
    }

    Lba   += Run;
    Count -= Run;
    In    += Run * PS4_XTS_SECTOR;
  }

  return EFI_SUCCESS;
}

//
// Driver binding
//

/** TRUE when the handle is the PS4 user partition. **/
STATIC
BOOLEAN
IsUserPartition (
  IN EFI_DRIVER_BINDING_PROTOCOL  *This,
  IN EFI_HANDLE                   Controller
  )
{
  EFI_PARTITION_INFO_PROTOCOL  *Part;
  EFI_STATUS                   Status;

  Status = gBS->OpenProtocol (
                  Controller,
                  &gEfiPartitionInfoProtocolGuid,
                  (VOID **)&Part,
                  This->DriverBindingHandle,
                  Controller,
                  EFI_OPEN_PROTOCOL_GET_PROTOCOL
                  );
  return !EFI_ERROR (Status) && (Part->Type == PARTITION_TYPE_GPT) &&
         CompareGuid (&Part->Info.Gpt.PartitionTypeGUID, &mUserPartitionType);
}

STATIC
EFI_STATUS
EFIAPI
CryptSupported (
  IN EFI_DRIVER_BINDING_PROTOCOL  *This,
  IN EFI_HANDLE                   Controller,
  IN EFI_DEVICE_PATH_PROTOCOL     *RemainingDevicePath
  )
{
  EFI_STATUS            Status;
  EFI_DISK_IO_PROTOCOL  *DiskIo;

  if (!IsUserPartition (This, Controller)) {
    return EFI_UNSUPPORTED;
  }

  // Disk I/O is the token that says who layers on this partition
  Status = gBS->OpenProtocol (
                  Controller,
                  &gEfiDiskIoProtocolGuid,
                  (VOID **)&DiskIo,
                  This->DriverBindingHandle,
                  Controller,
                  EFI_OPEN_PROTOCOL_BY_DRIVER
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  gBS->CloseProtocol (Controller, &gEfiDiskIoProtocolGuid, This->DriverBindingHandle, Controller);
  return EFI_SUCCESS;
}

/** Partition number from the last HD() node of the device path, 0 if none. **/
STATIC
UINT32
PartitionNumber (
  IN EFI_DEVICE_PATH_PROTOCOL  *Path
  )
{
  UINT32  Number = 0;

  for ( ; !IsDevicePathEnd (Path); Path = NextDevicePathNode (Path)) {
    if ((DevicePathType (Path) == MEDIA_DEVICE_PATH) && (DevicePathSubType (Path) == MEDIA_HARDDRIVE_DP)) {
      Number = ((HARDDRIVE_DEVICE_PATH *)Path)->PartitionNumber;
    }
  }

  return Number;
}

/** First sector of the partition on the drive, from the last HD() node. **/
STATIC
UINT64
PartitionStart (
  IN EFI_DEVICE_PATH_PROTOCOL  *Path
  )
{
  UINT64  Start = 0;

  for ( ; !IsDevicePathEnd (Path); Path = NextDevicePathNode (Path)) {
    if ((DevicePathType (Path) == MEDIA_DEVICE_PATH) && (DevicePathSubType (Path) == MEDIA_HARDDRIVE_DP)) {
      Start = ((HARDDRIVE_DEVICE_PATH *)Path)->PartitionStart;
    }
  }

  return Start;
}

/**
  Find the IV offset under which the UFS2 superblock decrypts to its magic.
  Only reads.
**/
STATIC
EFI_STATUS
FindIvOffset (
  IN  EFI_BLOCK_IO_PROTOCOL  *BlockIo,
  IN  UINT32                 Number,
  OUT UINT64                 *IvOffset
  )
{
  UINT64      Try[2];
  UINT8       *Raw;
  UINT8       *Plain;
  UINTN       Index;
  EFI_STATUS  Status;
  EFI_LBA     Lba    = (UFS2_SBLOCK_OFFSET + UFS2_MAGIC_OFFSET) / PS4_XTS_SECTOR;
  UINTN       Within = (UFS2_SBLOCK_OFFSET + UFS2_MAGIC_OFFSET) % PS4_XTS_SECTOR;

  if (BlockIo->Media->BlockSize != PS4_XTS_SECTOR) {
    return EFI_UNSUPPORTED;
  }

  Raw = AllocatePages (1);
  if (Raw == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Plain  = Raw + PS4_XTS_SECTOR;
  Status = BlockIo->ReadBlocks (BlockIo, BlockIo->Media->MediaId, Lba, PS4_XTS_SECTOR, Raw);
  if (!EFI_ERROR (Status)) {
    Try[0] = LShiftU64 ((Number > 0) ? Number - 1 : 0, 32);   // Belize / Baikal
    Try[1] = 0;                                               // Aeolia
    Status = EFI_NOT_FOUND;
    for (Index = 0; Index < 2; Index++) {
      CopyMem (Plain, Raw, PS4_XTS_SECTOR);
      Ps4XtsSector (&mXts, Try[Index] + Lba, Plain, FALSE);
      if (ReadUnaligned32 ((UINT32 *)(Plain + Within)) == UFS2_MAGIC) {
        *IvOffset = Try[Index];
        Status    = EFI_SUCCESS;
        break;
      }
    }
  }

  ZeroMem (Raw, EFI_PAGE_SIZE);
  FreePages (Raw, 1);
  return Status;
}

STATIC
EFI_STATUS
EFIAPI
CryptStart (
  IN EFI_DRIVER_BINDING_PROTOCOL  *This,
  IN EFI_HANDLE                   Controller,
  IN EFI_DEVICE_PATH_PROTOCOL     *RemainingDevicePath
  )
{
  EFI_STATUS                Status;
  EFI_DISK_IO_PROTOCOL      *DiskIo;
  EFI_BLOCK_IO_PROTOCOL     *BlockIo;
  EFI_DEVICE_PATH_PROTOCOL  *ParentPath;
  CRYPT_DEV                 *Dev;
  UINT64                    IvOffset;

  Status = gBS->OpenProtocol (
                  Controller,
                  &gEfiDiskIoProtocolGuid,
                  (VOID **)&DiskIo,
                  This->DriverBindingHandle,
                  Controller,
                  EFI_OPEN_PROTOCOL_BY_DRIVER
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Dev    = NULL;
  Status = gBS->OpenProtocol (
                  Controller,
                  &gEfiBlockIoProtocolGuid,
                  (VOID **)&BlockIo,
                  This->DriverBindingHandle,
                  Controller,
                  EFI_OPEN_PROTOCOL_GET_PROTOCOL
                  );
  if (!EFI_ERROR (Status)) {
    Status = gBS->OpenProtocol (
                    Controller,
                    &gEfiDevicePathProtocolGuid,
                    (VOID **)&ParentPath,
                    This->DriverBindingHandle,
                    Controller,
                    EFI_OPEN_PROTOCOL_GET_PROTOCOL
                    );
  }

  if (!EFI_ERROR (Status)) {
    Status = FindIvOffset (BlockIo, PartitionNumber (ParentPath), &IvOffset);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "PS4HDD: user partition does not decrypt to UFS2 with this key: %r\n", Status));
    }
  }

  if (!EFI_ERROR (Status)) {
    Dev = AllocateZeroPool (sizeof (*Dev));
    if (Dev == NULL) {
      Status = EFI_OUT_OF_RESOURCES;
    }
  }

  if (!EFI_ERROR (Status)) {
    Dev->Signature     = CRYPT_DEV_SIGNATURE;
    Dev->ParentBlockIo = BlockIo;
    Dev->IvOffset      = IvOffset;

    Dev->Media.MediaId          = BlockIo->Media->MediaId;
    Dev->Media.MediaPresent     = TRUE;
    Dev->Media.LogicalPartition = TRUE;
    Dev->Media.ReadOnly         = TRUE;
    Dev->Media.BlockSize        = PS4_XTS_SECTOR;
    Dev->Media.IoAlign          = BlockIo->Media->IoAlign;
    Dev->Media.LastBlock        = BlockIo->Media->LastBlock;

    Dev->BlockIo.Revision    = EFI_BLOCK_IO_PROTOCOL_REVISION;
    Dev->BlockIo.Media       = &Dev->Media;
    Dev->BlockIo.Reset       = CryptReset;
    Dev->BlockIo.ReadBlocks  = CryptReadBlocks;
    Dev->BlockIo.WriteBlocks = CryptWriteBlocks;
    Dev->BlockIo.FlushBlocks = CryptFlushBlocks;

    Dev->Crypt.WriteSectors      = CryptWriteSectors;
    Dev->Crypt.PartitionStartLba = PartitionStart (ParentPath);
    Dev->Crypt.IvOffset          = IvOffset;
    Dev->Bounce             = AllocatePages (BOUNCE_PAGES);
    Dev->DevicePath         = AppendDevicePathNode (ParentPath, (EFI_DEVICE_PATH_PROTOCOL *)&mCryptNode);
    if ((Dev->DevicePath == NULL) || (Dev->Bounce == NULL)) {
      Status = EFI_OUT_OF_RESOURCES;
    }
  }

  if (!EFI_ERROR (Status)) {
    Status = gBS->InstallMultipleProtocolInterfaces (
                    &Dev->Handle,
                    &gEfiDevicePathProtocolGuid,
                    Dev->DevicePath,
                    &gEfiBlockIoProtocolGuid,
                    &Dev->BlockIo,
                    &mCryptProtocolGuid,
                    &Dev->Crypt,
                    NULL
                    );
  }

  if (!EFI_ERROR (Status)) {
    // the child depends on the partition: record it for DisconnectController
    Status = gBS->OpenProtocol (
                    Controller,
                    &gEfiDiskIoProtocolGuid,
                    (VOID **)&DiskIo,
                    This->DriverBindingHandle,
                    Dev->Handle,
                    EFI_OPEN_PROTOCOL_BY_CHILD_CONTROLLER
                    );
    if (EFI_ERROR (Status)) {
      gBS->UninstallMultipleProtocolInterfaces (
             Dev->Handle,
             &gEfiDevicePathProtocolGuid,
             Dev->DevicePath,
             &gEfiBlockIoProtocolGuid,
             &Dev->BlockIo,
             &mCryptProtocolGuid,
             &Dev->Crypt,
             NULL
             );
    }
  }

  if (EFI_ERROR (Status)) {
    if (Dev != NULL) {
      if (Dev->DevicePath != NULL) {
        FreePool (Dev->DevicePath);
      }

      if (Dev->Bounce != NULL) {
        FreePages (Dev->Bounce, BOUNCE_PAGES);
      }

      FreePool (Dev);
    }

    gBS->CloseProtocol (Controller, &gEfiDiskIoProtocolGuid, This->DriverBindingHandle, Controller);
    return Status;
  }

  DEBUG ((
    DEBUG_INFO,
    "PS4HDD: user partition unlocked, UFS2 magic found (iv offset %lx, %ld sectors, read-only)\n",
    Dev->IvOffset,
    Dev->Media.LastBlock + 1
    ));
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
CryptStop (
  IN EFI_DRIVER_BINDING_PROTOCOL  *This,
  IN EFI_HANDLE                   Controller,
  IN UINTN                        NumberOfChildren,
  IN EFI_HANDLE                   *ChildHandleBuffer
  )
{
  EFI_STATUS             Status;
  EFI_BLOCK_IO_PROTOCOL  *BlockIo;
  EFI_DISK_IO_PROTOCOL   *DiskIo;
  CRYPT_DEV              *Dev;
  UINTN                  Index;
  BOOLEAN                AllStopped = TRUE;

  if (NumberOfChildren == 0) {
    gBS->CloseProtocol (Controller, &gEfiDiskIoProtocolGuid, This->DriverBindingHandle, Controller);
    return EFI_SUCCESS;
  }

  for (Index = 0; Index < NumberOfChildren; Index++) {
    Status = gBS->OpenProtocol (
                    ChildHandleBuffer[Index],
                    &gEfiBlockIoProtocolGuid,
                    (VOID **)&BlockIo,
                    This->DriverBindingHandle,
                    Controller,
                    EFI_OPEN_PROTOCOL_GET_PROTOCOL
                    );
    if (EFI_ERROR (Status)) {
      AllStopped = FALSE;
      continue;
    }

    Dev = CRYPT_DEV_FROM_BLOCK_IO (BlockIo);
    gBS->CloseProtocol (Controller, &gEfiDiskIoProtocolGuid, This->DriverBindingHandle, ChildHandleBuffer[Index]);
    Status = gBS->UninstallMultipleProtocolInterfaces (
                    ChildHandleBuffer[Index],
                    &gEfiDevicePathProtocolGuid,
                    Dev->DevicePath,
                    &gEfiBlockIoProtocolGuid,
                    &Dev->BlockIo,
                    &mCryptProtocolGuid,
                    &Dev->Crypt,
                    NULL
                    );
    if (EFI_ERROR (Status)) {
      gBS->OpenProtocol (
             Controller,
             &gEfiDiskIoProtocolGuid,
             (VOID **)&DiskIo,
             This->DriverBindingHandle,
             ChildHandleBuffer[Index],
             EFI_OPEN_PROTOCOL_BY_CHILD_CONTROLLER
             );
      AllStopped = FALSE;
      continue;
    }

    FreePool (Dev->DevicePath);
    ZeroMem (Dev->Bounce, EFI_PAGES_TO_SIZE (BOUNCE_PAGES));
    FreePages (Dev->Bounce, BOUNCE_PAGES);
    FreePool (Dev);
  }

  return AllStopped ? EFI_SUCCESS : EFI_DEVICE_ERROR;
}

STATIC EFI_DRIVER_BINDING_PROTOCOL  mCryptDriverBinding = {
  CryptSupported,
  CryptStart,
  CryptStop,
  0x10,
  NULL,
  NULL
};

/** IEEE 1619 XTS-AES-128 vector 1: zero keys, sector 0, 32 zero bytes. **/
STATIC
BOOLEAN
XtsSelfTest (
  VOID
  )
{
  STATIC CONST UINT8  Expect[32] = {
    0x91, 0x7c, 0xf6, 0x9e, 0xbd, 0x68, 0xb2, 0xec, 0x9b, 0x9f, 0xe9, 0xa3, 0xea, 0xdd, 0xa6, 0x92,
    0xcd, 0x43, 0xd2, 0xf5, 0x95, 0x98, 0xed, 0x85, 0x8c, 0x02, 0xc2, 0x65, 0x2f, 0xbf, 0x92, 0x2e
  };
  PS4_XTS_CTX  *Ctx;
  UINT8        *Data;
  BOOLEAN      Ok;

  Ctx  = AllocateZeroPool (sizeof (*Ctx));
  Data = AllocateZeroPool (2 * PS4_XTS_SECTOR);
  if ((Ctx == NULL) || (Data == NULL)) {
    return FALSE;
  }

  Ps4XtsSetKey (Ctx, Data + PS4_XTS_SECTOR);                 // 32 zero bytes
  Ps4XtsSector (Ctx, 0, Data, TRUE);
  Ok = CompareMem (Data, Expect, sizeof (Expect)) == 0;
  Ps4XtsSector (Ctx, 0, Data, FALSE);
  Ok = Ok && IsZeroBuffer (Data, PS4_XTS_SECTOR);
  FreePool (Ctx);
  FreePool (Data);
  return Ok;
}

EFI_STATUS
EFIAPI
Ps4HddCryptDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_GUID  KeyGuid = PS4_HDD_KEY_HOB_GUID;
  VOID      *Hob;
  UINT32    Ecx;

  Hob = GetFirstGuidHob (&KeyGuid);
  if ((Hob == NULL) || (GET_GUID_HOB_DATA_SIZE (Hob) < sizeof (PS4_HDD_KEY_HOB))) {
    DEBUG ((DEBUG_INFO, "PS4HDD: no drive key from the loader, the internal drive stays locked\n"));
    return EFI_UNSUPPORTED;
  }

  AsmCpuid (1, NULL, NULL, &Ecx, NULL);
  if ((Ecx & BIT25) == 0) {
    DEBUG ((DEBUG_ERROR, "PS4HDD: no AES-NI\n"));
    return EFI_UNSUPPORTED;
  }

  if (!XtsSelfTest ()) {
    DEBUG ((DEBUG_ERROR, "PS4HDD: XTS self test failed\n"));
    return EFI_DEVICE_ERROR;
  }

  Ps4XtsSetKey (&mXts, ((PS4_HDD_KEY_HOB *)GET_GUID_HOB_DATA (Hob))->Key);
  return EfiLibInstallDriverBinding (ImageHandle, SystemTable, &mCryptDriverBinding, ImageHandle);
}
