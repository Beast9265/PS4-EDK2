/** @file
  A disk image file on the PS4 user partition, as mapped by Ps4ImgDiskDxe.

  Installed next to the image's Block I/O.  It lets a consumer that cannot
  use the firmware's Block I/O any more - the hypervisor, after
  ExitBootServices - reach the same sectors: the map from the image to the
  partition, and the partition's crypto parameters.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef PS4_IMG_DISK_PROTOCOL_H_
#define PS4_IMG_DISK_PROTOCOL_H_

#include <Protocol/Ps4HddCrypt.h>

#define PS4_IMG_DISK_PROTOCOL_GUID \
  { 0x3d8f51c4, 0x6a07, 0x4e2b, { 0x90, 0xbd, 0x17, 0x4c, 0xe8, 0x35, 0xa2, 0x69 } }

///
/// The Block I/O of an image that is not a disk (the firmware TPM's
/// ps4tpm.nv) is installed under this GUID instead of the standard one, so
/// that no partition driver, boot option or storage list picks it up.
///
#define PS4_IMG_PRIVATE_BLOCK_IO_GUID \
  { 0x6b2e0f7d, 0x93a1, 0x4c58, { 0xb4, 0x6e, 0x2d, 0x81, 0x5f, 0xc7, 0x0a, 0x39 } }

///
/// A run of 512-byte sectors: Count sectors of the image starting at Start
/// lie at Sector of the (decrypted) partition.  Ordered by Start, gap-free.
///
typedef struct {
  UINT64    Start;
  UINT64    Sector;
  UINT64    Count;
} PS4_IMG_EXTENT;

typedef struct {
  UINT64                    Sectors;        ///< size of the image
  UINTN                     ExtentCount;
  CONST PS4_IMG_EXTENT      *Extents;
  PS4_HDD_CRYPT_PROTOCOL    *Crypt;         ///< NULL: the image is read-only
  BOOLEAN                   Writable;       ///< map checked and a write test passed
  CHAR8                     Name[64];
} PS4_IMG_DISK_PROTOCOL;

#endif
