/** @file
  RngLib for Ps4TpmCore: OpenSSL's random pool (EC blinding, BN_rand) draws
  from the TPM platform's entropy source (Ps4TpmCore Platform/Entropy.c).

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/RngLib.h>

// Ps4TpmCore Platform/Entropy.c
INT32
_plat__GetEntropy (
  OUT UINT8   *Entropy,
  IN  UINT32  Amount
  );

STATIC
BOOLEAN
Fill (
  OUT VOID   *Buf,
  IN  UINT32  Size
  )
{
  return (Buf != NULL) && (_plat__GetEntropy (Buf, Size) == (INT32)Size);
}

BOOLEAN EFIAPI GetRandomNumber16 (OUT UINT16 *Rand)  { return Fill (Rand, sizeof (*Rand)); }
BOOLEAN EFIAPI GetRandomNumber32 (OUT UINT32 *Rand)  { return Fill (Rand, sizeof (*Rand)); }
BOOLEAN EFIAPI GetRandomNumber64 (OUT UINT64 *Rand)  { return Fill (Rand, sizeof (*Rand)); }
BOOLEAN EFIAPI GetRandomNumber128 (OUT UINT64 *Rand) { return Fill (Rand, 2 * sizeof (*Rand)); }

EFI_STATUS
EFIAPI
GetRngGuid (
  OUT GUID  *RngGuid
  )
{
  return EFI_UNSUPPORTED;
}
