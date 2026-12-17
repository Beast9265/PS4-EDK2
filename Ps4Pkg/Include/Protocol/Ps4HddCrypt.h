/** @file
  Writing through the decrypted view of the PS4 user partition.

  Ps4HddCryptDxe's Block I/O on that view is read-only on purpose: the
  partition holds Orbis' UFS2 filesystem and no generic consumer may write
  to it.  A driver that knows exactly which sectors belong to it - the
  blocks of a disk image file - writes them through this protocol, installed
  on the same handle.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef PS4_HDD_CRYPT_PROTOCOL_H_
#define PS4_HDD_CRYPT_PROTOCOL_H_

#define PS4_HDD_CRYPT_PROTOCOL_GUID \
  { 0x9b4e6a12, 0x3c57, 0x4d80, { 0xa6, 0x1f, 0x58, 0xe2, 0x0b, 0x93, 0xc7, 0x4d } }

typedef struct _PS4_HDD_CRYPT_PROTOCOL PS4_HDD_CRYPT_PROTOCOL;

/**
  Encrypt and write whole 512-byte sectors of the partition.

  @param[in] Lba         first sector, relative to the partition
  @param[in] BufferSize  bytes, a multiple of 512
  @param[in] Buffer      plaintext; left untouched
**/
typedef
EFI_STATUS
(EFIAPI *PS4_HDD_CRYPT_WRITE_SECTORS)(
  IN PS4_HDD_CRYPT_PROTOCOL  *This,
  IN EFI_LBA                 Lba,
  IN UINTN                   BufferSize,
  IN CONST VOID              *Buffer
  );

struct _PS4_HDD_CRYPT_PROTOCOL {
  PS4_HDD_CRYPT_WRITE_SECTORS    WriteSectors;
  ///
  /// For a consumer that goes to the drive itself once the firmware's
  /// drivers are gone (the hypervisor): where the partition starts on the
  /// drive, and what is added to a partition sector to get its XTS tweak.
  ///
  UINT64                         PartitionStartLba;
  UINT64                         IvOffset;
};

#endif
