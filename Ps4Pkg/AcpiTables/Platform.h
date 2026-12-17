/** @file
  Common identifiers for the PS4 ACPI tables.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
#ifndef PS4_ACPI_PLATFORM_H_
#define PS4_ACPI_PLATFORM_H_

#include <IndustryStandard/Acpi.h>
#include <IndustryStandard/HighPrecisionEventTimerTable.h>

#define PS4_ACPI_OEM_ID            'P','S','4','E','D','K'
#define PS4_ACPI_OEM_REVISION      0x00000001
#define PS4_ACPI_CREATOR_ID        SIGNATURE_32 ('P','S','4','U')
#define PS4_ACPI_CREATOR_REVISION  0x00000001

#define PS4_HPET_BASE              0xD0382000ULL   // Belize 00:14.4 BAR4 + 0x182000

#define PS4_ACPI_HEADER(Sig, Type, Rev, TableId)  \
  { Sig, sizeof (Type), Rev, 0, { PS4_ACPI_OEM_ID }, TableId, \
    PS4_ACPI_OEM_REVISION, PS4_ACPI_CREATOR_ID, PS4_ACPI_CREATOR_REVISION }

#endif
