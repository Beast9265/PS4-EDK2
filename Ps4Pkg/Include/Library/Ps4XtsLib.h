/** @file
  AES-128-XTS over 512-byte sectors, as the PS4 encrypts its internal drive.

  Position independent and free of library calls and pointer-valued globals:
  besides the DXE drivers, the hypervisor's host side links it.  The AES
  rounds use xmm0 and xmm1; a caller that runs under someone else's register
  state (the hypervisor host) saves and restores them itself.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef PS4_XTS_LIB_H_
#define PS4_XTS_LIB_H_

#include <Base.h>

#define PS4_XTS_SECTOR  512

typedef struct {
  UINT8    DataEnc[176];    // key 1 (bytes 0..15 of the XTS key): encryption round keys
  UINT8    DataDec[176];    // key 1: decryption round keys
  UINT8    TweakEnc[176];   // key 2 (bytes 16..31)
} PS4_XTS_CTX;

VOID  EFIAPI  Ps4AesEncBlock (IN CONST UINT8 *RoundKeys, IN OUT UINT8 *Block);
VOID  EFIAPI  Ps4AesDecBlock (IN CONST UINT8 *DecRoundKeys, IN OUT UINT8 *Block);
VOID  EFIAPI  Ps4AesInvKeys (IN CONST UINT8 *RoundKeys, OUT UINT8 *DecRoundKeys);

/** Key: 32 bytes, data key followed by tweak key (Linux "xts(aes)", cryptsetup aes-xts-plain64 -s 256). **/
VOID
Ps4XtsSetKey (
  OUT PS4_XTS_CTX  *Ctx,
  IN  CONST UINT8  *Key
  );

/** One sector in place; the tweak is the little-endian 64-bit sector number ("plain64"). **/
VOID
Ps4XtsSector (
  IN     CONST PS4_XTS_CTX  *Ctx,
  IN     UINT64             Sector,
  IN OUT UINT8              *Data,
  IN     BOOLEAN            Encrypt
  );

#endif
