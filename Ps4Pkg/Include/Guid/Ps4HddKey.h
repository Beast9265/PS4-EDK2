/** @file
  The PS4 internal drive key, handed from the bzImage loader to UEFI.

  The user partition of the internal drive is AES-XTS encrypted with a
  per-console key (the "EAP HDD key", 32 bytes).  The PS4 Linux loader
  payload reads it out of Orbis and appends a cpio archive holding
  key/eap_hdd_key.bin to the initramfs it passes on - PS4 Linux picks it up
  as /key/eap_hdd_key.bin.  phase4 finds the same file in the ramdisk and
  publishes the key through this GUID HOB (and keeps a copy in the warm-reset
  area, since the ramdisk is gone after an OS ran).

  Shared by phase4/ (plain C) and Ps4Pkg (EDK2), so only fixed-width types.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef PS4_HDD_KEY_H_
#define PS4_HDD_KEY_H_

#define PS4_HDD_KEY_HOB_GUID \
  { 0x2f6d9c41, 0x7b3a, 0x4c58, { 0x9e, 0x02, 0x6a, 0xd1, 0x45, 0xb8, 0x3c, 0x7f } }

#define PS4_HDD_KEY_SIZE  32

typedef struct {
  unsigned char    Key[PS4_HDD_KEY_SIZE];   /* XTS: data key (16) followed by tweak key (16) */
} PS4_HDD_KEY_HOB;

#endif
