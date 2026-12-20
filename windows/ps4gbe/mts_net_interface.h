/* SPDX-License-Identifier: GPL-2.0-only
 * Private kernel-only Ethernet transport. No DMA addresses cross this ABI. */
#ifndef PS4_MTS_NET_INTERFACE_H
#define PS4_MTS_NET_INTERFACE_H
static const GUID MtsNetInterfaceGuid =
    {0xf52a33f6,0xb073,0x4bc7,{0xa6,0x95,0x8b,0x20,0xa2,0x11,0xe1,0x76}};
#define MTS_NET_VERSION 1U
#define MTS_NET_MAX_FRAME 1514U
#define IOCTL_MTS_NET_INFO CTL_CODE(FILE_DEVICE_UNKNOWN,0x810,METHOD_BUFFERED,FILE_READ_ACCESS)
#define IOCTL_MTS_NET_TX   CTL_CODE(FILE_DEVICE_UNKNOWN,0x811,METHOD_BUFFERED,FILE_READ_ACCESS)
#define IOCTL_MTS_NET_RX   CTL_CODE(FILE_DEVICE_UNKNOWN,0x812,METHOD_BUFFERED,FILE_READ_ACCESS)
#define IOCTL_MTS_NET_STOP CTL_CODE(FILE_DEVICE_UNKNOWN,0x813,METHOD_BUFFERED,FILE_READ_ACCESS)
typedef struct {
    ULONG Version, Active, Link, Fault, Submitted, Completed, RxGood, RxDropped;
    UCHAR Mac[6], Reserved[2];
} MTS_NET_INFO;
typedef struct {
    ULONG Length;
    UCHAR Data[MTS_NET_MAX_FRAME];
} MTS_NET_FRAME;
#endif
