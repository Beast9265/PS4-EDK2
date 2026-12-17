/** @file
  Ps4VramDxe - apply Setup's "GPU memory" (gpu.vram in ps4setup.nv).

  The VRAM carve-out is made by the loader (phase4/vram.c) before UEFI
  starts, and the settings file is on a FAT volume the loader cannot read.
  So at ReadyToBoot (the FAT volumes are connected by then) the wanted size
  is compared with the carve-out of this boot; when they differ it is left
  in the warm area and the firmware restarts once through the loader, which
  resizes the carve-out (e820, MTRRs, memory controller).  The setting is
  the minimum the GPU owns: the OS drivers add system memory on demand.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Guid/EventGroup.h>
#include <Library/DebugLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Library/Ps4ConfigLib.h>

STATIC
VOID
EFIAPI
OnReadyToBoot (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  PS4_CONFIG  Cfg;
  UINT32      Current;
  CHAR16      Msg[96];

  gBS->CloseEvent (Event);

  Ps4ConfigLoad (&Cfg);
  if (!Ps4ConfigVramRequest (&Cfg, &Current)) {
    DEBUG ((DEBUG_INFO, "PS4 VRAM: carve-out %d MiB, gpu.vram %d (0 = auto): nothing to do\n", Current, Cfg.GpuMemMb));
    return;
  }

  DEBUG ((DEBUG_INFO, "PS4 VRAM: carve-out %d MiB, gpu.vram %d (0 = auto): restarting through the loader\n", Current, Cfg.GpuMemMb));
  UnicodeSPrint (Msg, sizeof (Msg), L"\r\nGPU memory: %d MiB -> %d MiB, restarting...\r\n", Current, Cfg.GpuMemMb);
  if ((gST->ConOut != NULL) && (Cfg.GpuMemMb != 0)) {
    gST->ConOut->OutputString (gST->ConOut, Msg);
  }

  // every reset type re-enters the loader (Ps4WarmResetSystemLib); Setup's "save and restart" uses this one
  gRT->ResetSystem (EfiResetCold, EFI_SUCCESS, 0, NULL);
}

EFI_STATUS
EFIAPI
Ps4VramDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_EVENT  Event;

  return EfiCreateEventReadyToBootEx (TPL_CALLBACK, OnReadyToBoot, NULL, &Event);
}
