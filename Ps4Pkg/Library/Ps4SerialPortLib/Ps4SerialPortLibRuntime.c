/** @file
  Runtime variant of Ps4SerialPortLib: stops drawing on the early console at
  ExitBootServices, so the module never touches the console page (or the
  framebuffer) once the OS owns the memory and the mappings.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Guid/EventGroup.h>
#include <Library/UefiBootServicesTableLib.h>

extern BOOLEAN  mPs4EarlyConOff;

RETURN_STATUS
EFIAPI
BaseSerialPortLib16550 (
  VOID
  );

STATIC
VOID
EFIAPI
Ps4EarlyConExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  mPs4EarlyConOff = TRUE;
}

EFI_STATUS
EFIAPI
Ps4SerialPortLibRuntimeConstructor (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_EVENT  Event;

  if (EFI_ERROR (
        SystemTable->BootServices->CreateEventEx (
                                     EVT_NOTIFY_SIGNAL,
                                     TPL_NOTIFY,
                                     Ps4EarlyConExitBootServices,
                                     NULL,
                                     &gEfiEventExitBootServicesGuid,
                                     &Event
                                     )
        ))
  {
    mPs4EarlyConOff = TRUE;     // no way to learn about ExitBootServices: never draw
  }

  return BaseSerialPortLib16550 ();
}
