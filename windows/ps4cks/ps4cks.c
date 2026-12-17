/*
 * ps4cks.sys - keeps Custom Kernel Signers (CKS) licensed on Windows 10.
 *
 * Windows 10 has no supported way to turn CKS on.  Enable-Ps4Cks.ps1 sets the product policy value
 * CodeIntegrity-AllowConfigurablePolicy-CustomKernelSigners to 1 in setup mode; the kernel reads it at the
 * next boot, so drivers signed by PS4DrvRoot (trusted by SiPolicy.p7b) load.  The license service then
 * writes the policy back without that value.  This driver, a boot-start driver signed for CKS itself, puts
 * the value back into the kernel's license data (ExUpdateLicenseData) whenever it reads 0, and again on
 * every change of the ProductPolicy registry value, so the next boot still has it.
 *
 * Unofficial: the method of Geoff Chappell's notes, HyperSine/Windows10-CustomKernelSigners and
 * valinet/ssde (MIT).  No device object, no IOCTL: nothing in it can be called from user mode.
 */
#include <ntifs.h>

#define TAG 'skc4'

NTSYSAPI NTSTATUS NTAPI ZwQueryLicenseValue(PUNICODE_STRING Name, PULONG Type, PVOID Data, ULONG DataSize,
                                            PULONG ResultSize);
NTSYSAPI NTSTATUS NTAPI ExUpdateLicenseData(ULONG Size, PVOID Data);

static UNICODE_STRING KeyName = RTL_CONSTANT_STRING(
    L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Control\\ProductOptions");
static UNICODE_STRING ValueName = RTL_CONSTANT_STRING(L"ProductPolicy");
static UNICODE_STRING CksName = RTL_CONSTANT_STRING(L"CodeIntegrity-AllowConfigurablePolicy-CustomKernelSigners");
static const WCHAR CksWide[] = L"CodeIntegrity-AllowConfigurablePolicy-CustomKernelSigners";

typedef struct {
    ULONG TotalSize, DataSize, EndMarkerSize, Reserved, Revision;
} PP_HEADER;
typedef struct {
    USHORT TotalSize, NameSize, DataType, DataSize;
    ULONG Flags, Reserved;
} PP_VALUE;

static HANDLE Thread;
static PVOID ThreadObject;
static KEVENT StopEvent;

/* Sets the CKS entry of a ProductPolicy blob to 1.  Every length is checked against the blob. */
static NTSTATUS SetCks(PUCHAR blob, ULONG size)
{
    PP_HEADER *h = (PP_HEADER *)blob;
    PUCHAR end, p;

    if (size < sizeof(*h) + sizeof(ULONG) || h->TotalSize != size || h->DataSize > size - sizeof(*h) - sizeof(ULONG) ||
        size != sizeof(*h) + h->DataSize + sizeof(ULONG))
        return STATUS_INVALID_PARAMETER;
    end = blob + size - sizeof(ULONG);
    if (*(ULONG UNALIGNED *)end != 0x45)
        return STATUS_INVALID_PARAMETER;

    for (p = blob + sizeof(*h); p + sizeof(PP_VALUE) <= end;) {
        PP_VALUE *v = (PP_VALUE *)p;
        PWCHAR name = (PWCHAR)(v + 1);
        PUCHAR data = (PUCHAR)name + v->NameSize;
        if (v->TotalSize < sizeof(*v) || v->TotalSize > (ULONG)(end - p) || (v->NameSize & 1) ||
            data + v->DataSize > p + v->TotalSize)
            return STATUS_INVALID_PARAMETER;
        if (v->NameSize == sizeof(CksWide) - sizeof(WCHAR) && RtlCompareMemory(name, CksWide, v->NameSize) == v->NameSize) {
            if (v->DataType != REG_DWORD || v->DataSize != sizeof(ULONG))
                return STATUS_INVALID_PARAMETER;
            *(ULONG UNALIGNED *)data = 1;
            return STATUS_SUCCESS;
        }
        p += v->TotalSize;
    }
    return STATUS_NOT_FOUND;  /* this edition has no such entry: nothing to keep */
}

static ULONG CksLicensed(void)
{
    ULONG type = 0, value = 0, got = 0;
    if (!NT_SUCCESS(ZwQueryLicenseValue(&CksName, &type, &value, sizeof(value), &got)) || type != REG_DWORD ||
        got != sizeof(value))
        return 0;
    return value;
}

/* Reads ProductPolicy, sets CKS in it and hands it to the kernel's license data. */
static NTSTATUS Restore(HANDLE key)
{
    ULONG need = 0;
    PKEY_VALUE_PARTIAL_INFORMATION info;
    NTSTATUS st = ZwQueryValueKey(key, &ValueName, KeyValuePartialInformation, NULL, 0, &need);
    if (st != STATUS_BUFFER_TOO_SMALL && st != STATUS_BUFFER_OVERFLOW)
        return st;
    if (need > 1024 * 1024)
        return STATUS_INVALID_PARAMETER;
    /* ExAllocatePool2 is Windows 10 2004 and later: this builds for every Windows 10 (NTDDI_WIN10) */
    info = ExAllocatePoolWithTag(PagedPool, need, TAG);
    if (!info)
        return STATUS_INSUFFICIENT_RESOURCES;
    st = ZwQueryValueKey(key, &ValueName, KeyValuePartialInformation, info, need, &need);
    if (NT_SUCCESS(st))
        st = info->Type == REG_BINARY ? SetCks(info->Data, info->DataLength) : STATUS_OBJECT_TYPE_MISMATCH;
    if (NT_SUCCESS(st))
        st = ExUpdateLicenseData(info->DataLength, info->Data);
    ExFreePoolWithTag(info, TAG);
    return st;
}

static VOID Worker(PVOID unused)
{
    OBJECT_ATTRIBUTES oa;
    HANDLE key = NULL, change = NULL;
    PVOID changeObj = NULL;
    IO_STATUS_BLOCK iosb;
    NTSTATUS st;
    UNREFERENCED_PARAMETER(unused);

    InitializeObjectAttributes(&oa, &KeyName, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    st = ZwOpenKey(&key, KEY_READ, &oa);
    if (NT_SUCCESS(st)) {
        InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
        st = ZwCreateEvent(&change, EVENT_ALL_ACCESS, &oa, SynchronizationEvent, FALSE);
    }
    if (NT_SUCCESS(st))
        st = ObReferenceObjectByHandle(change, EVENT_ALL_ACCESS, *ExEventObjectType, KernelMode, &changeObj, NULL);

    while (NT_SUCCESS(st)) {
        PVOID waits[2] = { &StopEvent, changeObj };
        if (!CksLicensed())
            Restore(key);  /* a failure is retried at the next change */
        st = ZwNotifyChangeKey(key, change, NULL, NULL, &iosb, REG_NOTIFY_CHANGE_LAST_SET, FALSE, NULL, 0, TRUE);
        if (!NT_SUCCESS(st))
            break;
        st = KeWaitForMultipleObjects(2, waits, WaitAny, Executive, KernelMode, FALSE, NULL, NULL);
        if (st != STATUS_WAIT_1)
            break;
        st = STATUS_SUCCESS;
    }

    if (changeObj)
        ObDereferenceObject(changeObj);
    if (change)
        ZwClose(change);
    if (key)
        ZwClose(key);  /* also cancels a pending notification */
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static VOID Unload(PDRIVER_OBJECT drv)
{
    UNREFERENCED_PARAMETER(drv);
    KeSetEvent(&StopEvent, IO_NO_INCREMENT, FALSE);
    KeWaitForSingleObject(ThreadObject, Executive, KernelMode, FALSE, NULL);
    ObDereferenceObject(ThreadObject);
    ZwClose(Thread);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING path)
{
    OBJECT_ATTRIBUTES oa;
    NTSTATUS st;
    UNREFERENCED_PARAMETER(path);

    KeInitializeEvent(&StopEvent, NotificationEvent, FALSE);
    InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    st = PsCreateSystemThread(&Thread, THREAD_ALL_ACCESS, &oa, NULL, NULL, Worker, NULL);
    if (!NT_SUCCESS(st))
        return st;
    st = ObReferenceObjectByHandle(Thread, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, &ThreadObject, NULL);
    if (!NT_SUCCESS(st)) {
        /* cannot wait for it: leave the thread running and the driver loaded */
        ZwClose(Thread);
        return STATUS_SUCCESS;
    }
    drv->DriverUnload = Unload;
    return STATUS_SUCCESS;
}
