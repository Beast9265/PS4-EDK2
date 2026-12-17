/** @file
  ATOM BIOS access for the PS4 GPU (Liverpool): load the VBIOS from the PCI
  option ROM and set up the ATOM interpreter (AtomBiosLib) with MMIO
  register callbacks.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include "Ps4Display.h"
#include "atom.h"

#define ATOM_INDEX(Field)  \
  ((int)(OFFSET_OF (ATOM_MASTER_LIST_OF_COMMAND_TABLES, Field) / sizeof (USHORT)))
#define ATOM_DATA_INDEX(Field)  \
  ((int)(OFFSET_OF (ATOM_MASTER_LIST_OF_DATA_TABLES, Field) / sizeof (USHORT)))

STATIC UINTN  mAtomMmio;

STATIC
VOID
AtomRegWrite (
  struct card_info  *Info,
  u32               Reg,
  uint32_t          Val
  )
{
  MmioWrite32 (mAtomMmio + (UINTN)Reg * 4, Val);
}

STATIC
uint32_t
AtomRegRead (
  struct card_info  *Info,
  uint32_t          Reg
  )
{
  return MmioRead32 (mAtomMmio + (UINTN)Reg * 4);
}

STATIC
VOID
AtomNopWrite (
  struct card_info  *Info,
  u32               Reg,
  uint32_t          Val
  )
{
}

STATIC
uint32_t
AtomNopRead (
  struct card_info  *Info,
  uint32_t          Reg
  )
{
  return 0;
}

STATIC struct card_info  mCard = {
  NULL,
  AtomRegWrite,
  AtomRegRead,
  AtomNopWrite,   // MC registers: unused on this ASIC (amdgpu does the same)
  AtomNopRead,
  AtomNopWrite,   // PLL registers: unused
  AtomNopRead,
};

/**
  Fetch the VBIOS: PciBus normally copied the option ROM into RomImage;
  otherwise map the expansion ROM BAR ourselves.
**/
STATIC
EFI_STATUS
LoadVbios (
  IN  PS4_DISPLAY_DEV  *Dev,
  OUT UINT8            **Bios,
  OUT UINTN            *Size
  )
{
  UINT8   *Rom;
  UINT32  RomBar;
  UINT32  Saved;
  UINTN   Len;

  if ((Dev->PciIo->RomImage != NULL) && (Dev->PciIo->RomSize >= 512)) {
    Rom = Dev->PciIo->RomImage;
    Len = (UINTN)Dev->PciIo->RomSize;
    DEBUG ((DEBUG_INFO, "PS4 ATOM: VBIOS from PciIo RomImage (%d bytes)\n", Len));
  } else if ((*(volatile UINT8 *)(UINTN)0xC0000 == 0x55) && (*(volatile UINT8 *)(UINTN)0xC0001 == 0xAA)) {
    // legacy VGA BIOS shadow (what Linux pci_map_rom uses for the boot VGA)
    Rom = (UINT8 *)(UINTN)0xC0000;
    Len = (UINTN)Rom[2] * 512;
    DEBUG ((DEBUG_INFO, "PS4 ATOM: VBIOS from shadow 0xC0000 (%d bytes)\n", Len));
  } else {
    // assign the expansion ROM BAR ourselves (PCI enumeration is disabled)
    UINT32  Mask;
    UINT32  RomSize;

    Dev->PciIo->Pci.Read (Dev->PciIo, EfiPciIoWidthUint32, 0x30, 1, &Saved);
    Mask = 0xFFFFF800u;
    Dev->PciIo->Pci.Write (Dev->PciIo, EfiPciIoWidthUint32, 0x30, 1, &Mask);
    Dev->PciIo->Pci.Read (Dev->PciIo, EfiPciIoWidthUint32, 0x30, 1, &Mask);
    RomSize = ~(Mask & 0xFFFFF800u) + 1;
    DEBUG ((DEBUG_INFO, "PS4 ATOM: ROM BAR saved %x mask %x size %x\n", Saved, Mask, RomSize));
    if (((Mask & 0xFFFFF800u) == 0) || (RomSize > SIZE_1MB)) {
      Dev->PciIo->Pci.Write (Dev->PciIo, EfiPciIoWidthUint32, 0x30, 1, &Saved);
      DEBUG ((DEBUG_ERROR, "PS4 ATOM: no usable expansion ROM\n"));
      return EFI_NOT_FOUND;
    }

    // free spot inside the GPU's MMIO area (after the 256 KiB register BAR)
    RomBar = (UINT32)ALIGN_VALUE (Dev->Mmio + SIZE_1MB, RomSize) | 1;
    Dev->PciIo->Pci.Write (Dev->PciIo, EfiPciIoWidthUint32, 0x30, 1, &RomBar);
    Rom = (UINT8 *)(UINTN)(RomBar & ~1u);
    Len = MIN ((UINTN)Rom[2] * 512, (UINTN)RomSize);
    DEBUG ((DEBUG_INFO, "PS4 ATOM: ROM BAR at %x: %02x %02x len %d\n", RomBar & ~1u, Rom[0], Rom[1], Len));
    if ((Rom[0] != 0x55) || (Rom[1] != 0xAA) || (Len == 0)) {
      Dev->PciIo->Pci.Write (Dev->PciIo, EfiPciIoWidthUint32, 0x30, 1, &Saved);
      return EFI_NOT_FOUND;
    }

    *Bios = AllocateCopyPool (Len, Rom);
    Dev->PciIo->Pci.Write (Dev->PciIo, EfiPciIoWidthUint32, 0x30, 1, &Saved);
    if (*Bios == NULL) {
      return EFI_OUT_OF_RESOURCES;
    }

    *Size = Len;
    return EFI_SUCCESS;
  }

  if ((Rom[0] != 0x55) || (Rom[1] != 0xAA)) {
    return EFI_NOT_FOUND;
  }

  *Bios = AllocateCopyPool (Len, Rom);
  *Size = Len;
  return (*Bios == NULL) ? EFI_OUT_OF_RESOURCES : EFI_SUCCESS;
}

EFI_STATUS
Ps4AtomInit (
  IN OUT PS4_DISPLAY_DEV  *Dev
  )
{
  EFI_STATUS           Status;
  UINT8                *Bios;
  UINTN                Size;
  struct atom_context  *Ctx;
  uint16_t             DataOff;
  uint8_t              Frev;
  uint8_t              Crev;

  mAtomMmio = Dev->Mmio;
  Status    = LoadVbios (Dev, &Bios, &Size);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Ctx = amdgpu_atom_parse (&mCard, Bios, (uint32_t)Size);
  if (Ctx == NULL) {
    DEBUG ((DEBUG_ERROR, "PS4 ATOM: VBIOS parse failed\n"));
    return EFI_DEVICE_ERROR;
  }

  Dev->Atom = Ctx;
  Ps4InstallVfct (Dev, Bios, Size);       // for the OS GPU driver
  DEBUG ((DEBUG_INFO, "PS4 ATOM: name '%a' pn '%a' ver '%a' date '%a'\n", Ctx->name, Ctx->vbios_pn, Ctx->vbios_ver_str, Ctx->date));

  if (amdgpu_atom_parse_data_header (Ctx, ATOM_DATA_INDEX (FirmwareInfo), NULL, &Frev, &Crev, &DataOff)) {
    ATOM_FIRMWARE_INFO_V2_2  *Fw;

    Fw = (ATOM_FIRMWARE_INFO_V2_2 *)((UINT8 *)Ctx->bios + DataOff);
    DEBUG ((
      DEBUG_INFO,
      "PS4 ATOM: FirmwareInfo v%d.%d: default sclk %d0 kHz, mclk %d0 kHz, ref %d0 kHz\n",
      Frev,
      Crev,
      Fw->ulDefaultEngineClock,
      Fw->ulDefaultMemoryClock,
      Fw->usCoreReferenceClock
      ));
  }

  // which command-table revisions does this VBIOS implement?
  {
    STATIC CONST struct {
      CONST CHAR8    *Name;
      int            Index;
    } Tables[] = {
      { "UNIPHYTransmitterControl",       ATOM_INDEX (UNIPHYTransmitterControl)       },
      { "DIGxEncoderControl",             ATOM_INDEX (DIGxEncoderControl)             },
      { "SetPixelClock",                  ATOM_INDEX (SetPixelClock)                  },
      { "SetCRTC_UsingDTDTiming",         ATOM_INDEX (SetCRTC_UsingDTDTiming)         },
      { "SetCRTC_Timing",                 ATOM_INDEX (SetCRTC_Timing)                 },
      { "EnableCRTC",                     ATOM_INDEX (EnableCRTC)                     },
      { "BlankCRTC",                      ATOM_INDEX (BlankCRTC)                      },
      { "EnableDispPowerGating",          ATOM_INDEX (EnableDispPowerGating)          },
      { "ProcessAuxChannelTransaction",   ATOM_INDEX (ProcessAuxChannelTransaction)   },
      { "DPEncoderService",               ATOM_INDEX (DPEncoderService)               },
      { "SelectCRTC_Source",              ATOM_INDEX (SelectCRTC_Source)              },
      { "EnableScaler",                   ATOM_INDEX (EnableScaler)                   },
      { "UpdateCRTC_DoubleBufferRegisters", ATOM_INDEX (UpdateCRTC_DoubleBufferRegisters) },
      { "ASIC_Init",                      ATOM_INDEX (ASIC_Init)                      },
    };
    UINTN  T;

    for (T = 0; T < ARRAY_SIZE (Tables); T++) {
      if (amdgpu_atom_parse_cmd_header (Ctx, Tables[T].Index, &Frev, &Crev)) {
        DEBUG ((DEBUG_INFO, "PS4 ATOM: cmd %-34a v%d.%d\n", Tables[T].Name, Frev, Crev));
      } else {
        DEBUG ((DEBUG_INFO, "PS4 ATOM: cmd %-34a (absent)\n", Tables[T].Name));
      }
    }

    if (amdgpu_atom_parse_data_header (Ctx, ATOM_DATA_INDEX (Object_Header), NULL, &Frev, &Crev, &DataOff)) {
      DEBUG ((DEBUG_INFO, "PS4 ATOM: data Object_Header v%d.%d at %x\n", Frev, Crev, DataOff));
    }

    if (amdgpu_atom_parse_data_header (Ctx, ATOM_DATA_INDEX (FirmwareInfo), NULL, &Frev, &Crev, &DataOff)) {
      ATOM_FIRMWARE_INFO_V2_2  *Fw2;

      Fw2 = (ATOM_FIRMWARE_INFO_V2_2 *)((UINT8 *)Ctx->bios + DataOff);
      DEBUG ((DEBUG_INFO, "PS4 ATOM: default dispclk %d0 kHz, DP ext clk %d0 kHz\n", Fw2->ulDefaultDispEngineClkFreq, Fw2->usUniphyDPModeExtClkFreq));
    }
  }

  // interpreter smoke test: GetEngineClock returns the current SCLK
  {
    uint32_t  Ps[16];
    int       Rc;

    ZeroMem (Ps, sizeof (Ps));
    Rc = amdgpu_atom_execute_table (Ctx, ATOM_INDEX (GetEngineClock), Ps, sizeof (Ps));
    DEBUG ((DEBUG_INFO, "PS4 ATOM: GetEngineClock rc %d -> %d0 kHz\n", Rc, Ps[0]));
  }

  return EFI_SUCCESS;
}
