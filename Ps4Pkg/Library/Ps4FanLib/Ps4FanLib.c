/** @file
  PS4 fan control (see Include/Library/Ps4FanLib.h).

  ICC commands as in ps4-linux drivers/ps4/ps4-fan.c and ps4fancontrol.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/Ps4IccLib.h>
#include <Library/Ps4FanLib.h>

CONST UINT8  gPs4FanCurveTemps[PS4_FAN_CURVE_POINTS] = { 50, 60, 70, 75, 80 };

UINTN
EFIAPI
Ps4FanCurveLevel (
  IN CONST UINT8  *Curve,
  IN UINTN        TempC
  )
{
  UINTN  I, T0, T1, L0, L1;

  if (TempC <= gPs4FanCurveTemps[0]) {
    return MIN (Curve[0], 100);
  }

  for (I = 1; I < PS4_FAN_CURVE_POINTS; I++) {
    if (TempC <= gPs4FanCurveTemps[I]) {
      T0 = gPs4FanCurveTemps[I - 1];
      T1 = gPs4FanCurveTemps[I];
      L0 = MIN (Curve[I - 1], 100);
      L1 = MIN (Curve[I], 100);
      if (L1 >= L0) {
        return L0 + (L1 - L0) * (TempC - T0) / (T1 - T0);
      }

      return L0 - (L0 - L1) * (TempC - T0) / (T1 - T0);
    }
  }

  return MIN (Curve[PS4_FAN_CURVE_POINTS - 1], 100);
}

STATIC
UINTN
Clamp (
  IN INTN  T
  )
{
  return (UINTN)MAX (PS4_FAN_THRESH_MIN, MIN (PS4_FAN_THRESH_MAX, T));
}

UINTN
EFIAPI
Ps4FanThresholdFor (
  IN CONST PS4_CONFIG  *Config,
  IN UINTN             TempC
  )
{
  UINTN  Level;

  switch (Config->FanMode) {
    case Ps4FanFixed:
      return Clamp (Config->FanThreshold);
    case Ps4FanCurve:
      Level = Ps4FanCurveLevel (Config->FanCurve, TempC);
      return Clamp ((INTN)TempC + 10 - (INTN)(30 * Level / 100));
    default:
      return 0;
  }
}

UINTN
EFIAPI
Ps4FanStaticThreshold (
  IN CONST PS4_CONFIG  *Config
  )
{
  UINTN  T;

  if (Config->FanMode != Ps4FanCurve) {
    return Ps4FanThresholdFor (Config, 0);
  }

  for (T = 40; T <= PS4_FAN_THRESH_MAX; T++) {
    if (Ps4FanCurveLevel (Config->FanCurve, T) >= 50) {
      return Clamp ((INTN)T);
    }
  }

  return PS4_FAN_THRESH_MAX;
}

EFI_STATUS
EFIAPI
Ps4FanReadTemp (
  OUT UINTN  *TempC
  )
{
  UINT8       Reply[PS4_FAN_TEMP_REPLY_LEN];
  EFI_STATUS  Status;

  Status = Ps4IccInit ();
  if (EFI_ERROR (Status)) {
    return Status;
  }

  ZeroMem (Reply, sizeof (Reply));
  Status = Ps4IccCommand (PS4_FAN_TEMP_ICC_MAJOR, PS4_FAN_TEMP_ICC_MINOR, NULL, 0, Reply, sizeof (Reply), NULL);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (Reply[PS4_FAN_STATUS_BYTE] != 0) {
    return EFI_DEVICE_ERROR;
  }

  *TempC = Reply[PS4_FAN_TEMP_BYTE];
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
GetConfig (
  OUT UINT8  *Config        // PS4_FAN_CONFIG_REPLY_LEN
  )
{
  EFI_STATUS  Status;

  Status = Ps4IccInit ();
  if (EFI_ERROR (Status)) {
    return Status;
  }

  ZeroMem (Config, PS4_FAN_CONFIG_REPLY_LEN);
  Status = Ps4IccCommand (PS4_FAN_ICC_MAJOR, PS4_FAN_ICC_MINOR_GET, NULL, 0, Config, PS4_FAN_CONFIG_REPLY_LEN, NULL);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  return (Config[PS4_FAN_STATUS_BYTE] == 0) ? EFI_SUCCESS : EFI_DEVICE_ERROR;
}

EFI_STATUS
EFIAPI
Ps4FanGetThreshold (
  OUT UINTN  *TempC
  )
{
  UINT8       Config[PS4_FAN_CONFIG_REPLY_LEN];
  EFI_STATUS  Status;

  Status = GetConfig (Config);
  if (!EFI_ERROR (Status)) {
    *TempC = Config[PS4_FAN_THRESH_BYTE];
  }

  return Status;
}

EFI_STATUS
EFIAPI
Ps4FanSetThreshold (
  IN UINTN  TempC
  )
{
  UINT8       Config[PS4_FAN_CONFIG_REPLY_LEN];
  UINT8       Reply[0x20];
  EFI_STATUS  Status;

  if ((TempC < PS4_FAN_THRESH_MIN) || (TempC > PS4_FAN_THRESH_MAX)) {
    return EFI_INVALID_PARAMETER;
  }

  // read-modify-write: the rest of the 0x34 bytes is the controller's own
  Status = GetConfig (Config);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (Config[PS4_FAN_THRESH_BYTE] == TempC) {
    return EFI_SUCCESS;
  }

  Config[PS4_FAN_THRESH_BYTE] = (UINT8)TempC;
  ZeroMem (Reply, sizeof (Reply));
  Status = Ps4IccCommand (PS4_FAN_ICC_MAJOR, PS4_FAN_ICC_MINOR_SET, Config, PS4_FAN_CONFIG_LEN, Reply, sizeof (Reply), NULL);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  return (Reply[PS4_FAN_STATUS_BYTE] == 0) ? EFI_SUCCESS : EFI_DEVICE_ERROR;
}
