/** @file
  Internal interfaces of Ps4DisplayDxe.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef PS4_DISPLAY_H_
#define PS4_DISPLAY_H_

#include <Uefi.h>
#include <Protocol/DevicePath.h>
#include <Protocol/GraphicsOutput.h>
#include <Protocol/PciIo.h>
#include <Library/FrameBufferBltLib.h>

#define PS4_GPU_VENDOR_ID  0x1002
#define PS4_GPU_DEVICE_ID  0x9923   // Liverpool, PS4 Slim CUH-2xxx

#define PS4_DISPLAY_SIGNATURE  SIGNATURE_32 ('P', 'S', '4', 'D')

typedef struct {
  UINT32                                  Signature;
  EFI_HANDLE                              Controller;   // GPU PCI handle
  EFI_HANDLE                              Handle;       // child with GOP
  EFI_PCI_IO_PROTOCOL                     *PciIo;
  UINT64                                  PciAttributes;
  EFI_DEVICE_PATH_PROTOCOL                *DevicePath;
  EFI_GRAPHICS_OUTPUT_PROTOCOL            Gop;
  EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE       GopMode;
  EFI_GRAPHICS_OUTPUT_MODE_INFORMATION    ModeInfo;
  FRAME_BUFFER_CONFIGURE                  *FbConfig;
  UINTN                                   FbConfigSize;
  UINTN                                   Mmio;         // GPU register BAR
  UINT64                                  VramCpu;      // CPU address of VRAM start
  UINT64                                  VramMc;       // GPU (MC) address of VRAM start
  VOID                                    *Atom;        // struct atom_context *
  UINT8                                   ConnectorObjId;
  UINT8                                   AuxChannel;   // ATOM i2c id of the DP AUX line
  VOID                                    *EarlyCon;    // PS4_EARLY_CON phase4 left drawing, until the GOP is used
} PS4_DISPLAY_DEV;

#define PS4_DISPLAY_FROM_GOP(a)  CR (a, PS4_DISPLAY_DEV, Gop, PS4_DISPLAY_SIGNATURE)

// Mn864729.c
EFI_STATUS
Mn864729EnableVideo (
  IN UINT8    Vic,
  IN BOOLEAN  Cuh12xx
  );

EFI_STATUS
Mn864729EnableAudio (
  VOID
  );

// Dce8.c
VOID
Dce8EnableAudio (
  IN PS4_DISPLAY_DEV  *Dev,
  IN UINT8            Crtc,
  IN UINT32           PixelClockKhz
  );

EFI_STATUS
Dce8LocateVram (
  IN OUT PS4_DISPLAY_DEV  *Dev
  );

VOID
Dce8SetPrimarySurface (
  IN PS4_DISPLAY_DEV  *Dev,
  IN UINT64           SurfaceMc,
  IN UINT32           Width,
  IN UINT32           Height,
  IN UINT32           PitchPixels
  );

// Atom.c
EFI_STATUS
Ps4AtomInit (
  IN OUT PS4_DISPLAY_DEV  *Dev
  );

// AtomDisplay.c
EFI_STATUS
Ps4AtomDisplayHwInit (
  IN OUT PS4_DISPLAY_DEV  *Dev
  );

EFI_STATUS
Ps4AtomCrtcModeSet (
  IN OUT PS4_DISPLAY_DEV  *Dev
  );

EFI_STATUS
Ps4AtomDpEnable (
  IN OUT PS4_DISPLAY_DEV  *Dev
  );

// Gop.c
EFI_STATUS
Ps4GopInit (
  IN OUT PS4_DISPLAY_DEV  *Dev
  );

/** Stop phase4's early console for good (the GOP is now in use). **/
VOID
Ps4DisplayStopEarlyCon (
  IN PS4_DISPLAY_DEV  *Dev
  );

// Bridge.c (ICC + MN864729 bring-up)
EFI_STATUS
Ps4BridgeBringUp (
  VOID
  );

/** VBIOS for the OS: ACPI VFCT, installed at ReadyToBoot (Vfct.c). **/
VOID
Ps4InstallVfct (
  IN PS4_DISPLAY_DEV  *Dev,
  IN CONST UINT8      *Bios,
  IN UINTN            Size
  );

#endif
