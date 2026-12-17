/** @file
  Ps4SecureBootDxe - UEFI Secure Boot with keys built into the firmware.

  The PS4 has no flash for UEFI variables (VARIABLE_SUPPORT=EMU), so the
  key databases cannot persist.  Instead the keys live in the firmware
  volume and are enrolled again at every boot, just before the first boot
  option is loaded (ReadyToBoot comes before LoadImage in BmBoot):

    PK   Ps4Pkg/SecureBootKeys/PS4PK.crt (this project's own platform key)
    KEK  Microsoft Corporation KEK CA 2011, KEK 2K CA 2023
    db   Windows Production PCA 2011, Windows UEFI CA 2023,
         Microsoft UEFI CA 2011 / 2023, Option ROM UEFI CA 2023
    dbx  Microsoft's x64 DBX (EFI_SIGNATURE_LIST, file gPs4DbxEslFileGuid)

  An OS that rewrites a key database changes only the in-memory store: the
  next boot starts again from the keys in the firmware.  Setup's
  sec.secureboot switch (Ps4ConfigLib) decides whether anything is enrolled;
  without a PK the platform stays in Setup Mode and SecureBoot reads 0.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Guid/GlobalVariable.h>
#include <Guid/ImageAuthentication.h>
#include <Guid/AuthenticatedVariableFormat.h>
#include <UefiSecureBoot.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DxeServicesLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/Ps4ConfigLib.h>
#include <Library/SecureBootVariableLib.h>
#include <Library/SecureBootVariableProvisionLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>

/// FREEFORM file in the DXE FV holding the dbx contents (raw section)
STATIC EFI_GUID  mPs4DbxEslFileGuid = {
  0xb954513d, 0x22fa, 0x47d0, { 0xb1, 0xfd, 0x22, 0x87, 0x4e, 0xf0, 0x19, 0xbf }
};

STATIC
BOOLEAN
Ps4PkPresent (
  VOID
  )
{
  UINTN       Size;
  EFI_STATUS  Status;

  Size   = 0;
  Status = gRT->GetVariable (EFI_PLATFORM_KEY_NAME, &gEfiGlobalVariableGuid, NULL, &Size, NULL);
  return Status == EFI_BUFFER_TOO_SMALL;
}

STATIC
EFI_STATUS
Ps4EnrollDbx (
  VOID
  )
{
  EFI_STATUS  Status;
  VOID        *Esl;
  UINTN       Size;

  Status = GetSectionFromAnyFv (&mPs4DbxEslFileGuid, EFI_SECTION_RAW, 0, &Esl, &Size);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = EnrollFromInput (EFI_IMAGE_SECURITY_DATABASE1, &gEfiImageSecurityDatabaseGuid, Size, Esl);
  FreePool (Esl);
  return Status;
}

/**
  Signature lists from every RAW section of an FV file (x509 certificates),
  enrolled into a key database.  Straight from the firmware volume: the
  *Default variables are not writable this late (ReadyToBoot, after
  EndOfDxe), so the edk2 "from default" path cannot be used.
**/
STATIC
EFI_STATUS
Ps4EnrollCerts (
  IN EFI_GUID  *File,
  IN CHAR16    *Name,
  IN EFI_GUID  *Vendor
  )
{
  SECURE_BOOT_CERTIFICATE_INFO  Info[8];
  EFI_SIGNATURE_LIST            *List;
  UINTN                         ListSize, Count, Index;
  EFI_STATUS                    Status;

  for (Count = 0; Count < ARRAY_SIZE (Info); Count++) {
    if (EFI_ERROR (GetSectionFromAnyFv (File, EFI_SECTION_RAW, Count, (VOID **)&Info[Count].Data, &Info[Count].DataSize))) {
      break;
    }
  }

  if (Count == 0) {
    return EFI_NOT_FOUND;
  }

  Status = SecureBootCreateDataFromInput (&ListSize, &List, Count, Info);
  if (!EFI_ERROR (Status)) {
    Status = EnrollFromInput (Name, Vendor, ListSize, List);
    FreePool (List);
  }

  for (Index = 0; Index < Count; Index++) {
    FreePool ((VOID *)Info[Index].Data);
  }

  DEBUG ((DEBUG_INFO, "Ps4SecureBoot: %s: %d certificate(s), %r\n", Name, (UINT32)Count, Status));
  return Status;
}

STATIC
EFI_STATUS
Ps4EnrollKeys (
  VOID
  )
{
  EFI_STATUS  Status;

  // No PK yet: Setup Mode, where the key databases take unsigned (empty
  // AUTH2) writes.  Custom Mode is not needed, and asking for it needs a
  // physical-presence check this platform's variable driver refuses.

  // dbx first, PK last: enrolling the PK leaves Setup Mode
  Status = Ps4EnrollDbx ();
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Ps4SecureBoot: dbx: %r\n", Status));   // keep going without dbx
  }

  Status = Ps4EnrollCerts (&gDefaultdbFileGuid, EFI_IMAGE_SECURITY_DATABASE, &gEfiImageSecurityDatabaseGuid);
  if (!EFI_ERROR (Status)) {
    Status = Ps4EnrollCerts (&gDefaultKEKFileGuid, EFI_KEY_EXCHANGE_KEY_NAME, &gEfiGlobalVariableGuid);
  }

  if (!EFI_ERROR (Status)) {
    Status = Ps4EnrollCerts (&gDefaultPKFileGuid, EFI_PLATFORM_KEY_NAME, &gEfiGlobalVariableGuid);
  }

  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Ps4SecureBoot: enroll: %r, back to Setup Mode\n", Status));
    DeleteDb ();
    DeleteDbx ();
    DeleteKEK ();
    DeletePlatformKey ();
  }

  return Status;
}

STATIC
VOID
EFIAPI
Ps4SecureBootReadyToBoot (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  PS4_CONFIG  Cfg;
  EFI_STATUS  Status;
  UINT8       SecureBoot;
  UINTN       Size;

  gBS->CloseEvent (Event);

  Ps4ConfigLoad (&Cfg);
  if (!Cfg.SecureBoot) {
    DEBUG ((DEBUG_INFO, "Ps4SecureBoot: off in Setup\n"));
    return;
  }

  if (Ps4PkPresent ()) {
    return;
  }

  Status     = Ps4EnrollKeys ();
  SecureBoot = 0;
  Size       = sizeof (SecureBoot);
  gRT->GetVariable (EFI_SECURE_BOOT_MODE_NAME, &gEfiGlobalVariableGuid, NULL, &Size, &SecureBoot);
  DEBUG ((DEBUG_INFO, "Ps4SecureBoot: enroll %r, SecureBoot=%d\n", Status, SecureBoot));
}

EFI_STATUS
EFIAPI
Ps4SecureBootDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_EVENT  Event;

  return EfiCreateEventReadyToBootEx (TPL_CALLBACK, Ps4SecureBootReadyToBoot, NULL, &Event);
}
