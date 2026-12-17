/** @file
  Fan curve under Windows (HvFan.c).
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef HV_FAN_H_
#define HV_FAN_H_

#include <Library/Ps4ConfigLib.h>

typedef struct {
  BOOLEAN       On;           ///< the guest is Windows and ICC is there: the temperature is read every 3 s
  BOOLEAN       Curve;        ///< and the fan threshold follows it (fan curve mode)
  UINTN         Regs;         ///< ICC registers: 00:14.4 BAR4 + 0x184000
  UINTN         Spm;          ///< ICC buffers: 00:14.6 BAR5 + 0x2C000
  UINT64        TscPerSec;
  PS4_CONFIG    Config;
  ///
  /// The HDMI bridge's bring-up as ICC requests (major 0x10, minor 0), built
  /// before the launch: video, audio input, audio enable. Sent again when the
  /// bridge reports that the cable is back (HvFan.c). Length 0: not there.
  ///
  UINT8         Hdmi[3][0x300];
  UINT16        HdmiLen[3];
} HV_FAN;

extern HV_FAN  mHvFan;

/** The last APU temperature the fan loop read over ICC, in degrees C; 0 before the first reading. **/
UINTN
HvFanTemperature (
  VOID
  );

/** HDMI cable events seen and bridge bring-ups done since the launch (HvFan.c). **/
VOID
HvFanHdmiCounters (
  OUT UINTN  *Plugs,
  OUT UINTN  *Unplugs,
  OUT UINTN  *Done,
  OUT UINTN  *Failed
  );

/** Called from every C-handled exit; does at most one ICC step. **/
VOID
HvFanTick (
  VOID
  );

#endif
