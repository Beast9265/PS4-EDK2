/** @file
  Write guard of the PS4 internal drive.

  Once the firmware can see the internal drive, anything running in it could
  write to it: a boot loader, an installer picking the wrong disk, a command
  typed in the shell.  The drive holds Orbis itself.  Ps4SataDxe therefore
  refuses every write to the drive's Block I/O unless the one driver that
  knows which sectors belong to a disk image has opened the guard for the
  duration of its own write.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef PS4_DISK_GUARD_PROTOCOL_H_
#define PS4_DISK_GUARD_PROTOCOL_H_

#define PS4_DISK_GUARD_PROTOCOL_GUID \
  { 0x6e21c0a8, 0x4f93, 0x4b57, { 0x8d, 0x0a, 0x73, 0xb5, 0x1e, 0x94, 0xf6, 0x20 } }

typedef struct _PS4_DISK_GUARD_PROTOCOL PS4_DISK_GUARD_PROTOCOL;

/** TRUE lets writes to the internal drive through, FALSE refuses them again. **/
typedef
VOID
(EFIAPI *PS4_DISK_GUARD_ALLOW)(
  IN PS4_DISK_GUARD_PROTOCOL  *This,
  IN BOOLEAN                  Allow
  );

struct _PS4_DISK_GUARD_PROTOCOL {
  PS4_DISK_GUARD_ALLOW    Allow;
};

#endif
