/** @file
  Ps4HvDxe: a virtual NVMe controller for the guest.

  The image disk (a file on the encrypted user partition, see HvDisk.c)
  cannot be given to an OS as hardware.  The guest gets an NVMe controller
  instead - 00:10.0, class 01/08/02, one namespace - that exists only here:
  its configuration space is answered from a table, its register page is
  never mapped (every access exits), and a write to a submission queue
  doorbell runs the queued commands to completion before the guest
  continues.  The OS's stock NVMe driver does the rest.

  Deliberately small: NVMe 1.2, the admin queue and one I/O queue pair,
  4 KiB pages, 128 KiB per command, a single MSI message.  Completion is
  signalled by sending the guest's MSI vector as an IPI from the host, so it
  arrives through the real local APIC like any other interrupt.

  Runs on the host side (HvExit.c rules).  All vCPUs can get here at once:
  one lock around the controller state.

  Two ways to run the I/O queue (issue #29):
  - synchronous (hv.iocore=off, and always for the admin queue): the
    doorbell exit runs the queued commands to completion, with the vCPU's
    interrupts held for the whole disk access;
  - dedicated I/O core (hv.iocore=on): one CPU that the OS never sees
    (removed from the MADT) loops in HvIoCoreMain.  The doorbell exit only
    records the new tail.  The I/O core takes one command at a time under
    the lock, runs it with the lock released, and posts the completion and
    the MSI (as an IPI to the guest's destination) under the lock again, so
    a vCPU never waits for the disk.
  - disk NMI (hv.disknmi=on, issue #31): no CPU is kept from the OS.  The
    doorbell exit starts the first queued command on the AHCI port and
    returns; the port's completion interrupt arrives as an NMI, the CPU that
    takes it (an exit, HvExit.c) posts the completion, sends the MSI and
    starts the next command.  One command on the disk at a time, as before.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "HvDisk.h"
#include "HvTpm.h"

#define V_EXITINFO1  0x078
#define V_RAX        0x5F8
#define LAPIC        0xFEE00000ULL
#define RAM_TOP      0x400000000ULL              // host tables map 0-16 GiB: guest buffers must be below

#define NVME_QUEUES  2                           // 0 = admin, 1 = I/O
#define PAGE         4096

// status codes (generic command status)
#define SC_SUCCESS          0x00
#define SC_INVALID_OPCODE   0x01
#define SC_INVALID_FIELD    0x02
#define SC_DATA_XFER_ERROR  0x04
#define SC_INTERNAL         0x06
#define SC_INVALID_NS       0x0B
#define SC_LBA_RANGE        0x80
#define SC_NO_COMPLETION    0xFFFF               // asynchronous event request: stays outstanding

typedef struct {
  UINT64    Base;
  UINT32    Entries;
  UINT32    Head;
  UINT32    Tail;
  UINT32    Phase;                               // completion queue: current phase bit
  UINT16    CqId;                                // submission queue: where completions go
  UINT8     Valid;
  UINT8     IntEn;
} NVME_QUEUE;

typedef struct {
  volatile UINT32    Lock;
  UINT32             Cc;
  UINT32             Csts;
  UINT32             Aqa;
  UINT32             IntMask;
  UINT64             Asq;
  UINT64             Acq;
  NVME_QUEUE         Sq[NVME_QUEUES];
  NVME_QUEUE         Cq[NVME_QUEUES];
  UINT32             Raise;                      // a completion was posted: interrupt due
  UINT32             Logged;
  UINT32             FailLogged;
  UINT64             Reads;                      // I/O statistics
  UINT64             Writes;
  UINT64             Failures;
  UINT32             Traced;
  UINT32             Gen;                        // bumped by a reset / queue deletion: drops in-flight completions
  UINT32             InFlight;                   // I/O core: a command is being executed
  UINT32             Shn;                        // shutdown notification seen
  UINT32             Runner;                     // synchronous mode: a vCPU is draining the I/O queue (lock released)
  UINT64             SubmitTsc[256];             // I/O queue: when each slot was rung (latency)
  UINT8              Cfg[256];                   // PCI configuration space
  UINT8              Page[PAGE];                 // scratch for identify / log pages
} NVME_STATE;

STATIC NVME_STATE  mNvme;

UINT32           gHvDiskNmi;

// hv.disknmi: the command that is on the disk
STATIC struct {
  UINT32    C[16];
  UINT32    Slot;
  UINT32    Gen;
  UINT64    Watch;                               // when HvNvmeWatch looks, if no NMI came
  UINT64    Swallow;                             // an NMI until then belongs to a completion already taken
  UINT32    Lost;
  UINT32    Bell;                                // diagnostics: the last I/O tail doorbell as written, how many,
  UINT32    Bells;
  UINT32    Nmis;                                // the disk's NMIs, the guest's own
  UINT32    Passed;
  UINT32    Ring[8][2];                          // the last register writes: offset, value
  UINT32    RingAt;
} mA;

UINT32           gHvIoCoreApic = 0xFF;
volatile UINT32  gHvIoCoreRunning;

#define CFG_MSI      0x40                        // MSI capability: control +2, address +4/+8, data +12

STATIC
VOID
Lock (
  VOID
  )
{
  UINT64  T0;

  if (__sync_lock_test_and_set (&mNvme.Lock, 1) == 0) {
    return;
  }

  T0 = HvTsc ();
  while (__sync_lock_test_and_set (&mNvme.Lock, 1) != 0) {
    __asm__ __volatile__ ("pause");
    HvSpinCheck ();
  }

  HvStatLockWait (HvTsc () - T0);
}

STATIC
VOID
Unlock (
  VOID
  )
{
  __sync_lock_release (&mNvme.Lock);
}

STATIC
VOID
Copy (
  OUT VOID        *Dst,
  IN  CONST VOID  *Src,
  IN  UINTN       Len
  )
{
  __asm__ __volatile__ ("rep movsb" : "+D" (Dst), "+S" (Src), "+c" (Len) : : "memory");
}

STATIC
VOID
Zero (
  OUT VOID   *Dst,
  IN  UINTN  Len
  )
{
  __asm__ __volatile__ ("rep stosb" : "+D" (Dst), "+c" (Len) : "a" (0) : "memory");
}

STATIC
VOID
PutLe (
  OUT UINT8   *P,
  IN  UINT64  V,
  IN  UINTN   Bytes
  )
{
  while (Bytes-- > 0) {
    *P++ = (UINT8)V;
    V  >>= 8;
  }
}

/** Bring-up trace (to be removed): what the OS driver does to the controller. **/
STATIC
VOID
Trace (
  IN CONST CHAR8  *What,
  IN UINT32       Offset,
  IN UINT64       Value,
  IN UINTN        Size
  )
{
  if (mNvme.Traced >= 120) {
    return;
  }

  mNvme.Traced++;
  HvPuts ("PS4HV nvme ");
  HvPuts (What);
  HvPutc (' ');
  HvPutHex (Offset, 4);
  HvPutc ('=');
  HvPutHex (Value, Size * 2);
  HvPutc ('\n');
}

STATIC
UINT32
Cfg32 (
  IN UINTN  Offset
  )
{
  return *(UINT32 *)(mNvme.Cfg + Offset);
}

VOID
HvNvmeInit (
  VOID
  )
{
  UINT8  *C = mNvme.Cfg;

  Zero (&mNvme, sizeof (mNvme));
  PutLe (C + 0x00, 0x4E56104D, 4);               // Sony vendor ID, device "NV"
  C[0x04] = 0x06;                                // memory decode + bus master on: a boot-configured device, whose BAR the OS keeps
  PutLe (C + 0x06, 0x0010, 2);                   // status: capability list
  PutLe (C + 0x08, 0x01080201, 4);               // class 01 (storage) 08 (NVM) 02 (NVMe), revision 1
  PutLe (C + 0x10, HV_NVME_GPA | 4, 4);          // BAR0: 64-bit memory
  PutLe (C + 0x2C, 0x4E56104D, 4);               // subsystem
  C[0x34]         = CFG_MSI;
  C[0x3C]         = 0xFF;                        // no interrupt line; pin 0: MSI only
  C[CFG_MSI]      = 0x05;                        // MSI, last capability
  C[CFG_MSI + 2]  = 0x80;                        // 64-bit address, one message
}

//
// PCI configuration space
//

VOID
EFIAPI
HvNvmeCfgIo (
  IN UINT8   *Vmcb,
  IN VOID    *Gprs,
  IN UINT32  Cf8
  )
{
  UINT64  Info  = *(UINT64 *)(Vmcb + V_EXITINFO1);
  UINTN   Size  = (UINTN)((Info >> 4) & 7);                       // 1, 2 or 4
  UINTN   Off   = (Cf8 & 0xFC) + (UINTN)(((Info >> 16) & 0xFFFF) - 0xCFC);
  UINT64  *Rax  = (UINT64 *)(Vmcb + V_RAX);
  UINT32  V;
  UINTN   Index;

  if (((Cf8 >> 8) & 7) != 0) {                                    // only function 0 exists
    if ((Info & 1) != 0) {
      *Rax = (Size == 4) ? 0xFFFFFFFFULL : ((*Rax & ~(UINT64)((1ULL << (Size * 8)) - 1)) | ((1ULL << (Size * 8)) - 1));
    }

    return;
  }

  Lock ();
  if ((Info & 1) != 0) {                                          // IN
    V = 0;
    for (Index = 0; Index < Size; Index++) {
      V |= (UINT32)mNvme.Cfg[(Off + Index) & 0xFF] << (Index * 8);
    }

    if (Size == 4) {
      *Rax = V;                                                   // 32-bit result zero-extends
    } else {
      *Rax = (*Rax & ~(UINT64)((1ULL << (Size * 8)) - 1)) | V;
    }
  } else {                                                        // OUT
    V = (UINT32)*Rax;
    Trace ("cfg W", (UINT32)Off, V & (UINT32)((Size == 4) ? 0xFFFFFFFFULL : ((1ULL << (Size * 8)) - 1)), Size);
    for (Index = 0; Index < Size; Index++) {
      UINTN  Reg = (Off + Index) & 0xFF;
      UINT8  B   = (UINT8)(V >> (Index * 8));

      if (Reg == 0x04) {
        mNvme.Cfg[Reg] = B & 0x06;                                // memory space, bus master
      } else if (Reg == 0x05) {
        mNvme.Cfg[Reg] = B & 0x04;                                // INTx disable
      } else if ((Reg >= 0x10) && (Reg < 0x18)) {
        // BAR0/BAR1 stay where they are; an all-ones write is a sizing probe
        // and reads back as the size mask until the next write
        UINT32  Fixed = (Reg < 0x14) ? ((UINT32)HV_NVME_GPA | 4) : 0;
        UINT32  Mask  = (Reg < 0x14) ? (~(UINT32)(HV_NVME_SIZE - 1) | 4) : 0xFFFFFFFF;
        UINTN   Byte  = Reg & 3;

        mNvme.Cfg[Reg] = (UINT8)(((B == 0xFF) ? Mask : Fixed) >> (Byte * 8));
        if ((Size == 4) && (Reg == 0x10) && (V != 0xFFFFFFFF) && ((V & ~0xFU) != (UINT32)HV_NVME_GPA)) {
          HvPuts ("PS4HV nvme: the OS wants BAR0 at ");
          HvPutHex (V, 8);
          HvPuts (", it stays at ");
          HvPutHex (HV_NVME_GPA, 8);
          HvPutc ('\n');
        }
      } else if (Reg == CFG_MSI + 2) {
        mNvme.Cfg[Reg] = 0x80 | (B & 0x01);                       // MSI enable
      } else if ((Reg >= CFG_MSI + 4) && (Reg < CFG_MSI + 14)) {
        mNvme.Cfg[Reg] = B;                                       // message address, data
      } else if (Reg == 0x3C) {
        mNvme.Cfg[Reg] = B;
      }
    }
  }

  Unlock ();
}

//
// Guest memory
//

STATIC
BOOLEAN
GuestOk (
  IN UINT64  Addr,
  IN UINT64  Len
  )
{
  return (Addr != 0) && (Addr < RAM_TOP) && (Len <= RAM_TOP - Addr);
}

/** Copy Len bytes between Buffer and the pages a command's PRP1/PRP2 describe. **/
STATIC
BOOLEAN
PrpCopy (
  IN UINT64   Prp1,
  IN UINT64   Prp2,
  IN UINT8    *Buffer,
  IN UINT32   Len,
  IN BOOLEAN  ToGuest
  )
{
  UINT64  Addr = Prp1;
  UINT32  Run  = MIN (Len, PAGE - (UINT32)(Prp1 & (PAGE - 1)));
  UINT64  List = 0;
  UINT32  Slot = 0;

  for ( ; ; ) {
    if (!GuestOk (Addr, Run)) {
      return FALSE;
    }

    if (ToGuest) {
      Copy ((VOID *)(UINTN)Addr, Buffer, Run);
    } else {
      Copy (Buffer, (VOID *)(UINTN)Addr, Run);
    }

    Buffer += Run;
    Len    -= Run;
    if (Len == 0) {
      return TRUE;
    }

    if (List == 0) {
      if (Len <= PAGE) {
        Addr = Prp2 & ~(UINT64)(PAGE - 1);                        // PRP2 is the second page
        Run  = Len;
        continue;
      }

      List = Prp2 & ~(UINT64)7;                                   // PRP2 points to a list
      Slot = (UINT32)((List & (PAGE - 1)) / 8);
      List &= ~(UINT64)(PAGE - 1);
    }

    if (!GuestOk (List, PAGE)) {
      return FALSE;
    }

    if ((Slot == PAGE / 8 - 1) && (Len > PAGE)) {                 // last slot chains to the next list page
      List = ((UINT64 *)(UINTN)List)[Slot] & ~(UINT64)(PAGE - 1);
      Slot = 0;
      if (!GuestOk (List, PAGE)) {
        return FALSE;
      }
    }

    Addr = ((UINT64 *)(UINTN)List)[Slot++] & ~(UINT64)(PAGE - 1);
    Run  = MIN (Len, PAGE);
  }
}

//
// Commands
//

STATIC
VOID
Complete (
  IN NVME_QUEUE  *Sq,
  IN UINT16      SqId,
  IN UINT16      Cid,
  IN UINT32      Result,
  IN UINT16      Status
  )
{
  NVME_QUEUE       *Cq = &mNvme.Cq[Sq->CqId];
  volatile UINT32  *E;

  if ((Cq->Valid == 0) || !GuestOk (Cq->Base, (UINT64)Cq->Entries * 16)) {
    return;
  }

  E    = (volatile UINT32 *)(UINTN)(Cq->Base + (UINT64)Cq->Tail * 16);
  E[0] = Result;
  E[1] = 0;
  E[2] = Sq->Head | ((UINT32)SqId << 16);
  E[3] = Cid | (Cq->Phase << 16) | ((UINT32)Status << 17);       // the phase bit goes in last
  if (++Cq->Tail == Cq->Entries) {
    Cq->Tail   = 0;
    Cq->Phase ^= 1;
  }

  if (Cq->IntEn != 0) {
    mNvme.Raise = 1;
  }
}

STATIC
VOID
IdentifyController (
  OUT UINT8  *D
  )
{
  Zero (D, PAGE);
  PutLe (D + 0, 0x104D, 2);                      // VID
  PutLe (D + 2, 0x104D, 2);                      // SSVID
  Copy (D + 4, "PS4IMG0000000001    ", 20);                           // serial number
  Copy (D + 24, "PS4 UEFI image disk                     ", 40);       // model
  Copy (D + 64, "1.0     ", 8);                                        // firmware revision
  D[77] = 5;                                     // MDTS: 2^5 pages = 128 KiB
  PutLe (D + 80, 0x00010200, 4);                 // version 1.2
  D[512] = 0x66;                                 // submission queue entry: 64 bytes
  D[513] = 0x44;                                 // completion queue entry: 16 bytes
  PutLe (D + 516, 1, 4);                         // one namespace
  D[525] = 1;                                    // volatile write cache: the OS sends Flush
}

STATIC
VOID
IdentifyNamespace (
  OUT UINT8  *D
  )
{
  Zero (D, PAGE);
  PutLe (D + 0, gHvDisk.Sectors, 8);             // NSZE
  PutLe (D + 8, gHvDisk.Sectors, 8);             // NCAP
  PutLe (D + 16, gHvDisk.Sectors, 8);            // NUSE
  D[130] = 9;                                    // LBA format 0: 512 bytes
}

/** Admin command; returns the status, *Result goes to completion DW0. **/
STATIC
UINT16
AdminCommand (
  IN  CONST UINT32  *C,
  OUT UINT32        *Result
  )
{
  UINT8   Op   = (UINT8)C[0];
  UINT32  Nsid = C[1];
  UINT64  Prp1 = C[6] | ((UINT64)C[7] << 32);
  UINT64  Prp2 = C[8] | ((UINT64)C[9] << 32);
  UINT32  Qid  = C[10] & 0xFFFF;
  UINT32  Qsz  = (C[10] >> 16) + 1;

  switch (Op) {
    case 0x06:                                   // Identify
      switch (C[10] & 0xFF) {
        case 0x00:
          if (Nsid != 1) {
            return SC_INVALID_NS;
          }

          IdentifyNamespace (mNvme.Page);
          break;
        case 0x01:
          IdentifyController (mNvme.Page);
          break;
        case 0x02:                               // active namespace IDs greater than Nsid
          Zero (mNvme.Page, PAGE);
          if (Nsid == 0) {
            PutLe (mNvme.Page, 1, 4);
          }

          break;
        default:
          return SC_INVALID_FIELD;
      }

      return PrpCopy (Prp1, Prp2, mNvme.Page, PAGE, TRUE) ? SC_SUCCESS : SC_DATA_XFER_ERROR;

    case 0x02:                                   // Get Log Page: nothing to report
    {
      UINT32  Len = ((C[10] >> 16) + 1) * 4;

      Zero (mNvme.Page, PAGE);
      return PrpCopy (Prp1, Prp2, mNvme.Page, MIN (Len, PAGE), TRUE) ? SC_SUCCESS : SC_DATA_XFER_ERROR;
    }

    case 0x09:                                   // Set Features
      if ((C[10] & 0xFF) == 0x07) {
        *Result = 0;                             // number of queues: 1 submission, 1 completion (0-based)
      }

      return SC_SUCCESS;

    case 0x0A:                                   // Get Features
      *Result = 0;
      return SC_SUCCESS;

    case 0x05:                                   // Create I/O Completion Queue
      if ((Qid == 0) || (Qid >= NVME_QUEUES) || (Qsz < 2) || !GuestOk (Prp1, (UINT64)Qsz * 16)) {
        return SC_INVALID_FIELD;
      }

      Zero (&mNvme.Cq[Qid], sizeof (NVME_QUEUE));
      mNvme.Cq[Qid].Base    = Prp1 & ~(UINT64)(PAGE - 1);
      mNvme.Cq[Qid].Entries = Qsz;
      mNvme.Cq[Qid].Phase   = 1;
      mNvme.Cq[Qid].IntEn   = (UINT8)((C[11] >> 1) & 1);
      mNvme.Cq[Qid].Valid   = 1;
      return SC_SUCCESS;

    case 0x01:                                   // Create I/O Submission Queue
      if ((Qid == 0) || (Qid >= NVME_QUEUES) || (Qsz < 2) || !GuestOk (Prp1, (UINT64)Qsz * 64) ||
          ((C[11] >> 16) >= NVME_QUEUES) || (mNvme.Cq[C[11] >> 16].Valid == 0))
      {
        return SC_INVALID_FIELD;
      }

      Zero (&mNvme.Sq[Qid], sizeof (NVME_QUEUE));
      mNvme.Sq[Qid].Base    = Prp1 & ~(UINT64)(PAGE - 1);
      mNvme.Sq[Qid].Entries = Qsz;
      mNvme.Sq[Qid].CqId    = (UINT16)(C[11] >> 16);
      mNvme.Sq[Qid].Valid   = 1;
      return SC_SUCCESS;

    case 0x00:                                   // Delete I/O Submission Queue
    case 0x04:                                   // Delete I/O Completion Queue
      if ((Qid == 0) || (Qid >= NVME_QUEUES)) {
        return SC_INVALID_FIELD;
      }

      mNvme.Gen++;
      if (Op == 0x00) {
        mNvme.Sq[Qid].Valid = 0;
      } else {
        mNvme.Cq[Qid].Valid = 0;
      }

      return SC_SUCCESS;

    case 0x08:                                   // Abort
      // the OS gave up waiting for a command: say where the queue stands
      HvPuts ("PS4HV nvme: abort of cid ");
      HvPutHex (C[10] >> 16, 4);
      HvPuts (" - sq ");
      HvPutHex (mNvme.Sq[1].Head, 3);
      HvPutc ('/');
      HvPutHex (mNvme.Sq[1].Tail, 3);
      HvPuts (" cq ");
      HvPutHex (mNvme.Cq[1].Head, 3);
      HvPutc ('/');
      HvPutHex (mNvme.Cq[1].Tail, 3);
      HvPuts (" in flight ");
      HvPutHex (mNvme.InFlight, 1);
      HvPuts (" cid ");
      HvPutHex (mA.C[0] >> 16, 4);
      HvPuts (" bell ");
      HvPutHex (mA.Bell, 4);
      HvPuts (" #");
      HvPutHex (mA.Bells, 6);
      HvPuts (" nmi ");
      HvPutHex (mA.Nmis, 6);
      HvPutc ('+');
      HvPutHex (mA.Passed, 4);
      HvPuts (" lost ");
      HvPutHex (mA.Lost, 4);
      HvPuts (" msi ");
      HvPutHex (Cfg32 (CFG_MSI + 4), 8);
      HvPutc ('/');
      HvPutHex (Cfg32 (CFG_MSI + 12), 4);
      HvPuts (" writes");
      {
        UINT32  K;

        for (K = 0; K < 8; K++) {
          HvPutc (' ');
          HvPutHex (mA.Ring[(mA.RingAt + K) & 7][0], 4);
          HvPutc ('=');
          HvPutHex (mA.Ring[(mA.RingAt + K) & 7][1], 4);
        }

        HvPuts (" next sqe cid");
        for (K = 0; K < 3; K++) {
          HvPutc (' ');
          HvPutHex (*(UINT32 *)(UINTN)(mNvme.Sq[1].Base + (UINT64)((mNvme.Sq[1].Tail + K) % mNvme.Sq[1].Entries) * 64) >> 16, 4);
        }
      }

      HvPuts (" intmask ");
      HvPutHex (mNvme.IntMask, 1);
      HvPutc (' ');
      HvDiskDump ();
      *Result = 1;                               // not aborted: everything completes at once
      return SC_SUCCESS;

    case 0x0C:                                   // Asynchronous Event Request: nothing ever happens
      return SC_NO_COMPLETION;

    default:
      return SC_INVALID_OPCODE;
  }
}

STATIC
UINT16
IoCommand (
  IN CONST UINT32  *C
  )
{
  UINT8    Op      = (UINT8)C[0];
  UINT64   Prp1    = C[6] | ((UINT64)C[7] << 32);
  UINT64   Prp2    = C[8] | ((UINT64)C[9] << 32);
  UINT64   Lba     = C[10] | ((UINT64)C[11] << 32);
  UINT32   Sectors = (C[12] & 0xFFFF) + 1;
  UINT8    *Bounce = (UINT8 *)(UINTN)gHvDisk.Bounce;

  if (C[1] != 1) {
    return SC_INVALID_NS;
  }

  switch (Op) {
    case 0x00:                                   // Flush
      return HvDiskFlush () ? SC_SUCCESS : SC_INTERNAL;

    case 0x02:                                   // Read
    case 0x01:                                   // Write
      if ((Lba >= gHvDisk.Sectors) || (Sectors > gHvDisk.Sectors - Lba)) {
        return SC_LBA_RANGE;
      }

      if (Sectors > HV_DISK_MAX_SECTORS) {
        return SC_INVALID_FIELD;                 // beyond the advertised MDTS
      }

      if (Op == 0x02) {
        if (!HvDiskRw (Lba, Sectors, FALSE)) {
          return SC_INTERNAL;
        }

        return PrpCopy (Prp1, Prp2, Bounce, Sectors * HV_DISK_SECTOR, TRUE) ? SC_SUCCESS : SC_DATA_XFER_ERROR;
      }

      if (!PrpCopy (Prp1, Prp2, Bounce, Sectors * HV_DISK_SECTOR, FALSE)) {
        return SC_DATA_XFER_ERROR;
      }

      return HvDiskRw (Lba, Sectors, TRUE) ? SC_SUCCESS : SC_INTERNAL;

    case 0x09:                                   // Dataset Management (trim): nothing to do
      return SC_SUCCESS;

    default:
      return SC_INVALID_OPCODE;
  }
}

STATIC VOID Account (IN UINT16 SqId, IN CONST UINT32 *C, IN UINT16 Status);
STATIC VOID AsyncStart (VOID);
STATIC VOID RaiseInterrupt (VOID);

/**
  Lock held (and held again on return).  Synchronous mode, I/O queue: the
  disk runs with the lock released, so the other vCPUs (CQ head doorbells,
  register reads, further SQ tail doorbells) never wait behind a disk access
  - they used to spin for up to 200 ms, seconds in total per minute, and
  Windows stuttered.  One vCPU at a time drains the queue (Runner); a vCPU
  that rings while one is at it only records the tail and returns.  Each
  completion is posted, and its interrupt sent, as soon as it is done.
**/
STATIC
VOID
RunIoQueue (
  VOID
  )
{
  NVME_QUEUE  *Sq = &mNvme.Sq[1];

  if (mNvme.Runner != 0) {
    return;                                      // the runner picks the new tail up
  }

  mNvme.Runner = 1;
  while (((mNvme.Csts & 1) != 0) && (Sq->Valid != 0) && (Sq->Head != Sq->Tail) &&
         GuestOk (Sq->Base, (UINT64)Sq->Entries * 64))
  {
    UINT32  C[16];
    UINT32  Gen = mNvme.Gen;
    UINT64  T0;
    UINT16  Status;

    Copy (C, (VOID *)(UINTN)(Sq->Base + (UINT64)Sq->Head * 64), sizeof (C));
    if (++Sq->Head == Sq->Entries) {
      Sq->Head = 0;
    }

    mNvme.InFlight = 1;
    Unlock ();
    T0     = HvTsc ();
    Status = IoCommand (C);                      // the disk, without the lock
    HvStatNvmeCmd (HvTsc () - T0);
    Lock ();
    mNvme.InFlight = 0;
    if (Gen == mNvme.Gen) {                      // else: reset or queue deleted meanwhile
      Account (1, C, Status);
      Complete (Sq, 1, (UINT16)(C[0] >> 16), 0, Status);
      if (mNvme.Raise != 0) {
        RaiseInterrupt ();
      }
    }
  }

  // the disk is idle and ours: write back the firmware TPM's NV if it changed
  HvTpmNvFlush ();
  mNvme.Runner = 0;
}

/** The guest moved a submission queue's tail: run what it queued. **/
STATIC
VOID
RunQueue (
  IN UINT16  SqId,
  IN UINT32  NewTail
  )
{
  NVME_QUEUE  *Sq = &mNvme.Sq[SqId];

  if ((Sq->Valid == 0) || (NewTail >= Sq->Entries) || !GuestOk (Sq->Base, (UINT64)Sq->Entries * 64)) {
    return;
  }

  Sq->Tail = NewTail;
  if (SqId != 0) {
    RunIoQueue ();
    return;
  }

  while (Sq->Head != Sq->Tail) {
    UINT32  C[16];
    UINT32  Result = 0;
    UINT16  Status;

    Copy (C, (VOID *)(UINTN)(Sq->Base + (UINT64)Sq->Head * 64), sizeof (C));
    if (++Sq->Head == Sq->Entries) {
      Sq->Head = 0;
    }

    if (SqId == 0) {
      Status = AdminCommand (C, &Result);
    } else {
      UINT64  T0 = HvTsc ();

      Status = IoCommand (C);
      HvStatNvmeCmd (HvTsc () - T0);
    }

    Account (SqId, C, Status);
    if (Status != SC_NO_COMPLETION) {
      Complete (Sq, SqId, (UINT16)(C[0] >> 16), Result, Status);
    }
  }

  // the disk is idle and ours: write back the firmware TPM's NV if it changed
  if (mNvme.Runner == 0) {
    HvTpmNvFlush ();
  }
}

/** Statistics and the bring-up / failure log of one command. **/
STATIC
VOID
Account (
  IN UINT16        SqId,
  IN CONST UINT32  *C,
  IN UINT16        Status
  )
{
  {
    if (SqId != 0) {
      if ((UINT8)C[0] == 0x02) {
        mNvme.Reads++;
      } else if ((UINT8)C[0] == 0x01) {
        mNvme.Writes++;
      }

      if (((mNvme.Reads + mNvme.Writes) & 0xFFFF) == 0) {         // a sign of life now and then
        HvPuts ("PS4HV nvme: ");
        HvPutHex (mNvme.Reads, 8);
        HvPuts (" reads ");
        HvPutHex (mNvme.Writes, 8);
        HvPuts (" writes ");
        HvPutHex (mNvme.Failures, 4);
        HvPuts (" failed\n");
      }
    }

    // bring-up: the admin dialogue (first 48), and every failure on any
    // queue with a budget of its own - a failed I/O must never go unseen
    if (((SqId == 0) && (mNvme.Logged < 48)) ||
        ((Status != SC_SUCCESS) && (Status != SC_NO_COMPLETION) && (mNvme.FailLogged < 200)))
    {
      if (SqId == 0) {
        mNvme.Logged++;
      }

      if ((Status != SC_SUCCESS) && (Status != SC_NO_COMPLETION)) {
        mNvme.FailLogged++;
        mNvme.Failures++;
      }

      HvPuts ("PS4HV nvme q");
      HvPutHex (SqId, 1);
      HvPuts (" op ");
      HvPutHex ((UINT8)C[0], 2);
      HvPuts (" cdw10 ");
      HvPutHex (C[10], 8);
      HvPuts (" cdw11 ");
      HvPutHex (C[11], 8);
      HvPuts (" cdw12 ");
      HvPutHex (C[12], 8);
      HvPuts (" prp ");
      HvPutHex (C[6] | ((UINT64)C[7] << 32), 12);
      HvPutc (' ');
      HvPutHex (C[8] | ((UINT64)C[9] << 32), 12);
      HvPuts (" -> ");
      HvPutHex (Status, 4);
      HvPutc ('\n');
    }
  }
}

/**
  Send the guest's MSI vector as an IPI: it then arrives through the real
  local APIC, with the priority and EOI behaviour the OS expects.
**/
STATIC
VOID
RaiseInterrupt (
  VOID
  )
{
  volatile UINT32  *Apic = (volatile UINT32 *)(UINTN)LAPIC;
  UINT32           Addr  = Cfg32 (CFG_MSI + 4);
  UINT32           Vec   = Cfg32 (CFG_MSI + 12) & 0xFF;
  UINT32           Icr2;
  UINTN            Spin;

  mNvme.Raise = 0;
  if (((mNvme.Cfg[CFG_MSI + 2] & 1) == 0) || ((mNvme.IntMask & 1) != 0) || (Vec < 0x10)) {
    return;                                      // the OS polls, or masked: the entry waits in the queue
  }

  for (Spin = 0; (Spin < 100000) && ((Apic[0x300 / 4] & BIT12) != 0); Spin++) {
  }

  // The destination register is the guest's too, and the disk's NMI can
  // stop the guest between its own two ICR writes: put its value back, or
  // the guest's IPI goes to our destination (seen: the OS waits for ever
  // for a CPU that never got its call).
  Icr2 = Apic[0x310 / 4];
  if (((Addr & BIT2) != 0) && ((gHvIoCoreRunning != 0) || (gHvDiskNmi != 0))) {
    // from the I/O core, which is in no logical set (or from whichever CPU
    // took the disk's NMI, which need not be in it): the lowest CPU of the
    // (flat) set by physical APIC ID, as the 14.x MSI remapping does (Hv.nasm)
    UINT32  Set = (Addr >> 12) & 0xFF;
    UINT32  Id  = 0;

    while ((Set != 0) && ((Set & 1) == 0)) {
      Set >>= 1;
      Id++;
    }

    Apic[0x310 / 4] = Id << 24;
    Apic[0x300 / 4] = Vec;
  } else if ((Addr & BIT2) != 0) {
    Apic[0x300 / 4] = Vec | BIT18;               // logical destination set: this CPU is in it - self
  } else {
    Apic[0x310 / 4] = ((Addr >> 12) & 0xFF) << 24;
    Apic[0x300 / 4] = Vec;                       // fixed, physical destination
  }

  for (Spin = 0; (Spin < 100000) && ((Apic[0x300 / 4] & BIT12) != 0); Spin++) {
  }

  Apic[0x310 / 4] = Icr2;
}

//
// hv.disknmi: the I/O queue, one command at a time, without waiting
//

/** Lock held.  Nothing on the disk: start the next queued command that needs it. **/
STATIC
VOID
AsyncStart (
  VOID
  )
{
  NVME_QUEUE  *Sq = &mNvme.Sq[1];

  while ((mNvme.InFlight == 0) && ((mNvme.Csts & 1) != 0) && (Sq->Valid != 0) && (Sq->Head != Sq->Tail) &&
         GuestOk (Sq->Base, (UINT64)Sq->Entries * 64))
  {
    UINT32   *C = mA.C;
    UINT8    Op;
    UINT64   Prp1, Prp2, Lba;
    UINT32   Sectors;
    UINT16   Status  = SC_SUCCESS;
    BOOLEAN  Started = FALSE;

    Copy (C, (VOID *)(UINTN)(Sq->Base + (UINT64)Sq->Head * 64), sizeof (mA.C));
    mA.Slot = Sq->Head;
    if (++Sq->Head == Sq->Entries) {
      Sq->Head = 0;
    }

    Op      = (UINT8)C[0];
    Prp1    = C[6] | ((UINT64)C[7] << 32);
    Prp2    = C[8] | ((UINT64)C[9] << 32);
    Lba     = C[10] | ((UINT64)C[11] << 32);
    Sectors = (C[12] & 0xFFFF) + 1;
    if (C[1] != 1) {
      Status = SC_INVALID_NS;
    } else if (Op == 0x00) {                     // Flush
      Started = HvDiskBeginFlush ();
      Status  = SC_INTERNAL;
    } else if ((Op == 0x01) || (Op == 0x02)) {   // Write, Read
      if ((Lba >= gHvDisk.Sectors) || (Sectors > gHvDisk.Sectors - Lba)) {
        Status = SC_LBA_RANGE;
      } else if (Sectors > HV_DISK_MAX_SECTORS) {
        Status = SC_INVALID_FIELD;
      } else if ((Op == 0x01) && !PrpCopy (Prp1, Prp2, (UINT8 *)(UINTN)gHvDisk.Bounce, Sectors * HV_DISK_SECTOR, FALSE)) {
        Status = SC_DATA_XFER_ERROR;
      } else {
        Started = HvDiskBegin (Lba, Sectors, Op == 0x01);
        Status  = SC_INTERNAL;
      }
    } else if (Op != 0x09) {                     // Dataset Management (trim): nothing to do
      Status = SC_INVALID_OPCODE;
    }

    if (Started) {
      mNvme.InFlight = 1;
      mA.Gen         = mNvme.Gen;
      mA.Watch       = HvTsc () + gHvTscPerSec / 10;
      return;
    }

    HvStatNvmeCmd (HvTsc () - mNvme.SubmitTsc[mA.Slot & 0xFF]);
    Account (1, C, Status);
    Complete (Sq, 1, (UINT16)(C[0] >> 16), 0, Status);
  }
}

/** Lock held.  The command on the disk has ended (HvDiskPoll said R = 1 or -1). **/
STATIC
VOID
AsyncFinish (
  IN INTN  R
  )
{
  UINT32  *C     = mA.C;
  UINT16  Status = (R > 0) ? SC_SUCCESS : SC_INTERNAL;

  if (mA.Gen == mNvme.Gen) {                     // else: reset or queue deleted meanwhile, nobody waits for it
    if ((R > 0) && ((UINT8)C[0] == 0x02) &&
        !PrpCopy (C[6] | ((UINT64)C[7] << 32), C[8] | ((UINT64)C[9] << 32), (UINT8 *)(UINTN)gHvDisk.Bounce,
           ((C[12] & 0xFFFF) + 1) * HV_DISK_SECTOR, TRUE))
    {
      Status = SC_DATA_XFER_ERROR;
    }

    HvStatNvmeCmd (HvTsc () - mNvme.SubmitTsc[mA.Slot & 0xFF]);
    Account (1, C, Status);
    Complete (&mNvme.Sq[1], 1, (UINT16)(C[0] >> 16), 0, Status);
  }

  mNvme.InFlight = 0;
  AsyncStart ();
}

/**
  An NMI was taken on this CPU (HvExit.c).  TRUE: it was the disk's, and is
  dealt with; FALSE: it is the guest's own (an NMI IPI of the OS).
**/
BOOLEAN
EFIAPI
HvNvmeNmi (
  VOID
  )
{
  BOOLEAN  Raised;
  BOOLEAN  Ours;
  INTN     R;

  Lock ();
  R    = HvDiskPoll (&Raised);
  Ours = Raised;
  if (R != 0) {
    AsyncFinish (R);
    Ours = TRUE;
  }

  if (!Ours && (mA.Swallow != 0)) {
    Ours       = (HvTsc () < mA.Swallow);
    mA.Swallow = 0;
  }

  if (mNvme.Raise != 0) {
    RaiseInterrupt ();
  }

  if (Ours) {
    mA.Nmis++;
  } else {
    mA.Passed++;
  }

  Unlock ();
  return Ours;
}

/**
  From the tail of every exit, any CPU: a command that has been on the disk
  for long without its NMI is looked at here, so a lost interrupt costs time
  and not the disk.
**/
VOID
HvNvmeWatch (
  VOID
  )
{
  BOOLEAN  Raised;
  INTN     R;

  if ((gHvDiskNmi == 0) || (mNvme.InFlight == 0) || (HvTsc () < mA.Watch)) {
    return;
  }

  if (__sync_lock_test_and_set (&mNvme.Lock, 1) != 0) {
    return;                                      // somebody is at it
  }

  if ((mNvme.InFlight != 0) && (HvTsc () >= mA.Watch)) {
    mA.Watch = HvTsc () + gHvTscPerSec / 10;
    R        = HvDiskPoll (&Raised);
    if (Raised) {
      mA.Swallow = HvTsc () + gHvTscPerSec / 5;  // its NMI may still be on the way
    }

    if (R != 0) {
      if (mA.Lost++ < 16) {
        HvPuts ("PS4HV nvme: a command ended without its NMI (watchdog)\n");
      }

#ifdef PS4_HV_QEMU
      HvDiskNmiRearm ();                         // the guest kernel switched the AHCI's MSI off when it found the device
#endif

      AsyncFinish (R);
      if (mNvme.Raise != 0) {
        RaiseInterrupt ();
      }
    }
  }

  Unlock ();
}

//
// Register page
//

STATIC
VOID
ControllerReset (
  VOID
  )
{
  Zero (mNvme.Sq, sizeof (mNvme.Sq));
  Zero (mNvme.Cq, sizeof (mNvme.Cq));
  mNvme.Csts    = 0;
  mNvme.IntMask = 0;
  mNvme.Raise   = 0;
  mNvme.Shn     = 0;
  mNvme.Gen++;
}

UINT64
HvNvmeMmioRead (
  IN UINT32  Offset,
  IN UINTN   Size
  )
{
  UINT64  V = 0;

  Lock ();
  switch (Offset & ~7U) {
    case 0x00:                                   // CAP: 256 entries, contiguous queues, 10 s timeout, NVM command set
      V = 0xFFULL | BIT16 | (20ULL << 24) | BIT37;
      break;
    case 0x08:                                   // VS (1.2), INTMS
      V = 0x00010200ULL | ((UINT64)mNvme.IntMask << 32);
      break;
    case 0x10:                                   // INTMC, CC
      V = mNvme.IntMask | ((UINT64)mNvme.Cc << 32);
      break;
    case 0x18:                                   // reserved, CSTS
      if (mNvme.Shn != 0) {
        // shutdown: complete only once the I/O core has nothing left
        BOOLEAN  Busy = (mNvme.InFlight != 0) || (mNvme.Sq[1].Valid && (mNvme.Sq[1].Head != mNvme.Sq[1].Tail));

        mNvme.Csts = (mNvme.Csts & ~0xCU) | (Busy ? 0x4 : 0x8);
      }

      V = (UINT64)mNvme.Csts << 32;
      break;
    case 0x20:                                   // NSSR, AQA
      V = (UINT64)mNvme.Aqa << 32;
      break;
    case 0x28:
      V = mNvme.Asq;
      break;
    case 0x30:
      V = mNvme.Acq;
      break;
    default:
      break;                                     // doorbells and the rest read as zero
  }

  V >>= (Offset & 7) * 8;
  V   = (Size >= 8) ? V : (V & ((1ULL << (Size * 8)) - 1));
  Trace ("R", Offset, V, Size);
  Unlock ();
  return V;
}

VOID
HvNvmeMmioWrite (
  IN UINT32  Offset,
  IN UINTN   Size,
  IN UINT64  Value
  )
{
  UINT32  V = (UINT32)Value;

  Lock ();
  Trace ("W", Offset, Value, Size);
  mA.Ring[mA.RingAt & 7][0] = Offset;
  mA.Ring[mA.RingAt & 7][1] = V;
  mA.RingAt++;
  if (Offset >= 0x1000) {                        // doorbells: SQ0 tail, CQ0 head, SQ1 tail, CQ1 head, ...
    UINT32  Index = (Offset - 0x1000) / 4;
    UINT32  Qid   = Index / 2;

    if (((mNvme.Csts & 1) != 0) && (Qid < NVME_QUEUES)) {
      if (((Index & 1) == 0) && (Qid != 0) && ((gHvIoCoreRunning != 0) || (gHvDiskNmi != 0))) {
        NVME_QUEUE  *Sq = &mNvme.Sq[Qid];
        UINT32      T   = V & 0xFFFF;

        mA.Bell = V;
        mA.Bells++;

        if ((Sq->Valid != 0) && (T < Sq->Entries) && (Sq->Entries <= 256)) {
          UINT64  Now = HvTsc ();
          UINT32  I;

          for (I = Sq->Tail; I != T; I = (I + 1 == Sq->Entries) ? 0 : I + 1) {
            mNvme.SubmitTsc[I] = Now;
          }

          Sq->Tail = T;                          // the I/O core takes it from here
          if (gHvDiskNmi != 0) {
            AsyncStart ();                       // ... or the disk, if it is idle
          }
        }
      } else if ((Index & 1) == 0) {
        RunQueue ((UINT16)Qid, V & 0xFFFF);
      } else if (mNvme.Cq[Qid].Valid != 0) {
        mNvme.Cq[Qid].Head = V & 0xFFFF;
      }
    }
  } else {
    switch (Offset) {
      case 0x0C:
        mNvme.IntMask |= V;                      // INTMS
        break;
      case 0x10:
        mNvme.IntMask &= ~V;                     // INTMC
        break;
      case 0x14:                                 // CC
        if (((V & 1) != 0) && ((mNvme.Cc & 1) == 0)) {
          ControllerReset ();
          mNvme.Sq[0].Base    = mNvme.Asq & ~(UINT64)(PAGE - 1);
          mNvme.Sq[0].Entries = (mNvme.Aqa & 0xFFF) + 1;
          mNvme.Sq[0].Valid   = 1;
          mNvme.Cq[0].Base    = mNvme.Acq & ~(UINT64)(PAGE - 1);
          mNvme.Cq[0].Entries = ((mNvme.Aqa >> 16) & 0xFFF) + 1;
          mNvme.Cq[0].Phase   = 1;
          mNvme.Cq[0].IntEn   = 1;
          mNvme.Cq[0].Valid   = 1;
          mNvme.Csts          = (gHvDisk.Ready != 0) ? 1 : 2;     // ready, or controller fatal without a disk
        } else if (((V & 1) == 0) && ((mNvme.Cc & 1) != 0)) {
          ControllerReset ();
        }

        if ((V & 0xC000) != 0) {
          mNvme.Csts |= 0x8;                     // shutdown notification: processing complete
          mNvme.Shn   = 1;                       // (CSTS read: "occurring" while the I/O core is busy)
        }

        mNvme.Cc = V;
        break;
      case 0x24:
        mNvme.Aqa = V;
        break;
      case 0x28:
        mNvme.Asq = (Size >= 8) ? Value : ((mNvme.Asq & 0xFFFFFFFF00000000ULL) | V);
        break;
      case 0x2C:
        mNvme.Asq = (mNvme.Asq & 0xFFFFFFFFULL) | ((UINT64)V << 32);
        break;
      case 0x30:
        mNvme.Acq = (Size >= 8) ? Value : ((mNvme.Acq & 0xFFFFFFFF00000000ULL) | V);
        break;
      case 0x34:
        mNvme.Acq = (mNvme.Acq & 0xFFFFFFFFULL) | ((UINT64)V << 32);
        break;
      default:
        break;
    }
  }

  if (mNvme.Raise != 0) {
    RaiseInterrupt ();
  }

  Unlock ();
}

/**
  The dedicated I/O core: an AP that the OS never starts (Hv.nasm HvApMain
  sends it here instead of parking it).  Interrupts off, GIF set (an INIT at
  warm reset still resets it); NMIs from the OS's "all but self" IPIs return
  at once (own IDT, Ps4HvDxe.c).  Never returns.
**/
VOID
EFIAPI
HvIoCoreMain (
  IN UINT64  Cpu
  )
{
  HvPuts ("PS4HV I/O core running on APIC ");
  HvPutHex (Cpu, 2);
  HvPutc ('\n');
  gHvIoCoreRunning = 1;

  for ( ; ; ) {
    NVME_QUEUE  *Sq = &mNvme.Sq[1];
    UINT32      C[16];
    UINT32      Gen, Slot;
    UINT16      Status;
    BOOLEAN     Have = FALSE;

    HvUartPump ();
    HvStatPoll ();
    if ((Sq->Head == Sq->Tail) || (Sq->Valid == 0)) {
      __asm__ __volatile__ ("pause");
      continue;
    }

    Lock ();
    if (((mNvme.Csts & 1) != 0) && (Sq->Valid != 0) && (Sq->Head != Sq->Tail) &&
        GuestOk (Sq->Base, (UINT64)Sq->Entries * 64))
    {
      Copy (C, (VOID *)(UINTN)(Sq->Base + (UINT64)Sq->Head * 64), sizeof (C));
      Slot = Sq->Head;
      if (++Sq->Head == Sq->Entries) {
        Sq->Head = 0;
      }

      Gen            = mNvme.Gen;
      mNvme.InFlight = 1;
      Have           = TRUE;
    }

    Unlock ();
    if (!Have) {
      continue;
    }

    Status = IoCommand (C);                      // the disk, without the lock

    Lock ();
    if (Gen == mNvme.Gen) {
      HvStatNvmeCmd (HvTsc () - mNvme.SubmitTsc[Slot & 0xFF]);
      Account (1, C, Status);
      Complete (Sq, 1, (UINT16)(C[0] >> 16), 0, Status);
      if (mNvme.Raise != 0) {
        RaiseInterrupt ();
      }
    }

    mNvme.InFlight = 0;
    Unlock ();
  }
}
