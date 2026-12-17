/** @file
  MC146818 real-time clock / CMOS RAM as the guest sees it on ports 0x70..0x73.

  The PS4 has no legacy RTC.  Windows does not need one (the FADT is
  hardware-reduced, its clock is the UEFI runtime service), but programs that
  bring their own port I/O driver do: CPU identification and benchmark tools
  time the CPU against the RTC's update cycle (Status A, bit UIP) or its
  periodic flag (Status C) and never finish when the ports read as a constant.

  This file is the device model only - no hypervisor, no firmware call - so
  that the host test (tools/qemu-hv/test_rtc_emu.c) compiles the same code.
  Time is a count of seconds since 1970-01-01 plus a fraction in 1/32768 s,
  supplied by the caller for every access.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef HV_RTC_EMU_H_
#define HV_RTC_EMU_H_

#ifdef HV_RTC_HOST_TEST
#include <stdint.h>
typedef uint8_t   UINT8;
typedef uint32_t  UINT32;
typedef uint64_t  UINT64;
#else
#include <Base.h>
#endif

#define HV_RTC_REG_A        0x0A
#define HV_RTC_REG_B        0x0B
#define HV_RTC_REG_C        0x0C
#define HV_RTC_REG_D        0x0D
#define HV_RTC_CENTURY      0x32
#define HV_RTC_A_UIP        0x80
#define HV_RTC_B_SET        0x80
#define HV_RTC_B_PIE        0x40
#define HV_RTC_B_AIE        0x20
#define HV_RTC_B_UIE        0x10
#define HV_RTC_B_DM         0x04      ///< binary (else BCD)
#define HV_RTC_B_24H        0x02
#define HV_RTC_C_IRQF       0x80
#define HV_RTC_C_PF         0x40
#define HV_RTC_C_UF         0x10
#define HV_RTC_FRAC         32768u    ///< fractions of a second
/// The update cycle: UIP reads 1 for the last 1984 us of every second (65/32768 s)
#define HV_RTC_UIP_FRAC     65u

typedef struct {
  UINT8     Index;          ///< last value written to 0x70 / 0x72, bit 7 (NMI mask) stripped
  UINT8     Ram[128];       ///< registers A, B and the CMOS RAM; the clock bytes are computed
  UINT64    LastC;          ///< time of the last read of Status C, in 1/32768 s since 1970
} HV_RTC;

static inline void
HvRtcReset (
  HV_RTC  *Rtc
  )
{
  unsigned  I;

  for (I = 0; I < sizeof (Rtc->Ram); I++) {
    Rtc->Ram[I] = 0;
  }

  Rtc->Index            = 0;
  Rtc->Ram[HV_RTC_REG_A] = 0x26;          // 32768 Hz time base, 1024 Hz periodic rate
  Rtc->Ram[HV_RTC_REG_B] = HV_RTC_B_24H;  // BCD, 24-hour, no interrupts
  Rtc->LastC            = 0;
}

/// Days since 1970-01-01 to year / month / day (proleptic Gregorian).
static inline void
HvRtcCivil (
  UINT64  Days,
  UINT32  *Year,
  UINT32  *Month,
  UINT32  *Day
  )
{
  UINT64  Z   = Days + 719468;
  UINT64  Era = Z / 146097;
  UINT32  Doe = (UINT32)(Z - Era * 146097);
  UINT32  Yoe = (Doe - Doe / 1460 + Doe / 36524 - Doe / 146096) / 365;
  UINT32  Doy = Doe - (365 * Yoe + Yoe / 4 - Yoe / 100);
  UINT32  Mp  = (5 * Doy + 2) / 153;

  *Day   = Doy - (153 * Mp + 2) / 5 + 1;
  *Month = Mp < 10 ? Mp + 3 : Mp - 9;
  *Year  = (UINT32)(Yoe + Era * 400) + (*Month <= 2 ? 1 : 0);
}

static inline UINT8
HvRtcEncode (
  const HV_RTC  *Rtc,
  UINT32        Value
  )
{
  if ((Rtc->Ram[HV_RTC_REG_B] & HV_RTC_B_DM) != 0) {
    return (UINT8)Value;
  }

  return (UINT8)(((Value / 10) << 4) | (Value % 10));
}

/// The periodic interrupt's period in 1/32768 s for rate selection RS (Status A bits 3..0); 0: none.
static inline UINT32
HvRtcPeriod (
  UINT8  Rs
  )
{
  Rs &= 0x0F;
  if (Rs == 0) {
    return 0;
  }

  if (Rs <= 2) {
    Rs += 7;                                // 1 and 2 are 256 Hz and 128 Hz
  }

  return 1u << (Rs - 1);                    // 3: 8192 Hz ... 6: 1024 Hz ... 15: 2 Hz
}

/**
  A read of the data port.
  @param Seconds  seconds since 1970-01-01 00:00:00 of the clock the guest should see
  @param Frac     0..32767, fraction of the current second
**/
static inline UINT8
HvRtcRead (
  HV_RTC  *Rtc,
  UINT64  Seconds,
  UINT32  Frac
  )
{
  UINT32  Year, Month, Day, Hour, Value;
  UINT64  Days = Seconds / 86400;
  UINT32  Rem  = (UINT32)(Seconds % 86400);
  UINT64  Now  = Seconds * HV_RTC_FRAC + Frac;
  UINT8   B    = Rtc->Ram[HV_RTC_REG_B];
  UINT8   C;
  UINT32  Period;

  switch (Rtc->Index) {
    case 0x00: return HvRtcEncode (Rtc, Rem % 60);
    case 0x02: return HvRtcEncode (Rtc, (Rem / 60) % 60);
    case 0x04:
      Hour = Rem / 3600;
      if ((B & HV_RTC_B_24H) != 0) {
        return HvRtcEncode (Rtc, Hour);
      }

      Value = Hour % 12;
      if (Value == 0) {
        Value = 12;
      }

      return (UINT8)(HvRtcEncode (Rtc, Value) | (Hour >= 12 ? 0x80 : 0));
    case 0x06: return (UINT8)((Days + 4) % 7 + 1);        // 1 = Sunday; 1970-01-01 was a Thursday
    case 0x07:
      HvRtcCivil (Days, &Year, &Month, &Day);
      return HvRtcEncode (Rtc, Day);
    case 0x08:
      HvRtcCivil (Days, &Year, &Month, &Day);
      return HvRtcEncode (Rtc, Month);
    case 0x09:
      HvRtcCivil (Days, &Year, &Month, &Day);
      return HvRtcEncode (Rtc, Year % 100);
    case HV_RTC_CENTURY:
      HvRtcCivil (Days, &Year, &Month, &Day);
      return HvRtcEncode (Rtc, Year / 100);
    case 0x01: case 0x03: case 0x05:                       // alarm: stored, never fires
      return Rtc->Ram[Rtc->Index];
    case HV_RTC_REG_A:
      // SET stops the updates: no cycle in progress
      return (UINT8)((Rtc->Ram[HV_RTC_REG_A] & 0x7F) |
                     (((B & HV_RTC_B_SET) == 0 && Frac >= HV_RTC_FRAC - HV_RTC_UIP_FRAC) ? HV_RTC_A_UIP : 0));
    case HV_RTC_REG_B:
      return B;
    case HV_RTC_REG_C:
      // The flags set since the last read, whether or not their interrupts are enabled; the read clears them.
      // No interrupt is ever delivered (IRQ 8 does not exist on this machine).
      C      = 0;
      Period = HvRtcPeriod (Rtc->Ram[HV_RTC_REG_A]);
      if (Rtc->LastC == 0) {
        Rtc->LastC = Now;
      }

      if ((Period != 0) && (Now / Period != Rtc->LastC / Period)) {
        C |= HV_RTC_C_PF;
      }

      if (((B & HV_RTC_B_SET) == 0) && (Now / HV_RTC_FRAC != Rtc->LastC / HV_RTC_FRAC)) {
        C |= HV_RTC_C_UF;
      }

      if ((C & B & (HV_RTC_B_PIE | HV_RTC_B_AIE | HV_RTC_B_UIE)) != 0) {
        C |= HV_RTC_C_IRQF;
      }

      Rtc->LastC = Now;
      return C;
    case HV_RTC_REG_D:
      return 0x80;                                          // VRT: battery good, contents valid
    default:
      return Rtc->Ram[Rtc->Index & 0x7F];
  }
}

/// A write to the data port. The clock itself is never set from here (the firmware owns it): writes to the time
/// and date bytes are dropped, everything else is stored.
static inline void
HvRtcWrite (
  HV_RTC  *Rtc,
  UINT8   Value
  )
{
  switch (Rtc->Index) {
    case 0x00: case 0x02: case 0x04: case 0x06: case 0x07: case 0x08: case 0x09: case HV_RTC_CENTURY:
    case HV_RTC_REG_C: case HV_RTC_REG_D:
      break;
    case HV_RTC_REG_A:
      Rtc->Ram[HV_RTC_REG_A] = Value & 0x7F;
      break;
    default:
      Rtc->Ram[Rtc->Index & 0x7F] = Value;
      break;
  }
}

static inline void
HvRtcSelect (
  HV_RTC  *Rtc,
  UINT8   Value
  )
{
  Rtc->Index = Value & 0x7F;
}

#endif
