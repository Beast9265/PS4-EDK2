/** @file
  PS4 display driver (UEFI driver model).

  Binds to the Liverpool GPU (1002:9923, PCI display class). Start():
    1. ICC + MN864729 bridge bring-up (HDMI output, 1080p60)
    2. point DCE CRTC0 at a framebuffer at the start of VRAM
    3. create a child handle (GPU path + ACPI _ADR display node) with
       EFI_GRAPHICS_OUTPUT_PROTOCOL, which BDS adds to ConOut.

  The DP link from the GPU to the bridge is the one the previous OS (Orbis)
  trained; retraining / other modes need the ATOM path (TODO).

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <PiDxe.h>
#include <IndustryStandard/Pci.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/TimerLib.h>
#include <Library/DevicePathLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Library/DxeServicesTableLib.h>
#include <Ps4EarlyCon.h>
#include "Ps4Display.h"

#define GPU_MMIO_BAR_OFFSET  0x24   // rmmio BAR

STATIC
EFI_STATUS
EFIAPI
Ps4DisplaySupported (
  IN EFI_DRIVER_BINDING_PROTOCOL  *This,
  IN EFI_HANDLE                   Controller,
  IN EFI_DEVICE_PATH_PROTOCOL     *RemainingDevicePath
  )
{
  EFI_STATUS           Status;
  EFI_PCI_IO_PROTOCOL  *PciIo;
  PCI_TYPE00           Pci;

  Status = gBS->OpenProtocol (Controller, &gEfiPciIoProtocolGuid, (VOID **)&PciIo, This->DriverBindingHandle, Controller, EFI_OPEN_PROTOCOL_BY_DRIVER);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = PciIo->Pci.Read (PciIo, EfiPciIoWidthUint32, 0, sizeof (Pci) / sizeof (UINT32), &Pci);
  if (!EFI_ERROR (Status)) {
    if ((Pci.Hdr.VendorId != PS4_GPU_VENDOR_ID) || (Pci.Hdr.DeviceId != PS4_GPU_DEVICE_ID) || !IS_PCI_DISPLAY (&Pci)) {
      Status = EFI_UNSUPPORTED;
    }
  }

  gBS->CloseProtocol (Controller, &gEfiPciIoProtocolGuid, This->DriverBindingHandle, Controller);
  return Status;
}

STATIC
EFI_STATUS
EFIAPI
Ps4DisplayStart (
  IN EFI_DRIVER_BINDING_PROTOCOL  *This,
  IN EFI_HANDLE                   Controller,
  IN EFI_DEVICE_PATH_PROTOCOL     *RemainingDevicePath
  )
{
  EFI_STATUS                         Status;
  PS4_DISPLAY_DEV                    *Dev;
  EFI_DEVICE_PATH_PROTOCOL           *ParentPath;
  ACPI_ADR_DEVICE_PATH               AdrNode;

  Dev = AllocateZeroPool (sizeof (*Dev));
  if (Dev == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Dev->Signature  = PS4_DISPLAY_SIGNATURE;
  Dev->Controller = Controller;

  Status = gBS->OpenProtocol (Controller, &gEfiPciIoProtocolGuid, (VOID **)&Dev->PciIo, This->DriverBindingHandle, Controller, EFI_OPEN_PROTOCOL_BY_DRIVER);
  if (EFI_ERROR (Status)) {
    goto FreeDev;
  }

  Status = gBS->OpenProtocol (Controller, &gEfiDevicePathProtocolGuid, (VOID **)&ParentPath, This->DriverBindingHandle, Controller, EFI_OPEN_PROTOCOL_GET_PROTOCOL);
  if (EFI_ERROR (Status)) {
    goto ClosePci;
  }

  Dev->PciIo->Attributes (Dev->PciIo, EfiPciIoAttributeOperationGet, 0, &Dev->PciAttributes);
  Dev->PciIo->Attributes (Dev->PciIo, EfiPciIoAttributeOperationEnable, EFI_PCI_DEVICE_ENABLE, NULL);

  // GPU register BAR (rmmio) is the 32-bit memory BAR at config offset 0x24
  {
    UINT32  Bar5;

    Bar5      = 0;
    Dev->PciIo->Pci.Read (Dev->PciIo, EfiPciIoWidthUint32, GPU_MMIO_BAR_OFFSET, 1, &Bar5);
    Dev->Mmio = (UINTN)(Bar5 & ~0xFu);
  }

  if (Dev->Mmio == 0) {
    Status = EFI_DEVICE_ERROR;
    goto ClosePci;
  }

  DEBUG ((DEBUG_INFO, "PS4 display: GPU mmio %lx\n", (UINT64)Dev->Mmio));

  Status = Dce8LocateVram (Dev);
  if (EFI_ERROR (Status)) {
    goto ClosePci;
  }

  // phase4 may have brought the display up already (early console): then the
  // CRTC, the DP link, the bridge and audio are running - reuse them as they are.
  {
    PS4_EARLY_CON  *Con;
    UINT32         Up;

    Con = (PS4_EARLY_CON *)(UINTN)PS4_EARLY_CON_PHYS;
    Up  = 0;
    if ((Con->Signature == PS4_EARLY_CON_SIGNATURE) && (Con->Version == PS4_EARLY_CON_VERSION) &&
        (Con->FbCpu == Dev->VramCpu) && (Con->FbMc == Dev->VramMc) &&
        (MmioRead32 (Dev->Mmio + 0x1A04 * 4) == ((UINT32)Dev->VramMc & ~0xFFu)) &&   // GRPH_PRIMARY_SURFACE_ADDRESS
        ((MmioRead32 (Dev->Mmio + 0x1B9C * 4) & 1) != 0))                         // CRTC0_CRTC_CONTROL.MASTER_EN
    {
      Up = Con->DisplayUp;
    }

    DEBUG ((DEBUG_INFO, "PS4 display: phase4 display state %x%a\n", Up, (Up != 0) ? " (taken over)" : ""));

    Status = Ps4AtomInit (Dev);   // VBIOS for the OS (VFCT) either way
    DEBUG ((DEBUG_INFO, "PS4 display: ATOM init: %r\n", Status));
    if (!EFI_ERROR (Status) && ((Up & PS4_ECON_UP_CRTC) == 0)) {
      Status = Ps4AtomDisplayHwInit (Dev);
      DEBUG ((DEBUG_INFO, "PS4 display: ATOM hw init: %r\n", Status));
      Status = Ps4AtomCrtcModeSet (Dev);
      DEBUG ((DEBUG_INFO, "PS4 display: ATOM crtc mode set: %r\n", Status));
      Status = Ps4AtomDpEnable (Dev);
      DEBUG ((DEBUG_INFO, "PS4 display: ATOM DP enable: %r\n", Status));
    }

    if ((Up & PS4_ECON_UP_BRIDGE) == 0) {
      Status = Ps4BridgeBringUp ();
      DEBUG ((DEBUG_INFO, "PS4 display: bridge bring-up: %r\n", Status));
      if (EFI_ERROR (Status)) {
        goto ClosePci;
      }
    }

    // HDMI audio: the GPU's audio clock and endpoint for the 1080p60 output of CRTC 0 (ATOM_CRTC1), then the
    // bridge's audio path. Video does not depend on it, so a failure is logged and the display continues.
    if ((Up & PS4_ECON_UP_AUDIO) == 0) {
      EFI_STATUS  AudioStatus;

      Dce8EnableAudio (Dev, 0, 148500);
      AudioStatus = ((Up & PS4_ECON_UP_BRIDGE) == 0) ? Mn864729EnableAudio () : EFI_NOT_STARTED;
      DEBUG ((DEBUG_INFO, "PS4 display: hdmi audio: %r\n", AudioStatus));
    }

    if ((Up & PS4_ECON_UP_SURFACE) != 0) {
      if ((Up & PS4_ECON_UP_BRIDGE) == 0) {
        Con->VideoStartTsc = GetPerformanceCounter ();
      }

      Dev->EarlyCon = Con;
    }
  }

  Status = Ps4GopInit (Dev);
  if (EFI_ERROR (Status)) {
    goto ClosePci;
  }

  // child device path: <GPU>/AcpiAdr(external digital display)
  ZeroMem (&AdrNode, sizeof (AdrNode));
  AdrNode.Header.Type    = ACPI_DEVICE_PATH;
  AdrNode.Header.SubType = ACPI_ADR_DP;
  AdrNode.ADR            = ACPI_DISPLAY_ADR (1, 0, 0, 1, 0, ACPI_ADR_DISPLAY_TYPE_EXTERNAL_DIGITAL, 0, 0);
  SetDevicePathNodeLength (&AdrNode.Header, sizeof (AdrNode));
  Dev->DevicePath = AppendDevicePathNode (ParentPath, (EFI_DEVICE_PATH_PROTOCOL *)&AdrNode);
  if (Dev->DevicePath == NULL) {
    Status = EFI_OUT_OF_RESOURCES;
    goto ClosePci;
  }

  Status = gBS->InstallMultipleProtocolInterfaces (
                  &Dev->Handle,
                  &gEfiDevicePathProtocolGuid,
                  Dev->DevicePath,
                  &gEfiGraphicsOutputProtocolGuid,
                  &Dev->Gop,
                  NULL
                  );
  if (EFI_ERROR (Status)) {
    goto FreePath;
  }

  // make the child a managed child of the GPU controller
  gBS->OpenProtocol (Controller, &gEfiPciIoProtocolGuid, (VOID **)&Dev->PciIo, This->DriverBindingHandle, Dev->Handle, EFI_OPEN_PROTOCOL_BY_CHILD_CONTROLLER);

  DEBUG ((DEBUG_INFO, "PS4 display: GOP 1920x1080 @ %lx installed\n", Dev->VramCpu));
  return EFI_SUCCESS;

FreePath:
  FreePool (Dev->DevicePath);
ClosePci:
  gBS->CloseProtocol (Controller, &gEfiPciIoProtocolGuid, This->DriverBindingHandle, Controller);
FreeDev:
  FreePool (Dev);
  DEBUG ((DEBUG_ERROR, "PS4 display: start failed: %r\n", Status));
  return Status;
}

STATIC
EFI_STATUS
EFIAPI
Ps4DisplayStop (
  IN EFI_DRIVER_BINDING_PROTOCOL  *This,
  IN EFI_HANDLE                   Controller,
  IN UINTN                        NumberOfChildren,
  IN EFI_HANDLE                   *ChildHandleBuffer
  )
{
  // The HDMI path stays up for the OS; detaching is not supported.
  return EFI_UNSUPPORTED;
}

STATIC EFI_DRIVER_BINDING_PROTOCOL  mPs4DisplayBinding = {
  Ps4DisplaySupported,
  Ps4DisplayStart,
  Ps4DisplayStop,
  0x10,
  NULL,
  NULL
};

EFI_STATUS
EFIAPI
Ps4DisplayDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  // phase4's early console draws every DEBUG line: make its framebuffer write-combining now (as the GOP
  // does once it starts) instead of at BDS, so the console is not limited by uncached stores until then
  {
    PS4_EARLY_CON  *Con = Ps4EconActive ();

    if (Con != NULL) {
      EFI_STATUS  WcStatus = gDS->SetMemorySpaceAttributes (Con->FbCpu, SIZE_8MB, EFI_MEMORY_WC);

      DEBUG ((DEBUG_INFO, "PS4 display: early console framebuffer %lx WC: %r\n", Con->FbCpu, WcStatus));
    }
  }

  return EfiLibInstallDriverBinding (ImageHandle, SystemTable, &mPs4DisplayBinding, ImageHandle);
}
