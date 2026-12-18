/** @file
  Ps4SetupApp: what the console is and what the firmware sees on it.

  The PS4 model family is told apart by PCI IDs that never change between
  firmware versions:
    APU graphics (00:01.0, 1002:xxxx) - Liverpool (9920) on the original,
      9923 on the Slim (CUH-2xxx, seen on a CUH-2100A), Gladius (9924) on
      the Pro
    southbridge (00:14.x, 104D:xxxx) - Aeolia 908F..90A4, Belize 90C8..90CF
      (CUH-2100A), anything else is shown as Baikal / unknown with its ID.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "Ps4Setup.h"
#include <IndustryStandard/Pci.h>
#include <IndustryStandard/Atapi.h>
#include <Library/DevicePathLib.h>
#include <Protocol/PciIo.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DiskInfo.h>
#include <Protocol/UsbIo.h>
#include <Pi/PiDxeCis.h>
#include <Protocol/MpService.h>
#include <Protocol/Ps4ImgDisk.h>

HW_INFO  gHw;

STATIC EFI_PCI_IO_PROTOCOL  *mNbMisc;     // 00:18.3, AMD family 16h misc. control

STATIC EFI_GUID  mImgDiskGuid = PS4_IMG_DISK_PROTOCOL_GUID;

CHAR16 *
HwSize (
  UINT64  Bytes,
  CHAR16  *Buf
  )
{
  STATIC CONST CHAR16  *Unit[] = { L"B", L"KB", L"MB", L"GB", L"TB" };
  UINTN                U;
  UINT64               Whole, Frac;

  U     = 0;
  Whole = Bytes;
  Frac  = 0;
  while ((Whole >= 1024) && (U < 4)) {
    Frac  = ((Whole % 1024) * 100) / 1024;
    Whole = Whole / 1024;
    U++;
  }

  if (U == 0) {
    UnicodeSPrint (Buf, 16 * sizeof (CHAR16), L"%ld B", Whole);
  } else {
    UnicodeSPrint (Buf, 16 * sizeof (CHAR16), L"%ld.%02ld %s", Whole, Frac, Unit[U]);
  }

  return Buf;
}

CONST CHAR16 *
HwPciClassName (
  UINT32  Class
  )
{
  switch (Class >> 8) {
    case 0x0106: return L"SATA (AHCI)";
    case 0x0108: return L"NVMe";
    case 0x0200: return L"Ethernet";
    case 0x0280: return L"Network";
    case 0x0300: return L"VGA";
    case 0x0380: return L"Display";
    case 0x0403: return L"HD Audio";
    case 0x0480: return L"Multimedia";
    case 0x0500: return L"RAM";
    case 0x0580: return L"Memory";
    case 0x0600: return L"Host bridge";
    case 0x0601: return L"ISA bridge";
    case 0x0604: return L"PCI bridge";
    case 0x0680: return L"Bridge";
    case 0x0805: return L"SD host";
    case 0x0801: return L"DMA";
    case 0x0806: return L"IOMMU";
    case 0x0880: return L"System periph.";
    case 0x0C03: return L"USB";
    case 0x1080: return L"Crypto";
    default:     break;
  }

  switch (Class >> 16) {
    case 0x01: return L"Storage";
    case 0x02: return L"Network";
    case 0x03: return L"Display";
    case 0x04: return L"Multimedia";
    case 0x06: return L"Bridge";
    case 0x08: return L"System";
    case 0x0C: return L"Serial bus";
    default:   return L"Other";
  }
}

CONST CHAR16 *
HwPciDeviceName (
  UINT16  Vid,
  UINT16  Did
  )
{
  if (Vid == 0x1002) {
    switch (Did) {
      case 0x9920: return L"Liverpool GPU";
      case 0x9921: return L"Liverpool HDMI audio";
      case 0x9922: return L"Liverpool GPU";
      case 0x9923: return L"Liverpool GPU (Slim)";
      case 0x9924: return L"Gladius GPU (Pro)";
      default:     return L"AMD graphics";
    }
  }

  if (Vid == 0x1022) {
    if ((Did >= 0x142E) && (Did <= 0x1434)) {
      return L"Jaguar northbridge";
    }

    if ((Did >= 0x1436) && (Did <= 0x1438)) {
      return L"Root complex";
    }

    return L"AMD";
  }

  if (Vid == 0x104D) {
    if ((Did >= 0x908F) && (Did <= 0x90A4)) {
      return L"Aeolia southbridge";
    }

    if ((Did >= 0x90C8) && (Did <= 0x90CF)) {
      switch (Did) {
        case 0x90C8: return L"Belize ACPI";
        case 0x90C9: return L"Belize Ethernet";
        case 0x90CA: return L"Belize AHCI";
        case 0x90CB: return L"Belize SD/MMC";
        case 0x90CC: return L"Belize PCIe glue";
        case 0x90CD: return L"Belize DMA";
        case 0x90CE: return L"Belize SPM";
        case 0x90CF: return L"Belize USB/SATA";
        default:     break;
      }
    }

    if ((Did >= 0x90D7) && (Did <= 0x90DE)) {
      switch (Did) {
        case 0x90D7: return L"Baikal ACPI";
        case 0x90D8: return L"Baikal Ethernet";
        case 0x90D9: return L"Baikal AHCI";
        case 0x90DA: return L"Baikal SD/MMC";
        case 0x90DB: return L"Baikal PCIe glue";
        case 0x90DC: return L"Baikal DMA";
        case 0x90DD: return L"Baikal SPM";
        case 0x90DE: return L"Baikal USB/SATA";
        default:     break;
      }
    }

    return L"Sony southbridge";
  }

  return L"";
}

STATIC
VOID
Identify (
  VOID
  )
{
  UINTN  Index;
  UINT16 Gpu = 0, Sb = 0;

  for (Index = 0; Index < gHw.PciCount; Index++) {
    PCI_ENTRY  *E = &gHw.Pci[Index];

    if ((E->Bus == 0) && (E->Dev == 1) && (E->Fn == 0) && (E->Vid == 0x1002)) {
      Gpu = E->Did;
    }

    if ((E->Bus == 0) && (E->Dev == 0x14) && (E->Fn == 0) && (E->Vid == 0x104D)) {
      Sb = E->Did;
    }
  }

  gHw.GpuDid = Gpu;
  gHw.SbDid  = Sb;

  if ((Sb >= 0x908F) && (Sb <= 0x90A4)) {
    StrCpyS (gHw.Southbridge, ARRAY_SIZE (gHw.Southbridge), L"Aeolia");
  } else if ((Sb >= 0x90C8) && (Sb <= 0x90CF)) {
    StrCpyS (gHw.Southbridge, ARRAY_SIZE (gHw.Southbridge), L"Belize");
  } else if ((Sb >= 0x90D7) && (Sb <= 0x90DE)) {
    StrCpyS (gHw.Southbridge, ARRAY_SIZE (gHw.Southbridge), L"Baikal");
  } else if (Sb != 0) {
    UnicodeSPrint (gHw.Southbridge, sizeof (gHw.Southbridge), L"Unknown (104D:%04X)", Sb);
  } else {
    StrCpyS (gHw.Southbridge, ARRAY_SIZE (gHw.Southbridge), L"not found");
  }

  switch (Gpu) {
    case 0x9924:
      StrCpyS (gHw.Model, ARRAY_SIZE (gHw.Model), L"PlayStation 4 Pro");
      StrCpyS (gHw.ModelNo, ARRAY_SIZE (gHw.ModelNo), L"CUH-7xxx");
      StrCpyS (gHw.Generation, ARRAY_SIZE (gHw.Generation), L"PS4 Pro (4th gen board)");
      StrCpyS (gHw.Apu, ARRAY_SIZE (gHw.Apu), L"Gladius (8x Jaguar, 36 CU)");
      break;
    case 0x9923:
      StrCpyS (gHw.Model, ARRAY_SIZE (gHw.Model), L"PlayStation 4 Slim");
      StrCpyS (gHw.ModelNo, ARRAY_SIZE (gHw.ModelNo), L"CUH-2xxx");
      StrCpyS (gHw.Generation, ARRAY_SIZE (gHw.Generation), L"PS4 Slim (3rd gen, 16 nm)");
      StrCpyS (gHw.Apu, ARRAY_SIZE (gHw.Apu), L"Liverpool Slim (8x Jaguar, 18 CU)");
      break;
    case 0x9920:
    case 0x9922:
      StrCpyS (gHw.Model, ARRAY_SIZE (gHw.Model), L"PlayStation 4");
      StrCpyS (gHw.ModelNo, ARRAY_SIZE (gHw.ModelNo), L"CUH-1xxx");
      StrCpyS (gHw.Generation, ARRAY_SIZE (gHw.Generation), L"PS4 original (1st/2nd gen, 28 nm)");
      StrCpyS (gHw.Apu, ARRAY_SIZE (gHw.Apu), L"Liverpool (8x Jaguar, 18 CU)");
      break;
    default:
      StrCpyS (gHw.Model, ARRAY_SIZE (gHw.Model), L"PlayStation 4 (unknown)");
      StrCpyS (gHw.ModelNo, ARRAY_SIZE (gHw.ModelNo), L"CUH-????");
      UnicodeSPrint (gHw.Generation, sizeof (gHw.Generation), L"unknown (GPU 1002:%04X)", Gpu);
      StrCpyS (gHw.Apu, ARRAY_SIZE (gHw.Apu), L"AMD APU");
      break;
  }
}

STATIC
VOID
CollectCpu (
  VOID
  )
{
  UINT32                    Regs[12];
  UINT32                    Eax, Ebx, Ecx, Edx, MaxExt;
  CHAR8                     Brand[49];
  CHAR8                     *B;
  UINTN                     Index;
  EFI_MP_SERVICES_PROTOCOL  *Mp;
  UINT64                    T0, T1;

  AsmCpuid (1, &Eax, &Ebx, &Ecx, &Edx);
  gHw.CpuFamily   = ((Eax >> 8) & 0xF) + (((Eax >> 8) & 0xF) == 0xF ? ((Eax >> 20) & 0xFF) : 0);
  gHw.CpuModel    = ((Eax >> 4) & 0xF) | ((Eax >> 12) & 0xF0);
  gHw.CpuStepping = Eax & 0xF;
  gHw.AesNi       = (Ecx & BIT25) != 0;
  gHw.Avx         = (Ecx & BIT28) != 0;
  gHw.Sse42       = (Ecx & BIT20) != 0;
  gHw.F16c        = (Ecx & BIT29) != 0;
  AsmCpuid (7, NULL, &Ebx, NULL, NULL);
  gHw.Bmi1 = (Ebx & BIT3) != 0;

  AsmCpuid (0x80000000, &MaxExt, NULL, NULL, NULL);
  if (MaxExt >= 0x80000001) {
    AsmCpuid (0x80000001, NULL, NULL, &Ecx, &Edx);
    gHw.Svm = (Ecx & BIT2) != 0;
    gHw.Nx  = (Edx & BIT20) != 0;
  }

  if (MaxExt >= 0x80000004) {
    for (Index = 0; Index < 3; Index++) {
      AsmCpuid (0x80000002 + (UINT32)Index, &Regs[Index * 4], &Regs[Index * 4 + 1], &Regs[Index * 4 + 2], &Regs[Index * 4 + 3]);
    }

    CopyMem (Brand, Regs, 48);
    Brand[48] = 0;
    for (B = Brand; *B == ' '; B++) {
    }

    UnicodeSPrint (gHw.CpuBrand, sizeof (gHw.CpuBrand), L"%a", B);
  }

  if (gHw.CpuBrand[0] == 0) {
    StrCpyS (gHw.CpuBrand, ARRAY_SIZE (gHw.CpuBrand), L"AMD x86-64");
  }

  StrCpyS (gHw.CpuCore, ARRAY_SIZE (gHw.CpuCore), (gHw.CpuFamily == 0x16) ? L"Jaguar (family 16h)" : L"x86-64");

  gHw.Cores = gHw.CoresEnabled = 1;
  if (!EFI_ERROR (gBS->LocateProtocol (&gEfiMpServiceProtocolGuid, NULL, (VOID **)&Mp))) {
    Mp->GetNumberOfProcessors (Mp, &gHw.Cores, &gHw.CoresEnabled);
  }

  T0 = AsmReadTsc ();
  gBS->Stall (20000);
  T1         = AsmReadTsc ();
  gHw.TscHz = MultU64x32 (T1 - T0, 50);
}

STATIC
VOID
CollectMemory (
  VOID
  )
{
  UINTN                  MapSize, MapKey, DescSize, Index;
  UINT32                 DescVersion;
  EFI_MEMORY_DESCRIPTOR  *Map, *D;
  UINT64                 Bytes;

  MapSize = 0;
  Map     = NULL;
  if (gBS->GetMemoryMap (&MapSize, Map, &MapKey, &DescSize, &DescVersion) != EFI_BUFFER_TOO_SMALL) {
    return;
  }

  MapSize += 16 * DescSize;
  Map      = AllocatePool (MapSize);
  if ((Map == NULL) || EFI_ERROR (gBS->GetMemoryMap (&MapSize, Map, &MapKey, &DescSize, &DescVersion))) {
    if (Map != NULL) {
      FreePool (Map);
    }

    return;
  }

  for (Index = 0; Index < MapSize / DescSize; Index++) {
    D     = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)Map + Index * DescSize);
    Bytes = MultU64x32 (D->NumberOfPages, EFI_PAGE_SIZE);
    switch (D->Type) {
      case EfiConventionalMemory:
        gHw.MemFree += Bytes;
      // fall through
      case EfiLoaderCode:
      case EfiLoaderData:
      case EfiBootServicesCode:
      case EfiBootServicesData:
      case EfiRuntimeServicesCode:
      case EfiRuntimeServicesData:
      case EfiACPIReclaimMemory:
      case EfiACPIMemoryNVS:
        gHw.MemTotal += Bytes;
        break;
      case EfiReservedMemoryType:
        gHw.MemReserved += Bytes;
        break;
      default:
        break;
    }
  }

  FreePool (Map);
}

STATIC
VOID
CollectPci (
  VOID
  )
{
  EFI_HANDLE           *Handles;
  UINTN                Count, Index, Seg, Bus, Dev, Fn, I, J;
  EFI_PCI_IO_PROTOCOL  *Pci;
  UINT32               Id, Cls;
  PCI_ENTRY            T;

  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiPciIoProtocolGuid, NULL, &Count, &Handles))) {
    return;
  }

  for (Index = 0; (Index < Count) && (gHw.PciCount < MAX_PCI); Index++) {
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiPciIoProtocolGuid, (VOID **)&Pci)) ||
        EFI_ERROR (Pci->GetLocation (Pci, &Seg, &Bus, &Dev, &Fn)) ||
        EFI_ERROR (Pci->Pci.Read (Pci, EfiPciIoWidthUint32, 0, 1, &Id)) ||
        EFI_ERROR (Pci->Pci.Read (Pci, EfiPciIoWidthUint32, 8, 1, &Cls)))
    {
      continue;
    }

    if ((Bus == 0) && (Dev == 0x18) && (Fn == 3) && ((UINT16)Id == 0x1022)) {
      mNbMisc = Pci;
    }

    gHw.Pci[gHw.PciCount].Bus   = (UINT8)Bus;
    gHw.Pci[gHw.PciCount].Dev   = (UINT8)Dev;
    gHw.Pci[gHw.PciCount].Fn    = (UINT8)Fn;
    gHw.Pci[gHw.PciCount].Vid   = (UINT16)Id;
    gHw.Pci[gHw.PciCount].Did   = (UINT16)(Id >> 16);
    gHw.Pci[gHw.PciCount].Class = Cls >> 8;
    gHw.PciCount++;
  }

  FreePool (Handles);

  // sort by bus:dev.fn
  for (I = 1; I < gHw.PciCount; I++) {
    T = gHw.Pci[I];
    for (J = I; J > 0; J--) {
      PCI_ENTRY  *P = &gHw.Pci[J - 1];

      if (((UINT32)P->Bus << 8 | P->Dev << 3 | P->Fn) <= ((UINT32)T.Bus << 8 | T.Dev << 3 | T.Fn)) {
        break;
      }

      gHw.Pci[J] = *P;
    }

    gHw.Pci[J] = T;
  }
}

STATIC
VOID
TrimCopy (
  OUT CHAR16       *Dst,
  IN  UINTN        DstLen,
  IN  CONST CHAR8  *Src,
  IN  UINTN        SrcLen
  )
{
  UINTN  I, N;

  N = 0;
  for (I = 0; (I < SrcLen) && (N + 1 < DstLen); I++) {
    if ((Src[I] == ' ') && ((N == 0) || (Dst[N - 1] == L' '))) {
      continue;
    }

    if ((Src[I] < 0x20) || (Src[I] > 0x7E)) {
      continue;
    }

    Dst[N++] = Src[I];
  }

  while ((N > 0) && (Dst[N - 1] == L' ')) {
    N--;
  }

  Dst[N] = 0;
}

STATIC
VOID
DiskName (
  IN  EFI_HANDLE  Handle,
  OUT DISK_ENTRY  *E
  )
{
  EFI_DISK_INFO_PROTOCOL    *Di;
  EFI_USB_IO_PROTOCOL       *Usb;
  ATA_IDENTIFY_DATA         *Id;
  UINT32                    Size;
  UINTN                     I;
  CHAR8                     Model[41];
  EFI_USB_DEVICE_DESCRIPTOR Dd;
  CHAR16                    *Str;
  EFI_DEVICE_PATH_PROTOCOL  *Dp;
  CHAR16                    *Text;

  Dp = DevicePathFromHandle (Handle);
  if (Dp != NULL) {
    Text = ConvertDevicePathToText (Dp, TRUE, TRUE);
    if (Text != NULL) {
      // keep the tail: that is the part that tells devices apart
      I = StrLen (Text);
      StrCpyS (E->Path, ARRAY_SIZE (E->Path), (I >= ARRAY_SIZE (E->Path)) ? Text + I - (ARRAY_SIZE (E->Path) - 1) : Text);
      FreePool (Text);
    }
  }

  if (!EFI_ERROR (gBS->HandleProtocol (Handle, &gEfiDiskInfoProtocolGuid, (VOID **)&Di))) {
    Id = AllocateZeroPool (sizeof (*Id));
    if (Id != NULL) {
      Size = sizeof (*Id);
      if (!EFI_ERROR (Di->Identify (Di, Id, &Size))) {
        for (I = 0; I < 20; I++) {      // ATA strings are byte-swapped words
          Model[2 * I]     = Id->ModelName[2 * I + 1];
          Model[2 * I + 1] = Id->ModelName[2 * I];
        }

        TrimCopy (E->Name, ARRAY_SIZE (E->Name), Model, 40);
      }

      FreePool (Id);
    }

    if (E->Name[0] == 0) {
      StrCpyS (E->Name, ARRAY_SIZE (E->Name), L"Internal drive (SATA)");
    }

    return;
  }

  if (!EFI_ERROR (gBS->HandleProtocol (Handle, &gEfiUsbIoProtocolGuid, (VOID **)&Usb)) &&
      !EFI_ERROR (Usb->UsbGetDeviceDescriptor (Usb, &Dd)))
  {
    if ((Dd.StrProduct != 0) && !EFI_ERROR (Usb->UsbGetStringDescriptor (Usb, 0x0409, Dd.StrProduct, &Str))) {
      UnicodeSPrint (E->Name, sizeof (E->Name), L"USB  %s", Str);
      FreePool (Str);
    } else {
      UnicodeSPrint (E->Name, sizeof (E->Name), L"USB storage %04X:%04X", Dd.IdVendor, Dd.IdProduct);
    }

    return;
  }

  StrCpyS (E->Name, ARRAY_SIZE (E->Name), E->Removable ? L"Removable disk" : L"Disk");
}

VOID
HwScanDisks (
  VOID
  )
{
  EFI_HANDLE             *Handles;
  UINTN                  Count, Index;
  EFI_BLOCK_IO_PROTOCOL  *Bio;
  PS4_IMG_DISK_PROTOCOL  *Img;
  DISK_ENTRY             *E;

  gHw.DiskCount  = 0;
  gHw.ImageCount = 0;
  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &Count, &Handles))) {
    return;
  }

  for (Index = 0; (Index < Count) && (gHw.DiskCount < MAX_DISKS); Index++) {
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiBlockIoProtocolGuid, (VOID **)&Bio))) {
      continue;
    }

    Img = NULL;
    gBS->HandleProtocol (Handles[Index], &mImgDiskGuid, (VOID **)&Img);
    if ((Img == NULL) && (Bio->Media->LogicalPartition || !Bio->Media->MediaPresent)) {
      continue;
    }

    E = &gHw.Disks[gHw.DiskCount++];
    ZeroMem (E, sizeof (*E));
    E->Handle    = Handles[Index];
    E->BlockSize = Bio->Media->BlockSize;
    E->Bytes     = MultU64x32 (Bio->Media->LastBlock + 1, Bio->Media->BlockSize);
    E->Removable = Bio->Media->RemovableMedia;
    E->ReadOnly  = Bio->Media->ReadOnly;
    if (Img != NULL) {
      E->Ps4Image = TRUE;
      E->Writable = Img->Writable;
      E->Extents  = Img->ExtentCount;
      UnicodeSPrint (E->Name, sizeof (E->Name), L"%a", Img->Name);
      gHw.ImageCount++;
      DiskName (Handles[Index], E);     // path only: no DiskInfo / UsbIo on an image
      UnicodeSPrint (E->Name, sizeof (E->Name), L"%a", Img->Name);
    } else {
      DiskName (Handles[Index], E);
    }
  }

  FreePool (Handles);
}

VOID
HwCollect (
  VOID
  )
{
  EFI_GRAPHICS_OUTPUT_PROTOCOL  *Gop;

  ZeroMem (&gHw, sizeof (gHw));
  CollectCpu ();
  CollectMemory ();
  CollectPci ();
  Identify ();
  HwScanDisks ();

  UnicodeSPrint (gHw.FwVendor, sizeof (gHw.FwVendor), L"%s", gST->FirmwareVendor);
  gHw.FwRevision   = gST->FirmwareRevision;
  gHw.UefiRevision = gST->Hdr.Revision;
  if (!EFI_ERROR (gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&Gop))) {
    gHw.GopW     = Gop->Mode->Info->HorizontalResolution;
    gHw.GopH     = Gop->Mode->Info->VerticalResolution;
    gHw.GopModes = Gop->Mode->MaxMode;
  }
}

/**
  CPU temperature in milli-degrees C, from D18F3xA4 (Reported Temperature
  Control) of the family 16h northbridge: CurTmp[31:21] in 0.125 C steps,
  49 C lower when CurTmpTjSel[17:16] = 11b.  MAX_INT32 when unavailable.
**/
INT32
HwCpuTempMilliC (
  VOID
  )
{
  UINT32  V;
  INT32   T;

  if ((mNbMisc == NULL) || EFI_ERROR (mNbMisc->Pci.Read (mNbMisc, EfiPciIoWidthUint32, 0xA4, 1, &V))) {
    return MAX_INT32;
  }

  T = (INT32)((V >> 21) & 0x7FF) * 125;
  if (((V >> 16) & 3) == 3) {
    T -= 49000;
  }

  return T;
}
