/** @file
  Panasonic MN864729 DP->HDMI bridge on the PS4 Slim, driven through the
  ICC "I2C command queue" service (ICC major 0x10, minor 0).

  Command queue request (ICC payload):
    UINT8  Code        (4)
    UINT16 Length      (whole request, little endian)
    UINT8  GroupCount
    groups: { UINT8 Major; UINT8 Length (incl. this 4-byte header);
              UINT8 Minor; UINT8 Count } followed by Count 4..5 byte entries
  Operations (Major, Minor) and entry layout:
    READ       (1,1) : count, addr_hi, addr_lo, 0
    WRITE      (2,2) : 1, addr_hi, addr_lo, value
    MASK       (2,3) : 1, addr_hi, addr_lo, value, mask
    DELAY      (3,1) : 0, time_lo, time_hi, 0
    WAIT_SET   (3,2) : 0, addr_hi, addr_lo, mask
    WAIT_CLEAR (3,3) : 0, addr_hi, addr_lo, mask
    EVENTCTL   (5,4) : enable
  Reply: Res1, Res2 (both 0 on success), Unk1, Unk2, Count, then data;
  read data follows a 3-byte per-command header.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef MN864729_LIB_H_
#define MN864729_LIB_H_

#include <Uefi.h>

#define MN_CQ_MAX  0x7EC

typedef struct {
  UINT8    Buffer[MN_CQ_MAX];
  UINTN    Used;          // bytes in Buffer (incl. 4-byte request header)
  UINTN    GroupOffset;   // offset of the current group header, 0 = none
  UINT8    GroupMajor;
  UINT8    GroupMinor;
  UINT8    Reply[0x7EB + 5];
  UINTN    ReplyLength;
} MN_CQ;

VOID  EFIAPI MnCqInit (OUT MN_CQ *Q);
VOID  EFIAPI MnCqRead (IN OUT MN_CQ *Q, IN UINT16 Addr, IN UINT8 Count);
VOID  EFIAPI MnCqWrite (IN OUT MN_CQ *Q, IN UINT16 Addr, IN UINT8 Value);
VOID  EFIAPI MnCqMask (IN OUT MN_CQ *Q, IN UINT16 Addr, IN UINT8 Value, IN UINT8 Mask);
VOID  EFIAPI MnCqDelay (IN OUT MN_CQ *Q, IN UINT16 Time);
VOID  EFIAPI MnCqWaitSet (IN OUT MN_CQ *Q, IN UINT16 Addr, IN UINT8 Mask);
VOID  EFIAPI MnCqWaitClear (IN OUT MN_CQ *Q, IN UINT16 Addr, IN UINT8 Mask);
VOID  EFIAPI MnCqEventControl (IN OUT MN_CQ *Q, IN BOOLEAN Enable);

/**
  Send the queue. On success the reply is in Q->Reply / Q->ReplyLength.
**/
EFI_STATUS
EFIAPI
MnCqExec (
  IN OUT MN_CQ  *Q
  );

/**
  Read Count (<= 128) bridge registers starting at Addr.
**/
EFI_STATUS
EFIAPI
MnReadRegs (
  IN  UINT16  Addr,
  IN  UINT8   Count,
  OUT UINT8   *Data
  );

/**
  The bridge's bring-up sequences as command queues (built, not sent): video
  (DP receiver lock, HDMI format, output on), then the two audio queues.
**/
VOID  EFIAPI MnBuildEnableVideo (OUT MN_CQ *Q, IN UINT8 Vic, IN BOOLEAN Cuh12xx);
VOID  EFIAPI MnBuildAudioInput (OUT MN_CQ *Q);
VOID  EFIAPI MnBuildAudioEnable (OUT MN_CQ *Q);

/**
  Closes a queue for a sender other than MnCqExec: the ICC request (major
  0x10, minor 0) is Q->Buffer, Q->Used bytes.
**/
VOID  EFIAPI MnCqFinish (IN OUT MN_CQ *Q);

#endif
