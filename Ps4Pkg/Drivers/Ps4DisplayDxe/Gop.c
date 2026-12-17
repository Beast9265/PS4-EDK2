/** @file
  EFI_GRAPHICS_OUTPUT_PROTOCOL on the PS4 HDMI output (single 1920x1080 mode).

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <PiDxe.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/DxeServicesTableLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/TimerLib.h>
#include <Protocol/SimpleFileSystem.h>
#include <Protocol/LoadedImage.h>
#include <Guid/EventGroup.h>
#include <Ps4EarlyCon.h>
#include "Ps4Display.h"

#define PS4_FB_WIDTH   1920
#define PS4_FB_HEIGHT  1080


/**
  The display engine reads VRAM without snooping the CPU caches, so push
  the touched rectangle out to memory after every write to the framebuffer.
**/
STATIC
VOID
FlushRect (
  IN PS4_DISPLAY_DEV  *Dev,
  IN UINTN            X,
  IN UINTN            Y,
  IN UINTN            Width,
  IN UINTN            Height
  )
{
  UINTN  Row;
  UINTN  Pitch;

  Pitch = Dev->ModeInfo.PixelsPerScanLine * 4;
  for (Row = Y; Row < Y + Height; Row++) {
    WriteBackDataCacheRange ((VOID *)(UINTN)(Dev->VramCpu + Row * Pitch + X * 4), Width * 4);
  }
}

STATIC
EFI_STATUS
EFIAPI
Ps4GopQueryMode (
  IN  EFI_GRAPHICS_OUTPUT_PROTOCOL          *This,
  IN  UINT32                                ModeNumber,
  OUT UINTN                                 *SizeOfInfo,
  OUT EFI_GRAPHICS_OUTPUT_MODE_INFORMATION  **Info
  )
{
  PS4_DISPLAY_DEV  *Dev;

  Dev = PS4_DISPLAY_FROM_GOP (This);
  if ((ModeNumber != 0) || (SizeOfInfo == NULL) || (Info == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  *Info = AllocateCopyPool (sizeof (Dev->ModeInfo), &Dev->ModeInfo);
  if (*Info == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  *SizeOfInfo = sizeof (Dev->ModeInfo);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
Ps4GopSetMode (
  IN EFI_GRAPHICS_OUTPUT_PROTOCOL  *This,
  IN UINT32                        ModeNumber
  )
{
  PS4_DISPLAY_DEV                *Dev;
  EFI_GRAPHICS_OUTPUT_BLT_PIXEL  Black;
  EFI_STATUS                     Status;

  Dev = PS4_DISPLAY_FROM_GOP (This);
  if (ModeNumber != 0) {
    return EFI_UNSUPPORTED;
  }

  Ps4DisplayStopEarlyCon (Dev);

  ZeroMem (&Black, sizeof (Black));
  Status = FrameBufferBlt (
             Dev->FbConfig,
             &Black,
             EfiBltVideoFill,
             0,
             0,
             0,
             0,
             PS4_FB_WIDTH,
             PS4_FB_HEIGHT,
             0
             );
  AsmWbinvd ();
  return Status;
}

STATIC
EFI_STATUS
EFIAPI
Ps4GopBlt (
  IN     EFI_GRAPHICS_OUTPUT_PROTOCOL       *This,
  IN OUT EFI_GRAPHICS_OUTPUT_BLT_PIXEL      *BltBuffer OPTIONAL,
  IN     EFI_GRAPHICS_OUTPUT_BLT_OPERATION  BltOperation,
  IN     UINTN                              SourceX,
  IN     UINTN                              SourceY,
  IN     UINTN                              DestinationX,
  IN     UINTN                              DestinationY,
  IN     UINTN                              Width,
  IN     UINTN                              Height,
  IN     UINTN                              Delta
  )
{
  PS4_DISPLAY_DEV  *Dev;
  EFI_TPL          OldTpl;
  EFI_STATUS       Status;

  Dev    = PS4_DISPLAY_FROM_GOP (This);
  OldTpl = gBS->RaiseTPL (TPL_NOTIFY);
  Ps4DisplayStopEarlyCon (Dev);
  Status = FrameBufferBlt (
             Dev->FbConfig,
             BltBuffer,
             BltOperation,
             SourceX,
             SourceY,
             DestinationX,
             DestinationY,
             Width,
             Height,
             Delta
             );
  if (!EFI_ERROR (Status) && (BltOperation != EfiBltVideoToBltBuffer)) {
    FlushRect (Dev, DestinationX, DestinationY, Width, Height);
  }

  gBS->RestoreTPL (OldTpl);
  return Status;
}

/**
  Progress marker (as PSWloader does on the PS5): a white 96x96 square at
  the top left when the OS loader calls ExitBootServices.  Windows does not
  redraw before its spinner, so a visible square means winload got as far
  as ExitBootServices and any hang is in the kernel.
**/
STATIC
VOID
EFIAPI
Ps4GopEbsMark (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  PS4_DISPLAY_DEV  *Dev;
  volatile UINT32  *Fb;
  UINT32           X;
  UINT32           Y;

  Dev = Context;
  Ps4DisplayStopEarlyCon (Dev);
  Fb  = (volatile UINT32 *)(UINTN)Dev->GopMode.FrameBufferBase;
  for (Y = 0; Y < 96; Y++) {
    for (X = 0; X < 96; X++) {
      Fb[Y * Dev->ModeInfo.PixelsPerScanLine + X] = 0x00FFFFFF;
    }
  }

  AsmWbinvd ();
}

EFI_STATUS
Ps4GopInit (
  IN OUT PS4_DISPLAY_DEV  *Dev
  )
{
  EFI_STATUS  Status;
  UINTN       FbSize;

  FbSize = (UINTN)PS4_FB_WIDTH * PS4_FB_HEIGHT * 4;

  Dev->ModeInfo.Version              = 0;
  Dev->ModeInfo.HorizontalResolution = PS4_FB_WIDTH;
  Dev->ModeInfo.VerticalResolution   = PS4_FB_HEIGHT;
  Dev->ModeInfo.PixelFormat          = PixelBlueGreenRedReserved8BitPerColor;
  Dev->ModeInfo.PixelsPerScanLine    = PS4_FB_WIDTH;

  Dev->GopMode.MaxMode         = 1;
  Dev->GopMode.Mode            = 0;
  Dev->GopMode.Info            = &Dev->ModeInfo;
  Dev->GopMode.SizeOfInfo      = sizeof (Dev->ModeInfo);
  Dev->GopMode.FrameBufferBase = Dev->VramCpu;
  Dev->GopMode.FrameBufferSize = FbSize;

  Dev->Gop.QueryMode = Ps4GopQueryMode;
  Dev->Gop.SetMode   = Ps4GopSetMode;
  Dev->Gop.Blt       = Ps4GopBlt;
  Dev->Gop.Mode      = &Dev->GopMode;

  {
    EFI_EVENT  Ev;

    gBS->CreateEventEx (EVT_NOTIFY_SIGNAL, TPL_NOTIFY, Ps4GopEbsMark, Dev, &gEfiEventBeforeExitBootServicesGuid, &Ev);
  }

  // The framebuffer is VRAM carved out of system RAM; make CPU writes reach
  // it promptly (write-combining) so the display engine sees them.
  // The range is a power of two (8 MiB for 1080p): one variable MTRR.  The exact
  // size needed four more for the tail, which no longer fit once the carve-out
  // is smaller than 2 GiB and the RAM after it takes MTRRs of its own (256 MiB:
  // 7 of the 8 are in use with this range).
  {
    UINT64  WcSize = GetPowerOfTwo64 (FbSize);

    if (WcSize < FbSize) {
      WcSize = LShiftU64 (WcSize, 1);
    }

    Status = gDS->SetMemorySpaceAttributes (Dev->VramCpu, WcSize, EFI_MEMORY_WC);
  }

  DEBUG ((DEBUG_INFO, "PS4 display: framebuffer WC: %r\n", Status));

  Dev->FbConfigSize = 0;
  Status            = FrameBufferBltConfigure (
                        (VOID *)(UINTN)Dev->VramCpu,
                        &Dev->ModeInfo,
                        Dev->FbConfig,
                        &Dev->FbConfigSize
                        );
  if (Status == RETURN_BUFFER_TOO_SMALL) {
    Dev->FbConfig = AllocatePool (Dev->FbConfigSize);
    if (Dev->FbConfig == NULL) {
      return EFI_OUT_OF_RESOURCES;
    }

    Status = FrameBufferBltConfigure (
               (VOID *)(UINTN)Dev->VramCpu,
               &Dev->ModeInfo,
               Dev->FbConfig,
               &Dev->FbConfigSize
               );
  }

  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (Dev->EarlyCon != NULL) {
    // Keep phase4's black or diagnostic surface until
    // the GOP is first used (SetMode / Blt / ExitBootServices stop the console)
    return EFI_SUCCESS;
  }

  Dce8SetPrimarySurface (Dev, Dev->VramMc, PS4_FB_WIDTH, PS4_FB_HEIGHT, PS4_FB_WIDTH);
  return Ps4GopSetMode (&Dev->Gop, 0);
}

VOID
Ps4DisplayStopEarlyCon (
  IN PS4_DISPLAY_DEV  *Dev
  )
{
  PS4_EARLY_CON  *Con;

  Con = Dev->EarlyCon;
  if (Con != NULL) {
    Dev->EarlyCon = NULL;
    Con->Enabled  = 0;
    DEBUG ((DEBUG_INFO, "PS4 display: early console stopped, GOP takes the screen\n"));
  }
}
