/*
 * ps4wdi.sys - WDI (Windows 10) miniport for the PS4's Marvell 88W8897
 * Wi-Fi, on the PS4SDIO\WLAN child of ps4sdio.sys.  Windows 11 uses the
 * WiFiCx client ps4wlan.sys instead; the firmware side is the same.
 *
 * WDI plumbing (registration, open/close, TAL data path handlers, frame
 * metadata in NBL->MiniportReserved[0], peers, indications) follows
 * Microsoft's WDI sample, Windows-driver-samples/network/wlan/WDI (MS-PL,
 * Copyright (c) Microsoft Corporation).  The firmware side (host commands,
 * scan response layout) follows Linux' mwifiex driver
 * (drivers/net/wireless/marvell/mwifiex, GPL-2.0): ideas only, own code.
 *
 * Data path: WDI hands 802.11 data frames (MAC header + LLC/SNAP) and wants
 * 802.11 MPDUs back; the firmware runs in Ethernet II mode, so frames are
 * converted both ways here.  The firmware encrypts and decrypts.
 */
#include <ndis.h>
#include <ntstrsafe.h>
#include <dot11wdi.h>
#include <wditypes.hpp>
#include "TlvGeneratorParser.hpp"
#include <initguid.h>
#include "../ps4sdio/ps4sdio_if.h"
#include "owe.h"

#define TAG 'dwP4'

void *operator new(size_t n) { return ExAllocatePoolWithTag(NonPagedPoolNx, n ? n : 1, TAG); }
void *operator new[](size_t n) { return ExAllocatePoolWithTag(NonPagedPoolNx, n ? n : 1, TAG); }
void operator delete(void *p) { if (p) ExFreePoolWithTag(p, TAG); }
void operator delete[](void *p) { if (p) ExFreePoolWithTag(p, TAG); }
void operator delete(void *p, size_t) { if (p) ExFreePoolWithTag(p, TAG); }
void operator delete[](void *p, size_t) { if (p) ExFreePoolWithTag(p, TAG); }
inline void *operator new(size_t, void *p) noexcept { return p; }
void *operator new(size_t n, size_t) { return ExAllocatePoolWithTag(NonPagedPoolNx, n ? n : 1, TAG); }
void *operator new[](size_t n, size_t) { return ExAllocatePoolWithTag(NonPagedPoolNx, n ? n : 1, TAG); }

/* same lld-link workarounds as ps4wlan.cpp: own load config, mem* routines, CFG dispatch thunk */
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
__asm__(".intel_syntax noprefix\n.text\n"
        ".globl memset\nmemset:\n  push rdi\n  mov rdi, rcx\n  mov r9, rcx\n  mov eax, edx\n  mov rcx, r8\n  rep stosb\n  mov rax, r9\n  pop rdi\n  ret\n"
        ".globl memcpy\nmemcpy:\n"
        ".globl memmove\nmemmove:\n  push rdi\n  push rsi\n  mov rax, rcx\n  mov rdi, rcx\n  mov rsi, rdx\n  mov rcx, r8\n"
        "  cmp rdi, rsi\n  jbe 1f\n  lea r9, [rsi + rcx]\n  cmp rdi, r9\n  jae 1f\n"
        "  lea rsi, [rsi + rcx - 1]\n  lea rdi, [rdi + rcx - 1]\n  std\n  rep movsb\n  cld\n  jmp 2f\n"
        "1:\n  rep movsb\n2:\n  pop rsi\n  pop rdi\n  ret\n"
        ".att_syntax prefix\n");
/* CFG is off (/guard:no): nothing compiled here calls this; it only satisfies references from
   prebuilt WDK libraries.  Turning CFG on needs a full IMAGE_LOAD_CONFIG_DIRECTORY64 (GuardCFCheckFunctionPointer,
   GuardCFDispatchFunctionPointer -> __guard_dispatch_icall_fptr, GuardCFFunctionTable/Count, GuardFlags)
   that the kernel loader patches, instead of the truncated PS4_LOAD_CONFIG above and this stub. */
__asm__(".text\n.globl _guard_dispatch_icall\n_guard_dispatch_icall:\n  .byte 0xFF, 0xE0\n");   /* jmp rax */

/* ------------------------------------------------------------------ */

#define SCAN_MAX   64
#define GROUP_PEER 0
#define AP_PEER    1
#define RX_MAX_Q   256

struct ScanEntry {
    UCHAR Bssid[6];
    UCHAR Channel;
    INT32 Rssi;
    USHORT BodyLen;              /* timestamp + interval + capability + IEs */
    UCHAR Body[600];
    BOOLEAN Owe;                 /* RSN with AKM 18 only: shown to the OS as open */
    USHORT OsLen;
    UCHAR OsBody[600];
};

enum JOBKIND { JOB_OID, JOB_TX, JOB_EAPOL, JOB_FWEVENT };
struct JOB {
    LIST_ENTRY Link;
    JOBKIND Kind;
    PNDIS_OID_REQUEST Req;
    PNET_BUFFER_LIST Nbl;
    ULONG Len;
    UCHAR Data[1];
};

struct RXBUF { PMDL Mdl; ULONG Len; UCHAR Data[1]; };

struct ADAPTER {
    NDIS_HANDLE Mp;
    PDEVICE_OBJECT Pdo, Next;
    NDIS_WDI_INIT_PARAMETERS Init;
    TLV_CONTEXT Tlv;
    PS4SDIO_WLAN_IF If;
    BOOLEAN HaveIf;
    UCHAR RadioOn;
    UCHAR Mac[6];
    /* worker */
    KSPIN_LOCK JobLock;
    LIST_ENTRY Jobs;
    KEVENT JobEvent;
    PKTHREAD Thread;
    volatile LONG Stop;
    /* data path */
    NDIS_HANDLE Dp;
    NDIS_WDI_DATA_API Api;
    NDIS_HANDLE NblPool;
    BOOLEAN DpUp;
    KSPIN_LOCK RxLock;
    PNET_BUFFER_LIST RxHead, RxTail;
    ULONG RxCount;
    BOOLEAN RxPaused, RxStopped;
    WDI_PORT_ID StaPort;
    BOOLEAN GroupPeer, ApPeer;
    /* scan */
    WDI_MESSAGE_HEADER ScanHdr;
    ULONG ScanCount;
    ScanEntry Scan[SCAN_MAX];
    /* connect */
    UCHAR ConnBssid[6], ConnSsid[32], ConnSsidLen, ConnChannel;
    WDI_AUTH_ALGORITHM ConnAuth;
    WDI_CIPHER_ALGORITHM ConnUni, ConnMc;
    USHORT ConnBodyLen;
    UCHAR ConnBody[600];
    BOOLEAN Connected;
    UCHAR Peer[6];
    USHORT AssocReqLen, AssocRspLen;
    UCHAR AssocReq[300], AssocRsp[600];
    WDI_MESSAGE_HEADER PortHdr;
    /* OWE (owe.h) */
    BOOLEAN ConnOwe, BaTx, ConnHt, ConnVht, Conn40;
    ULONG BaTxAt;
    OWE Owe;
    KEVENT EapolEvt;
    volatile LONG HsActive;
    KSPIN_LOCK EapolLock;        /* EapolBuf/EapolLen: written by OnRx (ps4sdio thread) */
    ULONG EapolLen;
    UCHAR EapolBuf[600];
    ULONG EapolPrivLen;          /* worker thread only: the handshake's private copy */
    UCHAR EapolPriv[600];
    UCHAR EapolTx[600];          /* worker thread only: M2/M4/group msg 2 */
#ifdef PS4WDI_DEBUG
    /* trace (registry value "Trace" of the device key); debug builds only */
    KSPIN_LOCK TLock;
    char Trace[8000];
    ULONG TraceLen, TraceSaved;
#endif
    ULONG RxFrames, TxFrames, RxDrop, TxDrop;
};

static NDIS_HANDLE gDriver;

#ifdef PS4WDI_DEBUG
static void Tr(ADAPTER *a, const char *fmt, ...)
{
    va_list v; char *end = nullptr; size_t rem = 0; KIRQL q;
    va_start(v, fmt);
    KeAcquireSpinLock(&a->TLock, &q);
    if (a->TraceLen > sizeof(a->Trace) - 300) { a->TraceLen = 0; a->TraceSaved = (ULONG)-1; }
    if (NT_SUCCESS(RtlStringCbPrintfExA(a->Trace + a->TraceLen, sizeof(a->Trace) - a->TraceLen, &end, &rem, 0, "%6u ",
                                        (ULONG)((KeQueryInterruptTime() / 10000) % 1000000))))
        a->TraceLen = (ULONG)(sizeof(a->Trace) - rem);
    if (NT_SUCCESS(RtlStringCbVPrintfExA(a->Trace + a->TraceLen, sizeof(a->Trace) - a->TraceLen, &end, &rem, 0, fmt, v)))
        a->TraceLen = (ULONG)(sizeof(a->Trace) - rem);
    KeReleaseSpinLock(&a->TLock, q);
    va_end(v);
}

static void TrSave(ADAPTER *a)
{
    static char copy[sizeof(((ADAPTER *)0)->Trace) + 1];
    KIRQL q;
    HANDLE k;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL || !a->Pdo || a->TraceSaved == a->TraceLen) return;
    KeAcquireSpinLock(&a->TLock, &q);
    RtlCopyMemory(copy, a->Trace, a->TraceLen); copy[a->TraceLen] = 0;
    a->TraceSaved = a->TraceLen;
    KeReleaseSpinLock(&a->TLock, q);
    if (NT_SUCCESS(IoOpenDeviceRegistryKey(a->Pdo, PLUGPLAY_REGKEY_DEVICE, KEY_WRITE, &k))) {
        UNICODE_STRING n = RTL_CONSTANT_STRING(L"Trace"), u; ANSI_STRING s;
        RtlInitAnsiString(&s, copy);
        if (NT_SUCCESS(RtlAnsiStringToUnicodeString(&u, &s, TRUE))) {
            ZwSetValueKey(k, &n, 0, REG_SZ, u.Buffer, u.Length + sizeof(WCHAR));
            RtlFreeUnicodeString(&u);
        }
        ZwClose(k);
    }
}
#else
/* release: no trace buffer and nothing persisted (peer MACs, firmware results, key ids) */
static inline void Tr(ADAPTER *, const char *, ...) {}
static inline void TrSave(ADAPTER *) {}
#endif

static NTSTATUS Fw(ADAPTER *a, USHORT id, const void *pl, USHORT plen, void *resp, ULONG cap, ULONG *rlen, USHORT *result)
{
    USHORT res = 0;
    ULONG n = 0;
    NTSTATUS st;
    if (!a->HaveIf) return STATUS_DEVICE_NOT_READY;
    st = a->If.HostCmd(a->If.If.Context, id, (const UCHAR *)pl, plen, (UCHAR *)resp, cap, &n, &res);
    if (rlen) *rlen = n;
    if (result) *result = res;
    if (NT_SUCCESS(st) && res && !result) st = STATUS_UNSUCCESSFUL;
    return st;
}

/* ---- indications (WDI sample: wdi_UnsolicitedIndication) ---- */
static void Indicate(ADAPTER *a, UINT16 msg, const WDI_MESSAGE_HEADER *orig, UINT32 transaction, NDIS_STATUS status,
                     const UINT8 *tlv, ULONG tlvLen, PVOID requestId = nullptr)
{
    ULONG size = sizeof(WDI_MESSAGE_HEADER) + tlvLen;
    UINT8 *buf = (UINT8 *)ExAllocatePoolWithTag(NonPagedPoolNx, size, TAG);
    if (!buf) return;
    RtlZeroMemory(buf, size);
    auto h = (WDI_MESSAGE_HEADER *)buf;
    h->PortId = orig ? orig->PortId : WDI_PORT_ANY;
    if (orig) h->IhvSpecificId = orig->IhvSpecificId;
    h->Status = status;
    h->TransactionId = transaction;
    if (tlvLen) RtlCopyMemory(buf + sizeof(WDI_MESSAGE_HEADER), tlv, tlvLen);
    NDIS_STATUS_INDICATION si;
    RtlZeroMemory(&si, sizeof(si));
    si.Header.Type = NDIS_OBJECT_TYPE_STATUS_INDICATION;
    si.Header.Revision = NDIS_STATUS_INDICATION_REVISION_1;
    si.Header.Size = NDIS_SIZEOF_STATUS_INDICATION_REVISION_1;
    si.SourceHandle = a->Mp;
    si.RequestId = requestId;
    si.StatusCode = WDI_DEFINE_INDICATION(msg);
    si.StatusBuffer = buf;
    si.StatusBufferSize = size;
    NdisMIndicateStatusEx(a->Mp, &si);
    ExFreePoolWithTag(buf, TAG);
}

static void M4(ADAPTER *a, UINT16 msg, const WDI_MESSAGE_HEADER *orig, NDIS_STATUS status, const UINT8 *tlv = nullptr, ULONG tlvLen = 0)
{
    Indicate(a, msg, orig, orig->TransactionId, status, tlv, tlvLen);
}

/* ---- peers (WDI sample: WDI_AddGroupPeer / WDI_AddDatapathPeer) ---- */
static void PeerCreate(ADAPTER *a, WDI_PEER_ID id, const UCHAR *mac)
{
    WDI_MAC_ADDRESS m;
    RtlCopyMemory(m.Address, mac, 6);
    if (a->DpUp) a->Api.PeerCreateIndication(a->Dp, a->StaPort, id, m);
    Tr(a, "peer %u create %02x:%02x:%02x:%02x:%02x:%02x\n", id, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

static void PeerDelete(ADAPTER *a, WDI_PEER_ID id)
{
    NDIS_STATUS s = NDIS_STATUS_SUCCESS;
    if (a->DpUp) a->Api.PeerDeleteIndication(a->Dp, a->StaPort, id, &s);
    Tr(a, "peer %u delete -> %x\n", id, s);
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

/* the AP's RSN element: group cipher, whether its only AKM is OWE (18), capabilities */
static BOOLEAN RsnInfo(const UCHAR *ie, UCHAR group[4], BOOLEAN *oweOnly, USHORT *caps)
{
    ULONG n = ie[1], p = 2;
    const UCHAR *b = ie + 2;
    *oweOnly = FALSE; *caps = 0;
    if (n < 8) return FALSE;
    RtlCopyMemory(group, b + p, 4); p += 4;
    ULONG pc = b[p] | (b[p + 1] << 8); p += 2 + 4 * pc;
    if (p + 2 > n) return FALSE;
    ULONG ac = b[p] | (b[p + 1] << 8); p += 2;
    if (p + 4 * ac > n) return FALSE;
    BOOLEAN owe = FALSE, other = FALSE;
    for (ULONG i = 0; i < ac; i++, p += 4) {
        if (b[p] == 0x00 && b[p + 1] == 0x0F && b[p + 2] == 0xAC && b[p + 3] == 18) owe = TRUE; else other = TRUE;
    }
    if (p + 2 <= n) *caps = (USHORT)(b[p] | (b[p + 1] << 8));
    *oweOnly = owe && !other;
    return TRUE;
}

static const UCHAR *FindIe(const UCHAR *ies, ULONG len, UCHAR id);

/* what the OS gets: an OWE BSS without its RSN element and privacy bit */
static void OsView(ScanEntry *e)
{
    e->Owe = FALSE;
    RtlCopyMemory(e->OsBody, e->Body, e->BodyLen);
    e->OsLen = e->BodyLen;
    if (e->BodyLen < 12) return;
    const UCHAR *rsn = FindIe(e->Body + 12, e->BodyLen - 12, 48);
    UCHAR g[4]; BOOLEAN owe; USHORT caps;
    if (!rsn || !RsnInfo(rsn, g, &owe, &caps) || !owe) return;
    e->Owe = TRUE;
    ULONG off = (ULONG)(rsn - e->Body), cut = 2 + rsn[1];
    RtlCopyMemory(e->OsBody, e->Body, off);
    RtlCopyMemory(e->OsBody + off, e->Body + off + cut, e->BodyLen - off - cut);
    e->OsLen = (USHORT)(e->BodyLen - cut);
    e->OsBody[10] &= ~0x10;                                          /* capability: privacy */
}

static void ScanBatch(ADAPTER *a, const UCHAR *ch, ULONG nch, UCHAR band)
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
    if (!NT_SUCCESS(Fw(a, 0x0006, pl, (USHORT)(11 + nch * 7), r, sizeof(r), &n, &res)) || res || n < 3) return;
    left = r[0] | (r[1] << 8);
    off = 3;
    for (i = 0; i < r[2] && off + 2 <= 3 + left && off + 2 <= n; i++) {
        ULONG sz = r[off] | (r[off + 1] << 8);
        UCHAR *b = r + off + 2;
        if (sz < 7 + 12 || off + 2 + sz > n) break;
        if (a->ScanCount < SCAN_MAX) {
            ScanEntry *e = &a->Scan[a->ScanCount];
            ULONG body = sz - 7;
            if (body > sizeof(e->Body)) body = sizeof(e->Body);
            RtlCopyMemory(e->Bssid, b, 6);
            e->Rssi = -(INT32)b[6];
            e->BodyLen = (USHORT)body;
            RtlCopyMemory(e->Body, b + 7, body);
            e->Channel = IeChannel(e->Body + 12, body - 12);
            OsView(e);
            if (!e->Channel) e->Channel = nch == 1 ? ch[0] : 0;
            a->ScanCount++;
        }
        off += 2 + sz;
    }
}

static void IndicateBss(ADAPTER *a, ULONG from, ULONG to)
{
    if (to <= from) return;
    auto *list = new WDI_BSS_ENTRY_CONTAINER[to - from];
    if (!list) return;
    for (ULONG i = from; i < to; i++) {
        ScanEntry *e = &a->Scan[i];
        WDI_BSS_ENTRY_CONTAINER *c = &list[i - from];
        RtlCopyMemory(c->BSSID.Address, e->Bssid, 6);
        c->Optional.ProbeResponseFrame_IsPresent = 1;
        c->ProbeResponseFrame.ElementCount = e->OsLen;
        c->ProbeResponseFrame.pElements = e->OsBody;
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
    NDIS_STATUS ns = GenerateWdiIndicationBssEntryList(&p, 0, &a->Tlv, &outLen, &out);
    if (ns == NDIS_STATUS_SUCCESS) {
        Indicate(a, WDI_INDICATION_BSS_ENTRY_LIST, &a->ScanHdr, 0, NDIS_STATUS_SUCCESS, out, outLen);
        FreeGenerated(out);
    } else Tr(a, "BSS list generate failed %x\n", ns);
    for (ULONG i = 0; i < to - from; i++) { list[i].ProbeResponseFrame.pElements = nullptr; list[i].ProbeResponseFrame.ElementCount = 0; }
    p.DeviceDescriptor.pElements = nullptr;
    p.DeviceDescriptor.ElementCount = 0;
    delete[] list;
}

static void DoScan(ADAPTER *a)
{
    static const UCHAR g[] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13 };
    static const UCHAR f[] = { 36, 40, 44, 48, 52, 56, 60, 64, 100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144, 149, 153, 157, 161, 165 };
    ULONG t0 = (ULONG)(KeQueryInterruptTime() / 10000);
    a->ScanCount = 0;
    for (ULONG i = 0; i < sizeof(g); i += 4) {
        ULONG before = a->ScanCount;
        ScanBatch(a, g + i, min(4, (ULONG)sizeof(g) - i), 0);
        IndicateBss(a, before, a->ScanCount);
    }
    for (ULONG i = 0; i < sizeof(f); i += 4) {
        ULONG before = a->ScanCount;
        ScanBatch(a, f + i, min(4, (ULONG)sizeof(f) - i), 1);
        IndicateBss(a, before, a->ScanCount);
    }
    ULONG owe = 0;
    for (ULONG i = 0; i < a->ScanCount; i++) if (a->Scan[i].Owe) owe++;
    Tr(a, "scan: %u BSS (%u OWE) in %u ms\n", a->ScanCount, owe, (ULONG)(KeQueryInterruptTime() / 10000) - t0);
    M4(a, WDI_INDICATION_SCAN_COMPLETE, &a->ScanHdr, NDIS_STATUS_SUCCESS);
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

static void IndicateDisassoc(ADAPTER *a, const WDI_MESSAGE_HEADER *h, WDI_ASSOC_STATUS why)
{
    WDI_INDICATION_DISASSOCIATION_PARAMETERS p;
    RtlCopyMemory(p.DisconnectIndicationParameters.MacAddress.Address, a->Peer, 6);
    p.DisconnectIndicationParameters.DisassociationWABIReason = why;
    UINT8 *out = nullptr; ULONG ol = 0;
    if (GenerateWdiIndicationDisassociation(&p, 0, &a->Tlv, &ol, &out) == NDIS_STATUS_SUCCESS) {
        Indicate(a, WDI_INDICATION_DISASSOCIATION, h, 0, NDIS_STATUS_SUCCESS, out, ol);
        FreeGenerated(out);
    }
}

static NTSTATUS Associate(ADAPTER *a)
{
    static UCHAR pl[512], r[1024];
    const UCHAR *ies = a->ConnBody + 12;
    ULONG iesLen = a->ConnBodyLen > 12 ? a->ConnBodyLen - 12 : 0;
    UCHAR rates[16], nr = 0, rsn[64], rsnLen = 0;
    const UCHAR *ie;
    BOOLEAN wpa2 = a->ConnAuth == WDI_AUTH_ALGO_RSNA_PSK;

    if ((ie = FindIe(ies, iesLen, 1)) != nullptr) for (UCHAR i = 0; i < ie[1] && nr < 14; i++) rates[nr++] = ie[2 + i];
    if ((ie = FindIe(ies, iesLen, 50)) != nullptr) for (UCHAR i = 0; i < ie[1] && nr < 14; i++) rates[nr++] = ie[2 + i];
    if (a->ConnOwe) {
        /* RSN: AP's group cipher, CCMP, AKM 18; MFP capable (required if the AP requires it) */
        const UCHAR *ap = FindIe(ies, iesLen, 48);
        UCHAR g[4] = { 0x00, 0x0F, 0xAC, 0x04 }; BOOLEAN owe; USHORT apCaps = 0;
        if (ap) RsnInfo(ap, g, &owe, &apCaps);
        static const UCHAR ccmp[4] = { 0x00, 0x0F, 0xAC, 0x04 }, akm[4] = { 0x00, 0x0F, 0xAC, 18 }, bip[4] = { 0x00, 0x0F, 0xAC, 0x06 };
        USHORT caps = 0x0080 | (apCaps & 0x0040);
        a->Owe.Mfp = (apCaps & 0x0080) != 0;
        if (!a->Owe.Mfp) caps = 0;
        rsn[rsnLen++] = 1; rsn[rsnLen++] = 0;
        RtlCopyMemory(rsn + rsnLen, g, 4); rsnLen += 4;
        rsn[rsnLen++] = 1; rsn[rsnLen++] = 0; RtlCopyMemory(rsn + rsnLen, ccmp, 4); rsnLen += 4;
        rsn[rsnLen++] = 1; rsn[rsnLen++] = 0; RtlCopyMemory(rsn + rsnLen, akm, 4); rsnLen += 4;
        rsn[rsnLen++] = (UCHAR)caps; rsn[rsnLen++] = (UCHAR)(caps >> 8);
        if (a->Owe.Mfp) { rsn[rsnLen++] = 0; rsn[rsnLen++] = 0; RtlCopyMemory(rsn + rsnLen, bip, 4); rsnLen += 4; }
        a->Owe.Rsn[0] = 48; a->Owe.Rsn[1] = rsnLen; RtlCopyMemory(a->Owe.Rsn + 2, rsn, rsnLen); a->Owe.RsnLen = (UCHAR)(2 + rsnLen);
        NTSTATUS ks = OweKeyPair(&a->Owe);
        if (!NT_SUCCESS(ks)) { Tr(a, "OWE key pair %x\n", ks); return ks; }
    } else if (wpa2) {
        /* RSN IE: our pairwise CCMP + PSK, the AP's group cipher */
        static const UCHAR ccmp[4] = { 0x00, 0x0F, 0xAC, 0x04 }, psk[4] = { 0x00, 0x0F, 0xAC, 0x02 };
        const UCHAR *ap = FindIe(ies, iesLen, 48);
        rsn[rsnLen++] = 1; rsn[rsnLen++] = 0;
        if (ap && ap[1] >= 6) RtlCopyMemory(rsn + rsnLen, ap + 4, 4); else RtlCopyMemory(rsn + rsnLen, ccmp, 4);
        rsnLen += 4;
        rsn[rsnLen++] = 1; rsn[rsnLen++] = 0; RtlCopyMemory(rsn + rsnLen, ccmp, 4); rsnLen += 4;
        rsn[rsnLen++] = 1; rsn[rsnLen++] = 0; RtlCopyMemory(rsn + rsnLen, psk, 4); rsnLen += 4;
        rsn[rsnLen++] = 0; rsn[rsnLen++] = 0;
    }

    USHORT cap = (USHORT)(a->ConnBody[10] | (a->ConnBody[11] << 8));
    cap &= ~(0x8000 | 0x4000 | 0x1000 | 0x0800 | 0x0200);           /* mwifiex CAPINFO_MASK */
    UCHAR *p = pl;
    RtlCopyMemory(p, a->ConnBssid, 6); p += 6;
    p[0] = (UCHAR)cap; p[1] = (UCHAR)(cap >> 8); p += 2;
    p[0] = 10; p[1] = 0; p += 2;                                     /* listen interval */
    p[0] = a->ConnBody[8]; p[1] = a->ConnBody[9]; p += 2;           /* beacon period */
    *p++ = 0;                                                        /* DTIM */
    p = Tlv(p, 0, a->ConnSsid, a->ConnSsidLen);
    p = Tlv(p, 3, &a->ConnChannel, 1);
    p = Tlv(p, 4, nullptr, 6);
    p = Tlv(p, 1, rates, nr);
    USHORT open = 0;
    p = Tlv(p, 0x011F, &open, 2);
    UCHAR ch[7] = { (UCHAR)(a->ConnChannel > 14 ? 1 : 0), a->ConnChannel, 0, 0, 0, 0, 0 };
    const UCHAR *htc = FindIe(ies, iesLen, 45), *hto = FindIe(ies, iesLen, 61);
    const UCHAR *vhc = FindIe(ies, iesLen, 191), *vho = FindIe(ies, iesLen, 192);
    BOOLEAN ht = htc && hto && hto[1] >= 22 && (a->If.HtCap & (1u << 17 | 1u << 23));
    if (ht && (hto[3] & 0x04)) ch[0] |= (UCHAR)((hto[3] & 0x03) << 4);   /* secondary channel offset (40 MHz) */
    p = Tlv(p, 0x0101, ch, 7);
    if (rsnLen) p = Tlv(p, 48, rsn, rsnLen);
    if (ht) {
        /* HT capabilities from the chip's 11n capability word (mwifiex_fill_cap_info), 2 streams */
        ULONG hw = a->If.HtCap;
        UCHAR hc[26];
        RtlZeroMemory(hc, sizeof(hc));
        USHORT ci = 0;
        ci |= 0x000C;                                                     /* SM power save off */
        if (hw & (1u << 22)) ci |= 0x0001;                                 /* LDPC */
        if ((hw & (1u << 17)) && (hto[3] & 0x04)) ci |= 0x0002 | 0x1000;    /* 20/40, DSSS/CCK in 40 */
        if (hw & (1u << 29)) ci |= 0x0010;                                 /* greenfield */
        if (hw & (1u << 23)) ci |= 0x0020;                                 /* SGI 20 */
        if (hw & (1u << 24)) ci |= 0x0040;                                 /* SGI 40 */
        if (hw & (1u << 25)) ci |= 0x0080;                                 /* TX STBC */
        if (hw & (1u << 26)) ci |= 0x0100;                                 /* RX STBC, 1 stream */
        hc[0] = (UCHAR)ci; hc[1] = (UCHAR)(ci >> 8);
        hc[2] = 0x03 | (0x05 << 2);                                       /* 64 KiB A-MPDU, 4 us density */
        hc[3] = 0xFF; hc[4] = 0xFF;                                       /* MCS 0-15 */
        if (ci & 0x0002) hc[7] = 0x01;                                    /* MCS 32 */
        hc[15] = 0x01;                                                    /* TX MCS set defined */
        p = Tlv(p, 45, hc, sizeof(hc));
        p = Tlv(p, 61, hto + 2, 22);
        if (vhc && vho && vho[1] >= 5 && a->ConnChannel > 14 && a->If.VhtCap) {
            UCHAR vc[12];
            ULONG vci = a->If.VhtCap & 0x038017F3;                         /* no beamformer, no 160 MHz */
            RtlCopyMemory(vc, &vci, 4);
            vc[4] = 0xFA; vc[5] = 0xFF; vc[6] = 0; vc[7] = 0;              /* RX: 2 streams MCS 0-9 */
            vc[8] = 0xFA; vc[9] = 0xFF; vc[10] = 0; vc[11] = 0;            /* TX: same */
            p = Tlv(p, 191, vc, sizeof(vc));
            p = Tlv(p, 192, vho + 2, 5);
        }
    }
    if (a->ConnOwe) {
        /* OWE Diffie-Hellman Parameter element, as a pass-through TLV (mwifiex TLV_TYPE_PASSTHROUGH) */
        UCHAR dh[37] = { 0xFF, 35, 32, 19, 0 };
        RtlCopyMemory(dh + 5, a->Owe.Pub, 32);
        p = Tlv(p, 0x010A, dh, sizeof(dh));
    }

    /* the association request body as the AP sees it, for the OS' 4-way handshake */
    UCHAR *q = a->AssocReq;
    q[0] = (UCHAR)cap; q[1] = (UCHAR)(cap >> 8); q[2] = 10; q[3] = 0; q += 4;
    *q++ = 0; *q++ = a->ConnSsidLen; RtlCopyMemory(q, a->ConnSsid, a->ConnSsidLen); q += a->ConnSsidLen;
    UCHAR n1 = nr > 8 ? 8 : nr;
    *q++ = 1; *q++ = n1; RtlCopyMemory(q, rates, n1); q += n1;
    if (nr > n1) { *q++ = 50; *q++ = (UCHAR)(nr - n1); RtlCopyMemory(q, rates + n1, nr - n1); q += nr - n1; }
    if (rsnLen && !a->ConnOwe) { *q++ = 48; *q++ = rsnLen; RtlCopyMemory(q, rsn, rsnLen); q += rsnLen; }
    a->AssocReqLen = (USHORT)(q - a->AssocReq);

    ULONG n = 0;
    USHORT res = 0;
    NTSTATUS st = Fw(a, 0x0012, pl, (USHORT)(p - pl), r, sizeof(r), &n, &res);
    USHORT status = n >= 6 ? (USHORT)(r[2] | (r[3] << 8)) : 0xFFFF;
    a->ConnHt = ht; a->ConnVht = ht && vhc && vho && vho[1] >= 5 && a->ConnChannel > 14 && a->If.VhtCap;
    a->Conn40 = ht && (hto[3] & 0x04) && (a->If.HtCap & (1u << 17));
    Tr(a, "ASSOCIATE ch %u%s%s %s -> %x res %x status %x (cap/err %x) len %u\n", a->ConnChannel, ht ? " HT" : "", (ht && vhc && vho && a->ConnChannel > 14) ? " VHT" : "", a->ConnOwe ? "owe" : wpa2 ? "wpa2" : "open",
       st, res, status, n >= 2 ? r[0] | (r[1] << 8) : 0, n);
    if (!NT_SUCCESS(st) || res || status) return STATUS_UNSUCCESSFUL;
    a->AssocRspLen = (USHORT)min(n, (ULONG)sizeof(a->AssocRsp));
    RtlCopyMemory(a->AssocRsp, r, a->AssocRspLen);
    return STATUS_SUCCESS;
}

static NTSTATUS OweHandshake(ADAPTER *a);
static void Deauth(ADAPTER *a);
static void OweReset(ADAPTER *a);
static void DoConnect(ADAPTER *a, const WDI_MESSAGE_HEADER *h)
{
    OweReset(a);                                /* nothing from an earlier connection survives */
    if (a->ConnOwe) { KeClearEvent(&a->EapolEvt); InterlockedExchange(&a->HsActive, 1); }
    NTSTATUS st = Associate(a);
    if (NT_SUCCESS(st) && a->ConnOwe) {
        RtlCopyMemory(a->Peer, a->ConnBssid, 6);
        st = OweHandshake(a);
        if (!NT_SUCCESS(st)) Deauth(a);
    }
    InterlockedExchange(&a->HsActive, 0);
    if (!NT_SUCCESS(st)) OweReset(a);
    if (!NT_SUCCESS(st)) {
        /* the OS waits for a result per candidate: report the failure, the task itself completes */
        WDI_INDICATION_ASSOCIATION_RESULT_LIST list;
        auto *c = new WDI_ASSOCIATION_RESULT_CONTAINER[1];
        RtlCopyMemory(c->BSSID.Address, a->ConnBssid, 6);
        auto &rp = c->AssociationResultParameters;
        rp.AssociationStatus = WDI_ASSOC_STATUS_FAILURE;
        rp.AuthAlgorithm = a->ConnAuth;
        rp.UnicastCipherAlgorithm = a->ConnUni;
        rp.MulticastDataCipherAlgorithm = a->ConnMc;
        rp.MulticastMgmtCipherAlgorithm = WDI_CIPHER_ALGO_NONE;
        rp.DSInfo = WDI_DS_UNKNOWN;
        rp.BandID = a->ConnChannel > 14 ? WDI_BAND_ID_5000 : WDI_BAND_ID_2400;
        static WDI_PHY_TYPE fphy[1];
        fphy[0] = a->ConnChannel > 14 ? WDI_PHY_TYPE_OFDM : WDI_PHY_TYPE_ERP;
        c->ActivePhyTypeList.ElementCount = 1; c->ActivePhyTypeList.pElements = fphy;
        list.AssociationResults.ElementCount = 1;
        list.AssociationResults.pElements = c;
        list.AssociationResults.MemoryInternallyAllocated = false;
        UINT8 *out = nullptr; ULONG ol = 0;
        NDIS_STATUS ns = GenerateWdiIndicationAssociationResult(&list, 0, &a->Tlv, &ol, &out);
        if (ns == NDIS_STATUS_SUCCESS) { Indicate(a, WDI_INDICATION_ASSOCIATION_RESULT, h, 0, NDIS_STATUS_SUCCESS, out, ol); FreeGenerated(out); }
        else Tr(a, "assoc fail result generate %x\n", ns);
        c->ActivePhyTypeList.pElements = nullptr; c->ActivePhyTypeList.ElementCount = 0;
        list.AssociationResults.pElements = nullptr; list.AssociationResults.ElementCount = 0;
        delete[] c;
        M4(a, WDI_INDICATION_CONNECT_COMPLETE, h, NDIS_STATUS_SUCCESS);
        return;
    }
    {
        RtlCopyMemory(a->Peer, a->ConnBssid, 6);
        if (a->ApPeer) PeerDelete(a, AP_PEER);
        PeerCreate(a, AP_PEER, a->Peer);
        a->ApPeer = TRUE;

        WDI_INDICATION_ASSOCIATION_RESULT_LIST list;
        auto *c = new WDI_ASSOCIATION_RESULT_CONTAINER[1];
        static WDI_PHY_TYPE phy[1];
        phy[0] = a->ConnVht ? WDI_PHY_TYPE_VHT : a->ConnHt ? WDI_PHY_TYPE_HT : a->ConnChannel > 14 ? WDI_PHY_TYPE_OFDM : WDI_PHY_TYPE_ERP;
        RtlCopyMemory(c->BSSID.Address, a->ConnBssid, 6);
        auto &rp = c->AssociationResultParameters;
        rp.AssociationStatus = WDI_ASSOC_STATUS_SUCCESS;
        rp.AuthAlgorithm = a->ConnAuth;
        rp.UnicastCipherAlgorithm = a->ConnUni;
        rp.MulticastDataCipherAlgorithm = a->ConnMc;
        rp.MulticastMgmtCipherAlgorithm = WDI_CIPHER_ALGO_NONE;
        rp.DSInfo = WDI_DS_UNKNOWN;
        rp.BandID = a->ConnChannel > 14 ? WDI_BAND_ID_5000 : WDI_BAND_ID_2400;
        c->Optional.AssociationRequestFrame_IsPresent = 1;
        c->AssociationRequestFrame.ElementCount = a->AssocReqLen; c->AssociationRequestFrame.pElements = a->AssocReq;
        c->Optional.AssociationResponseFrame_IsPresent = 1;
        c->AssociationResponseFrame.ElementCount = a->AssocRspLen; c->AssociationResponseFrame.pElements = a->AssocRsp;
        c->Optional.BeaconProbeResponse_IsPresent = 1;
        c->BeaconProbeResponse.ElementCount = a->ConnBodyLen; c->BeaconProbeResponse.pElements = a->ConnBody;
        c->ActivePhyTypeList.ElementCount = 1; c->ActivePhyTypeList.pElements = phy;
        list.AssociationResults.ElementCount = 1;
        list.AssociationResults.pElements = c;
        list.AssociationResults.MemoryInternallyAllocated = false;
        UINT8 *out = nullptr; ULONG ol = 0;
        NDIS_STATUS ns = GenerateWdiIndicationAssociationResult(&list, 0, &a->Tlv, &ol, &out);
        if (ns == NDIS_STATUS_SUCCESS) { Indicate(a, WDI_INDICATION_ASSOCIATION_RESULT, h, 0, NDIS_STATUS_SUCCESS, out, ol); FreeGenerated(out); }
        else Tr(a, "assoc result generate %x\n", ns);
        c->AssociationRequestFrame.pElements = nullptr; c->AssociationRequestFrame.ElementCount = 0;
        c->AssociationResponseFrame.pElements = nullptr; c->AssociationResponseFrame.ElementCount = 0;
        c->BeaconProbeResponse.pElements = nullptr; c->BeaconProbeResponse.ElementCount = 0;
        c->ActivePhyTypeList.pElements = nullptr; c->ActivePhyTypeList.ElementCount = 0;
        list.AssociationResults.pElements = nullptr; list.AssociationResults.ElementCount = 0;
        delete[] c;

        a->Connected = TRUE;
        a->BaTx = FALSE; a->BaTxAt = a->TxFrames;
        WDI_INDICATION_LINK_STATE_CHANGE_PARAMETERS ls;
        RtlCopyMemory(ls.LinkStateChangeParameters.PeerMACAddress.Address, a->Peer, 6);
        /* 2 streams, short GI: VHT80 866.7, HT40 300, HT20 144.4 Mbit/s (kbit/s here) */
        ULONG kbps = a->ConnVht ? 866700 : (a->ConnHt ? (a->Conn40 ? 300000 : 144400) : 54000);
        ls.LinkStateChangeParameters.TxLinkSpeed = kbps;
        ls.LinkStateChangeParameters.RxLinkSpeed = kbps;
        ls.LinkStateChangeParameters.LinkQuality = 80;
        out = nullptr; ol = 0;
        if (GenerateWdiIndicationLinkStateChange(&ls, 0, &a->Tlv, &ol, &out) == NDIS_STATUS_SUCCESS) {
            Indicate(a, WDI_INDICATION_LINK_STATE_CHANGE, h, 0, NDIS_STATUS_SUCCESS, out, ol);
            FreeGenerated(out);
        }
    }
    M4(a, WDI_INDICATION_CONNECT_COMPLETE, h, NT_SUCCESS(st) ? NDIS_STATUS_SUCCESS : NDIS_STATUS_FAILURE);
}

static NTSTATUS ParseConnect(ADAPTER *a, const UINT8 *tlv, ULONG tlvLen)
{
    WDI_TASK_CONNECT_PARAMETERS p;
    NDIS_STATUS ns = ParseWdiTaskConnect(tlvLen, tlv, &a->Tlv, &p);
    if (ns != NDIS_STATUS_SUCCESS) { Tr(a, "connect parse %x\n", ns); return STATUS_INVALID_PARAMETER; }
    NTSTATUS st = STATUS_NOT_FOUND;
    auto &cp = p.ConnectParameters;
    if (p.PreferredBSSEntryList.ElementCount && cp.SSIDList.ElementCount && cp.AuthenticationAlgorithms.ElementCount) {
        auto &b = p.PreferredBSSEntryList.pElements[0];
        RtlCopyMemory(a->ConnBssid, b.BSSID.Address, 6);
        a->ConnSsidLen = (UCHAR)min(cp.SSIDList.pElements[0].ElementCount, 32u);
        RtlCopyMemory(a->ConnSsid, cp.SSIDList.pElements[0].pElements, a->ConnSsidLen);
        a->ConnAuth = cp.AuthenticationAlgorithms.pElements[0];
        a->ConnUni = cp.UnicastCipherAlgorithms.ElementCount ? cp.UnicastCipherAlgorithms.pElements[0] : WDI_CIPHER_ALGO_NONE;
        a->ConnMc = cp.MulticastCipherAlgorithms.ElementCount ? cp.MulticastCipherAlgorithms.pElements[0] : WDI_CIPHER_ALGO_NONE;
        a->ConnChannel = (UCHAR)b.ChannelInfo.ChannelNumber;
        a->ConnBodyLen = 0;
        if (b.Optional.ProbeResponseFrame_IsPresent && b.ProbeResponseFrame.ElementCount <= sizeof(a->ConnBody)) {
            a->ConnBodyLen = (USHORT)b.ProbeResponseFrame.ElementCount; RtlCopyMemory(a->ConnBody, b.ProbeResponseFrame.pElements, a->ConnBodyLen);
        } else if (b.Optional.BeaconFrame_IsPresent && b.BeaconFrame.ElementCount <= sizeof(a->ConnBody)) {
            a->ConnBodyLen = (USHORT)b.BeaconFrame.ElementCount; RtlCopyMemory(a->ConnBody, b.BeaconFrame.pElements, a->ConnBodyLen);
        }
        for (ULONG i = 0; i < a->ScanCount && a->ConnBodyLen == 0; i++)
            if (RtlCompareMemory(a->Scan[i].Bssid, a->ConnBssid, 6) == 6) {
                a->ConnBodyLen = a->Scan[i].BodyLen; RtlCopyMemory(a->ConnBody, a->Scan[i].Body, a->ConnBodyLen);
                if (!a->ConnChannel) a->ConnChannel = a->Scan[i].Channel;
            }
        a->ConnOwe = FALSE;
        for (ULONG i = 0; i < a->ScanCount; i++)
            if (a->Scan[i].Owe && RtlCompareMemory(a->Scan[i].Bssid, a->ConnBssid, 6) == 6 && a->ConnAuth == WDI_AUTH_ALGO_80211_OPEN) {
                a->ConnOwe = TRUE;                                   /* the OS asked for "open": use the real beacon */
                a->ConnBodyLen = a->Scan[i].BodyLen; RtlCopyMemory(a->ConnBody, a->Scan[i].Body, a->ConnBodyLen);
                if (!a->ConnChannel) a->ConnChannel = a->Scan[i].Channel;
            }
        if (!a->ConnChannel && a->ConnBodyLen > 12) a->ConnChannel = IeChannel(a->ConnBody + 12, a->ConnBodyLen - 12);
        Tr(a, "connect%s: %u BSS, auth %u uni %x mc %x ch %u body %u\n", a->ConnOwe ? " (OWE)" : "", p.PreferredBSSEntryList.ElementCount,
           a->ConnAuth, a->ConnUni, a->ConnMc, a->ConnChannel, a->ConnBodyLen);
        st = (a->ConnBodyLen >= 12 && a->ConnChannel &&
              (a->ConnAuth == WDI_AUTH_ALGO_80211_OPEN || a->ConnAuth == WDI_AUTH_ALGO_RSNA_PSK)) ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
    }
    CleanupParsedWdiTaskConnect(&p);
    return st;
}

/* forget all OWE secrets: key pair, PMK, PTK, nonces, replay counter, buffered EAPOL frames */
static void OweReset(ADAPTER *a)
{
    OweWipe(&a->Owe);
    KIRQL q;
    KeAcquireSpinLock(&a->EapolLock, &q);
    RtlSecureZeroMemory(a->EapolBuf, sizeof(a->EapolBuf));
    a->EapolLen = 0;
    KeReleaseSpinLock(&a->EapolLock, q);
    RtlSecureZeroMemory(a->EapolPriv, sizeof(a->EapolPriv));
    a->EapolPrivLen = 0;
    RtlSecureZeroMemory(a->EapolTx, sizeof(a->EapolTx));
}

static void Deauth(ADAPTER *a)
{
    UCHAR pl[8];
    RtlCopyMemory(pl, a->Peer, 6);
    pl[6] = 3; pl[7] = 0;                       /* reason: STA leaving */
    USHORT res = 0;
    Fw(a, 0x0024, pl, 8, nullptr, 0, nullptr, &res);
    Tr(a, "DEAUTHENTICATE res %x\n", res);
    a->Connected = FALSE;
    if (a->ApPeer) { PeerDelete(a, AP_PEER); a->ApPeer = FALSE; }
    OweReset(a);
}

/* one key to the firmware: 802_11_KEY_MATERIAL v2 (0x005E); kind 0 pairwise, 1 group, 2 IGTK (AES-CMAC) */
static NTSTATUS SetKey(ADAPTER *a, int kind, const UCHAR *mac, UCHAR id, const UCHAR *key, UCHAR klen, const UCHAR *pn6)
{
    UCHAR pl[2 + 4 + 52];
    RtlZeroMemory(pl, sizeof(pl));
    pl[0] = 1;
    UCHAR *t = pl + 2;
    t[0] = 0x9C; t[1] = 0x01; t[2] = 52; t[3] = 0;
    if (kind == 0) RtlCopyMemory(t + 4, mac, 6); else RtlFillMemory(t + 4, 6, 0xFF);
    t[10] = id;
    t[11] = kind == 2 ? 4 : 2;                                  /* KEY_TYPE_ID_AES_CMAC / _AES */
    USHORT info = 0x04 | (kind == 0 ? (0x02 | 0x10 | 0x20) : kind == 1 ? (0x01 | 0x20) : (0x01 | 0x20 | 0x400));
    t[12] = (UCHAR)info; t[13] = (UCHAR)(info >> 8);
    if (pn6) RtlCopyMemory(t + 14, pn6, 6);
    t[22] = klen; t[23] = 0;
    RtlCopyMemory(t + 24, key, klen);
    USHORT res = 0;
    NTSTATUS st = Fw(a, 0x005E, pl, sizeof(pl), nullptr, 0, nullptr, &res);
    RtlSecureZeroMemory(pl, sizeof(pl));
    Tr(a, "KEY_MATERIAL %s id %u -> %x res %x\n", kind == 0 ? "pairwise" : kind == 1 ? "group" : "igtk", id, st, res);
    return NT_SUCCESS(st) && !res ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
}

static void OweInstallGroup(ADAPTER *a, OWE_KEYS *k)
{
    if (k->HaveGtk) SetKey(a, 1, nullptr, k->GtkId, k->Gtk, k->GtkLen, k->Rsc);
    if (k->HaveIgtk) SetKey(a, 2, nullptr, (UCHAR)k->IgtkId, k->Igtk, 16, k->Ipn);
    RtlSecureZeroMemory(k, sizeof(*k));
}

/* wait up to ms for an EAPOL frame from OnRx and move it into the worker's private
   copy (a->EapolPriv) under the lock: everything is parsed from that copy only */
static ULONG TakeEapol(ADAPTER *a, ULONG ms)
{
    LARGE_INTEGER to; to.QuadPart = -10000LL * ms;
    KeWaitForSingleObject(&a->EapolEvt, Executive, KernelMode, FALSE, &to);
    KIRQL q;
    KeAcquireSpinLock(&a->EapolLock, &q);
    ULONG n = a->EapolLen;
    if (n) {
        RtlCopyMemory(a->EapolPriv, a->EapolBuf, n);
        RtlSecureZeroMemory(a->EapolBuf, n);
        a->EapolLen = 0;
    }
    KeReleaseSpinLock(&a->EapolLock, q);
    a->EapolPrivLen = n;
    return n;
}

static NTSTATUS SendEapol(ADAPTER *a, UCHAR *e, ULONG n)
{
    return a->HaveIf ? a->If.TxFrame(a->If.If.Context, e, n) : STATUS_DEVICE_NOT_READY;
}

/* both EAPOL frames must come from the AP we connected to and be addressed to us */
static BOOLEAN EapolFromAp(ADAPTER *a, const UCHAR *eth)
{
    return RtlCompareMemory(eth + 6, a->ConnBssid, 6) == 6 && RtlCompareMemory(eth, a->Mac, 6) == 6;
}

#define OWE_HS_MS     8000      /* whole 4-way handshake */
#define OWE_HS_FRAMES 16        /* EAPOL frames looked at, valid or not */

/* after a successful OWE association: PMK from the AP's DH element, then the 4-way handshake */
static NTSTATUS OweHandshake(ADAPTER *a)
{
    OWE *o = &a->Owe;
    const UCHAR *ies = a->AssocRsp + 6, *dh = nullptr;
    ULONG il = a->AssocRspLen > 6 ? a->AssocRspLen - 6 : 0;
    for (ULONG p = 0; p + 2 <= il && p + 2 + ies[p + 1] <= il; p += 2 + ies[p + 1])
        if (ies[p] == 0xFF && ies[p + 1] >= 35 && ies[p + 2] == 32) dh = ies + p;
    if (!dh) { Tr(a, "OWE: no DH element in the association response (%u bytes)\n", a->AssocRspLen); return STATUS_UNSUCCESSFUL; }
    if ((dh[3] | (dh[4] << 8)) != 19) { Tr(a, "OWE: AP group %u\n", dh[3] | (dh[4] << 8)); return STATUS_UNSUCCESSFUL; }
    /* the AP's RSNE from the beacon/probe response the connection was made with; M3 must repeat it (12.7.6.4) */
    const UCHAR *apRsn = FindIe(a->ConnBody + 12, a->ConnBodyLen > 12 ? a->ConnBodyLen - 12 : 0, 48);
    if (!apRsn) { Tr(a, "OWE: no RSNE in the AP's beacon/probe response\n"); return STATUS_UNSUCCESSFUL; }
    NTSTATUS st = OwePmk(o, dh + 5);                 /* also destroys the ECDH key */
    if (!NT_SUCCESS(st)) { Tr(a, "OWE: PMK %x\n", st); return st; }

    UCHAR *e = a->EapolTx;
    OWE_KEYS k;
    BOOLEAN haveM1 = FALSE;
    ULONG64 deadline = KeQueryInterruptTime() + 10000ULL * OWE_HS_MS;
    for (ULONG frames = 0; frames < OWE_HS_FRAMES; frames++) {
        ULONG64 now = KeQueryInterruptTime();
        if (now >= deadline) break;
        ULONG el = TakeEapol(a, (ULONG)((deadline - now) / 10000) + 1);
        if (!el) continue;                           /* timed out: the deadline check ends the loop */
        if (el < 14 + EK_DATA || !EapolFromAp(a, a->EapolPriv)) continue;
        UCHAR *f = a->EapolPriv + 14;
        ULONG fl = EapolFrameLen(f, el - 14);        /* 4 + 802.1X body length, no Ethernet padding */
        if (!fl || f[4] != 2) { Tr(a, "OWE: EAPOL frame malformed, ignored\n"); continue; }
        USHORT info = (USHORT)((f[EK_INFO] << 8) | f[EK_INFO + 1]);
        Tr(a, "OWE: EAPOL in, info %04x len %u\n", info, fl);
        if ((info & (KI_PAIRWISE | KI_ACK | KI_MIC | KI_INSTALL)) == (KI_PAIRWISE | KI_ACK)) {
            /* M1, or a retransmitted M1 (M2 lost): needs a newer replay counter than the last one */
            if (haveM1 && memcmp(f + EK_REPLAY, o->Replay, 8) <= 0) { Tr(a, "OWE: M1 replay counter not newer\n"); continue; }
            RtlCopyMemory(o->ANonce, f + EK_NONCE, 32);
            RtlCopyMemory(o->Replay, f + EK_REPLAY, 8);
            if (!NT_SUCCESS(st = BCryptGenRandom(nullptr, o->SNonce, 32, BCRYPT_USE_SYSTEM_PREFERRED_RNG))) return st;   // never reuse an SNonce
            if (!NT_SUCCESS(st = OwePtk(o, a->ConnBssid, a->Mac))) return st;
            haveM1 = TRUE;
            ULONG n = EapolBuild(o, e, a->ConnBssid, a->Mac, f[0], KI_PAIRWISE | KI_MIC, o->SNonce, o->Rsn, o->RsnLen);
            st = SendEapol(a, e, n);
            Tr(a, "OWE: M2 -> %x\n", st);
            continue;
        }
        if (!haveM1 || (info & (KI_PAIRWISE | KI_ACK | KI_MIC | KI_INSTALL | KI_ENCDATA)) != (KI_PAIRWISE | KI_ACK | KI_MIC | KI_INSTALL | KI_ENCDATA)) {
            Tr(a, "OWE: EAPOL info %04x unexpected, ignored\n", info);
            continue;
        }
        /* M3: unauthenticated mismatches are dropped (anyone can send them), authenticated ones end the handshake */
        if (memcmp(f + EK_REPLAY, o->Replay, 8) <= 0) { Tr(a, "OWE: M3 replay counter not newer than M1\n"); continue; }
        if (memcmp(f + EK_NONCE, o->ANonce, 32)) { Tr(a, "OWE: M3 ANonce differs\n"); continue; }
        if (!EapolOpen(o, f, fl, &k)) { Tr(a, "OWE: M3 MIC/key data bad\n"); continue; }
        if (k.RsneLen != 2u + apRsn[1] || RtlCompareMemory(k.Rsne, apRsn, k.RsneLen) != k.RsneLen) {
            Tr(a, "OWE: M3 RSNE differs from the beacon/probe response (%u/%u bytes)\n", k.RsneLen, 2u + apRsn[1]);
            RtlSecureZeroMemory(&k, sizeof(k));
            return STATUS_UNSUCCESSFUL;
        }
        RtlCopyMemory(o->Replay, f + EK_REPLAY, 8);  /* kept: group rekeys must be newer */
        ULONG n = EapolBuild(o, e, a->ConnBssid, a->Mac, f[0], KI_PAIRWISE | KI_MIC | KI_SECURE, nullptr, nullptr, 0);
        st = SendEapol(a, e, n);
        Tr(a, "OWE: M4 -> %x, gtk %u igtk %u\n", st, k.HaveGtk, k.HaveIgtk);
        RtlSecureZeroMemory(a->EapolPriv, sizeof(a->EapolPriv));
        LARGE_INTEGER d; d.QuadPart = -10000LL * 20;         /* M4 leaves in the clear before the PTK is set */
        KeDelayExecutionThread(KernelMode, FALSE, &d);
        st = SetKey(a, 0, a->ConnBssid, 0, o->Ptk + 32, 16, nullptr);
        OweInstallGroup(a, &k);
        RtlSecureZeroMemory(o->Pmk, sizeof(o->Pmk));        /* not needed once the PTK exists */
        o->PtkOk = NT_SUCCESS(st);
        return st;
    }
    Tr(a, "OWE: no %s within %u ms / %u frames\n", haveM1 ? "valid M3" : "M1", OWE_HS_MS, OWE_HS_FRAMES);
    return STATUS_IO_TIMEOUT;
}

/* group key handshake (GTK/IGTK rekey) on an OWE link: message 1 in, message 2 out */
static void OweGroupRekey(ADAPTER *a, UCHAR *eth, ULONG len)
{
    OWE *o = &a->Owe;
    if (!a->ConnOwe || !o->PtkOk || len < 14 + EK_DATA) return;
    if (!EapolFromAp(a, eth)) { Tr(a, "OWE: EAPOL not from our AP, ignored\n"); return; }
    UCHAR *f = eth + 14;
    ULONG fl = EapolFrameLen(f, len - 14);
    if (!fl || f[4] != 2) { Tr(a, "OWE: EAPOL frame malformed, ignored\n"); return; }
    USHORT info = (USHORT)((f[EK_INFO] << 8) | f[EK_INFO + 1]);
    if ((info & (KI_PAIRWISE | KI_ACK | KI_MIC)) != (KI_ACK | KI_MIC)) { Tr(a, "OWE: EAPOL info %04x ignored\n", info); return; }
    if (memcmp(f + EK_REPLAY, o->Replay, 8) <= 0) { Tr(a, "OWE: old replay counter\n"); return; }
    OWE_KEYS k;
    if (!EapolOpen(o, f, fl, &k)) { Tr(a, "OWE: group msg 1 MIC/key data bad\n"); return; }
    RtlCopyMemory(o->Replay, f + EK_REPLAY, 8);
    UCHAR *e = a->EapolTx;
    ULONG n = EapolBuild(o, e, a->ConnBssid, a->Mac, f[0], KI_MIC | KI_SECURE, nullptr, nullptr, 0);
    Tr(a, "OWE: group rekey, msg 2 -> %x\n", SendEapol(a, e, n));
    OweInstallGroup(a, &k);
}

/* ---- keys: 802_11_KEY_MATERIAL v2 (0x005E), AES (mwifiex sta_cmd.c) ---- */
static NDIS_STATUS AddKeys(ADAPTER *a, const UINT8 *tlv, ULONG tlvLen)
{
    WDI_SET_ADD_CIPHER_KEYS_PARAMETERS p;
    NDIS_STATUS ns = ParseWdiSetAddCipherKeys(tlvLen, tlv, &a->Tlv, &p);
    if (ns != NDIS_STATUS_SUCCESS) return NDIS_STATUS_INVALID_PARAMETER;
    NDIS_STATUS st = NDIS_STATUS_SUCCESS;
    for (ULONG i = 0; i < p.SetCipherKey.ElementCount; i++) {
        auto &k = p.SetCipherKey.pElements[i];
        if (!k.Optional.CCMPKey_IsPresent || k.CCMPKey.ElementCount != 16) {
            Tr(a, "key %u: alg %x type %u not CCMP-128, ignored\n", i, k.CipherKeyTypeInfo.CipherAlgorithm, k.CipherKeyTypeInfo.KeyType);
            continue;
        }
        BOOLEAN pairwise = k.CipherKeyTypeInfo.KeyType == WDI_CIPHER_KEY_TYPE_PAIRWISE_KEY;
        UCHAR pl[2 + 4 + 52];
        RtlZeroMemory(pl, sizeof(pl));
        pl[0] = 1;                                              /* HostCmd_ACT_GEN_SET */
        UCHAR *t = pl + 2;
        t[0] = 0x9C; t[1] = 0x01;                               /* TLV_TYPE_KEY_PARAM_V2 */
        t[2] = 52; t[3] = 0;
        if (pairwise) RtlCopyMemory(t + 4, k.Optional.PeerMacAddress_IsPresent ? k.PeerMacAddress.Address : a->Peer, 6);
        else RtlFillMemory(t + 4, 6, 0xFF);
        t[10] = (UCHAR)(k.Optional.CipherKeyID_IsPresent ? k.CipherKeyID.CipherKeyID & 3 : 0);
        t[11] = 2;                                              /* KEY_TYPE_ID_AES */
        USHORT info = 0x04 | (pairwise ? (0x02 | 0x10 | 0x20) : (0x01 | 0x20));
        t[12] = (UCHAR)info; t[13] = (UCHAR)(info >> 8);
        if (k.Optional.ReceiveSequenceCount_IsPresent) RtlCopyMemory(t + 14, k.ReceiveSequenceCount.ReceiveSequenceCount, 6);
        t[22] = 16; t[23] = 0;
        RtlCopyMemory(t + 24, k.CCMPKey.pElements, 16);
        USHORT res = 0;
        NTSTATUS s1 = Fw(a, 0x005E, pl, sizeof(pl), nullptr, 0, nullptr, &res);
        Tr(a, "KEY_MATERIAL %s id %u -> %x res %x\n", pairwise ? "pairwise" : "group", t[10], s1, res);
        RtlSecureZeroMemory(pl, sizeof(pl));
        if (!NT_SUCCESS(s1) || res) st = NDIS_STATUS_FAILURE;
    }
    CleanupParsedWdiSetAddCipherKeys(&p);
    return st;
}

/* ---- adapter capabilities (shape from the WDI sample's n6sdioWdi_GenAdapterCaps) ---- */
static NDIS_STATUS GenCaps(ADAPTER *a, UINT8 **out, ULONG *outLen)
{
    static WDI_ALGO_PAIRS uni[2], mgmt[1];
    static WDI_PHY_TYPE phy24[] = { WDI_PHY_TYPE_HRDSSS, WDI_PHY_TYPE_ERP, WDI_PHY_TYPE_HT };
    static WDI_PHY_TYPE phy5[] = { WDI_PHY_TYPE_OFDM, WDI_PHY_TYPE_HT, WDI_PHY_TYPE_VHT };
    static WDI_CHANNEL_MAPPING_ENTRY ch24[13], ch5[25];
    static const UCHAR c5[] = { 36, 40, 44, 48, 52, 56, 60, 64, 100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144, 149, 153, 157, 161, 165 };
    static UINT32 widths[] = { 20 };
    static WDI_DATA_RATE_LIST dsss[4], erp[12], ofdm[8];
    static const UCHAR rDsss[] = { 2, 4, 11, 22 }, rOfdm[] = { 12, 18, 24, 36, 48, 72, 96, 108 };
    static char fwver[32];
    static UINT32 txpow[] = { 10, 20 };                               /* mW */

    uni[0].AuthAlgorithm = WDI_AUTH_ALGO_80211_OPEN; uni[0].CipherAlgorithm = WDI_CIPHER_ALGO_NONE;
    uni[1].AuthAlgorithm = WDI_AUTH_ALGO_RSNA_PSK;   uni[1].CipherAlgorithm = WDI_CIPHER_ALGO_CCMP;
    mgmt[0].AuthAlgorithm = WDI_AUTH_ALGO_80211_OPEN; mgmt[0].CipherAlgorithm = WDI_CIPHER_ALGO_NONE;
    for (UINT32 i = 0; i < 13; i++) { ch24[i].ChannelNumber = i + 1; ch24[i].ChannelCenterFrequency = 2412 + 5 * i; }
    for (UINT32 i = 0; i < 25; i++) { ch5[i].ChannelNumber = c5[i]; ch5[i].ChannelCenterFrequency = 5000 + 5 * c5[i]; }
    for (int i = 0; i < 4; i++) { dsss[i].DataRateFlag = WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE; dsss[i].DataRateValue = rDsss[i]; erp[i] = dsss[i]; }
    for (int i = 0; i < 8; i++) { ofdm[i].DataRateFlag = WDI_DATA_RATE_RX_RATE | WDI_DATA_RATE_TX_RATE; ofdm[i].DataRateValue = rOfdm[i]; erp[4 + i] = ofdm[i]; }
    RtlStringCbPrintfA(fwver, sizeof(fwver), "%u.%u.%u.p%u", (a->If.FwRelease >> 16) & 0xFF, (a->If.FwRelease >> 8) & 0xFF,
                       a->If.FwRelease & 0xFF, a->If.FwRelease >> 24);

    auto *cap = new WDI_GET_ADAPTER_CAPABILITIES_PARAMETERS;
    if (!cap) return NDIS_STATUS_RESOURCES;
    cap->Optional.CommunicationAttributes_IsPresent = 1;
    cap->CommunicationAttributes.Optional.CommunicationCapabilities_IsPresent = 1;
    cap->CommunicationAttributes.CommunicationCapabilities.MaxCommandSize = 0x800;

    auto &ic = cap->InterfaceAttributes.InterfaceCapabilities;
    ic.MTUSize = 1500;
    ic.MaxMultiCastListSize = 32;
    ic.BackFillSize = 64;
    RtlCopyMemory(ic.Address.Address, a->Mac, 6);
    ic.MaxTxRate = 433000;
    ic.MaxRxRate = 433000;
    ic.HardwareRadioState = TRUE;
    ic.SoftwareRadioState = a->RadioOn;
    ic.NumRxStreams = 2;
    ic.NumTxStreams = 2;
    ic.NumChannels = 1;
    ic.BluetoothCoexistenceSupport = WDI_BLUETOOTH_COEXISTENCE_PERFORMANCE_MAINTAINED;
    cap->InterfaceAttributes.FirmwareVersion.ElementCount = (UINT32)strlen(fwver) + 1;
    cap->InterfaceAttributes.FirmwareVersion.pElements = fwver;
    cap->InterfaceAttributes.FirmwareVersion.MemoryInternallyAllocated = false;

    auto &sa = cap->StationAttributes;
    sa.StationCapabilities.ScanSSIDListSize = 4;
    sa.StationCapabilities.DesiredBSSIDListSize = 8;
    sa.StationCapabilities.DesiredSSIDListSize = 1;
    sa.StationCapabilities.PrivacyExemptionListSize = 4;
    sa.StationCapabilities.KeyMappingTableSize = 4;
    sa.StationCapabilities.DefaultKeyTableSize = 4;
    sa.StationCapabilities.WEPKeyValueMaxLength = 0x20;
    sa.StationCapabilities.MaxNumPerSTA = 4;
    sa.Optional.UnicastAlgorithms_IsPresent = 1;
    sa.UnicastAlgorithms.ElementCount = 2; sa.UnicastAlgorithms.pElements = uni; sa.UnicastAlgorithms.MemoryInternallyAllocated = false;
    sa.Optional.MulticastDataAlgorithms_IsPresent = 1;
    sa.MulticastDataAlgorithms.ElementCount = 2; sa.MulticastDataAlgorithms.pElements = uni; sa.MulticastDataAlgorithms.MemoryInternallyAllocated = false;
    sa.Optional.MulticastManagementAlgorithms_IsPresent = 1;
    sa.MulticastManagementAlgorithms.ElementCount = 1; sa.MulticastManagementAlgorithms.pElements = mgmt; sa.MulticastManagementAlgorithms.MemoryInternallyAllocated = false;

    cap->Optional.DatapathAttributes_IsPresent = 1;
    auto &dp = cap->DatapathAttributes;
    dp.Optional.DataPathCapabilities_IsPresent = 1;
    dp.DataPathCapabilities.InterconnectType = WDI_INTERCONNECT_MESSAGE_BASED;
    dp.DataPathCapabilities.MaxNumPeers = 4;
    dp.DataPathCapabilities.TxTargetPriorityQueueing = TRUE;
    dp.DataPathCapabilities.TxMaxScatterGatherElementsPerFrame = 0xFF;
    dp.DataPathCapabilities.TxExplicitSendCompleteFlagRequired = TRUE;
    dp.DataPathCapabilities.TxMinEffectiveFrameSize = 0;
    dp.DataPathCapabilities.TxFrameSizeGranularity = 1;
    dp.DataPathCapabilities.RxTxForwarding = FALSE;
    dp.DataPathCapabilities.RxMaxThroughput = 100;

    auto *bands = new WDI_BAND_INFO_CONTAINER[2];
    bands[0].BandCapabilities.BandID = WDI_BAND_ID_2400; bands[0].BandCapabilities.BandState = TRUE;
    bands[0].ValidPhyTypes.ElementCount = ARRAYSIZE(phy24); bands[0].ValidPhyTypes.pElements = phy24;
    bands[0].ValidChannelTypes.ElementCount = 13; bands[0].ValidChannelTypes.pElements = ch24;
    bands[0].ChannelWidthList.ElementCount = 1; bands[0].ChannelWidthList.pElements = widths;
    bands[1].BandCapabilities.BandID = WDI_BAND_ID_5000; bands[1].BandCapabilities.BandState = TRUE;
    bands[1].ValidPhyTypes.ElementCount = ARRAYSIZE(phy5); bands[1].ValidPhyTypes.pElements = phy5;
    bands[1].ValidChannelTypes.ElementCount = 25; bands[1].ValidChannelTypes.pElements = ch5;
    bands[1].ChannelWidthList.ElementCount = 1; bands[1].ChannelWidthList.pElements = widths;
    for (int i = 0; i < 2; i++) {
        bands[i].ValidPhyTypes.MemoryInternallyAllocated = false;
        bands[i].ValidChannelTypes.MemoryInternallyAllocated = false;
        bands[i].ChannelWidthList.MemoryInternallyAllocated = false;
    }
    cap->Optional.BandInfo_IsPresent = 1;
    cap->BandInfo.ElementCount = 2; cap->BandInfo.pElements = bands; cap->BandInfo.MemoryInternallyAllocated = false;

    auto *phys = new WDI_PHY_INFO_CONTAINER[5];
    static const WDI_PHY_TYPE pt[5] = { WDI_PHY_TYPE_HRDSSS, WDI_PHY_TYPE_ERP, WDI_PHY_TYPE_OFDM, WDI_PHY_TYPE_HT, WDI_PHY_TYPE_VHT };
    for (int i = 0; i < 5; i++) {
        phys[i].PhyCapabilities.PhyType = pt[i];
        phys[i].PhyCapabilities.MPDUMaxLength = 2346;
        phys[i].PhyCapabilities.TemperatureClass = 0;                 /* dot11_temp_type_unknown */
        phys[i].PhyCapabilities.DiversitySupport = 3;                 /* dot11_diversity_support_dynamic */
        phys[i].DataRateList.MemoryInternallyAllocated = false;
        phys[i].TxPowerLevelList.MemoryInternallyAllocated = false;
        phys[i].TxPowerLevelList.ElementCount = ARRAYSIZE(txpow);
        phys[i].TxPowerLevelList.pElements = txpow;
        if (pt[i] == WDI_PHY_TYPE_HRDSSS) { phys[i].DataRateList.ElementCount = 4; phys[i].DataRateList.pElements = dsss; }
        else if (pt[i] == WDI_PHY_TYPE_ERP) { phys[i].DataRateList.ElementCount = 12; phys[i].DataRateList.pElements = erp; }
        else { phys[i].DataRateList.ElementCount = 8; phys[i].DataRateList.pElements = ofdm; }
    }
    cap->Optional.PhyInfo_IsPresent = 1;
    cap->PhyInfo.ElementCount = 5; cap->PhyInfo.pElements = phys; cap->PhyInfo.MemoryInternallyAllocated = false;

    cap->Optional.VirtualizationAttributes_IsPresent = 1;
    cap->VirtualizationAttributes.VirtualizationCapabilities.ExtSTACount = 1;
    cap->Optional.PmCapabilities_IsPresent = 1;
    cap->PmCapabilities.MinMagicPacketWakeUp = NdisDeviceStateUnspecified;
    cap->PmCapabilities.MinPatternWakeUp = NdisDeviceStateUnspecified;
    cap->PmCapabilities.MinLinkChangeWakeUp = NdisDeviceStateUnspecified;

    NDIS_STATUS ns = GenerateWdiGetAdapterCapabilities(cap, 0, &a->Tlv, outLen, out);
    if (ns != NDIS_STATUS_SUCCESS) {
        /* say which part the generator refuses */
        UINT8 *o2; ULONG l2;
        auto keep = cap->Optional;
        static const char *nm[] = { "comm", "virt", "pm", "phy", "band", "dp" };
        for (int t = 0; t < 6; t++) {
            cap->Optional = keep;
            if (t == 0) cap->Optional.CommunicationAttributes_IsPresent = 0;
            if (t == 1) cap->Optional.VirtualizationAttributes_IsPresent = 0;
            if (t == 2) cap->Optional.PmCapabilities_IsPresent = 0;
            if (t == 3) cap->Optional.PhyInfo_IsPresent = 0;
            if (t == 4) cap->Optional.BandInfo_IsPresent = 0;
            if (t == 5) cap->Optional.DatapathAttributes_IsPresent = 0;
            o2 = nullptr; l2 = 0;
            NDIS_STATUS s2 = GenerateWdiGetAdapterCapabilities(cap, 0, &a->Tlv, &l2, &o2);
            Tr(a, "caps without %s -> %x\n", nm[t], s2);
            if (o2) FreeGenerated(o2);
        }
        cap->Optional = keep;
    }

    for (int i = 0; i < 2; i++) {
        bands[i].ValidPhyTypes.pElements = nullptr; bands[i].ValidPhyTypes.ElementCount = 0;
        bands[i].ValidChannelTypes.pElements = nullptr; bands[i].ValidChannelTypes.ElementCount = 0;
        bands[i].ChannelWidthList.pElements = nullptr; bands[i].ChannelWidthList.ElementCount = 0;
    }
    for (int i = 0; i < 5; i++) {
        phys[i].DataRateList.pElements = nullptr; phys[i].DataRateList.ElementCount = 0;
        phys[i].TxPowerLevelList.pElements = nullptr; phys[i].TxPowerLevelList.ElementCount = 0;
    }
    cap->BandInfo.pElements = nullptr; cap->BandInfo.ElementCount = 0;
    cap->PhyInfo.pElements = nullptr; cap->PhyInfo.ElementCount = 0;
    cap->InterfaceAttributes.FirmwareVersion.pElements = nullptr; cap->InterfaceAttributes.FirmwareVersion.ElementCount = 0;
    sa.UnicastAlgorithms.pElements = nullptr; sa.UnicastAlgorithms.ElementCount = 0;
    sa.MulticastDataAlgorithms.pElements = nullptr; sa.MulticastDataAlgorithms.ElementCount = 0;
    sa.MulticastManagementAlgorithms.pElements = nullptr; sa.MulticastManagementAlgorithms.ElementCount = 0;
    delete[] bands;
    delete[] phys;
    delete cap;
    return ns;
}

/* ---- OIDs: everything runs on the worker thread (PASSIVE_LEVEL, firmware calls block) ---- */
static void OidBuffers(PNDIS_OID_REQUEST r, UCHAR **buf, ULONG *in, ULONG *out, UINT **written, UINT **needed)
{
    switch (r->RequestType) {
    case NdisRequestMethod:
        *buf = (UCHAR *)r->DATA.METHOD_INFORMATION.InformationBuffer;
        *in = r->DATA.METHOD_INFORMATION.InputBufferLength;
        *out = r->DATA.METHOD_INFORMATION.OutputBufferLength;
        *written = &r->DATA.METHOD_INFORMATION.BytesWritten;
        *needed = &r->DATA.METHOD_INFORMATION.BytesNeeded;
        break;
    case NdisRequestSetInformation:
        *buf = (UCHAR *)r->DATA.SET_INFORMATION.InformationBuffer;
        *in = *out = r->DATA.SET_INFORMATION.InformationBufferLength;
        *written = &r->DATA.SET_INFORMATION.BytesRead;
        *needed = &r->DATA.SET_INFORMATION.BytesNeeded;
        break;
    default:
        *buf = (UCHAR *)r->DATA.QUERY_INFORMATION.InformationBuffer;
        *in = *out = r->DATA.QUERY_INFORMATION.InformationBufferLength;
        *written = &r->DATA.QUERY_INFORMATION.BytesWritten;
        *needed = &r->DATA.QUERY_INFORMATION.BytesNeeded;
        break;
    }
}

static void HandleOid(ADAPTER *a, PNDIS_OID_REQUEST r)
{
    UCHAR *buf; ULONG in, outCap; UINT *written, *needed;
    OidBuffers(r, &buf, &in, &outCap, &written, &needed);
    NDIS_OID oid = r->RequestType == NdisRequestMethod ? r->DATA.METHOD_INFORMATION.Oid :
                   r->RequestType == NdisRequestSetInformation ? r->DATA.SET_INFORMATION.Oid : r->DATA.QUERY_INFORMATION.Oid;
    UINT16 id = (UINT16)(oid & 0xFFFF);
    if ((oid & 0xFFFF0000) != (WDI_OID_PREFIX & 0xFFFF0000) || in < sizeof(WDI_MESSAGE_HEADER) || !buf) {
        Tr(a, "oid %x type %u not handled\n", oid, r->RequestType);
        NdisMOidRequestComplete(a->Mp, r, NDIS_STATUS_NOT_SUPPORTED);
        return;
    }
    WDI_MESSAGE_HEADER h = *(WDI_MESSAGE_HEADER *)buf;
    const UINT8 *tlv = buf + sizeof(WDI_MESSAGE_HEADER);
    ULONG tlvLen = in - sizeof(WDI_MESSAGE_HEADER);
    NDIS_STATUS st = NDIS_STATUS_SUCCESS;
    *written = sizeof(WDI_MESSAGE_HEADER);
    UINT16 m4 = 0;                     /* task completion to indicate after the OID */
    UINT8 *m4Tlv = nullptr; ULONG m4Len = 0;
    enum { NONE, SCAN, CONNECT } after = NONE;

    switch (id) {
    case WDI_GET_ADAPTER_CAPABILITIES: {
        UINT8 *out = nullptr; ULONG ol = 0;
        st = GenCaps(a, &out, &ol);
        if (st == NDIS_STATUS_SUCCESS) {
            if (outCap >= sizeof(WDI_MESSAGE_HEADER) + ol) { RtlCopyMemory(buf + sizeof(WDI_MESSAGE_HEADER), out, ol); *written += ol; }
            else { *needed = sizeof(WDI_MESSAGE_HEADER) + ol; *written = 0; st = NDIS_STATUS_BUFFER_TOO_SHORT; }
            FreeGenerated(out);
        }
        Tr(a, "GET_ADAPTER_CAPABILITIES %u bytes -> %x\n", ol, st);
        break;
    }
    case WDI_TASK_OPEN:  m4 = WDI_INDICATION_OPEN_COMPLETE; break;
    case WDI_TASK_CLOSE: m4 = WDI_INDICATION_CLOSE_COMPLETE; break;
    case WDI_TASK_CREATE_PORT: {
        WDI_TASK_CREATE_PORT_PARAMETERS p;
        if (ParseWdiTaskCreatePort(tlvLen, tlv, &a->Tlv, &p) != NDIS_STATUS_SUCCESS) { st = NDIS_STATUS_INVALID_PARAMETER; break; }
        WDI_INDICATION_CREATE_PORT_COMPLETE_PARAMETERS c;
        RtlCopyMemory(c.PortAttributes.MacAddress.Address, p.Optional.MacAddress_IsPresent ? p.MacAddress.Address : a->Mac, 6);
        c.PortAttributes.PortNumber = (UINT16)p.CreatePortParameters.NdisPortNumber;
        Tr(a, "CREATE_PORT opmode %x ndis port %u\n", p.CreatePortParameters.OpModeMask, p.CreatePortParameters.NdisPortNumber);
        if (p.CreatePortParameters.OpModeMask & WDI_OPERATION_MODE_STA) a->StaPort = c.PortAttributes.PortNumber;
        CleanupParsedWdiTaskCreatePort(&p);
        if (GenerateWdiIndicationCreatePortComplete(&c, 0, &a->Tlv, &m4Len, &m4Tlv) != NDIS_STATUS_SUCCESS) { st = NDIS_STATUS_FAILURE; break; }
        m4 = WDI_INDICATION_CREATE_PORT_COMPLETE;
        break;
    }
    case WDI_TASK_DELETE_PORT: m4 = WDI_INDICATION_DELETE_PORT_COMPLETE; break;
    case WDI_TASK_CHANGE_OPERATION_MODE: m4 = WDI_INDICATION_CHANGE_OPERATION_MODE_COMPLETE; break;
    case WDI_TASK_SET_RADIO_STATE: {
        WDI_SET_RADIO_STATE_PARAMETERS p;
        if (ParseWdiTaskSetRadioState(tlvLen, tlv, &a->Tlv, &p) != NDIS_STATUS_SUCCESS) { st = NDIS_STATUS_INVALID_PARAMETER; break; }
        UCHAR on = p.SoftwareRadioState ? 1 : 0;
        CleanupParsedWdiTaskSetRadioState(&p);
        Tr(a, "radio %u\n", on);
        if (on != a->RadioOn) {
            a->RadioOn = on;
            WDI_INDICATION_RADIO_STATUS_PARAMETERS rs;
            rs.RadioState.HardwareState = TRUE;
            rs.RadioState.SoftwareState = on;
            UINT8 *o = nullptr; ULONG ol = 0;
            if (GenerateWdiIndicationRadioStatus(&rs, 0, &a->Tlv, &ol, &o) == NDIS_STATUS_SUCCESS) {
                NdisMOidRequestComplete(a->Mp, r, st);
                Indicate(a, WDI_INDICATION_RADIO_STATUS, &h, 0, NDIS_STATUS_SUCCESS, o, ol);
                FreeGenerated(o);
                M4(a, WDI_INDICATION_SET_RADIO_STATE_COMPLETE, &h, NDIS_STATUS_SUCCESS);
                return;
            }
        }
        m4 = WDI_INDICATION_SET_RADIO_STATE_COMPLETE;
        break;
    }
    case WDI_TASK_SCAN:
        a->ScanHdr = h;
        after = SCAN;
        break;
    case WDI_TASK_CONNECT:
        st = ParseConnect(a, tlv, tlvLen) == STATUS_SUCCESS ? NDIS_STATUS_SUCCESS : NDIS_STATUS_NOT_SUPPORTED;
        if (st == NDIS_STATUS_SUCCESS) { a->PortHdr = h; after = CONNECT; }
        break;
    case WDI_TASK_DISCONNECT:
        if (a->Connected) Deauth(a);
        m4 = WDI_INDICATION_DISCONNECT_COMPLETE;
        break;
    case WDI_TASK_DOT11_RESET:
        if (a->Connected) Deauth(a);
        m4 = WDI_INDICATION_DOT11_RESET_COMPLETE;
        break;
    case WDI_SET_ADD_CIPHER_KEYS:
        st = AddKeys(a, tlv, tlvLen);
        break;
    case WDI_SET_DELETE_CIPHER_KEYS:
    case WDI_SET_DEFAULT_KEY_ID:
    case WDI_SET_ADAPTER_CONFIGURATION:
    case WDI_SET_RECEIVE_PACKET_FILTER:
    case WDI_SET_MULTICAST_LIST:
    case WDI_SET_POWER_STATE:
    case WDI_SET_PRIVACY_EXEMPTION_LIST:
    case WDI_SET_AUTO_POWER_SAVE:
    case WDI_SET_CONNECTION_QUALITY:
    case WDI_SET_ADVERTISEMENT_INFORMATION:
    case WDI_SET_FLUSH_BSS_ENTRY:
    case WDI_SET_RECEIVE_COALESCING:
    case WDI_SET_CLEAR_RECEIVE_COALESCING:
    case WDI_SET_NETWORK_LIST_OFFLOAD:
    case WDI_ABORT_TASK:
        Tr(a, "msg %u accepted\n", id);
        break;
    default:
        Tr(a, "msg %u not supported (in %u out %u)\n", id, in, outCap);
        st = NDIS_STATUS_NOT_SUPPORTED;
        break;
    }
    if (st != NDIS_STATUS_SUCCESS && st != NDIS_STATUS_BUFFER_TOO_SHORT) Tr(a, "msg %u -> %x\n", id, st);
    if (st == NDIS_STATUS_SUCCESS && *written >= sizeof(WDI_MESSAGE_HEADER) && outCap >= sizeof(WDI_MESSAGE_HEADER))
        ((WDI_MESSAGE_HEADER *)buf)->Status = NDIS_STATUS_SUCCESS;
    NdisMOidRequestComplete(a->Mp, r, st);
    if (st != NDIS_STATUS_SUCCESS) { if (m4Tlv) FreeGenerated(m4Tlv); return; }
    if (m4) { M4(a, m4, &h, NDIS_STATUS_SUCCESS, m4Tlv, m4Len); if (m4Tlv) FreeGenerated(m4Tlv); }
    if (after == SCAN) DoScan(a);
    if (after == CONNECT) DoConnect(a, &h);
}

/* ---- data path ---- */
static void RxFree(ADAPTER *a, PNET_BUFFER_LIST nbl)
{
    while (nbl) {
        PNET_BUFFER_LIST nx = NET_BUFFER_LIST_NEXT_NBL(nbl);
        auto meta = (PWDI_FRAME_METADATA)nbl->MiniportReserved[0];
        auto rb = (RXBUF *)nbl->MiniportReserved[1];
        if (meta) a->Api.FreeWiFiFrameMetaData(a->Dp, meta);
        NET_BUFFER_LIST_NEXT_NBL(nbl) = nullptr;
        NdisFreeNetBufferList(nbl);
        if (rb) { IoFreeMdl(rb->Mdl); ExFreePoolWithTag(rb, TAG); }
        nbl = nx;
    }
}

static void RxIndicate(ADAPTER *a, WDI_RX_INDICATION_LEVEL lvl)
{
    NDIS_STATUS s = NDIS_STATUS_SUCCESS;
    a->Api.RxInorderDataIndication(a->Dp, lvl, AP_PEER, 0, nullptr, &s);
    if (s == NDIS_STATUS_PAUSED) {
        KIRQL q;
        KeAcquireSpinLock(&a->RxLock, &q);
        a->RxPaused = TRUE;
        KeReleaseSpinLock(&a->RxLock, q);
    }
}

/* an Ethernet II frame from ps4sdio (its service thread, PASSIVE_LEVEL) -> 802.11 MPDU for WDI */
static void PushJob(ADAPTER *a, JOB *j);
static void OnRx(void *cb, const unsigned char *f, unsigned long len, long snr, long)
{
    ADAPTER *a = (ADAPTER *)cb;
    if (len >= 14 && f[12] == 0x88 && f[13] == 0x8E && a->ConnOwe) {
        /* OWE EAPOL-Key frames are the driver's own (the OS thinks the link is open) */
        if (len > sizeof(a->EapolBuf) || !EapolFromAp(a, f)) return;
        if (a->HsActive) {
            /* one slot; the handshake copies it out under the same lock before parsing */
            KIRQL q;
            KeAcquireSpinLock(&a->EapolLock, &q);
            RtlCopyMemory(a->EapolBuf, f, len); a->EapolLen = len;
            KeReleaseSpinLock(&a->EapolLock, q);
            KeSetEvent(&a->EapolEvt, IO_NO_INCREMENT, FALSE);
        } else {
            JOB *j = (JOB *)ExAllocatePoolWithTag(NonPagedPoolNx, sizeof(JOB) + len, TAG);
            if (!j) return;
            j->Kind = JOB_EAPOL; j->Req = nullptr; j->Nbl = nullptr; j->Len = len;
            RtlCopyMemory(j->Data, f, len);
            PushJob(a, j);
        }
        return;
    }
    if (!a->DpUp || !a->ApPeer || a->RxStopped || len < 14) { a->RxDrop++; return; }
    USHORT et = (USHORT)((f[12] << 8) | f[13]);
    if (et < 0x600) { a->RxDrop++; return; }
    ULONG plen = 24 + 8 + (len - 14);
    auto rb = (RXBUF *)ExAllocatePoolWithTag(NonPagedPoolNx, sizeof(RXBUF) + plen, TAG);
    if (!rb) { a->RxDrop++; return; }
    UCHAR *m = rb->Data;
    m[0] = 0x08; m[1] = 0x02;                   /* data, FromDS */
    m[2] = m[3] = 0;
    RtlCopyMemory(m + 4, f, 6);                 /* A1 = DA */
    RtlCopyMemory(m + 10, a->Peer, 6);          /* A2 = BSSID */
    RtlCopyMemory(m + 16, f + 6, 6);            /* A3 = SA */
    m[22] = m[23] = 0;
    static const UCHAR snap[6] = { 0xAA, 0xAA, 0x03, 0x00, 0x00, 0x00 };
    RtlCopyMemory(m + 24, snap, 6);
    m[30] = f[12]; m[31] = f[13];
    RtlCopyMemory(m + 32, f + 14, len - 14);
    rb->Len = plen;
    rb->Mdl = IoAllocateMdl(m, plen, FALSE, FALSE, nullptr);
    if (!rb->Mdl) { ExFreePoolWithTag(rb, TAG); a->RxDrop++; return; }
    MmBuildMdlForNonPagedPool(rb->Mdl);
    PNET_BUFFER_LIST nbl = NdisAllocateNetBufferAndNetBufferList(a->NblPool, 0, 0, rb->Mdl, 0, plen);
    PWDI_FRAME_METADATA meta = nbl ? a->Api.AllocateWiFiFrameMetaData(a->Dp) : nullptr;
    if (!meta) {
        if (nbl) NdisFreeNetBufferList(nbl);
        IoFreeMdl(rb->Mdl); ExFreePoolWithTag(rb, TAG); a->RxDrop++; return;
    }
    meta->u.rxMetaData.PayloadType = WDI_FRAME_MSDU;
    meta->pNBL = nbl;
    nbl->MiniportReserved[0] = meta;
    nbl->MiniportReserved[1] = rb;
    nbl->SourceHandle = a->Mp;
    NET_BUFFER_LIST_NEXT_NBL(nbl) = nullptr;
    UNREFERENCED_PARAMETER(snr);

    KIRQL q;
    BOOLEAN indicate;
    KeAcquireSpinLock(&a->RxLock, &q);
    if (a->RxCount >= RX_MAX_Q) { KeReleaseSpinLock(&a->RxLock, q); RxFree(a, nbl); a->RxDrop++; return; }
    if (a->RxTail) NET_BUFFER_LIST_NEXT_NBL(a->RxTail) = nbl; else a->RxHead = nbl;
    a->RxTail = nbl;
    a->RxCount++;
    a->RxFrames++;
    indicate = !a->RxPaused;
    KeReleaseSpinLock(&a->RxLock, q);
    if (indicate) RxIndicate(a, WDI_RX_INDICATION_PASSIVE);
}

static void OnEvent(void *cb, unsigned long id, const unsigned char *body, unsigned long len)
{
    ADAPTER *a = (ADAPTER *)cb;
    if (id != 0x6A && id != 0x2B) Tr(a, "fw event %x len %u\n", id, len);
    if ((id == 0x33 || id == 0x34) && len <= 64) {
        /* EVENT_ADDBA / EVENT_DELBA: answered with host commands, so on the worker thread */
        JOB *j = (JOB *)ExAllocatePoolWithTag(NonPagedPoolNx, sizeof(JOB) + 4 + len, TAG);
        if (!j) return;
        j->Kind = JOB_FWEVENT; j->Req = nullptr; j->Nbl = nullptr; j->Len = 4 + len;
        *(ULONG *)j->Data = id;
        RtlCopyMemory(j->Data + 4, body, len);
        PushJob(a, j);
        return;
    }
    /* EVENT_LINK_LOST 3, EVENT_DEAUTHENTICATED 8, EVENT_DISASSOCIATED 9 (mwifiex fw.h): connection
       state belongs to the worker thread, so handled there (LinkLost) */
    if (id == 3 || id == 8 || id == 9) {
        JOB *j = (JOB *)ExAllocatePoolWithTag(NonPagedPoolNx, sizeof(JOB) + 4, TAG);
        if (!j) return;
        j->Kind = JOB_FWEVENT; j->Req = nullptr; j->Nbl = nullptr; j->Len = 4;
        *(ULONG *)j->Data = id;
        PushJob(a, j);
    }
}

/* worker thread: the AP or the firmware ended the connection */
static void LinkLost(ADAPTER *a, ULONG id)
{
    if (!a->Connected) return;
    a->Connected = FALSE;
    if (a->ApPeer) { PeerDelete(a, AP_PEER); a->ApPeer = FALSE; }
    OweReset(a);
    IndicateDisassoc(a, &a->PortHdr, id == 9 ? WDI_ASSOC_STATUS_PEER_DISASSOCIATED : WDI_ASSOC_STATUS_PEER_DEAUTHENTICATED);
}

/* 802.11 data frame from WDI (MAC header + LLC/SNAP) -> Ethernet II for the firmware */
static ULONG ToEthernet(ADAPTER *a, PNET_BUFFER nb, UCHAR *e)
{
    static UCHAR f[2400];
    ULONG len = NET_BUFFER_DATA_LENGTH(nb);
    if (len > sizeof(f) || len < 24 + 8) { a->TxDrop++; return 0; }
    UCHAR *p = (UCHAR *)NdisGetDataBuffer(nb, len, f, 1, 0);
    if (!p) { a->TxDrop++; return 0; }
    UCHAR fc0 = p[0], fc1 = p[1];
    if ((fc0 & 0x0C) != 0x08) { a->TxDrop++; return 0; }        /* not a data frame */
    ULONG hl = 24;
    if (fc0 & 0x80) hl += 2;                                  /* QoS */
    if ((fc0 & 0x80) && (fc1 & 0x80)) hl += 4;                /* HT control */
    if ((fc1 & 0x03) == 0x03) hl += 6;                        /* 4 addresses */
    if (len < hl + 8) { a->TxDrop++; return 0; }
    const UCHAR *da = (fc1 & 0x01) ? p + 16 : p + 4;          /* ToDS: A3 = DA */
    const UCHAR *sa = (fc1 & 0x02) ? p + 16 : p + 10;
    const UCHAR *pl = p + hl;
    ULONG n;
    RtlCopyMemory(e, da, 6);
    RtlCopyMemory(e + 6, sa, 6);
    if (pl[0] == 0xAA && pl[1] == 0xAA && pl[2] == 0x03) {
        e[12] = pl[6]; e[13] = pl[7];
        n = len - hl - 8;
        RtlCopyMemory(e + 14, pl + 8, n);
    } else { a->TxDrop++; return 0; }
    return 14 + n;
}

/* up to 16 frames per call into ps4sdio, which writes as many as the free ports allow in one transfer */
#define TX_BATCH 16
static UCHAR gTxBuf[TX_BATCH][2400];
static const UCHAR *gTxPtr[TX_BATCH];
static ULONG gTxLen[TX_BATCH], gTxN;
static void TxFlush(ADAPTER *a)
{
    if (!gTxN) return;
    if (!a->HaveIf) { a->TxDrop += gTxN; gTxN = 0; return; }
    if (a->If.TxFrames) {
        ULONG sent = 0;
        a->If.TxFrames(a->If.If.Context, gTxPtr, gTxLen, gTxN, &sent);
        a->TxFrames += sent; a->TxDrop += gTxN - sent;
    } else {
        for (ULONG i = 0; i < gTxN; i++)
            if (NT_SUCCESS(a->If.TxFrame(a->If.If.Context, gTxPtr[i], gTxLen[i]))) a->TxFrames++; else a->TxDrop++;
    }
    gTxN = 0;
}
static void SendOne(ADAPTER *a, PNET_BUFFER nb)
{
    ULONG n = ToEthernet(a, nb, gTxBuf[gTxN]);
    if (!n) return;
    gTxPtr[gTxN] = gTxBuf[gTxN]; gTxLen[gTxN] = n; gTxN++;
    if (gTxN == TX_BATCH) TxFlush(a);
}

static void SendNbls(ADAPTER *a, PNET_BUFFER_LIST nbl)
{
    while (nbl) {
        PNET_BUFFER_LIST nx = NET_BUFFER_LIST_NEXT_NBL(nbl);
        for (PNET_BUFFER nb = NET_BUFFER_LIST_FIRST_NB(nbl); nb; nb = NET_BUFFER_NEXT_NB(nb)) SendOne(a, nb);
        if (!NET_BUFFER_LIST_NEXT_NBL(nbl)) TxFlush(a);
        auto meta = (PWDI_FRAME_METADATA)nbl->MiniportReserved[0];
        WDI_FRAME_ID fid = meta ? meta->FrameID : 0;
        BOOLEAN sc = meta && meta->u.txMetaData.bTxCompleteRequired;
        NET_BUFFER_LIST_NEXT_NBL(nbl) = nullptr;
        NET_BUFFER_LIST_STATUS(nbl) = NDIS_STATUS_SUCCESS;
        a->Api.TxTransferCompleteIndication(a->Dp, WDI_TxFrameStatus_Ok, nbl);
        if (sc) a->Api.TxSendCompleteIndication(a->Dp, WDI_TxFrameStatus_Ok, 1, &fid, nullptr);
        nbl = nx;
    }
}

static void PushJob(ADAPTER *a, JOB *j)
{
    ExInterlockedInsertTailList(&a->Jobs, &j->Link, &a->JobLock);
    KeSetEvent(&a->JobEvent, IO_NO_INCREMENT, FALSE);
}

static volatile LONG gDescInit, gTalSend, gBacklog, gDeq, gDeqFrames;
static void Dequeue(ADAPTER *a)
{
    PNET_BUFFER_LIST nbls = nullptr;
    a->Api.TxDequeueIndication(a->Dp, WDI_QUANTUM_INVALID, WDI_TX_MAX_FRAME_COUNT_INVALID, 64, &nbls);
    InterlockedIncrement(&gDeq);
    if (!nbls) return;
    InterlockedIncrement(&gDeqFrames);
    JOB *j = (JOB *)ExAllocatePoolWithTag(NonPagedPoolNx, sizeof(JOB), TAG);
    if (!j) { a->Api.TxTransferCompleteIndication(a->Dp, WDI_TxFrameStatus_TransferFailed, nbls); return; }
    j->Kind = JOB_TX; j->Nbl = nbls; j->Req = nullptr;
    PushJob(a, j);
}

static void TxAbort(TAL_TXRX_HANDLE, WDI_PORT_ID, WDI_PEER_ID, NDIS_STATUS *s) { *s = NDIS_STATUS_SUCCESS; }
static void TxDescInit(TAL_TXRX_HANDLE, PNET_BUFFER_LIST nbl, NDIS_STATUS *s)
{
    /* WDI schedules by cost: one credit per NET_BUFFER (WDI sample, TxTargetDescInit) */
    InterlockedIncrement(&gDescInit);
    UINT16 n = 0;
    for (PNET_BUFFER nb = NET_BUFFER_LIST_FIRST_NB(nbl); nb; nb = NET_BUFFER_NEXT_NB(nb)) n++;
    auto meta = (PWDI_FRAME_METADATA)nbl->MiniportReserved[0];
    if (meta) meta->u.txMetaData.TxCost = n;
    *s = NDIS_STATUS_SUCCESS;
}
static void TxDescDeinit(TAL_TXRX_HANDLE, PNET_BUFFER_LIST) {}
/* ---- block ack (mwifiex 11n.c): RX streams the AP opens, a TX stream per TID we use ---- */
static void BaEvent(ADAPTER *a, ULONG id, const UCHAR *b, ULONG len)
{
    if (id == 0x33 && len >= 14) {
        /* host_cmd_ds_11n_addba_req from the peer -> host_cmd_ds_11n_addba_rsp, accepted */
        UCHAR pl[16];
        USHORT par = (USHORT)(b[8] | (b[9] << 8)), tid = (par >> 2) & 0xF, win = (par >> 6) & 0x3FF;
        if (!win || win > 64) win = 64;
        USHORT np = (USHORT)((win << 6) | (tid << 2) | 0x2);              /* immediate, no A-MSDU */
        RtlZeroMemory(pl, sizeof(pl));
        RtlCopyMemory(pl + 1, b + 1, 6);                                 /* peer */
        pl[7] = b[7];                                                    /* dialog token */
        pl[8] = 0; pl[9] = 0;                                            /* status: success */
        pl[10] = (UCHAR)np; pl[11] = (UCHAR)(np >> 8);
        pl[12] = b[10]; pl[13] = b[11];                                  /* timeout */
        pl[14] = b[12]; pl[15] = b[13];                                  /* ssn */
        USHORT res = 0;
        NTSTATUS st = Fw(a, 0x00CF, pl, sizeof(pl), nullptr, 0, nullptr, &res);
        Tr(a, "RX BA tid %u win %u ssn %u -> %x res %x\n", tid, win, (b[12] | (b[13] << 8)) >> 4, st, res);
    } else if (id == 0x34) Tr(a, "DELBA %u bytes\n", len);
}

static void BaRequest(ADAPTER *a, UCHAR tid)
{
    UCHAR pl[14];
    RtlZeroMemory(pl, sizeof(pl));
    RtlCopyMemory(pl + 1, a->Peer, 6);
    USHORT par = (USHORT)((64 << 6) | (tid << 2) | 0x2);
    pl[8] = (UCHAR)par; pl[9] = (UCHAR)(par >> 8);
    pl[10] = 0xFF; pl[11] = 0xFF;                                        /* timeout */
    USHORT res = 0;
    NTSTATUS st = Fw(a, 0x00CE, pl, sizeof(pl), nullptr, 0, nullptr, &res);
    Tr(a, "TX BA tid %u -> %x res %x\n", tid, st, res);
}

static volatile LONG gTxCalls;
static void TxDataSend(TAL_TXRX_HANDLE c, WDI_PORT_ID, WDI_PEER_ID, WDI_EXTENDED_TID, UINT16, UINT32, BOOLEAN) { InterlockedIncrement(&gTxCalls); Dequeue((ADAPTER *)c); }
static void TxTalSend(TAL_TXRX_HANDLE c, WDI_PORT_ID, WDI_PEER_ID, WDI_EXTENDED_TID, UINT16, UINT32, BOOLEAN) { InterlockedIncrement(&gTalSend); Dequeue((ADAPTER *)c); }
static void TxTalSendComplete(TAL_TXRX_HANDLE, PNET_BUFFER_LIST, WDI_TX_FRAME_STATUS) {}
static void TxQueueInOrder(TAL_TXRX_HANDLE, WDI_PEER_ID, UINT32) {}
static void TxPeerBacklog(TAL_TXRX_HANDLE c, WDI_PORT_ID, WDI_PEER_ID peer, BOOLEAN b) { InterlockedIncrement(&gBacklog); if (b) Dequeue((ADAPTER *)c); }

static void RxStop(TAL_TXRX_HANDLE c, WDI_PORT_ID, NDIS_STATUS *s) { ((ADAPTER *)c)->RxStopped = TRUE; *s = NDIS_STATUS_SUCCESS; }
static void RxRestart(TAL_TXRX_HANDLE c, WDI_PORT_ID) { ((ADAPTER *)c)->RxStopped = FALSE; }
static void RxFlush(TAL_TXRX_HANDLE c, WDI_PORT_ID)
{
    ADAPTER *a = (ADAPTER *)c;
    KIRQL q;
    KeAcquireSpinLock(&a->RxLock, &q);
    PNET_BUFFER_LIST l = a->RxHead;
    a->RxHead = a->RxTail = nullptr; a->RxCount = 0;
    KeReleaseSpinLock(&a->RxLock, q);
    RxFree(a, l);
    a->Api.RxFlushConfirm(a->Dp);
}
static void RxGetMpdus(TAL_TXRX_HANDLE c, WDI_PEER_ID, WDI_EXTENDED_TID, PNET_BUFFER_LIST *out)
{
    ADAPTER *a = (ADAPTER *)c;
    KIRQL q;
    KeAcquireSpinLock(&a->RxLock, &q);
    *out = a->RxHead;
    a->RxHead = a->RxTail = nullptr; a->RxCount = 0;
    KeReleaseSpinLock(&a->RxLock, q);
}
static void RxReturn(TAL_TXRX_HANDLE c, PNET_BUFFER_LIST nbl) { RxFree((ADAPTER *)c, nbl); }
static void RxResume(TAL_TXRX_HANDLE c)
{
    ADAPTER *a = (ADAPTER *)c;
    KIRQL q;
    KeAcquireSpinLock(&a->RxLock, &q);
    a->RxPaused = FALSE;
    BOOLEAN more = a->RxHead != nullptr;
    KeReleaseSpinLock(&a->RxLock, q);
    if (more) RxIndicate(a, WDI_RX_INDICATION_FROM_RX_RESUME_FRAMES);
}
static void RxThrottle(TAL_TXRX_HANDLE, WDI_RX_THROTTLE_LEVEL) {}
static void RxPpduRssi(TAL_TXRX_HANDLE, PNET_BUFFER_LIST, UINT8 *r) { *r = 60; }

static NDIS_STATUS TalStart(TAL_TXRX_HANDLE c, PWDI_TXRX_TARGET_CONFIGURATION, PTAL_TXRX_PARAMETERS p)
{
    if (p) p->MaxOutstandingTransfers = 100;
    ((ADAPTER *)c)->DpUp = TRUE;
    Tr((ADAPTER *)c, "TAL start\n");
    return NDIS_STATUS_SUCCESS;
}
static void TalStop(TAL_TXRX_HANDLE c) { ((ADAPTER *)c)->DpUp = FALSE; }
static void TalAddPort(TAL_TXRX_HANDLE c, WDI_PORT_ID port, WDI_OPERATION_MODE mode)
{
    ADAPTER *a = (ADAPTER *)c;
    static const UCHAR bc[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    Tr(a, "TAL add port %u mode %x\n", port, mode);
    if ((mode & WDI_OPERATION_MODE_STA) && !a->GroupPeer) {
        a->StaPort = port;
        PeerCreate(a, GROUP_PEER, bc);
        a->GroupPeer = TRUE;
    }
}
static void TalDeletePort(TAL_TXRX_HANDLE c, WDI_PORT_ID port)
{
    ADAPTER *a = (ADAPTER *)c;
    Tr(a, "TAL delete port %u\n", port);
    if (port == a->StaPort) {
        if (a->ApPeer) { PeerDelete(a, AP_PEER); a->ApPeer = FALSE; }
        if (a->GroupPeer) { PeerDelete(a, GROUP_PEER); a->GroupPeer = FALSE; }
    }
}
static void TalSetOpMode(TAL_TXRX_HANDLE, WDI_PORT_ID, WDI_OPERATION_MODE) {}
static void TalResetPort(TAL_TXRX_HANDLE, WDI_PORT_ID) {}
static void TalPeerConfig(TAL_TXRX_HANDLE, WDI_PORT_ID, WDI_PEER_ID, PWDI_TXRX_PEER_CFG) {}
static void TalPeerDeleteConfirm(TAL_TXRX_HANDLE, WDI_PORT_ID, WDI_PEER_ID) {}

static NDIS_STATUS TalTxRxInitialize(NDIS_HANDLE ctx, NDIS_HANDLE dp, PNDIS_WDI_DATA_API api, PTAL_TXRX_HANDLE tal,
                                     PNDIS_MINIPORT_WDI_DATA_HANDLERS h, UINT32 *extra)
{
    ADAPTER *a = (ADAPTER *)ctx;
    a->Dp = dp;
    RtlZeroMemory(&a->Api, sizeof(a->Api));
    RtlCopyMemory(&a->Api, api, min((ULONG)api->Header.Size, (ULONG)sizeof(a->Api)));
    *extra = 0;
    *tal = a;

    NET_BUFFER_LIST_POOL_PARAMETERS pp;
    RtlZeroMemory(&pp, sizeof(pp));
    pp.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
    pp.Header.Revision = NET_BUFFER_LIST_POOL_PARAMETERS_REVISION_1;
    pp.Header.Size = NDIS_SIZEOF_NET_BUFFER_LIST_POOL_PARAMETERS_REVISION_1;
    pp.ProtocolId = NDIS_PROTOCOL_ID_DEFAULT;
    pp.fAllocateNetBuffer = TRUE;
    pp.PoolTag = TAG;
    a->NblPool = NdisAllocateNetBufferListPool(a->Mp, &pp);
    if (!a->NblPool) return NDIS_STATUS_RESOURCES;

    NDIS_MINIPORT_WDI_DATA_HANDLERS d;
    RtlZeroMemory(&d, sizeof(d));
    d.Header.Type = NDIS_OBJECT_TYPE_MINIPORT_WDI_DATA_HANDLERS;
    d.Header.Revision = NDIS_OBJECT_TYPE_MINIPORT_WDI_DATA_HANDLERS_REVISION_1;
    d.Header.Size = NDIS_SIZEOF_MINIPORT_WDI_DATA_HANDLERS_REVISION_1;
    d.TxAbortHandler = TxAbort;
    d.TxTargetDescInitHandler = TxDescInit;
    d.TxTargetDescDeInitHandler = TxDescDeinit;
    d.TxDataSendHandler = TxDataSend;
    d.TxTalSendHandler = TxTalSend;
    d.TxTalSendCompleteHandler = TxTalSendComplete;
    d.TxTalQueueInOrderHandler = TxQueueInOrder;
    d.TxPeerBacklogHandler = TxPeerBacklog;
    d.RxStopHandler = RxStop;
    d.RxFlushHandler = RxFlush;
    d.RxRestartHandler = RxRestart;
    d.RxGetMpdusHandler = RxGetMpdus;
    d.RxReturnFramesHandler = RxReturn;
    d.RxResumeHandler = RxResume;
    d.RxThrottleHandler = RxThrottle;
    d.RxPpduRssiHandler = RxPpduRssi;
    d.TalTxRxStartHandler = TalStart;
    d.TalTxRxStopHandler = TalStop;
    d.TalTxRxAddPortHandler = TalAddPort;
    d.TalTxRxDeletePortHandler = TalDeletePort;
    d.TalTxRxSetPortOpModeHandler = TalSetOpMode;
    d.TalTxRxResetPortHandler = TalResetPort;
    d.TalTxRxPeerConfigHandler = TalPeerConfig;
    d.TalTxRxPeerDeleteConfirmHandler = TalPeerDeleteConfirm;
    RtlCopyMemory(h, &d, NDIS_SIZEOF_MINIPORT_WDI_DATA_HANDLERS_REVISION_1);
    Tr(a, "TAL init (api size %u)\n", api->Header.Size);
    return NDIS_STATUS_SUCCESS;
}

static void TalTxRxDeinitialize(TAL_TXRX_HANDLE c)
{
    ADAPTER *a = (ADAPTER *)c;
    KIRQL q;
    KeAcquireSpinLock(&a->RxLock, &q);
    PNET_BUFFER_LIST l = a->RxHead;
    a->RxHead = a->RxTail = nullptr; a->RxCount = 0;
    KeReleaseSpinLock(&a->RxLock, q);
    RxFree(a, l);
    if (a->NblPool) { NdisFreeNetBufferListPool(a->NblPool); a->NblPool = nullptr; }
    a->DpUp = FALSE;
}

/* ---- worker ---- */
static void Worker(void *ctx)
{
    ADAPTER *a = (ADAPTER *)ctx;
    LARGE_INTEGER to; to.QuadPart = -10000LL * 1000;
    while (!a->Stop) {
        KeWaitForSingleObject(&a->JobEvent, Executive, KernelMode, FALSE, &to);
        PLIST_ENTRY e;
        while ((e = ExInterlockedRemoveHeadList(&a->Jobs, &a->JobLock)) != nullptr) {
            JOB *j = CONTAINING_RECORD(e, JOB, Link);
            if (j->Kind == JOB_OID) HandleOid(a, j->Req);
            else if (j->Kind == JOB_EAPOL) { OweGroupRekey(a, j->Data, j->Len); RtlSecureZeroMemory(j->Data, j->Len); }
            else if (j->Kind == JOB_FWEVENT) {
                ULONG id = *(ULONG *)j->Data;
                if (id == 3 || id == 8 || id == 9) LinkLost(a, id);
                else BaEvent(a, id, j->Data + 4, j->Len - 4);
            }
            else SendNbls(a, j->Nbl);
            ExFreePoolWithTag(j, TAG);
        }
        /* TX block ack for best effort once data flows (keys are in by then) */
        if (a->Connected && !a->BaTx && a->TxFrames - a->BaTxAt > 20) { a->BaTx = TRUE; BaRequest(a, 0); }
        static ULONG lastSum; static ULONG64 lastT;
        ULONG sum = a->RxFrames + a->TxFrames + a->RxDrop + a->TxDrop + gTxCalls + gDescInit + gTalSend + gBacklog + gDeq;
        ULONG64 nowT = KeQueryInterruptTime();
        if (nowT - lastT > 10ULL * 10000000 && sum != lastSum) {
            lastT = nowT;
            lastSum = sum;
            Tr(a, "dp: desc %u talsend %u backlog %u deq %u/%u txcalls %u rx %u tx %u rxdrop %u txdrop %u dpup %u appeer %u rxpaused %u rxstopped %u q %u\n", gDescInit, gTalSend, gBacklog, gDeqFrames, gDeq, gTxCalls, a->RxFrames, a->TxFrames,
               a->RxDrop, a->TxDrop, a->DpUp, a->ApPeer, a->RxPaused, a->RxStopped, a->RxCount);
        }
        TrSave(a);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static NDIS_STATUS OidRequest(NDIS_HANDLE ctx, PNDIS_OID_REQUEST r)
{
    ADAPTER *a = (ADAPTER *)ctx;
    JOB *j = (JOB *)ExAllocatePoolWithTag(NonPagedPoolNx, sizeof(JOB), TAG);
    if (!j) return NDIS_STATUS_RESOURCES;
    j->Kind = JOB_OID; j->Req = r; j->Nbl = nullptr;
    PushJob(a, j);
    return NDIS_STATUS_PENDING;
}
static void CancelOid(NDIS_HANDLE, PVOID) {}
static NDIS_STATUS DirectOid(NDIS_HANDLE, PNDIS_OID_REQUEST) { return NDIS_STATUS_NOT_SUPPORTED; }
static void CancelDirectOid(NDIS_HANDLE, PVOID) {}

/* ---- WDI control path handlers ---- */
static NDIS_STATUS QueryIf(ADAPTER *a)
{
    KEVENT ev;
    IO_STATUS_BLOCK io;
    KeInitializeEvent(&ev, NotificationEvent, FALSE);
    PIRP irp = IoBuildSynchronousFsdRequest(IRP_MJ_PNP, a->Next, nullptr, 0, nullptr, &ev, &io);
    if (!irp) return NDIS_STATUS_RESOURCES;
    irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
    PIO_STACK_LOCATION s = IoGetNextIrpStackLocation(irp);
    s->MinorFunction = IRP_MN_QUERY_INTERFACE;
    s->Parameters.QueryInterface.InterfaceType = &GUID_PS4SDIO_WLAN_INTERFACE;
    s->Parameters.QueryInterface.Size = sizeof(a->If);
    s->Parameters.QueryInterface.Version = PS4SDIO_WLAN_IF_VERSION;
    s->Parameters.QueryInterface.Interface = &a->If.If;
    s->Parameters.QueryInterface.InterfaceSpecificData = nullptr;
    NTSTATUS st = IoCallDriver(a->Next, irp);
    if (st == STATUS_PENDING) { KeWaitForSingleObject(&ev, Executive, KernelMode, FALSE, nullptr); st = io.Status; }
    if (!NT_SUCCESS(st)) {
        /* an older ps4sdio: version 1, one frame per call */
        KeClearEvent(&ev);
        irp = IoBuildSynchronousFsdRequest(IRP_MJ_PNP, a->Next, nullptr, 0, nullptr, &ev, &io);
        if (!irp) return NDIS_STATUS_RESOURCES;
        irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
        s = IoGetNextIrpStackLocation(irp);
        s->MinorFunction = IRP_MN_QUERY_INTERFACE;
        s->Parameters.QueryInterface.InterfaceType = &GUID_PS4SDIO_WLAN_INTERFACE;
        s->Parameters.QueryInterface.Size = (USHORT)FIELD_OFFSET(PS4SDIO_WLAN_IF, TxFrames);
        s->Parameters.QueryInterface.Version = 1;
        s->Parameters.QueryInterface.Interface = &a->If.If;
        st = IoCallDriver(a->Next, irp);
        if (st == STATUS_PENDING) { KeWaitForSingleObject(&ev, Executive, KernelMode, FALSE, nullptr); st = io.Status; }
        a->If.TxFrames = nullptr;
    }
    return NT_SUCCESS(st) ? NDIS_STATUS_SUCCESS : NDIS_STATUS_ADAPTER_NOT_FOUND;
}

static NDIS_STATUS AllocateAdapter(NDIS_HANDLE mp, NDIS_HANDLE, PNDIS_MINIPORT_INIT_PARAMETERS, PNDIS_WDI_INIT_PARAMETERS wi,
                                   PNDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES ra)
{
    auto a = (ADAPTER *)ExAllocatePoolWithTag(NonPagedPoolNx, sizeof(ADAPTER), TAG);
    if (!a) return NDIS_STATUS_RESOURCES;
    RtlZeroMemory(a, sizeof(*a));
    a->Mp = mp;
    RtlCopyMemory(&a->Init, wi, min((ULONG)sizeof(a->Init), (ULONG)wi->Header.Size));
    a->Tlv.AllocationContext = 0;
    a->Tlv.PeerVersion = wi->WdiVersion;
    a->RadioOn = 1;
#ifdef PS4WDI_DEBUG
    KeInitializeSpinLock(&a->TLock);
#endif
    KeInitializeSpinLock(&a->EapolLock);
    KeInitializeSpinLock(&a->JobLock);
    KeInitializeSpinLock(&a->RxLock);
    InitializeListHead(&a->Jobs);
    KeInitializeEvent(&a->JobEvent, SynchronizationEvent, FALSE);
    KeInitializeEvent(&a->EapolEvt, SynchronizationEvent, FALSE);
    PDEVICE_OBJECT fdo = nullptr;
    NdisMGetDeviceProperty(mp, &a->Pdo, &fdo, &a->Next, nullptr, nullptr);
    Tr(a, "allocate: WDI version %x\n", wi->WdiVersion);

    RtlZeroMemory(ra, sizeof(*ra));
    ra->Header.Type = NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES;
    ra->Header.Revision = NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES_REVISION_2;
    ra->Header.Size = NDIS_SIZEOF_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES_REVISION_2;
    ra->AttributeFlags = NDIS_MINIPORT_ATTRIBUTES_SURPRISE_REMOVE_OK | NDIS_MINIPORT_ATTRIBUTES_NDIS_WDM |
                         NDIS_MINIPORT_ATTRIBUTES_NO_PAUSE_ON_SUSPEND;
    ra->InterfaceType = NdisInterfacePNPBus;
    ra->MiniportAdapterContext = a;
    return NDIS_STATUS_SUCCESS;
}

static void FreeAdapter(NDIS_HANDLE ctx)
{
    ADAPTER *a = (ADAPTER *)ctx;
    TrSave(a);
    OweReset(a);
    RtlSecureZeroMemory(a, sizeof(*a));
    ExFreePoolWithTag(a, TAG);
}

static NDIS_STATUS TaskOpen(ADAPTER *a)
{
    if (!a->HaveIf) {
        NDIS_STATUS s = QueryIf(a);
        if (s != NDIS_STATUS_SUCCESS) { Tr(a, "no ps4sdio interface %x\n", s); return s; }
        a->HaveIf = TRUE;
        RtlCopyMemory(a->Mac, a->If.Mac, 6);
    }
    a->If.SetCallbacks(a->If.If.Context, a, OnRx, OnEvent);
    USHORT res = 0;
    UCHAR z = 0;
    Fw(a, 0x00A9, &z, 0, nullptr, 0, nullptr, &res);                  /* FUNC_INIT */
    Tr(a, "FUNC_INIT res %x\n", res);
    ULONG mac = 0x0001 | 0x0002 | 0x0010;                               /* MAC_CONTROL: RX on, TX on, Ethernet II */
    NTSTATUS st = Fw(a, 0x0028, &mac, 4, nullptr, 0, nullptr, &res);
    {
        /* 11N_CFG: HT TX with 40 MHz and short GI (mwifiex MWIFIEX_FW_DEF_HTTXCFG) */
        USHORT c[4] = { 1, 0x0062, 0, 0 };
        USHORT r2 = 0;
        NTSTATUS s2 = Fw(a, 0x00CD, c, sizeof(c), nullptr, 0, nullptr, &r2);
        Tr(a, "11N_CFG -> %x res %x\n", s2, r2);
    }
    Tr(a, "MAC_CONTROL %x res %x fw %u.%u.%u.p%u\n", st, res,
       (a->If.FwRelease >> 16) & 0xFF, (a->If.FwRelease >> 8) & 0xFF, a->If.FwRelease & 0xFF, a->If.FwRelease >> 24);

    if (!a->Thread) {
        HANDLE th;
        a->Stop = 0;
        if (!NT_SUCCESS(PsCreateSystemThread(&th, THREAD_ALL_ACCESS, nullptr, nullptr, nullptr, Worker, a))) return NDIS_STATUS_RESOURCES;
        ObReferenceObjectByHandle(th, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID *)&a->Thread, nullptr);
        ZwClose(th);
    }
    return NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS OpenAdapter(NDIS_HANDLE ctx, PNDIS_MINIPORT_INIT_PARAMETERS)
{
    ADAPTER *a = (ADAPTER *)ctx;
    NDIS_STATUS s = TaskOpen(a);
    Tr(a, "open -> %x\n", s);
    TrSave(a);
    a->Init.OpenAdapterCompleteHandler(a->Mp, s);
    return NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS CloseAdapter(NDIS_HANDLE ctx)
{
    ADAPTER *a = (ADAPTER *)ctx;
    Tr(a, "close\n");
    if (a->HaveIf) a->If.SetCallbacks(a->If.If.Context, nullptr, nullptr, nullptr);
    if (a->Thread) {
        a->Stop = 1;
        KeSetEvent(&a->JobEvent, IO_NO_INCREMENT, FALSE);
        KeWaitForSingleObject(a->Thread, Executive, KernelMode, FALSE, nullptr);
        ObDereferenceObject(a->Thread);
        a->Thread = nullptr;
    }
    if (a->HaveIf) { a->If.If.InterfaceDereference(a->If.If.Context); a->HaveIf = FALSE; }
    TrSave(a);
    a->Init.CloseAdapterCompleteHandler(a->Mp, NDIS_STATUS_SUCCESS);
    return NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS StartOperation(NDIS_HANDLE ctx) { Tr((ADAPTER *)ctx, "start operation\n"); return NDIS_STATUS_SUCCESS; }
static void StopOperation(NDIS_HANDLE ctx) { Tr((ADAPTER *)ctx, "stop operation\n"); }
static NDIS_STATUS PostPause(NDIS_HANDLE, PNDIS_MINIPORT_PAUSE_PARAMETERS) { return NDIS_STATUS_SUCCESS; }
static NDIS_STATUS PostRestart(NDIS_HANDLE, PNDIS_MINIPORT_RESTART_PARAMETERS) { return NDIS_STATUS_SUCCESS; }
static NDIS_STATUS HangDiagnose(NDIS_HANDLE, eDiagnoseLevel, UINT32, UINT8 *, UINT32 *out) { *out = 0; return NDIS_STATUS_SUCCESS; }

/* NDIS handlers WDI does not take over */
static void Shutdown(NDIS_HANDLE, NDIS_SHUTDOWN_ACTION) {}
static void PnpEvent(NDIS_HANDLE, PNET_DEVICE_PNP_EVENT) {}
static void Unload(PDRIVER_OBJECT) { NdisMDeregisterWdiMiniportDriver(gDriver); CryptoFree(); }
static NDIS_STATUS SetOptions(NDIS_HANDLE, NDIS_HANDLE) { return NDIS_STATUS_SUCCESS; }
static NDIS_STATUS Reset(NDIS_HANDLE, PBOOLEAN a) { *a = FALSE; return NDIS_STATUS_SUCCESS; }

extern "C" NTSTATUS DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING reg)
{
    NDIS_MINIPORT_DRIVER_CHARACTERISTICS mc;
    RtlZeroMemory(&mc, sizeof(mc));
    mc.Header.Type = NDIS_OBJECT_TYPE_MINIPORT_DRIVER_CHARACTERISTICS;
    mc.Header.Revision = NDIS_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_2;
    mc.Header.Size = NDIS_SIZEOF_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_2;
    mc.MajorNdisVersion = 6;
    mc.MinorNdisVersion = 50;
    mc.MajorDriverVersion = 1;
    mc.MinorDriverVersion = 0;
    mc.ShutdownHandlerEx = Shutdown;
    mc.DevicePnPEventNotifyHandler = PnpEvent;
    mc.UnloadHandler = Unload;
    mc.OidRequestHandler = OidRequest;
    mc.CancelOidRequestHandler = CancelOid;
    mc.SetOptionsHandler = SetOptions;
    mc.DirectOidRequestHandler = DirectOid;
    mc.CancelDirectOidRequestHandler = CancelDirectOid;
    mc.ResetHandlerEx = Reset;

    NDIS_MINIPORT_DRIVER_WDI_CHARACTERISTICS wc;
    RtlZeroMemory(&wc, sizeof(wc));
    wc.Header.Type = NDIS_OBJECT_TYPE_MINIPORT_WDI_CHARACTERISTICS;
    wc.Header.Revision = NDIS_MINIPORT_DRIVER_WDI_CHARACTERISTICS_REVISION_1;
    wc.Header.Size = NDIS_SIZEOF_MINIPORT_WDI_CHARACTERISTICS_REVISION_1;
    wc.WdiVersion = WDI_VERSION_LATEST;
    wc.AllocateAdapterHandler = AllocateAdapter;
    wc.FreeAdapterHandler = FreeAdapter;
    wc.OpenAdapterHandler = OpenAdapter;
    wc.CloseAdapterHandler = CloseAdapter;
    wc.StartOperationHandler = StartOperation;
    wc.StopOperationHandler = StopOperation;
    wc.PostPauseHandler = PostPause;
    wc.PostRestartHandler = PostRestart;
    wc.HangDiagnoseHandler = HangDiagnose;
    wc.TalTxRxInitializeHandler = TalTxRxInitialize;
    wc.TalTxRxDeinitializeHandler = TalTxRxDeinitialize;
    return NdisMRegisterWdiMiniportDriver(drv, reg, nullptr, &mc, &wc, &gDriver);
}
