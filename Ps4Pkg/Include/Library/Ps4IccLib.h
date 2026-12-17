/** @file
  ICC: request/reply mailbox between the host and the PS4 system controller,
  reached through the Sony southbridge (Belize).

  Hardware facts (Belize, PS4 Slim CUH-2100):
    - doorbell / status registers: BAR4 of 00:14.4 (PCIe glue) + 0x184000
        +0x804 doorbell, +0x814 status (bit0 = message pending, bit1 = ack)
    - message buffers: BAR5 of 00:14.6 (MEM) + 0x2C000
        +0x000 request, +0x800 reply; each with FULL (+0x7F0) / EMPTY (+0x7F4)
    - message = 12 byte header + payload, at least 0x20 bytes in total:
        magic(0x42 request/reply, 0x24 event) major minor(16) unknown(16)
        cookie(16) length(16, incl. header) checksum(16, byte sum of header
        with checksum=0 plus payload)
    - reply minor = request minor | 0x4000; events have minor bit 0x8000.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef PS4_ICC_LIB_H_
#define PS4_ICC_LIB_H_

#include <Uefi.h>

#define PS4_ICC_MAX_PAYLOAD  (0x7F0 - 12)

/**
  Called for every event message (minor bit 0x8000) seen while waiting.
**/
typedef
VOID
(EFIAPI *PS4_ICC_EVENT_HANDLER)(
  IN UINT8        Major,
  IN UINT16       Minor,
  IN CONST UINT8  *Data,
  IN UINTN        Length,
  IN VOID         *Context
  );

/**
  Locate the ICC registers/buffers. Safe to call more than once.
**/
EFI_STATUS
EFIAPI
Ps4IccInit (
  VOID
  );

/**
  Send a request and wait (polling) for its reply.

  @param[out] ReplyLength  Payload bytes the controller returned (may exceed
                           ReplySize; only ReplySize bytes are copied).
**/
EFI_STATUS
EFIAPI
Ps4IccCommand (
  IN  UINT8        Major,
  IN  UINT16       Minor,
  IN  CONST VOID   *Data       OPTIONAL,
  IN  UINTN        Length,
  OUT VOID         *Reply      OPTIONAL,
  IN  UINTN        ReplySize,
  OUT UINTN        *ReplyLength OPTIONAL
  );

/**
  Process pending event messages for up to TimeoutUs microseconds.
**/
VOID
EFIAPI
Ps4IccPollEvents (
  IN UINTN  TimeoutUs
  );

VOID
EFIAPI
Ps4IccSetEventHandler (
  IN PS4_ICC_EVENT_HANDLER  Handler,
  IN VOID                   *Context
  );

/**
  Set the console power LED channels (dynamic preset, major 0x09 minor 0x0020).
**/
EFI_STATUS
EFIAPI
Ps4IccSetLed (
  IN UINT8  Blue,
  IN UINT8  White,
  IN UINT8  Orange
  );

#endif
