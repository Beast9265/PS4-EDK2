/** @file
  Fan curve while Windows runs (Ps4FanLib.h: a curve is a threshold that
  follows the temperature).

  Windows has no driver for the system controller, so the host owns the
  ICC mailbox.  Every few seconds, from the BSP's exit handler, a small
  state machine asks for the APU temperature and moves the threshold.  It
  never waits: each step sends a request or looks once for its reply, so an
  exit costs a few MMIO reads.

  The only other ICC user under Windows is the firmware's runtime RTC
  (GetTime/SetTime, rare).  A reply that is not ours is left in the buffer
  for it; if it takes ours instead, this side times out and starts over.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/IoLib.h>
#include <Library/Ps4FanLib.h>
#include "HvFan.h"

#define ICC_REG_DOORBELL   0x804
#define ICC_REG_STATUS     0x814
#define ICC_STATUS_MSG     BIT0
#define ICC_STATUS_ACK     BIT1
#define ICC_BUF_REQUEST    0x000
#define ICC_BUF_REPLY      0x800
#define ICC_BUF_FULL       0x7F0
#define ICC_BUF_EMPTY      0x7F4
#define ICC_MAGIC          0x42
#define ICC_HDR_SIZE       12
#define ICC_MIN_SIZE       0x20
#define ICC_MINOR_REPLY    0x4000
#define ICC_MINOR_EVENT    0x8000

typedef enum { FanIdle, FanWaitTemp, FanWaitGet, FanWaitSet, HdmiWait } FAN_STATE;

//
// The HDMI bridge (ICC service 0x10) sends an event when the cable goes and
// when it comes back. Windows has no driver for the bridge and the firmware's
// is gone, so a cable that was pulled left the output off until the console
// was restarted: the bridge's transmitter stays down until it is brought up
// again. The host does that: on the "plugged" event it sends the firmware's
// bring-up queues once more (the GPU's DisplayPort link to the bridge was
// never taken down, so nothing on the GPU side changes).
//
#define ICC_BRIDGE_SERVICE   0x10
#define BRIDGE_EVENT_UNPLUG  1
#define BRIDGE_EVENT_PLUG    2

HV_FAN  mHvFan;                     // filled by Ps4HvDxe.c before launch

STATIC volatile UINT32  mBusy;
STATIC FAN_STATE        mState;
STATIC UINT64           mNext;      // TSC of the next step
STATIC UINT64           mDeadline;  // TSC by which the reply must be in
STATIC UINT16           mCookie = 0x7000;
STATIC UINT8            mMajor;
STATIC UINT16           mMinor;
STATIC UINT8            mFanCfg[PS4_FAN_CONFIG_REPLY_LEN];
STATIC BOOLEAN          mHaveCfg;
STATIC UINTN            mTemp;
STATIC UINTN            mWant;
STATIC UINTN            mSets;
STATIC UINT64           mLook;          // TSC of the next look for an event
STATIC BOOLEAN          mHdmiPending;   // a "plugged" event came: bring the bridge up
STATIC UINT64           mHdmiAt;        // TSC from which on (the plug has settled)
STATIC UINTN            mHdmiStep;      // which of the queues is in flight
STATIC UINTN            mHdmiPlugs, mHdmiUnplugs, mHdmiDone, mHdmiFailed;

/** Counters for the status report: plug and unplug events seen, bring-ups finished and failed. **/
VOID
HvFanHdmiCounters (
  OUT UINTN  *Plugs,
  OUT UINTN  *Unplugs,
  OUT UINTN  *Done,
  OUT UINTN  *Failed
  )
{
  *Plugs   = mHdmiPlugs;
  *Unplugs = mHdmiUnplugs;
  *Done    = mHdmiDone;
  *Failed  = mHdmiFailed;
}

UINTN
HvFanTemperature (
  VOID
  )
{
  return mTemp;
}

STATIC
BOOLEAN
Send (
  IN UINT8        Major,
  IN UINT16       Minor,
  IN CONST UINT8  *Data,
  IN UINTN        Length
  )
{
  UINT8   Hdr[ICC_HDR_SIZE];
  UINT16  Sum = 0;
  UINTN   I, Len;
  UINTN   Spm = mHvFan.Spm;

  if ((MmioRead32 (Spm + ICC_BUF_REQUEST + ICC_BUF_EMPTY) != 1) ||
      (MmioRead32 (Spm + ICC_BUF_REQUEST + ICC_BUF_FULL) != 0))
  {
    return FALSE;                       // somebody else's request is in flight
  }

  Len = MAX (ICC_HDR_SIZE + Length, ICC_MIN_SIZE);
  mCookie++;
  Hdr[0]  = ICC_MAGIC;
  Hdr[1]  = Major;
  Hdr[2]  = (UINT8)Minor;
  Hdr[3]  = (UINT8)(Minor >> 8);
  Hdr[4]  = 0;
  Hdr[5]  = 0;
  Hdr[6]  = (UINT8)mCookie;
  Hdr[7]  = (UINT8)(mCookie >> 8);
  Hdr[8]  = (UINT8)Len;
  Hdr[9]  = (UINT8)(Len >> 8);
  Hdr[10] = 0;
  Hdr[11] = 0;
  for (I = 0; I < ICC_HDR_SIZE; I++) {
    Sum = (UINT16)(Sum + Hdr[I]);
  }

  for (I = 0; I < Length; I++) {
    Sum = (UINT16)(Sum + Data[I]);
  }

  Hdr[10] = (UINT8)Sum;
  Hdr[11] = (UINT8)(Sum >> 8);

  MmioWrite32 (Spm + ICC_BUF_REQUEST + ICC_BUF_EMPTY, 0);
  for (I = 0; I < ICC_HDR_SIZE; I++) {
    MmioWrite8 (Spm + ICC_BUF_REQUEST + I, Hdr[I]);
  }

  for (I = 0; I < Length; I++) {
    MmioWrite8 (Spm + ICC_BUF_REQUEST + ICC_HDR_SIZE + I, Data[I]);
  }

  for (I = ICC_HDR_SIZE + Length; I < ICC_MIN_SIZE; I++) {
    MmioWrite8 (Spm + ICC_BUF_REQUEST + I, 0);
  }

  MmioWrite32 (Spm + ICC_BUF_REQUEST + ICC_BUF_FULL, 1);
  MmioWrite32 (mHvFan.Regs + ICC_REG_DOORBELL, ICC_STATUS_MSG);

  mMajor    = Major;
  mMinor    = Minor;
  mDeadline = AsmReadTsc () + mHvFan.TscPerSec;     // 1 s
  return TRUE;
}

/** Our reply (payload copied to Out) or an event taken: TRUE / FALSE. **/
STATIC
BOOLEAN
Receive (
  OUT UINT8  *Out,
  IN  UINTN  OutSize
  )
{
  UINTN   Spm = mHvFan.Spm;
  UINT8   Hdr[ICC_HDR_SIZE];
  UINT16  Minor, Cookie, Len;
  UINTN   I;
  BOOLEAN Ours;

  if ((MmioRead32 (Spm + ICC_BUF_REPLY + ICC_BUF_EMPTY) != 0) ||
      (MmioRead32 (Spm + ICC_BUF_REPLY + ICC_BUF_FULL) != 1))
  {
    return FALSE;
  }

  for (I = 0; I < ICC_HDR_SIZE; I++) {
    Hdr[I] = MmioRead8 (Spm + ICC_BUF_REPLY + I);
  }

  Minor  = (UINT16)(Hdr[2] | (Hdr[3] << 8));
  Cookie = (UINT16)(Hdr[6] | (Hdr[7] << 8));
  Len    = (UINT16)(Hdr[8] | (Hdr[9] << 8));
  Ours   = (Hdr[0] == ICC_MAGIC) && (Hdr[1] == mMajor) && (Minor == (mMinor | ICC_MINOR_REPLY)) && (Cookie == mCookie);

  if (!Ours && ((Minor & ICC_MINOR_EVENT) == 0)) {
    return FALSE;                       // someone else's reply: leave it there
  }

  if (!Ours && (Hdr[1] == ICC_BRIDGE_SERVICE) && (Len >= ICC_HDR_SIZE + 2) &&
      (MmioRead8 (Spm + ICC_BUF_REPLY + ICC_HDR_SIZE) == ICC_BRIDGE_SERVICE))
  {
    // the bridge's cable event: [0] service, [1] 1 unplugged / 2 plugged
    UINT8  Code = MmioRead8 (Spm + ICC_BUF_REPLY + ICC_HDR_SIZE + 1);

    if (Code == BRIDGE_EVENT_UNPLUG) {
      mHdmiUnplugs++;
      mHdmiPending = FALSE;
    } else if (Code == BRIDGE_EVENT_PLUG) {
      mHdmiPlugs++;
      mHdmiPending = TRUE;
      mHdmiAt      = AsmReadTsc () + mHvFan.TscPerSec / 2;
    }
  }

  if (Ours) {
    Len = (UINT16)MIN (MAX (Len, ICC_HDR_SIZE), 0x7F0);
    for (I = 0; (I < OutSize) && (ICC_HDR_SIZE + I < Len); I++) {
      Out[I] = MmioRead8 (Spm + ICC_BUF_REPLY + ICC_HDR_SIZE + I);
    }
  }

  // hand the buffer back (events are dropped: nothing under Windows wants them)
  MmioWrite32 (mHvFan.Regs + ICC_REG_STATUS, ICC_STATUS_MSG);
  MmioWrite32 (Spm + ICC_BUF_REPLY + ICC_BUF_FULL, 0);
  MmioWrite32 (Spm + ICC_BUF_REPLY + ICC_BUF_EMPTY, 1);
  MmioWrite32 (mHvFan.Regs + ICC_REG_DOORBELL, ICC_STATUS_ACK);
  return Ours;
}

STATIC
VOID
Step (
  UINT64  Now
  )
{
  UINT8  Reply[PS4_FAN_CONFIG_REPLY_LEN];

  if ((MmioRead32 (mHvFan.Regs + ICC_REG_STATUS) & ICC_STATUS_ACK) != 0) {
    MmioWrite32 (mHvFan.Regs + ICC_REG_STATUS, ICC_STATUS_ACK);
  }

  switch (mState) {
    case FanIdle:
      // an event waits in the reply buffer until somebody looks: ten times a second
      if (Now >= mLook) {
        mLook = Now + mHvFan.TscPerSec / 10;
        (VOID)Receive (Reply, 0);
      }

      if (mHdmiPending && (Now >= mHdmiAt) && (mHvFan.HdmiLen[0] != 0)) {
        mHdmiPending = FALSE;
        mHdmiStep    = 0;
        if (Send (ICC_BRIDGE_SERVICE, 0, mHvFan.Hdmi[0], mHvFan.HdmiLen[0])) {
          mDeadline = Now + mHvFan.TscPerSec * 8;   // the queue itself waits and sleeps for about a second
          mState    = HdmiWait;
        } else {
          mHdmiPending = TRUE;                      // the mailbox is busy: next tick
        }

        return;
      }

      if (Now < mNext) {
        return;
      }

      mNext = Now + mHvFan.TscPerSec * 3;
      if (Send (PS4_FAN_TEMP_ICC_MAJOR, PS4_FAN_TEMP_ICC_MINOR, NULL, 0)) {
        mState = FanWaitTemp;
      }

      return;

    case HdmiWait:
      ZeroMem (Reply, sizeof (Reply));
      if (!Receive (Reply, sizeof (Reply))) {
        if (Now > mDeadline) {
          mHdmiFailed++;
          mState = FanIdle;
        }

        return;
      }

      // reply: Res1, Res2 (both 0: the queue ran)
      if ((Reply[0] != 0) || (Reply[1] != 0)) {
        mHdmiFailed++;
        mState = FanIdle;
        return;
      }

      mHdmiStep++;
      if ((mHdmiStep < 3) && (mHvFan.HdmiLen[mHdmiStep] != 0) &&
          Send (ICC_BRIDGE_SERVICE, 0, mHvFan.Hdmi[mHdmiStep], mHvFan.HdmiLen[mHdmiStep]))
      {
        mDeadline = Now + mHvFan.TscPerSec * 8;
        return;
      }

      if (mHdmiStep >= 3) {
        mHdmiDone++;
      } else {
        mHdmiFailed++;
      }

      mState = FanIdle;
      return;

    case FanWaitTemp:
    case FanWaitGet:
    case FanWaitSet:
      ZeroMem (Reply, sizeof (Reply));
      if (!Receive (Reply, sizeof (Reply))) {
        if (Now > mDeadline) {
          mState = FanIdle;             // lost (taken by the RTC driver?): next round
        }

        return;
      }

      if (Reply[PS4_FAN_STATUS_BYTE] != 0) {
        mState = FanIdle;
        return;
      }

      if (mState == FanWaitTemp) {
        mTemp = Reply[PS4_FAN_TEMP_BYTE];
        mWant = mHvFan.Curve ? Ps4FanThresholdFor (&mHvFan.Config, mTemp) : 0;
        if ((mWant == 0) || (mHaveCfg && (mFanCfg[PS4_FAN_THRESH_BYTE] == mWant))) {
          mState = FanIdle;
        } else if (!mHaveCfg) {
          mState = Send (PS4_FAN_ICC_MAJOR, PS4_FAN_ICC_MINOR_GET, NULL, 0) ? FanWaitGet : FanIdle;
        } else {
          mFanCfg[PS4_FAN_THRESH_BYTE] = (UINT8)mWant;
          mState = Send (PS4_FAN_ICC_MAJOR, PS4_FAN_ICC_MINOR_SET, mFanCfg, PS4_FAN_CONFIG_LEN) ? FanWaitSet : FanIdle;
        }
      } else if (mState == FanWaitGet) {
        CopyMem (mFanCfg, Reply, sizeof (mFanCfg));
        mHaveCfg = TRUE;
        if (mFanCfg[PS4_FAN_THRESH_BYTE] == mWant) {
          mState = FanIdle;
        } else {
          mFanCfg[PS4_FAN_THRESH_BYTE] = (UINT8)mWant;
          mState = Send (PS4_FAN_ICC_MAJOR, PS4_FAN_ICC_MINOR_SET, mFanCfg, PS4_FAN_CONFIG_LEN) ? FanWaitSet : FanIdle;
        }
      } else {
        mSets++;
        mState = FanIdle;
      }

      return;
  }
}

VOID
HvFanTick (
  VOID
  )
{
  if (!mHvFan.On) {
    return;
  }

  // one CPU at a time; the others just go on
  if (__sync_val_compare_and_swap (&mBusy, 0, 1) != 0) {
    return;
  }

  Step (AsmReadTsc ());
  mBusy = 0;
}
