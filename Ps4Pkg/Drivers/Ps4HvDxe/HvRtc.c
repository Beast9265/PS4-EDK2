/** @file
  The hypervisor's MC146818 RTC: ports 0x70..0x73 (HvRtcEmu.h has the device).

  The clock is the firmware's at the launch (gRT->GetTime, the same value the
  OS gets from the UEFI runtime service) advanced by the TSC, so no firmware
  call and no ICC access happens from the #VMEXIT path.  The guest cannot set
  it.  Runs in the host, on whichever CPU took the exit; one lock.

  Setting: hv.rtc (default on).

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include "HvDisk.h"
#include "HvRtcEmu.h"

#define V_EXITINFO1  0x078
#define V_RAX        0x5F8

STATIC HV_RTC           mRtc;
STATIC UINT64           mEpoch;       // seconds since 1970 at mTsc0
STATIC UINT64           mTsc0;
STATIC volatile UINT32  mLock;

/// Days since 1970-01-01 of a Gregorian date.
STATIC
UINT64
DaysFromCivil (
  UINT32  Year,
  UINT32  Month,
  UINT32  Day
  )
{
  UINT32  Y   = Year - (Month <= 2 ? 1 : 0);
  UINT32  Era = Y / 400;
  UINT32  Yoe = Y - Era * 400;
  UINT32  Doy = (153 * (Month > 2 ? Month - 3 : Month + 9) + 2) / 5 + Day - 1;
  UINT32  Doe = Yoe * 365 + Yoe / 4 - Yoe / 100 + Doy;

  return (UINT64)Era * 146097 + Doe - 719468;
}

/**
  Before the launch, boot services still up: take the firmware's time.
  @retval TRUE  the clock is set; FALSE leaves the ports alone (no interception)
**/
BOOLEAN
EFIAPI
HvRtcInit (
  VOID
  )
{
  EFI_TIME    T;
  EFI_STATUS  Status;

  Status = gRT->GetTime (&T, NULL);
  mTsc0  = AsmReadTsc ();
  if (EFI_ERROR (Status) || (T.Year < 2000) || (T.Month < 1) || (T.Month > 12) || (T.Day < 1) || (T.Day > 31)) {
    DEBUG ((DEBUG_ERROR, "PS4HV: rtc: no firmware time (%r), ports 0x70-0x73 not emulated\n", Status));
    return FALSE;
  }

  mEpoch = DaysFromCivil (T.Year, T.Month, T.Day) * 86400 + (UINT64)T.Hour * 3600 + (UINT64)T.Minute * 60 + T.Second;
  HvRtcReset (&mRtc);
  DEBUG ((DEBUG_INFO, "PS4HV: rtc: MC146818 on ports 0x70-0x73 from %04d-%02d-%02d %02d:%02d:%02d, tsc %lu Hz\n",
    T.Year, T.Month, T.Day, T.Hour, T.Minute, T.Second, gHvTscPerSec));
  return TRUE;
}

/**
  An IOIO exit on 0x70..0x73 (Hv.nasm .io).  0x72/0x73 are the second index/data pair of the same chip.
**/
VOID
EFIAPI
HvRtcIo (
  IN UINT8   *Vmcb,
  IN VOID    *Gprs,
  IN UINT32  Port
  )
{
  UINT64  Info  = *(UINT64 *)(Vmcb + V_EXITINFO1);
  UINTN   Size  = (UINTN)((Info >> 4) & 7);                       // 1, 2 or 4
  UINT64  *Rax  = (UINT64 *)(Vmcb + V_RAX);
  UINT64  Ticks = AsmReadTsc () - mTsc0;
  UINT64  Hz    = gHvTscPerSec;
  UINT64  Whole = Ticks / Hz;
  UINT32  Frac  = (UINT32)(((Ticks - Whole * Hz) * HV_RTC_FRAC) / Hz);
  UINT8   Value = 0xFF;

  while (__sync_lock_test_and_set (&mLock, 1) != 0) {
    CpuPause ();
    HvSpinCheck ();
  }

  if ((Info & 1) != 0) {                                          // IN
    if ((Port & 1) != 0) {
      Value = HvRtcRead (&mRtc, mEpoch + Whole, Frac);
    } else {
      Value = mRtc.Index;                                         // the index port reads back on this model
    }
  } else if ((Port & 1) != 0) {
    HvRtcWrite (&mRtc, (UINT8)*Rax);
  } else {
    HvRtcSelect (&mRtc, (UINT8)*Rax);
  }

  __sync_lock_release (&mLock);

  if ((Info & 1) != 0) {
    // A word or dword read spans the neighbouring ports: only the addressed byte is the chip's
    if (Size == 4) {
      *Rax = 0xFFFFFF00ULL | Value;
    } else if (Size == 2) {
      *Rax = (*Rax & ~0xFFFFULL) | 0xFF00 | Value;
    } else {
      *Rax = (*Rax & ~0xFFULL) | Value;
    }
  }
}
