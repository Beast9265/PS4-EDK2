/** @file
  MN864729 (PS4 Slim) DP-receiver -> HDMI-transmitter bring-up.

  Register map knowledge (16-bit addresses inside the bridge):
    0x1000-0x10FF  HDMI TX PHY / clock (0x10C5 TX drive, 0x10C7 TMDS clock
                   config, 0x10F6 update-done flags, 0x1034 output enable)
    0x1E00-0x1E0F  TX power / output gating (0x1E00, 0x1E02)
    0x6000-0x60FF  DP receiver (0x6005 reset, 0x6020 RX control,
                   0x60F8/0x60F9 link status: 0xFF / 0x1A when locked)
    0x6A00-0x6A0F  DP receiver lane/link config (0x6A01, 0x6A03)
    0x7000-0x70FF  HDMI TX system / video path (0x7005 TSYSCTRL bit7 = HDMI,
                   0x7009 TDPCMODE, 0x7011 UPDCTRL, 0x7040 VINCNT, 0x705F
                   VMUTECNT, 0x7070-0x7075 timing/VIC, 0x70C0-0x70C5 colour)
    0x7200-0x72FF  InfoFrames (0x7202 PKTENA, 0x7203 INFENA, 0x7204 update
                   request, 0x7225-0x7228 AVI InfoFrame)
    0x7A80-0x7AFF  HDCP / DDC (0x7A8B HDCPEN)

  Sequence for a non-4K CEA mode (e.g. VIC 16, 1080p60):
    1. reset DP receiver and wait for it to report lock
    2. power the TX path, select HDMI, program VIC / colour space / AVI
    3. request InfoFrame update, enable output, unmute video, HDCP off

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/DebugLib.h>
#include <Library/Mn864729Lib.h>
#include "Ps4Display.h"


STATIC MN_CQ  mQ;

/**
  Reset the bridge's DP receiver and wait until it locks to the GPU's
  DP main link, then select HDMI output and program the video format.
**/
EFI_STATUS
Mn864729EnableVideo (
  IN UINT8    Vic,
  IN BOOLEAN  Cuh12xx
  )
{
  EFI_STATUS  Status;

  MnBuildEnableVideo (&mQ, Vic, Cuh12xx);
  Status = MnCqExec (&mQ);
  DEBUG ((DEBUG_INFO, "MN864729: video enable (VIC %d): %r\n", Vic, Status));
  return Status;
}

/**
  The bridge's HDMI audio path: audio input from the DP stream, audio sample and audio InfoFrame packets on the HDMI
  output. Run after Mn864729EnableVideo, as PS4 Linux's ps4_bridge enable does (its "AUDIO preinit" sequences for
  the MN864729); without it the bridge forwards no audio although the GPU side sends it.
**/
EFI_STATUS
Mn864729EnableAudio (
  VOID
  )
{
  EFI_STATUS  Status;

  // audio input configuration
  MnBuildAudioInput (&mQ);
  Status = MnCqExec (&mQ);
  DEBUG ((DEBUG_INFO, "MN864729: audio input: %r\n", Status));
  if (EFI_ERROR (Status)) {
    return Status;
  }

  // audio InfoFrame (2 channels, sample size and rate from the stream), update, audio packets on
  MnBuildAudioEnable (&mQ);
  Status = MnCqExec (&mQ);
  DEBUG ((DEBUG_INFO, "MN864729: audio enable: %r\n", Status));
  return Status;
}
