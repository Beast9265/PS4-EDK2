/** @file
  Ps4FanDxe - program the fan settings of ps4setup.nv before an OS starts.

  At ReadyToBoot (the FAT volumes are connected by then) the fixed
  threshold, or the curve's stand-in threshold, goes to the system
  controller.  Under Windows the hypervisor then moves it with the curve
  (HvFan.c).  "auto" leaves the controller alone.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Guid/EventGroup.h>
#include <Library/DebugLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Library/Ps4ConfigLib.h>
#include <Library/Ps4FanLib.h>

STATIC
VOID
EFIAPI
OnReadyToBoot (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  PS4_CONFIG  Cfg;
  UINTN       Temp, Old, New;
  EFI_STATUS  Status;

  gBS->CloseEvent (Event);

  Ps4ConfigLoad (&Cfg);
  Temp = 0;
  Old  = 0;
  Ps4FanReadTemp (&Temp);
  Ps4FanGetThreshold (&Old);

  New = Ps4FanStaticThreshold (&Cfg);
  if (New == 0) {
    DEBUG ((DEBUG_INFO, "PS4 FAN: auto, APU %d C, threshold %d C\n", Temp, Old));
  } else {
    Status = Ps4FanSetThreshold (New);
    DEBUG ((DEBUG_INFO, "PS4 FAN: mode %d, APU %d C, threshold %d -> %d C: %r\n", Cfg.FanMode, Temp, Old, New, Status));
  }
}

EFI_STATUS
EFIAPI
Ps4FanDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_EVENT  Event;

  return EfiCreateEventReadyToBootEx (TPL_CALLBACK, OnReadyToBoot, NULL, &Event);
}
