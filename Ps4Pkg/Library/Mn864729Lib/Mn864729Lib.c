/** @file
  MN864729 bridge I2C command queue over ICC. See Mn864729Lib.h.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/Mn864729Lib.h>
#include <Library/Ps4IccLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>

#define MN_ICC_MAJOR  0x10
#define MN_ICC_MINOR  0x0000
#define MN_CQ_CODE    4
#define MN_REQ_HDR    4     // code, length16, group count
#define MN_GROUP_HDR  4     // major, length, minor, count

VOID
EFIAPI
MnCqInit (
  OUT MN_CQ  *Q
  )
{
  ZeroMem (Q->Buffer, MN_REQ_HDR);
  Q->Buffer[0]   = MN_CQ_CODE;
  Q->Used        = MN_REQ_HDR;
  Q->GroupOffset = 0;
  Q->ReplyLength = 0;
}

/**
  Start a new group unless the current one has the same operation, then
  reserve EntrySize bytes and return a pointer to them.
**/
STATIC
UINT8 *
MnCqEntry (
  IN OUT MN_CQ  *Q,
  IN UINT8      Major,
  IN UINT8      Minor,
  IN UINTN      EntrySize
  )
{
  UINT8  *Entry;

  if (Q->Used + MN_GROUP_HDR + EntrySize > MN_CQ_MAX) {
    ASSERT (FALSE);
    return NULL;
  }

  if ((Q->GroupOffset == 0) || (Q->GroupMajor != Major) || (Q->GroupMinor != Minor)) {
    Q->GroupOffset             = Q->Used;
    Q->GroupMajor              = Major;
    Q->GroupMinor              = Minor;
    Q->Buffer[Q->Used + 0]     = Major;
    Q->Buffer[Q->Used + 1]     = MN_GROUP_HDR;
    Q->Buffer[Q->Used + 2]     = Minor;
    Q->Buffer[Q->Used + 3]     = 0;
    Q->Used                   += MN_GROUP_HDR;
    Q->Buffer[3]++;            // group count
  }

  Entry                          = Q->Buffer + Q->Used;
  Q->Used                       += EntrySize;
  Q->Buffer[Q->GroupOffset + 1]  = (UINT8)(Q->Buffer[Q->GroupOffset + 1] + EntrySize);
  Q->Buffer[Q->GroupOffset + 3]++;
  return Entry;
}

STATIC
VOID
MnCqAddr4 (
  IN OUT MN_CQ  *Q,
  IN UINT8      Major,
  IN UINT8      Minor,
  IN UINT8      First,
  IN UINT16     Addr,
  IN UINT8      Last
  )
{
  UINT8  *E;

  E = MnCqEntry (Q, Major, Minor, 4);
  if (E != NULL) {
    E[0] = First;
    E[1] = (UINT8)(Addr >> 8);
    E[2] = (UINT8)Addr;
    E[3] = Last;
  }
}

VOID EFIAPI MnCqRead (IN OUT MN_CQ *Q, IN UINT16 Addr, IN UINT8 Count)       { MnCqAddr4 (Q, 1, 1, Count, Addr, 0); }
VOID EFIAPI MnCqWrite (IN OUT MN_CQ *Q, IN UINT16 Addr, IN UINT8 Value)      { MnCqAddr4 (Q, 2, 2, 1, Addr, Value); }
VOID EFIAPI MnCqWaitSet (IN OUT MN_CQ *Q, IN UINT16 Addr, IN UINT8 Mask)     { MnCqAddr4 (Q, 3, 2, 0, Addr, Mask); }
VOID EFIAPI MnCqWaitClear (IN OUT MN_CQ *Q, IN UINT16 Addr, IN UINT8 Mask)   { MnCqAddr4 (Q, 3, 3, 0, Addr, Mask); }

VOID
EFIAPI
MnCqMask (
  IN OUT MN_CQ  *Q,
  IN UINT16     Addr,
  IN UINT8      Value,
  IN UINT8      Mask
  )
{
  UINT8  *E;

  E = MnCqEntry (Q, 2, 3, 5);
  if (E != NULL) {
    E[0] = 1;
    E[1] = (UINT8)(Addr >> 8);
    E[2] = (UINT8)Addr;
    E[3] = Value;
    E[4] = Mask;
  }
}

VOID
EFIAPI
MnCqDelay (
  IN OUT MN_CQ  *Q,
  IN UINT16     Time
  )
{
  UINT8  *E;

  E = MnCqEntry (Q, 3, 1, 4);
  if (E != NULL) {
    E[0] = 0;
    E[1] = (UINT8)Time;
    E[2] = (UINT8)(Time >> 8);
    E[3] = 0;
  }
}

VOID
EFIAPI
MnCqEventControl (
  IN OUT MN_CQ  *Q,
  IN BOOLEAN    Enable
  )
{
  UINT8  *E;

  E = MnCqEntry (Q, 5, 4, 1);
  if (E != NULL) {
    E[0] = Enable ? 1 : 0;
  }
}

EFI_STATUS
EFIAPI
MnCqExec (
  IN OUT MN_CQ  *Q
  )
{
  EFI_STATUS  Status;

  if (Q->GroupOffset == 0) {
    return EFI_SUCCESS;
  }

  Q->Buffer[1] = (UINT8)Q->Used;
  Q->Buffer[2] = (UINT8)(Q->Used >> 8);

  Status = Ps4IccCommand (
             MN_ICC_MAJOR,
             MN_ICC_MINOR,
             Q->Buffer,
             Q->Used,
             Q->Reply,
             sizeof (Q->Reply),
             &Q->ReplyLength
             );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (Q->ReplyLength < 5) {
    DEBUG ((DEBUG_ERROR, "MN864729: short reply %d\n", Q->ReplyLength));
    return EFI_DEVICE_ERROR;
  }

  if ((Q->Reply[0] != 0) || (Q->Reply[1] != 0)) {
    DEBUG ((DEBUG_ERROR, "MN864729: command queue error %x %x\n", Q->Reply[0], Q->Reply[1]));
    return EFI_DEVICE_ERROR;
  }

  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
MnReadRegs (
  IN  UINT16  Addr,
  IN  UINT8   Count,
  OUT UINT8   *Data
  )
{
  STATIC MN_CQ  Q;
  EFI_STATUS    Status;

  MnCqInit (&Q);
  MnCqRead (&Q, Addr, Count);
  Status = MnCqExec (&Q);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  // 5-byte reply header, then a 3-byte header for the read command
  if (Q.ReplyLength < 5 + 3 + (UINTN)Count) {
    DEBUG ((DEBUG_ERROR, "MN864729: read %x/%d short reply %d\n", Addr, Count, Q.ReplyLength));
    return EFI_DEVICE_ERROR;
  }

  CopyMem (Data, Q.Reply + 5 + 3, Count);
  return EFI_SUCCESS;
}

//
// The bring-up sequences of the bridge as command queues. The display driver
// runs them at boot; the hypervisor sends the same queues again when the HDMI
// cable is plugged back in while an operating system without a driver for the
// bridge is running.
//
#define TSYSCTRL       0x7005
#define TSYSCTRL_HDMI  0x80
#define TDPCMODE       0x7009
#define UPDCTRL        0x7011
#define VINCNT         0x7040
#define VMUTECNT       0x705F
#define CSCMOD         0x70C0
#define C420SET        0x70C2
#define OUTWSET        0x70C3
#define PKTENA         0x7202
#define INFENA         0x7203
#define INFUPD         0x7204
#define HDCPEN         0x7A8B

#define VMUTECNT_LINEWIDTH_90  0x10

/**
  DP receiver reset and lock to the GPU's main link, HDMI output selected and
  the video format programmed, output on.
**/
VOID
EFIAPI
MnBuildEnableVideo (
  OUT MN_CQ   *Q,
  IN  UINT8   Vic,
  IN  BOOLEAN Cuh12xx
  )
{
  MnCqInit (Q);

  // 1. DP receiver reset / lock
  MnCqMask (Q, 0x6005, 0x01, 0x01);
  MnCqDelay (Q, 2);
  MnCqWrite (Q, 0x6A03, 0x47);
  MnCqDelay (Q, 10);
  MnCqWaitSet (Q, 0x60F8, 0xFF);
  MnCqWaitSet (Q, 0x60F9, 0x01);
  MnCqWrite (Q, 0x6A01, 0x4D);
  MnCqWaitSet (Q, 0x60F9, 0x1A);

  // 2. TX path off while reconfiguring
  MnCqMask (Q, 0x1E00, 0x00, 0x21);
  MnCqMask (Q, 0x1E02, 0x00, 0x70);
  MnCqDelay (Q, 300);
  MnCqWrite (Q, 0x6020, 0x00);
  MnCqDelay (Q, 50);
  MnCqWrite (Q, 0x7402, 0x1C);
  MnCqWrite (Q, 0x6020, 0x04);

  // HDMI mode, TMDS clock config, TX power
  MnCqWrite (Q, TSYSCTRL, TSYSCTRL_HDMI);
  MnCqWrite (Q, 0x10C7, 0x30);
  MnCqWrite (Q, 0x1E02, 0x88);
  MnCqWrite (Q, 0x1E00, 0x66);
  MnCqWrite (Q, 0x100C, 0x01);
  MnCqWrite (Q, TSYSCTRL, TSYSCTRL_HDMI);
  MnCqWrite (Q, TDPCMODE, 0x00);
  MnCqWrite (Q, VINCNT, 0x42);

  // AVI InfoFrame: 16:9, VIC
  MnCqWrite (Q, 0x7225, 0x28);
  MnCqWrite (Q, 0x7227, Vic);
  MnCqWrite (Q, 0x7228, 0x00);

  // video timing selection by VIC
  MnCqWrite (Q, 0x7070, Vic);
  MnCqWrite (Q, 0x7071, (UINT8)(Vic | 0x80));
  MnCqWrite (Q, 0x7072, 0x00);
  MnCqWrite (Q, 0x7073, 0x00);
  MnCqWrite (Q, 0x7074, 0x00);
  MnCqWrite (Q, 0x7075, 0x00);

  // colour: RGB full range in/out, 8 bpc
  MnCqWrite (Q, CSCMOD, 0xDC);
  MnCqWrite (Q, 0x70C4, 0x08);
  MnCqWrite (Q, 0x70C5, 0x08);
  MnCqWrite (Q, C420SET, 0x00);
  MnCqWrite (Q, 0x70FE, 0x12);
  MnCqWrite (Q, OUTWSET, 0x00);
  MnCqWrite (Q, 0x10C5, Cuh12xx ? 0x03 : 0x00);

  // 3. InfoFrames and update
  MnCqWrite (Q, 0x10F6, 0xFF);
  MnCqWrite (Q, PKTENA, 0x20);
  MnCqWrite (Q, INFENA, 0x70);
  MnCqWrite (Q, UPDCTRL, 0xD5);
  MnCqWaitSet (Q, 0x10F6, 0x80);
  MnCqMask (Q, 0x7226, 0x00, 0x80);
  MnCqMask (Q, 0x7228, 0x00, 0xFF);
  MnCqWrite (Q, INFUPD, 0x40);
  MnCqWaitClear (Q, INFUPD, 0x40);
  MnCqDelay (Q, 10);
  MnCqWrite (Q, HDCPEN, 0x05);

  // output on, unmute
  MnCqMask (Q, 0x1E02, 0x70, 0x70);
  MnCqMask (Q, 0x1034, 0x02, 0x02);
  MnCqMask (Q, 0x1E00, 0x01, 0x01);
  MnCqWrite (Q, VMUTECNT, VMUTECNT_LINEWIDTH_90);
  MnCqDelay (Q, 500);
  MnCqWrite (Q, HDCPEN, 0x00);

}

/** The bridge's audio input from the DP stream. **/
VOID
EFIAPI
MnBuildAudioInput (
  OUT MN_CQ  *Q
  )
{
  MnCqInit (Q);
  MnCqWrite (Q, 0x70AA, 0x00);
  MnCqWrite (Q, 0x70AF, 0x07);
  MnCqWrite (Q, 0x70A9, 0x5A);
  MnCqMask (Q, 0x70AF, 0x06, 0x06);
  MnCqMask (Q, 0x70AF, 0x02, 0x0F);
  MnCqMask (Q, 0x70B3, 0x02, 0x0F);
  MnCqMask (Q, 0x70AE, 0x80, 0xE0);
  MnCqMask (Q, 0x70AE, 0x01, 0x07);
  MnCqMask (Q, 0x70AC, 0x01, 0x21);
  MnCqMask (Q, 0x70AB, 0x80, 0x88);
  MnCqMask (Q, 0x70A9, 0x01, 0x01);
}

/** Audio InfoFrame, update, audio packets on. Run after MnBuildAudioInput. **/
VOID
EFIAPI
MnBuildAudioEnable (
  OUT MN_CQ  *Q
  )
{
  MnCqInit (Q);
  MnCqWrite (Q, 0x70B0, 0x01);
  MnCqMask (Q, 0x70B0, 0x00, 0xFF);
  MnCqMask (Q, 0x70B1, 0x79, 0xFF);
  MnCqMask (Q, 0x70B2, 0x00, 0xFF);
  MnCqMask (Q, 0x70B3, 0x02, 0xFF);
  MnCqMask (Q, 0x70B4, 0x0B, 0x0F);
  MnCqMask (Q, 0x70B5, 0x00, 0xFF);
  MnCqMask (Q, 0x70B6, 0x00, 0xFF);
  MnCqWrite (Q, 0x10F6, 0xFF);
  MnCqWrite (Q, UPDCTRL, 0xA2);
  MnCqWaitSet (Q, 0x10F6, 0xA2);
  MnCqMask (Q, 0x7267, 0x00, 0xFF);
  MnCqWrite (Q, INFUPD, 0x10);
  MnCqWaitClear (Q, INFUPD, 0x10);
  MnCqWrite (Q, 0x10F6, 0xFF);
  MnCqMask (Q, INFENA, 0x10, 0x10);
  MnCqWrite (Q, 0x70A8, 0xC0);
}

/** Closes the queue (its length field) for a sender other than MnCqExec; the request is Q->Buffer, Q->Used bytes. **/
VOID
EFIAPI
MnCqFinish (
  IN OUT MN_CQ  *Q
  )
{
  Q->Buffer[1] = (UINT8)Q->Used;
  Q->Buffer[2] = (UINT8)(Q->Used >> 8);
}
