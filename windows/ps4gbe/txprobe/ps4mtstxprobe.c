/* SPDX-License-Identifier: GPL-2.0-only
 * Explicitly armed, boot-lifetime Baikal TX or RX hardware diagnostic.
 * Derived from the validated PS4 MTS NDIS and glue code; hardware sequence
 * per GPL-2.0 Linux MTS2 (meerzulee/linux-psx) and register documentation
 * (Gcsman110/ps4-mts-linux-driver). NOT a production network driver.
 * Mutually exclusive TX/RX/NDIS modes, no user IOCTL or PCI writes.
 */
#include <ntddk.h>
#include "../mts_glue_interface.h"
#ifndef IO_ERR_DRIVER_ERROR
#define IO_ERR_DRIVER_ERROR ((NTSTATUS)0xC0040004L)
#endif
#ifndef PCI_WHICHSPACE_CONFIG
#define PCI_WHICHSPACE_CONFIG 0
#endif
#define TX_MARKER 0x4d545330UL
#define TX_TAG 'xTmP'
#define TX_ID 0x90d8104dUL
struct _MTS_LIVE_OWNER;
typedef struct _TX_EXTENSION {
    PDEVICE_OBJECT Pdo, Lower;
    IO_REMOVE_LOCK RemoveLock;
    KSPIN_LOCK LiveLock;
    UNICODE_STRING LiveLink;
    BOOLEAN InterfaceEnabled, ShutdownRegistered;
    BOOLEAN StopInProgress, StopInterrupted;
    struct _MTS_LIVE_OWNER *Live;
} TX_EXTENSION;
typedef struct _TX_MEMORY {
    PDMA_ADAPTER Adapter;
    PVOID Raw;
    PHYSICAL_ADDRESS Logical;
    PDEVICE_OBJECT PdoReference;
} TX_MEMORY;
/* Publication is irreversible for this diagnostic. Never free the DMA
 * adapter, common buffer or PDO reference after the first address write,
 * even when stop succeeds. Surprise removal cannot be prevented. */
static TX_MEMORY TxHeld;
static volatile LONG TxPublished;

static void TxLog(PDEVICE_OBJECT fdo, ULONG stage, NTSTATUS status,
                    const ULONG *values, ULONG count)
{
    PIO_ERROR_LOG_PACKET p;
    ULONG bytes;
    if (count > 8)
        return;
    bytes = FIELD_OFFSET(IO_ERROR_LOG_PACKET, DumpData) + (count + 2) * sizeof(ULONG);
    p = IoAllocateErrorLogEntry(fdo, (UCHAR)bytes);
    if (!p)
        return;
    RtlZeroMemory(p, bytes);
    p->MajorFunctionCode = IRP_MJ_PNP;
    /* Diagnostic records use the system I/O error log even on successful
     * observation, like the Ethernet probe. Interpret FinalStatus/stage. */
    p->ErrorCode = IO_ERR_DRIVER_ERROR;
    p->UniqueErrorValue = stage;
    p->FinalStatus = status;
    p->DumpDataSize = (USHORT)((count + 2) * sizeof(ULONG));
    p->DumpData[0] = TX_MARKER;
    p->DumpData[1] = stage;
    RtlCopyMemory(&p->DumpData[2], values, count * sizeof(ULONG));
    IoWriteErrorLogEntry(p);
}

static NTSTATUS TxConfigCompletion(PDEVICE_OBJECT device, PIRP irp, PVOID context)
{
    UNREFERENCED_PARAMETER(device);
    UNREFERENCED_PARAMETER(irp);
    KeSetEvent((PKEVENT)context, IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

/* Read our own PCI config via the lower PCI stack, at PASSIVE_LEVEL. */
static NTSTATUS TxReadConfig(TX_EXTENSION *e, ULONG *cfg, ULONG length)
{
    KEVENT done;
    PIRP irp;
    PIO_STACK_LOCATION sp;
    NTSTATUS status;

    irp = IoAllocateIrp(e->Lower->StackSize, FALSE);
    if (!irp)
        return STATUS_INSUFFICIENT_RESOURCES;
    KeInitializeEvent(&done, NotificationEvent, FALSE);
    irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
    irp->IoStatus.Information = 0;
    sp = IoGetNextIrpStackLocation(irp);
    sp->MajorFunction = IRP_MJ_PNP;
    sp->MinorFunction = IRP_MN_READ_CONFIG;
    sp->Parameters.ReadWriteConfig.WhichSpace = PCI_WHICHSPACE_CONFIG;
    sp->Parameters.ReadWriteConfig.Buffer = cfg;
    sp->Parameters.ReadWriteConfig.Offset = 0;
    sp->Parameters.ReadWriteConfig.Length = length;
    IoSetCompletionRoutine(irp, TxConfigCompletion, &done, TRUE, TRUE, TRUE);
    status = IoCallDriver(e->Lower, irp);
    if (status == STATUS_PENDING)
        KeWaitForSingleObject(&done, Executive, KernelMode, FALSE, NULL);
    status = irp->IoStatus.Status;
    if (NT_SUCCESS(status) && irp->IoStatus.Information != length)
        status = STATUS_DEVICE_DATA_ERROR;
    IoFreeIrp(irp);
    return status;
}


static NTSTATUS TxConsumeArm(ULONG *mode)
{
    UNICODE_STRING path, name;
    OBJECT_ATTRIBUTES oa;
    HANDLE key;
    ULONG zero = 0, size;
    NTSTATUS status;
    struct { KEY_VALUE_PARTIAL_INFORMATION Info; ULONG Extra; } val;
    *mode = 0;
    RtlInitUnicodeString(&path, L"\\Registry\\Machine\\System\\CurrentControlSet\\Services\\ps4mtstxprobe\\Parameters\\LiveArm");
    RtlInitUnicodeString(&name, L"RunTxOnce");
    InitializeObjectAttributes(&oa, &path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    status = ZwOpenKey(&key, KEY_QUERY_VALUE | KEY_SET_VALUE, &oa);
    if (status==STATUS_OBJECT_NAME_NOT_FOUND || status==STATUS_OBJECT_PATH_NOT_FOUND) return STATUS_SUCCESS;
    if (!NT_SUCCESS(status)) return status;
    status = ZwQueryValueKey(key, &name, KeyValuePartialInformation, &val, sizeof(val), &size);
    if (NT_SUCCESS(status) && val.Info.Type == REG_DWORD && val.Info.DataLength == sizeof(ULONG)) {
        ULONG value;
        RtlCopyMemory(&value, val.Info.Data, sizeof(value));
        if (value == 1 || value == 2 || value == 3) {
            /* Arm-TxOnce.ps1 creates LiveArm as a volatile key. Consume
             * the arm before any BAR or DMA operation; cold reboot also
             * removes it even if the driver never got here. */
            status = ZwSetValueKey(key, &name, 0, REG_DWORD, &zero, sizeof(zero));
            if (NT_SUCCESS(status)) *mode = value;
        } else if (value != 0) status = STATUS_INVALID_PARAMETER;
    } else if (NT_SUCCESS(status)) status = STATUS_INVALID_PARAMETER;
    ZwClose(key);
    return status;
}

static NTSTATUS TxQueryGate(void)
{
    PWSTR links = NULL;
    UNICODE_STRING name;
    PFILE_OBJECT file = NULL;
    PDEVICE_OBJECT target = NULL;
    MTS_GLUE_SNAPSHOT snap = {0};
    IO_STATUS_BLOCK ios = {0};
    KEVENT done;
    PIRP irp;
    NTSTATUS status = IoGetDeviceInterfaces(&MtsGlueInterfaceGuid, NULL, 0, &links);
    if (!NT_SUCCESS(status)) goto out;
    if (!links || !*links) { status = STATUS_NOT_FOUND; goto out; }
    RtlInitUnicodeString(&name, links);
    if (links[name.Length / sizeof(WCHAR) + 1]) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR; goto out;
    }
    status = IoGetDeviceObjectPointer(&name, FILE_READ_DATA, &file, &target);
    if (!NT_SUCCESS(status)) goto out;
    KeInitializeEvent(&done, NotificationEvent, FALSE);
    ios.Status = STATUS_UNSUCCESSFUL;
    irp = IoBuildDeviceIoControlRequest(IOCTL_MTS_GLUE_SNAPSHOT, target,
        NULL, 0, &snap, sizeof(snap), TRUE, &done, &ios);
    if (!irp) { status = STATUS_INSUFFICIENT_RESOURCES; goto out; }
    IoGetNextIrpStackLocation(irp)->FileObject = file;
    status = IoCallDriver(target, irp);
    if (status == STATUS_PENDING) {
        KeWaitForSingleObject(&done, Executive, KernelMode, FALSE, NULL);
        status = ios.Status;
    }
    if (NT_SUCCESS(status) &&
        (ios.Information != sizeof(snap) || snap.Version != MTS_GLUE_SNAPSHOT_VERSION ||
         snap.VendorDevice != 0x90db104dU || snap.Bus != 0 || snap.DeviceFunction != 0x00140004U ||
         !snap.Generation || snap.Flags != MTS_GLUE_LIVE_GATE || snap.GateValue))
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
out:
    if (file) ObDereferenceObject(file);
    if (links) ExFreePool(links);
    return status;
}

static void TxWait1ms(void)
{
    LARGE_INTEGER delay;
    delay.QuadPart = -10000;
    KeDelayExecutionThread(KernelMode, FALSE, &delay);
}

/* Begin portable TX probe core (used verbatim by host tests). */
#define TX_RING_BYTES 0x4000U
#define TX_RAW_BYTES 0x9000U
#define TX_SLOTS 256U
#define TX_COWN 0x80000000U
#define TX_EOR 0x40000000U
#define TX_SENTINEL 0xffff0000U
#define TX_FRAME_BYTES 60U
#define TX_MASK 0x007ffffaU
#define TX_INHERITED 0x10000000U
#define RX_INHERITED 0x10004000U
typedef struct { ULONG Word[4]; } TX_DESC;
typedef char TxDescriptorLayout[(sizeof(TX_DESC)==16)?1:-1];
typedef struct {
    volatile TX_DESC *Ring;
    UCHAR *Frame;
    ULONG RingBus, FrameBus;
} TX_LAYOUT;

static int TxPlan(PVOID raw, ULONGLONG bus, TX_LAYOUT *layout)
{
    ULONGLONG aligned, offset;
    if (!raw || !bus || bus > 0xffffffffULL - (TX_RAW_BYTES - 1U)) return 0;
    if (bus <= RX_INHERITED + TX_RING_BYTES - 1U &&
        bus + TX_RAW_BYTES - 1U >= TX_INHERITED) return 0;
    aligned = (bus + TX_RING_BYTES - 1U) & ~(ULONGLONG)(TX_RING_BYTES - 1U);
    offset = aligned - bus;
    if (offset + TX_RING_BYTES + 0x1000U > TX_RAW_BYTES ||
        ((ULONG_PTR)raw + (ULONG_PTR)offset) & 3U) return 0;
    layout->Ring = (volatile TX_DESC *)((UCHAR *)raw + (ULONG_PTR)offset);
    layout->Frame = (UCHAR *)layout->Ring + TX_RING_BYTES;
    layout->RingBus = (ULONG)aligned;
    layout->FrameBus = (ULONG)aligned + TX_RING_BYTES;
    return 1;
}

static void TxPrepare(TX_LAYOUT *l, const UCHAR mac[6])
{
    volatile TX_DESC *r = l->Ring;
    UCHAR *p = l->Frame;
    static const UCHAR payload[] = "PS4-MTS-TX-01";
    RtlZeroMemory((PVOID)r, TX_RING_BYTES + 0x1000U);
    for (ULONG i=0;i<TX_SLOTS;++i) {
        r[i].Word[0] = TX_COWN | (i==TX_SLOTS-1U ? TX_EOR : 0);
        r[i].Word[2] = TX_SENTINEL;
    }
    for (ULONG i=0;i<6;++i) { p[i]=0xff; p[6+i]=mac[i]; }
    p[12]=0x88; p[13]=0xb5;
    for (ULONG i=0;i<sizeof(payload)-1U;++i) p[14+i]=payload[i];
    KeMemoryBarrier();
}

static ULONG TxRead(PUCHAR mapped, ULONG reg) {
    return READ_REGISTER_ULONG((volatile ULONG *)(mapped+reg));
}
static void TxWrite(PUCHAR mapped, ULONG reg, ULONG val) {
    WRITE_REGISTER_ULONG((volatile ULONG *)(mapped+reg), val);
}
static int TxInheritedIdle(PUCHAR mapped, ULONG mask)
{
    ULONG tx=TxRead(mapped,0x3c), rx=TxRead(mapped,0x40);
    return TxRead(mapped,0x34)==0 && TxRead(mapped,0x38)==0 &&
        TxRead(mapped,0x54)==mask && TxRead(mapped,0x44)==TX_INHERITED &&
        TxRead(mapped,0x48)==RX_INHERITED &&
        tx>=TX_INHERITED && tx<TX_INHERITED+TX_SLOTS*16U && !(tx&15U) &&
        rx>=RX_INHERITED && rx<RX_INHERITED+TX_SLOTS*16U && !(rx&15U);
}

static int TxLiveLayout(PUCHAR mapped, const TX_LAYOUT *l, ULONG rx)
{
    return TxRead(mapped,0x54)==TX_MASK && TxRead(mapped,0x44)==l->RingBus &&
        TxRead(mapped,0x48)==RX_INHERITED && TxRead(mapped,0x40)==rx &&
        TxRead(mapped,0x38)==0;
}

/* Arm exactly one descriptor, after ring publication and TX start with
 * every descriptor initially CPU-owned. RX is never started or rebased. */
static ULONG TxRunOne(PUCHAR mapped, TX_LAYOUT *l, ULONG *published, ULONG *polls)
{
    ULONG rx, ctl;
    volatile TX_DESC *d=l->Ring;
    *polls=0;
    if (*published || !TxInheritedIdle(mapped,0x1018U)) return 1;
    rx=TxRead(mapped,0x40);
    TxWrite(mapped,0x54,TX_MASK);
    if (!TxInheritedIdle(mapped,TX_MASK)) return 2;
    /* The caller's boot-lifetime retention must already be committed.
     * This local flag records whether hardware can see the new addresses. */
    *published=1;
    KeMemoryBarrier();
    TxWrite(mapped,0x44,l->RingBus);
    if (!TxLiveLayout(mapped,l,rx) || TxRead(mapped,0x34)!=0) return 3;
    TxWrite(mapped,0x3c,l->RingBus);
    if (!TxLiveLayout(mapped,l,rx) || TxRead(mapped,0x3c)!=l->RingBus ||
        TxRead(mapped,0x34)!=0) return 3;
    TxWrite(mapped,0x34,1);
    ctl=TxRead(mapped,0x34);
    if ((ctl & ~8U) || !TxLiveLayout(mapped,l,rx) ||
        TxRead(mapped,0x3c)!=l->RingBus) return 4;
    d[0].Word[1]=l->FrameBus;
    d[0].Word[2]=d[0].Word[3]=0;
    d[0].Word[0]=TX_COWN|0x30000000U|TX_FRAME_BYTES;
    KeMemoryBarrier();
    d[0].Word[0]=0x30000000U|TX_FRAME_BYTES;
    KeMemoryBarrier();
    TxWrite(mapped,0x34,4);
    for (ULONG i=0;i<500;++i) {
        ++*polls;
        if (!TxLiveLayout(mapped,l,rx) || TxRead(mapped,0x34)==0xffffffffU)
            return 5;
        if (d[0].Word[0]&TX_COWN) {
            KeMemoryBarrier();
            if (d[0].Word[1]!=l->FrameBus || d[0].Word[2]>=TX_SENTINEL ||
                (d[0].Word[0]&0x7ffU)!=TX_FRAME_BYTES) return 6;
            return 0;
        }
        TxWait1ms();
    }
    return 7;
}

/* Stop even after a failed rebase/start/completion. Never reprogram the
 * addresses again or free them. Stop acknowledgement does NOT establish
 * that every posted DMA write has completed. */
static ULONG TxStopOne(PUCHAR mapped)
{
    ULONG ctl=TxRead(mapped,0x34);
    if (ctl==0xffffffffU || TxRead(mapped,0x54)==0xffffffffU) return 1;
    TxWrite(mapped,0x54,TX_MASK);
    if (TxRead(mapped,0x54)!=TX_MASK) return 2;
    TxWrite(mapped,0x34,2);
    for (ULONG i=0;i<500;++i) {
        ctl=TxRead(mapped,0x34);
        if (ctl==0xffffffffU) return 3;
        if (!ctl) {
            /* RX was never enabled. If unexpectedly active, stop it too. */
            ULONG rx=TxRead(mapped,0x38);
            if (rx==0xffffffffU) return 4;
            if (rx) {
                TxWrite(mapped,0x38,2);
                for (ULONG j=0;j<500;++j) {
                    rx=TxRead(mapped,0x38);
                    if (rx==0xffffffffU) return 4;
                    if (!rx) break;
                    TxWait1ms();
                }
            }
            return TxRead(mapped,0x34)==0 && TxRead(mapped,0x38)==0 &&
                TxRead(mapped,0x54)==TX_MASK ? 0U : 4U;
        }
        TxWait1ms();
    }
    return 5;
}

static ULONG TxCheckGuards(TX_LAYOUT *l, const UCHAR mac[6], ULONG *idle, ULONG *frameIntact)
{
    const UCHAR expected[]="PS4-MTS-TX-01";
    UCHAR *p=l->Frame;
    *idle=0; *frameIntact=1;
    for (ULONG i=1;i<TX_SLOTS;++i) {
        volatile TX_DESC *d=&l->Ring[i];
        if(d->Word[0]==(TX_COWN|(i==TX_SLOTS-1U?TX_EOR:0)) &&
            !d->Word[1] && d->Word[2]==TX_SENTINEL && !d->Word[3]) ++*idle;
    }
    for (ULONG i=0;i<6;++i)
        if(p[i]!=0xff || p[i+6]!=mac[i]) *frameIntact=0;
    if(p[12]!=0x88 || p[13]!=0xb5) *frameIntact=0;
    for (ULONG i=0;i<sizeof(expected)-1U;++i)
        if(p[i+14]!=expected[i]) *frameIntact=0;
    for (ULONG i=14+sizeof(expected)-1U;i<0x1000U;++i)
        if(p[i]) *frameIntact=0;
    for (ULONG i=TX_SLOTS*16U;i<TX_RING_BYTES;++i)
        if(((volatile UCHAR *)l->Ring)[i]) *frameIntact=0;
    return *idle==TX_SLOTS-1U && *frameIntact ? 0U : 1U;
}
/* End portable TX probe core. */


/* Begin portable RX probe core (same coherent allocation/ownership
 * contract, no TX address or start/doorbell writes). */
#define RX_POOL_BYTES 0x60000U
#define RX_BUFFER_BYTES 0x600U
#define RX_RAW_BYTES 0x68000U
#define RX_BAD_FLAGS (0x01000000U|0x02000000U|0x00100000U)
typedef struct {
    volatile TX_DESC *Ring;
    UCHAR *Pool;
    ULONG RingBus, PoolBus;
} RX_LAYOUT;

typedef struct {
    ULONG Seen, Good, Dropped, Matched, MatchSlot, MatchLength, MatchWord0;
} RX_OBS;

#define MTS_SMI_DONE 0x8000UL
#define MTS_SMI_BUSY 0x6000UL
#define MTS_PHY_UNKNOWN 0xffffffffUL

enum mts_phy_result {
    MtsPhyOk = 0,
    MtsPhyUnsafeBaseline = 1,
    MtsPhyWrongIrql = 2,
    MtsPhyBusError = 3,
    MtsPhyBusy = 4,
    MtsPhyClearFailed = 5,
    MtsPhyTimeout = 6,
    MtsPhyBadCompletion = 7,
    MtsPhyRereadFailed = 8,
    MtsPhyUnknownId = 9,
    MtsPhyUnexpectedPageOrControl = 10,
    MtsPhyInvalidCommand = 11,
    MtsPhyUnexpectedMmd = 12,
    MtsPhyRestoreMismatch = 13,
    MtsPhyInvalidStatus = 14
};

static ULONG RxMdioPhase(PUCHAR mapped, ULONG command, ULONG *value,
                          ULONG *last, int allowRestore, ULONG *issued)
{
    ULONG raw;
    *value = MTS_PHY_UNKNOWN;
    if (issued) *issued = 0;
    /* One qualified write is permitted only by the restore path. */
    switch (command) {
    case 0x4200UL: case 0x4300UL: case 0x5f00UL:
    case 0x4000UL: case 0x4100UL:
    case 0x01471e20UL: case 0x00001ee0UL:
        break;
    case 0x00001e60UL:
        if (!allowRestore || !issued) return MtsPhyInvalidCommand;
        break;
    default:
        return MtsPhyInvalidCommand;
    }
    raw = *last = TxRead(mapped,0);
    if (raw == MTS_PHY_UNKNOWN)
        return MtsPhyBusError;
    if (raw & MTS_SMI_BUSY)
        return MtsPhyBusy;

    TxWrite(mapped,0, MTS_SMI_DONE);
    raw = *last = TxRead(mapped,0);
    if (raw == MTS_PHY_UNKNOWN || (raw & (MTS_SMI_DONE | MTS_SMI_BUSY)))
        return MtsPhyClearFailed;
    /* Log an attempted write even if completion subsequently times out. */
    if (issued) *issued = 1;
    TxWrite(mapped,0, command);

    /* Init runs at PASSIVE_LEVEL. No unbounded spins or IRQL elevation.
     * First sample immediately, then up to ten nominal 1 ms sleeps
     * (Windows scheduling can lengthen them). On timeout do not retry
     * or submit any later command. */
    for (ULONG attempt = 0; ; ++attempt) {
        raw = *last = TxRead(mapped,0);
        if (raw == MTS_PHY_UNKNOWN)
            return MtsPhyBusError;
        if (raw & MTS_SMI_DONE)
            break;
        if (attempt == 10)
            return MtsPhyTimeout;
        TxWait1ms();
    }
    if (raw & MTS_SMI_BUSY)
        return MtsPhyBadCompletion;
    /* The native Clause 45 read uses a second completed data sample. */
    if (command == 0x00001ee0UL) {
        raw = *last = TxRead(mapped,0);
        if (raw == MTS_PHY_UNKNOWN || !(raw & MTS_SMI_DONE) ||
            (raw & MTS_SMI_BUSY))
            return MtsPhyRereadFailed;
    }
    *value = raw >> 16;
    return MtsPhyOk;
}

/* Cold boot may reintroduce the MT7531 shutdown-residue bit. Reuse the
 * already hardware-qualified M0/M1 MDIO sequence, only when link is down
 * and the exact inherited idle state and identity have been checked. */
static ULONG RxRestoreCarrier(PUCHAR mapped, ULONG info[7])
{
    ULONG id2=~0U,id3=~0U,page=~0U,bmcr=~0U,before=~0U,after=~0U;
    ULONG reason=MtsPhyUnsafeBaseline, scratch, raw=0, issued=0, bmsr=0;
    if (TxRead(mapped,4)!=0xb18U || !TxInheritedIdle(mapped,0x1018U)) goto done;
#define RX_PHY_READ(cmd,dst) do { reason=RxMdioPhase(mapped,(cmd),&(dst),&raw,0,NULL); if(reason) goto done; } while(0)
    RX_PHY_READ(0x4200UL,id2);
    RX_PHY_READ(0x4300UL,id3);
    if (id2!=0x03a2U || id3!=0x9441U) { reason=MtsPhyUnknownId; goto done; }
    RX_PHY_READ(0x5f00UL,page);
    RX_PHY_READ(0x4000UL,bmcr);
    if(page || bmcr!=0x1040U) { reason=MtsPhyUnexpectedPageOrControl; goto done; }
    RX_PHY_READ(0x01471e20UL,scratch);
    RX_PHY_READ(0x00001ee0UL,before);
    RX_PHY_READ(0x4100UL,bmsr);
    RX_PHY_READ(0x4100UL,bmsr);
    if(!bmsr || bmsr>=0xffffU) { reason=MtsPhyInvalidStatus; goto done; }
    if (before!=0 && before!=0x10U) { reason=MtsPhyUnexpectedMmd; goto done; }
    if (before==0x10U) {
        RX_PHY_READ(0x01471e20UL,scratch);
        if(!TxInheritedIdle(mapped,0x1018U)) { reason=MtsPhyUnsafeBaseline; goto done; }
        reason=RxMdioPhase(mapped,0x00001e60UL,&scratch,&raw,1,&issued);
        if(reason) goto done;
    }
    RX_PHY_READ(0x01471e20UL,scratch);
    RX_PHY_READ(0x00001ee0UL,after);
    if(after) { reason=MtsPhyRestoreMismatch; goto done; }
    // Up to 1000 nominal 1 ms sleeps, bounded like M1's carrier wait.
    for(ULONG i=0;i<1000 && !(TxRead(mapped,4)&1U);++i) {
        if (TxRead(mapped,4)==~0U || !TxInheritedIdle(mapped,0x1018U)) {
            reason=MtsPhyUnsafeBaseline; goto done;
        }
        TxWait1ms();
    }
    RX_PHY_READ(0x4100UL,bmsr);
    RX_PHY_READ(0x4100UL,bmsr);
    if(!bmsr || bmsr>=0xffffU || TxRead(mapped,4)!=0xb19U ||
        !TxInheritedIdle(mapped,0x1018U)) reason=MtsPhyInvalidStatus;
#undef RX_PHY_READ
done:
    info[0]=reason;info[1]=id2;info[2]=id3;info[3]=page;info[4]=bmcr;info[5]=before;info[6]=after;
    return reason;
}

static int RxPlan(PVOID raw, ULONGLONG bus, RX_LAYOUT *l)
{
    ULONGLONG aligned, offset;
    if (!raw || !bus || bus > 0xffffffffULL-(RX_RAW_BYTES-1U)) return 0;
    if (bus<=RX_INHERITED+TX_RING_BYTES-1U &&
        bus+RX_RAW_BYTES-1U>=TX_INHERITED) return 0;
    aligned=(bus+TX_RING_BYTES-1U)&~(ULONGLONG)(TX_RING_BYTES-1U);
    offset=aligned-bus;
    if (offset+TX_RING_BYTES+RX_POOL_BYTES>RX_RAW_BYTES ||
        (((ULONG_PTR)raw+(ULONG_PTR)offset)&3U)) return 0;
    l->Ring=(volatile TX_DESC *)((UCHAR *)raw+(ULONG_PTR)offset);
    l->Pool=(UCHAR *)l->Ring+TX_RING_BYTES;
    l->RingBus=(ULONG)aligned;
    l->PoolBus=(ULONG)aligned+TX_RING_BYTES;
    return 1;
}

static void RxPrepare(RX_LAYOUT *l)
{
    RtlZeroMemory((PVOID)l->Ring,TX_RING_BYTES);
    RtlFillMemory(l->Pool,RX_POOL_BYTES,0xa5);
    for (ULONG i=0;i<TX_SLOTS;++i) {
        volatile TX_DESC *d=&l->Ring[i];
        d->Word[1]=l->PoolBus+i*RX_BUFFER_BYTES;
        d->Word[0]=TX_COWN|RX_BUFFER_BYTES|(i==TX_SLOTS-1U?TX_EOR:0);
    }
    KeMemoryBarrier();
}

/* Count actual hardware completions only. Memory selected by the trusted
 * CPU slot index, never by a descriptor-provided address. No recycling or
 * rearming in this experiment. */
static ULONG RxObserve(RX_LAYOUT *l, RX_OBS *o)
{
    static const UCHAR marker[]="PS4-MTS-RX-01";
    while (o->Seen<TX_SLOTS) {
        ULONG slot=o->Seen;
        volatile TX_DESC *d=&l->Ring[slot];
        ULONG word=d->Word[0];
        if (!(word&TX_COWN)) break;
        KeMemoryBarrier();
        if (d->Word[1]!=l->PoolBus+slot*RX_BUFFER_BYTES) return 6;
        ++o->Seen;
        ULONG n=word&0x7ffU;
        if ((word&0x30000000U)!=0x30000000U || (word&RX_BAD_FLAGS) ||
            n<14 || n>1514) { ++o->Dropped; continue; }
        ++o->Good;
        const UCHAR *p=l->Pool+slot*RX_BUFFER_BYTES;
        if (n<14+sizeof(marker)-1U || p[12]!=0x88 || p[13]!=0xb6 ||
            (p[6]&1U) || !(p[6]|p[7]|p[8]|p[9]|p[10]|p[11])) continue;
        ULONG match=1;
        for (ULONG j=0;j<6;++j) if(p[j]!=0xff) match=0;
        for (ULONG j=0;j<sizeof(marker)-1U;++j)
            if(p[14+j]!=marker[j]) match=0;
        if (match) {
            o->Matched=1; o->MatchSlot=slot; o->MatchLength=n; o->MatchWord0=word;
            return 0;
        }
    }
    return o->Seen==TX_SLOTS ? 8U : 9U;
}

static int RxLiveLayout(PUCHAR mapped, RX_LAYOUT *l, ULONG tx)
{
    return TxRead(mapped,0x54)==TX_MASK && TxRead(mapped,0x48)==l->RingBus &&
        TxRead(mapped,0x44)==TX_INHERITED && TxRead(mapped,0x3c)==tx &&
        TxRead(mapped,0x34)==0;
}

static ULONG RxRunOne(PUCHAR mapped, RX_LAYOUT *l, ULONG *published, RX_OBS *o)
{
    if (*published || !TxInheritedIdle(mapped,0x1018U)) return 1;
    ULONG tx=TxRead(mapped,0x3c);
    TxWrite(mapped,0x54,TX_MASK);
    if (!TxInheritedIdle(mapped,TX_MASK)) return 2;
    *published=1;
    KeMemoryBarrier();
    TxWrite(mapped,0x48,l->RingBus);
    if (!RxLiveLayout(mapped,l,tx) || TxRead(mapped,0x38)!=0) return 3;
    TxWrite(mapped,0x40,l->RingBus);
    if (!RxLiveLayout(mapped,l,tx) || TxRead(mapped,0x40)!=l->RingBus ||
        TxRead(mapped,0x38)!=0) return 3;
    /* Ring is stopped and all descriptors CPU-owned. Publish ownership
     * in the validated generation before enabling RX, which Linux MTS2
     * programs with the START bit and resumes using bit 2. */
    for (ULONG i=0;i<TX_SLOTS;++i) {
        KeMemoryBarrier();
        l->Ring[i].Word[0]&=~TX_COWN;
    }
    KeMemoryBarrier();
    TxWrite(mapped,0x38,1);
    ULONG ctl=TxRead(mapped,0x38);
    if ((ctl&~8U)||!RxLiveLayout(mapped,l,tx)) return 4;
    TxWrite(mapped,0x38,4);
    // Bounded 1000 polls: no indefinite waits, no NDIS indication and no
    // descriptor recycling. Ring full terminates the test.
    for (ULONG i=0;i<1000;++i) {
        if (!RxLiveLayout(mapped,l,tx) || TxRead(mapped,0x38)==0xffffffffU)
            return 5;
        ULONG result=RxObserve(l,o);
        if (result!=9) return result;
        TxWait1ms();
    }
    return 7;
}

static ULONG RxStopOne(PUCHAR mapped)
{
    ULONG ctl=TxRead(mapped,0x38);
    if (ctl==0xffffffffU || TxRead(mapped,0x54)==0xffffffffU) return 1;
    TxWrite(mapped,0x54,TX_MASK);
    if (TxRead(mapped,0x54)!=TX_MASK) return 2;
    TxWrite(mapped,0x38,2);
    for (ULONG i=0;i<500;++i) {
        ctl=TxRead(mapped,0x38);
        if (ctl==0xffffffffU) return 3;
        if (!ctl) {
            ULONG tx=TxRead(mapped,0x34);
            if (tx==0xffffffffU) return 4;
            if (tx) {
                TxWrite(mapped,0x34,2);
                for (ULONG j=0;j<500;++j) {
                    tx=TxRead(mapped,0x34);
                    if (tx==0xffffffffU) return 4;
                    if (!tx) break;
                    TxWait1ms();
                }
            }
            return TxRead(mapped,0x34)==0 && TxRead(mapped,0x38)==0 &&
                TxRead(mapped,0x54)==TX_MASK ? 0U : 4U;
        }
        TxWait1ms();
    }
    return 5;
}

static ULONG RxCheckGuards(RX_LAYOUT *l, ULONG *addresses, ULONG *ringPadding, ULONG *cpuOwned)
{
    *addresses=0; *ringPadding=1; *cpuOwned=0;
    for (ULONG i=0;i<TX_SLOTS;++i) {
        volatile TX_DESC *d=&l->Ring[i];
        if (d->Word[1]==l->PoolBus+i*RX_BUFFER_BYTES) ++*addresses;
        if (d->Word[0]&TX_COWN) ++*cpuOwned;
    }
    for (ULONG i=TX_SLOTS*16U;i<TX_RING_BYTES;++i)
        if (((volatile UCHAR *)l->Ring)[i]) *ringPadding=0;
    return *addresses==TX_SLOTS && *ringPadding ? 0U : 1U;
}
/* End portable RX probe core. */

static NTSTATUS TxSelectBar(TX_EXTENSION *e, PIO_STACK_LOCATION sp, ULONG *cfg,
                            PHYSICAL_ADDRESS *pa)
{
    ULONG bus=~0U, addr=~0U, length=0, found=0;
    PCM_RESOURCE_LIST raw=sp->Parameters.StartDevice.AllocatedResources;
    PCM_RESOURCE_LIST translated=sp->Parameters.StartDevice.AllocatedResourcesTranslated;
    if (!NT_SUCCESS(TxReadConfig(e,cfg,0x90)) || cfg[0]!=TX_ID ||
        (cfg[1]&0x00100002U)!=0x00100002U || cfg[2]!=0x08800100U ||
        cfg[4]!=0xc2000004U || cfg[5] || (cfg[0x80/4]&0xffU)!=0x10U)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    if (!NT_SUCCESS(IoGetDeviceProperty(e->Pdo,DevicePropertyBusNumber,
                    sizeof(bus),&bus,&length)) || length!=sizeof(bus) || bus ||
        !NT_SUCCESS(IoGetDeviceProperty(e->Pdo,DevicePropertyAddress,
                    sizeof(addr),&addr,&length)) || length!=sizeof(addr) || addr!=0x00140001U)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    if (!raw || !translated || raw->Count!=1 || translated->Count!=1)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    PCM_PARTIAL_RESOURCE_LIST r=&raw->List[0].PartialResourceList;
    PCM_PARTIAL_RESOURCE_LIST t=&translated->List[0].PartialResourceList;
    if (r->Count!=t->Count) return STATUS_DEVICE_CONFIGURATION_ERROR;
    for (ULONG i=0;i<r->Count;++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR a=&r->PartialDescriptors[i], b=&t->PartialDescriptors[i];
        if (a->Type!=CmResourceTypeMemory || a->u.Memory.Start.QuadPart!=0xc2000000LL ||
            a->u.Memory.Length!=0x1000) continue;
        if (b->Type!=CmResourceTypeMemory || b->u.Memory.Length!=0x1000 ||
            b->u.Memory.Start.QuadPart<=0 || (b->u.Memory.Start.QuadPart&0xfffLL))
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        *pa=b->u.Memory.Start;
        ++found;
    }
    return found==1 ? STATUS_SUCCESS : STATUS_DEVICE_CONFIGURATION_ERROR;
}

static void TxQuietAfter(TX_EXTENSION *e, PUCHAR mapped, ULONG *pending, ULONG *stable)
{
    ULONG cfg[0x90/4], tx=TxRead(mapped,0x3c), rx=TxRead(mapped,0x40);
    ULONG txBase=TxRead(mapped,0x44), rxBase=TxRead(mapped,0x48);
    *pending=0; *stable=0;
    for (ULONG i=0;i<8;++i) {
        if (!NT_SUCCESS(TxReadConfig(e,cfg,sizeof(cfg))) || cfg[0]!=TX_ID ||
            (cfg[0x80/4]&0xffU)!=0x10U || cfg[0x88/4]==~0U) {
            *pending=~0U; return;
        }
        if (cfg[0x88/4]&0x00200000U) ++*pending;
        if (TxRead(mapped,0x34)==0 && TxRead(mapped,0x38)==0 &&
            TxRead(mapped,0x54)==TX_MASK && TxRead(mapped,0x3c)==tx &&
            TxRead(mapped,0x40)==rx && TxRead(mapped,0x44)==txBase &&
            TxRead(mapped,0x48)==rxBase) ++*stable;
        if (i!=7) TxWait1ms();
    }
}

/* Separate allocation for RX; the global boot claim is shared with TX.
 * Retain after publication exactly as the proven TX experiment. */
static TX_MEMORY RxHeld;
static void RxProbe(PDEVICE_OBJECT fdo, PIO_STACK_LOCATION sp, NTSTATUS armStatus)
{
    TX_EXTENSION *e=fdo->DeviceExtension;
    NTSTATUS status=STATUS_UNSUCCESSFUL, gate=STATUS_NOT_SUPPORTED;
    ULONG cfg[0x90/4]={0}, state=1, link=0, hi, lo, maps=0, pub=0;
    ULONG claimed=0, stop=~0U, pending=~0U, stable=0, addresses=0, padding=0, owned=0, guard=~0U, rawGuard=0;
    ULONG info[7];
    PHYSICAL_ADDRESS pa={0};
    PUCHAR mapped=NULL;
    RX_LAYOUT l={0};
    RX_OBS o={0};
    DEVICE_DESCRIPTION desc={0};
    if (InterlockedCompareExchange(&TxPublished,1,0)!=0) goto out;
    claimed=1;
    state=2;
    status=TxSelectBar(e,sp,cfg,&pa);
    if (!NT_SUCCESS(status)) goto out;
    gate=TxQueryGate();
    state=3;
    if (!NT_SUCCESS(gate)) goto out;
    mapped=MmMapIoSpaceEx(pa,0x1000,PAGE_READWRITE|PAGE_NOCACHE);
    state=4;
    if (!mapped) { status=STATUS_INSUFFICIENT_RESOURCES; goto out; }
    link=TxRead(mapped,4);
    hi=TxRead(mapped,0x14); lo=TxRead(mapped,0x18);
    state=5;
    if ((link&~1U)!=0x00000b18U ||
        TxRead(mapped,8)!=0x0f597c00U || TxRead(mapped,0x10)!=0x85U ||
        TxRead(mapped,0x7c)!=0x017d7840U || hi==~0U || lo==~0U ||
        ((hi>>8)&1U) || !((hi&0xffffU)|lo) ||
        !TxInheritedIdle(mapped,0x1018U)) goto out;
    if (link==0xb18U) {
        if ((cfg[1]&0xffffU)!=0x0546U) goto out;
        ULONG phy=RxRestoreCarrier(mapped,info);
        TxLog(fdo,43,phy?STATUS_IO_DEVICE_ERROR:STATUS_SUCCESS,info,7);
        if (phy) goto out;
        link=TxRead(mapped,4);
    }
    if (link!=0xb19U) goto out;

    state=6;
    desc.Version=DEVICE_DESCRIPTION_VERSION;
    desc.Master=TRUE;
    desc.ScatterGather=TRUE;
    desc.Dma32BitAddresses=TRUE;
    desc.InterfaceType=PCIBus;
    desc.BusNumber=0;
    desc.MaximumLength=RX_RAW_BYTES;
    RxHeld.Adapter=IoGetDmaAdapter(e->Pdo,&desc,&maps);
    if (!RxHeld.Adapter || !RxHeld.Adapter->DmaOperations ||
        !RxHeld.Adapter->DmaOperations->AllocateCommonBuffer ||
        !RxHeld.Adapter->DmaOperations->FreeCommonBuffer ||
        !RxHeld.Adapter->DmaOperations->PutDmaAdapter) goto out;
    state=7;
    RxHeld.Raw=RxHeld.Adapter->DmaOperations->AllocateCommonBuffer(
        RxHeld.Adapter,RX_RAW_BYTES,&RxHeld.Logical,TRUE);
    if (!RxPlan(RxHeld.Raw,(ULONGLONG)RxHeld.Logical.QuadPart,&l)) goto out;
    RtlFillMemory(RxHeld.Raw,RX_RAW_BYTES,0xa5);
    RxPrepare(&l);
    if(RxCheckGuards(&l,&addresses,&padding,&owned) || owned!=TX_SLOTS) goto out;
    state=8;
    if (!NT_SUCCESS(TxReadConfig(e,cfg,sizeof(cfg))) || cfg[0]!=TX_ID ||
        (cfg[1]&6U)!=6U || cfg[4]!=0xc2000004U || cfg[5] ||
        cfg[0x88/4]==~0U || (cfg[0x88/4]&0x00200000U)) goto out;
    gate=TxQueryGate();
    if (!NT_SUCCESS(gate) || !TxInheritedIdle(mapped,0x1018U)) goto out;
    ObReferenceObject(e->Pdo); RxHeld.PdoReference=e->Pdo;
    info[0]=0; info[1]=l.RingBus; info[2]=l.PoolBus; info[3]=RX_RAW_BYTES;
    info[4]=cfg[1]; info[5]=link; info[6]=(ULONG)gate;
    TxLog(fdo,38,STATUS_SUCCESS,info,7);
    state=9;
    ULONG result=RxRunOne(mapped,&l,&pub,&o);
    /* Stop immediately after the probe returns, including any timeout or
     * invalid descriptor. Guard reads are observations only. */
    if (pub) stop=RxStopOne(mapped);
    info[0]=result; info[1]=pub; info[2]=o.Seen; info[3]=o.Good;
    info[4]=o.Dropped; info[5]=o.Matched; info[6]=o.MatchLength;
    TxLog(fdo,39,result?STATUS_IO_DEVICE_ERROR:STATUS_SUCCESS,info,7);
    if (pub) {
        if (!stop) TxQuietAfter(e,mapped,&pending,&stable);
        info[0]=stop; info[1]=TxRead(mapped,0x34); info[2]=TxRead(mapped,0x38);
        info[3]=pending; info[4]=stable; info[5]=TxRead(mapped,0x54); info[6]=1;
        TxLog(fdo,40,(!stop && !pending && stable==8)?STATUS_SUCCESS:STATUS_IO_DEVICE_ERROR,info,7);
        KeMemoryBarrier();
        guard=RxCheckGuards(&l,&addresses,&padding,&owned);
        UCHAR *raw=RxHeld.Raw;
        ULONG offset=(ULONG)((UCHAR *)l.Ring-raw);
        rawGuard=1;
        for(ULONG i=0;i<offset;++i) if(raw[i]!=0xa5) rawGuard=0;
        for(ULONG i=offset+TX_RING_BYTES+RX_POOL_BYTES;i<RX_RAW_BYTES;++i)
            if(raw[i]!=0xa5) rawGuard=0;
        info[0]=guard; info[1]=addresses; info[2]=padding; info[3]=owned;
        info[4]=rawGuard; info[5]=o.MatchWord0; info[6]=1;
        TxLog(fdo,41,(!guard && rawGuard)?STATUS_SUCCESS:STATUS_IO_DEVICE_ERROR,info,7);
        // No reuse, restart, address restoration or freeing after publication.
    }
out:
    info[0]=(ULONG)armStatus; info[1]=1; info[2]=state;
    info[3]=(ULONG)status; info[4]=(ULONG)gate; info[5]=cfg[1]; info[6]=link;
    TxLog(fdo,42,STATUS_SUCCESS,info,7);
    if (mapped) MmUnmapIoSpace(mapped,0x1000);
    if (claimed && !pub) {
        if (RxHeld.Raw && RxHeld.Adapter->DmaOperations->FreeCommonBuffer)
            RxHeld.Adapter->DmaOperations->FreeCommonBuffer(RxHeld.Adapter,RX_RAW_BYTES,RxHeld.Logical,RxHeld.Raw,TRUE);
        if (RxHeld.PdoReference) ObDereferenceObject(RxHeld.PdoReference);
        if (RxHeld.Adapter && RxHeld.Adapter->DmaOperations && RxHeld.Adapter->DmaOperations->PutDmaAdapter)
            RxHeld.Adapter->DmaOperations->PutDmaAdapter(RxHeld.Adapter);
        RtlZeroMemory(&RxHeld,sizeof(RxHeld));
        InterlockedExchange(&TxPublished,0);
    }
}


#include "live_owner.h"

static void TxProbe(PDEVICE_OBJECT fdo, PIO_STACK_LOCATION sp)
{
    TX_EXTENSION *e=fdo->DeviceExtension;
    ULONG mode=0;
    NTSTATUS armStatus=TxConsumeArm(&mode), status=STATUS_UNSUCCESSFUL, gate=STATUS_NOT_SUPPORTED;
    ULONG cfg[0x90/4]={0}, state=0, link=0, hi, lo, maps=0, pub=0, polls=0;
    ULONG wasClaimed=0, stop=~0U, pending=~0U, stable=0, idle=0, frame=0, guard=~0U, rawGuard=0;
    ULONG info[7];
    PHYSICAL_ADDRESS pa={0};
    PUCHAR mapped=NULL;
    UCHAR mac[6]={0};
    TX_LAYOUT l={0};
    DEVICE_DESCRIPTION desc={0};

    if (NT_SUCCESS(armStatus) && mode==3) { LiveProbe(fdo,sp); return; }
    if (NT_SUCCESS(armStatus) && mode==2) { RxProbe(fdo,sp,armStatus); return; }
    if (!NT_SUCCESS(armStatus) || mode!=1) goto out;
    state=1;
    if (InterlockedCompareExchange(&TxPublished,1,0)!=0) goto out;
    wasClaimed=1;
    state=2;
    status=TxSelectBar(e,sp,cfg,&pa);
    if (!NT_SUCCESS(status)) goto out;
    gate=TxQueryGate();
    state=3;
    if (!NT_SUCCESS(gate)) goto out;
    mapped=MmMapIoSpaceEx(pa,0x1000,PAGE_READWRITE|PAGE_NOCACHE);
    state=4;
    if (!mapped) { status=STATUS_INSUFFICIENT_RESOURCES; goto out; }
    link=TxRead(mapped,4);
    hi=TxRead(mapped,0x14); lo=TxRead(mapped,0x18);
    state=5;
    if ((link&~1U)!=0x00000b18U || !(link&1U) ||
        TxRead(mapped,8)!=0x0f597c00U || TxRead(mapped,0x10)!=0x85U ||
        TxRead(mapped,0x7c)!=0x017d7840U || hi==~0U || lo==~0U ||
        !TxInheritedIdle(mapped,0x1018U)) goto out;
    mac[0]=(UCHAR)(hi>>8); mac[1]=(UCHAR)hi;
    mac[2]=(UCHAR)(lo>>24); mac[3]=(UCHAR)(lo>>16); mac[4]=(UCHAR)(lo>>8); mac[5]=(UCHAR)lo;
    if ((mac[0]&1U) || !(mac[0]|mac[1]|mac[2]|mac[3]|mac[4]|mac[5])) goto out;

    state=6;
    desc.Version=DEVICE_DESCRIPTION_VERSION;
    desc.Master=TRUE;
    desc.ScatterGather=TRUE;
    desc.Dma32BitAddresses=TRUE;
    desc.InterfaceType=PCIBus;
    desc.BusNumber=0;
    desc.MaximumLength=TX_RAW_BYTES;
    TxHeld.Adapter=IoGetDmaAdapter(e->Pdo,&desc,&maps);
    if (!TxHeld.Adapter || !TxHeld.Adapter->DmaOperations ||
        !TxHeld.Adapter->DmaOperations->AllocateCommonBuffer ||
        !TxHeld.Adapter->DmaOperations->FreeCommonBuffer ||
        !TxHeld.Adapter->DmaOperations->PutDmaAdapter) goto out;
    state=7;
    TxHeld.Raw=TxHeld.Adapter->DmaOperations->AllocateCommonBuffer(
        TxHeld.Adapter,TX_RAW_BYTES,&TxHeld.Logical,TRUE);
    if (!TxPlan(TxHeld.Raw,(ULONGLONG)TxHeld.Logical.QuadPart,&l)) goto out;
    RtlFillMemory(TxHeld.Raw,TX_RAW_BYTES,0xa5);
    TxPrepare(&l,mac);
    if(TxCheckGuards(&l,mac,&idle,&frame)) goto out;
    state=8;
    /* Recheck the bus-owned BME and gate immediately before publishing.
     * Never set PCI Command ourselves. No new lease is implied by a read. */
    if (!NT_SUCCESS(TxReadConfig(e,cfg,sizeof(cfg))) || cfg[0]!=TX_ID ||
        (cfg[1]&6U)!=6U || cfg[4]!=0xc2000004U || cfg[5] ||
        cfg[0x88/4]==~0U || (cfg[0x88/4]&0x00200000U)) goto out;
    gate=TxQueryGate();
    if (!NT_SUCCESS(gate) || !TxInheritedIdle(mapped,0x1018U)) goto out;
    ObReferenceObject(e->Pdo); TxHeld.PdoReference=e->Pdo;

    info[0]=0; info[1]=l.RingBus; info[2]=l.FrameBus; info[3]=TX_RAW_BYTES;
    info[4]=cfg[1]; info[5]=link; info[6]=(ULONG)gate;
    TxLog(fdo,37,STATUS_SUCCESS,info,7);
    state=9;
    ULONG result=TxRunOne(mapped,&l,&pub,&polls);
    info[0]=result; info[1]=pub; info[2]=result==0; info[3]=polls;
    info[4]=TxRead(mapped,0x3c); info[5]=l.Ring[0].Word[0]; info[6]=l.Ring[0].Word[2];
    TxLog(fdo,34,result?STATUS_IO_DEVICE_ERROR:STATUS_SUCCESS,info,7);
    if (pub) {
        stop=TxStopOne(mapped);
        if (!stop) TxQuietAfter(e,mapped,&pending,&stable);
        info[0]=stop; info[1]=TxRead(mapped,0x34); info[2]=TxRead(mapped,0x38);
        info[3]=pending; info[4]=stable; info[5]=TxRead(mapped,0x54); info[6]=1;
        TxLog(fdo,35,(!stop && !pending && stable==8)?STATUS_SUCCESS:STATUS_IO_DEVICE_ERROR,info,7);

        KeMemoryBarrier();
        guard=TxCheckGuards(&l,mac,&idle,&frame);
        UCHAR *raw=TxHeld.Raw;
        ULONG offset=(ULONG)((UCHAR *)l.Ring-raw);
        rawGuard=1;
        for(ULONG i=0;i<offset;++i) if(raw[i]!=0xa5) rawGuard=0;
        for(ULONG i=offset+TX_RING_BYTES+0x1000U;i<TX_RAW_BYTES;++i)
            if(raw[i]!=0xa5) rawGuard=0;
        info[0]=guard; info[1]=l.Ring[0].Word[1]; info[2]=l.Ring[0].Word[3];
        info[3]=idle; info[4]=frame; info[5]=rawGuard; info[6]=1;
        TxLog(fdo,36,(!guard && rawGuard)?STATUS_SUCCESS:STATUS_IO_DEVICE_ERROR,info,7);
        /* Deliberately retain TxHeld even after verified stop. No restore
         * to firmware addresses, no interrupt unmask, no second attempt. */
    }
out:
    info[0]=(ULONG)armStatus; info[1]=(mode==1); info[2]=state;
    info[3]=(ULONG)status; info[4]=(ULONG)gate; info[5]=cfg[1]; info[6]=link;
    TxLog(fdo,33,STATUS_SUCCESS,info,7);
    if (mapped) MmUnmapIoSpace(mapped,0x1000);
    if (wasClaimed && !pub) {
        if (TxHeld.Raw && TxHeld.Adapter->DmaOperations->FreeCommonBuffer)
            TxHeld.Adapter->DmaOperations->FreeCommonBuffer(TxHeld.Adapter,TX_RAW_BYTES,TxHeld.Logical,TxHeld.Raw,TRUE);
        if (TxHeld.PdoReference) ObDereferenceObject(TxHeld.PdoReference);
        if (TxHeld.Adapter && TxHeld.Adapter->DmaOperations && TxHeld.Adapter->DmaOperations->PutDmaAdapter)
            TxHeld.Adapter->DmaOperations->PutDmaAdapter(TxHeld.Adapter);
        RtlZeroMemory(&TxHeld,sizeof(TxHeld));
        InterlockedExchange(&TxPublished,0);
    }
}

static NTSTATUS TxComplete(PIRP irp, NTSTATUS status)
{
    irp->IoStatus.Status = status;
    irp->IoStatus.Information = 0;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return status;
}

static NTSTATUS TxReleaseCompletion(PDEVICE_OBJECT device, PIRP irp, PVOID context)
{
    TX_EXTENSION *e = context;
    UNREFERENCED_PARAMETER(device);
    if (irp->PendingReturned)
        IoMarkIrpPending(irp);
    IoReleaseRemoveLock(&e->RemoveLock, irp);
    return STATUS_CONTINUE_COMPLETION;
}

static NTSTATUS TxForwardLocked(TX_EXTENSION *e, PIRP irp, BOOLEAN power)
{
    IoCopyCurrentIrpStackLocationToNext(irp);
    IoSetCompletionRoutine(irp, TxReleaseCompletion, e, TRUE, TRUE, TRUE);
    return power ? PoCallDriver(e->Lower, irp) : IoCallDriver(e->Lower, irp);
}


static NTSTATUS TxDispatch(PDEVICE_OBJECT fdo, PIRP irp)
{
    TX_EXTENSION *e=fdo->DeviceExtension;
    PIO_STACK_LOCATION sp=IoGetCurrentIrpStackLocation(irp);
    NTSTATUS status=IoAcquireRemoveLock(&e->RemoveLock,irp);
    if (!NT_SUCCESS(status)) return TxComplete(irp,status);
    if (sp->MajorFunction==IRP_MJ_PNP) {
        switch (sp->MinorFunction) {
        case IRP_MN_START_DEVICE:
            if (!IoForwardIrpSynchronously(e->Lower,irp)) status=STATUS_INSUFFICIENT_RESOURCES;
            else {
                status=irp->IoStatus.Status;
                if (NT_SUCCESS(status)) TxProbe(fdo,sp);
            }
            IoReleaseRemoveLock(&e->RemoveLock,irp);
            return TxComplete(irp,status);
        case IRP_MN_QUERY_STOP_DEVICE:
        case IRP_MN_QUERY_REMOVE_DEVICE:
            /* Prevent ordinary restart/uninstall after publication.
             * Does not prevent surprise removal or forced teardown. */
            if (InterlockedCompareExchange(&TxPublished,0,0)) {
                IoReleaseRemoveLock(&e->RemoveLock,irp);
                return TxComplete(irp,STATUS_DEVICE_BUSY);
            }
            irp->IoStatus.Status=STATUS_SUCCESS;
            break;
        case IRP_MN_REMOVE_DEVICE:
            LiveRemove(fdo);
            RtlFreeUnicodeString(&e->LiveLink);
            irp->IoStatus.Status=STATUS_SUCCESS;
            IoSkipCurrentIrpStackLocation(irp);
            status=IoCallDriver(e->Lower,irp);
            IoReleaseRemoveLockAndWait(&e->RemoveLock,irp);
            IoDetachDevice(e->Lower);
            IoDeleteDevice(fdo);
            return status;
        case IRP_MN_STOP_DEVICE:
            LiveInvalidate(fdo,7,TRUE);
            irp->IoStatus.Status=STATUS_SUCCESS;
            break;
        case IRP_MN_SURPRISE_REMOVAL:
            LiveInvalidate(fdo,8,FALSE);
            irp->IoStatus.Status=STATUS_SUCCESS;
            break;
        case IRP_MN_CANCEL_STOP_DEVICE:
        case IRP_MN_CANCEL_REMOVE_DEVICE:
            irp->IoStatus.Status=STATUS_SUCCESS;
            break;
        default: break;
        }
        return TxForwardLocked(e,irp,FALSE);
    }
    if (sp->MajorFunction==IRP_MJ_POWER) {
        if(sp->MinorFunction==IRP_MN_SET_POWER &&
           ((sp->Parameters.Power.Type==DevicePowerState && sp->Parameters.Power.State.DeviceState!=PowerDeviceD0)||
            (sp->Parameters.Power.Type==SystemPowerState && sp->Parameters.Power.State.SystemState!=PowerSystemWorking)))
            LiveInvalidate(fdo,10,TRUE);
        return TxForwardLocked(e,irp,TRUE);
    }
    if (sp->MajorFunction==IRP_MJ_SHUTDOWN) {
        LiveInvalidate(fdo,11,TRUE);
        status=STATUS_SUCCESS;
    } else if(sp->MajorFunction==IRP_MJ_CREATE) {
        KIRQL old;
        KeAcquireSpinLock(&e->LiveLock,&old);
        status=irp->RequestorMode==KernelMode && e->Live && e->Live->Active ?
            STATUS_SUCCESS:STATUS_ACCESS_DENIED;
        KeReleaseSpinLock(&e->LiveLock,old);
    } else if(sp->MajorFunction==IRP_MJ_CLOSE||sp->MajorFunction==IRP_MJ_CLEANUP) status=STATUS_SUCCESS;
    else if(sp->MajorFunction==IRP_MJ_INTERNAL_DEVICE_CONTROL) {
        ULONG_PTR bytes=0;
        status=LiveRequest(fdo,irp,sp,&bytes);
        irp->IoStatus.Status=status; irp->IoStatus.Information=bytes;
        IoReleaseRemoveLock(&e->RemoveLock,irp);
        IoCompleteRequest(irp,IO_NO_INCREMENT);
        return status;
    } else if(sp->MajorFunction!=IRP_MJ_SYSTEM_CONTROL) status=STATUS_INVALID_DEVICE_REQUEST;
    if (sp->MajorFunction==IRP_MJ_SYSTEM_CONTROL) return TxForwardLocked(e,irp,FALSE);
    IoReleaseRemoveLock(&e->RemoveLock,irp);
    return TxComplete(irp,status);
}

static NTSTATUS TxAddDevice(PDRIVER_OBJECT driver,PDEVICE_OBJECT pdo)
{
    PDEVICE_OBJECT fdo;
    NTSTATUS status=IoCreateDevice(driver,sizeof(TX_EXTENSION),NULL,FILE_DEVICE_UNKNOWN,
                                  FILE_DEVICE_SECURE_OPEN,FALSE,&fdo);
    if (!NT_SUCCESS(status)) return status;
    TX_EXTENSION *e=fdo->DeviceExtension;
    RtlZeroMemory(e,sizeof(*e));
    e->Pdo=pdo;
    IoInitializeRemoveLock(&e->RemoveLock,TX_TAG,0,0);
    status=IoAttachDeviceToDeviceStackSafe(fdo,pdo,&e->Lower);
    if (!NT_SUCCESS(status)) { IoDeleteDevice(fdo); return status; }
    KeInitializeSpinLock(&e->LiveLock);
    status=IoRegisterDeviceInterface(pdo,&MtsNetInterfaceGuid,NULL,&e->LiveLink);
    if (!NT_SUCCESS(status)) { IoDetachDevice(e->Lower); IoDeleteDevice(fdo); return status; }
    fdo->Flags|=e->Lower->Flags&(DO_BUFFERED_IO|DO_DIRECT_IO|DO_POWER_PAGABLE);
    fdo->Flags&=~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

static VOID TxUnload(PDRIVER_OBJECT driver)
{
    UNREFERENCED_PARAMETER(driver);
    /* No callbacks/IRQs/timers retained. If forced removal followed
     * publication, intentionally never free the hardware-visible memory. */
}

DRIVER_INITIALIZE DriverEntry;
NTSTATUS DriverEntry(PDRIVER_OBJECT driver,PUNICODE_STRING registryPath)
{
    UNREFERENCED_PARAMETER(registryPath);
    for(ULONG i=0;i<=IRP_MJ_MAXIMUM_FUNCTION;++i) driver->MajorFunction[i]=TxDispatch;
    driver->DriverExtension->AddDevice=TxAddDevice;
    driver->DriverUnload=TxUnload;
    return STATUS_SUCCESS;
}


