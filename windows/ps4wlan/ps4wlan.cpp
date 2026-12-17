/*
 * ps4wlan.sys - WiFiCx (NetAdapterCx) client for the PS4's Marvell 88W8897
 * Wi-Fi, on the PS4SDIO\WLAN child of ps4sdio.sys.
 *
 * The WiFiCx plumbing (device/adapter creation order, M3/M4 handling,
 * capability reporting, indication helper) follows Microsoft's WiFiCx
 * sample, Windows-driver-samples/network/wlan/wificx (MS-PL, Copyright (c)
 * Microsoft Corporation).  The firmware side (host commands, scan
 * response layout, TxPD/RxPD) follows what Linux' mwifiex driver does
 * (drivers/net/wireless/marvell/mwifiex, GPL-2.0): ideas only, own code.
 */
#include <ntddk.h>
#include <wdf.h>
#include <netadaptercx.h>
#include <netiodef.h>
#include <wificx.h>
#include <net/virtualaddress.h>
#include <ntstrsafe.h>
#include "dot11wificxintf.h"
#include "dot11wificxtypes.hpp"
#include "TlvGeneratorParser.hpp"
#include <initguid.h>
#include "../ps4sdio/ps4sdio_if.h"

#define TAG 'lwP4'

void *operator new(size_t n) { return ExAllocatePoolWithTag(NonPagedPoolNx, n ? n : 1, TAG); }
void *operator new[](size_t n) { return ExAllocatePoolWithTag(NonPagedPoolNx, n ? n : 1, TAG); }
void operator delete(void *p) { if (p) ExFreePoolWithTag(p, TAG); }
void operator delete[](void *p) { if (p) ExFreePoolWithTag(p, TAG); }
void operator delete(void *p, size_t) { if (p) ExFreePoolWithTag(p, TAG); }
void operator delete[](void *p, size_t) { if (p) ExFreePoolWithTag(p, TAG); }
inline void *operator new(size_t, void *p) noexcept { return p; }
/* the TLV library allocates with new (TLV_CONTEXT::AllocationContext) */
void *operator new(size_t n, size_t) { return ExAllocatePoolWithTag(NonPagedPoolNx, n ? n : 1, TAG); }
void *operator new[](size_t n, size_t) { return ExAllocatePoolWithTag(NonPagedPoolNx, n ? n : 1, TAG); }

/*
 * The TLV library is built with /guard:cf.  This driver is not, so give it
 * the "nop" control-flow-guard dispatch thunk itself (jmp rax); otherwise the linker pulls the
 * CRT guard objects out of that library, whose linker-generated sections
 * have no attributes and make the image unloadable (STATUS_CONFLICTING_ADDRESSES).
 */
/*
 * Not /guard:cf: that needs this load config extended with the
 * GuardCFCheck/DispatchFunctionPointer, GuardCFFunctionTable/Count and
 * GuardFlags fields (wired to lld's __guard_* symbols), and
 * _guard_dispatch_icall below turned into a jmp through
 * __guard_dispatch_icall_fptr - to be done and tested on hardware.
 */
/*
 * Our own load configuration: just the /GS cookie.  The CRT's one (pulled in
 * through the TLV library) claims CF_INSTRUMENTED without a function table,
 * and the kernel then refuses the image (STATUS_CONFLICTING_ADDRESSES).
 */
extern "C" ULONG_PTR __security_cookie;
struct PS4_LOAD_CONFIG {
    ULONG Size, TimeDateStamp;
    USHORT MajorVersion, MinorVersion;
    ULONG GlobalFlagsClear, GlobalFlagsSet, CriticalSectionDefaultTimeout;
    ULONGLONG DeCommitFreeBlockThreshold, DeCommitTotalFreeThreshold, LockPrefixTable, MaximumAllocationSize,
              VirtualMemoryThreshold, ProcessAffinityMask;
    ULONG ProcessHeapFlags;
    USHORT CSDVersion, DependentLoadFlags;
    ULONGLONG EditList, SecurityCookie, SEHandlerTable, SEHandlerCount;
};
extern "C" const PS4_LOAD_CONFIG _load_config_used = {
    sizeof(PS4_LOAD_CONFIG), 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, (ULONGLONG)&__security_cookie, 0, 0
};

/* memset/memcpy/memmove here too: ntoskrnl.lib's carry the same attribute-less sections */
__asm__(".intel_syntax noprefix\n.text\n"
        ".globl memset\nmemset:\n  push rdi\n  mov rdi, rcx\n  mov r9, rcx\n  mov eax, edx\n  mov rcx, r8\n  rep stosb\n  mov rax, r9\n  pop rdi\n  ret\n"
        ".globl memcpy\nmemcpy:\n"
        ".globl memmove\nmemmove:\n  push rdi\n  push rsi\n  mov rax, rcx\n  mov rdi, rcx\n  mov rsi, rdx\n  mov rcx, r8\n"
        "  cmp rdi, rsi\n  jbe 1f\n  lea r9, [rsi + rcx]\n  cmp rdi, r9\n  jae 1f\n"
        "  lea rsi, [rsi + rcx - 1]\n  lea rdi, [rdi + rcx - 1]\n  std\n  rep movsb\n  cld\n  jmp 2f\n"
        "1:\n  rep movsb\n2:\n  pop rsi\n  pop rdi\n  ret\n"
        ".att_syntax prefix\n");
__asm__(".text\n.globl _guard_dispatch_icall\n_guard_dispatch_icall:\n  .byte 0xFF, 0xE0\n");   /* jmp rax */

/* ------------------------------------------------------------------ */

#define RX_SLOTS 128
#define RX_MAX   1600
#define SCAN_MAX 64

struct ScanEntry {
    UCHAR Bssid[6];
    UCHAR Channel;
    INT32 Rssi;
    USHORT BodyLen;              /* timestamp + interval + capability + IEs */
    UCHAR Body[600];
};

struct DEVCTX {
    void *WdfTriageInfoPtr;      /* NetAdapterCx wants this first */
    WDFDEVICE Device;
    TLV_CONTEXT Tlv;
    PS4SDIO_WLAN_IF If;
    BOOLEAN HaveIf;
    NETADAPTER Adapter;
    /* queue handles: set in EvtCreate*Queue, cleared in EvtDestroy*Queue, under RxLock/TxLock */
    NETPACKETQUEUE TxQ, RxQ;
    KSPIN_LOCK TxLock;
    LONG RxNotify;
    KSPIN_LOCK RxLock;
    EX_RUNDOWN_REF RxRundown;    /* OnRx's use of RxQ outside RxLock vs. queue destruction */
    ULONG RxHead, RxTail;
    struct { USHORT Len; UCHAR Data[RX_MAX]; } Rx[RX_SLOTS];
    UCHAR RadioOn;
    /* scan task */
    WDFWORKITEM ScanWork;
    WDI_MESSAGE_HEADER ScanHdr;
    LONG ScanBusy;
    KSPIN_LOCK ScanLock;         /* Scan[]/ScanCount writes (scan work) vs. reads in StartConnect */
    ULONG ScanCount;
    ScanEntry Scan[SCAN_MAX];
    /* connect task */
    WDFWORKITEM ConnWork;
    WDI_MESSAGE_HEADER ConnHdr;
    LONG ConnBusy;               /* 1 from CONNECT accepted to CONNECT_COMPLETE: Conn* owned by the connect work */
    UCHAR ConnBssid[6], ConnSsid[32], ConnSsidLen, ConnChannel;
    WDI_AUTH_ALGORITHM ConnAuth;
    WDI_CIPHER_ALGORITHM ConnUni, ConnMc;
    USHORT ConnBodyLen;
    UCHAR ConnBody[600];
    BOOLEAN Connected;
    UCHAR Peer[6];
    USHORT AssocReqLen, AssocRspLen;
    UCHAR AssocReq[300], AssocRsp[600];
    WDI_MESSAGE_HEADER PortHdr;          /* PortId etc. for unsolicited indications */
#ifdef PS4WLAN_DEBUG
    /* trace (registry value "Trace" of the device key) - debug builds only */
    char Trace[6000];
    ULONG TraceLen;
    FAST_MUTEX TraceLock;
#endif
    ULONG RxFrames, TxFrames, RxDrop;
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVCTX, Ctx);

struct WORKCTX { WDFDEVICE Device; };
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(WORKCTX, WorkCtx);

struct ADAPTERCTX { DEVCTX *Dev; };
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(ADAPTERCTX, AdCtx);

struct QUEUECTX { DEVCTX *Dev; NET_RING_COLLECTION const *Rings; NET_EXTENSION Va; };
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(QUEUECTX, QCtx);

/*
 * Trace: debug builds only (-DPS4WLAN_DEBUG).  It holds firmware results,
 * key ids and connect parameters and lands in a registry value that
 * non-admins can read, so release builds keep nothing.
 */
#ifdef PS4WLAN_DEBUG
static void Trace(DEVCTX *d, const char *fmt, ...)
{
    va_list a;
    char *end = nullptr;
    size_t rem = 0;
    WDFKEY key;

    if (KeGetCurrentIrql() > PASSIVE_LEVEL) return;
    ExAcquireFastMutex(&d->TraceLock);
    if (d->TraceLen > sizeof(d->Trace) - 300) d->TraceLen = 0;
    va_start(a, fmt);
    if (NT_SUCCESS(RtlStringCbVPrintfExA(d->Trace + d->TraceLen, sizeof(d->Trace) - d->TraceLen, &end, &rem, 0, fmt, a)))
        d->TraceLen = (ULONG)(sizeof(d->Trace) - rem);
    va_end(a);
    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(d->Device, PLUGPLAY_REGKEY_DEVICE, KEY_WRITE, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        DECLARE_CONST_UNICODE_STRING(name, L"Trace");
        ANSI_STRING as;
        UNICODE_STRING us;
        d->Trace[d->TraceLen] = 0;
        RtlInitAnsiString(&as, d->Trace);
        if (NT_SUCCESS(RtlAnsiStringToUnicodeString(&us, &as, TRUE))) {
            WdfRegistryAssignValue(key, &name, REG_SZ, us.Length + sizeof(WCHAR), us.Buffer);
            RtlFreeUnicodeString(&us);
        }
        WdfRegistryClose(key);
    }
    ExReleaseFastMutex(&d->TraceLock);
}
#else
static inline void Trace(DEVCTX *, const char *, ...) {}
#endif

static NTSTATUS Fw(DEVCTX *d, USHORT id, const void *pl, USHORT plen, void *resp, ULONG cap, ULONG *rlen, USHORT *result)
{
    USHORT res = 0;
    ULONG n = 0;
    NTSTATUS st;
    if (!d->HaveIf) return STATUS_DEVICE_NOT_READY;
    st = d->If.HostCmd(d->If.If.Context, id, (const UCHAR *)pl, plen, (UCHAR *)resp, cap, &n, &res);
    if (rlen) *rlen = n;
    if (result) *result = res;
    if (NT_SUCCESS(st) && res && !result) st = STATUS_UNSUCCESSFUL;
    return st;
}

/* ---- indications (WiFiCx sample: WifiIhvSendIndicationToOs) ---- */
static void Indicate(DEVCTX *d, UINT16 msg, const WDI_MESSAGE_HEADER *orig, UINT32 transaction, NTSTATUS status,
                     const UINT8 *tlv, ULONG tlvLen)
{
    WDFMEMORY mem;
    UINT8 *buf;
    WDF_OBJECT_ATTRIBUTES a;
    size_t size = sizeof(WDI_MESSAGE_HEADER) + tlvLen;

    WDF_OBJECT_ATTRIBUTES_INIT(&a);
    a.ParentObject = d->Device;
    if (!NT_SUCCESS(WdfMemoryCreate(&a, NonPagedPoolNx, TAG, size, &mem, (void **)&buf))) return;
    RtlZeroMemory(buf, size);
    auto h = (WDI_MESSAGE_HEADER *)buf;
    if (orig) { h->PortId = orig->PortId; h->IhvSpecificId = orig->IhvSpecificId; }
    h->Status = status;
    h->TransactionId = transaction;
    if (tlvLen) RtlCopyMemory(buf + sizeof(WDI_MESSAGE_HEADER), tlv, tlvLen);
    WifiDeviceReceiveIndication(d->Device, msg, mem);
    WdfObjectDelete(mem);
}

static void M4(DEVCTX *d, UINT16 msg, const WDI_MESSAGE_HEADER *orig, NTSTATUS status)
{
    Indicate(d, msg, orig, orig->TransactionId, status, nullptr, 0);
}

/* ---- scan: 802_11_SCAN (0x0006), 4 channels per command (mwifiex scan.c) ---- */
static UCHAR IeChannel(const UCHAR *ies, ULONG len)
{
    UCHAR ht = 0;
    for (ULONG p = 0; p + 2 <= len && p + 2 + ies[p + 1] <= len; p += 2 + ies[p + 1]) {
        if (ies[p] == 3 && ies[p + 1] >= 1) return ies[p + 2];
        if (ies[p] == 61 && ies[p + 1] >= 1) ht = ies[p + 2];
    }
    return ht;
}

static void ScanBatch(DEVCTX *d, const UCHAR *ch, ULONG nch, UCHAR band)
{
    static UCHAR pl[64], r[4096];
    ULONG n = 0, i, off, left;
    RtlZeroMemory(pl, sizeof(pl));
    pl[0] = 3;                                      /* any BSS type */
    RtlFillMemory(pl + 1, 6, 0xFF);
    pl[7] = 0x01; pl[8] = 0x01; pl[9] = (UCHAR)(nch * 7); pl[10] = 0;     /* TLV_TYPE_CHANLIST */
    for (i = 0; i < nch; i++) {
        UCHAR *c = pl + 11 + i * 7;
        BOOLEAN passive = band && ch[i] >= 52 && ch[i] <= 144;
        c[0] = band; c[1] = ch[i]; c[2] = passive ? 1 : 0;
        c[3] = 0; c[4] = 0; c[5] = passive ? 110 : 100; c[6] = 0;
    }
    USHORT res = 0;
    if (!NT_SUCCESS(Fw(d, 0x0006, pl, (USHORT)(11 + nch * 7), r, sizeof(r), &n, &res)) || res || n < 3) return;
    left = r[0] | (r[1] << 8);
    off = 3;
    for (i = 0; i < r[2] && off + 2 <= 3 + left && off + 2 <= n; i++) {
        ULONG sz = r[off] | (r[off + 1] << 8);
        UCHAR *b = r + off + 2;
        if (sz < 7 + 12 || off + 2 + sz > n) break;
        KIRQL irql;
        KeAcquireSpinLock(&d->ScanLock, &irql);
        if (d->ScanCount < SCAN_MAX) {
            ScanEntry *e = &d->Scan[d->ScanCount];
            ULONG body = sz - 7;
            if (body > sizeof(e->Body)) body = sizeof(e->Body);
            RtlCopyMemory(e->Bssid, b, 6);
            e->Rssi = -(INT32)b[6];
            e->BodyLen = (USHORT)body;
            RtlCopyMemory(e->Body, b + 7, body);
            e->Channel = IeChannel(e->Body + 12, body - 12);
            if (!e->Channel) e->Channel = nch == 1 ? ch[0] : 0;
            d->ScanCount++;
        }
        KeReleaseSpinLock(&d->ScanLock, irql);
        off += 2 + sz;
    }
}

static void IndicateBss(DEVCTX *d, ULONG from, ULONG to)
{
    if (to <= from) return;
    auto *list = new WDI_BSS_ENTRY_CONTAINER[to - from];
    if (!list) return;
    for (ULONG i = from; i < to; i++) {
        ScanEntry *e = &d->Scan[i];
        WDI_BSS_ENTRY_CONTAINER *c = &list[i - from];
        RtlCopyMemory(c->BSSID.Address, e->Bssid, 6);
        c->Optional.ProbeResponseFrame_IsPresent = 1;
        c->ProbeResponseFrame.ElementCount = e->BodyLen;
        c->ProbeResponseFrame.pElements = e->Body;
        c->ProbeResponseFrame.MemoryInternallyAllocated = false;
        c->SignalInfo.RSSI = e->Rssi;
        c->SignalInfo.LinkQuality = e->Rssi >= -50 ? 100 : e->Rssi <= -100 ? 0 : (UINT32)(2 * (e->Rssi + 100));
        c->ChannelInfo.ChannelNumber = e->Channel;
        c->ChannelInfo.BandId = e->Channel > 14 ? WDI_BAND_ID_5000 : WDI_BAND_ID_2400;
    }
    WDI_INDICATION_BSS_ENTRY_LIST_PARAMETERS p;
    p.Optional.DeviceDescriptor_IsPresent = 1;
    p.DeviceDescriptor.ElementCount = to - from;
    p.DeviceDescriptor.pElements = list;
    p.DeviceDescriptor.MemoryInternallyAllocated = false;
    UINT8 *out = nullptr;
    ULONG outLen = 0;
    NDIS_STATUS ns = GenerateWdiIndicationBssEntryList(&p, 0, &d->Tlv, &outLen, &out);
    if (ns == NDIS_STATUS_SUCCESS) {
        Indicate(d, WDI_INDICATION_BSS_ENTRY_LIST, &d->ScanHdr, 0, STATUS_SUCCESS, out, outLen);
        FreeGenerated(out);
    } else Trace(d, "BSS list generate failed %x\n", ns);
    for (ULONG i = 0; i < to - from; i++) { list[i].ProbeResponseFrame.pElements = nullptr; list[i].ProbeResponseFrame.ElementCount = 0; }
    p.DeviceDescriptor.pElements = nullptr;
    p.DeviceDescriptor.ElementCount = 0;
    delete[] list;
}

static void EvtScanWork(WDFWORKITEM w)
{
    DEVCTX *d = Ctx(WorkCtx(w)->Device);
    static const UCHAR g[] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13 };
    static const UCHAR a[] = { 36, 40, 44, 48, 52, 56, 60, 64, 100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144, 149, 153, 157, 161, 165 };
    LARGE_INTEGER t0 = KeQueryPerformanceCounter(nullptr), t1, f;
    KIRQL irql;
    /* only this work item writes Scan[]/ScanCount, so its own unlocked reads below are fine */
    KeAcquireSpinLock(&d->ScanLock, &irql);
    d->ScanCount = 0;
    KeReleaseSpinLock(&d->ScanLock, irql);
    for (ULONG i = 0; i < sizeof(g); i += 4) {
        ULONG before = d->ScanCount;
        ScanBatch(d, g + i, min(4, (ULONG)sizeof(g) - i), 0);
        IndicateBss(d, before, d->ScanCount);
    }
    for (ULONG i = 0; i < sizeof(a); i += 4) {
        ULONG before = d->ScanCount;
        ScanBatch(d, a + i, min(4, (ULONG)sizeof(a) - i), 1);
        IndicateBss(d, before, d->ScanCount);
    }
    t1 = KeQueryPerformanceCounter(&f);
    Trace(d, "scan: %u BSS in %u ms\n", d->ScanCount, (ULONG)((t1.QuadPart - t0.QuadPart) * 1000 / f.QuadPart));
    M4(d, WDI_INDICATION_SCAN_COMPLETE, &d->ScanHdr, STATUS_SUCCESS);
    InterlockedExchange(&d->ScanBusy, 0);
}


/* ---- connect: 802_11_ASSOCIATE (0x0012), TLVs as mwifiex join.c builds them ---- */
static const UCHAR *FindIe(const UCHAR *ies, ULONG len, UCHAR id)
{
    for (ULONG p = 0; p + 2 <= len && p + 2 + ies[p + 1] <= len; p += 2 + ies[p + 1])
        if (ies[p] == id) return ies + p;
    return nullptr;
}

static UCHAR *Tlv(UCHAR *p, USHORT type, const void *v, USHORT len)
{
    p[0] = (UCHAR)type; p[1] = (UCHAR)(type >> 8); p[2] = (UCHAR)len; p[3] = (UCHAR)(len >> 8);
    if (len && v) RtlCopyMemory(p + 4, v, len); else if (len) RtlZeroMemory(p + 4, len);
    return p + 4 + len;
}

static void IndicateDisassoc(DEVCTX *d, const WDI_MESSAGE_HEADER *h, WDI_ASSOC_STATUS why)
{
    WDI_INDICATION_DISASSOCIATION_PARAMETERS p;
    RtlCopyMemory(p.DisconnectIndicationParameters.MacAddress.Address, d->Peer, 6);
    p.DisconnectIndicationParameters.DisassociationWABIReason = why;
    UINT8 *out = nullptr; ULONG ol = 0;
    if (GenerateWdiIndicationDisassociation(&p, 0, &d->Tlv, &ol, &out) == NDIS_STATUS_SUCCESS) {
        Indicate(d, WDI_INDICATION_DISASSOCIATION, h, 0, STATUS_SUCCESS, out, ol);
        FreeGenerated(out);
    }
}

static NTSTATUS Associate(DEVCTX *d)
{
    static UCHAR pl[512], r[1024];
    const UCHAR *ies = d->ConnBody + 12;
    ULONG iesLen = d->ConnBodyLen > 12 ? d->ConnBodyLen - 12 : 0;
    UCHAR rates[16], nr = 0, rsn[64], rsnLen = 0;
    const UCHAR *ie;
    BOOLEAN wpa2 = d->ConnAuth == WDI_AUTH_ALGO_RSNA_PSK;

    if ((ie = FindIe(ies, iesLen, 1)) != nullptr) for (UCHAR i = 0; i < ie[1] && nr < 14; i++) rates[nr++] = ie[2 + i];
    if ((ie = FindIe(ies, iesLen, 50)) != nullptr) for (UCHAR i = 0; i < ie[1] && nr < 14; i++) rates[nr++] = ie[2 + i];
    if (wpa2) {
        /* RSN IE: our pairwise CCMP + PSK, the AP's group cipher */
        static const UCHAR ccmp[4] = { 0x00, 0x0F, 0xAC, 0x04 }, psk[4] = { 0x00, 0x0F, 0xAC, 0x02 };
        const UCHAR *ap = FindIe(ies, iesLen, 48);
        rsn[rsnLen++] = 1; rsn[rsnLen++] = 0;                       /* version 1 */
        if (ap && ap[1] >= 6) RtlCopyMemory(rsn + rsnLen, ap + 4, 4); else RtlCopyMemory(rsn + rsnLen, ccmp, 4);
        rsnLen += 4;
        rsn[rsnLen++] = 1; rsn[rsnLen++] = 0; RtlCopyMemory(rsn + rsnLen, ccmp, 4); rsnLen += 4;
        rsn[rsnLen++] = 1; rsn[rsnLen++] = 0; RtlCopyMemory(rsn + rsnLen, psk, 4); rsnLen += 4;
        rsn[rsnLen++] = 0; rsn[rsnLen++] = 0;                       /* capabilities */
    }

    USHORT cap = (USHORT)(d->ConnBody[10] | (d->ConnBody[11] << 8));
    cap &= ~(0x8000 | 0x4000 | 0x1000 | 0x0800 | 0x0200);           /* mwifiex CAPINFO_MASK */
    UCHAR *p = pl;
    RtlCopyMemory(p, d->ConnBssid, 6); p += 6;
    p[0] = (UCHAR)cap; p[1] = (UCHAR)(cap >> 8); p += 2;
    p[0] = 10; p[1] = 0; p += 2;                                     /* listen interval */
    p[0] = d->ConnBody[8]; p[1] = d->ConnBody[9]; p += 2;           /* beacon period */
    *p++ = 0;                                                        /* DTIM */
    p = Tlv(p, 0, d->ConnSsid, d->ConnSsidLen);
    p = Tlv(p, 3, &d->ConnChannel, 1);
    p = Tlv(p, 4, nullptr, 6);
    p = Tlv(p, 1, rates, nr);
    USHORT open = 0;
    p = Tlv(p, 0x011F, &open, 2);
    UCHAR ch[7] = { (UCHAR)(d->ConnChannel > 14 ? 1 : 0), d->ConnChannel, 0, 0, 0, 0, 0 };
    p = Tlv(p, 0x0101, ch, 7);
    if (rsnLen) p = Tlv(p, 48, rsn, rsnLen);

    /* the association request body as the AP sees it, for the OS' 4-way handshake */
    UCHAR *q = d->AssocReq;
    q[0] = (UCHAR)cap; q[1] = (UCHAR)(cap >> 8); q[2] = 10; q[3] = 0; q += 4;
    *q++ = 0; *q++ = d->ConnSsidLen; RtlCopyMemory(q, d->ConnSsid, d->ConnSsidLen); q += d->ConnSsidLen;
    UCHAR n1 = nr > 8 ? 8 : nr;
    *q++ = 1; *q++ = n1; RtlCopyMemory(q, rates, n1); q += n1;
    if (nr > n1) { *q++ = 50; *q++ = (UCHAR)(nr - n1); RtlCopyMemory(q, rates + n1, nr - n1); q += nr - n1; }
    if (rsnLen) { *q++ = 48; *q++ = rsnLen; RtlCopyMemory(q, rsn, rsnLen); q += rsnLen; }
    d->AssocReqLen = (USHORT)(q - d->AssocReq);

    ULONG n = 0;
    USHORT res = 0;
    NTSTATUS st = Fw(d, 0x0012, pl, (USHORT)(p - pl), r, sizeof(r), &n, &res);
    USHORT status = n >= 6 ? (USHORT)(r[2] | (r[3] << 8)) : 0xFFFF;
    Trace(d, "ASSOCIATE ch %u %s -> %x res %x status %x (cap/err %x) len %u\n", d->ConnChannel, wpa2 ? "wpa2" : "open",
          st, res, status, n >= 2 ? r[0] | (r[1] << 8) : 0, n);
    if (!NT_SUCCESS(st) || res || status) return STATUS_UNSUCCESSFUL;
    d->AssocRspLen = (USHORT)min(n, (ULONG)sizeof(d->AssocRsp));
    RtlCopyMemory(d->AssocRsp, r, d->AssocRspLen);
    return STATUS_SUCCESS;
}

static void EvtConnWork(WDFWORKITEM w)
{
    DEVCTX *d = Ctx(WorkCtx(w)->Device);
    NTSTATUS st = Associate(d);
    if (NT_SUCCESS(st)) {
        WDI_INDICATION_ASSOCIATION_RESULT_LIST list;
        auto *c = new WDI_ASSOCIATION_RESULT_CONTAINER[1];
        static WDI_PHY_TYPE phy[1];
        phy[0] = d->ConnChannel > 14 ? WDI_PHY_TYPE_OFDM : WDI_PHY_TYPE_ERP;
        RtlCopyMemory(c->BSSID.Address, d->ConnBssid, 6);
        auto &rp = c->AssociationResultParameters;
        rp.AssociationStatus = WDI_ASSOC_STATUS_SUCCESS;
        rp.AuthAlgorithm = d->ConnAuth;
        rp.UnicastCipherAlgorithm = d->ConnUni;
        rp.MulticastDataCipherAlgorithm = d->ConnMc;
        rp.MulticastMgmtCipherAlgorithm = WDI_CIPHER_ALGO_NONE;
        rp.DSInfo = WDI_DS_UNKNOWN;
        rp.BandID = d->ConnChannel > 14 ? WDI_BAND_ID_5000 : WDI_BAND_ID_2400;
        c->Optional.AssociationRequestFrame_IsPresent = 1;
        c->AssociationRequestFrame.ElementCount = d->AssocReqLen; c->AssociationRequestFrame.pElements = d->AssocReq;
        c->Optional.AssociationResponseFrame_IsPresent = 1;
        c->AssociationResponseFrame.ElementCount = d->AssocRspLen; c->AssociationResponseFrame.pElements = d->AssocRsp;
        c->Optional.BeaconProbeResponse_IsPresent = 1;
        c->BeaconProbeResponse.ElementCount = d->ConnBodyLen; c->BeaconProbeResponse.pElements = d->ConnBody;
        c->ActivePhyTypeList.ElementCount = 1; c->ActivePhyTypeList.pElements = phy;
        list.AssociationResults.ElementCount = 1;
        list.AssociationResults.pElements = c;
        list.AssociationResults.MemoryInternallyAllocated = false;
        UINT8 *out = nullptr; ULONG ol = 0;
        NDIS_STATUS ns = GenerateWdiIndicationAssociationResult(&list, 0, &d->Tlv, &ol, &out);
        if (ns == NDIS_STATUS_SUCCESS) { Indicate(d, WDI_INDICATION_ASSOCIATION_RESULT, &d->ConnHdr, 0, STATUS_SUCCESS, out, ol); FreeGenerated(out); }
        else Trace(d, "assoc result generate %x\n", ns);
        c->AssociationRequestFrame.pElements = nullptr; c->AssociationRequestFrame.ElementCount = 0;
        c->AssociationResponseFrame.pElements = nullptr; c->AssociationResponseFrame.ElementCount = 0;
        c->BeaconProbeResponse.pElements = nullptr; c->BeaconProbeResponse.ElementCount = 0;
        c->ActivePhyTypeList.pElements = nullptr; c->ActivePhyTypeList.ElementCount = 0;
        list.AssociationResults.pElements = nullptr; list.AssociationResults.ElementCount = 0;
        delete[] c;

        RtlCopyMemory(d->Peer, d->ConnBssid, 6);
        d->Connected = TRUE;
        WDI_INDICATION_LINK_STATE_CHANGE_PARAMETERS ls;
        RtlCopyMemory(ls.LinkStateChangeParameters.PeerMACAddress.Address, d->Peer, 6);
        ls.LinkStateChangeParameters.TxLinkSpeed = 54000;
        ls.LinkStateChangeParameters.RxLinkSpeed = 54000;
        ls.LinkStateChangeParameters.LinkQuality = 80;
        WDI_LINK_INFO_CONTAINER li;
        RtlZeroMemory(&li, sizeof(li));
        RtlCopyMemory(li.LocalLinkMACAddress.Address, d->If.Mac, 6);
        RtlCopyMemory(li.PeerLinkMACAddress.Address, d->Peer, 6);
        li.ChannelNumber = d->ConnChannel;
        li.BandId = d->ConnChannel > 14 ? WDI_BAND_ID_5000 : WDI_BAND_ID_2400;
        li.RSSI = -50;
        li.Bandwidth = 20;
        ls.LinkInfo.ElementCount = 1; ls.LinkInfo.pElements = &li; ls.LinkInfo.MemoryInternallyAllocated = false;
        out = nullptr; ol = 0;
        if (GenerateWdiIndicationLinkStateChange(&ls, 0, &d->Tlv, &ol, &out) == NDIS_STATUS_SUCCESS) {
            Indicate(d, WDI_INDICATION_LINK_STATE_CHANGE, &d->ConnHdr, 0, STATUS_SUCCESS, out, ol);
            FreeGenerated(out);
        }
        ls.LinkInfo.pElements = nullptr; ls.LinkInfo.ElementCount = 0;
    }
    WDI_MESSAGE_HEADER h = d->ConnHdr;
    InterlockedExchange(&d->ConnBusy, 0);       /* Conn* no longer read past this point */
    M4(d, WDI_INDICATION_CONNECT_COMPLETE, &h, NT_SUCCESS(st) ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL);
}

static NTSTATUS StartConnect(DEVCTX *d, const UINT8 *tlv, ULONG tlvLen)
{
    WDI_TASK_CONNECT_PARAMETERS p;
    NDIS_STATUS ns = ParseWdiTaskConnect(tlvLen, tlv, &d->Tlv, &p);
    if (ns != NDIS_STATUS_SUCCESS) { Trace(d, "connect parse %x\n", ns); return STATUS_INVALID_PARAMETER; }
    NTSTATUS st = STATUS_NOT_FOUND;
    auto &cp = p.ConnectParameters;
    if (p.PreferredBSSEntryList.ElementCount && cp.SSIDList.ElementCount && cp.AuthenticationAlgorithms.ElementCount) {
        auto &b = p.PreferredBSSEntryList.pElements[0];
        RtlCopyMemory(d->ConnBssid, b.BSSID.Address, 6);
        d->ConnSsidLen = (UCHAR)min(cp.SSIDList.pElements[0].ElementCount, 32u);
        RtlCopyMemory(d->ConnSsid, cp.SSIDList.pElements[0].pElements, d->ConnSsidLen);
        d->ConnAuth = cp.AuthenticationAlgorithms.pElements[0];
        d->ConnUni = cp.UnicastCipherAlgorithms.ElementCount ? cp.UnicastCipherAlgorithms.pElements[0] : WDI_CIPHER_ALGO_NONE;
        d->ConnMc = cp.MulticastCipherAlgorithms.ElementCount ? cp.MulticastCipherAlgorithms.pElements[0] : WDI_CIPHER_ALGO_NONE;
        d->ConnChannel = (UCHAR)b.ChannelInfo.ChannelNumber;
        d->ConnBodyLen = 0;
        if (b.Optional.ProbeResponseFrame_IsPresent && b.ProbeResponseFrame.ElementCount <= sizeof(d->ConnBody)) {
            d->ConnBodyLen = (USHORT)b.ProbeResponseFrame.ElementCount; RtlCopyMemory(d->ConnBody, b.ProbeResponseFrame.pElements, d->ConnBodyLen);
        } else if (b.Optional.BeaconFrame_IsPresent && b.BeaconFrame.ElementCount <= sizeof(d->ConnBody)) {
            d->ConnBodyLen = (USHORT)b.BeaconFrame.ElementCount; RtlCopyMemory(d->ConnBody, b.BeaconFrame.pElements, d->ConnBodyLen);
        }
        if (d->ConnBodyLen == 0) {
            KIRQL irql;
            KeAcquireSpinLock(&d->ScanLock, &irql);
            for (ULONG i = 0; i < d->ScanCount && d->ConnBodyLen == 0; i++)
                if (RtlCompareMemory(d->Scan[i].Bssid, d->ConnBssid, 6) == 6) {
                    d->ConnBodyLen = d->Scan[i].BodyLen; RtlCopyMemory(d->ConnBody, d->Scan[i].Body, d->ConnBodyLen);
                    if (!d->ConnChannel) d->ConnChannel = d->Scan[i].Channel;
                }
            KeReleaseSpinLock(&d->ScanLock, irql);
        }
        if (!d->ConnChannel && d->ConnBodyLen > 12) d->ConnChannel = IeChannel(d->ConnBody + 12, d->ConnBodyLen - 12);
        Trace(d, "connect: %u BSS, auth %u uni %x mc %x ch %u body %u\n", p.PreferredBSSEntryList.ElementCount,
              d->ConnAuth, d->ConnUni, d->ConnMc, d->ConnChannel, d->ConnBodyLen);
        st = (d->ConnBodyLen >= 12 && d->ConnChannel &&
              (d->ConnAuth == WDI_AUTH_ALGO_80211_OPEN || d->ConnAuth == WDI_AUTH_ALGO_RSNA_PSK)) ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
    }
    CleanupParsedWdiTaskConnect(&p);
    return st;
}

static void Deauth(DEVCTX *d)
{
    UCHAR pl[8];
    RtlCopyMemory(pl, d->Peer, 6);
    pl[6] = 3; pl[7] = 0;                       /* reason: STA leaving */
    USHORT res = 0;
    Fw(d, 0x0024, pl, 8, nullptr, 0, nullptr, &res);
    Trace(d, "DEAUTHENTICATE res %x\n", res);
    d->Connected = FALSE;
}

/* ---- keys: 802_11_KEY_MATERIAL v2 (0x005E), AES (mwifiex sta_cmd.c) ---- */
static NTSTATUS AddKeys(DEVCTX *d, const UINT8 *tlv, ULONG tlvLen)
{
    WDI_SET_ADD_CIPHER_KEYS_PARAMETERS p;
    NDIS_STATUS ns = ParseWdiSetAddCipherKeys(tlvLen, tlv, &d->Tlv, &p);
    if (ns != NDIS_STATUS_SUCCESS) return STATUS_INVALID_PARAMETER;
    NTSTATUS st = STATUS_SUCCESS;
    for (ULONG i = 0; i < p.SetCipherKey.ElementCount; i++) {
        auto &k = p.SetCipherKey.pElements[i];
        if (!k.Optional.CCMPKey_IsPresent || k.CCMPKey.ElementCount != 16) {
            Trace(d, "key %u: alg %x type %u not CCMP-128, ignored\n", i, k.CipherKeyTypeInfo.CipherAlgorithm, k.CipherKeyTypeInfo.KeyType);
            continue;
        }
        BOOLEAN pairwise = k.CipherKeyTypeInfo.KeyType == WDI_CIPHER_KEY_TYPE_PAIRWISE_KEY;
        UCHAR pl[2 + 4 + 52];
        RtlZeroMemory(pl, sizeof(pl));
        pl[0] = 1;                                              /* HostCmd_ACT_GEN_SET */
        UCHAR *t = pl + 2;
        t[0] = 0x9C; t[1] = 0x01;                               /* TLV_TYPE_KEY_PARAM_V2 */
        t[2] = 52; t[3] = 0;
        if (pairwise) RtlCopyMemory(t + 4, k.Optional.PeerMacAddress_IsPresent ? k.PeerMacAddress.Address : d->Peer, 6);
        else RtlFillMemory(t + 4, 6, 0xFF);
        t[10] = (UCHAR)(k.Optional.CipherKeyID_IsPresent ? k.CipherKeyID.CipherKeyID & 3 : 0);
        t[11] = 2;                                              /* KEY_TYPE_ID_AES */
        USHORT info = 0x04 | (pairwise ? (0x02 | 0x10 | 0x20) : (0x01 | 0x20));
        t[12] = (UCHAR)info; t[13] = (UCHAR)(info >> 8);
        if (k.Optional.ReceiveSequenceCount_IsPresent) RtlCopyMemory(t + 14, k.ReceiveSequenceCount.ReceiveSequenceCount, 6);
        t[22] = 16; t[23] = 0;
        RtlCopyMemory(t + 24, k.CCMPKey.pElements, 16);
        USHORT res = 0;
        NTSTATUS s1 = Fw(d, 0x005E, pl, sizeof(pl), nullptr, 0, nullptr, &res);
        Trace(d, "KEY_MATERIAL %s id %u -> %x res %x\n", pairwise ? "pairwise" : "group", t[10], s1, res);
        RtlSecureZeroMemory(pl, sizeof(pl));
        if (!NT_SUCCESS(s1) || res) st = STATUS_UNSUCCESSFUL;
    }
    CleanupParsedWdiSetAddCipherKeys(&p);
    return st;
}

/* ---- WDI commands ---- */
static void EvtSendCommand(WDFDEVICE dev, WIFIREQUEST req)
{
    DEVCTX *d = Ctx(dev);
    UINT inLen = 0, outLen = 0;
    void *buf = WifiRequestGetInOutBuffer(req, &inLen, &outLen);
    UINT16 id = WifiRequestGetMessageId(req);
    auto hdr = (WDI_MESSAGE_HEADER *)buf;
    const UINT8 *tlv = (const UINT8 *)buf + sizeof(WDI_MESSAGE_HEADER);
    ULONG tlvLen = inLen > sizeof(WDI_MESSAGE_HEADER) ? inLen - sizeof(WDI_MESSAGE_HEADER) : 0;
    UINT wrote = sizeof(WDI_MESSAGE_HEADER);

    if (inLen < sizeof(WDI_MESSAGE_HEADER)) { WifiRequestComplete(req, STATUS_INVALID_PARAMETER, 0); return; }
    WDI_MESSAGE_HEADER h = *hdr;

    switch (id) {
    case WDI_TASK_SET_RADIO_STATE: {
        WDI_SET_RADIO_STATE_PARAMETERS p;
        NDIS_STATUS ns = ParseWdiTaskSetRadioState(tlvLen, tlv, &d->Tlv, &p);
        if (ns != NDIS_STATUS_SUCCESS) { WifiRequestComplete(req, STATUS_INVALID_PARAMETER, wrote); return; }
        UCHAR on = p.SoftwareRadioState ? 1 : 0;
        CleanupParsedWdiTaskSetRadioState(&p);
        WifiRequestComplete(req, STATUS_SUCCESS, wrote);
        Trace(d, "radio %u\n", on);
        if (on != d->RadioOn) {
            d->RadioOn = on;
            WDI_INDICATION_RADIO_STATUS_PARAMETERS rs;
            rs.RadioState.HardwareState = TRUE;
            rs.RadioState.SoftwareState = on;
            UINT8 *out = nullptr; ULONG ol = 0;
            if (GenerateWdiIndicationRadioStatus(&rs, 0, &d->Tlv, &ol, &out) == NDIS_STATUS_SUCCESS) {
                Indicate(d, WDI_INDICATION_RADIO_STATUS, &h, 0, STATUS_SUCCESS, out, ol);
                FreeGenerated(out);
            }
        }
        M4(d, WDI_INDICATION_SET_RADIO_STATE_COMPLETE, &h, STATUS_SUCCESS);
        return;
    }
    case WDI_TASK_CONNECT: {
        /* one connect at a time: the connect work owns Conn* until CONNECT_COMPLETE */
        if (InterlockedCompareExchange(&d->ConnBusy, 1, 0) != 0) { WifiRequestComplete(req, STATUS_DEVICE_BUSY, wrote); return; }
        NTSTATUS st = StartConnect(d, tlv, tlvLen);
        if (!NT_SUCCESS(st)) { InterlockedExchange(&d->ConnBusy, 0); WifiRequestComplete(req, st, wrote); return; }
        d->ConnHdr = h; d->PortHdr = h;
        WifiRequestComplete(req, st, wrote);
        WdfWorkItemEnqueue(d->ConnWork);
        return;
    }
    case WDI_TASK_DISCONNECT:
        WifiRequestComplete(req, STATUS_SUCCESS, wrote);
        if (d->Connected) Deauth(d);
        M4(d, WDI_INDICATION_DISCONNECT_COMPLETE, &h, STATUS_SUCCESS);
        return;
    case WDI_SET_ADD_CIPHER_KEYS:
        WifiRequestComplete(req, AddKeys(d, tlv, tlvLen), wrote);
        return;
    case WDI_SET_DELETE_CIPHER_KEYS:
    case WDI_SET_DEFAULT_KEY_ID:
    case WDI_SET_ADAPTER_CONFIGURATION:
        Trace(d, "msg %u accepted\n", id);
        WifiRequestComplete(req, STATUS_SUCCESS, wrote);
        return;
    case WDI_TASK_DOT11_RESET:
        WifiRequestComplete(req, STATUS_SUCCESS, wrote);
        Trace(d, "dot11 reset\n");
        if (d->Connected) Deauth(d);
        M4(d, WDI_INDICATION_DOT11_RESET_COMPLETE, &h, STATUS_SUCCESS);
        return;
    case WDI_TASK_SCAN:
        if (InterlockedCompareExchange(&d->ScanBusy, 1, 0) != 0) { WifiRequestComplete(req, STATUS_DEVICE_BUSY, wrote); return; }
        d->ScanHdr = h;
        WifiRequestComplete(req, STATUS_SUCCESS, wrote);
        WdfWorkItemEnqueue(d->ScanWork);
        return;
    default:
        Trace(d, "msg %u (0x%x) not supported, in %u out %u\n", id, id, inLen, outLen);
        WifiRequestComplete(req, STATUS_NOT_SUPPORTED, wrote);
        return;
    }
}

/* ---- data path ---- */
static void EvtTxAdvance(NETPACKETQUEUE q)
{
    QUEUECTX *qc = QCtx(q);
    DEVCTX *d = qc->Dev;
    NET_RING *pr = NetRingCollectionGetPacketRing(qc->Rings);
    NET_RING *fr = NetRingCollectionGetFragmentRing(qc->Rings);
    static UCHAR frame[2048];

    while (pr->BeginIndex != pr->EndIndex) {
        NET_PACKET *p = NetRingGetPacketAtIndex(pr, pr->BeginIndex);
        UINT32 fi = p->FragmentIndex;
        if (!p->Ignore) {
            ULONG len = 0;
            BOOLEAN ok = TRUE;
            for (UINT16 k = 0; k < p->FragmentCount; k++) {
                NET_FRAGMENT *f = NetRingGetFragmentAtIndex(fr, fi);
                auto va = NetExtensionGetFragmentVirtualAddress(&qc->Va, fi);
                if (len + f->ValidLength > sizeof(frame)) ok = FALSE;
                else RtlCopyMemory(frame + len, (UCHAR *)va->VirtualAddress + f->Offset, (size_t)f->ValidLength);
                len += (ULONG)f->ValidLength;
                fi = NetRingIncrementIndex(fr, fi);
            }
            if (ok && d->HaveIf && NT_SUCCESS(d->If.TxFrame(d->If.If.Context, frame, len))) d->TxFrames++;
        } else {
            for (UINT16 k = 0; k < p->FragmentCount; k++) fi = NetRingIncrementIndex(fr, fi);
        }
        fr->BeginIndex = fi;
        pr->BeginIndex = NetRingIncrementIndex(pr, pr->BeginIndex);
    }
}

static void EvtTxNotify(NETPACKETQUEUE, BOOLEAN) {}

static void EvtTxCancel(NETPACKETQUEUE q)
{
    QUEUECTX *qc = QCtx(q);
    NET_RING *pr = NetRingCollectionGetPacketRing(qc->Rings);
    NET_RING *fr = NetRingCollectionGetFragmentRing(qc->Rings);
    while (pr->BeginIndex != pr->EndIndex) {
        NetRingGetPacketAtIndex(pr, pr->BeginIndex)->Ignore = 1;
        pr->BeginIndex = NetRingIncrementIndex(pr, pr->BeginIndex);
    }
    fr->BeginIndex = fr->EndIndex;
}

static void EvtRxAdvance(NETPACKETQUEUE q)
{
    QUEUECTX *qc = QCtx(q);
    DEVCTX *d = qc->Dev;
    NET_RING *pr = NetRingCollectionGetPacketRing(qc->Rings);
    NET_RING *fr = NetRingCollectionGetFragmentRing(qc->Rings);
    KIRQL irql;

    KeAcquireSpinLock(&d->RxLock, &irql);
    while (d->RxTail != d->RxHead && pr->BeginIndex != pr->EndIndex && fr->BeginIndex != fr->EndIndex) {
        UINT32 fi = fr->BeginIndex;
        NET_FRAGMENT *f = NetRingGetFragmentAtIndex(fr, fi);
        auto va = NetExtensionGetFragmentVirtualAddress(&qc->Va, fi);
        ULONG len = d->Rx[d->RxTail].Len;
        if (len > f->Capacity) len = (ULONG)f->Capacity;
        RtlCopyMemory(va->VirtualAddress, d->Rx[d->RxTail].Data, len);
        f->Offset = 0;
        f->ValidLength = len;
        NET_PACKET *p = NetRingGetPacketAtIndex(pr, pr->BeginIndex);
        p->FragmentIndex = fi;
        p->FragmentCount = 1;
        p->Layout = {};
        p->Ignore = 0;
        fr->BeginIndex = NetRingIncrementIndex(fr, fi);
        pr->BeginIndex = NetRingIncrementIndex(pr, pr->BeginIndex);
        d->RxTail = (d->RxTail + 1) % RX_SLOTS;
    }
    KeReleaseSpinLock(&d->RxLock, irql);
}

static void EvtRxNotify(NETPACKETQUEUE q, BOOLEAN on)
{
    DEVCTX *d = QCtx(q)->Dev;
    InterlockedExchange(&d->RxNotify, on ? 1 : 0);
    if (on && d->RxTail != d->RxHead) {
        InterlockedExchange(&d->RxNotify, 0);
        NetRxQueueNotifyMoreReceivedPacketsAvailable(q);
    }
}

static void EvtRxCancel(NETPACKETQUEUE q)
{
    QUEUECTX *qc = QCtx(q);
    NET_RING *pr = NetRingCollectionGetPacketRing(qc->Rings);
    NET_RING *fr = NetRingCollectionGetFragmentRing(qc->Rings);
    while (pr->BeginIndex != pr->EndIndex) {
        NetRingGetPacketAtIndex(pr, pr->BeginIndex)->Ignore = 1;
        pr->BeginIndex = NetRingIncrementIndex(pr, pr->BeginIndex);
    }
    fr->BeginIndex = fr->EndIndex;
}

static void OnRx(void *cb, const unsigned char *frame, unsigned long len, long, long)
{
    DEVCTX *d = (DEVCTX *)cb;
    KIRQL irql;
    BOOLEAN notify = FALSE;
    NETPACKETQUEUE q = nullptr;
    if (len > RX_MAX) { InterlockedIncrement((LONG *)&d->RxDrop); return; }
    KeAcquireSpinLock(&d->RxLock, &irql);
    ULONG nx = (d->RxHead + 1) % RX_SLOTS;
    if (!d->RxQ || nx == d->RxTail) d->RxDrop++;
    else {
        d->Rx[d->RxHead].Len = (USHORT)len;
        RtlCopyMemory(d->Rx[d->RxHead].Data, frame, len);
        d->RxHead = nx;
        d->RxFrames++;
        /* take the handle and a rundown reference while RxLock proves the queue is alive;
           EvtDestroyRxQueue waits for the reference before the queue goes away */
        if (InterlockedExchange(&d->RxNotify, 0)) {
            if (ExAcquireRundownProtection(&d->RxRundown)) { q = d->RxQ; notify = TRUE; }
            else InterlockedExchange(&d->RxNotify, 1);
        }
    }
    KeReleaseSpinLock(&d->RxLock, irql);
    /* notified outside RxLock: the call may run EvtRxAdvance, which takes RxLock */
    if (notify) {
        NetRxQueueNotifyMoreReceivedPacketsAvailable(q);
        ExReleaseRundownProtection(&d->RxRundown);
    }
}

static void OnEvent(void *cb, unsigned long id, const unsigned char *, unsigned long len)
{
    DEVCTX *d = (DEVCTX *)cb;
    Trace(d, "fw event %x len %u\n", id, len);
    /* EVENT_LINK_LOST 3, EVENT_DEAUTHENTICATED 8, EVENT_DISASSOCIATED 9 (mwifiex fw.h) */
    if ((id == 3 || id == 8 || id == 9) && d->Connected) {
        d->Connected = FALSE;
        IndicateDisassoc(d, &d->PortHdr, id == 9 ? WDI_ASSOC_STATUS_PEER_DISASSOCIATED : WDI_ASSOC_STATUS_PEER_DEAUTHENTICATED);
    }
}

/* NetAdapterCx deletes the queues on every data path restart (adapter
   restart, radio toggle, power transitions): drop our handles first */
static void EvtDestroyTxQueue(WDFOBJECT o)
{
    DEVCTX *d = QCtx((NETPACKETQUEUE)o)->Dev;
    KIRQL irql;
    if (!d) return;
    KeAcquireSpinLock(&d->TxLock, &irql);
    if (d->TxQ == (NETPACKETQUEUE)o) d->TxQ = nullptr;
    KeReleaseSpinLock(&d->TxLock, irql);
}

static void EvtDestroyRxQueue(WDFOBJECT o)
{
    DEVCTX *d = QCtx((NETPACKETQUEUE)o)->Dev;
    KIRQL irql;
    if (!d) return;
    KeAcquireSpinLock(&d->RxLock, &irql);
    if (d->RxQ == (NETPACKETQUEUE)o) {
        d->RxQ = nullptr;
        d->RxHead = d->RxTail = 0;              /* drop frames buffered for the dead queue */
        InterlockedExchange(&d->RxNotify, 0);
    }
    KeReleaseSpinLock(&d->RxLock, irql);
    /* an OnRx that took the handle before we cleared it may still be notifying it */
    ExWaitForRundownProtectionRelease(&d->RxRundown);
}

static NTSTATUS EvtCreateTxQueue(NETADAPTER a, NETTXQUEUE_INIT *init)
{
    DEVCTX *d = AdCtx(a)->Dev;
    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, QUEUECTX);
    attr.EvtDestroyCallback = EvtDestroyTxQueue;
    NET_PACKET_QUEUE_CONFIG cfg;
    NET_PACKET_QUEUE_CONFIG_INIT(&cfg, EvtTxAdvance, EvtTxNotify, EvtTxCancel);
    NETPACKETQUEUE q;
    NTSTATUS st = NetTxQueueCreate(init, &attr, &cfg, &q);
    if (!NT_SUCCESS(st)) return st;
    QCtx(q)->Dev = d;
    QCtx(q)->Rings = NetTxQueueGetRingCollection(q);
    NET_EXTENSION_QUERY eq;
    NET_EXTENSION_QUERY_INIT(&eq, NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_NAME, NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_VERSION_1, NetExtensionTypeFragment);
    NetTxQueueGetExtension(q, &eq, &QCtx(q)->Va);
    KIRQL irql;
    KeAcquireSpinLock(&d->TxLock, &irql);
    d->TxQ = q;
    KeReleaseSpinLock(&d->TxLock, irql);
    return STATUS_SUCCESS;
}

static NTSTATUS EvtCreateRxQueue(NETADAPTER a, NETRXQUEUE_INIT *init)
{
    DEVCTX *d = AdCtx(a)->Dev;
    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, QUEUECTX);
    attr.EvtDestroyCallback = EvtDestroyRxQueue;
    NET_PACKET_QUEUE_CONFIG cfg;
    NET_PACKET_QUEUE_CONFIG_INIT(&cfg, EvtRxAdvance, EvtRxNotify, EvtRxCancel);
    NETPACKETQUEUE q;
    NTSTATUS st = NetRxQueueCreate(init, &attr, &cfg, &q);
    if (!NT_SUCCESS(st)) return st;
    QCtx(q)->Dev = d;
    QCtx(q)->Rings = NetRxQueueGetRingCollection(q);
    NET_EXTENSION_QUERY eq;
    NET_EXTENSION_QUERY_INIT(&eq, NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_NAME, NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_VERSION_1, NetExtensionTypeFragment);
    NetRxQueueGetExtension(q, &eq, &QCtx(q)->Va);
    /* the previous queue's destroy callback ran the rundown down; re-arm it before publishing */
    ExReInitializeRundownProtection(&d->RxRundown);
    KIRQL irql;
    KeAcquireSpinLock(&d->RxLock, &irql);
    d->RxHead = d->RxTail = 0;
    InterlockedExchange(&d->RxNotify, 0);
    d->RxQ = q;
    KeReleaseSpinLock(&d->RxLock, irql);
    return STATUS_SUCCESS;
}

static void EvtSetReceiveFilter(NETADAPTER, NETRECEIVEFILTER) {}

static NTSTATUS EvtCreateAdapter(WDFDEVICE dev, NETADAPTER_INIT *init)
{
    DEVCTX *d = Ctx(dev);
    if (WifiAdapterInitGetType(init) != WIFI_ADAPTER_EXTENSIBLE_STATION) return STATUS_NOT_SUPPORTED;

    NET_ADAPTER_DATAPATH_CALLBACKS dp;
    NET_ADAPTER_DATAPATH_CALLBACKS_INIT(&dp, EvtCreateTxQueue, EvtCreateRxQueue);
    NetAdapterInitSetDatapathCallbacks(init, &dp);

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, ADAPTERCTX);
    NETADAPTER a;
    NTSTATUS st = NetAdapterCreate(init, &attr, &a);
    if (!NT_SUCCESS(st)) { Trace(d, "NetAdapterCreate %x\n", st); return st; }
    st = WifiAdapterInitialize(a);
    if (!NT_SUCCESS(st)) { Trace(d, "WifiAdapterInitialize %x\n", st); return st; }
    AdCtx(a)->Dev = d;

    NET_ADAPTER_TX_CAPABILITIES tx;
    NET_ADAPTER_TX_CAPABILITIES_INIT(&tx, 1);
    NET_ADAPTER_RX_CAPABILITIES rx;
    NET_ADAPTER_RX_CAPABILITIES_INIT_SYSTEM_MANAGED(&rx, RX_MAX, 1);
    NetAdapterSetDataPathCapabilities(a, &tx, &rx);
    NET_ADAPTER_LINK_LAYER_CAPABILITIES ll;
    NET_ADAPTER_LINK_LAYER_CAPABILITIES_INIT(&ll, 433000000ULL, 433000000ULL);
    NetAdapterSetLinkLayerCapabilities(a, &ll);
    NetAdapterSetLinkLayerMtuSize(a, 1500);
    NET_ADAPTER_RECEIVE_FILTER_CAPABILITIES rf;
    NET_ADAPTER_RECEIVE_FILTER_CAPABILITIES_INIT(&rf, EvtSetReceiveFilter);
    rf.SupportedPacketFilters = NetPacketFilterFlagDirected | NetPacketFilterFlagMulticast | NetPacketFilterFlagAllMulticast | NetPacketFilterFlagBroadcast;
    rf.MaximumMulticastAddresses = 32;
    NetAdapterSetReceiveFilterCapabilities(a, &rf);
    NET_ADAPTER_LINK_LAYER_ADDRESS mac;
    NET_ADAPTER_LINK_LAYER_ADDRESS_INIT(&mac, 6, d->If.Mac);
    NetAdapterSetPermanentLinkLayerAddress(a, &mac);
    NetAdapterSetCurrentLinkLayerAddress(a, &mac);

    st = NetAdapterStart(a);
    Trace(d, "adapter port %u start %x\n", WifiAdapterGetPortId(a), st);
    if (NT_SUCCESS(st)) d->Adapter = a;
    return st;
}

static NTSTATUS EvtCreateWfd(WDFDEVICE, WIFIDIRECT_DEVICE_INIT *) { return STATUS_SUCCESS; }

/* ---- capabilities (shape from the WiFiCx sample's WifiIhvSetDeviceCapabilities) ---- */
static NTSTATUS SetCaps(DEVCTX *d)
{
    WIFI_DEVICE_CAPABILITIES dc;
    WIFI_DEVICE_CAPABILITIES_INIT(&dc);
    dc.HardwareRadioState = TRUE;
    dc.SoftwareRadioState = TRUE;
    RtlStringCbPrintfA((char *)dc.FirmwareVersion, sizeof(dc.FirmwareVersion), "%u.%u.%u.p%u",
                       (d->If.FwRelease >> 16) & 0xFF, (d->If.FwRelease >> 8) & 0xFF, d->If.FwRelease & 0xFF, d->If.FwRelease >> 24);
    dc.ActionFramesSupported = FALSE;
    dc.NumRxStreams = 2;
    dc.NumTxStreams = 2;
    dc.BluetoothCoexistenceSupport = WDI_BLUETOOTH_COEXISTENCE_PERFORMANCE_MAINTAINED;
    NTSTATUS st = WifiDeviceSetDeviceCapabilities(d->Device, &dc);
    if (!NT_SUCCESS(st)) { Trace(d, "device caps %x\n", st); return st; }

    WIFI_STATION_CAPABILITIES sc;
    WIFI_STATION_CAPABILITIES_INIT(&sc);
    sc.ScanSSIDListSize = 4;
    sc.DesiredSSIDListSize = 1;
    sc.PrivacyExemptionListSize = 1;
    sc.KeyMappingTableSize = 4;
    sc.DefaultKeyTableSize = 4;
    sc.WEPKeyValueMaxLength = 0x20;
    sc.MaxNumPerSTA = 4;
    static const DOT11_AUTH_CIPHER_PAIR uni[] = {
        { DOT11_AUTH_ALGO_80211_OPEN, DOT11_CIPHER_ALGO_NONE },
        { DOT11_AUTH_ALGO_RSNA_PSK, DOT11_CIPHER_ALGO_CCMP },
    };
    static const DOT11_AUTH_CIPHER_PAIR mgmt[] = {
        { DOT11_AUTH_ALGO_80211_OPEN, DOT11_CIPHER_ALGO_NONE },
    };
    sc.NumSupportedUnicastAlgorithms = ARRAYSIZE(uni);
    sc.UnicastAlgorithmsList = const_cast<PDOT11_AUTH_CIPHER_PAIR>(uni);
    sc.NumSupportedMulticastDataAlgorithms = ARRAYSIZE(uni);
    sc.MulticastDataAlgorithmsList = const_cast<PDOT11_AUTH_CIPHER_PAIR>(uni);
    sc.NumSupportedMulticastMgmtAlgorithms = ARRAYSIZE(mgmt);
    sc.MulticastMgmtAlgorithmsList = const_cast<PDOT11_AUTH_CIPHER_PAIR>(mgmt);
    static RSNA_AKM_SUITE akm[] = { rsna_akm_psk };
    sc.NumAkmsSupported = ARRAYSIZE(akm);
    sc.AkmsList = akm;
    st = WifiDeviceSetStationCapabilities(d->Device, &sc);
    if (!NT_SUCCESS(st)) { Trace(d, "station caps %x\n", st); return st; }

    static const WDI_PHY_TYPE phy24[] = { WDI_PHY_TYPE_ERP, WDI_PHY_TYPE_HT };
    static const WDI_PHY_TYPE phy5[] = { WDI_PHY_TYPE_OFDM, WDI_PHY_TYPE_HT, WDI_PHY_TYPE_VHT };
    static const WDI_CHANNEL_MAPPING_ENTRY ch24[] = {
        { 1, 2412 }, { 2, 2417 }, { 3, 2422 }, { 4, 2427 }, { 5, 2432 }, { 6, 2437 }, { 7, 2442 },
        { 8, 2447 }, { 9, 2452 }, { 10, 2457 }, { 11, 2462 }, { 12, 2467 }, { 13, 2472 },
    };
    static const WDI_CHANNEL_MAPPING_ENTRY ch5[] = {
        { 36, 5180 }, { 40, 5200 }, { 44, 5220 }, { 48, 5240 }, { 52, 5260 }, { 56, 5280 }, { 60, 5300 }, { 64, 5320 },
        { 100, 5500 }, { 104, 5520 }, { 108, 5540 }, { 112, 5560 }, { 116, 5580 }, { 120, 5600 }, { 124, 5620 },
        { 128, 5640 }, { 132, 5660 }, { 136, 5680 }, { 140, 5700 }, { 144, 5720 },
        { 149, 5745 }, { 153, 5765 }, { 157, 5785 }, { 161, 5805 }, { 165, 5825 },
    };
    static UINT32 w20 = 20;
    WIFI_BAND_INFO bi[2] = {};
    bi[0].BandID = WDI_BAND_ID_2400; bi[0].BandState = TRUE;
    bi[0].NumValidPhyTypes = ARRAYSIZE(phy24); bi[0].ValidPhyTypeList = const_cast<WDI_PHY_TYPE *>(phy24);
    bi[0].NumValidChannelTypes = ARRAYSIZE(ch24); bi[0].ValidChannelTypes = const_cast<WDI_CHANNEL_MAPPING_ENTRY *>(ch24);
    bi[0].NumChannelWidths = 1; bi[0].ChannelWidthList = &w20;
    bi[1].BandID = WDI_BAND_ID_5000; bi[1].BandState = TRUE;
    bi[1].NumValidPhyTypes = ARRAYSIZE(phy5); bi[1].ValidPhyTypeList = const_cast<WDI_PHY_TYPE *>(phy5);
    bi[1].NumValidChannelTypes = ARRAYSIZE(ch5); bi[1].ValidChannelTypes = const_cast<WDI_CHANNEL_MAPPING_ENTRY *>(ch5);
    bi[1].NumChannelWidths = 1; bi[1].ChannelWidthList = &w20;
    WIFI_BAND_CAPABILITIES bc;
    WIFI_BAND_CAPABILITIES_INIT(&bc);
    bc.NumBands = 2;
    bc.BandInfoList = bi;
    st = WifiDeviceSetBandCapabilities(d->Device, &bc);
    if (!NT_SUCCESS(st)) { Trace(d, "band caps %x\n", st); return st; }

    static const WDI_DATA_RATE_ENTRY erp[] = {
        { WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE, 2 }, { WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE, 4 },
        { WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE, 11 }, { WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE, 22 },
        { WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE, 12 }, { WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE, 108 },
    };
    static const WDI_DATA_RATE_ENTRY ofdm[] = {
        { WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE, 12 }, { WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE, 108 },
    };
    WIFI_PHY_INFO pi[4];
    RtlZeroMemory(pi, sizeof(pi));
    pi[0].PhyType = WDI_PHY_TYPE_ERP;  pi[0].NumberDataRateEntries = ARRAYSIZE(erp);  RtlCopyMemory(&pi[0].DataRateList, erp, sizeof(erp));
    pi[1].PhyType = WDI_PHY_TYPE_OFDM; pi[1].NumberDataRateEntries = ARRAYSIZE(ofdm); RtlCopyMemory(&pi[1].DataRateList, ofdm, sizeof(ofdm));
    pi[2].PhyType = WDI_PHY_TYPE_HT;   pi[2].NumberDataRateEntries = ARRAYSIZE(ofdm); RtlCopyMemory(&pi[2].DataRateList, ofdm, sizeof(ofdm));
    pi[3].PhyType = WDI_PHY_TYPE_VHT;  pi[3].NumberDataRateEntries = ARRAYSIZE(ofdm); RtlCopyMemory(&pi[3].DataRateList, ofdm, sizeof(ofdm));
    WIFI_PHY_CAPABILITIES pc;
    WIFI_PHY_CAPABILITIES_INIT(&pc);
    pc.NumPhyTypes = ARRAYSIZE(pi);
    pc.PhyInfoList = pi;
    st = WifiDeviceSetPhyCapabilities(d->Device, &pc);
    if (!NT_SUCCESS(st)) Trace(d, "phy caps %x\n", st);
    return st;
}

static NTSTATUS EvtPrepareHardware(WDFDEVICE dev, WDFCMRESLIST, WDFCMRESLIST)
{
    DEVCTX *d = Ctx(dev);
    NTSTATUS st = WdfFdoQueryForInterface(dev, &GUID_PS4SDIO_WLAN_INTERFACE, &d->If.If, sizeof(d->If), PS4SDIO_WLAN_IF_VERSION, nullptr);
    if (!NT_SUCCESS(st)) { Trace(d, "no ps4sdio interface %x\n", st); return st; }
    d->HaveIf = TRUE;
#ifndef PS4WLAN_DEBUG
    {   /* drop a "Trace" value an older (debug) build left in the device key */
        WDFKEY key;
        if (NT_SUCCESS(WdfDeviceOpenRegistryKey(dev, PLUGPLAY_REGKEY_DEVICE, KEY_WRITE, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
            DECLARE_CONST_UNICODE_STRING(name, L"Trace");
            WdfRegistryRemoveValue(key, &name);
            WdfRegistryClose(key);
        }
    }
#endif
    d->If.SetCallbacks(d->If.If.Context, d, OnRx, OnEvent);

    USHORT res = 0;
    UCHAR z = 0;
    Fw(d, 0x00A9, &z, 0, nullptr, 0, nullptr, &res);                  /* FUNC_INIT */
    Trace(d, "FUNC_INIT res %x\n", res);
    ULONG mac = 0x0001 | 0x0002 | 0x0010;                               /* MAC_CONTROL: RX on, TX on, Ethernet II */
    st = Fw(d, 0x0028, &mac, 4, nullptr, 0, nullptr, &res);
    Trace(d, "MAC_CONTROL %x res %x fw %u.%u.%u.p%u\n", st, res,
          (d->If.FwRelease >> 16) & 0xFF, (d->If.FwRelease >> 8) & 0xFF, d->If.FwRelease & 0xFF, d->If.FwRelease >> 24);
    d->RadioOn = 1;
    return SetCaps(d);
}

static NTSTATUS EvtReleaseHardware(WDFDEVICE dev, WDFCMRESLIST)
{
    DEVCTX *d = Ctx(dev);
    if (d->HaveIf) {
        d->If.SetCallbacks(d->If.If.Context, nullptr, nullptr, nullptr);
        d->If.If.InterfaceDereference(d->If.If.Context);
        d->HaveIf = FALSE;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS EvtDeviceAdd(WDFDRIVER, PWDFDEVICE_INIT init)
{
    NTSTATUS st = NetDeviceInitConfig(init);
    if (!NT_SUCCESS(st)) return st;
    st = WifiDeviceInitConfig(init);
    if (!NT_SUCCESS(st)) return st;

    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = EvtPrepareHardware;
    pnp.EvtDeviceReleaseHardware = EvtReleaseHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &pnp);

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, DEVCTX);
    WDFDEVICE dev;
    st = WdfDeviceCreate(&init, &attr, &dev);
    if (!NT_SUCCESS(st)) return st;

    WIFI_DEVICE_CONFIG wc;
    WIFI_DEVICE_CONFIG_INIT(&wc, WDI_VERSION_LATEST, EvtSendCommand, EvtCreateAdapter, EvtCreateWfd);
    st = WifiDeviceInitialize(dev, &wc);
    if (!NT_SUCCESS(st)) return st;

    DEVCTX *d = Ctx(dev);
    d->WdfTriageInfoPtr = WdfGetTriageInfo();
    d->Device = dev;
    d->Tlv.AllocationContext = 0;
    d->Tlv.PeerVersion = WifiDeviceGetOsWdiVersion(dev);
    KeInitializeSpinLock(&d->RxLock);
    KeInitializeSpinLock(&d->TxLock);
    KeInitializeSpinLock(&d->ScanLock);
    ExInitializeRundownProtection(&d->RxRundown);
#ifdef PS4WLAN_DEBUG
    ExInitializeFastMutex(&d->TraceLock);
#endif

    WDF_WORKITEM_CONFIG wcfg;
    WDF_WORKITEM_CONFIG_INIT(&wcfg, EvtScanWork);
    WDF_OBJECT_ATTRIBUTES wa;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&wa, WORKCTX);
    wa.ParentObject = dev;
    st = WdfWorkItemCreate(&wcfg, &wa, &d->ScanWork);
    if (!NT_SUCCESS(st)) return st;
    WorkCtx(d->ScanWork)->Device = dev;
    WDF_WORKITEM_CONFIG_INIT(&wcfg, EvtConnWork);
    st = WdfWorkItemCreate(&wcfg, &wa, &d->ConnWork);
    if (!NT_SUCCESS(st)) return st;
    WorkCtx(d->ConnWork)->Device = dev;
    return STATUS_SUCCESS;
}

extern "C" NTSTATUS DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING reg)
{
    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, EvtDeviceAdd);
    cfg.DriverPoolTag = TAG;
    return WdfDriverCreate(drv, reg, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}
