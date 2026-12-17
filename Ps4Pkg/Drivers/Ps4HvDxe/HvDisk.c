/** @file
  Ps4HvDxe: reading and writing the image disk from the hypervisor.

  After ExitBootServices the firmware's SATA stack, Ps4HddCryptDxe and
  Ps4ImgDiskDxe are gone, but the guest's virtual NVMe controller still has
  to reach the same sectors.  This file is that path, reduced to what the
  host side can do: one AHCI port driven by polling (interrupts off, one
  command at a time, one PRD into a bounce buffer below 2 GiB), the image's
  extent map, and AES-XTS over the bounce buffer.

  Host rules (see HvExit.c): no boot or runtime services, no library that
  uses them, no statically initialised pointers.  The AES rounds use xmm0
  and xmm1, which still hold the guest's values: saved and restored here.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "HvDisk.h"

HV_DISK  gHvDisk;

// AHCI port registers (port 0)
#define PORT_BASE   0x100
#define P_CLB       0x00
#define P_FB        0x08
#define P_IS        0x10
#define P_IE        0x14
#define P_CMD       0x18
#define P_TFD       0x20
#define P_SSTS      0x28
#define P_SERR      0x30
#define P_CI        0x38
#define CMD_ST      BIT0
#define CMD_FRE     BIT4
#define CMD_FR      BIT14
#define CMD_CR      BIT15
#define IS_TFES     BIT30

#define ATA_READ_DMA_EXT     0x25
#define ATA_WRITE_DMA_EXT    0x35
#define ATA_FLUSH_CACHE_EXT  0xEA

#define TSC_PER_MS  1600000ULL                   // Jaguar: 1.6 GHz, invariant

STATIC UINT8   mLastCommand;                     // what AhciIssue started, for AhciResult's log
STATIC UINT64  mLastLba;

//
// The asynchronous request (HvDiskBegin .. HvDiskPoll): one at a time, as the
// one bounce buffer and the one command slot allow.  A request that crosses
// extents of the image runs as several ATA commands, one after the other.
//
STATIC struct {
  UINT32   Busy;
  UINT32   Flush;
  UINT32   Write;
  UINT32   Sectors;                              // still to do, the running command included
  UINT32   Run;                                  // sectors of the running command
  UINT64   Lba;                                  // image sector of the running command
  UINT64   Part;                                 // its sector inside the user partition
  UINT64   Buffer;                               // its place in the bounce buffer
  UINT64   Deadline;
} mAsync;

STATIC
UINT32
Rd (
  IN UINT64  Addr
  )
{
  return *(volatile UINT32 *)(UINTN)Addr;
}

STATIC
VOID
Wr (
  IN UINT64  Addr,
  IN UINT32  Value
  )
{
  *(volatile UINT32 *)(UINTN)Addr = Value;
}

STATIC
UINT64
Tsc (
  VOID
  )
{
  UINT32  Lo, Hi;

  __asm__ __volatile__ ("rdtsc" : "=a" (Lo), "=d" (Hi));
  return ((UINT64)Hi << 32) | Lo;
}

/** Wait until (register & Mask) == Want, at most Ms milliseconds. **/
STATIC
BOOLEAN
WaitFor (
  IN UINT64  Addr,
  IN UINT32  Mask,
  IN UINT32  Want,
  IN UINT64  Ms
  )
{
  UINT64  End = Tsc () + Ms * TSC_PER_MS;

  while ((Rd (Addr) & Mask) != Want) {
    if (Tsc () > End) {
      return FALSE;
    }

    __asm__ __volatile__ ("pause");
  }

  return TRUE;
}

STATIC
VOID
XmmSave (
  OUT UINT8  *Save
  )
{
  __asm__ __volatile__ ("movdqu %%xmm0, (%0)\n\tmovdqu %%xmm1, 16(%0)" : : "r" (Save) : "memory");
}

STATIC
VOID
XmmRestore (
  IN UINT8  *Save
  )
{
  __asm__ __volatile__ ("movdqu (%0), %%xmm0\n\tmovdqu 16(%0), %%xmm1" : : "r" (Save));
}

BOOLEAN
HvDiskStart (
  VOID
  )
{
  UINT64  Port = gHvDisk.Abar + PORT_BASE;
  UINTN   Index;

  if ((gHvDisk.Present == 0) || (gHvDisk.Abar == 0)) {
    return FALSE;
  }

  // the firmware has stopped the port; make sure, then point it at our memory
  Wr (Port + P_CMD, Rd (Port + P_CMD) & ~(UINT32)CMD_ST);
  if (!WaitFor (Port + P_CMD, CMD_CR, 0, 1000)) {
    HvPuts ("PS4HV disk: port does not stop\n");
    return FALSE;
  }

  Wr (Port + P_CMD, Rd (Port + P_CMD) & ~(UINT32)CMD_FRE);
  WaitFor (Port + P_CMD, CMD_FR, 0, 1000);
  if ((Rd (Port + P_SSTS) & 0xF) != 3) {
    HvPuts ("PS4HV disk: no link, SSTS ");
    HvPutHex (Rd (Port + P_SSTS), 8);
    HvPutc ('\n');
    return FALSE;
  }

  for (Index = 0; Index < 0x400; Index += 4) {
    Wr (gHvDisk.Clb + Index, 0);
  }

  Wr (gHvDisk.Abar + 0x04, (Rd (gHvDisk.Abar + 0x04) | BIT31) & ~(UINT32)BIT1);   // GHC: AHCI on, interrupts off
  Wr (Port + P_CLB, (UINT32)gHvDisk.Clb);
  Wr (Port + P_CLB + 4, 0);
  Wr (Port + P_FB, (UINT32)gHvDisk.Fis);
  Wr (Port + P_FB + 4, 0);
  Wr (Port + P_SERR, 0xFFFFFFFF);
  Wr (Port + P_IS, 0xFFFFFFFF);
  Wr (Port + P_IE, 0);
  Wr (gHvDisk.Abar + 0x08, 0xFFFFFFFF);                                           // HBA interrupt status
  Wr (Port + P_CMD, Rd (Port + P_CMD) | CMD_FRE);
  Wr (Port + P_CMD, Rd (Port + P_CMD) | CMD_ST);
  if (!WaitFor (Port + P_TFD, 0x88, 0, 5000)) {                                  // BSY, DRQ
    HvPuts ("PS4HV disk: device busy, TFD ");
    HvPutHex (Rd (Port + P_TFD), 8);
    HvPutc ('\n');
    return FALSE;
  }

  gHvDisk.Ready = 1;
  return TRUE;
}

/** Put one ATA command into slot 0 and start it; data (if any) is Bytes at Buffer.  Does not wait. **/
STATIC
VOID
AhciIssue (
  IN UINT8    Command,
  IN UINT64   Lba,
  IN UINT32   Count,
  IN UINT64   Buffer,
  IN UINT32   Bytes,
  IN BOOLEAN  Write
  )
{
  UINT64           Port  = gHvDisk.Abar + PORT_BASE;
  volatile UINT32  *Hdr  = (volatile UINT32 *)(UINTN)gHvDisk.Clb;
  volatile UINT8   *Fis  = (volatile UINT8 *)(UINTN)gHvDisk.Tbl;
  volatile UINT32  *Prd  = (volatile UINT32 *)(UINTN)(gHvDisk.Tbl + 0x80);
  UINTN            Index;

  for (Index = 0; Index < 0x80; Index++) {
    Fis[Index] = 0;
  }

  Fis[0]  = 0x27;                               // register FIS, host to device
  Fis[1]  = 0x80;                               // command
  Fis[2]  = Command;
  Fis[4]  = (UINT8)Lba;
  Fis[5]  = (UINT8)(Lba >> 8);
  Fis[6]  = (UINT8)(Lba >> 16);
  Fis[7]  = 0x40;                               // LBA mode
  Fis[8]  = (UINT8)(Lba >> 24);
  Fis[9]  = (UINT8)(Lba >> 32);
  Fis[10] = (UINT8)(Lba >> 40);
  Fis[12] = (UINT8)Count;
  Fis[13] = (UINT8)(Count >> 8);

  Prd[0] = (UINT32)Buffer;
  Prd[1] = 0;
  Prd[2] = 0;
  Prd[3] = (Bytes != 0) ? Bytes - 1 : 0;

  Hdr[0] = 5 | (Write ? BIT6 : 0) | ((Bytes != 0) ? (1U << 16) : 0);   // FIS length, direction, PRD count
  Hdr[1] = 0;
  Hdr[2] = (UINT32)gHvDisk.Tbl;
  Hdr[3] = 0;

  mLastCommand = Command;
  mLastLba     = Lba;
  Wr (Port + P_IS, 0xFFFFFFFF);
  Wr (gHvDisk.Abar + 0x08, 0xFFFFFFFF);          // HBA interrupt status: the line falls, the next completion is an edge
  Wr (Port + P_CI, 1);
}

/**
  The command AhciIssue started: TRUE when it ended well.  Is is the port's
  interrupt status as the caller read it (and acknowledged, if it had to).
  A failed command is logged and the port restarted.
**/
STATIC
BOOLEAN
AhciResult (
  IN UINT32  Is
  )
{
  UINT64  Port    = gHvDisk.Abar + PORT_BASE;
  UINT8   Command = mLastCommand;
  UINT64  Lba     = mLastLba;

  if (((Rd (Port + P_CI) & 1) == 0) && ((Rd (Port + P_TFD) & 0x01) == 0) && ((Is & IS_TFES) == 0)) {
    return TRUE;
  }

  HvPuts ("PS4HV disk: command ");
  HvPutHex (Command, 2);
  HvPuts (" lba ");
  HvPutHex (Lba, 12);
  HvPuts (" failed, IS ");
  HvPutHex (Is, 8);
  HvPuts (" TFD ");
  HvPutHex (Rd (Port + P_TFD), 8);
  HvPutc ('\n');
  gHvDisk.Failed++;

  // restart the port so the next command has a chance
  Wr (Port + P_CMD, Rd (Port + P_CMD) & ~(UINT32)CMD_ST);
  WaitFor (Port + P_CMD, CMD_CR, 0, 1000);
  Wr (Port + P_SERR, 0xFFFFFFFF);
  Wr (Port + P_IS, 0xFFFFFFFF);
  Wr (Port + P_CMD, Rd (Port + P_CMD) | CMD_ST);
  return FALSE;
}

/** One ATA command through slot 0, waited for here (polling). **/
STATIC
BOOLEAN
AhciCommand (
  IN UINT8    Command,
  IN UINT64   Lba,
  IN UINT32   Count,
  IN UINT64   Buffer,
  IN UINT32   Bytes,
  IN BOOLEAN  Write
  )
{
  UINT64  Port = gHvDisk.Abar + PORT_BASE;
  UINT64  End;

  AhciIssue (Command, Lba, Count, Buffer, Bytes, Write);
  End = Tsc () + 30000 * TSC_PER_MS;
  while ((Rd (Port + P_CI) & 1) != 0) {
    if (((Rd (Port + P_IS) & IS_TFES) != 0) || (Tsc () > End)) {
      break;
    }

    __asm__ __volatile__ ("pause");
  }

  return AhciResult (Rd (Port + P_IS));
}

/** Extent that holds image sector Lba (the map is ordered and gap-free). **/
STATIC
CONST PS4_IMG_EXTENT *
FindExtent (
  IN UINT64  Lba
  )
{
  CONST PS4_IMG_EXTENT  *Map = (CONST PS4_IMG_EXTENT *)(UINTN)gHvDisk.Extents;
  UINT64                Lo   = 0;
  UINT64                Hi   = gHvDisk.ExtentCount;

  while (Hi - Lo > 1) {
    UINT64  Mid = Lo + (Hi - Lo) / 2;

    if (Map[Mid].Start <= Lba) {
      Lo = Mid;
    } else {
      Hi = Mid;
    }
  }

  return &Map[Lo];
}

BOOLEAN
HvDiskRw (
  IN UINT64   Lba,
  IN UINT32   Sectors,
  IN BOOLEAN  Write
  )
{
  UINT8    Xmm[32];
  UINT64   Buffer = gHvDisk.Bounce;
  BOOLEAN  Ok     = TRUE;

  if ((gHvDisk.Ready == 0) || (Sectors == 0) || (Sectors > HV_DISK_MAX_SECTORS) ||
      (Lba >= gHvDisk.Sectors) || (Sectors > gHvDisk.Sectors - Lba) ||
      (Write && (gHvDisk.Writable == 0)))
  {
    return FALSE;
  }

  XmmSave (Xmm);
  while (Ok && (Sectors > 0)) {
    CONST PS4_IMG_EXTENT  *Ext = FindExtent (Lba);
    UINT64                Off  = Lba - Ext->Start;
    UINT64                Part;
    UINT32                Run;
    UINT32                Index;

    if ((Lba < Ext->Start) || (Off >= Ext->Count)) {
      Ok = FALSE;                               // outside the map: never guess
      break;
    }

    Run  = (UINT32)MIN ((UINT64)Sectors, Ext->Count - Off);
    Part = Ext->Sector + Off;                   // sector inside the user partition
    if (Write) {
      for (Index = 0; (gHvDisk.Plain == 0) && (Index < Run); Index++) {
        Ps4XtsSector (&gHvDisk.Xts, gHvDisk.IvOffset + Part + Index, (UINT8 *)(UINTN)Buffer + Index * HV_DISK_SECTOR, TRUE);
      }

      Ok = AhciCommand (ATA_WRITE_DMA_EXT, gHvDisk.PartStart + Part, Run, Buffer, Run * HV_DISK_SECTOR, TRUE);
    } else {
      Ok = AhciCommand (ATA_READ_DMA_EXT, gHvDisk.PartStart + Part, Run, Buffer, Run * HV_DISK_SECTOR, FALSE);
      for (Index = 0; Ok && (gHvDisk.Plain == 0) && (Index < Run); Index++) {
        Ps4XtsSector (&gHvDisk.Xts, gHvDisk.IvOffset + Part + Index, (UINT8 *)(UINTN)Buffer + Index * HV_DISK_SECTOR, FALSE);
      }
    }

    Lba     += Run;
    Sectors -= Run;
    Buffer  += (UINT64)Run * HV_DISK_SECTOR;
  }

  XmmRestore (Xmm);
  return Ok;
}

/**
  Read or write Sectors (<= HV_DISK_MAX_SECTORS) sectors of the user
  partition at Part, plaintext in Data (the firmware TPM's NV file, HvTpm.c).
  Same rules as HvDiskRw: the caller holds the NVMe lock, no request is in
  flight.
**/
BOOLEAN
HvDiskPartRw (
  IN     UINT64   Part,
  IN     UINT32   Sectors,
  IN OUT UINT8    *Data,
  IN     BOOLEAN  Write
  )
{
  UINT8    Xmm[32];
  UINT8    *B = (UINT8 *)(UINTN)gHvDisk.Bounce;
  UINT32   Index;
  UINTN    I;
  BOOLEAN  Ok;

  if ((gHvDisk.Ready == 0) || (Sectors == 0) || (Sectors > HV_DISK_MAX_SECTORS)) {
    return FALSE;
  }

  XmmSave (Xmm);
  if (Write) {
    for (I = 0; I < (UINTN)Sectors * HV_DISK_SECTOR; I++) {
      B[I] = Data[I];
    }

    for (Index = 0; (gHvDisk.Plain == 0) && (Index < Sectors); Index++) {
      Ps4XtsSector (&gHvDisk.Xts, gHvDisk.IvOffset + Part + Index, B + Index * HV_DISK_SECTOR, TRUE);
    }

    Ok = AhciCommand (ATA_WRITE_DMA_EXT, gHvDisk.PartStart + Part, Sectors, gHvDisk.Bounce, Sectors * HV_DISK_SECTOR, TRUE);
  } else {
    Ok = AhciCommand (ATA_READ_DMA_EXT, gHvDisk.PartStart + Part, Sectors, gHvDisk.Bounce, Sectors * HV_DISK_SECTOR, FALSE);
    for (Index = 0; Ok && (gHvDisk.Plain == 0) && (Index < Sectors); Index++) {
      Ps4XtsSector (&gHvDisk.Xts, gHvDisk.IvOffset + Part + Index, B + Index * HV_DISK_SECTOR, FALSE);
    }

    for (I = 0; Ok && (I < (UINTN)Sectors * HV_DISK_SECTOR); I++) {
      Data[I] = B[I];
    }
  }

  XmmRestore (Xmm);
  return Ok;
}

BOOLEAN
HvDiskFlush (
  VOID
  )
{
  if (gHvDisk.Ready == 0) {
    return FALSE;
  }

  return AhciCommand (ATA_FLUSH_CACHE_EXT, 0, 0, 0, 0, FALSE);
}

//
// Asynchronous requests: started here, finished by HvDiskPoll when the port
// says so (its interrupt, see HvDiskIrqOn; or a poll).  Host rules as above.
//

/** The port's own interrupts on: a command that ends raises the function's line. **/
VOID
HvDiskIrqOn (
  VOID
  )
{
  UINT64  Port = gHvDisk.Abar + PORT_BASE;

  Wr (Port + P_IS, 0xFFFFFFFF);
  Wr (gHvDisk.Abar + 0x08, 0xFFFFFFFF);
  // D2H register FIS, PIO setup, DMA setup, set device bits; task file error and the fatal ones
  Wr (Port + P_IE, BIT0 | BIT1 | BIT2 | BIT3 | BIT27 | BIT28 | BIT29 | BIT30);
  Wr (gHvDisk.Abar + 0x04, Rd (gHvDisk.Abar + 0x04) | BIT1);         // GHC.IE
}

/** Start the next ATA command of the request in mAsync.  FALSE: outside the extent map. **/
STATIC
BOOLEAN
AsyncRun (
  VOID
  )
{
  CONST PS4_IMG_EXTENT  *Ext;
  UINT64                Off;
  UINT32                Index;

  mAsync.Deadline = Tsc () + 30000 * TSC_PER_MS;
  if (mAsync.Flush != 0) {
    AhciIssue (ATA_FLUSH_CACHE_EXT, 0, 0, 0, 0, FALSE);
    return TRUE;
  }

  Ext = FindExtent (mAsync.Lba);
  Off = mAsync.Lba - Ext->Start;
  if ((mAsync.Lba < Ext->Start) || (Off >= Ext->Count)) {
    return FALSE;                               // outside the map: never guess
  }

  mAsync.Run  = (UINT32)MIN ((UINT64)mAsync.Sectors, Ext->Count - Off);
  mAsync.Part = Ext->Sector + Off;
  if (mAsync.Write != 0) {
    UINT8  Xmm[32];

    XmmSave (Xmm);
    for (Index = 0; (gHvDisk.Plain == 0) && (Index < mAsync.Run); Index++) {
      Ps4XtsSector (&gHvDisk.Xts, gHvDisk.IvOffset + mAsync.Part + Index, (UINT8 *)(UINTN)mAsync.Buffer + Index * HV_DISK_SECTOR, TRUE);
    }

    XmmRestore (Xmm);
  }

  AhciIssue (
    (mAsync.Write != 0) ? ATA_WRITE_DMA_EXT : ATA_READ_DMA_EXT,
    gHvDisk.PartStart + mAsync.Part,
    mAsync.Run,
    mAsync.Buffer,
    mAsync.Run * HV_DISK_SECTOR,
    mAsync.Write != 0
    );
  return TRUE;
}

BOOLEAN
HvDiskBegin (
  IN UINT64   Lba,
  IN UINT32   Sectors,
  IN BOOLEAN  Write
  )
{
  if ((mAsync.Busy != 0) || (gHvDisk.Ready == 0) || (Sectors == 0) || (Sectors > HV_DISK_MAX_SECTORS) ||
      (Lba >= gHvDisk.Sectors) || (Sectors > gHvDisk.Sectors - Lba) ||
      (Write && (gHvDisk.Writable == 0)))
  {
    return FALSE;
  }

  mAsync.Flush   = 0;
  mAsync.Write   = Write ? 1 : 0;
  mAsync.Lba     = Lba;
  mAsync.Sectors = Sectors;
  mAsync.Buffer  = gHvDisk.Bounce;
  if (!AsyncRun ()) {
    return FALSE;
  }

  mAsync.Busy = 1;
  return TRUE;
}

BOOLEAN
HvDiskBeginFlush (
  VOID
  )
{
  if ((mAsync.Busy != 0) || (gHvDisk.Ready == 0)) {
    return FALSE;
  }

  mAsync.Flush = 1;
  AsyncRun ();
  mAsync.Busy = 1;
  return TRUE;
}

/**
  Look at the port.  *Raised: it had interrupt status (acknowledged here: the
  function's line falls again).  Returns 0 while the request runs or when
  there is none, 1 when it ended well (a read is plaintext in the bounce
  buffer), -1 when it failed.
**/
INTN
HvDiskPoll (
  OUT BOOLEAN  *Raised
  )
{
  UINT64   Port = gHvDisk.Abar + PORT_BASE;
  UINT32   Is;
  UINT32   Index;
  BOOLEAN  Ok;

  *Raised = FALSE;
  if (gHvDisk.Ready == 0) {
    return 0;
  }

  Is = Rd (Port + P_IS);
  if (Is != 0) {
    Wr (Port + P_IS, Is);
    Wr (gHvDisk.Abar + 0x08, 0xFFFFFFFF);
    *Raised = TRUE;
  }

  if (mAsync.Busy == 0) {
    return 0;
  }

  if (((Rd (Port + P_CI) & 1) != 0) && ((Is & IS_TFES) == 0) && (Tsc () <= mAsync.Deadline)) {
    return 0;                                   // still running
  }

  Ok = AhciResult (Is);
  if (Ok && (mAsync.Flush == 0)) {
    if (mAsync.Write == 0) {
      UINT8  Xmm[32];

      XmmSave (Xmm);
      for (Index = 0; (gHvDisk.Plain == 0) && (Index < mAsync.Run); Index++) {
        Ps4XtsSector (&gHvDisk.Xts, gHvDisk.IvOffset + mAsync.Part + Index, (UINT8 *)(UINTN)mAsync.Buffer + Index * HV_DISK_SECTOR, FALSE);
      }

      XmmRestore (Xmm);
    }

    mAsync.Lba     += mAsync.Run;
    mAsync.Sectors -= mAsync.Run;
    mAsync.Buffer  += (UINT64)mAsync.Run * HV_DISK_SECTOR;
    if (mAsync.Sectors > 0) {
      if (AsyncRun ()) {
        return 0;                               // the next extent's command is on its way
      }

      Ok = FALSE;
    }
  }

  mAsync.Busy = 0;
  return Ok ? 1 : -1;
}

/** One line about the port and the asynchronous request (diagnostics). **/
VOID
HvDiskDump (
  VOID
  )
{
  UINT64  Port = gHvDisk.Abar + PORT_BASE;

  HvPuts ("disk busy ");
  HvPutHex (mAsync.Busy, 1);
  HvPuts (" left ");
  HvPutHex (mAsync.Sectors, 3);
  HvPuts (" CI ");
  HvPutHex (Rd (Port + P_CI), 8);
  HvPuts (" IS ");
  HvPutHex (Rd (Port + P_IS), 8);
  HvPuts (" IE ");
  HvPutHex (Rd (Port + P_IE), 8);
  HvPuts (" TFD ");
  HvPutHex (Rd (Port + P_TFD), 4);
  HvPuts (" GHC ");
  HvPutHex (Rd (gHvDisk.Abar + 0x04), 8);
  HvPuts (" HBA IS ");
  HvPutHex (Rd (gHvDisk.Abar + 0x08), 8);
  HvPutc ('\n');
}
