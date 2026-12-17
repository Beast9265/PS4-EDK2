/** @file
  Minimal DCE 8 (Liverpool) display controller programming for CRTC0.

  The CRTC timing (1920x1080@60) and the DP link are left running by the
  previous OS; only the primary graphics surface is (re)programmed here.
  Register indices are dword offsets into the GPU MMIO BAR (dce_8_0_d.h).

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include "Ps4Display.h"

#define mmMC_VM_FB_LOCATION                    0x0809
#define mmMC_VM_FB_OFFSET                      0x081A
#define mmGRPH_ENABLE                          0x1A00
#define mmGRPH_CONTROL                         0x1A01
#define mmGRPH_PRIMARY_SURFACE_ADDRESS         0x1A04
#define mmGRPH_SECONDARY_SURFACE_ADDRESS       0x1A05
#define mmGRPH_PITCH                           0x1A06
#define mmGRPH_PRIMARY_SURFACE_ADDRESS_HIGH    0x1A07
#define mmGRPH_SECONDARY_SURFACE_ADDRESS_HIGH  0x1A08
#define mmGRPH_SURFACE_OFFSET_X                0x1A09
#define mmGRPH_SURFACE_OFFSET_Y                0x1A0A
#define mmGRPH_X_START                         0x1A0B
#define mmGRPH_Y_START                         0x1A0C
#define mmGRPH_X_END                           0x1A0D
#define mmGRPH_Y_END                           0x1A0E
#define mmGRPH_FLIP_CONTROL                    0x1A12
#define mmLB_DESKTOP_HEIGHT                    0x1AC3
#define mmVIEWPORT_START                       0x1B5C
#define mmVIEWPORT_SIZE                        0x1B5D
#define mmCRTC_BLANK_CONTROL                   0x1B9D

// GRPH_CONTROL: GRPH_DEPTH=2 (32bpp), GRPH_FORMAT=0 (ARGB8888), linear
#define GRPH_CONTROL_ARGB8888_LINEAR  0x00000002

STATIC
VOID
W (
  IN PS4_DISPLAY_DEV  *Dev,
  IN UINT32           Reg,
  IN UINT32           Value
  )
{
  MmioWrite32 (Dev->Mmio + Reg * 4, Value);
}

STATIC
UINT32
R (
  IN PS4_DISPLAY_DEV  *Dev,
  IN UINT32           Reg
  )
{
  return MmioRead32 (Dev->Mmio + Reg * 4);
}

/**
  VRAM on the PS4 is a carve-out of system RAM: the memory controller maps
  it at MC_VM_FB_LOCATION (GPU view, 16 MiB units) and it lives at
  MC_VM_FB_OFFSET (CPU physical, 4 MiB units).
**/
EFI_STATUS
Dce8LocateVram (
  IN OUT PS4_DISPLAY_DEV  *Dev
  )
{
  Dev->VramMc  = (UINT64)(R (Dev, mmMC_VM_FB_LOCATION) & 0xFFFF) << 24;
  Dev->VramCpu = (UINT64)R (Dev, mmMC_VM_FB_OFFSET) << 22;
  DEBUG ((DEBUG_INFO, "PS4 display: VRAM cpu %lx mc %lx\n", Dev->VramCpu, Dev->VramMc));
  return ((Dev->VramMc == 0) || (Dev->VramCpu == 0)) ? EFI_NOT_FOUND : EFI_SUCCESS;
}

VOID
Dce8SetPrimarySurface (
  IN PS4_DISPLAY_DEV  *Dev,
  IN UINT64           SurfaceMc,
  IN UINT32           Width,
  IN UINT32           Height,
  IN UINT32           PitchPixels
  )
{
  W (Dev, mmGRPH_FLIP_CONTROL, 0);
  W (Dev, mmGRPH_CONTROL, GRPH_CONTROL_ARGB8888_LINEAR);
  W (Dev, mmGRPH_PRIMARY_SURFACE_ADDRESS_HIGH, (UINT32)(SurfaceMc >> 32));
  W (Dev, mmGRPH_SECONDARY_SURFACE_ADDRESS_HIGH, (UINT32)(SurfaceMc >> 32));
  W (Dev, mmGRPH_PRIMARY_SURFACE_ADDRESS, (UINT32)SurfaceMc & ~0xFFu);
  W (Dev, mmGRPH_SECONDARY_SURFACE_ADDRESS, (UINT32)SurfaceMc & ~0xFFu);
  W (Dev, mmGRPH_SURFACE_OFFSET_X, 0);
  W (Dev, mmGRPH_SURFACE_OFFSET_Y, 0);
  W (Dev, mmGRPH_X_START, 0);
  W (Dev, mmGRPH_Y_START, 0);
  W (Dev, mmGRPH_X_END, Width);
  W (Dev, mmGRPH_Y_END, Height);
  W (Dev, mmGRPH_PITCH, PitchPixels);
  W (Dev, mmLB_DESKTOP_HEIGHT, Height);
  W (Dev, mmVIEWPORT_START, 0);
  W (Dev, mmVIEWPORT_SIZE, (Width << 16) | Height);
  W (Dev, mmGRPH_ENABLE, 1);
  W (Dev, mmCRTC_BLANK_CONTROL, 0);

  //
  // Issue #11: put the rest of pipe 0 into the plain state amdgpu leaves it
  // in (register diff UEFI vs Linux after amdgpu took over, same boot).
  // Orbis leaves the scaler with filter taps, the input/output CSC, input
  // gamma, denorm and a line-buffer format of its own enabled, plus a second
  // graphics pipe (DCP1) fetching memory - the speckles / noise disappear
  // the moment amdgpu reprograms these.
  //
  // dce_v8_0_crtc_load_lut: input gamma goes through the legacy LUT, so it
  // must be loaded (identity ramp) - Orbis' LUT contents are garbage for us
  {
    UINT32  I;

    W (Dev, 0x1A35, 0);          // INPUT_CSC_CONTROL: bypass
    W (Dev, 0x1A2D, 0x10);       // PRESCALE_GRPH_CONTROL: bypass
    W (Dev, 0x1A31, 0x10);       // PRESCALE_OVL_CONTROL: bypass
    W (Dev, 0x1A10, 0);          // INPUT_GAMMA_CONTROL: use LUT
    W (Dev, 0x1A80, 0);          // DC_LUT_CONTROL
    W (Dev, 0x1A81, 0);
    W (Dev, 0x1A82, 0);
    W (Dev, 0x1A83, 0);          // black offsets
    W (Dev, 0x1A84, 0xFFFF);
    W (Dev, 0x1A85, 0xFFFF);
    W (Dev, 0x1A86, 0xFFFF);     // white offsets
    W (Dev, 0x1A78, 0);          // DC_LUT_RW_MODE
    W (Dev, 0x1A7E, 7);          // DC_LUT_WRITE_EN_MASK
    W (Dev, 0x1A79, 0);          // DC_LUT_RW_INDEX
    for (I = 0; I < 256; I++) {
      UINT32  V = (I << 8) | I;  // 16-bit identity

      W (Dev, 0x1A7C, ((V & 0xFFC0) << 14) | ((V & 0xFFC0) << 4) | (V >> 6));
    }

    W (Dev, 0x1A58, 0);          // DEGAMMA_CONTROL: bypass
    W (Dev, 0x1A59, 0);          // GAMUT_REMAP_CONTROL: bypass
    W (Dev, 0x1AA0, 0);          // REGAMMA_CONTROL: bypass
    W (Dev, 0x1A3C, 0);          // OUTPUT_CSC_CONTROL: bypass
    W (Dev, 0x1A50, 0);          // DENORM_CONTROL
    W (Dev, 0x1ABC, 2);          // ALPHA_CONTROL: cursor alpha blend
  }
  W (Dev, 0x1AC0, 0);            // LB_DATA_FORMAT
  W (Dev, 0x1B42, 0);            // SCL_MODE
  W (Dev, 0x1B43, 0);            // SCL_TAP_CONTROL
  W (Dev, 0x1B45, 2);            // SCL_BYPASS_CONTROL: bypass
  W (Dev, 0x1B47, 0);            // SCL_AUTOMATIC_MODE_CONTROL
  W (Dev, 0x1BF2, 0x11);         // FMT_BIT_DEPTH_CONTROL: truncate to 8 bpc
  W (Dev, 0x1BBE, 0);            // MASTER_UPDATE_MODE
  W (Dev, 0x1D00, 0);            // DCP1_GRPH_ENABLE: second pipe off
}

// ---- HDMI audio (DCE8 audio side) -------------------------------------------------------------------------------
// The APU's HD Audio controller (1002:9921) clocks its stream from DCCG audio DTO0, which must be 24 MHz expressed
// against the pixel clock of the CRTC the audio follows (phase/module = 24000 kHz / pixel clock); at its reset value
// audio runs at about 0.62x speed. The HDMI codec (1002:aa01) reports presence and the sink's capabilities (ELD)
// from the endpoint registers of the pin the display drives. Same programming as Linux amdgpu (dce_v8_0 audio_set_dto,
// audio_write_speaker_allocation/sad_regs, audio_enable; PS4 DTO in the modeset path).
#define mmDCCG_AUDIO_DTO_SOURCE                0x016B
#define mmDCCG_AUDIO_DTO0_PHASE                0x016C
#define mmDCCG_AUDIO_DTO0_MODULE               0x016D
#define mmAZALIA_F0_CODEC_ENDPOINT_INDEX       0x1780
#define mmAZALIA_F0_CODEC_ENDPOINT_DATA        0x1781
#define ixAZ_PIN_CHANNEL_SPEAKER               0x25
#define ixAZ_PIN_AUDIO_DESCRIPTOR0             0x28
#define ixAZ_PIN_HOT_PLUG_CONTROL              0x54
#define ixAZ_PIN_RESPONSE_CONFIGURATION_DEFAULT 0x56
#define AZ_SPEAKER_HDMI_CONNECTION             0x00010000
#define AZ_HOT_PLUG_AUDIO_ENABLED              0x80000000

// The three audio endpoints of this DCE (pin register blocks, offsets from the first)
STATIC CONST UINT32  mAzPinOffsets[] = { 0x0, 0x6, 0xC };

STATIC
UINT32
AzRead (
  IN PS4_DISPLAY_DEV  *Dev,
  IN UINT32           Pin,
  IN UINT32           Index
  )
{
  W (Dev, mmAZALIA_F0_CODEC_ENDPOINT_INDEX + Pin, Index);
  return R (Dev, mmAZALIA_F0_CODEC_ENDPOINT_DATA + Pin);
}

STATIC
VOID
AzWrite (
  IN PS4_DISPLAY_DEV  *Dev,
  IN UINT32           Pin,
  IN UINT32           Index,
  IN UINT32           Value
  )
{
  W (Dev, mmAZALIA_F0_CODEC_ENDPOINT_INDEX + Pin, Index);
  W (Dev, mmAZALIA_F0_CODEC_ENDPOINT_DATA + Pin, Value);
}

/**
  Audio for the DP output that the MN864729 turns into HDMI: DTO0 from the CRTC's pixel clock, then the first
  connected endpoint pin as an HDMI sink of stereo LPCM.

  The ELD offers 44.1 kHz only. Through this bridge 48 kHz plays distorted (PS4 Linux, linux-psx 0176: "native 48 kHz
  playback is robotic while 44.1 kHz is clean"), and Windows opens the device at the highest rate the sink lists.
**/
VOID
Dce8EnableAudio (
  IN PS4_DISPLAY_DEV  *Dev,
  IN UINT8            Crtc,
  IN UINT32           PixelClockKhz
  )
{
  UINT32  Pin;
  UINT32  i;
  UINT32  Connectivity;

  W (Dev, mmDCCG_AUDIO_DTO_SOURCE, Crtc & 0x7);
  W (Dev, mmDCCG_AUDIO_DTO0_PHASE, 24 * 1000);
  W (Dev, mmDCCG_AUDIO_DTO0_MODULE, PixelClockKhz);

  Pin = mAzPinOffsets[0];
  for (i = 0; i < ARRAY_SIZE (mAzPinOffsets); i++) {
    Connectivity = AzRead (Dev, mAzPinOffsets[i], ixAZ_PIN_RESPONSE_CONFIGURATION_DEFAULT) >> 30;
    if (Connectivity != 1) {      // 1: no physical connection
      Pin = mAzPinOffsets[i];
      break;
    }
  }

  AzWrite (Dev, Pin, ixAZ_PIN_HOT_PLUG_CONTROL, 0);
  // HDMI sink, speaker allocation 1: front left/right
  AzWrite (Dev, Pin, ixAZ_PIN_CHANNEL_SPEAKER, AZ_SPEAKER_HDMI_CONNECTION | 0x01);
  // LPCM descriptor: 2 channels (field = channels - 1), 44.1 kHz (CEA SAD bit 1), 16/20/24 bit, stereo 44.1 kHz
  AzWrite (Dev, Pin, ixAZ_PIN_AUDIO_DESCRIPTOR0, (0x02u << 24) | (0x07u << 16) | (0x02u << 8) | 0x01u);
  AzWrite (Dev, Pin, ixAZ_PIN_HOT_PLUG_CONTROL, AZ_HOT_PLUG_AUDIO_ENABLED);

  DEBUG ((DEBUG_INFO, "PS4 display: audio DTO0 crtc %d 24000/%d, endpoint pin 0x%x enabled\n", Crtc, PixelClockKhz, Pin));
}
