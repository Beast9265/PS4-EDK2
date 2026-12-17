/** @file
  ICC mailbox driver for the PS4 Belize southbridge (polling, no interrupts).
  See Include/Library/Ps4IccLib.h for the hardware description.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/Ps4IccLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/PciCf8Lib.h>
#include <Library/TimerLib.h>

#define ICC_BUS            0
#define ICC_DEV            0x14
#define ICC_FN_GLUE        4       // 104D:90CC
#define ICC_FN_MEM         6       // 104D:90CE
#define ICC_GLUE_BAR_OFF   0x20    // BAR4 (32-bit)
#define ICC_MEM_BAR_OFF    0x24    // BAR5 (32-bit)

#define ICC_REGS_OFFSET    0x184000
#define ICC_SPM_OFFSET     0x2C000
#define ICC_REG_DOORBELL   0x804
#define ICC_REG_STATUS     0x814
#define ICC_STATUS_MSG     BIT0
#define ICC_STATUS_ACK     BIT1

#define ICC_BUF_REQUEST    0x000
#define ICC_BUF_REPLY      0x800
#define ICC_BUF_FULL       0x7F0
#define ICC_BUF_EMPTY      0x7F4

#define ICC_MAGIC          0x42
#define ICC_EVENT_MAGIC    0x24
#define ICC_HDR_SIZE       12
#define ICC_MIN_SIZE       0x20
#define ICC_MAX_SIZE       0x7F0
#define ICC_MINOR_REPLY    0x4000
#define ICC_MINOR_EVENT    0x8000

#define ICC_TIMEOUT_US     3000000

#pragma pack(1)
typedef struct {
  UINT8     Magic;
  UINT8     Major;
  UINT16    Minor;
  UINT16    Unknown;
  UINT16    Cookie;
  UINT16    Length;
  UINT16    Checksum;
} ICC_HEADER;
#pragma pack()

STATIC UINTN                  mRegs;
STATIC UINTN                  mSpm;
STATIC UINT16                 mCookie;
STATIC PS4_ICC_EVENT_HANDLER  mEventHandler;
STATIC VOID                   *mEventContext;

STATIC UINT8                  mMsg[ICC_MAX_SIZE];

STATIC
UINT64
NowUs (
  VOID
  )
{
  return DivU64x64Remainder (GetTimeInNanoSecond (GetPerformanceCounter ()), 1000, NULL);
}

STATIC
VOID
CopyFromBuffer (
  IN  UINTN  Offset,
  OUT UINT8  *Dst,
  IN  UINTN  Length
  )
{
  UINTN  Index;

  for (Index = 0; Index < Length; Index++) {
    Dst[Index] = MmioRead8 (mSpm + Offset + Index);
  }
}

EFI_STATUS
EFIAPI
Ps4IccInit (
  VOID
  )
{
  UINT32  Glue;
  UINT32  Mem;

  if (mRegs != 0) {
    return EFI_SUCCESS;
  }

  if ((PciCf8Read32 (PCI_CF8_LIB_ADDRESS (ICC_BUS, ICC_DEV, ICC_FN_GLUE, 0)) != 0x90CC104D) ||
      (PciCf8Read32 (PCI_CF8_LIB_ADDRESS (ICC_BUS, ICC_DEV, ICC_FN_MEM, 0)) != 0x90CE104D))
  {
    DEBUG ((DEBUG_ERROR, "PS4 ICC: Belize glue/mem functions not found at 00:14.4/00:14.6\n"));
    return EFI_NOT_FOUND;
  }

  Glue = PciCf8Read32 (PCI_CF8_LIB_ADDRESS (ICC_BUS, ICC_DEV, ICC_FN_GLUE, ICC_GLUE_BAR_OFF)) & ~0xFu;
  Mem  = PciCf8Read32 (PCI_CF8_LIB_ADDRESS (ICC_BUS, ICC_DEV, ICC_FN_MEM, ICC_MEM_BAR_OFF)) & ~0xFu;
  if ((Glue == 0) || (Mem == 0)) {
    DEBUG ((DEBUG_ERROR, "PS4 ICC: BARs not assigned (glue %x mem %x)\n", Glue, Mem));
    return EFI_DEVICE_ERROR;
  }

  mRegs = (UINTN)Glue + ICC_REGS_OFFSET;
  mSpm  = (UINTN)Mem + ICC_SPM_OFFSET;
  DEBUG ((
    DEBUG_INFO,
    "PS4 ICC: regs %lx spm %lx status %x req e/f %d/%d rep e/f %d/%d\n",
    (UINT64)mRegs,
    (UINT64)mSpm,
    MmioRead32 (mRegs + ICC_REG_STATUS),
    MmioRead32 (mSpm + ICC_BUF_REQUEST + ICC_BUF_EMPTY),
    MmioRead32 (mSpm + ICC_BUF_REQUEST + ICC_BUF_FULL),
    MmioRead32 (mSpm + ICC_BUF_REPLY + ICC_BUF_EMPTY),
    MmioRead32 (mSpm + ICC_BUF_REPLY + ICC_BUF_FULL)
    ));
  return EFI_SUCCESS;
}

VOID
EFIAPI
Ps4IccSetEventHandler (
  IN PS4_ICC_EVENT_HANDLER  Handler,
  IN VOID                   *Context
  )
{
  mEventHandler = Handler;
  mEventContext = Context;
}

/**
  Take the message from the reply buffer (if any) and hand the buffer back.
  Returns TRUE when it was the reply matching (Major, Minor, mCookie); the
  header and payload are then left in mMsg.
**/
STATIC
BOOLEAN
TakeMessage (
  IN UINT8   Major,
  IN UINT16  Minor
  )
{
  ICC_HEADER  *Hdr;
  UINTN       Length;
  BOOLEAN     Ours;

  Ours = FALSE;
  Hdr  = (ICC_HEADER *)mMsg;

  if ((MmioRead32 (mSpm + ICC_BUF_REPLY + ICC_BUF_EMPTY) == 0) &&
      (MmioRead32 (mSpm + ICC_BUF_REPLY + ICC_BUF_FULL) == 1))
  {
    CopyFromBuffer (ICC_BUF_REPLY, mMsg, ICC_HDR_SIZE);
    Length = Hdr->Length;
    if ((Length < ICC_HDR_SIZE) || (Length > ICC_MAX_SIZE)) {
      Length = ICC_HDR_SIZE;
    }

    CopyFromBuffer (ICC_BUF_REPLY + ICC_HDR_SIZE, mMsg + ICC_HDR_SIZE, Length - ICC_HDR_SIZE);

    if ((Hdr->Minor & ICC_MINOR_EVENT) != 0) {
      DEBUG ((DEBUG_INFO, "PS4 ICC: event %02x:%04x len %d\n", Hdr->Major, Hdr->Minor, Length));
      if (mEventHandler != NULL) {
        mEventHandler (Hdr->Major, Hdr->Minor, mMsg + ICC_HDR_SIZE, Length - ICC_HDR_SIZE, mEventContext);
      }
    } else if ((Hdr->Magic == ICC_MAGIC) && (Hdr->Major == Major) &&
               (Hdr->Minor == (Minor | ICC_MINOR_REPLY)) && (Hdr->Cookie == mCookie))
    {
      Ours = TRUE;
    } else {
      DEBUG ((
        DEBUG_WARN,
        "PS4 ICC: unexpected message magic %x %02x:%04x cookie %d\n",
        Hdr->Magic,
        Hdr->Major,
        Hdr->Minor,
        Hdr->Cookie
        ));
    }
  }

  MmioWrite32 (mSpm + ICC_BUF_REPLY + ICC_BUF_FULL, 0);
  MmioWrite32 (mSpm + ICC_BUF_REPLY + ICC_BUF_EMPTY, 1);
  MmioWrite32 (mRegs + ICC_REG_DOORBELL, ICC_STATUS_ACK);
  return Ours;
}

/**
  Service the status register once. Returns TRUE if our reply arrived.
**/
STATIC
BOOLEAN
Service (
  IN UINT8   Major,
  IN UINT16  Minor
  )
{
  UINT32  Status;

  Status = MmioRead32 (mRegs + ICC_REG_STATUS);
  if ((Status & ICC_STATUS_ACK) != 0) {
    MmioWrite32 (mRegs + ICC_REG_STATUS, ICC_STATUS_ACK);
  }

  if ((Status & ICC_STATUS_MSG) != 0) {
    MmioWrite32 (mRegs + ICC_REG_STATUS, ICC_STATUS_MSG);
    return TakeMessage (Major, Minor);
  }

  return FALSE;
}

VOID
EFIAPI
Ps4IccPollEvents (
  IN UINTN  TimeoutUs
  )
{
  UINT64  End;

  if (mRegs == 0) {
    return;
  }

  End = NowUs () + TimeoutUs;
  do {
    Service (0xFF, 0xFFFF);
  } while (NowUs () < End);
}

EFI_STATUS
EFIAPI
Ps4IccCommand (
  IN  UINT8        Major,
  IN  UINT16       Minor,
  IN  CONST VOID   *Data       OPTIONAL,
  IN  UINTN        Length,
  OUT VOID         *Reply      OPTIONAL,
  IN  UINTN        ReplySize,
  OUT UINTN        *ReplyLength OPTIONAL
  )
{
  ICC_HEADER   Hdr;
  CONST UINT8  *Payload;
  UINT16       Sum;
  UINTN        Index;
  UINT64       End;
  UINT16       Got;
  UINT16       Expected;

  if (mRegs == 0) {
    return EFI_NOT_READY;
  }

  if (Length > PS4_ICC_MAX_PAYLOAD) {
    return EFI_INVALID_PARAMETER;
  }

  Payload = (CONST UINT8 *)Data;

  // drain events that are already waiting
  Service (0xFF, 0xFFFF);

  if ((MmioRead32 (mSpm + ICC_BUF_REQUEST + ICC_BUF_EMPTY) != 1) ||
      (MmioRead32 (mSpm + ICC_BUF_REQUEST + ICC_BUF_FULL) != 0))
  {
    DEBUG ((DEBUG_ERROR, "PS4 ICC: request buffer busy\n"));
    return EFI_NOT_READY;
  }

  mCookie++;
  Hdr.Magic    = ICC_MAGIC;
  Hdr.Major    = Major;
  Hdr.Minor    = Minor;
  Hdr.Unknown  = 0;
  Hdr.Cookie   = mCookie;
  Hdr.Length   = (UINT16)MAX (ICC_HDR_SIZE + Length, ICC_MIN_SIZE);
  Hdr.Checksum = 0;

  Sum = 0;
  for (Index = 0; Index < ICC_HDR_SIZE; Index++) {
    Sum = (UINT16)(Sum + ((UINT8 *)&Hdr)[Index]);
  }

  for (Index = 0; Index < Length; Index++) {
    Sum = (UINT16)(Sum + Payload[Index]);
  }

  Hdr.Checksum = Sum;

  MmioWrite32 (mSpm + ICC_BUF_REQUEST + ICC_BUF_EMPTY, 0);
  for (Index = 0; Index < ICC_HDR_SIZE; Index++) {
    MmioWrite8 (mSpm + ICC_BUF_REQUEST + Index, ((UINT8 *)&Hdr)[Index]);
  }

  for (Index = 0; Index < Length; Index++) {
    MmioWrite8 (mSpm + ICC_BUF_REQUEST + ICC_HDR_SIZE + Index, Payload[Index]);
  }

  for (Index = ICC_HDR_SIZE + Length; Index < ICC_MIN_SIZE; Index++) {
    MmioWrite8 (mSpm + ICC_BUF_REQUEST + Index, 0);
  }

  MmioWrite32 (mSpm + ICC_BUF_REQUEST + ICC_BUF_FULL, 1);
  MmioWrite32 (mRegs + ICC_REG_DOORBELL, ICC_STATUS_MSG);

  End = NowUs () + ICC_TIMEOUT_US;
  while (!Service (Major, Minor)) {
    if (NowUs () > End) {
      DEBUG ((DEBUG_ERROR, "PS4 ICC: timeout waiting for %02x:%04x\n", Major, Minor));
      return EFI_TIMEOUT;
    }
  }

  // verify checksum of the reply (header with checksum=0 + payload)
  {
    ICC_HEADER  *Rep;

    Rep      = (ICC_HEADER *)mMsg;
    Expected = Rep->Checksum;
    Rep->Checksum = 0;
    Sum = 0;
    for (Index = 0; Index < Rep->Length; Index++) {
      Sum = (UINT16)(Sum + mMsg[Index]);
    }

    Rep->Checksum = Expected;
    if (Sum != Expected) {
      DEBUG ((DEBUG_WARN, "PS4 ICC: reply checksum %x != %x\n", Sum, Expected));
    }

    Got = (UINT16)(Rep->Length - ICC_HDR_SIZE);
  }

  if (Reply != NULL) {
    CopyMem (Reply, mMsg + ICC_HDR_SIZE, MIN (Got, ReplySize));
  }

  if (ReplyLength != NULL) {
    *ReplyLength = Got;
  }

  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
Ps4IccSetLed (
  IN UINT8  Blue,
  IN UINT8  White,
  IN UINT8  Orange
  )
{
  EFI_STATUS  Status;
  UINT8       Cmd[25];

  if (mRegs == 0) {
    Status = Ps4IccInit ();
    if (EFI_ERROR (Status)) {
      return Status;
    }
  }

  ZeroMem (Cmd, sizeof (Cmd));
  Cmd[0]  = 0x03;
  Cmd[1]  = 0x01;
  Cmd[4]  = 0x10; Cmd[5]  = 0x01; Cmd[6]  = 0x02; Cmd[7]  = Blue;   Cmd[8]  = 0x05; Cmd[9]  = 0x03;
  Cmd[11] = 0x11; Cmd[12] = 0x01; Cmd[13] = 0x02; Cmd[14] = White;  Cmd[15] = 0x05; Cmd[16] = 0x03;
  Cmd[18] = 0x12; Cmd[19] = 0x01; Cmd[20] = 0x02; Cmd[21] = Orange; Cmd[22] = 0x05; Cmd[23] = 0x03;

  return Ps4IccCommand (0x09, 0x0020, Cmd, sizeof (Cmd), NULL, 0, NULL);
}
