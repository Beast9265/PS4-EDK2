/** @file
  Play the PS4 boot splash once on the console GOP. BootLogoLib owns the
  cropped final image and registers only that still with BootLogo2.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
#include <Uefi.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/GraphicsOutput.h>
#include <Protocol/PlatformLogo.h>
#include <Ps4EarlyCon.h>
#include "Satin.h"
#include "StillData.h"

STATIC_ASSERT (sizeof (mStill) == STILL_WIDTH * STILL_HEIGHT, "Invalid still");

STATIC BOOLEAN  mPlayed;

// phase4 and the UEFI timer library both read the same TSC. Allow the
// receiver to lock while DXE runs, then wait only for any remaining time.
STATIC
VOID
WaitForVideo (
  IN EFI_GRAPHICS_OUTPUT_PROTOCOL  *Gop
  )
{
  CONST PS4_EARLY_CON  *Con;
  UINT64               Now;
  UINT64               ElapsedUs;
  UINTN                Remaining;
  CONST UINTN          LeadUs = 2000000;

  Con       = (CONST PS4_EARLY_CON *)(UINTN)PS4_EARLY_CON_PHYS;
  Now       = GetPerformanceCounter ();
  ElapsedUs = 0;
  if ((Con->Signature == PS4_EARLY_CON_SIGNATURE) && (Con->Version == PS4_EARLY_CON_VERSION) &&
      (Con->FbCpu == Gop->Mode->FrameBufferBase) && (Con->VideoStartTsc != 0) &&
      (Now >= Con->VideoStartTsc))
  {
    ElapsedUs = GetTimeInNanoSecond (Now - Con->VideoStartTsc) / 1000;
  }

  Remaining = (ElapsedUs < LeadUs) ? LeadUs - (UINTN)ElapsedUs : 0;
  DEBUG ((DEBUG_INFO, "PS4 logo: HDMI lead %Lu us, remaining %u us\n", ElapsedUs, (UINT32)Remaining));
  while (Remaining > 0) {
    UINTN  Step = (Remaining > 10000) ? 10000 : Remaining;

    if ((gST->ConIn != NULL) && (gST->ConIn->WaitForKey != NULL) &&
        (gBS->CheckEvent (gST->ConIn->WaitForKey) == EFI_SUCCESS))
    {
      break;
    }

    gBS->Stall (Step);
    Remaining -= Step;
  }
}

STATIC
VOID
PlayOnce (
  IN SATIN_STATE                   *State,
  IN EFI_GRAPHICS_OUTPUT_PROTOCOL  *Gop,
  IN EFI_GRAPHICS_OUTPUT_BLT_PIXEL *Bitmap
  )
{
  EFI_STATUS  Status;
  UINT64      Start, Elapsed;
  UINT32      Frame, Next, Count, Waits, Fields;
  UINT64      Begin, Rendered, RenderTicks, BltTicks;

  Fields = 0;
  RenderTicks = 0;
  BltTicks = 0;

  // No callbacks can race Setup or the OS loader. Use the clock, not the
  // number of blits, so a slow GOP skips frames instead of delaying boot.
  Waits = 0;
  Count = 0;
  Next  = 0;
  Start = GetPerformanceCounter ();
  while ((Next < STILL_FRAME) && (Waits < 2700)) {
    if ((gST->ConIn != NULL) && (gST->ConIn->WaitForKey != NULL) &&
        (gBS->CheckEvent (gST->ConIn->WaitForKey) == EFI_SUCCESS))
    {
      break; // Leave the keystroke for BDS.
    }

    Elapsed = GetTimeInNanoSecond (GetPerformanceCounter () - Start);
    Frame   = (UINT32)((Elapsed * SPLASH_FPS) / 1000000000ULL);
    if (Frame >= STILL_FRAME) {
      break;
    }

    if (Frame < Next) {
      ++Waits;
      gBS->Stall (1000);
      continue;
    }

    Begin = GetPerformanceCounter ();
    SatinRender (State, (UINT32 *)Bitmap, Frame);
    Rendered = GetPerformanceCounter ();
    Status = Gop->Blt (
                    Gop, Bitmap, EfiBltBufferToVideo, 0, 0, 0, 0,
                    SPLASH_WIDTH, SPLASH_HEIGHT, SPLASH_WIDTH * sizeof (*Bitmap)
                    );
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_WARN, "PS4 logo: GOP blit failed: %r\n", Status));
      break;
    }

    if (Frame >= FIRST_FIELD) {
      ++Fields;
      RenderTicks += Rendered - Begin;
      BltTicks += GetPerformanceCounter () - Rendered;
    }

    ++Count;
    Next = Frame + 1;
  }

  // A skipped or failed last frame must never leave a coloured border
  // around the small image BootLogoLib is about to draw.
  SatinRender (State, (UINT32 *)Bitmap, STILL_FRAME);
  Status = Gop->Blt (
                  Gop, Bitmap, EfiBltBufferToVideo, 0, 0, 0, 0,
                  SPLASH_WIDTH, SPLASH_HEIGHT, SPLASH_WIDTH * sizeof (*Bitmap)
                  );
  if (EFI_ERROR (Status)) {
    EFI_GRAPHICS_OUTPUT_BLT_PIXEL  Black = { 0, 0, 0, 0 };

    Gop->Blt (Gop, &Black, EfiBltVideoFill, 0, 0, 0, 0, SPLASH_WIDTH, SPLASH_HEIGHT, 0);
  }

  if (Fields != 0) {
    DEBUG ((DEBUG_INFO, "PS4 bloom: %u/%u frames, avg render %Lu us, GOP %Lu us\n",
            Fields, STILL_FRAME - FIRST_FIELD, GetTimeInNanoSecond (RenderTicks) / Fields / 1000,
            GetTimeInNanoSecond (BltTicks) / Fields / 1000));
  }

  DEBUG ((DEBUG_INFO, "PS4 logo: %u frames, BGRT %ux%u\n", Count, STILL_WIDTH, STILL_HEIGHT));
}

STATIC
EFI_STATUS
EFIAPI
Ps4LogoGetImage (
  IN     EDKII_PLATFORM_LOGO_PROTOCOL           *This,
  IN OUT UINT32                                 *Instance,
  OUT    EFI_IMAGE_INPUT                        *Image,
  OUT    EDKII_PLATFORM_LOGO_DISPLAY_ATTRIBUTE  *Attribute,
  OUT    INTN                                   *OffsetX,
  OUT    INTN                                   *OffsetY
  )
{
  EFI_GRAPHICS_OUTPUT_PROTOCOL  *Gop;
  EFI_STATUS                    Status;
  SATIN_STATE                   *State;
  EFI_GRAPHICS_OUTPUT_BLT_PIXEL  *Canvas;
  UINTN                          I;

  if ((Instance == NULL) || (Image == NULL) || (Attribute == NULL) || (OffsetX == NULL) || (OffsetY == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  if (*Instance != 0) {
    return EFI_NOT_FOUND;
  }

  // Allocate the handoff first. If animation memory is scarce the boot
  // manager can still display and publish the normal static logo.
  Image->Bitmap = AllocatePool (sizeof (mStill) * sizeof (*Image->Bitmap));
  if (Image->Bitmap == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  for (I = 0; I < sizeof (mStill); ++I) {
    ((UINT32 *)Image->Bitmap)[I] = mStill[I] * 0x010101U;
  }

  if (!mPlayed) {
    mPlayed = TRUE;
    Status  = gBS->HandleProtocol (gST->ConsoleOutHandle, &gEfiGraphicsOutputProtocolGuid, (VOID **)&Gop);
    if (!EFI_ERROR (Status) && (Gop->Mode != NULL) && (Gop->Mode->Info != NULL) &&
        (Gop->Mode->Info->HorizontalResolution == SPLASH_WIDTH) &&
        (Gop->Mode->Info->VerticalResolution == SPLASH_HEIGHT))
    {
      State = AllocateZeroPool (sizeof (*State));
      if (State != NULL) {
        Canvas = AllocatePool (SPLASH_WIDTH * SPLASH_HEIGHT * sizeof (*Canvas));
        if (Canvas != NULL) {
          WaitForVideo (Gop);
          PlayOnce (State, Gop, Canvas);
          FreePool (Canvas);
        }

        FreePool (State);
      }
    }
  }

  Image->Flags  = 0;
  Image->Width  = STILL_WIDTH;
  Image->Height = STILL_HEIGHT;
  *Attribute    = EdkiiPlatformLogoDisplayAttributeCenter;
  *OffsetX      = 0;
  *OffsetY      = 0;
  ++*Instance;
  return EFI_SUCCESS;
}

STATIC EDKII_PLATFORM_LOGO_PROTOCOL  mPlatformLogo = { Ps4LogoGetImage };

EFI_STATUS
EFIAPI
Ps4LogoDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  return gBS->InstallMultipleProtocolInterfaces (&ImageHandle, &gEdkiiPlatformLogoProtocolGuid, &mPlatformLogo, NULL);
}
