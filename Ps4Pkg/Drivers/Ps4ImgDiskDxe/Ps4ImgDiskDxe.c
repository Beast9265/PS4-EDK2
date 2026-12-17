/** @file
  PS4 internal drive: the .img files of 42EDK II as disks.

  Binds to the decrypted view of the user partition (Ps4HddCryptDxe), reads
  its UFS2 filesystem - read-only - and looks for the .img files in data/4edk2/img, the
  images 42EDK II creates under /data/4edk2/img (Orbis' /data is the
  directory "data" of the user partition).  For each image it maps the
  file's blocks to partition sectors and produces a child handle with a Block
  I/O over that map, the way PS4 Linux uses its "blockmap" tool and a
  device-mapper table: the image is reached without going through the
  filesystem, and the filesystem's own blocks are never touched.

  An image must have every block allocated (42EDK II writes them all);
  a file with holes is skipped.

  Writes go to the mapped sectors through PS4_HDD_CRYPT_PROTOCOL.  An image
  is only made writable when its whole map lies in the data areas of the
  cylinder groups (never over a superblock copy, a group header or inodes),
  no two extents overlap, and a write/read-back of one sector works.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>
#include <Protocol/Ps4HddCrypt.h>
#include <Protocol/Ps4ImgDisk.h>
#include "Ufs2.h"

// last device path node of Ps4HddCryptDxe's decrypted view
#define PS4_HDD_CRYPT_NODE_GUID \
  { 0x71d3b0c6, 0x52e8, 0x4a9f, { 0xb3, 0x14, 0x0c, 0x6e, 0x95, 0xa2, 0x7d, 0x18 } }

#define SECTOR          512
#define MAX_IMAGES      16
#define IMG_SIGNATURE   SIGNATURE_32 ('P', '4', 'I', 'M')

typedef PS4_IMG_EXTENT IMG_EXTENT;

typedef struct {
  UINT32                      Signature;
  EFI_HANDLE                  Handle;
  EFI_BLOCK_IO_PROTOCOL       BlockIo;
  EFI_GUID                    *BlockIoGuid;     // standard, or private for ps4tpm.nv and ps4setup.nv
  EFI_BLOCK_IO_MEDIA          Media;
  EFI_BLOCK_IO_PROTOCOL       *Parent;
  PS4_HDD_CRYPT_PROTOCOL      *Crypt;           // NULL: no way to write
  PS4_IMG_DISK_PROTOCOL       Info;             // for the hypervisor
  EFI_DEVICE_PATH_PROTOCOL    *DevicePath;
  IMG_EXTENT                  *Extents;
  UINTN                       ExtentCount;
  CHAR8                       Name[64];
} IMG_DISK;

#define IMG_FROM_BLOCK_IO(a)  CR (a, IMG_DISK, BlockIo, IMG_SIGNATURE)

STATIC EFI_GUID  mPrivateBlockIoGuid = PS4_IMG_PRIVATE_BLOCK_IO_GUID;
STATIC EFI_GUID  mCryptNodeGuid     = PS4_HDD_CRYPT_NODE_GUID;
STATIC EFI_GUID  mCryptProtocolGuid = PS4_HDD_CRYPT_PROTOCOL_GUID;
STATIC EFI_GUID  mImgDiskGuid       = PS4_IMG_DISK_PROTOCOL_GUID;

//
// Block I/O of an image
//

/** Extent that holds image sector Lba (the map covers the whole image). **/
STATIC
IMG_EXTENT *
FindExtent (
  IN IMG_DISK  *Img,
  IN UINT64    Lba
  )
{
  UINTN  Lo = 0;
  UINTN  Hi = Img->ExtentCount;

  while (Hi - Lo > 1) {
    UINTN  Mid = Lo + (Hi - Lo) / 2;

    if (Img->Extents[Mid].Start <= Lba) {
      Lo = Mid;
    } else {
      Hi = Mid;
    }
  }

  return &Img->Extents[Lo];
}

STATIC
EFI_STATUS
EFIAPI
ImgReset (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN BOOLEAN                ExtendedVerification
  )
{
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
ImgReadBlocks (
  IN  EFI_BLOCK_IO_PROTOCOL  *This,
  IN  UINT32                 MediaId,
  IN  EFI_LBA                Lba,
  IN  UINTN                  BufferSize,
  OUT VOID                   *Buffer
  )
{
  IMG_DISK    *Img  = IMG_FROM_BLOCK_IO (This);
  UINT64      Count = BufferSize / SECTOR;
  UINT8       *Out  = Buffer;
  EFI_STATUS  Status;

  if (MediaId != Img->Media.MediaId) {
    return EFI_MEDIA_CHANGED;
  }

  if ((Buffer == NULL) || ((BufferSize % SECTOR) != 0)) {
    return (Buffer == NULL) ? EFI_INVALID_PARAMETER : EFI_BAD_BUFFER_SIZE;
  }

  if ((Lba > Img->Media.LastBlock) || (Count > Img->Media.LastBlock - Lba + 1)) {
    return EFI_INVALID_PARAMETER;
  }

  while (Count > 0) {
    IMG_EXTENT  *Ext = FindExtent (Img, Lba);
    UINT64      Off  = Lba - Ext->Start;
    UINT64      Run;

    if ((Lba < Ext->Start) || (Off >= Ext->Count)) {
      return EFI_DEVICE_ERROR;          // the map does not cover this sector: never guess
    }

    Run = MIN (Count, Ext->Count - Off);

    Status = Img->Parent->ReadBlocks (
                            Img->Parent,
                            Img->Parent->Media->MediaId,
                            Ext->Sector + Off,
                            (UINTN)Run * SECTOR,
                            Out
                            );
    if (EFI_ERROR (Status)) {
      return Status;
    }

    Lba   += Run;
    Count -= Run;
    Out   += (UINTN)Run * SECTOR;
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
ImgWriteBlocks (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN UINT32                 MediaId,
  IN EFI_LBA                Lba,
  IN UINTN                  BufferSize,
  IN VOID                   *Buffer
  )
{
  IMG_DISK     *Img  = IMG_FROM_BLOCK_IO (This);
  UINT64       Count = BufferSize / SECTOR;
  CONST UINT8  *In   = Buffer;
  EFI_STATUS   Status;

  if (MediaId != Img->Media.MediaId) {
    return EFI_MEDIA_CHANGED;
  }

  if (Img->Media.ReadOnly || (Img->Crypt == NULL)) {
    return EFI_WRITE_PROTECTED;
  }

  if ((Buffer == NULL) || ((BufferSize % SECTOR) != 0)) {
    return (Buffer == NULL) ? EFI_INVALID_PARAMETER : EFI_BAD_BUFFER_SIZE;
  }

  if ((Lba > Img->Media.LastBlock) || (Count > Img->Media.LastBlock - Lba + 1)) {
    return EFI_INVALID_PARAMETER;
  }

  // Every sector written is taken from the image's own map, run by run:
  // nothing outside the file's blocks can be reached from here.
  while (Count > 0) {
    IMG_EXTENT  *Ext = FindExtent (Img, Lba);
    UINT64      Off  = Lba - Ext->Start;
    UINT64      Run;

    if ((Lba < Ext->Start) || (Off >= Ext->Count)) {
      return EFI_DEVICE_ERROR;          // the map does not cover this sector: never guess
    }

    Run = MIN (Count, Ext->Count - Off);

    Status = Img->Crypt->WriteSectors (Img->Crypt, Ext->Sector + Off, (UINTN)Run * SECTOR, In);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    Lba   += Run;
    Count -= Run;
    In    += (UINTN)Run * SECTOR;
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
ImgFlushBlocks (
  IN EFI_BLOCK_IO_PROTOCOL  *This
  )
{
  IMG_DISK  *Img = IMG_FROM_BLOCK_IO (This);

  return Img->Parent->FlushBlocks (Img->Parent);
}

//
// Finding and mapping the images
//

STATIC
EFI_STATUS
FsRead (
  IN  VOID    *Context,
  IN  UINT64  Sector,
  IN  UINTN   Sectors,
  OUT VOID    *Buffer
  )
{
  EFI_BLOCK_IO_PROTOCOL  *BlockIo = Context;

  return BlockIo->ReadBlocks (BlockIo, BlockIo->Media->MediaId, Sector, Sectors * SECTOR, Buffer);
}

typedef struct {
  UINTN     Count;
  UINT32    Ino[MAX_IMAGES];
  CHAR8     Name[MAX_IMAGES][64];
  BOOLEAN   Log;
} IMG_LIST;

/** Directory walk: collect the regular files named *.img. **/
STATIC
BOOLEAN
ListEntry (
  IN VOID         *Context,
  IN UINT32       Ino,
  IN UINT8        Type,
  IN CONST CHAR8  *Name,
  IN UINTN        NameLen
  )
{
  IMG_LIST  *List = Context;
  CHAR8     Text[64];

  CopyMem (Text, Name, MIN (NameLen, sizeof (Text) - 1));
  Text[MIN (NameLen, sizeof (Text) - 1)] = 0;
  if (List->Log) {
    DEBUG ((DEBUG_INFO, "PS4IMG:   %a%a\n", Text, (Type == UFS2_DT_DIR) ? "/" : ""));
  }

  if ((Type == UFS2_DT_REG) && (NameLen > 4) && (NameLen < sizeof (Text)) &&
      (CompareMem (Name + NameLen - 4, ".img", 4) == 0) && (List->Count < MAX_IMAGES))
  {
    List->Ino[List->Count] = Ino;
    CopyMem (List->Name[List->Count], Text, sizeof (Text));
    List->Count++;
  }

  return FALSE;
}

/**
  Map every block of the image to its sectors in the partition, merging
  neighbours into extents.  Fails on a hole or on anything outside the
  partition.
**/
STATIC
EFI_STATUS
MapImage (
  IN  UFS2_FS            *Fs,
  IN  CONST UFS2_INODE   *Inode,
  IN  UINT64             PartitionSectors,
  OUT IMG_EXTENT         **Extents,
  OUT UINTN              *ExtentCount
  )
{
  UINT32      Spb    = Fs->Bsize / SECTOR;                  // sectors per block
  UINT64      Blocks = DivU64x32 (Inode->Size, Fs->Bsize);
  UINT64      Lbn;
  UINT64      Addr;
  UINT64      Sector;
  UINT32      InGroup;
  UINT64      Group;
  IMG_EXTENT  *Map   = NULL;
  UINTN       Used   = 0;
  UINTN       Room   = 0;
  EFI_STATUS  Status = EFI_SUCCESS;

  for (Lbn = 0; Lbn < Blocks; Lbn++) {
    Status = Ufs2Bmap (Fs, Inode, Lbn, &Addr);
    if (EFI_ERROR (Status)) {
      break;
    }

    if (Addr == 0) {
      DEBUG ((DEBUG_ERROR, "PS4IMG:   block %ld is a hole\n", Lbn));
      Status = EFI_VOLUME_CORRUPTED;
      break;
    }

    Sector = MultU64x32 (Addr, Fs->Fsize / SECTOR);
    if ((Sector >= PartitionSectors) || (Spb > PartitionSectors - Sector)) {
      Status = EFI_VOLUME_CORRUPTED;
      break;
    }

    // A file's block lies in a data area of one cylinder group.  FFS has
    // two per group: the main one past the group's superblock copy, header
    // and inodes (from fs_dblkno), and - in every group but the first, whose
    // start holds the boot area and the primary superblock - the few
    // fragments in front of the superblock copy (below fs_sblkno).
    Group = DivU64x32Remainder (Addr, Fs->Fpg, &InGroup);
    if ((Group >= Fs->Ncg) ||
        !(((InGroup >= Fs->Dblkno) && (InGroup + Fs->Frag <= Fs->Fpg)) ||
          ((Group > 0) && (InGroup + Fs->Frag <= Fs->Sblkno))))
    {
      DEBUG ((DEBUG_ERROR, "PS4IMG:   block %ld at fragment %lx is not in a data area\n", Lbn, Addr));
      Status = EFI_VOLUME_CORRUPTED;
      break;
    }

    if ((Used > 0) && (Map[Used - 1].Sector + Map[Used - 1].Count == Sector)) {
      Map[Used - 1].Count += Spb;
      continue;
    }

    if (Used == Room) {
      IMG_EXTENT  *More = ReallocatePool (Room * sizeof (*Map), (Room + 1024) * sizeof (*Map), Map);

      if (More == NULL) {
        Status = EFI_OUT_OF_RESOURCES;
        break;
      }

      Map   = More;
      Room += 1024;
    }

    Map[Used].Start  = MultU64x32 (Lbn, Spb);
    Map[Used].Sector = Sector;
    Map[Used].Count  = Spb;
    Used++;
  }

  if (EFI_ERROR (Status) || (Used == 0)) {
    if (Map != NULL) {
      FreePool (Map);
    }

    return EFI_ERROR (Status) ? Status : EFI_NOT_FOUND;
  }

  *Extents     = Map;
  *ExtentCount = Used;
  return EFI_SUCCESS;
}

/**
  TRUE when no sector of the partition appears twice in the map.  The map is
  ordered by position in the image, not on the disk, so compare all pairs of
  a copy sorted by disk position.
**/
STATIC
BOOLEAN
ExtentsDisjoint (
  IN IMG_DISK  *Img
  )
{
  IMG_EXTENT  *Sorted;
  IMG_EXTENT  Tmp;
  UINTN       Gap;
  UINTN       I;
  UINTN       J;
  BOOLEAN     Ok = TRUE;

  Sorted = AllocateCopyPool (Img->ExtentCount * sizeof (*Sorted), Img->Extents);
  if (Sorted == NULL) {
    return FALSE;
  }

  for (Gap = Img->ExtentCount / 2; Gap > 0; Gap /= 2) {            // Shell sort
    for (I = Gap; I < Img->ExtentCount; I++) {
      Tmp = Sorted[I];
      for (J = I; (J >= Gap) && (Sorted[J - Gap].Sector > Tmp.Sector); J -= Gap) {
        Sorted[J] = Sorted[J - Gap];
      }

      Sorted[J] = Tmp;
    }
  }

  for (I = 1; I < Img->ExtentCount; I++) {
    if (Sorted[I - 1].Sector + Sorted[I - 1].Count > Sorted[I].Sector) {
      Ok = FALSE;
      break;
    }
  }

  FreePool (Sorted);
  return Ok;
}

/**
  Write one sector of the image and read it back, then put the old content
  back and check that too.  Uses the last sector of the image.
**/
STATIC
BOOLEAN
WriteReadBack (
  IN IMG_DISK  *Img
  )
{
  UINT8    *Buf = AllocatePool (3 * SECTOR);
  UINT8    *Old;
  UINT8    *New;
  UINT8    *Got;
  EFI_LBA  Lba  = Img->Media.LastBlock;
  UINTN    Index;
  BOOLEAN  Ok;

  if (Buf == NULL) {
    return FALSE;
  }

  Old = Buf;
  New = Buf + SECTOR;
  Got = Buf + 2 * SECTOR;
  Ok  = !EFI_ERROR (ImgReadBlocks (&Img->BlockIo, Img->Media.MediaId, Lba, SECTOR, Old));
  for (Index = 0; Index < SECTOR; Index++) {
    New[Index] = (UINT8)(Old[Index] ^ (0xA5 + Index * 7));         // differs from Old in every byte
  }

  Ok = Ok && !EFI_ERROR (ImgWriteBlocks (&Img->BlockIo, Img->Media.MediaId, Lba, SECTOR, New));
  Ok = Ok && !EFI_ERROR (ImgReadBlocks (&Img->BlockIo, Img->Media.MediaId, Lba, SECTOR, Got)) &&
       (CompareMem (Got, New, SECTOR) == 0);

  // whatever happened above, the sector gets its content back
  if (EFI_ERROR (ImgWriteBlocks (&Img->BlockIo, Img->Media.MediaId, Lba, SECTOR, Old)) ||
      EFI_ERROR (ImgReadBlocks (&Img->BlockIo, Img->Media.MediaId, Lba, SECTOR, Got)) ||
      (CompareMem (Got, Old, SECTOR) != 0))
  {
    Ok = FALSE;
  }

  ImgFlushBlocks (&Img->BlockIo);
  FreePool (Buf);
  return Ok;
}

/** Bring-up check: how many of 64 sectors spread over the image are all zero. **/
STATIC
UINTN
CountZeroSamples (
  IN IMG_DISK  *Img
  )
{
  UINT8   *Buf = AllocatePool (SECTOR);
  UINT64  Step = DivU64x32 (Img->Media.LastBlock + 1, 64);
  UINTN   Zero = 0;
  UINTN   Index;

  if (Buf == NULL) {
    return 0;
  }

  for (Index = 0; Index < 64; Index++) {
    EFI_LBA     Lba    = MultU64x32 (Step, (UINT32)Index) + Index;
    EFI_STATUS  Status = ImgReadBlocks (&Img->BlockIo, Img->Media.MediaId, Lba, SECTOR, Buf);

    if (!EFI_ERROR (Status) && IsZeroBuffer (Buf, SECTOR)) {
      Zero++;
    } else {
      DEBUG ((
        DEBUG_INFO,
        "PS4IMG:   sample at sector %lx: %r, starts %016lx %016lx, ends %016lx\n",
        Lba,
        Status,
        SwapBytes64 (ReadUnaligned64 ((UINT64 *)Buf)),
        SwapBytes64 (ReadUnaligned64 ((UINT64 *)(Buf + 8))),
        SwapBytes64 (ReadUnaligned64 ((UINT64 *)(Buf + SECTOR - 8)))
        ));
      if (Lba == 0) {
        // disk signature (0x1B8) and the MBR partition table (0x1BE..0x1FD)
        DEBUG ((
          DEBUG_INFO,
          "PS4IMG:   MBR 1b0: %016lx %016lx %016lx %016lx %016lx\n",
          SwapBytes64 (ReadUnaligned64 ((UINT64 *)(Buf + 0x1B0))),
          SwapBytes64 (ReadUnaligned64 ((UINT64 *)(Buf + 0x1B8))),
          SwapBytes64 (ReadUnaligned64 ((UINT64 *)(Buf + 0x1C0))),
          SwapBytes64 (ReadUnaligned64 ((UINT64 *)(Buf + 0x1C8))),
          SwapBytes64 (ReadUnaligned64 ((UINT64 *)(Buf + 0x1D0)))
          ));
      }
    }
  }

  FreePool (Buf);
  return Zero;
}

STATIC
VOID
FreeImage (
  IN IMG_DISK  *Img
  )
{
  if (Img->Extents != NULL) {
    FreePool (Img->Extents);
  }

  if (Img->DevicePath != NULL) {
    FreePool (Img->DevicePath);
  }

  FreePool (Img);
}

/** One image: map it and put a disk handle up for it. **/
STATIC
EFI_STATUS
PublishImage (
  IN EFI_DRIVER_BINDING_PROTOCOL  *This,
  IN EFI_HANDLE                   Controller,
  IN EFI_BLOCK_IO_PROTOCOL        *Parent,
  IN EFI_DEVICE_PATH_PROTOCOL     *ParentPath,
  IN UFS2_FS                      *Fs,
  IN PS4_HDD_CRYPT_PROTOCOL       *Crypt,
  IN UINT32                       Ino,
  IN CONST CHAR8                  *Name,
  IN UINT32                       Index
  )
{
  EFI_STATUS               Status;
  UFS2_INODE               Inode;
  IMG_DISK                 *Img;
  CONTROLLER_DEVICE_PATH   Node;
  EFI_BLOCK_IO_PROTOCOL    *BlockIo;
  CONST CHAR8              *Why;

  Status = Ufs2ReadInode (Fs, Ino, &Inode);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (((Inode.Mode & 0xF000) != 0x8000) || (Inode.Size == 0) || ((Inode.Size % Fs->Bsize) != 0)) {
    DEBUG ((DEBUG_ERROR, "PS4IMG: %a: mode %x size %ld is not usable as a disk\n", Name, Inode.Mode, Inode.Size));
    return EFI_UNSUPPORTED;
  }

  Img = AllocateZeroPool (sizeof (*Img));
  if (Img == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Img->Signature = IMG_SIGNATURE;
  Img->Parent    = Parent;
  AsciiStrCpyS (Img->Name, sizeof (Img->Name), Name);

  Status = MapImage (Fs, &Inode, Parent->Media->LastBlock + 1, &Img->Extents, &Img->ExtentCount);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "PS4IMG: %a: cannot be mapped: %r\n", Name, Status));
    FreeImage (Img);
    return Status;
  }

  Img->Media.MediaId      = 1;
  Img->Media.MediaPresent = TRUE;
  Img->Media.BlockSize    = SECTOR;
  Img->Media.LastBlock    = DivU64x32 (Inode.Size, SECTOR) - 1;

  Img->BlockIo.Revision    = EFI_BLOCK_IO_PROTOCOL_REVISION;
  Img->BlockIo.Media       = &Img->Media;
  Img->BlockIo.Reset       = ImgReset;
  Img->BlockIo.ReadBlocks  = ImgReadBlocks;
  Img->BlockIo.WriteBlocks = ImgWriteBlocks;
  Img->BlockIo.FlushBlocks = ImgFlushBlocks;

  // Writable only when the map is sound and a write really comes back.
  // (ImgWriteBlocks refuses while ReadOnly is set, so the test runs with it
  // cleared and the result decides.)
  Img->Crypt = Crypt;
  if ((Crypt == NULL) || !ExtentsDisjoint (Img)) {
    Img->Media.ReadOnly = TRUE;
    Why                 = (Crypt == NULL) ? "read-only: no write path" : "read-only: extents overlap";
  } else if (!WriteReadBack (Img)) {
    Img->Media.ReadOnly = TRUE;
    Why                 = "read-only: write test failed";
  } else {
    Why = "writable";
  }

  Img->Info.Sectors     = Img->Media.LastBlock + 1;
  Img->Info.ExtentCount = Img->ExtentCount;
  Img->Info.Extents     = Img->Extents;
  Img->Info.Crypt       = Crypt;
  Img->Info.Writable    = !Img->Media.ReadOnly;
  AsciiStrCpyS (Img->Info.Name, sizeof (Img->Info.Name), Name);

  Node.Header.Type     = HARDWARE_DEVICE_PATH;
  Node.Header.SubType  = HW_CONTROLLER_DP;
  SetDevicePathNodeLength (&Node.Header, sizeof (Node));
  Node.ControllerNumber = Index;
  Img->DevicePath       = AppendDevicePathNode (ParentPath, &Node.Header);
  if (Img->DevicePath == NULL) {
    FreeImage (Img);
    return EFI_OUT_OF_RESOURCES;
  }

  // the TPM's NV file is no disk: keep it out of partition drivers, boot options and storage lists
  Img->BlockIoGuid = (Index >= MAX_IMAGES) ? &mPrivateBlockIoGuid : &gEfiBlockIoProtocolGuid;   // the NV files
  Status           = gBS->InstallMultipleProtocolInterfaces (
                  &Img->Handle,
                  &gEfiDevicePathProtocolGuid,
                  Img->DevicePath,
                  Img->BlockIoGuid,
                  &Img->BlockIo,
                  &mImgDiskGuid,
                  &Img->Info,
                  NULL
                  );
  if (EFI_ERROR (Status)) {
    FreeImage (Img);
    return Status;
  }

  gBS->OpenProtocol (
         Controller,
         &gEfiBlockIoProtocolGuid,
         (VOID **)&BlockIo,
         This->DriverBindingHandle,
         Img->Handle,
         EFI_OPEN_PROTOCOL_BY_CHILD_CONTROLLER
         );

  DEBUG ((
    DEBUG_INFO,
    "PS4IMG: %a: %ld MiB as Ctrl(%d), %a, %d extents (first at sector %lx, %ld sectors), %d of 64 sample sectors are zero\n",
    Name,
    RShiftU64 (Inode.Size, 20),
    Index,
    Why,
    (UINT32)Img->ExtentCount,
    Img->Extents[0].Sector,
    Img->Extents[0].Count,
    (UINT32)CountZeroSamples (Img)
    ));
  return EFI_SUCCESS;
}

//
// Driver binding
//

/** TRUE when the device path ends in Ps4HddCryptDxe's node. **/
STATIC
BOOLEAN
IsDecryptedUserPartition (
  IN EFI_DEVICE_PATH_PROTOCOL  *Path
  )
{
  EFI_DEVICE_PATH_PROTOCOL  *Last = NULL;

  for ( ; !IsDevicePathEnd (Path); Path = NextDevicePathNode (Path)) {
    Last = Path;
  }

  return (Last != NULL) && (DevicePathType (Last) == HARDWARE_DEVICE_PATH) &&
         (DevicePathSubType (Last) == HW_VENDOR_DP) &&
         CompareGuid (&((VENDOR_DEVICE_PATH *)Last)->Guid, &mCryptNodeGuid);
}

STATIC
EFI_STATUS
EFIAPI
ImgSupported (
  IN EFI_DRIVER_BINDING_PROTOCOL  *This,
  IN EFI_HANDLE                   Controller,
  IN EFI_DEVICE_PATH_PROTOCOL     *RemainingDevicePath
  )
{
  EFI_STATUS                Status;
  EFI_DEVICE_PATH_PROTOCOL  *Path;
  EFI_BLOCK_IO_PROTOCOL     *BlockIo;

  Status = gBS->OpenProtocol (
                  Controller,
                  &gEfiDevicePathProtocolGuid,
                  (VOID **)&Path,
                  This->DriverBindingHandle,
                  Controller,
                  EFI_OPEN_PROTOCOL_GET_PROTOCOL
                  );
  if (EFI_ERROR (Status) || !IsDecryptedUserPartition (Path)) {
    return EFI_UNSUPPORTED;
  }

  Status = gBS->OpenProtocol (
                  Controller,
                  &gEfiBlockIoProtocolGuid,
                  (VOID **)&BlockIo,
                  This->DriverBindingHandle,
                  Controller,
                  EFI_OPEN_PROTOCOL_BY_DRIVER
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  gBS->CloseProtocol (Controller, &gEfiBlockIoProtocolGuid, This->DriverBindingHandle, Controller);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
ImgStart (
  IN EFI_DRIVER_BINDING_PROTOCOL  *This,
  IN EFI_HANDLE                   Controller,
  IN EFI_DEVICE_PATH_PROTOCOL     *RemainingDevicePath
  )
{
  STATIC CONST CHAR8  *Dirs[] = { "data", "4edk2", "img" };
  EFI_STATUS                Status;
  EFI_BLOCK_IO_PROTOCOL     *BlockIo;
  EFI_DEVICE_PATH_PROTOCOL  *Path;
  UFS2_FS                   *Fs;
  PS4_HDD_CRYPT_PROTOCOL    *Crypt;
  UFS2_INODE                Dir;
  IMG_LIST                  *List;
  UINT32                    Ino;
  UINT8                     Type;
  UINTN                     Index;

  Status = gBS->OpenProtocol (
                  Controller,
                  &gEfiBlockIoProtocolGuid,
                  (VOID **)&BlockIo,
                  This->DriverBindingHandle,
                  Controller,
                  EFI_OPEN_PROTOCOL_BY_DRIVER
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  gBS->OpenProtocol (
         Controller,
         &gEfiDevicePathProtocolGuid,
         (VOID **)&Path,
         This->DriverBindingHandle,
         Controller,
         EFI_OPEN_PROTOCOL_GET_PROTOCOL
         );

  if (EFI_ERROR (
        gBS->OpenProtocol (
               Controller,
               &mCryptProtocolGuid,
               (VOID **)&Crypt,
               This->DriverBindingHandle,
               Controller,
               EFI_OPEN_PROTOCOL_GET_PROTOCOL
               )
        ))
  {
    Crypt = NULL;                       // images stay read-only
  }

  Fs   = AllocateZeroPool (sizeof (*Fs));
  List = AllocateZeroPool (sizeof (*List));
  if ((Fs == NULL) || (List == NULL)) {
    Status = EFI_OUT_OF_RESOURCES;
    goto Done;
  }

  Status = Ufs2Mount (Fs, FsRead, BlockIo);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "PS4IMG: user partition is not a UFS2 this driver understands: %r\n", Status));
    goto Done;
  }

  DEBUG ((
    DEBUG_INFO,
    "PS4IMG: UFS2 %ld MiB, %ld MiB free, block %d fragment %d\n",
    RShiftU64 (MultU64x32 (Fs->SizeFrags, Fs->Fsize), 20),
    RShiftU64 (MultU64x32 (Fs->FreeFrags, Fs->Fsize), 20),
    Fs->Bsize,
    Fs->Fsize
    ));

  // /data/4edk2/img in Orbis = data/4edk2/img on the user partition
  Status = Ufs2ReadInode (Fs, UFS2_ROOT_INO, &Dir);
  for (Index = 0; !EFI_ERROR (Status) && (Index < ARRAY_SIZE (Dirs)); Index++) {
    Status = Ufs2Lookup (Fs, &Dir, Dirs[Index], &Ino, &Type);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_INFO, "PS4IMG: no \"%a\" (%r); the directory above it holds:\n", Dirs[Index], Status));
      List->Log = TRUE;
      Ufs2ReadDir (Fs, &Dir, ListEntry, List);
      break;
    }

    Status = Ufs2ReadInode (Fs, Ino, &Dir);
  }

  if (!EFI_ERROR (Status)) {
    List->Count = 0;
    List->Log   = FALSE;
    Status      = Ufs2ReadDir (Fs, &Dir, ListEntry, List);
  }

  if (!EFI_ERROR (Status)) {
    DEBUG ((DEBUG_INFO, "PS4IMG: %d image(s) in data/4edk2/img\n", (UINT32)List->Count));
    for (Index = 0; Index < List->Count; Index++) {
      PublishImage (This, Controller, BlockIo, Path, Fs, Crypt, List->Ino[Index], List->Name[Index], (UINT32)Index);
    }

    // the firmware TPM's NV file (Ps4HvDxe HvTpm.c): mapped like an image,
    // after them so that the first handle stays the guest's disk
    if (!EFI_ERROR (Ufs2Lookup (Fs, &Dir, "ps4tpm.nv", &Ino, &Type)) && (Type == UFS2_DT_REG)) {
      PublishImage (This, Controller, BlockIo, Path, Fs, Crypt, Ino, "ps4tpm.nv", MAX_IMAGES);
    }

    // the firmware settings (Ps4ConfigLib): on the user partition, so that no OS install or disk image
    // change loses them
    if (!EFI_ERROR (Ufs2Lookup (Fs, &Dir, "ps4setup.nv", &Ino, &Type)) && (Type == UFS2_DT_REG)) {
      PublishImage (This, Controller, BlockIo, Path, Fs, Crypt, Ino, "ps4setup.nv", MAX_IMAGES + 1);
    }
  }

  // Bound even with no image: nothing else should claim this Block I/O.
  Status = EFI_SUCCESS;

Done:
  if (Fs != NULL) {
    if (Fs->Dir != NULL) {
      Ufs2Unmount (Fs);
    }

    FreePool (Fs);
  }

  if (List != NULL) {
    FreePool (List);
  }

  if (EFI_ERROR (Status)) {
    gBS->CloseProtocol (Controller, &gEfiBlockIoProtocolGuid, This->DriverBindingHandle, Controller);
  }

  return Status;
}

STATIC
EFI_STATUS
EFIAPI
ImgStop (
  IN EFI_DRIVER_BINDING_PROTOCOL  *This,
  IN EFI_HANDLE                   Controller,
  IN UINTN                        NumberOfChildren,
  IN EFI_HANDLE                   *ChildHandleBuffer
  )
{
  EFI_STATUS             Status;
  EFI_BLOCK_IO_PROTOCOL  *BlockIo;
  IMG_DISK               *Img;
  UINTN                  Index;
  BOOLEAN                AllStopped = TRUE;

  if (NumberOfChildren == 0) {
    gBS->CloseProtocol (Controller, &gEfiBlockIoProtocolGuid, This->DriverBindingHandle, Controller);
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
      Status = gBS->OpenProtocol (
                      ChildHandleBuffer[Index],
                      &mPrivateBlockIoGuid,
                      (VOID **)&BlockIo,
                      This->DriverBindingHandle,
                      Controller,
                      EFI_OPEN_PROTOCOL_GET_PROTOCOL
                      );
    }

    if (EFI_ERROR (Status)) {
      AllStopped = FALSE;
      continue;
    }

    Img = IMG_FROM_BLOCK_IO (BlockIo);
    gBS->CloseProtocol (Controller, &gEfiBlockIoProtocolGuid, This->DriverBindingHandle, ChildHandleBuffer[Index]);
    Status = gBS->UninstallMultipleProtocolInterfaces (
                    ChildHandleBuffer[Index],
                    &gEfiDevicePathProtocolGuid,
                    Img->DevicePath,
                    Img->BlockIoGuid,
                    &Img->BlockIo,
                    &mImgDiskGuid,
                    &Img->Info,
                    NULL
                    );
    if (EFI_ERROR (Status)) {
      gBS->OpenProtocol (
             Controller,
             &gEfiBlockIoProtocolGuid,
             (VOID **)&BlockIo,
             This->DriverBindingHandle,
             ChildHandleBuffer[Index],
             EFI_OPEN_PROTOCOL_BY_CHILD_CONTROLLER
             );
      AllStopped = FALSE;
      continue;
    }

    FreeImage (Img);
  }

  return AllStopped ? EFI_SUCCESS : EFI_DEVICE_ERROR;
}

STATIC EFI_DRIVER_BINDING_PROTOCOL  mImgDriverBinding = {
  ImgSupported,
  ImgStart,
  ImgStop,
  0x20,                                 // ahead of DiskIoDxe: the raw filesystem needs no Disk I/O
  NULL,
  NULL
};

EFI_STATUS
EFIAPI
Ps4ImgDiskDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  return EfiLibInstallDriverBinding (ImageHandle, SystemTable, &mImgDriverBinding, ImageHandle);
}
