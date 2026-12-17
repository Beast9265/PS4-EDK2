/** @file
  SMBIOS tables for the PS4 (Slim, CUH-2100 / Belize).

  Without them OSes see no DMI data (Linux: early_memremap of address 0
  warnings, UEFI front page shows 0 MB RAM). Values are fixed facts about
  the console: AMD "Jaguar" 8-core APU, 8 GiB unified GDDR5 of which a
  part is carved out as VRAM by the loader.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <PiDxe.h>
#include <IndustryStandard/SmBios.h>
#include <Protocol/Smbios.h>
#include <Library/PcdLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>

#define PS4_TOTAL_MEMORY_MB  8192ULL   // unified GDDR5

STATIC EFI_SMBIOS_PROTOCOL  *mSmbios;

/**
  Append Strings (NULL terminated list) after the formatted area and add
  the record. Returns the assigned handle.
**/
STATIC
EFI_SMBIOS_HANDLE
AddRecord (
  IN VOID         *Formatted,
  IN CONST CHAR8  **Strings
  )
{
  EFI_SMBIOS_TABLE_HEADER  *Hdr;
  UINTN                    Size;
  UINTN                    Index;
  UINT8                    *Record;
  UINT8                    *P;
  EFI_SMBIOS_HANDLE        Handle;
  EFI_STATUS               Status;

  Hdr  = (EFI_SMBIOS_TABLE_HEADER *)Formatted;
  Size = Hdr->Length;
  for (Index = 0; Strings[Index] != NULL; Index++) {
    Size += AsciiStrLen (Strings[Index]) + 1;
  }

  Size  += 1;                 // terminating NUL of the string set
  if (Strings[0] == NULL) {
    Size += 1;                // a record without strings ends with two NULs
  }

  Record = AllocateZeroPool (Size);
  if (Record == NULL) {
    return SMBIOS_HANDLE_PI_RESERVED;
  }

  CopyMem (Record, Formatted, Hdr->Length);
  P = Record + Hdr->Length;
  for (Index = 0; Strings[Index] != NULL; Index++) {
    AsciiStrCpyS ((CHAR8 *)P, AsciiStrLen (Strings[Index]) + 1, Strings[Index]);
    P += AsciiStrLen (Strings[Index]) + 1;
  }

  Handle = SMBIOS_HANDLE_PI_RESERVED;
  Status = mSmbios->Add (mSmbios, NULL, &Handle, (EFI_SMBIOS_TABLE_HEADER *)Record);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "PS4 SMBIOS: type %d add failed: %r\n", Hdr->Type, Status));
  }

  FreePool (Record);
  return Handle;
}

STATIC
VOID
AddBios (
  VOID
  )
{
  SMBIOS_TABLE_TYPE0  T;
  CHAR8               Vendor[32], Version[64], Date[16];
  CONST CHAR8         *S[] = { Vendor, Version, Date, NULL };
  UINT32              Revision;

  Revision = FixedPcdGet32 (PcdFirmwareRevision);
  UnicodeStrToAsciiStrS ((CONST CHAR16 *)FixedPcdGetPtr (PcdFirmwareVendor), Vendor, sizeof (Vendor));
  UnicodeStrToAsciiStrS ((CONST CHAR16 *)FixedPcdGetPtr (PcdFirmwareVersionString), Version, sizeof (Version));
  UnicodeStrToAsciiStrS ((CONST CHAR16 *)FixedPcdGetPtr (PcdFirmwareReleaseDateString), Date, sizeof (Date));

  ZeroMem (&T, sizeof (T));
  T.Hdr.Type                         = EFI_SMBIOS_TYPE_BIOS_INFORMATION;
  T.Hdr.Length                       = sizeof (T);
  T.Vendor                           = 1;
  T.BiosVersion                      = 2;
  T.BiosReleaseDate                  = 3;
  T.BiosSegment                      = 0xE800;
  T.BiosSize                         = 0xFF;   // use ExtendedBiosSize
  T.BiosCharacteristics.PlugAndPlayIsSupported = 1;
  T.BiosCharacteristics.BiosIsUpgradable       = 0;
  T.BIOSCharacteristicsExtensionBytes[1]       = BIT3;  // UEFI supported
  T.SystemBiosMajorRelease           = (UINT8)(Revision >> 24);
  T.SystemBiosMinorRelease           = (UINT8)(Revision >> 16);
  T.EmbeddedControllerFirmwareMajorRelease = 0xFF;
  T.EmbeddedControllerFirmwareMinorRelease = 0xFF;
  T.ExtendedBiosSize.Size            = 4;      // MiB
  AddRecord (&T, S);
}

STATIC
VOID
AddSystem (
  VOID
  )
{
  SMBIOS_TABLE_TYPE1  T;
  CONST CHAR8         *S[] = { "Sony Interactive Entertainment Inc.", "PlayStation 4", "CUH-2100", "Default string", "PlayStation 4 Slim", "PlayStation", NULL };

  ZeroMem (&T, sizeof (T));
  T.Hdr.Type     = EFI_SMBIOS_TYPE_SYSTEM_INFORMATION;
  T.Hdr.Length   = sizeof (T);
  T.Manufacturer = 1;
  T.ProductName  = 2;
  T.Version      = 3;
  T.SerialNumber = 4;
  T.WakeUpType   = SystemWakeupTypePowerSwitch;
  T.SKUNumber    = 5;
  T.Family       = 6;
  AddRecord (&T, S);
}

STATIC
VOID
AddBoardAndChassis (
  VOID
  )
{
  SMBIOS_TABLE_TYPE2  B;
  SMBIOS_TABLE_TYPE3  C;
  CONST CHAR8         *SB[] = { "Sony Interactive Entertainment Inc.", "SAE (Belize)", "Default string", NULL };
  CONST CHAR8         *SC[] = { "Sony Interactive Entertainment Inc.", NULL };

  ZeroMem (&B, sizeof (B));
  B.Hdr.Type                       = EFI_SMBIOS_TYPE_BASEBOARD_INFORMATION;
  B.Hdr.Length                     = OFFSET_OF (SMBIOS_TABLE_TYPE2, ContainedObjectHandles);
  B.Manufacturer                   = 1;
  B.ProductName                    = 2;
  B.Version                        = 3;
  B.FeatureFlag.Motherboard        = 1;
  B.BoardType                      = BaseBoardTypeMotherBoard;
  AddRecord (&B, SB);

  ZeroMem (&C, sizeof (C));
  C.Hdr.Type             = EFI_SMBIOS_TYPE_SYSTEM_ENCLOSURE;
  C.Hdr.Length           = OFFSET_OF (SMBIOS_TABLE_TYPE3, ContainedElements);
  C.Manufacturer         = 1;
  C.Type                 = MiscChassisTypeDeskTop;
  C.BootupState          = ChassisStateSafe;
  C.PowerSupplyState     = ChassisStateSafe;
  C.ThermalState         = ChassisStateSafe;
  C.SecurityStatus       = ChassisSecurityStatusNone;
  AddRecord (&C, SC);
}

STATIC
VOID
AddProcessor (
  VOID
  )
{
  SMBIOS_TABLE_TYPE4  T;
  UINT32              Eax;
  UINT32              Edx;
  CONST CHAR8         *S[] = { "CPU0", "AMD", "AMD Jaguar (PS4 APU)", NULL };

  ZeroMem (&T, sizeof (T));
  AsmCpuid (1, &Eax, NULL, NULL, &Edx);
  T.Hdr.Type                = EFI_SMBIOS_TYPE_PROCESSOR_INFORMATION;
  T.Hdr.Length              = sizeof (T);
  T.Socket                  = 1;
  T.ProcessorType           = CentralProcessor;
  T.ProcessorFamily         = ProcessorFamilyAmdGSeries;    // Jaguar-class (same core as AMD G-Series)
  T.ProcessorFamily2        = ProcessorFamilyAmdGSeries;
  T.ProcessorManufacturer   = 2;
  CopyMem (&T.ProcessorId.Signature, &Eax, sizeof (UINT32));
  CopyMem (&T.ProcessorId.FeatureFlags, &Edx, sizeof (UINT32));
  T.ProcessorVersion        = 3;
  T.ExternalClock           = 100;
  T.MaxSpeed                = 1600;
  T.CurrentSpeed            = 1600;
  T.Status                  = 0x41;                         // populated, enabled
  T.ProcessorUpgrade        = ProcessorUpgradeNone;
  T.L1CacheHandle           = 0xFFFF;
  T.L2CacheHandle           = 0xFFFF;
  T.L3CacheHandle           = 0xFFFF;
  T.CoreCount               = 8;
  T.EnabledCoreCount        = 8;
  T.ThreadCount             = 8;
  T.ProcessorCharacteristics = BIT2;                        // 64-bit capable
  T.CoreCount2              = 8;
  T.EnabledCoreCount2       = 8;
  T.ThreadCount2            = 8;
  AddRecord (&T, S);
}

STATIC
VOID
AddMemory (
  VOID
  )
{
  SMBIOS_TABLE_TYPE16  Array;
  SMBIOS_TABLE_TYPE17  Dev;
  SMBIOS_TABLE_TYPE19  Map;
  EFI_SMBIOS_HANDLE    ArrayHandle;
  CONST CHAR8          *None[] = { NULL };
  CONST CHAR8          *SD[] = { "Onboard GDDR5", "BANK 0", "Samsung/Hynix", "Default string", NULL };

  ZeroMem (&Array, sizeof (Array));
  Array.Hdr.Type              = EFI_SMBIOS_TYPE_PHYSICAL_MEMORY_ARRAY;
  Array.Hdr.Length            = sizeof (Array);
  Array.Location              = MemoryArrayLocationSystemBoard;
  Array.Use                   = MemoryArrayUseSystemMemory;
  Array.MemoryErrorCorrection = MemoryErrorCorrectionNone;
  Array.MaximumCapacity       = (UINT32)(PS4_TOTAL_MEMORY_MB * 1024);   // KiB
  Array.MemoryErrorInformationHandle = 0xFFFE;
  Array.NumberOfMemoryDevices = 1;
  ArrayHandle                 = AddRecord (&Array, None);

  ZeroMem (&Dev, sizeof (Dev));
  Dev.Hdr.Type                     = EFI_SMBIOS_TYPE_MEMORY_DEVICE;
  Dev.Hdr.Length                   = sizeof (Dev);
  Dev.MemoryArrayHandle            = ArrayHandle;
  Dev.MemoryErrorInformationHandle = 0xFFFE;
  Dev.TotalWidth                   = 256;
  Dev.DataWidth                    = 256;
  Dev.Size                         = (UINT16)PS4_TOTAL_MEMORY_MB;      // MiB
  Dev.FormFactor                   = MemoryFormFactorChip;
  Dev.DeviceLocator                = 1;
  Dev.BankLocator                  = 2;
  Dev.MemoryType                   = MemoryTypeOther;                  // GDDR5 (no SMBIOS code before 3.3)
  Dev.TypeDetail.Synchronous       = 1;
  Dev.Speed                        = 5500;
  Dev.Manufacturer                 = 3;
  Dev.SerialNumber                 = 4;
  Dev.ConfiguredMemoryClockSpeed   = 5500;
  AddRecord (&Dev, SD);

  ZeroMem (&Map, sizeof (Map));
  Map.Hdr.Type          = EFI_SMBIOS_TYPE_MEMORY_ARRAY_MAPPED_ADDRESS;
  Map.Hdr.Length        = sizeof (Map);
  Map.StartingAddress   = 0;
  Map.EndingAddress     = (UINT32)(PS4_TOTAL_MEMORY_MB * 1024 - 1);    // KiB
  Map.MemoryArrayHandle = ArrayHandle;
  Map.PartitionWidth    = 1;
  AddRecord (&Map, None);
}

STATIC
VOID
AddBootInfo (
  VOID
  )
{
  SMBIOS_TABLE_TYPE32  T;
  CONST CHAR8          *None[] = { NULL };

  ZeroMem (&T, sizeof (T));
  T.Hdr.Type    = EFI_SMBIOS_TYPE_SYSTEM_BOOT_INFORMATION;
  T.Hdr.Length  = sizeof (T);
  T.BootStatus  = BootInformationStatusNoError;
  AddRecord (&T, None);
}

EFI_STATUS
EFIAPI
Ps4SmbiosDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;

  Status = gBS->LocateProtocol (&gEfiSmbiosProtocolGuid, NULL, (VOID **)&mSmbios);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  AddBios ();
  AddSystem ();
  AddBoardAndChassis ();
  AddProcessor ();
  AddMemory ();
  AddBootInfo ();
  DEBUG ((DEBUG_INFO, "PS4 SMBIOS: tables installed\n"));
  return EFI_SUCCESS;
}
