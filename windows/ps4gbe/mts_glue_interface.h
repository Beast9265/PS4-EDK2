/* SPDX-License-Identifier: GPL-2.0-only
 * Private kernel-to-kernel live Baikal glue snapshot, version 1.
 * No user-mode opens or IOCTLs, no configurable address or write operation.
 */
#ifndef PS4_MTS_GLUE_INTERFACE_H
#define PS4_MTS_GLUE_INTERFACE_H
static const GUID MtsGlueInterfaceGuid =
    {0x95ba3a42, 0x637a, 0x4a7c, {0x9a, 0x74, 0x4e, 0x3f, 0xd9, 0x41, 0x61, 0x2b}};
#define MTS_GLUE_SNAPSHOT_VERSION 1U
#define IOCTL_MTS_GLUE_SNAPSHOT CTL_CODE(FILE_DEVICE_UNKNOWN, 0x804, METHOD_BUFFERED, FILE_READ_ACCESS)
typedef struct _MTS_GLUE_SNAPSHOT {
    ULONG Version;
    ULONG VendorDevice;
    ULONG Bus;
    ULONG DeviceFunction;
    ULONG GateValue;
    ULONG Generation;
    ULONG Flags;
} MTS_GLUE_SNAPSHOT;
#define MTS_GLUE_LIVE_GATE 1U
#endif
