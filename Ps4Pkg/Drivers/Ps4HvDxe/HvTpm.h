/** @file
  Ps4HvDxe: the firmware TPM 2.0 (HvTpm.c).

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef HV_TPM_H_
#define HV_TPM_H_

#include <Ps4TpmCore.h>

extern PS4_TPM_CORE_API  *gHvTpm;          ///< NULL: no TPM
extern UINT64            gHvTpmTscPerMs;
extern UINT64            gHvTpmHideBase;  ///< 2 MiB aligned, left out of the nested page tables
extern UINT64            gHvTpmHideSize;
extern UINT64            gHvTpmBuf;

#define HV_TPM_CRB_GPA   0xFED40000ULL      ///< CRB registers, localities 0-4 (trapped)
#define HV_TPM_CRB_SIZE  0x5000

/** CRB register access from a VM exit (HvExit.c). **/
UINT64 HvTpmMmioRead (IN UINT32 Off, IN UINTN Size);
VOID   HvTpmMmioWrite (IN UINT32 Off, IN UINTN Size, IN UINT64 V);

/**
  Host side, NVMe lock held, disk idle: if the TPM's NV changed, write it to
  the NV file (HvNvme.c RunQueue).
**/
VOID HvTpmNvFlush (VOID);

/** Load and power on the TPM core (before ExitBootServices). **/
BOOLEAN
HvTpmStart (
  IN UINT64  TscPerSec
  );

#endif
