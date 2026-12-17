/** @file
  PS4 fan control through the system controller (ICC).

  The system controller runs the fan by itself; what the host can change is
  the temperature it aims for ("threshold", ICC 0x0A:0x06 / 0x0A:0x07, byte
  5 of the 0x34-byte fan configuration).  Below it the fan idles, above it
  the fan speeds up as the APU gets hotter.  This is what ps4fancontrol and
  the ps4-linux ps4-fan driver set.  The APU temperature as the controller
  sees it comes from ICC 0x0B:0x01, byte 3.

  A fan curve (fan level per temperature) is turned into a moving
  threshold: at level L% the threshold sits (10 - 30 * L / 100) C away from
  the current temperature - 10 C above it at 0 % (fan idles), 20 C below it
  at 100 % (fan near full speed).  The curve is re-evaluated every few
  seconds while Ps4SetupApp is open and, under Windows, by the hypervisor
  (Ps4HvDxe, HvFan.c).  Any other OS gets Ps4FanStaticThreshold() from
  Ps4FanDxe at ReadyToBoot.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef PS4_FAN_LIB_H_
#define PS4_FAN_LIB_H_

#include <Uefi.h>
#include <Library/Ps4ConfigLib.h>

#define PS4_FAN_ICC_MAJOR          0x0A
#define PS4_FAN_ICC_MINOR_SET      0x06
#define PS4_FAN_ICC_MINOR_GET      0x07
#define PS4_FAN_TEMP_ICC_MAJOR     0x0B
#define PS4_FAN_TEMP_ICC_MINOR     0x01
#define PS4_FAN_CONFIG_LEN         0x34
#define PS4_FAN_CONFIG_REPLY_LEN   0x52
#define PS4_FAN_TEMP_REPLY_LEN     0x10
#define PS4_FAN_STATUS_BYTE        0
#define PS4_FAN_THRESH_BYTE        5
#define PS4_FAN_TEMP_BYTE          3

#define PS4_FAN_THRESH_MIN         20
#define PS4_FAN_THRESH_MAX         85
#define PS4_FAN_THRESH_DEFAULT     75

/// temperatures of the PS4_CONFIG.FanCurve points, degrees C
extern CONST UINT8  gPs4FanCurveTemps[PS4_FAN_CURVE_POINTS];

/** Fan level (0..100 %) of the curve at TempC, linear between the points. **/
UINTN
EFIAPI
Ps4FanCurveLevel (
  IN CONST UINT8  *Curve,
  IN UINTN        TempC
  );

/**
  Threshold to program for the current temperature.
  @return degrees C, or 0 for Ps4FanAuto (leave the controller alone)
**/
UINTN
EFIAPI
Ps4FanThresholdFor (
  IN CONST PS4_CONFIG  *Config,
  IN UINTN             TempC
  );

/**
  One threshold standing in for the curve when nothing re-evaluates it (an
  OS without the hypervisor): the temperature at which the curve reaches
  50 %.  Fixed mode: the threshold.  Auto: 0.
**/
UINTN
EFIAPI
Ps4FanStaticThreshold (
  IN CONST PS4_CONFIG  *Config
  );

/** APU temperature as the system controller reports it. **/
EFI_STATUS
EFIAPI
Ps4FanReadTemp (
  OUT UINTN  *TempC
  );

/** The controller's current threshold. **/
EFI_STATUS
EFIAPI
Ps4FanGetThreshold (
  OUT UINTN  *TempC
  );

/** Program a new threshold (PS4_FAN_THRESH_MIN..MAX). **/
EFI_STATUS
EFIAPI
Ps4FanSetThreshold (
  IN UINTN  TempC
  );

#endif
