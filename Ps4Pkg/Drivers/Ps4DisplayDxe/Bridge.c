/** @file
  ICC link and MN864729 bridge bring-up for the PS4 display path:
  ICC service 0x10 init -> bridge hot-plug/EDID events -> HDMI video enable.
  Register dumps for comparison with Linux are built with PS4_DISPLAY_DIAG.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/Mn864729Lib.h>
#include <Library/Ps4IccLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include "Ps4Display.h"

#define PS4_ICC_SERVICE_INIT_MAJOR  0x01
#define PS4_ICC_BRIDGE_SERVICE      0x10
#define BRIDGE_EVENT_UNPLUG         1
#define BRIDGE_EVENT_PLUG           2

#define GPU_MMIO                    0xE4800000UL

typedef struct {
  BOOLEAN    SeenEvent;
  BOOLEAN    Plugged;
  UINTN      EdidBlocks;
  UINT8      Edid[4 * 128];
} BRIDGE_STATE;

STATIC BRIDGE_STATE  mBridge;

STATIC
VOID
EFIAPI
OnIccEvent (
  IN UINT8        Major,
  IN UINT16       Minor,
  IN CONST UINT8  *Data,
  IN UINTN        Length,
  IN VOID         *Context
  )
{
  BRIDGE_STATE  *B;
  UINTN         Blocks;

  B = (BRIDGE_STATE *)Context;
  if ((Major != PS4_ICC_BRIDGE_SERVICE) || (Length < 4)) {
    return;
  }

  // Bridge event payload: [0] service (0x10), [1] code (1 unplug, 2 plug),
  // [2..3] EDID size (LE), then the EDID blocks.
  if (Data[0] != PS4_ICC_BRIDGE_SERVICE) {
    return;
  }

  B->SeenEvent = TRUE;
  if (Data[1] == BRIDGE_EVENT_UNPLUG) {
    B->Plugged    = FALSE;
    B->EdidBlocks = 0;
    DEBUG ((DEBUG_INFO, "PS4 display: bridge event: HDMI unplugged\n"));
  } else if (Data[1] == BRIDGE_EVENT_PLUG) {
    UINTN  Size;

    Size   = Data[2] | ((UINTN)Data[3] << 8);
    Blocks = MIN (Size, Length - 4) / 128;
    if (Blocks > 4) {
      Blocks = 4;
    }

    B->Plugged    = TRUE;
    B->EdidBlocks = Blocks;
    CopyMem (B->Edid, Data + 4, Blocks * 128);
    // The bridge mangles the first EDID header byte; restore 00 FF..FF 00
    // and fix the block checksum accordingly.
    if ((Blocks > 0) && (B->Edid[0] != 0) && (B->Edid[1] == 0xFF) && (B->Edid[6] == 0xFF) && (B->Edid[7] == 0)) {
      B->Edid[127] = (UINT8)(B->Edid[127] + B->Edid[0]);
      B->Edid[0]   = 0;
    }

    DEBUG ((DEBUG_INFO, "PS4 display: bridge event: HDMI plugged, EDID %d bytes, %d blocks\n", Size, Blocks));
  } else {
    DEBUG ((DEBUG_INFO, "PS4 display: bridge event code %x\n", Data[1]));
  }
}

#ifdef PS4_DISPLAY_DIAG
STATIC
VOID
DumpBridgeRange (
  IN UINT16  Start,
  IN UINT16  Count
  )
{
  UINT8       Buf[128];
  UINT16      Off;
  UINTN       Index;
  EFI_STATUS  Status;

  for (Off = 0; Off < Count; Off += 128) {
    Status = MnReadRegs ((UINT16)(Start + Off), 128, Buf);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "MNREG %04x: read failed %r\n", Start + Off, Status));
      continue;
    }

    for (Index = 0; Index < 128; Index += 16) {
      CHAR8  Line[16 * 3 + 1];
      UINTN  B;

      for (B = 0; B < 16; B++) {
        Line[B * 3]     = ' ';
        Line[B * 3 + 1] = "0123456789abcdef"[Buf[Index + B] >> 4];
        Line[B * 3 + 2] = "0123456789abcdef"[Buf[Index + B] & 0xF];
      }

      Line[16 * 3] = '\0';
      DEBUG ((DEBUG_INFO, "MNREG %04x:%a\n", Start + Off + Index, Line));
    }
  }
}
#endif

#ifdef PS4_DISPLAY_DIAG
STATIC
VOID
DumpGpuDp (
  VOID
  )
{
  // DCE8 dword register indices (dce_8_0_d.h)
  STATIC CONST struct {
    UINT32         Reg;
    CONST CHAR8    *Name;
  } Regs[] = {
    { 0x1b9c, "CRTC0_CRTC_CONTROL"      },
    { 0x1b9d, "CRTC0_CRTC_BLANK_CONTROL"},
    { 0x1ba6, "CRTC0_FRAME_COUNT"       },
    { 0x0140, "CRTC0_PIXEL_RATE_CNTL"   },
    { 0x1c00, "DIG0_DIG_FE_CNTL"        },
    { 0x1c01, "DIG0_DIG_OUTPUT_CRC_CNTL"},
    { 0x1cc0, "DP0_DP_LINK_CNTL"        },
    { 0x1cc3, "DP0_DP_VID_STREAM_CNTL"  },
  };
  UINTN  Index;

  for (Index = 0; Index < ARRAY_SIZE (Regs); Index++) {
    DEBUG ((DEBUG_INFO, "GPUREG %05x %-26a = %08x\n", Regs[Index].Reg, Regs[Index].Name, MmioRead32 (GPU_MMIO + Regs[Index].Reg * 4)));
  }
}
#endif


#ifdef PS4_DISPLAY_DIAG
STATIC
VOID
DumpBridgeAll (
  IN CONST CHAR8  *Tag
  )
{
  STATIC CONST struct {
    UINT16    Start;
    UINT16    Count;
  } Ranges[] = {
    { 0x1000, 0x100 }, { 0x1E00, 0x80 }, { 0x6000, 0x100 }, { 0x6A00, 0x80 },
    { 0x7000, 0x100 }, { 0x7200, 0x80 }, { 0x7600, 0x100 }, { 0x7A80, 0x80 },
  };
  UINTN  Index;

  DEBUG ((DEBUG_INFO, "MNDUMP %a\n", Tag));
  for (Index = 0; Index < ARRAY_SIZE (Ranges); Index++) {
    DumpBridgeRange (Ranges[Index].Start, Ranges[Index].Count);
  }
}
#endif

EFI_STATUS
Ps4BridgeBringUp (
  VOID
  )
{
  EFI_STATUS    Status;
  UINT8         Service;
  UINT8         Reply[0x30];
  UINTN         ReplyLength;
  STATIC MN_CQ  Q;

  Status = Ps4IccInit ();
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Ps4IccSetEventHandler (OnIccEvent, &mBridge);

  // Enable the ICC service that carries the bridge's I2C command queue.
  Service = PS4_ICC_BRIDGE_SERVICE;
  Status  = Ps4IccCommand (PS4_ICC_SERVICE_INIT_MAJOR, 0, &Service, 1, Reply, sizeof (Reply), &ReplyLength);
  DEBUG ((DEBUG_INFO, "PS4 display: ICC service %x init: %r\n", Service, Status));
  if (EFI_ERROR (Status)) {
    return Status;
  }

  // Hot-plug / EDID events; the bridge reports the current state right away.
  MnCqInit (&Q);
  MnCqEventControl (&Q, TRUE);
  Status = MnCqExec (&Q);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Ps4IccPollEvents (500000);
  DEBUG ((DEBUG_INFO, "PS4 display: hdmi %a, %d EDID blocks\n", mBridge.Plugged ? "plugged" : "not plugged", mBridge.EdidBlocks));

 #ifdef PS4_DISPLAY_DIAG
  DumpGpuDp ();
  DumpBridgeAll ("before video enable");
 #endif

  Status = Mn864729EnableVideo (16 /* CEA VIC 16: 1920x1080p60 */, FALSE);

 #ifdef PS4_DISPLAY_DIAG
  DumpGpuDp ();
  DumpBridgeAll ("after video enable");
 #endif
  return Status;
}
