/** @file
  Read-only UFS2.  Field offsets are those of FreeBSD's struct fs and struct
  ufs2_dinode (sys/ufs/ffs/fs.h, sys/ufs/ufs/dinode.h); the ones used here
  were checked against the superblock of a PS4 (CUH-2100A) user partition.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include "Ufs2.h"

#define SBLOCK_UFS2     65536           // byte offset of the superblock
#define SBLOCK_SIZE     8192
#define FS_UFS2_MAGIC   0x19540119

// struct fs
#define FS_SBLKNO       0x008
#define FS_IBLKNO       0x010
#define FS_DBLKNO       0x014
#define FS_NCG          0x02C
#define FS_BSIZE        0x030
#define FS_FSIZE        0x034
#define FS_FRAG         0x038
#define FS_NINDIR       0x074
#define FS_INOPB        0x078
#define FS_IPG          0x0B8
#define FS_FPG          0x0BC
#define FS_CS_NBFREE    0x3F8
#define FS_CS_NFFREE    0x408
#define FS_SIZE         0x438
#define FS_MAGIC        0x55C

// struct ufs2_dinode (256 bytes)
#define DINODE_SIZE     256
#define DI_MODE         0x00
#define DI_SIZE         0x10
#define DI_DB           0x70
#define DI_IB           0xD0

#define SECTOR          512

STATIC
BOOLEAN
IsPow2 (
  IN UINT32  V
  )
{
  return (V != 0) && ((V & (V - 1)) == 0);
}

STATIC
EFI_STATUS
ReadFrags (
  IN  UFS2_FS  *Fs,
  IN  UINT64   FragAddr,
  IN  UINTN    Frags,
  OUT VOID     *Buffer
  )
{
  if ((FragAddr >= Fs->SizeFrags) || (Frags > Fs->SizeFrags - FragAddr)) {
    return EFI_VOLUME_CORRUPTED;
  }

  return Fs->Read (
               Fs->Context,
               MultU64x32 (FragAddr, Fs->Fsize / SECTOR),
               Frags * (Fs->Fsize / SECTOR),
               Buffer
               );
}

EFI_STATUS
Ufs2Mount (
  OUT UFS2_FS    *Fs,
  IN  UFS2_READ  Read,
  IN  VOID       *Context
  )
{
  EFI_STATUS  Status;
  UINT8       *Sb;
  UINTN       Index;

  ZeroMem (Fs, sizeof (*Fs));
  Fs->Read    = Read;
  Fs->Context = Context;

  Sb = AllocatePool (SBLOCK_SIZE);
  if (Sb == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = Read (Context, SBLOCK_UFS2 / SECTOR, SBLOCK_SIZE / SECTOR, Sb);
  if (!EFI_ERROR (Status) && (ReadUnaligned32 ((UINT32 *)(Sb + FS_MAGIC)) != FS_UFS2_MAGIC)) {
    Status = EFI_VOLUME_CORRUPTED;
  }

  if (!EFI_ERROR (Status)) {
    Fs->Sblkno    = ReadUnaligned32 ((UINT32 *)(Sb + FS_SBLKNO));
    Fs->Iblkno    = ReadUnaligned32 ((UINT32 *)(Sb + FS_IBLKNO));
    Fs->Dblkno    = ReadUnaligned32 ((UINT32 *)(Sb + FS_DBLKNO));
    Fs->Ncg       = ReadUnaligned32 ((UINT32 *)(Sb + FS_NCG));
    Fs->Bsize     = ReadUnaligned32 ((UINT32 *)(Sb + FS_BSIZE));
    Fs->Fsize     = ReadUnaligned32 ((UINT32 *)(Sb + FS_FSIZE));
    Fs->Frag      = ReadUnaligned32 ((UINT32 *)(Sb + FS_FRAG));
    Fs->Nindir    = ReadUnaligned32 ((UINT32 *)(Sb + FS_NINDIR));
    Fs->Inopb     = ReadUnaligned32 ((UINT32 *)(Sb + FS_INOPB));
    Fs->Ipg       = ReadUnaligned32 ((UINT32 *)(Sb + FS_IPG));
    Fs->Fpg       = ReadUnaligned32 ((UINT32 *)(Sb + FS_FPG));
    Fs->SizeFrags = ReadUnaligned64 ((UINT64 *)(Sb + FS_SIZE));
    Fs->FreeFrags = MultU64x32 (ReadUnaligned64 ((UINT64 *)(Sb + FS_CS_NBFREE)), Fs->Frag) +
                    ReadUnaligned64 ((UINT64 *)(Sb + FS_CS_NFFREE));

    // the geometry has to be self-consistent before anything is derived from it
    if (!IsPow2 (Fs->Bsize) || !IsPow2 (Fs->Fsize) || (Fs->Fsize < SECTOR) || (Fs->Bsize > SIZE_64KB) ||
        (Fs->Bsize < Fs->Fsize) || (Fs->Frag != Fs->Bsize / Fs->Fsize) ||
        (Fs->Nindir != Fs->Bsize / sizeof (INT64)) || (Fs->Inopb != Fs->Bsize / DINODE_SIZE) ||
        (Fs->Ipg == 0) || (Fs->Fpg == 0) || (Fs->Ncg == 0) || (Fs->SizeFrags == 0) ||
        (Fs->Sblkno >= Fs->Iblkno) || (Fs->Dblkno <= Fs->Iblkno) || (Fs->Dblkno >= Fs->Fpg))
    {
      Status = EFI_VOLUME_CORRUPTED;
    }
  }

  FreePool (Sb);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Fs->Dir = AllocatePool (Fs->Bsize);
  for (Index = 0; Index < UFS2_NIADDR; Index++) {
    Fs->Ind[Index] = AllocatePool (Fs->Bsize);
  }

  if ((Fs->Dir == NULL) || (Fs->Ind[0] == NULL) || (Fs->Ind[1] == NULL) || (Fs->Ind[2] == NULL)) {
    Ufs2Unmount (Fs);
    return EFI_OUT_OF_RESOURCES;
  }

  return EFI_SUCCESS;
}

VOID
Ufs2Unmount (
  IN OUT UFS2_FS  *Fs
  )
{
  UINTN  Index;

  if (Fs->Dir != NULL) {
    FreePool (Fs->Dir);
  }

  for (Index = 0; Index < UFS2_NIADDR; Index++) {
    if (Fs->Ind[Index] != NULL) {
      FreePool (Fs->Ind[Index]);
    }
  }

  ZeroMem (Fs, sizeof (*Fs));
}

EFI_STATUS
Ufs2ReadInode (
  IN  UFS2_FS     *Fs,
  IN  UINT32      Ino,
  OUT UFS2_INODE  *Inode
  )
{
  EFI_STATUS  Status;
  UINT32      Cg     = Ino / Fs->Ipg;
  UINT32      Within = Ino % Fs->Ipg;
  UINT64      Addr;
  UINT8       *Di;
  UINTN       Index;

  if ((Ino < UFS2_ROOT_INO) || (Cg >= Fs->Ncg)) {
    return EFI_VOLUME_CORRUPTED;
  }

  // ino_to_fsba(): the inode area of group Cg, then whole blocks of inodes
  Addr   = MultU64x32 (Cg, Fs->Fpg) + Fs->Iblkno + (UINT64)(Within / Fs->Inopb) * Fs->Frag;
  Status = ReadFrags (Fs, Addr, Fs->Frag, Fs->Dir);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Di          = Fs->Dir + (UINTN)(Within % Fs->Inopb) * DINODE_SIZE;
  Inode->Mode = ReadUnaligned16 ((UINT16 *)(Di + DI_MODE));
  Inode->Size = ReadUnaligned64 ((UINT64 *)(Di + DI_SIZE));
  for (Index = 0; Index < UFS2_NDADDR; Index++) {
    Inode->Db[Index] = (INT64)ReadUnaligned64 ((UINT64 *)(Di + DI_DB + Index * 8));
  }

  for (Index = 0; Index < UFS2_NIADDR; Index++) {
    Inode->Ib[Index] = (INT64)ReadUnaligned64 ((UINT64 *)(Di + DI_IB + Index * 8));
  }

  return EFI_SUCCESS;
}

EFI_STATUS
Ufs2Bmap (
  IN  UFS2_FS           *Fs,
  IN  CONST UFS2_INODE  *Inode,
  IN  UINT64            Lbn,
  OUT UINT64            *FragAddr
  )
{
  EFI_STATUS  Status;
  UINT64      N = Fs->Nindir;
  UINT64      Span[UFS2_NIADDR];        // blocks one pointer covers at each level
  INT64       Addr;
  INTN        Level;

  if (Lbn < UFS2_NDADDR) {
    *FragAddr = (Inode->Db[Lbn] > 0) ? (UINT64)Inode->Db[Lbn] : 0;
    return EFI_SUCCESS;
  }

  Lbn    -= UFS2_NDADDR;
  Span[0] = 1;
  Span[1] = N;
  Span[2] = N * N;
  for (Level = 0; Level < UFS2_NIADDR; Level++) {
    if (Lbn < Span[Level] * N) {
      break;
    }

    Lbn -= Span[Level] * N;
  }

  if (Level == UFS2_NIADDR) {
    return EFI_VOLUME_CORRUPTED;        // beyond triple indirect
  }

  // Level indirect blocks below Ib[Level]; cache slot = distance from the data
  Addr = Inode->Ib[Level];
  for ( ; Level >= 0; Level--) {
    if (Addr <= 0) {
      *FragAddr = 0;                    // hole
      return EFI_SUCCESS;
    }

    if (Fs->IndAddr[Level] != (UINT64)Addr) {
      Fs->IndAddr[Level] = 0;
      Status             = ReadFrags (Fs, (UINT64)Addr, Fs->Frag, Fs->Ind[Level]);
      if (EFI_ERROR (Status)) {
        return Status;
      }

      Fs->IndAddr[Level] = (UINT64)Addr;
    }

    Addr = (INT64)ReadUnaligned64 ((UINT64 *)(Fs->Ind[Level] + (UINTN)DivU64x64Remainder (Lbn, Span[Level], &Lbn) * 8));
  }

  *FragAddr = (Addr > 0) ? (UINT64)Addr : 0;
  return EFI_SUCCESS;
}

EFI_STATUS
Ufs2ReadDir (
  IN UFS2_FS           *Fs,
  IN CONST UFS2_INODE  *Dir,
  IN UFS2_DIR_ENTRY    Entry,
  IN VOID              *Context
  )
{
  EFI_STATUS  Status;
  UINT64      Offset;
  UINT64      Addr;
  UINTN       Len;
  UINTN       Pos;

  if ((Dir->Mode & 0xF000) != 0x4000) {
    return EFI_INVALID_PARAMETER;       // not a directory
  }

  for (Offset = 0; Offset < Dir->Size; Offset += Fs->Bsize) {
    Status = Ufs2Bmap (Fs, Dir, DivU64x32 (Offset, Fs->Bsize), &Addr);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    if (Addr == 0) {
      continue;
    }

    // the last block of a directory may be a run of fragments
    Len    = (UINTN)MIN ((UINT64)Fs->Bsize, Dir->Size - Offset);
    Status = ReadFrags (Fs, Addr, (Len + Fs->Fsize - 1) / Fs->Fsize, Fs->Dir);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    for (Pos = 0; Pos + 8 <= Len; ) {
      UINT32  Ino    = ReadUnaligned32 ((UINT32 *)(Fs->Dir + Pos));
      UINT16  RecLen = ReadUnaligned16 ((UINT16 *)(Fs->Dir + Pos + 4));
      UINT8   Type   = Fs->Dir[Pos + 6];
      UINT8   NamLen = Fs->Dir[Pos + 7];

      if ((RecLen < 8) || (Pos + RecLen > Len) || ((UINTN)NamLen + 8 > RecLen)) {
        break;                          // end of the entries in this block
      }

      if ((Ino != 0) && Entry (Context, Ino, Type, (CONST CHAR8 *)(Fs->Dir + Pos + 8), NamLen)) {
        return EFI_SUCCESS;
      }

      Pos += RecLen;
    }
  }

  return EFI_SUCCESS;
}

typedef struct {
  CONST CHAR8    *Name;
  UINTN          NameLen;
  UINT32         Ino;
  UINT8          Type;
} LOOKUP;

STATIC
BOOLEAN
LookupEntry (
  IN VOID         *Context,
  IN UINT32       Ino,
  IN UINT8        Type,
  IN CONST CHAR8  *Name,
  IN UINTN        NameLen
  )
{
  LOOKUP  *L = Context;

  if ((NameLen != L->NameLen) || (CompareMem (Name, L->Name, NameLen) != 0)) {
    return FALSE;
  }

  L->Ino  = Ino;
  L->Type = Type;
  return TRUE;
}

EFI_STATUS
Ufs2Lookup (
  IN  UFS2_FS           *Fs,
  IN  CONST UFS2_INODE  *Dir,
  IN  CONST CHAR8       *Name,
  OUT UINT32            *Ino,
  OUT UINT8             *Type
  )
{
  LOOKUP      L;
  EFI_STATUS  Status;

  L.Name    = Name;
  L.NameLen = AsciiStrLen (Name);
  L.Ino     = 0;
  L.Type    = 0;
  Status    = Ufs2ReadDir (Fs, Dir, LookupEntry, &L);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (L.Ino == 0) {
    return EFI_NOT_FOUND;
  }

  *Ino  = L.Ino;
  *Type = L.Type;
  return EFI_SUCCESS;
}
