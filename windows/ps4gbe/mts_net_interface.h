/* SPDX-License-Identifier: GPL-2.0-only
 * Private kernel-only Ethernet transport. No DMA addresses cross this ABI. */
#ifndef PS4_MTS_NET_INTERFACE_H
#define PS4_MTS_NET_INTERFACE_H
static const GUID MtsNetInterfaceGuid =
    {0xf52a33f6,0xb073,0x4bc7,{0xa6,0x95,0x8b,0x20,0xa2,0x11,0xe1,0x76}};
#define MTS_NET_VERSION 3U
#define MTS_NET_MAX_FRAME 1514U
#define IOCTL_MTS_NET_INFO CTL_CODE(FILE_DEVICE_UNKNOWN,0x810,METHOD_BUFFERED,FILE_READ_ACCESS)
#define IOCTL_MTS_NET_EXCHANGE CTL_CODE(FILE_DEVICE_UNKNOWN,0x814,METHOD_BUFFERED,FILE_READ_ACCESS)
#define MTS_NET_BATCH 32U
#define MTS_NET_TX_LIMIT 128U
#define IOCTL_MTS_NET_STOP CTL_CODE(FILE_DEVICE_UNKNOWN,0x815,METHOD_BUFFERED,FILE_READ_ACCESS)
typedef struct {
    ULONG Version, Active, Link, Fault, Submitted, Completed, RxGood, RxDropped;
    UCHAR Mac[6], Reserved[2];
} MTS_NET_INFO;
typedef struct {
    ULONG Length;
    UCHAR Data[MTS_NET_MAX_FRAME];
} MTS_NET_FRAME;
/* One buffered kernel request: TX entries are consumed first, then the
 * aliased SystemBuffer is reused for a variable-length RX response.
 * The NDIS frontend never maps or sees controller DMA memory. */
typedef struct {
    ULONG Version, Count;
    MTS_NET_FRAME Frame[MTS_NET_BATCH];
} MTS_NET_BATCH_IN;
typedef struct {
    MTS_NET_INFO Info;
    ULONG Accepted, Examined, RxCount;
    MTS_NET_FRAME Frame[MTS_NET_BATCH];
} MTS_NET_BATCH_OUT;
#define MTS_NET_IN_BYTES(n) ((ULONG)FIELD_OFFSET(MTS_NET_BATCH_IN,Frame)+(n)*sizeof(MTS_NET_FRAME))
#define MTS_NET_OUT_BYTES(n) ((ULONG)FIELD_OFFSET(MTS_NET_BATCH_OUT,Frame)+(n)*sizeof(MTS_NET_FRAME))
#endif


