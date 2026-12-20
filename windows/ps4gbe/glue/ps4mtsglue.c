/* SPDX-License-Identifier: GPL-2.0-only
 * Read-only Baikal PCIe glue observation driver.
 *
 * Hardware fact: Linux MTS2 (meerzulee/linux-psx, 6.18-baikal-mts2)
 * reads the Ethernet route/gate at BAR2 + 0x110450 of 104d:90db.
 * CUH-2002B Windows capture 2026-12-20 confirmed its assigned 2 MiB
 * window at 0xc8800000. No arbitrary register access, no DMA and no
 * PCI/PHY/MMIO writes. M3b exposes one fixed kernel-only gate snapshot.
 */
#include <ntddk.h>
#include "../mts_glue_interface.h"
/* IO_ERR_DRIVER_ERROR is a standard IoLogMsg event identifier, normally
 * supplied by ntiologc.h. Some WDK NuGet layouts omit that header. */
#ifndef IO_ERR_DRIVER_ERROR
#define IO_ERR_DRIVER_ERROR ((NTSTATUS)0xC0040004L)
#endif

#ifndef PCI_WHICHSPACE_CONFIG
#define PCI_WHICHSPACE_CONFIG 0
#endif

#define GLUE_MARKER 0x4d545330UL
#define GLUE_TAG 'GlTM'
#define GLUE_ID 0x90db104dUL
#define GLUE_BAR_BASE 0xc8800000ULL
#define GLUE_BAR_LENGTH 0x200000UL
#define GLUE_GATE_OFFSET 0x110450UL

typedef struct _GLUE_EXTENSION {
    PDEVICE_OBJECT Pdo;
    PDEVICE_OBJECT Lower;
    IO_REMOVE_LOCK RemoveLock;
    KSPIN_LOCK GateLock;
    UNICODE_STRING InterfaceName;
    volatile ULONG *Gate;
    ULONG Generation;
    BOOLEAN GateAvailable;
    BOOLEAN InterfaceEnabled;
} GLUE_EXTENSION;

/* Pure validation: match BAR2 to one RAW resource, then use the
 * corresponding translated resource, not a hardcoded physical address. */
static NTSTATUS GlueDecodeBar(ULONG low, ULONG high, ULONGLONG *base)
{
    ULONG type = low & 6U;
    *base = 0;
    if ((low & 1U) || (type != 0 && type != 4U))
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    *base = (low & ~0xfU);
    if (type == 4U)
        *base |= (ULONGLONG)high << 32;
    if (*base != GLUE_BAR_BASE)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    return STATUS_SUCCESS;
}

static NTSTATUS GlueSelectGateResource(PCM_RESOURCE_LIST raw,
    PCM_RESOURCE_LIST translated, ULONGLONG bar, PHYSICAL_ADDRESS *gate)
{
    PCM_PARTIAL_RESOURCE_LIST r, t;
    ULONG found = 0;
    ULONGLONG selected = 0;
    gate->QuadPart = 0;
    if (!raw || !translated || raw->Count != 1 || translated->Count != 1 ||
        bar != GLUE_BAR_BASE)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    r = &raw->List[0].PartialResourceList;
    t = &translated->List[0].PartialResourceList;
    if (r->Count != t->Count || r->Count > 64)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    for (ULONG i = 0; i < r->Count; ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR a = &r->PartialDescriptors[i];
        PCM_PARTIAL_RESOURCE_DESCRIPTOR b = &t->PartialDescriptors[i];
        ULONGLONG phys;
        if (a->Type != CmResourceTypeMemory ||
            (ULONGLONG)a->u.Memory.Start.QuadPart != bar ||
            a->u.Memory.Length != GLUE_BAR_LENGTH)
            continue;
        if (++found != 1 || b->Type != CmResourceTypeMemory ||
            b->u.Memory.Length != GLUE_BAR_LENGTH)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        phys = (ULONGLONG)b->u.Memory.Start.QuadPart;
        if (!phys || (phys & (PAGE_SIZE - 1U)) ||
            phys > 0x7fffffffffffffffULL - GLUE_BAR_LENGTH ||
            GLUE_GATE_OFFSET > b->u.Memory.Length - sizeof(ULONG))
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        selected = phys + GLUE_GATE_OFFSET;
    }
    if (found != 1)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    gate->QuadPart = (LONGLONG)selected;
    return STATUS_SUCCESS;
}

/* End pure validation. The only hardware read below is the fixed gate
 * DWORD after PnP has started the lower stack and provided the resource. */
static void GlueLog(PDEVICE_OBJECT fdo, ULONG stage, NTSTATUS status,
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
    p->DumpData[0] = GLUE_MARKER;
    p->DumpData[1] = stage;
    RtlCopyMemory(&p->DumpData[2], values, count * sizeof(ULONG));
    IoWriteErrorLogEntry(p);
}

static NTSTATUS GlueConfigCompletion(PDEVICE_OBJECT device, PIRP irp, PVOID context)
{
    UNREFERENCED_PARAMETER(device);
    UNREFERENCED_PARAMETER(irp);
    KeSetEvent((PKEVENT)context, IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

/* Read our own PCI config via the lower PCI stack, at PASSIVE_LEVEL. */
static NTSTATUS GlueReadConfig(GLUE_EXTENSION *e, ULONG *cfg, ULONG length)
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
    IoSetCompletionRoutine(irp, GlueConfigCompletion, &done, TRUE, TRUE, TRUE);
    status = IoCallDriver(e->Lower, irp);
    if (status == STATUS_PENDING)
        KeWaitForSingleObject(&done, Executive, KernelMode, FALSE, NULL);
    status = irp->IoStatus.Status;
    if (NT_SUCCESS(status) && irp->IoStatus.Information != length)
        status = STATUS_DEVICE_DATA_ERROR;
    IoFreeIrp(irp);
    return status;
}

static NTSTATUS GlueProbe(PDEVICE_OBJECT fdo, PIO_STACK_LOCATION sp)
{
    GLUE_EXTENSION *e = fdo->DeviceExtension;
    PCM_RESOURCE_LIST raw = sp->Parameters.StartDevice.AllocatedResources;
    PCM_RESOURCE_LIST translated = sp->Parameters.StartDevice.AllocatedResourcesTranslated;
    ULONG cfg[8] = {0};
    ULONG bus = 0xffffffffUL, addr = 0xffffffffUL, resultLength = 0;
    ULONG configInfo[7], result[7];
    ULONG reason = 0, gateValue = 0xffffffffUL;
    NTSTATUS status, busStatus, addressStatus;
    ULONGLONG bar = 0;
    PHYSICAL_ADDRESS gate;
    PVOID mapped;
    gate.QuadPart = 0;

    status = GlueReadConfig(e, cfg, sizeof(cfg));
    busStatus = IoGetDeviceProperty(e->Pdo, DevicePropertyBusNumber,
                                   sizeof(bus), &bus, &resultLength);
    addressStatus = IoGetDeviceProperty(e->Pdo, DevicePropertyAddress,
                                       sizeof(addr), &addr, &resultLength);
    configInfo[0] = (ULONG)status;
    configInfo[1] = cfg[0];
    configInfo[2] = cfg[1];
    configInfo[3] = cfg[6];   /* BAR2 low */
    configInfo[4] = cfg[7];   /* BAR3/upper if BAR2 is 64-bit */
    configInfo[5] = bus;
    configInfo[6] = addr;
    GlueLog(fdo, 10, status, configInfo, RTL_NUMBER_OF(configInfo));
    if (!NT_SUCCESS(status)) {
        reason = 1;
        goto done;
    }
    if (cfg[0] != GLUE_ID || !(cfg[1] & 2U) ||
        !NT_SUCCESS(busStatus) || !NT_SUCCESS(addressStatus) ||
        bus != 0 || addr != 0x00140004UL) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        reason = 2;
        goto done;
    }
    status = GlueDecodeBar(cfg[6], cfg[7], &bar);
    if (!NT_SUCCESS(status)) {
        reason = 3;
        goto done;
    }
    status = GlueSelectGateResource(raw, translated, bar, &gate);
    if (!NT_SUCCESS(status)) {
        reason = 4;
        goto done;
    }
    mapped = MmMapIoSpaceEx(gate, sizeof(ULONG), PAGE_READONLY | PAGE_NOCACHE);
    if (!mapped) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        reason = 5;
        goto done;
    }
    gateValue = READ_REGISTER_ULONG((volatile ULONG *)mapped);
    if (gateValue == 0xffffffffUL) {
        MmUnmapIoSpace(mapped, sizeof(ULONG));
        status = STATUS_DEVICE_DATA_ERROR;
        reason = 6;
        goto done;
    }
    KIRQL irql;
    KeAcquireSpinLock(&e->GateLock, &irql);
    e->Gate = (volatile ULONG *)mapped;
    if (++e->Generation == 0) ++e->Generation;
    e->GateAvailable = TRUE;
    KeReleaseSpinLock(&e->GateLock, irql);
    status = STATUS_SUCCESS;
done:
    result[0] = reason;
    result[1] = (ULONG)status;
    result[2] = raw && raw->Count == 1 ? raw->List[0].PartialResourceList.Count : 0;
    result[3] = translated && translated->Count == 1 ? translated->List[0].PartialResourceList.Count : 0;
    result[4] = gate.LowPart;
    result[5] = (ULONG)gate.HighPart;
    result[6] = gateValue;
    GlueLog(fdo, 11, status, result, RTL_NUMBER_OF(result));
    return status;
}

/* Revoke sampling before stop, removal or a non-D0 power transition.
 * No client receives a mapping or callable pointer. New PnP start
 * requalifies the gate after power-down; do not guess D0 readiness. */
static void GlueRevokeGate(GLUE_EXTENSION *e, BOOLEAN unmap)
{
    KIRQL irql;
    volatile ULONG *gate = NULL;
    KeAcquireSpinLock(&e->GateLock, &irql);
    e->GateAvailable = FALSE;
    if (unmap) {
        gate = e->Gate;
        e->Gate = NULL;
    }
    KeReleaseSpinLock(&e->GateLock, irql);
    if (gate) MmUnmapIoSpace((PVOID)gate, sizeof(ULONG));
}

static void GlueDisableInterface(GLUE_EXTENSION *e)
{
    if (e->InterfaceEnabled) {
        IoSetDeviceInterfaceState(&e->InterfaceName, FALSE);
        e->InterfaceEnabled = FALSE;
    }
}

static NTSTATUS GlueLiveSnapshot(GLUE_EXTENSION *e, MTS_GLUE_SNAPSHOT *out)
{
    KIRQL irql;
    NTSTATUS status = STATUS_DEVICE_NOT_READY;
    RtlZeroMemory(out, sizeof(*out));
    KeAcquireSpinLock(&e->GateLock, &irql);
    if (e->GateAvailable && e->Gate) {
        ULONG gate = READ_REGISTER_ULONG(e->Gate);
        if (gate != 0xffffffffUL) {
            out->Version = MTS_GLUE_SNAPSHOT_VERSION;
            out->VendorDevice = GLUE_ID;
            out->Bus = 0;
            out->DeviceFunction = 0x00140004U;
            out->GateValue = gate;
            out->Generation = e->Generation;
            out->Flags = MTS_GLUE_LIVE_GATE;
            status = STATUS_SUCCESS;
        } else status = STATUS_DEVICE_DATA_ERROR;
    }
    KeReleaseSpinLock(&e->GateLock, irql);
    return status;
}

static NTSTATUS GlueComplete(PIRP irp, NTSTATUS status)
{
    irp->IoStatus.Status = status;
    irp->IoStatus.Information = 0;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return status;
}

static NTSTATUS GlueReleaseCompletion(PDEVICE_OBJECT device, PIRP irp, PVOID context)
{
    GLUE_EXTENSION *e = context;
    UNREFERENCED_PARAMETER(device);
    if (irp->PendingReturned)
        IoMarkIrpPending(irp);
    IoReleaseRemoveLock(&e->RemoveLock, irp);
    return STATUS_CONTINUE_COMPLETION;
}

static NTSTATUS GlueForwardLocked(GLUE_EXTENSION *e, PIRP irp, BOOLEAN power)
{
    IoCopyCurrentIrpStackLocationToNext(irp);
    IoSetCompletionRoutine(irp, GlueReleaseCompletion, e, TRUE, TRUE, TRUE);
    return power ? PoCallDriver(e->Lower, irp) : IoCallDriver(e->Lower, irp);
}

static NTSTATUS GlueDispatch(PDEVICE_OBJECT fdo, PIRP irp)
{
    GLUE_EXTENSION *e = fdo->DeviceExtension;
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    NTSTATUS status;
    if (sp->MajorFunction == IRP_MJ_CLOSE || sp->MajorFunction == IRP_MJ_CLEANUP)
        return GlueComplete(irp, STATUS_SUCCESS);
    status = IoAcquireRemoveLock(&e->RemoveLock, irp);
    if (!NT_SUCCESS(status))
        return GlueComplete(irp, status);

    if (sp->MajorFunction == IRP_MJ_PNP) {
        switch (sp->MinorFunction) {
        case IRP_MN_START_DEVICE:
            GlueRevokeGate(e, TRUE);
            GlueDisableInterface(e);
            if (!IoForwardIrpSynchronously(e->Lower, irp))
                status = STATUS_INSUFFICIENT_RESOURCES;
            else {
                status = irp->IoStatus.Status;
                if (NT_SUCCESS(status))
                    status = GlueProbe(fdo, sp);
            }
            if (NT_SUCCESS(status)) {
                NTSTATUS interfaceStatus = STATUS_NOT_SUPPORTED;
                ULONG info[4];
                if (e->InterfaceName.Buffer)
                    interfaceStatus = IoSetDeviceInterfaceState(&e->InterfaceName, TRUE);
                e->InterfaceEnabled = NT_SUCCESS(interfaceStatus);
                if (!e->InterfaceEnabled) GlueRevokeGate(e, TRUE);
                info[0] = (ULONG)interfaceStatus;
                info[1] = e->InterfaceEnabled;
                info[2] = e->Generation;
                info[3] = (ULONG)(e->Gate != NULL);
                GlueLog(fdo, 27, interfaceStatus, info, RTL_NUMBER_OF(info));
            }
            if (!NT_SUCCESS(status)) {
                /* A gate probe failure has its own stage 11 reason.
                 * Stage 12 additionally records the returned start status. */
                ULONG startStatus = (ULONG)status;
                GlueLog(fdo, 12, status, &startStatus, 1);
            }
            IoReleaseRemoveLock(&e->RemoveLock, irp);
            return GlueComplete(irp, status);

        case IRP_MN_REMOVE_DEVICE:
            GlueRevokeGate(e, TRUE);
            GlueDisableInterface(e);
            irp->IoStatus.Status = STATUS_SUCCESS;
            IoSkipCurrentIrpStackLocation(irp);
            status = IoCallDriver(e->Lower, irp);
            IoReleaseRemoveLockAndWait(&e->RemoveLock, irp);
            IoDetachDevice(e->Lower);
            if (e->InterfaceName.Buffer) RtlFreeUnicodeString(&e->InterfaceName);
            IoDeleteDevice(fdo);
            return status;

        case IRP_MN_STOP_DEVICE:
        case IRP_MN_SURPRISE_REMOVAL:
            GlueRevokeGate(e, TRUE);
            GlueDisableInterface(e);
            irp->IoStatus.Status = STATUS_SUCCESS;
            break;
        case IRP_MN_QUERY_STOP_DEVICE:
        case IRP_MN_CANCEL_STOP_DEVICE:
        case IRP_MN_QUERY_REMOVE_DEVICE:
        case IRP_MN_CANCEL_REMOVE_DEVICE:
            irp->IoStatus.Status = STATUS_SUCCESS;
            break;
        default:
            break;
        }
        return GlueForwardLocked(e, irp, FALSE);
    }
    if (sp->MajorFunction == IRP_MJ_POWER) {
        if (sp->MinorFunction == IRP_MN_SET_POWER &&
            sp->Parameters.Power.Type == DevicePowerState &&
            sp->Parameters.Power.State.DeviceState != PowerDeviceD0)
            GlueRevokeGate(e, FALSE);
        return GlueForwardLocked(e, irp, TRUE);
    }
    if (sp->MajorFunction == IRP_MJ_SYSTEM_CONTROL)
        return GlueForwardLocked(e, irp, FALSE);

    if (sp->MajorFunction == IRP_MJ_CREATE && irp->RequestorMode == KernelMode) {
        IoReleaseRemoveLock(&e->RemoveLock, irp);
        return GlueComplete(irp, STATUS_SUCCESS);
    }
    if (sp->MajorFunction == IRP_MJ_INTERNAL_DEVICE_CONTROL &&
        irp->RequestorMode == KernelMode &&
        sp->Parameters.DeviceIoControl.IoControlCode == IOCTL_MTS_GLUE_SNAPSHOT &&
        sp->Parameters.DeviceIoControl.InputBufferLength == 0 &&
        sp->Parameters.DeviceIoControl.OutputBufferLength == sizeof(MTS_GLUE_SNAPSHOT) &&
        irp->AssociatedIrp.SystemBuffer) {
        status = GlueLiveSnapshot(e, (MTS_GLUE_SNAPSHOT *)irp->AssociatedIrp.SystemBuffer);
        irp->IoStatus.Status = status;
        irp->IoStatus.Information = NT_SUCCESS(status) ? sizeof(MTS_GLUE_SNAPSHOT) : 0;
        IoReleaseRemoveLock(&e->RemoveLock, irp);
        IoCompleteRequest(irp, IO_NO_INCREMENT);
        return status;
    }
    IoReleaseRemoveLock(&e->RemoveLock, irp);
    return GlueComplete(irp, STATUS_INVALID_DEVICE_REQUEST);
}

static NTSTATUS GlueAddDevice(PDRIVER_OBJECT driver, PDEVICE_OBJECT pdo)
{
    PDEVICE_OBJECT fdo;
    GLUE_EXTENSION *e;
    NTSTATUS status = IoCreateDevice(driver, sizeof(*e), NULL,
                                      FILE_DEVICE_UNKNOWN, FILE_DEVICE_SECURE_OPEN,
                                      FALSE, &fdo);
    if (!NT_SUCCESS(status))
        return status;
    e = fdo->DeviceExtension;
    RtlZeroMemory(e, sizeof(*e));
    e->Pdo = pdo;
    IoInitializeRemoveLock(&e->RemoveLock, GLUE_TAG, 0, 0);
    KeInitializeSpinLock(&e->GateLock);
    status = IoAttachDeviceToDeviceStackSafe(fdo, pdo, &e->Lower);
    if (!NT_SUCCESS(status)) {
        IoDeleteDevice(fdo);
        return status;
    }
    status = IoRegisterDeviceInterface(pdo, &MtsGlueInterfaceGuid, NULL, &e->InterfaceName);
    if (!NT_SUCCESS(status)) {
        ULONG info[4] = {(ULONG)status, 0, 0, 0};
        GlueLog(fdo, 27, status, info, RTL_NUMBER_OF(info));
        RtlZeroMemory(&e->InterfaceName, sizeof(e->InterfaceName));
    }
    fdo->Flags |= e->Lower->Flags & (DO_BUFFERED_IO | DO_DIRECT_IO | DO_POWER_PAGABLE);
    fdo->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

static VOID GlueUnload(PDRIVER_OBJECT driver)
{
    UNREFERENCED_PARAMETER(driver);
    /* PnP removed all attached FDOs before unload. */
}

DRIVER_INITIALIZE DriverEntry;
NTSTATUS DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING registryPath)
{
    UNREFERENCED_PARAMETER(registryPath);
    for (ULONG i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; ++i)
        driver->MajorFunction[i] = GlueDispatch;
    driver->DriverExtension->AddDevice = GlueAddDevice;
    driver->DriverUnload = GlueUnload;
    return STATUS_SUCCESS;
}
