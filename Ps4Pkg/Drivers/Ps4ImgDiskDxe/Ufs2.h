/** @file
  Read-only UFS2 (FreeBSD FFS, as Orbis formats the PS4 user partition):
  superblock, inodes, block mapping and directories.  Just enough to find a
  file and learn where its blocks are; nothing here writes.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef PS4_UFS2_H_
#define PS4_UFS2_H_

#include <Uefi.h>

#define UFS2_ROOT_INO  2
#define UFS2_DT_DIR    4
#define UFS2_DT_REG    8
#define UFS2_NDADDR    12
#define UFS2_NIADDR    3

/** Reads Sectors 512-byte sectors of the filesystem's partition. **/
typedef
EFI_STATUS
(*UFS2_READ)(
  IN  VOID    *Context,
  IN  UINT64  Sector,
  IN  UINTN   Sectors,
  OUT VOID    *Buffer
  );

typedef struct {
  UFS2_READ    Read;
  VOID         *Context;
  UINT32       Bsize;                 // block size (bytes)
  UINT32       Fsize;                 // fragment size (bytes); block pointers count fragments
  UINT32       Frag;                  // fragments per block
  UINT32       Nindir;                // pointers per indirect block
  UINT32       Inopb;                 // inodes per block
  UINT32       Ipg;                   // inodes per cylinder group
  UINT32       Fpg;                   // fragments per cylinder group
  UINT32       Sblkno;                // superblock copy inside a cylinder group (fragments)
  UINT32       Iblkno;                // inode area inside a cylinder group (fragments)
  UINT32       Dblkno;                // first data fragment inside a cylinder group
  UINT32       Ncg;
  UINT64       SizeFrags;             // filesystem size
  UINT64       FreeFrags;             // free space the superblock summary reports
  UINT8        *Ind[UFS2_NIADDR];     // one cached indirect block per level
  UINT64       IndAddr[UFS2_NIADDR];
  UINT8        *Dir;                  // directory block being parsed
} UFS2_FS;

typedef struct {
  UINT16    Mode;
  UINT64    Size;
  INT64     Db[UFS2_NDADDR];
  INT64     Ib[UFS2_NIADDR];
} UFS2_INODE;

/** Return TRUE to stop the walk. **/
typedef
BOOLEAN
(*UFS2_DIR_ENTRY)(
  IN VOID         *Context,
  IN UINT32       Ino,
  IN UINT8        Type,
  IN CONST CHAR8  *Name,
  IN UINTN        NameLen
  );

EFI_STATUS
Ufs2Mount (
  OUT UFS2_FS    *Fs,
  IN  UFS2_READ  Read,
  IN  VOID       *Context
  );

VOID
Ufs2Unmount (
  IN OUT UFS2_FS  *Fs
  );

EFI_STATUS
Ufs2ReadInode (
  IN  UFS2_FS     *Fs,
  IN  UINT32      Ino,
  OUT UFS2_INODE  *Inode
  );

/** Fragment address of logical block Lbn; 0 for a hole. **/
EFI_STATUS
Ufs2Bmap (
  IN  UFS2_FS           *Fs,
  IN  CONST UFS2_INODE  *Inode,
  IN  UINT64            Lbn,
  OUT UINT64            *FragAddr
  );

EFI_STATUS
Ufs2ReadDir (
  IN UFS2_FS           *Fs,
  IN CONST UFS2_INODE  *Dir,
  IN UFS2_DIR_ENTRY    Entry,
  IN VOID              *Context
  );

/** EFI_NOT_FOUND when the directory has no such entry. **/
EFI_STATUS
Ufs2Lookup (
  IN  UFS2_FS           *Fs,
  IN  CONST UFS2_INODE  *Dir,
  IN  CONST CHAR8       *Name,
  OUT UINT32            *Ino,
  OUT UINT8             *Type
  );

#endif
