/** @file
  Ps4HvDxe: the firmware TPM 2.0 (Ps4TpmCore, Include/Ps4TpmCore.h).

  Before ExitBootServices: the core image is loaded into reserved memory and
  relocated there once (SetVirtualAddressMap never sees it), with its heap
  next to it, and powered on.  The OS reaches it through the CRB interface
  the hypervisor emulates (HvTpmMmio*, HvExit.c).

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DxeServicesLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PeCoffLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Protocol/SimpleFileSystem.h>
#include <Guid/FileInfo.h>
#include <Ps4TpmCore.h>
#include "HvTpm.h"
#include "HvDisk.h"
#include "HvTpmAml.h"
#include <Protocol/Ps4ImgDisk.h>
#include <Protocol/BlockIo.h>
#include <IndustryStandard/Acpi.h>
#include <Protocol/AcpiTable.h>

STATIC EFI_GUID  mCoreFile = PS4_TPM_CORE_FILE_GUID;

PS4_TPM_CORE_API  *gHvTpm;
UINT64            gHvTpmHideBase;          ///< 2 MiB aligned: not in the guest's nested page tables
UINT64            gHvTpmHideSize;
UINT64            gHvTpmBuf;               ///< command/response buffer page (guest memory, below 4 GiB)

/** The core image, from the firmware volume only (never from a removable file system). **/
STATIC
EFI_STATUS
HvTpmFindImage (
  OUT VOID   **Image,
  OUT UINTN  *Size
  )
{
  if (!EFI_ERROR (GetSectionFromAnyFv (&mCoreFile, EFI_SECTION_RAW, 0, Image, Size))) {
    return EFI_SUCCESS;
  }

  return EFI_NOT_FOUND;
}

/** Load, relocate and start the core; NULL on failure. **/
STATIC
PS4_TPM_CORE_API *
HvTpmLoadCore (
  VOID
  )
{
  PE_COFF_LOADER_IMAGE_CONTEXT  Ctx;
  VOID                          *File;
  UINTN                         FileSize;
  EFI_PHYSICAL_ADDRESS          Mem, Heap;
  UINT64                        Size;
  PS4_TPM_CORE_ENTRY            Entry;
  PS4_TPM_CORE_API              *Api;

  if (EFI_ERROR (HvTpmFindImage (&File, &FileSize))) {
    DEBUG ((DEBUG_ERROR, "PS4TPM: core image not found\n"));
    return NULL;
  }

  ZeroMem (&Ctx, sizeof (Ctx));
  Ctx.Handle    = File;
  Ctx.ImageRead = PeCoffLoaderImageReadFromMemory;
  if (EFI_ERROR (PeCoffLoaderGetImageInfo (&Ctx))) {
    return NULL;
  }

  // Reserved memory: the OS never gets it, SetVirtualAddressMap never
  // relocates it.  Image and heap share whole 2 MiB pages that the nested
  // page tables leave out (HvBuildNpt), so the guest cannot read the TPM's
  // secrets or change its code.
  Size = ALIGN_VALUE (ALIGN_VALUE (Ctx.ImageSize, SIZE_4KB) + PS4_TPM_HEAP_SIZE + SIZE_64KB, SIZE_2MB);   // + NV slot buffer
  Mem  = SIZE_4GB - 1;                       // inside the nested tables' 2 MiB entries
  if (EFI_ERROR (gBS->AllocatePages (AllocateMaxAddress, EfiReservedMemoryType, EFI_SIZE_TO_PAGES (Size + SIZE_2MB), &Mem))) {
    DEBUG ((DEBUG_ERROR, "PS4TPM: no memory for the core\n"));
    return NULL;
  }

  gHvTpmHideBase   = ALIGN_VALUE (Mem, SIZE_2MB);
  gHvTpmHideSize   = Size;
  Ctx.ImageAddress = gHvTpmHideBase;
  Heap             = gHvTpmHideBase + ALIGN_VALUE (Ctx.ImageSize, SIZE_4KB);
  if (EFI_ERROR (PeCoffLoaderLoadImage (&Ctx)) || EFI_ERROR (PeCoffLoaderRelocateImage (&Ctx))) {
    DEBUG ((DEBUG_ERROR, "PS4TPM: core image load failed (%d)\n", Ctx.ImageError));
    return NULL;
  }

  Entry = (PS4_TPM_CORE_ENTRY)(UINTN)Ctx.EntryPoint;
  Api   = Entry ((VOID *)(UINTN)Heap, PS4_TPM_HEAP_SIZE);
  if ((Api == NULL) || (Api->Signature != PS4_TPM_CORE_SIGNATURE) || (Api->Version != PS4_TPM_CORE_VERSION)) {
    DEBUG ((DEBUG_ERROR, "PS4TPM: core image has no API table\n"));
    return NULL;
  }

  DEBUG ((DEBUG_INFO, "PS4TPM: core at %lx (%lx bytes), heap %lx\n", Ctx.ImageAddress, Ctx.ImageSize, Heap));
  return Api;
}

/** 32 bytes of boot entropy: TSC jitter around timer reads and pool allocations. **/
STATIC
VOID
HvTpmBootSeed (
  OUT UINT8  *Seed
  )
{
  UINTN   Index;
  UINT64  T;
  VOID    *P;

  ZeroMem (Seed, 32);
  for (Index = 0; Index < 32 * 8; Index++) {
    T = AsmReadTsc ();
    P = AllocatePool (16 + (Index & 63));
    T ^= (UINT64)(UINTN)P << 7;
    T ^= AsmReadTsc ();
    if (P != NULL) {
      FreePool (P);
    }

    Seed[Index % 32] = (UINT8)(Seed[Index % 32] * 31 + (UINT8)T + (UINT8)(T >> 8));
  }
}

//
// Firmware's part of the TPM start: TPM2_Startup(CLEAR) and the full self
// test, as a platform firmware does before the OS (the OS's own Startup then
// gets TPM_RC_INITIALIZE, which it expects).
//
STATIC UINT8  *mP;

STATIC VOID Put8 (UINT8 V)  { *mP++ = V; }
STATIC VOID Put16 (UINT16 V) { Put8 ((UINT8)(V >> 8)); Put8 ((UINT8)V); }
STATIC VOID Put32 (UINT32 V) { Put16 ((UINT16)(V >> 16)); Put16 ((UINT16)V); }

STATIC
UINT32
HvTpmRun (
  IN  UINT8   *Cmd,
  IN  UINT32  Size,
  OUT UINT8   *Rsp,
  IN  UINT32  RspMax,
  OUT UINT64  *Ms
  )
{
  UINT64  T0;
  UINT32  N;

  Cmd[2] = (UINT8)(Size >> 24);
  Cmd[3] = (UINT8)(Size >> 16);
  Cmd[4] = (UINT8)(Size >> 8);
  Cmd[5] = (UINT8)Size;
  T0     = AsmReadTsc ();
  N      = gHvTpm->Execute (0, Cmd, Size, Rsp, RspMax);
  *Ms    = (AsmReadTsc () - T0) / gHvTpmTscPerMs;
  return N;
}

STATIC
UINT32
RspCode (
  IN CONST UINT8  *Rsp,
  IN UINT32       N
  )
{
  return (N < 10) ? MAX_UINT32 : SwapBytes32 (*(UINT32 *)(Rsp + 6));
}

STATIC
VOID
HvTpmSelfTest (
  VOID
  )
{
  STATIC UINT8  Cmd[1024], Rsp[4096];
  UINT32        N;
  UINT64        Ms;
  UINTN         Index;

  // TPM2_Startup(SU_CLEAR)
  mP = Cmd;
  Put16 (0x8001); Put32 (0); Put32 (0x144); Put16 (0x0000);
  N = HvTpmRun (Cmd, (UINT32)(mP - Cmd), Rsp, sizeof (Rsp), &Ms);
  DEBUG ((DEBUG_INFO, "PS4TPM: Startup rc %x (%ld ms)\n", RspCode (Rsp, N), Ms));

  // TPM2_SelfTest(fullTest), then TPM2_GetTestResult (failure location)
  mP = Cmd;
  Put16 (0x8001); Put32 (0); Put32 (0x143); Put8 (1);
  N = HvTpmRun (Cmd, (UINT32)(mP - Cmd), Rsp, sizeof (Rsp), &Ms);
  DEBUG ((DEBUG_INFO, "PS4TPM: SelfTest rc %x (%ld ms)\n", RspCode (Rsp, N), Ms));
  mP = Cmd;
  Put16 (0x8001); Put32 (0); Put32 (0x17C);
  N = HvTpmRun (Cmd, (UINT32)(mP - Cmd), Rsp, sizeof (Rsp), &Ms);
  DEBUG ((DEBUG_INFO, "PS4TPM: GetTestResult rc %x n %d:", RspCode (Rsp, N), N));
  for (Index = 10; (Index < N) && (Index < 40); Index++) {
    DEBUG ((DEBUG_INFO, " %02x", Rsp[Index]));
  }

  DEBUG ((DEBUG_INFO, "\n"));

}

//
// ACPI: the TPM2 table (start method 7, CRB) and the MSFT0101 device
//
#pragma pack(1)
typedef struct {
  EFI_ACPI_DESCRIPTION_HEADER    Header;
  UINT16                         PlatformClass;
  UINT16                         Reserved;
  UINT64                         ControlAreaAddress;
  UINT32                         StartMethod;
  UINT8                          PlatformSpecificParameters[12];
} HV_TPM2_TABLE;
#pragma pack()

STATIC
VOID
HvTpmInstallAcpi (
  VOID
  )
{
  EFI_ACPI_TABLE_PROTOCOL  *Acpi;
  HV_TPM2_TABLE            Tpm2;
  UINT8                    Aml[sizeof (mHvTpmAml)];
  UINTN                    Key;
  EFI_PHYSICAL_ADDRESS     Buf = SIZE_4GB - 1;

  if (EFI_ERROR (gBS->LocateProtocol (&gEfiAcpiTableProtocolGuid, NULL, (VOID **)&Acpi)) ||
      EFI_ERROR (gBS->AllocatePages (AllocateMaxAddress, EfiReservedMemoryType, 1, &Buf)))
  {
    DEBUG ((DEBUG_ERROR, "PS4TPM: no ACPI, the OS will not see the TPM\n"));
    return;
  }

  ZeroMem ((VOID *)(UINTN)Buf, EFI_PAGE_SIZE);
  gHvTpmBuf = Buf;

  ZeroMem (&Tpm2, sizeof (Tpm2));
  Tpm2.Header.Signature       = SIGNATURE_32 ('T', 'P', 'M', '2');
  Tpm2.Header.Length          = sizeof (Tpm2);
  Tpm2.Header.Revision        = 4;
  CopyMem (Tpm2.Header.OemId, "PS4   ", 6);
  Tpm2.Header.OemTableId      = SIGNATURE_64 ('P', 'S', '4', 'T', 'P', 'M', ' ', ' ');
  Tpm2.Header.OemRevision     = 1;
  Tpm2.Header.CreatorId       = SIGNATURE_32 ('P', 'S', '4', ' ');
  Tpm2.Header.CreatorRevision = 1;
  Tpm2.PlatformClass          = 0;                                   // client
  Tpm2.ControlAreaAddress     = HV_TPM_CRB_GPA + 0x40;
  Tpm2.StartMethod            = 7;                                   // Command Response Buffer
  Acpi->InstallAcpiTable (Acpi, &Tpm2, sizeof (Tpm2), &Key);

  CopyMem (Aml, mHvTpmAml, sizeof (Aml));
  *(UINT32 *)(Aml + HV_TPM_AML_BUF_OFFSET) = (UINT32)Buf;
  Acpi->InstallAcpiTable (Acpi, Aml, sizeof (Aml), &Key);
  DEBUG ((DEBUG_INFO, "PS4TPM: CRB at %lx, buffer %lx, hidden %lx+%lx\n", HV_TPM_CRB_GPA, Buf, gHvTpmHideBase, gHvTpmHideSize));
}

//
// Host side (VM exits, after ExitBootServices): the CRB registers of
// locality 0 (TCG PC Client Platform TPM Profile, CRB interface).  The
// guest's buffer page is copied into host memory before the command runs,
// so another CPU cannot change it underneath the TPM.
//
#define CRB_LOC_STATE     0x00
#define CRB_LOC_CTRL      0x08
#define CRB_LOC_STS       0x0C
#define CRB_INTF_ID       0x30
#define CRB_CTRL_REQ      0x40
#define CRB_CTRL_STS      0x44
#define CRB_CTRL_CANCEL   0x48
#define CRB_CTRL_START    0x4C
#define CRB_INT_ENABLE    0x50
#define CRB_INT_STS       0x54
#define CRB_CMD_SIZE      0x58
#define CRB_CMD_LADDR     0x5C
#define CRB_CMD_HADDR     0x60
#define CRB_RSP_SIZE      0x64
#define CRB_RSP_ADDR      0x68

STATIC UINT8    mCrbRegs[0x80];
STATIC BOOLEAN  mCrbReady;
STATIC UINT32   mCrbLock;
STATIC UINT8    mCrbCmd[EFI_PAGE_SIZE], mCrbRsp[EFI_PAGE_SIZE];

STATIC VOID Reg32 (UINT32 Off, UINT32 V) { CopyMem (mCrbRegs + Off, &V, 4); }

STATIC
VOID
HvTpmCrbInit (
  VOID
  )
{
  UINT64  Id;

  ZeroMem (mCrbRegs, sizeof (mCrbRegs));
  Reg32 (CRB_LOC_STATE, BIT7 | BIT0);                // tpmRegValidSts, not established
  // CRB, version 1, 64-byte transfers, CapCRB, interface selector CRB (locked)
  Id = 1 | (1 << 4) | (3 << 11) | BIT14 | (1 << 17) | BIT19;
  CopyMem (mCrbRegs + CRB_INTF_ID, &Id, 8);
  Reg32 (CRB_CTRL_STS, BIT1);                         // idle
  Reg32 (CRB_CMD_SIZE, EFI_PAGE_SIZE);
  Reg32 (CRB_CMD_LADDR, (UINT32)gHvTpmBuf);
  Reg32 (CRB_CMD_HADDR, 0);
  Reg32 (CRB_RSP_SIZE, EFI_PAGE_SIZE);
  CopyMem (mCrbRegs + CRB_RSP_ADDR, &gHvTpmBuf, 8);
  mCrbReady = TRUE;
}

UINT64
HvTpmMmioRead (
  IN UINT32  Off,
  IN UINTN   Size
  )
{
  UINT64  V = 0;

  if (!mCrbReady) {
    HvTpmCrbInit ();
  }

  if ((Off + Size > sizeof (mCrbRegs)) || (Size > 8)) {
    return (Off < 0x1000) ? 0 : MAX_UINT64;            // other localities: absent
  }

  CopyMem (&V, mCrbRegs + Off, Size);
  return V;
}

VOID
HvTpmMmioWrite (
  IN UINT32  Off,
  IN UINTN   Size,
  IN UINT64  V
  )
{
  UINT32  Len, N;
  UINT8   Loc;
  UINT64  T0, Ms;

  if (!mCrbReady) {
    HvTpmCrbInit ();
  }

  if ((Size != 4) || (Off >= sizeof (mCrbRegs))) {
    return;
  }

  while (__sync_lock_test_and_set (&mCrbLock, 1) != 0) {
    CpuPause ();
  }

  switch (Off) {
    case CRB_LOC_CTRL:
      if (V & BIT0) {                                  // requestAccess
        Reg32 (CRB_LOC_STATE, BIT7 | BIT1 | BIT0);     // locAssigned, locality 0
        Reg32 (CRB_LOC_STS, BIT0);                     // granted
      } else if (V & (BIT1 | BIT2)) {                  // relinquish
        Reg32 (CRB_LOC_STATE, BIT7 | BIT0);
        Reg32 (CRB_LOC_STS, 0);
      }

      break;

    case CRB_CTRL_REQ:
      if (V & BIT0) {                                  // cmdReady
        Reg32 (CRB_CTRL_STS, 0);
      } else if (V & BIT1) {                           // goIdle
        Reg32 (CRB_CTRL_STS, BIT1);
      }

      break;

    case CRB_CTRL_CANCEL:
      Reg32 (CRB_CTRL_CANCEL, (UINT32)V & BIT0);
      break;

    case CRB_INT_ENABLE:
      Reg32 (CRB_INT_ENABLE, 0);                       // no interrupt: the driver polls
      break;

    case CRB_CTRL_START:
      if ((V & BIT0) && (gHvTpm != NULL)) {
        CopyMem (mCrbCmd, (VOID *)(UINTN)gHvTpmBuf, EFI_PAGE_SIZE);
        Len = SwapBytes32 (*(UINT32 *)(mCrbCmd + 2));
        if ((Len < 10) || (Len > EFI_PAGE_SIZE)) {
          Len = 10;
        }

        Loc = (UINT8)((*(UINT32 *)(mCrbRegs + CRB_LOC_STATE) >> 2) & 7);
        T0  = AsmReadTsc ();
        N   = gHvTpm->Execute (Loc, mCrbCmd, Len, mCrbRsp, EFI_PAGE_SIZE);
        Ms  = (AsmReadTsc () - T0) / gHvTpmTscPerMs;
        if (Ms >= 20) {
          // a long command holds this CPU (watchdog risk): say which
          HvPuts ("PS4TPM cc ");
          HvPutHex (SwapBytes32 (*(UINT32 *)(mCrbCmd + 6)), 8);
          HvPuts (" took ");
          HvPutHex (Ms, 4);
          HvPuts (" ms (hex)\n");
        }
        CopyMem ((VOID *)(UINTN)gHvTpmBuf, mCrbRsp, N);
        Reg32 (CRB_CTRL_CANCEL, 0);
      }

      Reg32 (CRB_CTRL_START, 0);                       // done
      break;

    default:
      break;
  }

  __sync_lock_release (&mCrbLock);
}

//
// NV persistence.  The TPM's NV image lives in data/4edk2/img/ps4tpm.nv on
// the PS4 user partition (42EDK II creates it; Ps4ImgDiskDxe maps it): the
// OS never sees that partition, and the console's own XTS key encrypts it.
// Two slots, each a header sector and the NV image; the newer valid one wins,
// so a write cut short leaves the older one.  Before ExitBootServices the
// file is reached through its Block I/O, afterwards the host writes the
// partition sectors itself (HvDiskPartRw).
//
#define HV_TPM_NV_NAME      "ps4tpm.nv"
#define HV_TPM_NV_MAGIC     SIGNATURE_64 ('P', 'S', '4', 'T', 'P', 'M', 'N', 'V')
#define HV_TPM_NV_DATA      (PS4_TPM_NV_SIZE / 512)     // 32 sectors
#define HV_TPM_NV_SLOT      40                           // header + data, padded
#define HV_TPM_NV_SECTORS   (2 * HV_TPM_NV_SLOT)
#define HV_TPM_NV_BUF_SIZE  SIZE_64KB                    // the slot buffer, at the end of the hidden region
#ifdef PS4_HV_QEMU
#define HV_QEMU_DISK_SECTORS  (256ULL * 2048)            // as in Ps4HvDxe.c: the guest's part of the test disk
#endif

typedef struct {
  UINT64    Magic;
  UINT32    Version;
  UINT32    NvSize;
  UINT64    Seq;
  UINT32    NvCrc;
  UINT32    HdrCrc;               ///< of this header with HdrCrc = 0
  UINT8     Carry[32];            ///< seed for the next boot's entropy (a TPM GetRandom)
} HV_TPM_NV_HDR;

STATIC struct {
  BOOLEAN                  Ready;
  BOOLEAN                  Pending;          ///< host: a write failed, try again
  EFI_BLOCK_IO_PROTOCOL    *BlockIo;         ///< before ExitBootServices
  UINT64                   DxeBase;          ///< file sector 0 on BlockIo
  PS4_IMG_EXTENT           *Ext;             ///< file -> partition sectors (reserved memory)
  UINTN                    ExtCount;
  UINT64                   Seq;
  UINT8                    Carry[32];
  UINT8                    *Buf;             ///< one slot (reserved memory, hidden)
} mNv;

/** Sectors of the NV file: firmware Block I/O, or the partition from the host. **/
STATIC
BOOLEAN
HvTpmNvIo (
  IN     UINT64   Lba,
  IN     UINT32   Sectors,
  IN OUT UINT8    *Data,
  IN     BOOLEAN  Write,
  IN     BOOLEAN  Host
  )
{
  UINTN   I;
  UINT64  Off;
  UINT32  Run;

  if (!Host) {
    return !EFI_ERROR (
              Write ? mNv.BlockIo->WriteBlocks (mNv.BlockIo, mNv.BlockIo->Media->MediaId, mNv.DxeBase + Lba, Sectors * 512, Data)
                    : mNv.BlockIo->ReadBlocks (mNv.BlockIo, mNv.BlockIo->Media->MediaId, mNv.DxeBase + Lba, Sectors * 512, Data)
              );
  }

  while (Sectors > 0) {
    for (I = 0; I < mNv.ExtCount; I++) {
      if ((Lba >= mNv.Ext[I].Start) && (Lba < mNv.Ext[I].Start + mNv.Ext[I].Count)) {
        break;
      }
    }

    if (I == mNv.ExtCount) {
      return FALSE;
    }

    Off = Lba - mNv.Ext[I].Start;
    Run = (UINT32)MIN ((UINT64)Sectors, mNv.Ext[I].Count - Off);
    if (!HvDiskPartRw (mNv.Ext[I].Sector + Off, Run, Data, Write)) {
      return FALSE;
    }

    Lba     += Run;
    Sectors -= Run;
    Data    += Run * 512;
  }

  return TRUE;
}

STATIC
UINT32
HdrCrc (
  IN HV_TPM_NV_HDR  *H
  )
{
  HV_TPM_NV_HDR  C;

  CopyMem (&C, H, sizeof (C));
  C.HdrCrc = 0;
  return CalculateCrc32 (&C, sizeof (C));
}

/** Write mNv.Buf (its NV part filled in) as the next slot. **/
STATIC
BOOLEAN
HvTpmNvStore (
  IN BOOLEAN  Host
  )
{
  HV_TPM_NV_HDR  *H = (HV_TPM_NV_HDR *)mNv.Buf;
  BOOLEAN        Ok;

  ZeroMem (H, 512);
  H->Magic   = HV_TPM_NV_MAGIC;
  H->Version = 1;
  H->NvSize  = PS4_TPM_NV_SIZE;
  H->Seq     = mNv.Seq + 1;
  H->NvCrc   = CalculateCrc32 (mNv.Buf + 512, PS4_TPM_NV_SIZE);
  CopyMem (H->Carry, mNv.Carry, sizeof (H->Carry));
  H->HdrCrc  = HdrCrc (H);
  Ok         = HvTpmNvIo ((H->Seq & 1) * HV_TPM_NV_SLOT, 1 + HV_TPM_NV_DATA, mNv.Buf, TRUE, Host);
  // Host: no FLUSH CACHE here - on the spinning disk it can take seconds with
  // this CPU held (CLOCK_WATCHDOG_TIMEOUT); the OS's own flushes, which come
  // often, push it out together with everything else.
  if (Ok && !Host) {
    mNv.BlockIo->FlushBlocks (mNv.BlockIo);
  }

  if (Ok) {
    mNv.Seq = H->Seq;
  }

  return Ok;
}

/** Find the NV file and read the newer valid slot into mNv.Buf.  TRUE: a saved TPM. **/
STATIC
BOOLEAN
HvTpmNvOpen (
  VOID
  )
{
  EFI_HANDLE             *Handles;
  UINTN                  Count, Index, Slot;
  EFI_PHYSICAL_ADDRESS   Mem = SIZE_4GB - 1;
  HV_TPM_NV_HDR          *H;
  UINT8                  *Tmp;
  BOOLEAN                Found = FALSE;

  ZeroMem (&mNv, sizeof (mNv));
#ifdef PS4_HV_QEMU
  {
    // test bed: the NV slots follow the guest's 256 MiB on the raw test disk
    EFI_BLOCK_IO_PROTOCOL  *B;

    if (!EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &Count, &Handles))) {
      for (Index = 0; Index < Count; Index++) {
        if (!EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiBlockIoProtocolGuid, (VOID **)&B)) &&
            !B->Media->LogicalPartition && (B->Media->LastBlock + 1 == HV_QEMU_DISK_SECTORS + HV_TPM_NV_SECTORS))
        {
          mNv.BlockIo = B;
          mNv.DxeBase = HV_QEMU_DISK_SECTORS;
          break;
        }
      }

      FreePool (Handles);
    }

    if ((mNv.BlockIo == NULL) ||
        EFI_ERROR (gBS->AllocatePages (AllocateMaxAddress, EfiReservedMemoryType, 1, &Mem)))
    {
      return FALSE;
    }

    mNv.Ext           = (PS4_IMG_EXTENT *)(UINTN)Mem;
    mNv.Ext->Start    = 0;
    mNv.Ext->Sector   = HV_QEMU_DISK_SECTORS;
    mNv.Ext->Count    = HV_TPM_NV_SECTORS;
    mNv.ExtCount      = 1;
  }
#else
  EFI_GUID               ImgGuid = PS4_IMG_DISK_PROTOCOL_GUID;
  EFI_GUID               NvBioGuid = PS4_IMG_PRIVATE_BLOCK_IO_GUID;   // the NV file is not a disk (Ps4ImgDisk.h)
  PS4_IMG_DISK_PROTOCOL  *Img;

  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &ImgGuid, NULL, &Count, &Handles))) {
    return FALSE;
  }

  for (Index = 0; Index < Count; Index++) {
    if (!EFI_ERROR (gBS->HandleProtocol (Handles[Index], &ImgGuid, (VOID **)&Img)) &&
        (AsciiStrCmp (Img->Name, HV_TPM_NV_NAME) == 0) && Img->Writable && (Img->Sectors >= HV_TPM_NV_SECTORS) &&
        !EFI_ERROR (gBS->HandleProtocol (Handles[Index], &NvBioGuid, (VOID **)&mNv.BlockIo)) &&
        !EFI_ERROR (gBS->AllocatePages (AllocateMaxAddress, EfiReservedMemoryType, EFI_SIZE_TO_PAGES (Img->ExtentCount * sizeof (PS4_IMG_EXTENT)), &Mem)))
    {
      mNv.Ext      = (PS4_IMG_EXTENT *)(UINTN)Mem;
      mNv.ExtCount = Img->ExtentCount;
      CopyMem (mNv.Ext, Img->Extents, Img->ExtentCount * sizeof (PS4_IMG_EXTENT));
      break;
    }

    mNv.BlockIo = NULL;
  }

  FreePool (Handles);
  if (mNv.Ext == NULL) {
    DEBUG ((DEBUG_ERROR, "PS4TPM: no writable data/4edk2/img/%a: the TPM starts new at every boot\n", HV_TPM_NV_NAME));
    return FALSE;
  }
#endif

  // the slot buffer sits in the hidden region, after the heap
  mNv.Buf = (UINT8 *)(UINTN)(gHvTpmHideBase + gHvTpmHideSize - HV_TPM_NV_BUF_SIZE);
  Tmp     = AllocatePool (HV_TPM_NV_SLOT * 512);
  if (Tmp == NULL) {
    return FALSE;
  }

  mNv.Ready = TRUE;
  for (Slot = 0; Slot < 2; Slot++) {
    H = (HV_TPM_NV_HDR *)Tmp;
    if (HvTpmNvIo (Slot * HV_TPM_NV_SLOT, 1 + HV_TPM_NV_DATA, Tmp, FALSE, FALSE) &&
        (H->Magic == HV_TPM_NV_MAGIC) && (H->Version == 1) && (H->NvSize == PS4_TPM_NV_SIZE) &&
        (H->HdrCrc == HdrCrc (H)) && (H->NvCrc == CalculateCrc32 (Tmp + 512, PS4_TPM_NV_SIZE)) &&
        (!Found || (H->Seq > mNv.Seq)))
    {
      CopyMem (mNv.Buf, Tmp, (1 + HV_TPM_NV_DATA) * 512);
      CopyMem (mNv.Carry, H->Carry, sizeof (mNv.Carry));
      mNv.Seq = H->Seq;
      Found   = TRUE;
    }
  }

  FreePool (Tmp);
  DEBUG ((DEBUG_INFO, "PS4TPM: NV file %a, %a (seq %ld)\n", HV_TPM_NV_NAME, Found ? "saved TPM" : "empty: a new TPM", mNv.Seq));
  return Found;
}

VOID
HvTpmNvFlush (
  VOID
  )
{
  BOOLEAN  Dirty;
  UINT8    *Nv;
  UINTN    I;

  STATIC UINT64  Next;
  UINT64         T0;

  if (!mNv.Ready || (gHvTpm == NULL) || (gHvDisk.Ready == 0) || (gHvDiskNmi != 0)) {
    return;                       // (disk NMI mode: requests run asynchronously; not handled yet)
  }

  // at most one write every 10 s: the TPM changes its NV on many commands
  T0 = AsmReadTsc ();
  if (T0 < Next) {
    return;
  }

  while (__sync_lock_test_and_set (&mCrbLock, 1) != 0) {
    CpuPause ();
  }

  Nv = gHvTpm->Nv (&Dirty);
  if (Dirty || mNv.Pending) {
    for (I = 0; I < PS4_TPM_NV_SIZE; I++) {
      mNv.Buf[512 + I] = Nv[I];
    }
  }

  __sync_lock_release (&mCrbLock);
  if (Dirty || mNv.Pending) {
    mNv.Pending = !HvTpmNvStore (TRUE);
    Next        = AsmReadTsc () + 10000 * gHvTpmTscPerMs;
    HvPuts (mNv.Pending ? "PS4TPM NV write FAILED (retry later), " : "PS4TPM NV written, ");
    HvPutHex ((AsmReadTsc () - T0) / gHvTpmTscPerMs, 4);
    HvPuts (" ms (hex)\n");
  }
}

UINT64  gHvTpmTscPerMs;


/** A raw file of the firmware volume, else a file of that name on a file system (QEMU test bed). **/
STATIC
EFI_STATUS
HvTpmReadFile (
  IN  EFI_GUID      *Guid,
  IN  CONST CHAR16  *Name,
  OUT VOID          **Data,
  OUT UINTN         *Size
  )
{
  EFI_HANDLE                       *Handles;
  UINTN                            Count, Index, InfoSize;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_FILE_PROTOCOL                *Root, *File;
  EFI_FILE_INFO                    *Info;
  EFI_STATUS                       Status = EFI_NOT_FOUND;

  if (!EFI_ERROR (GetSectionFromAnyFv (Guid, EFI_SECTION_RAW, 0, Data, Size))) {
    return EFI_SUCCESS;
  }

  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &Count, &Handles))) {
    return Status;
  }

  for (Index = 0; (Index < Count) && EFI_ERROR (Status); Index++) {
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs)) ||
        EFI_ERROR (Fs->OpenVolume (Fs, &Root)))
    {
      continue;
    }

    if (!EFI_ERROR (Root->Open (Root, &File, (CHAR16 *)Name, EFI_FILE_MODE_READ, 0))) {
      InfoSize = SIZE_OF_EFI_FILE_INFO + 256;
      Info     = AllocatePool (InfoSize);
      if ((Info != NULL) && !EFI_ERROR (File->GetInfo (File, &gEfiFileInfoGuid, &InfoSize, Info))) {
        *Size = (UINTN)Info->FileSize;
        *Data = AllocatePool (*Size);
        if ((*Data != NULL) && !EFI_ERROR (File->Read (File, Size, *Data))) {
          Status = EFI_SUCCESS;
        }
      }

      if (Info != NULL) {
        FreePool (Info);
      }

      File->Close (File);
    }

    Root->Close (Root);
  }

  FreePool (Handles);
  return Status;
}

/** Seconds since 1970 from the firmware clock (0 if it has none). **/
STATIC
UINT64
HvTpmNow (
  VOID
  )
{
  EFI_TIME  T;
  UINT64    Days;
  UINTN     Y, M;
  STATIC CONST UINT16  Cum[12] = { 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334 };

  if (EFI_ERROR (gRT->GetTime (&T, NULL)) || (T.Year < 2020) || (T.Month < 1) || (T.Month > 12)) {
    return 0;
  }

  Days = 0;
  for (Y = 1970; Y < T.Year; Y++) {
    Days += ((Y % 4 == 0) && ((Y % 100 != 0) || (Y % 400 == 0))) ? 366 : 365;
  }

  M     = T.Month - 1;
  Days += Cum[M] + T.Day - 1;
  if ((M >= 2) && (T.Year % 4 == 0) && ((T.Year % 100 != 0) || (T.Year % 400 == 0))) {
    Days++;
  }

  return Days * 86400 + T.Hour * 3600 + T.Minute * 60 + T.Second;
}

/** EK certificate (first boot of a TPM): signed with the firmware's issuing CA (Ps4Pkg/TpmCa). **/
STATIC
VOID
HvTpmEkCert (
  VOID
  )
{
  EFI_GUID  KeyGuid  = PS4_TPM_CA_KEY_FILE_GUID;
  EFI_GUID  CertGuid = PS4_TPM_CA_CERT_FILE_GUID;
  VOID      *Key     = NULL, *Cert = NULL;
  UINTN     KeySize  = 0, CertSize = 0;
  INT32     Rc;

  HvTpmReadFile (&KeyGuid, L"\\TpmCaKey.der", &Key, &KeySize);
  HvTpmReadFile (&CertGuid, L"\\TpmCaCert.der", &Cert, &CertSize);
  Rc = gHvTpm->ProvisionEk (Key, (UINT32)KeySize, Cert, (UINT32)CertSize, HvTpmNow ());
  DEBUG ((DEBUG_INFO, "PS4TPM: EK certificate %a (%d)\n", (Rc == 0) ? "issued" : ((Rc == 1) ? "present" : "FAILED"), Rc));
  if (Key != NULL) {
    ZeroMem (Key, KeySize);                   // the issuing key does not stay in OS-visible memory
    FreePool (Key);
  }

  if (Cert != NULL) {
    FreePool (Cert);
  }
}

BOOLEAN
HvTpmStart (
  IN UINT64  TscPerSec
  )
{
  UINT8    Seed[32], Rsp[64];
  UINT8    Cmd[12] = { 0x80, 0x01, 0, 0, 0, 12, 0, 0, 0x01, 0x7B, 0, 32 };   // TPM2_GetRandom(32)
  INT32    Rc;
  UINTN    Index;
  BOOLEAN  Saved;
  BOOLEAN  Dirty;

  gHvTpmTscPerMs = MAX (TscPerSec / 1000, 1);
  gHvTpm         = HvTpmLoadCore ();
  if (gHvTpm == NULL) {
    return FALSE;
  }

  Saved = HvTpmNvOpen ();
  HvTpmBootSeed (Seed);
  for (Index = 0; Index < sizeof (Seed); Index++) {
    Seed[Index] ^= mNv.Carry[Index];            // entropy carried over from the last boot
  }

  Rc = gHvTpm->Init (Saved ? mNv.Buf + 512 : NULL, Seed, gHvTpmTscPerMs);
  ZeroMem (Seed, sizeof (Seed));
  if (Rc != 0) {
    DEBUG ((DEBUG_ERROR, "PS4TPM: init failed %d\n", Rc));
    gHvTpm = NULL;
    return FALSE;
  }

  HvTpmSelfTest ();
  HvTpmEkCert ();
  {
    UINT64  T0 = AsmReadTsc ();
    INT32   Made = gHvTpm->PersistKeys ();

    DEBUG ((DEBUG_INFO, "PS4TPM: persistent EK/SRK: %d made (%ld ms)\n", Made, (AsmReadTsc () - T0) / gHvTpmTscPerMs));
  }

  // Save now: a new TPM's seeds, and a fresh carry so no boot reuses one
  if (mNv.Ready) {
    if ((gHvTpm->Execute (0, Cmd, sizeof (Cmd), Rsp, sizeof (Rsp)) == 12 + 32) && (Rsp[9] == 0)) {
      CopyMem (mNv.Carry, Rsp + 12, sizeof (mNv.Carry));
    }

    CopyMem (mNv.Buf + 512, gHvTpm->Nv (&Dirty), PS4_TPM_NV_SIZE);
    DEBUG ((DEBUG_INFO, "PS4TPM: NV saved at boot: %a (seq %ld)\n", HvTpmNvStore (FALSE) ? "ok" : "FAILED", mNv.Seq));
    ZeroMem (Rsp, sizeof (Rsp));
  }

  // last firmware step: the OS gets no platform hierarchy (EK certificate, platform NV stay put)
  DEBUG ((DEBUG_INFO, "PS4TPM: platform hierarchy off: rc %x\n", gHvTpm->PlatformOff ()));
  HvTpmInstallAcpi ();
  return TRUE;
}
