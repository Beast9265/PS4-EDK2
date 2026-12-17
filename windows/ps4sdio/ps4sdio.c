/*
 * ps4sdio.sys - PS4 southbridge (Aeolia/Belize, 00:14.3) SD host, stage 1.
 *
 * Polls the standard SDHCI registers (no interrupts: the hypervisor does not
 * route 14.3's MSI yet), brings up the SDIO card behind it and records what
 * it finds (OCR, RCA, CCCR, every function's CIS manufacturer ID) in the
 * device's hardware registry key, value "Probe".
 *
 * The host programming follows the SD Host Controller Simplified Spec; PS4
 * specifics from PS4 Linux (crashniels/linux ps4-linux-6.15.y,
 * drivers/mmc/host/sdhci-pci-core.c, sdhci_aeolia: one slot at BAR0, preset
 * values broken, 31-bit DMA).  Own code, no DMA used here.
 */
#include <ntddk.h>
#include <ntstrsafe.h>
#include <wdmsec.h>
#include <bcrypt.h>
#include <bthdef.h>
#include <bthxddi.h>
#include <initguid.h>
#include "ps4sdio_if.h"

/* Debug build switch: build with PS4SDIO_DEBUG=1 (build.sh passes it on) for
   the verbose traces and the registry copies of the logs ("Probe", "Scan",
   "BtTrace" in the device's hardware key).  Release (the default, the signed
   build): nothing is written to the registry, the BtTrace ring is compiled
   out, the start-up log goes only to the kernel debugger, and no log prints a
   pointer, a physical address, a MAC address or a nearby network's SSID. */
#ifndef PS4SDIO_DEBUG
#define PS4SDIO_DEBUG 0
#endif

/* Pinned SHA-256 of sd8897_uapsta.bin, as 64 hex digits in a string.  This is
   a placeholder: build.sh sets it (/DPS4SDIO_FW_SHA256_HEX="...") from the
   firmware file it is given (FW=path, or ./sd8897_uapsta.bin, the file
   install.ps1 copies to System32\drivers).  Set: the driver loads the
   firmware only if its hash matches (fail closed, a malformed value included).
   Empty: no check, and the driver logs that the firmware is unverified. */
#ifndef PS4SDIO_FW_SHA256_HEX
#define PS4SDIO_FW_SHA256_HEX ""
#endif

/* Class GUID of the child PDOs' device objects (IoCreateDeviceSecure), so the
   SDDL can be overridden per class.  {DC4C9D44-56CC-4C2E-A54F-9E8B0A1A1FBD} */
DEFINE_GUID(GUID_PS4SDIO_CHILD_DEVOBJ_CLASS,
    0xdc4c9d44, 0x56cc, 0x4c2e, 0xa5, 0x4f, 0x9e, 0x8b, 0x0a, 0x1a, 0x1f, 0xbd);

#define R_ARG       0x08
#define R_XFER      0x0C
#define R_CMD       0x0E
#define R_RESP      0x10
#define R_PRESENT   0x24
#define R_HOSTCTL   0x28
#define R_POWER     0x29
#define R_CLOCK     0x2C
#define R_TIMEOUT   0x2E
#define R_RESET     0x2F
#define R_INTSTS    0x30
#define R_INTEN     0x34
#define R_SIGEN     0x38
#define R_CAPS      0x40
#define R_VERSION   0xFE

#define MAGIC_FDO 0x4F444653
#define MAGIC_PDO 0x4F445053
#define BT_RING   64
#define BT_PKT    1100

typedef struct {
    ULONG Magic;                    /* MAGIC_PDO */
    struct _DEV *Parent;
    PDEVICE_OBJECT Self;
    BOOLEAN Present, Started, Removed;
    UCHAR Kind;                     /* KIND_BT / KIND_WLAN */
} CHILD;
#define KIND_BT   0
#define KIND_WLAN 1

typedef struct _DEV {
    ULONG Magic;                    /* MAGIC_FDO */
    PDEVICE_OBJECT Self, Lower, Pdo;
    KMUTEX Bus;                     /* one SDIO transaction at a time */
    BOOLEAN FwReady, BtReady, Stop;
    PETHREAD Thread;
    ULONG BtPort, BtRxUnit;
    CHILD *Bt;
    PDEVICE_OBJECT BtPdo;
    KSPIN_LOCK Lock;                /* BT ring + pending reads */
    LIST_ENTRY Reads[2];            /* pending READ_HCI: [0] events, [1] ACL */
    ULONG RingHead[2], RingTail[2];
    struct { ULONG Len; UCHAR Type; UCHAR Data[BT_PKT]; } Ring[2][BT_RING];
    ULONG BtRx, BtTx, BtDrop;
    /* Wi-Fi (fn1) once the service thread owns the card */
    BOOLEAN WlanUp;
    KEVENT CmdEvt, WrEvt;
    UCHAR CmdBuf[4096];
    ULONG CmdLen;
    ULONG WrBitmap, CurWr, CurRd;
    CHILD *Wlan;
    PDEVICE_OBJECT WlanPdo;
    PVOID CbCtx;
    PS4SDIO_RX_FN RxCb;
    PS4SDIO_EVENT_FN EvCb;
    UCHAR Mac[6];
    ULONG FwRel, FwCap, HtCap, VhtCap;
    ULONG WRx, WTx, WEv, WDrop, RxAgg, TxAgg, XferIrq;
    BOOLEAN NoAgg;
    volatile LONG CmdTimeouts;      /* in a row; 2 = the firmware is gone: reload it */
    volatile BOOLEAN Recovering;
    ULONG Recoveries;
    ULONG AggMask;                  /* registry "Agg": bit 0 RX, bit 1 TX (default 3) */
    KEVENT XferEvt;
    volatile LONG PendCard, PendXfer;
    /* card interrupt (SDHCI bit 8, MSI through the glue) and SDMA bounce buffer */
    PKINTERRUPT Irq;
    PVOID IrqTable;
    KDPC IrqDpc;
    KEVENT IrqEvt;
    volatile LONG Irqs;
    BOOLEAN IrqSeen, FineTimer;
    PDMA_ADAPTER Dma;
    PUCHAR DmaVa;
    PHYSICAL_ADDRESS DmaPa;
    ULONG DmaLen;
    BOOLEAN DmaOk;
    char Trace[32768];
    ULONG TraceLen, TraceSaved;
    KSPIN_LOCK TLock;
    volatile UCHAR *Regs;
    ULONG RegLen;
    char Log[4096];
    PUCHAR Fw;
    ULONG FwLen;
    size_t LogLen;
} DEV;

static UCHAR  rd8 (DEV *d, ULONG o) { return READ_REGISTER_UCHAR ((PUCHAR)(d->Regs + o)); }
static USHORT rd16(DEV *d, ULONG o) { return READ_REGISTER_USHORT((PUSHORT)(d->Regs + o)); }
static ULONG  rd32(DEV *d, ULONG o) { return READ_REGISTER_ULONG ((PULONG)(d->Regs + o)); }
static void   wr8 (DEV *d, ULONG o, UCHAR v)  { WRITE_REGISTER_UCHAR ((PUCHAR)(d->Regs + o), v); }
static void   wr16(DEV *d, ULONG o, USHORT v) { WRITE_REGISTER_USHORT((PUSHORT)(d->Regs + o), v); }
static void   wr32(DEV *d, ULONG o, ULONG v)  { WRITE_REGISTER_ULONG ((PULONG)(d->Regs + o), v); }

static void TrV(DEV *d, const char *fmt, va_list a);
static void Tr(DEV *d, const char *fmt, ...);
static BOOLEAN SyncArmXfer(PVOID ctx);
static BOOLEAN SyncDisarmXfer(PVOID ctx);
static void Logf(DEV *d, const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    char *end = NULL;
    size_t rem = 0;
    if (NT_SUCCESS(RtlStringCbVPrintfExA(d->Log + d->LogLen, sizeof(d->Log) - d->LogLen, &end, &rem, 0, fmt, a)))
        d->LogLen = sizeof(d->Log) - rem;
    va_end(a);
    if (d->WlanUp) { va_start(a, fmt); TrV(d, fmt, a); va_end(a); }   /* errors after start-up go to BtTrace */
}

static void Sleep(ULONG ms)
{
    LARGE_INTEGER t;
    t.QuadPart = -(LONGLONG)ms * 10000;
    KeDelayExecutionThread(KernelMode, FALSE, &t);
}

/* resp: 0 none, 0x02 48-bit no CRC (R4), 0x1A R1/R5/R6, 0x1B R1b */
static NTSTATUS Cmd(DEV *d, UCHAR idx, ULONG arg, USHORT flags, ULONG *resp)
{
    ULONG i;
    for (i = 0; (rd32(d, R_PRESENT) & 3) && i < 1000; i++) KeStallExecutionProcessor(10);
    wr32(d, R_INTSTS, 0xFFFFFFFF);
    wr32(d, R_ARG, arg);
    wr16(d, R_XFER, 0);
    wr16(d, R_CMD, (USHORT)((idx << 8) | flags));
    for (i = 0; i < 100000; i++) {          /* ~1 s */
        ULONG s = rd32(d, R_INTSTS);
        if (s & 0x8000) {
            wr32(d, R_INTSTS, s);
            wr8(d, R_RESET, 6);                 /* CMD + DAT line reset */
            for (i = 0; (rd8(d, R_RESET) & 6) && i < 1000; i++) KeStallExecutionProcessor(10);
            Logf(d, "CMD%u arg %08x error %08x\n", idx, arg, s);
            return STATUS_IO_DEVICE_ERROR;
        }
        if (s & 1) {
            wr32(d, R_INTSTS, 1);
            if (resp) *resp = rd32(d, R_RESP);
            if ((flags & 3) == 3) {             /* busy: wait for transfer complete */
                for (i = 0; !(rd32(d, R_INTSTS) & 2) && i < 100000; i++) KeStallExecutionProcessor(10);
                wr32(d, R_INTSTS, 2);
            }
            return STATUS_SUCCESS;
        }
        KeStallExecutionProcessor(10);
    }
    Logf(d, "CMD%u arg %08x timeout, int %08x present %08x\n", idx, arg, rd32(d, R_INTSTS), rd32(d, R_PRESENT));
    return STATUS_IO_TIMEOUT;
}

static NTSTATUS Cmd52R(DEV *d, ULONG fn, ULONG addr, UCHAR *v)
{
    ULONG r = 0;
    NTSTATUS st = Cmd(d, 52, (fn << 28) | (addr << 9), 0x1A, &r);
    if (NT_SUCCESS(st)) {
        if (r & 0xCB00) { Logf(d, "CMD52 fn%u %05x flags %04x\n", fn, addr, r & 0xFF00); return STATUS_IO_DEVICE_ERROR; }
        *v = (UCHAR)r;
    }
    return st;
}

static ULONG Ptr24(DEV *d, ULONG base)
{
    UCHAR a = 0, b = 0, c = 0;
    Cmd52R(d, 0, base, &a); Cmd52R(d, 0, base + 1, &b); Cmd52R(d, 0, base + 2, &c);
    return a | (b << 8) | ((ULONG)c << 16);
}

static void Cis(DEV *d, ULONG fn, ULONG p)
{
    ULONG n;
    Logf(d, "fn%u CIS @%05x:", fn, p);
    for (n = 0; n < 32 && p && p < 0x20000; n++) {
        UCHAR code = 0, len = 0, i;
        if (!NT_SUCCESS(Cmd52R(d, 0, p, &code)) || code == 0xFF) break;
        if (!NT_SUCCESS(Cmd52R(d, 0, p + 1, &len))) break;
        if (code == 0x20 && len >= 4) {
            UCHAR b[4];
            for (i = 0; i < 4; i++) Cmd52R(d, 0, p + 2 + i, &b[i]);
            Logf(d, " MANFID %04x:%04x", b[0] | (b[1] << 8), b[2] | (b[3] << 8));
        } else if (code == 0x15) {
            char s[64]; UCHAR k = 0;
            for (i = 2; i < len && k < 63; i++) { UCHAR c = 0; Cmd52R(d, 0, p + 2 + i, &c); s[k++] = c ? (char)c : '|'; }
            s[k] = 0;
            Logf(d, " VERS1 '%s'", s);
        } else {
            Logf(d, " %02x/%u", code, len);
        }
        if (len == 0xFF) break;
        p += 2 + len;
    }
    Logf(d, "\n");
}


/*
 * ICC (the system controller's mailbox, glue 00:14.4 BAR4 + 0x184000 and
 * mem 00:14.6 BAR5 + 0x2C000; protocol as Ps4Pkg/Library/Ps4IccLib).  The
 * Wi-Fi/BT module is powered through it: service 5, command 0, argument 3
 * = on (PS4 Linux drivers/ps4/ps4-apcie-icc.c resetBtWlan), command 1 =
 * status.  The hypervisor's fan loop shares the mailbox; it leaves replies
 * that are not its own in the buffer, and so do we.
 */
#define ICC_DOORBELL 0x804
#define ICC_STATUS   0x814
#define ICC_REPLY    0x800
#define ICC_FULL     0x7F0
#define ICC_EMPTY    0x7F4

static ULONG Cfg32(ULONG fn, ULONG off)
{
    ULONG v = 0;
    HalGetBusDataByOffset(PCIConfiguration, 0, (0x14 & 0x1F) | (fn << 5), &v, off, 4);
    return v;
}

static NTSTATUS Icc(DEV *d, UCHAR major, USHORT minor, const UCHAR *data, ULONG len, UCHAR *reply, ULONG rlen)
{
    static USHORT cookie = 0x6000;
    PHYSICAL_ADDRESS pa;
    volatile UCHAR *regs, *spm;
    UCHAR hdr[12];
    USHORT sum = 0, plen = (USHORT)(12 + len < 0x20 ? 0x20 : 12 + len);
    ULONG i;
    NTSTATUS st = STATUS_IO_TIMEOUT;

    pa.QuadPart = (Cfg32(4, 0x20) & ~0xFu) + 0x184000;
    regs = MmMapIoSpaceEx(pa, 0x1000, PAGE_READWRITE | PAGE_NOCACHE);
    pa.QuadPart = (Cfg32(6, 0x24) & ~0xFu) + 0x2C000;
    spm = MmMapIoSpaceEx(pa, 0x1000, PAGE_READWRITE | PAGE_NOCACHE);
    if (!regs || !spm) { st = STATUS_INSUFFICIENT_RESOURCES; goto out; }

    for (i = 0; i < 100 && !(READ_REGISTER_ULONG((PULONG)(spm + ICC_EMPTY)) == 1 && READ_REGISTER_ULONG((PULONG)(spm + ICC_FULL)) == 0); i++)
        Sleep(10);
    if (i == 100) { Logf(d, "ICC request buffer busy\n"); st = STATUS_DEVICE_BUSY; goto out; }

    cookie++;
    hdr[0] = 0x42; hdr[1] = major; hdr[2] = (UCHAR)minor; hdr[3] = (UCHAR)(minor >> 8);
    hdr[4] = hdr[5] = 0; hdr[6] = (UCHAR)cookie; hdr[7] = (UCHAR)(cookie >> 8);
    hdr[8] = (UCHAR)plen; hdr[9] = (UCHAR)(plen >> 8); hdr[10] = hdr[11] = 0;
    for (i = 0; i < 12; i++) sum = (USHORT)(sum + hdr[i]);
    for (i = 0; i < len; i++) sum = (USHORT)(sum + data[i]);
    hdr[10] = (UCHAR)sum; hdr[11] = (UCHAR)(sum >> 8);
    WRITE_REGISTER_ULONG((PULONG)(spm + ICC_EMPTY), 0);
    for (i = 0; i < 12; i++) WRITE_REGISTER_UCHAR((PUCHAR)(spm + i), hdr[i]);
    for (i = 0; i < len; i++) WRITE_REGISTER_UCHAR((PUCHAR)(spm + 12 + i), data[i]);
    for (i = 12 + len; i < 0x20; i++) WRITE_REGISTER_UCHAR((PUCHAR)(spm + i), 0);
    WRITE_REGISTER_ULONG((PULONG)(spm + ICC_FULL), 1);
    WRITE_REGISTER_ULONG((PULONG)(regs + ICC_DOORBELL), 1);

    for (i = 0; i < 300; i++) {                     /* 3 s */
        volatile UCHAR *r = spm + ICC_REPLY;
        if (READ_REGISTER_ULONG((PULONG)(r + ICC_EMPTY)) == 0 && READ_REGISTER_ULONG((PULONG)(r + ICC_FULL)) == 1 &&
            r[0] == 0x42 && r[1] == major && (r[2] | (r[3] << 8)) == (minor | 0x4000) && (r[6] | (r[7] << 8)) == cookie) {
            ULONG k, n = (ULONG)(r[8] | (r[9] << 8));
            for (k = 0; k < rlen && 12 + k < n; k++) reply[k] = r[12 + k];
            WRITE_REGISTER_ULONG((PULONG)(r + ICC_FULL), 0);
            WRITE_REGISTER_ULONG((PULONG)(r + ICC_EMPTY), 1);
            WRITE_REGISTER_ULONG((PULONG)(regs + ICC_STATUS), 1);
            WRITE_REGISTER_ULONG((PULONG)(regs + ICC_DOORBELL), 2);
            st = STATUS_SUCCESS;
            break;
        }
        Sleep(10);
    }
out:
    if (regs) MmUnmapIoSpace((PVOID)regs, 0x1000);
    if (spm) MmUnmapIoSpace((PVOID)spm, 0x1000);
    return st;
}

static void WlanPower(DEV *d)
{
    UCHAR r[8] = {0}, on = 3;
    NTSTATUS st = Icc(d, 5, 1, NULL, 0, r, sizeof(r));
    Logf(d, "ICC bt/wlan status %08x: %02x %02x %02x %02x\n", st, r[0], r[1], r[2], r[3]);
    /* off (2) first: the module still runs whatever firmware Orbis loaded */
    {
        UCHAR off = 2;
        RtlZeroMemory(r, sizeof(r));
        st = Icc(d, 5, 0, &off, 1, r, sizeof(r));
        Logf(d, "ICC bt/wlan off %08x: %02x %02x %02x %02x\n", st, r[0], r[1], r[2], r[3]);
        Sleep(100);
    }
    RtlZeroMemory(r, sizeof(r));
    st = Icc(d, 5, 0, &on, 1, r, sizeof(r));
    Logf(d, "ICC bt/wlan on %08x: %02x %02x %02x %02x\n", st, r[0], r[1], r[2], r[3]);
    Sleep(200);
}

static NTSTATUS Cmd52W(DEV *d, ULONG fn, ULONG addr, UCHAR v);
static void LoadFw(DEV *d);
static void HwSpec(DEV *d);
static void Scan(DEV *d);
static char ScanLog[8192];
static NTSTATUS Cmd53(DEV *d, ULONG fn, ULONG addr, PUCHAR buf, ULONG blocks, BOOLEAN write);

static void Probe(DEV *d)
{
    ULONG i, caps = rd32(d, R_CAPS), base, div, ocr = 0, rca = 0;
    USHORT clk;

    Logf(d, "SDHCI v%u caps %08x %08x present %08x\n", (rd16(d, R_VERSION) & 0xFF) + 1, caps, rd32(d, R_CAPS + 4), rd32(d, R_PRESENT));
    wr8(d, R_RESET, 1);
    for (i = 0; (rd8(d, R_RESET) & 1) && i < 1000; i++) Sleep(1);
    wr32(d, R_SIGEN, 0);                            /* no interrupt signals */
    wr32(d, R_INTEN, 0xFFFF00FF);
    wr8(d, R_TIMEOUT, 0x0E);

    /* power: highest voltage the caps offer (3.3 V) */
    wr8(d, R_POWER, (caps & (1u << 24)) ? 0x0F : (caps & (1u << 25)) ? 0x0D : 0x0B);
    Sleep(20);

    /* 400 kHz: v3 divided clock, divisor = base / (2 * 400k) */
    base = (caps >> 8) & 0xFF;
    if (!base) base = 50;
    div = (base * 1000 + 799) / 800;
    if (div > 0x3FF) div = 0x3FF;
    clk = (USHORT)(((div & 0xFF) << 8) | ((div >> 8) << 6) | 1);
    wr16(d, R_CLOCK, clk);
    for (i = 0; !(rd16(d, R_CLOCK) & 2) && i < 100; i++) Sleep(1);
    wr16(d, R_CLOCK, clk | 4);
    wr8(d, R_HOSTCTL, 0);                           /* 1-bit, normal speed */
    Sleep(10);
    Logf(d, "base %u MHz div %u clock %04x power %02x present %08x\n", base, div, rd16(d, R_CLOCK), rd8(d, R_POWER), rd32(d, R_PRESENT));

    Cmd(d, 0, 0, 0, NULL);
    Sleep(5);
    if (!NT_SUCCESS(Cmd(d, 5, 0, 0x02, &ocr))) { Logf(d, "no SDIO card (CMD5)\n"); return; }
    Logf(d, "CMD5 OCR %08x (%u functions, mem %u)\n", ocr, (ocr >> 28) & 7, (ocr >> 27) & 1);
    for (i = 0; i < 100; i++) {
        if (!NT_SUCCESS(Cmd(d, 5, (ocr & 0x00300000) ? 0x00300000 : (ocr & 0x00FF8000), 0x02, &ocr))) return;
        if (ocr & 0x80000000) break;
        Sleep(10);
    }
    Logf(d, "ready OCR %08x after %u\n", ocr, i);
    if (!NT_SUCCESS(Cmd(d, 3, 0, 0x1A, &rca))) return;
    rca >>= 16;
    if (!NT_SUCCESS(Cmd(d, 7, rca << 16, 0x1B, NULL))) return;
    Logf(d, "RCA %04x selected\n", rca);

    {
        UCHAR cccr[0x14];
        for (i = 0; i < sizeof(cccr); i++) if (!NT_SUCCESS(Cmd52R(d, 0, i, &cccr[i]))) return;
        Logf(d, "CCCR:");
        for (i = 0; i < sizeof(cccr); i++) Logf(d, " %02x", cccr[i]);
        Logf(d, "\n");
    }
    Cis(d, 0, Ptr24(d, 0x09));
    for (i = 1; i <= ((ocr >> 28) & 7); i++) {
        UCHAR fbr = 0;
        Cmd52R(d, 0, i * 0x100, &fbr);
        Logf(d, "fn%u FBR class %02x ", i, fbr & 0x0F);
        Cis(d, i, Ptr24(d, i * 0x100 + 0x09));
    }

    /* 4-bit bus (CCCR 0x07), 25 MHz, function 1 on, 256-byte blocks */
    {
        UCHAR v = 0;
        Cmd52R(d, 0, 0x07, &v);
        if (NT_SUCCESS(Cmd52W(d, 0, 0x07, (UCHAR)((v & ~3) | 2)))) wr8(d, R_HOSTCTL, rd8(d, R_HOSTCTL) | 2);
        /* high speed (CCCR 0x13 SHS -> EHS): 50 MHz, host control high-speed bit; else 25 MHz */
        {
            UCHAR hs = 0;
            Cmd52R(d, 0, 0x13, &hs);
            if ((hs & 1) && NT_SUCCESS(Cmd52W(d, 0, 0x13, (UCHAR)(hs | 2)))) {
                wr8(d, R_HOSTCTL, rd8(d, R_HOSTCTL) | 4);
                clk = (USHORT)((2 << 8) | 1);       /* 200 MHz / (2 * 2) */
            } else clk = (USHORT)((4 << 8) | 1);    /* 200 MHz / (2 * 4) */
        }
        wr16(d, R_CLOCK, 0);
        wr16(d, R_CLOCK, clk);
        for (i = 0; !(rd16(d, R_CLOCK) & 2) && i < 100; i++) Sleep(1);
        wr16(d, R_CLOCK, clk | 4);
        Cmd52W(d, 0, 0x110, 0x00); Cmd52W(d, 0, 0x111, 0x01);
        Cmd52R(d, 0, 0x02, &v);
        Cmd52W(d, 0, 0x02, v | 2);
        for (i = 0; i < 100; i++) { v = 0; Cmd52R(d, 0, 0x03, &v); if (v & 2) break; Sleep(10); }
        Logf(d, "fn1 %s after %u ms, bus %02x clock %04x\n", (v & 2) ? "ready" : "NOT ready", i * 10, rd8(d, R_HOSTCTL), rd16(d, R_CLOCK));
        if (!(v & 2)) return;
    }
    LoadFw(d);
}


/* ---- SDIO data transfers (CMD53, PIO through the buffer data port) ---- */
#define R_BLKSIZE  0x04
#define R_BLKCNT   0x06
#define R_DATA     0x20

static NTSTATUS Cmd52W(DEV *d, ULONG fn, ULONG addr, UCHAR v)
{
    ULONG r = 0;
    NTSTATUS st = Cmd(d, 52, 0x80000000 | (fn << 28) | (addr << 9) | v, 0x1A, &r);
    if (NT_SUCCESS(st) && (r & 0xCB00)) { Logf(d, "CMD52W fn%u %05x flags %04x\n", fn, addr, r & 0xFF00); st = STATUS_IO_DEVICE_ERROR; }
    return st;
}

static NTSTATUS WaitInt(DEV *d, ULONG bit)
{
    ULONG i, s;
    for (i = 0; i < 200000; i++) {          /* ~2 s */
        s = rd32(d, R_INTSTS);
        if (s & 0x8000) { wr32(d, R_INTSTS, s); Logf(d, "data error %08x\n", s); return STATUS_IO_DEVICE_ERROR; }
        if (s & bit) { wr32(d, R_INTSTS, bit); return STATUS_SUCCESS; }
        KeStallExecutionProcessor(10);
    }
    Logf(d, "data timeout waiting %x, int %08x present %08x\n", bit, rd32(d, R_INTSTS), rd32(d, R_PRESENT));
    return STATUS_IO_TIMEOUT;
}

/* SDMA through the common buffer: one copy, no register-per-word PIO */
static NTSTATUS Cmd53Dma(DEV *d, ULONG fn, ULONG argMode, ULONG addr, PUCHAR buf, ULONG blocks, ULONG bsz, BOOLEAN write)
{
    ULONG i, r, len = blocks * bsz, s;
    NTSTATUS st = STATUS_SUCCESS;
    if (write) RtlCopyMemory(d->DmaVa, buf, len);
    for (i = 0; (rd32(d, R_PRESENT) & 3) && i < 100000; i++) KeStallExecutionProcessor(1);
    wr32(d, R_INTSTS, 0xFFFFFEFF);
    wr32(d, 0x00, d->DmaPa.LowPart);                       /* SDMA system address */
    wr16(d, R_BLKSIZE, (USHORT)((7 << 12) | bsz));           /* 512 KiB boundary: never crossed */
    wr16(d, R_BLKCNT, (USHORT)blocks);
    wr32(d, R_ARG, (write ? 0x80000000 : 0) | (fn << 28) | argMode | ((addr & 0x1FFFF) << 9) | ((argMode & 0x08000000) ? (blocks & 0x1FF) : (bsz & 0x1FF)));
    wr16(d, R_XFER, (USHORT)(0x01 | 0x02 | (blocks > 1 ? 0x20 : 0) | (write ? 0 : 0x10)));
    wr16(d, R_CMD, (USHORT)((53 << 8) | 0x3A));
    st = WaitInt(d, 1);
    if (!NT_SUCCESS(st)) goto fail;
    r = rd32(d, R_RESP);
    if (r & 0xCB00) { Logf(d, "CMD53 R5 %04x\n", r & 0xFF00); st = STATUS_IO_DEVICE_ERROR; goto fail; }
    if (len >= 2048 && (d->AggMask & 4) && d->Irq && d->IrqSeen && !(rd32(d, R_INTSTS) & 0x8002)) {
        /* a long transfer (2 KiB = 80 us at 50 MHz): sleep on the transfer-complete interrupt
           instead of spinning; the status bit stays set for the loop below */
        LARGE_INTEGER w;
        w.QuadPart = -10LL * 100000;                         /* 100 ms */
        KeClearEvent(&d->XferEvt);
        KeSynchronizeExecution(d->Irq, SyncArmXfer, d);
        if (KeWaitForSingleObject(&d->XferEvt, Executive, KernelMode, FALSE, &w) == STATUS_SUCCESS) d->XferIrq++;
        KeSynchronizeExecution(d->Irq, SyncDisarmXfer, d);
    }
    for (i = 0; i < 2000000; i++) {                          /* ~2 s */
        s = rd32(d, R_INTSTS);
        if (s & 0x8000) { wr32(d, R_INTSTS, s); Logf(d, "DMA data error %08x\n", s); st = STATUS_IO_DEVICE_ERROR; goto fail; }
        if (s & 0x08) { wr32(d, R_INTSTS, 0x08); wr32(d, 0x00, rd32(d, 0x00)); }   /* boundary: continue */
        if (s & 0x02) { wr32(d, R_INTSTS, 0x02); break; }
        KeStallExecutionProcessor(1);
    }
    if (i == 2000000) { Logf(d, "DMA timeout int %08x\n", rd32(d, R_INTSTS)); st = STATUS_IO_TIMEOUT; goto fail; }
    if (!write) RtlCopyMemory(buf, d->DmaVa, len);
    d->DmaOk = TRUE;
    return STATUS_SUCCESS;
fail:
    wr8(d, R_RESET, 6);
    for (i = 0; (rd8(d, R_RESET) & 6) && i < 1000; i++) KeStallExecutionProcessor(10);
    if (!d->DmaOk) { d->DmaLen = 0; Tr(d, "SDMA failed before it ever worked: PIO from now on\n"); }
    return st;
}

/* fixed-address block transfer (sdio_writesb / sdio_readsb), 256-byte blocks */
static NTSTATUS Cmd53b(DEV *d, ULONG fn, ULONG addr, PUCHAR buf, ULONG blocks, ULONG bsz, BOOLEAN write)
{
    ULONG i, b, r = 0;
    NTSTATUS st;
    if (d->DmaVa && blocks * bsz <= d->DmaLen) return Cmd53Dma(d, fn, 0x08000000, addr, buf, blocks, bsz, write);
    for (i = 0; (rd32(d, R_PRESENT) & 3) && i < 100000; i++) KeStallExecutionProcessor(10);
    wr32(d, R_INTSTS, 0xFFFFFFFF);
    wr16(d, R_BLKSIZE, (USHORT)bsz);
    wr16(d, R_BLKCNT, (USHORT)blocks);
    wr32(d, R_ARG, (write ? 0x80000000 : 0) | (fn << 28) | 0x08000000 | ((addr & 0x1FFFF) << 9) | (blocks & 0x1FF));
    wr16(d, R_XFER, (USHORT)(0x02 | (blocks > 1 ? 0x20 : 0) | (write ? 0 : 0x10)));
    wr16(d, R_CMD, (USHORT)((53 << 8) | 0x3A));
    st = WaitInt(d, 1);
    if (!NT_SUCCESS(st)) goto fail;
    r = rd32(d, R_RESP);
    if (r & 0xCB00) { Logf(d, "CMD53 R5 %04x\n", r & 0xFF00); st = STATUS_IO_DEVICE_ERROR; goto fail; }
    for (b = 0; b < blocks; b++) {
        st = WaitInt(d, write ? 0x10 : 0x20);
        if (!NT_SUCCESS(st)) goto fail;
        for (i = 0; i < bsz; i += 4) {
            if (write) wr32(d, R_DATA, *(ULONG UNALIGNED *)(buf + b * bsz + i));
            else *(ULONG UNALIGNED *)(buf + b * bsz + i) = rd32(d, R_DATA);
        }
    }
    st = WaitInt(d, 2);
    if (NT_SUCCESS(st)) return st;
fail:
    wr8(d, R_RESET, 6);
    for (i = 0; (rd8(d, R_RESET) & 6) && i < 1000; i++) KeStallExecutionProcessor(10);
    return st;
}

static NTSTATUS Cmd53(DEV *d, ULONG fn, ULONG addr, PUCHAR buf, ULONG blocks, BOOLEAN write)
{
    return Cmd53b(d, fn, addr, buf, blocks, 256, write);
}

static UCHAR Rf1(DEV *d, ULONG a) { UCHAR v = 0; Cmd52R(d, 1, a, &v); return v; }

/*
 * Firmware download as mwifiex_prog_fw_w_helper (Marvell SD8897 register map
 * from mwifiex sdio.c mwifiex_reg_sd8897): poll card status (0x50) for
 * IO_READY|DN_LD_CARD_RDY, read the length the card wants (0x60/0x61, bit 0
 * = CRC error, resend), push it in 256-byte blocks to MEM_PORT 0x10000; the
 * firmware reports 0xFEDC in 0xC0/0xC1 when it runs.
 */
static void LoadFw(DEV *d)
{
    ULONG off = 0, tries, crc = 0, chunks = 0;
    USHORT fws;
    UCHAR *buf;
    LARGE_INTEGER t0, t1, f;

    fws = (USHORT)(Rf1(d, 0xC0) | (Rf1(d, 0xC1) << 8));
    Logf(d, "fw status %04x winner-reg %02x\n", fws, Rf1(d, 0xC0));
    if (fws == 0xFEDC) { Logf(d, "firmware already running\n"); return; }
    if (!d->Fw) { Logf(d, "no firmware file\n"); return; }
    buf = ExAllocatePoolWithTag(NonPagedPoolNx, 2560, 'dsP4');
    if (!buf) return;
    t0 = KeQueryPerformanceCounter(&f);
    for (;;) {
        USHORT len = 0;
        ULONG tx, blocks;
        for (tries = 0; tries < 1000; tries++) {
            if ((Rf1(d, 0x50) & 0x09) == 0x09) break;
            KeStallExecutionProcessor(20);
        }
        if (tries == 1000) { Logf(d, "card status timeout @%u (%02x)\n", off, Rf1(d, 0x50)); break; }
        if (off >= d->FwLen) break;
        for (tries = 0; tries < 1000 && !len; tries++) {
            len = (USHORT)(Rf1(d, 0x60) | (Rf1(d, 0x61) << 8));
            if (!len) KeStallExecutionProcessor(20);
        }
        if (!len || len > 2312) { Logf(d, "bad length %u @%u\n", len, off); break; }
        if (len & 1) {
            if (++crc > 2) { Logf(d, "CRC retries exhausted @%u\n", off); break; }
            len &= ~1; tx = 0;
        } else {
            crc = 0;
            tx = len;
            if (d->FwLen - off < tx) tx = d->FwLen - off;
            RtlZeroMemory(buf, 2560);
            RtlCopyMemory(buf, d->Fw + off, tx);
        }
        blocks = ((tx ? tx : len) + 255) / 256;
        if (!NT_SUCCESS(Cmd53(d, 1, 0x10000, buf, blocks, TRUE))) {
            Logf(d, "write failed @%u\n", off);
            Cmd52W(d, 1, 0x00, 0x04);
            break;
        }
        off += tx;
        chunks++;
    }
    t1 = KeQueryPerformanceCounter(NULL);
    Logf(d, "downloaded %u/%u bytes in %u chunks, %u ms\n", off, d->FwLen, chunks,
         (ULONG)((t1.QuadPart - t0.QuadPart) * 1000 / f.QuadPart));
    ExFreePool(buf);
    for (tries = 0; tries < 50; tries++) {
        fws = (USHORT)(Rf1(d, 0xC0) | (Rf1(d, 0xC1) << 8));
        if (fws == 0xFEDC) break;
        Sleep(100);
    }
    Logf(d, "fw status %04x after %u ms -> %s\n", fws, tries * 100, fws == 0xFEDC ? "FIRMWARE READY" : "not ready");
    if (fws == 0xFEDC) { d->FwReady = TRUE; HwSpec(d); }
}

/*
 * Host command channel (mwifiex sdio.c, SD8897 "new mode"): after the
 * firmware runs, enable CMD53 new mode (0xCD bit0), command-port read
 * length (0xB8 bit2) and auto re-enable (0xB9 bit0, 0xCC bit4), make the
 * interrupt status (0x03) clear on read (0x01) and unmask it (0x02).
 * A command goes to port 0x18000 (MEM_PORT | CMD_PORT_SLCT) with a 4-byte
 * SDIO header (length, type 1 = command); its response is announced by
 * status bit 0x40, length in 0xB4/0xB5, read back from the same port.
 */
static UCHAR Seq;

static NTSTATUS SdioInit(DEV *d)
{
    Cmd52W(d, 1, 0xCD, Rf1(d, 0xCD) | 0x01);
    Cmd52W(d, 1, 0xB8, Rf1(d, 0xB8) | 0x04);
    Cmd52W(d, 1, 0xB9, Rf1(d, 0xB9) | 0x01);
    Cmd52W(d, 1, 0x01, Rf1(d, 0x01) | 0xFF);
    Cmd52W(d, 1, 0xCC, Rf1(d, 0xCC) | 0x10);
    return Cmd52W(d, 1, 0x02, 0xC3);
}

static NTSTATUS HostCmd(DEV *d, USHORT id, const UCHAR *pl, USHORT plen, UCHAR *resp, ULONG rcap, ULONG *rlen)
{
    static UCHAR buf[4096];
    ULONG i, len = 4 + 8 + plen, n;
    UCHAR st = 0, seen = 0;

    if (len > 2048) return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(buf, sizeof(buf));
    buf[0] = (UCHAR)len; buf[1] = (UCHAR)(len >> 8); buf[2] = 1;        /* SDIO header: type command */
    buf[4] = (UCHAR)id; buf[5] = (UCHAR)(id >> 8);
    buf[6] = (UCHAR)(8 + plen); buf[7] = (UCHAR)((8 + plen) >> 8);
    buf[8] = ++Seq;
    if (plen) RtlCopyMemory(buf + 12, pl, plen);
    if (!NT_SUCCESS(Cmd53(d, 1, 0x18000, buf, (len + 255) / 256, TRUE))) { Logf(d, "cmd %04x write failed\n", id); return STATUS_IO_DEVICE_ERROR; }
    for (i = 0; i < 1000; i++) {            /* 5 s (scans) */
        st = Rf1(d, 0x03);
        seen |= st;
        if (st & 0x40) break;
        Sleep(5);
    }
    if (!(st & 0x40)) { Logf(d, "cmd %04x: no response (status seen %02x)\n", id, seen); return STATUS_IO_TIMEOUT; }
    n = Rf1(d, 0xB4) | (Rf1(d, 0xB5) << 8);
    if (!n || n > 4096) { Logf(d, "cmd %04x: bad response length %u\n", id, n); return STATUS_IO_DEVICE_ERROR; }
    RtlZeroMemory(buf, sizeof(buf));
    if (!NT_SUCCESS(Cmd53(d, 1, 0x18000, buf, (n + 255) / 256, FALSE))) { Logf(d, "cmd %04x read failed\n", id); return STATUS_IO_DEVICE_ERROR; }
    n = buf[0] | (buf[1] << 8);
    if ((buf[2] | (buf[3] << 8)) != 1 || (buf[4] | (buf[5] << 8)) != (id | 0x8000)) {
        Logf(d, "cmd %04x: unexpected reply type %04x id %04x\n", id, buf[2] | (buf[3] << 8), buf[4] | (buf[5] << 8));
        return STATUS_IO_DEVICE_ERROR;
    }
    if (buf[10] | buf[11]) { Logf(d, "cmd %04x: result %04x\n", id, buf[10] | (buf[11] << 8)); return STATUS_UNSUCCESSFUL; }
    n = n > 12 ? n - 12 : 0;
    if (n > rcap) n = rcap;
    RtlCopyMemory(resp, buf + 12, n);
    if (rlen) *rlen = n;
    return STATUS_SUCCESS;
}

static void HwSpec(DEV *d)
{
    UCHAR pl[62] = {0}, r[256] = {0};
    ULONG n = 0, fw;
    if (!NT_SUCCESS(SdioInit(d))) { Logf(d, "sdio init failed\n"); return; }
    if (!NT_SUCCESS(HostCmd(d, 0x0003, pl, sizeof(pl), r, sizeof(r), &n))) return;
    fw = r[18] | (r[19] << 8) | (r[20] << 16) | ((ULONG)r[21] << 24);
    RtlCopyMemory(d->Mac, r + 8, 6);
    d->FwRel = fw;
    d->FwCap = r[34] | (r[35] << 8) | (r[36] << 16) | ((ULONG)r[37] << 24);
    d->HtCap = r[38] | (r[39] << 8) | (r[40] << 16) | ((ULONG)r[41] << 24);
    d->VhtCap = r[55] | (r[56] << 8) | (r[57] << 16) | ((ULONG)r[58] << 24);
#if PS4SDIO_DEBUG
    Logf(d, "HW_SPEC: if %u ver %u MAC %02x:%02x:%02x:%02x:%02x:%02x region %04x ant %u fw %u.%u.%u.p%u cap %08x 11n %08x mp_end_port %u 11ac %08x\n",
         r[0] | (r[1] << 8), r[2] | (r[3] << 8), r[8], r[9], r[10], r[11], r[12], r[13],
         r[14] | (r[15] << 8), r[16] | (r[17] << 8),
         (fw >> 16) & 0xFF, (fw >> 8) & 0xFF, fw & 0xFF, fw >> 24,
         r[34] | (r[35] << 8) | (r[36] << 16) | ((ULONG)r[37] << 24),
         r[38] | (r[39] << 8) | (r[40] << 16) | ((ULONG)r[41] << 24),
         r[43] | (r[44] << 8),
         r[55] | (r[56] << 8) | (r[57] << 16) | ((ULONG)r[58] << 24));
#else
    Logf(d, "HW_SPEC: if %u ver %u fw %u.%u.%u.p%u\n", r[0] | (r[1] << 8), r[2] | (r[3] << 8),
         (fw >> 16) & 0xFF, (fw >> 8) & 0xFF, fw & 0xFF, fw >> 24);
#endif
}

/*
 * Scan (HostCmd 0x0006, mwifiex scan.c): bss_mode 3 (any) + broadcast BSSID
 * + TLV 0x0101 channel list, four channels per command like mwifiex.  The
 * response is a list of {le16 size, BSSID, RSSI (-dBm), TSF, interval, cap,
 * IEs}.  The results stay on the console (registry "Scan").
 */
static char ScanLog[8192];
static size_t ScanLen;

static void ScanAdd(const char *fmt, ...)
{
#if PS4SDIO_DEBUG
    va_list a; char *end = NULL; size_t rem = 0;
    va_start(a, fmt);
    if (NT_SUCCESS(RtlStringCbVPrintfExA(ScanLog + ScanLen, sizeof(ScanLog) - ScanLen, &end, &rem, 0, fmt, a)))
        ScanLen = sizeof(ScanLog) - rem;
    va_end(a);
#else
    UNREFERENCED_PARAMETER(fmt);            /* SSIDs of nearby networks stay out of release builds */
#endif
}

static ULONG ScanBatch(DEV *d, const UCHAR *ch, ULONG nch, UCHAR band)
{
    static UCHAR pl[64], r[4096];
    ULONG i, n = 0, found = 0, off, left;
    RtlZeroMemory(pl, sizeof(pl));
    pl[0] = 3;
    RtlFillMemory(pl + 1, 6, 0xFF);
    pl[7] = 0x01; pl[8] = 0x01; pl[9] = (UCHAR)(nch * 7); pl[10] = 0;
    for (i = 0; i < nch; i++) {
        UCHAR *c = pl + 11 + i * 7;
        BOOLEAN passive = band && ch[i] >= 52 && ch[i] <= 144;     /* DFS */
        c[0] = band; c[1] = ch[i]; c[2] = passive ? 1 : 0;
        c[3] = 0; c[4] = 0; c[5] = passive ? 110 : 100; c[6] = 0;
    }
    if (!NT_SUCCESS(HostCmd(d, 0x0006, pl, (USHORT)(11 + nch * 7), r, sizeof(r), &n)) || n < 3) return 0;
    left = r[0] | (r[1] << 8);
    off = 3;
    for (i = 0; i < r[2] && off + 2 <= 3 + left && off + 2 <= n; i++) {
        ULONG sz = r[off] | (r[off + 1] << 8), p, end;
        UCHAR *b = r + off + 2, chan = 0, ssid[33] = {0}, slen = 0;
        USHORT cap;
        if (!sz || off + 2 + sz > n) break;
        cap = (USHORT)(b[6 + 1 + 8 + 2] | (b[6 + 1 + 8 + 3] << 8));
        end = sz;
        for (p = 6 + 1 + 12; p + 2 <= end; p += 2 + b[p + 1]) {
            if (b[p] == 0 && b[p + 1] <= 32) { slen = b[p + 1]; RtlCopyMemory(ssid, b + p + 2, slen); }
            if (b[p] == 3) chan = b[p + 2];
        }
        for (p = 0; p < slen; p++) if (ssid[p] < 0x20 || ssid[p] > 0x7E) ssid[p] = '?';
        ScanAdd("ch %3u %4d dBm %s '%s'\n", chan, -(int)b[6], (cap & 0x10) ? "sec " : "open", ssid);
        found++;
        off += 2 + sz;
    }
    return found;
}

static void Scan(DEV *d)
{
    static const UCHAR g[] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13 };
    static const UCHAR a[] = { 36, 40, 44, 48, 52, 56, 60, 64, 100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144, 149, 153, 157, 161, 165 };
    ULONG i, total = 0;
    LARGE_INTEGER t0, t1, f;
    UCHAR z = 0;
    HostCmd(d, 0x00A9, &z, 0, NULL, 0, NULL);       /* FUNC_INIT */
    ScanLen = 0; ScanLog[0] = 0;
    t0 = KeQueryPerformanceCounter(&f);
    for (i = 0; i < sizeof(g); i += 4) total += ScanBatch(d, g + i, min(4, sizeof(g) - i), 0);
    for (i = 0; i < sizeof(a); i += 4) total += ScanBatch(d, a + i, min(4, sizeof(a) - i), 1);
    t1 = KeQueryPerformanceCounter(NULL);
    Logf(d, "scan: %u BSS entries (2.4 + 5 GHz) in %u ms\n", total, (ULONG)((t1.QuadPart - t0.QuadPart) * 1000 / f.QuadPart));
}

static int HexNibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* SHA-256 of d->Fw against PS4SDIO_FW_SHA256_HEX (BCrypt, ksecdd).  No pinned
   hash: TRUE, logged as unverified.  Pinned: TRUE only on a match; a malformed
   pin or any BCrypt failure is a mismatch (fail closed). */
static BOOLEAN FwHashOk(DEV *d)
{
    static const char want[] = PS4SDIO_FW_SHA256_HEX;
    UCHAR pin[32], got[32];
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_HASH_HANDLE hh = NULL;
    NTSTATUS st;
    ULONG i;

    if (sizeof(want) == 1) {
        Logf(d, "firmware hash not pinned in this build: firmware unverified\n");
        return TRUE;
    }
    if (sizeof(want) != 65) { Logf(d, "firmware hash pin malformed: firmware refused\n"); return FALSE; }
    for (i = 0; i < 32; i++) {
        int hi = HexNibble(want[2 * i]), lo = HexNibble(want[2 * i + 1]);
        if (hi < 0 || lo < 0) { Logf(d, "firmware hash pin malformed: firmware refused\n"); return FALSE; }
        pin[i] = (UCHAR)((hi << 4) | lo);
    }
    st = BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0);
    if (NT_SUCCESS(st)) st = BCryptCreateHash(alg, &hh, NULL, 0, NULL, 0, 0);
    if (NT_SUCCESS(st)) st = BCryptHashData(hh, d->Fw, d->FwLen, 0);
    if (NT_SUCCESS(st)) st = BCryptFinishHash(hh, got, sizeof(got), 0);
    if (hh) BCryptDestroyHash(hh);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    if (!NT_SUCCESS(st)) { Logf(d, "firmware hash failed %08x: firmware refused\n", st); return FALSE; }
    if (RtlCompareMemory(got, pin, sizeof(pin)) != sizeof(pin)) {
        Logf(d, "firmware SHA-256 does not match the pinned hash: firmware refused\n");
        return FALSE;
    }
    return TRUE;
}

static void ReadFwFile(DEV *d)
{
    UNICODE_STRING n = RTL_CONSTANT_STRING(L"\\SystemRoot\\System32\\drivers\\sd8897_uapsta.bin");
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK io;
    FILE_STANDARD_INFORMATION si;
    HANDLE h;
    InitializeObjectAttributes(&oa, &n, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (!NT_SUCCESS(ZwCreateFile(&h, GENERIC_READ | SYNCHRONIZE, &oa, &io, NULL, 0, FILE_SHARE_READ, FILE_OPEN,
                                 FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0))) {
        Logf(d, "cannot open %wZ\n", &n);
        return;
    }
    if (NT_SUCCESS(ZwQueryInformationFile(h, &io, &si, sizeof(si), FileStandardInformation)) &&
        si.EndOfFile.QuadPart > 0 && si.EndOfFile.QuadPart < 4 * 1024 * 1024) {
        d->FwLen = si.EndOfFile.LowPart;
        d->Fw = ExAllocatePoolWithTag(NonPagedPoolNx, d->FwLen, 'wfP4');
        if (d->Fw && (!NT_SUCCESS(ZwReadFile(h, NULL, NULL, NULL, &io, d->Fw, d->FwLen, NULL, NULL)) ||
                      io.Information != d->FwLen)) {
            ExFreePool(d->Fw); d->Fw = NULL;
        }
        if (d->Fw && !FwHashOk(d)) {
            ExFreePool(d->Fw); d->Fw = NULL;
        }
        if (!d->Fw) d->FwLen = 0;
    }
    ZwClose(h);
    Logf(d, "firmware %u bytes %s\n", d->FwLen, d->Fw ? "loaded" : "unreadable");
}

static void SaveLog(DEV *d)
{
#if PS4SDIO_DEBUG
    HANDLE k;
    if (NT_SUCCESS(IoOpenDeviceRegistryKey(d->Pdo, PLUGPLAY_REGKEY_DEVICE, KEY_WRITE, &k))) {
        UNICODE_STRING n = RTL_CONSTANT_STRING(L"Probe");
        ANSI_STRING a; UNICODE_STRING u;
        RtlInitAnsiString(&a, d->Log);
        if (NT_SUCCESS(RtlAnsiStringToUnicodeString(&u, &a, TRUE))) {
            ZwSetValueKey(k, &n, 0, REG_SZ, u.Buffer, u.Length + sizeof(WCHAR));
            RtlFreeUnicodeString(&u);
        }
        {
            UNICODE_STRING sn = RTL_CONSTANT_STRING(L"Scan");
            RtlInitAnsiString(&a, ScanLog);
            if (NT_SUCCESS(RtlAnsiStringToUnicodeString(&u, &a, TRUE))) {
                ZwSetValueKey(k, &sn, 0, REG_SZ, u.Buffer, u.Length + sizeof(WCHAR));
                RtlFreeUnicodeString(&u);
            }
        }
        ZwClose(k);
    }
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "ps4sdio: %s", d->Log);
#else
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL, "ps4sdio: %s", d->Log);
#endif
}

/*
 * ---- Bluetooth: SDIO function 2 (Marvell SD8897), HCI over SDIO ----
 *
 * Ideas from Linux drivers/bluetooth/btmrvl_sdio.c (btmrvl_reg_8897) and
 * btmrvl_main.c; own code.  fn2 shares the firmware the WLAN side loaded.
 * fn2 registers: 0x01 int reset-on-read, 0x02 int mask, 0x03 int status
 * (bit0 upload = packet for us, bit1 download done), 0x50 card status
 * (bit0 download ready, bit3 IO ready), 0xC2 rx length in units of
 * 1 << [0xC3], 0xCC misc (bit4 auto re-enable), 0xD8-0xDA I/O port.
 * Each packet carries a 4-byte header: 24-bit length (incl. header) and
 * the HCI packet type (0xFE = Marvell vendor command).  64-byte blocks.
 */
static UCHAR Rf2(DEV *d, ULONG a) { UCHAR v = 0; Cmd52R(d, 2, a, &v); return v; }

static NTSTATUS BtWriteLocked(DEV *d, UCHAR type, const UCHAR *data, ULONG len)
{
    static UCHAR buf[BT_PKT + 128];
    ULONG tot;
    if (len > BT_PKT) return STATUS_INVALID_BUFFER_SIZE;   /* before len + 4, which could wrap */
    tot = len + 4;
    /* btmrvl_sdio_host_to_card writes without polling the card status */
    RtlZeroMemory(buf, (tot + 63) & ~63);
    buf[0] = (UCHAR)tot; buf[1] = (UCHAR)(tot >> 8); buf[2] = (UCHAR)(tot >> 16); buf[3] = type;
    RtlCopyMemory(buf + 4, data, len);
    return Cmd53b(d, 2, d->BtPort, buf, (tot + 63) / 64, 64, TRUE);
}

/* one packet from the card, or 0 */
static ULONG BtReadLocked(DEV *d, UCHAR *type, UCHAR *out, ULONG cap)
{
    static UCHAR buf[4096];
    ULONG len = (ULONG)Rf2(d, 0xC2) << d->BtRxUnit, n;
    if (len <= 4 || len > sizeof(buf)) { d->BtDrop++; return 0; }
    if (!NT_SUCCESS(Cmd53b(d, 2, d->BtPort, buf, (len + 63) / 64, 64, FALSE))) { d->BtDrop++; return 0; }
    n = buf[0] | (buf[1] << 8) | ((ULONG)buf[2] << 16);
    if (n <= 4 || n > len) { d->BtDrop++; return 0; }
    n -= 4;
    if (n > cap) { d->BtDrop++; return 0; }
    *type = buf[3];
    RtlCopyMemory(out, buf + 4, n);
    return n;
}

static void BtDeliver(DEV *d, UCHAR type, const UCHAR *data, ULONG len);

static void BtInit(DEV *d)
{
    UCHAR v = 0, t = 0, ev[260], cmd[4] = { 0x5B, 0xFC, 1, 0xF1 };     /* BT_CMD_MODULE_CFG_REQ, MODULE_BRINGUP_REQ */
    ULONG i, n = 0;

    Cmd52W(d, 0, 0x210, 64); Cmd52W(d, 0, 0x211, 0);                    /* fn2 block size */
    Cmd52R(d, 0, 0x02, &v);
    Cmd52W(d, 0, 0x02, v | 4);
    for (i = 0; i < 100; i++) { v = 0; Cmd52R(d, 0, 0x03, &v); if (v & 4) break; Sleep(10); }
    if (!(v & 4)) { Logf(d, "BT: fn2 not ready\n"); return; }
    d->BtPort = Rf2(d, 0xD8) | (Rf2(d, 0xD9) << 8) | ((ULONG)Rf2(d, 0xDA) << 16);
    d->BtRxUnit = Rf2(d, 0xC3);
    if (d->BtRxUnit > 12) { Logf(d, "BT: bad rx unit %u\n", d->BtRxUnit); return; }   /* a shift count from the card */
    Cmd52W(d, 2, 0x01, Rf2(d, 0x01) | 0x3F);
    Cmd52W(d, 2, 0xCC, Rf2(d, 0xCC) | 0x10);
    Cmd52W(d, 2, 0x02, 0x03);
    Logf(d, "BT: fn2 port %05x rx unit %u fw %02x%02x\n", d->BtPort, d->BtRxUnit, Rf2(d, 0xC1), Rf2(d, 0xC0));
    {
        NTSTATUS st = STATUS_DEVICE_BUSY;
        for (i = 0; i < 20 && !NT_SUCCESS(st); i++) {
            st = BtWriteLocked(d, 0xFE, cmd, sizeof(cmd));
            if (!NT_SUCCESS(st)) Sleep(50);
        }
        Logf(d, "BT: bring-up write %08x after %u tries, card status %02x int %02x\n", st, i, Rf2(d, 0x50), Rf2(d, 0x03));
        if (!NT_SUCCESS(st)) return;
    }
    for (i = 0; i < 200; i++) {
        if (Rf2(d, 0x03) & 1) {
            n = BtReadLocked(d, &t, ev, sizeof(ev));
            if (n) break;
        }
        Sleep(5);
    }
    Logf(d, "BT: bring-up reply type %02x len %u: %02x %02x %02x %02x %02x %02x\n", t, n, ev[0], ev[1], ev[2], ev[3], ev[4], ev[5]);
    d->BtReady = n != 0;
}

/* ---- BTHX: BthMini (inbox, bth.inf MS_BTHX_BTHMINI) on our child PDO ---- */
#define RD_CTX_HDR FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data)


static void Tr(DEV *d, const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    TrV(d, fmt, a);
    va_end(a);
}

static void TrV(DEV *d, const char *fmt, va_list a)
{
#if PS4SDIO_DEBUG
    char *end = NULL; size_t rem = 0; KIRQL q;
    KeAcquireSpinLock(&d->TLock, &q);
    if (d->TraceLen > sizeof(d->Trace) - 200) d->TraceLen = 0;
    if (NT_SUCCESS(RtlStringCbPrintfExA(d->Trace + d->TraceLen, sizeof(d->Trace) - d->TraceLen, &end, &rem, 0, "%6u ",
                                        (ULONG)((KeQueryInterruptTime() / 10000) % 1000000))))
        d->TraceLen = (ULONG)(sizeof(d->Trace) - rem);
    if (NT_SUCCESS(RtlStringCbVPrintfExA(d->Trace + d->TraceLen, sizeof(d->Trace) - d->TraceLen, &end, &rem, 0, fmt, a)))
        d->TraceLen = (ULONG)(sizeof(d->Trace) - rem);
    KeReleaseSpinLock(&d->TLock, q);
#else
    UNREFERENCED_PARAMETER(d); UNREFERENCED_PARAMETER(fmt); UNREFERENCED_PARAMETER(a);
#endif
}

static void TrSave(DEV *d)
{
#if !PS4SDIO_DEBUG
    UNREFERENCED_PARAMETER(d);              /* release: no trace persisted to the registry */
#else
    HANDLE k;
    static char copy[32768];
    KIRQL q;
    if (d->TraceSaved == d->TraceLen) return;
    KeAcquireSpinLock(&d->TLock, &q);
    RtlCopyMemory(copy, d->Trace, d->TraceLen); copy[d->TraceLen] = 0;
    d->TraceSaved = d->TraceLen;
    KeReleaseSpinLock(&d->TLock, q);
    if (NT_SUCCESS(IoOpenDeviceRegistryKey(d->Pdo, PLUGPLAY_REGKEY_DEVICE, KEY_WRITE, &k))) {
        UNICODE_STRING n = RTL_CONSTANT_STRING(L"BtTrace"), u; ANSI_STRING a;
        RtlInitAnsiString(&a, copy);
        if (NT_SUCCESS(RtlAnsiStringToUnicodeString(&u, &a, TRUE))) {
            ZwSetValueKey(k, &n, 0, REG_SZ, u.Buffer, u.Length + sizeof(WCHAR));
            RtlFreeUnicodeString(&u);
        }
        ZwClose(k);
    }
#endif
}

static BOOLEAN BtFill(PIRP irp, UCHAR type, const UCHAR *data, ULONG len)
{
    PIO_STACK_LOCATION s = IoGetCurrentIrpStackLocation(irp);
    BTHX_HCI_READ_WRITE_CONTEXT *c = irp->UserBuffer;
    if (!c || s->Parameters.DeviceIoControl.OutputBufferLength < RD_CTX_HDR + len) {
        irp->IoStatus.Status = STATUS_BUFFER_TOO_SMALL;
        irp->IoStatus.Information = 0;
        return FALSE;
    }
    c->Type = type;
    c->DataLen = len;
    RtlCopyMemory(c->Data, data, len);
    irp->IoStatus.Status = STATUS_SUCCESS;
    irp->IoStatus.Information = RD_CTX_HDR + len;
    return TRUE;
}

static void BtCancel(PDEVICE_OBJECT o, PIRP irp)
{
    CHILD *c = o->DeviceExtension;
    DEV *d = c->Parent;
    KIRQL q;
    IoReleaseCancelSpinLock(irp->CancelIrql);
    KeAcquireSpinLock(&d->Lock, &q);
    RemoveEntryList(&irp->Tail.Overlay.ListEntry);
    KeReleaseSpinLock(&d->Lock, q);
    Tr(d, "read cancelled\n");
    irp->IoStatus.Status = STATUS_CANCELLED;
    irp->IoStatus.Information = 0;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
}

static PIRP BtPopRead(DEV *d, ULONG qi)
{
    while (!IsListEmpty(&d->Reads[qi])) {
        PLIST_ENTRY e = RemoveHeadList(&d->Reads[qi]);
        PIRP irp = CONTAINING_RECORD(e, IRP, Tail.Overlay.ListEntry);
        if (IoSetCancelRoutine(irp, NULL)) return irp;
        InitializeListHead(e);              /* cancel routine owns it */
    }
    return NULL;
}

static void BtDeliver(DEV *d, UCHAR type, const UCHAR *data, ULONG len)
{
    KIRQL q;
    PIRP irp;
    ULONG qi;
    if (type == 4 && len >= 2) {
        if (data[0] == 0x0E && len >= 6) { if (data[5]) Tr(d, "evt cc %04x st %02x\n", data[3] | (data[4] << 8), data[5]); }
        else if (data[0] == 0x0F && len >= 6) Tr(d, "evt cs %04x st %02x\n", data[4] | (data[5] << 8), data[2]);
        else Tr(d, "evt %02x len %u\n", data[0], len);
    } else if (type != 2) Tr(d, "rx type %u len %u\n", type, len);
    if (type == 0xFE || type == 0xFF) return;            /* vendor */
    if (type != 2 && type != 4) return;
    /* our own bring-up command's completion: not bthport's */
    if (type == 4 && len >= 6 && data[0] == 0x0E && data[3] == 0x5B && data[4] == 0xFC) return;
    qi = type == 2;
    KeAcquireSpinLock(&d->Lock, &q);
    irp = BtPopRead(d, qi);
    if (!irp) {
        ULONG nx = (d->RingHead[qi] + 1) % BT_RING;
        if (nx == d->RingTail[qi] || len > BT_PKT) d->BtDrop++;
        else {
            d->Ring[qi][d->RingHead[qi]].Type = type; d->Ring[qi][d->RingHead[qi]].Len = len;
            RtlCopyMemory(d->Ring[qi][d->RingHead[qi]].Data, data, len);
            d->RingHead[qi] = nx;
        }
    }
    KeReleaseSpinLock(&d->Lock, q);
    if (irp) {
        BOOLEAN ok = BtFill(irp, type, data, len);
        if (!ok) Tr(d, "  -> read irp %s (cap %u)\n", ok ? "ok" : "TOO SMALL", IoGetCurrentIrpStackLocation(irp)->Parameters.DeviceIoControl.OutputBufferLength);
        IoCompleteRequest(irp, IO_NO_INCREMENT);
    } else Tr(d, "  -> ring\n");
    d->BtRx++;
}

static NTSTATUS BtIoctl(CHILD *c, PIRP irp)
{
    DEV *d = c->Parent;
    PIO_STACK_LOCATION s = IoGetCurrentIrpStackLocation(irp);
    ULONG code = s->Parameters.DeviceIoControl.IoControlCode;
    ULONG olen = s->Parameters.DeviceIoControl.OutputBufferLength;
    ULONG ilen = s->Parameters.DeviceIoControl.InputBufferLength;
    NTSTATUS st = STATUS_SUCCESS;
    KIRQL q;

    irp->IoStatus.Information = 0;
    /* BTHX is a kernel-to-kernel interface (BthMini): its METHOD_NEITHER buffers are raw pointers,
       so nothing from user mode is accepted */
    if (irp->RequestorMode != KernelMode) {
        irp->IoStatus.Status = STATUS_ACCESS_DENIED;
        IoCompleteRequest(irp, IO_NO_INCREMENT);
        return STATUS_ACCESS_DENIED;
    }
    switch (code) {
    case IOCTL_BTHX_GET_VERSION:
        if (olen < sizeof(BTHX_VERSION) || !irp->UserBuffer) { st = STATUS_BUFFER_TOO_SMALL; break; }
        ((BTHX_VERSION *)irp->UserBuffer)->Version = BTHX_DDI_VERSION_1;
        irp->IoStatus.Information = sizeof(BTHX_VERSION);
        break;
    case IOCTL_BTHX_SET_VERSION:
        if (ilen < sizeof(BTHX_VERSION)) st = STATUS_INVALID_PARAMETER;
        break;
    case IOCTL_BTHX_QUERY_CAPABILITIES: {
        BTHX_CAPABILITIES *cap = irp->UserBuffer;
        if (olen < sizeof(*cap) || !cap) { st = STATUS_BUFFER_TOO_SMALL; break; }
        RtlZeroMemory(cap, sizeof(*cap));
        cap->MaxAclTransferInSize = 1021;
        cap->ScoSupport = ScoSupportHCIBypass;     /* BthMini does not take SCO over HCI */
        cap->MaxScoChannels = 1;
        irp->IoStatus.Information = sizeof(*cap);
        break;
    }
    case IOCTL_BTHX_WRITE_HCI: {
        BTHX_HCI_READ_WRITE_CONTEXT *w = s->Parameters.DeviceIoControl.Type3InputBuffer;
        if (!w || ilen < RD_CTX_HDR || ilen < RD_CTX_HDR + w->DataLen) { st = STATUS_INVALID_PARAMETER; break; }
        if (!d->BtReady) { st = STATUS_DEVICE_NOT_READY; break; }
        KeWaitForSingleObject(&d->Bus, Executive, KernelMode, FALSE, NULL);
        st = BtWriteLocked(d, w->Type, w->Data, w->DataLen);
        KeReleaseMutex(&d->Bus, FALSE);
        if (NT_SUCCESS(st)) {
            d->BtTx++;
            /* Windows 10's BthMini hands a ULONG output buffer for the bytes written and fails the
               transport when Information overruns it; Windows 11's passes none */
            if (olen >= sizeof(ULONG) && irp->UserBuffer) { *(ULONG *)irp->UserBuffer = w->DataLen; irp->IoStatus.Information = sizeof(ULONG); }
            else irp->IoStatus.Information = ilen;
        }
        if (w->Type == 1 && w->DataLen >= 3 && !NT_SUCCESS(st)) Tr(d, "cmd %04x len %u -> %x (ilen %u olen %u dl %u irql %u)\n", w->Data[0] | (w->Data[1] << 8), w->Data[2], st, ilen, olen, w->DataLen, KeGetCurrentIrql());
        else Tr(d, "tx type %u len %u -> %x\n", w->Type, w->DataLen, st);
        break;
    }
    case IOCTL_BTHX_READ_HCI: {
        /* the input buffer names the packet type wanted (event or ACL) */
        UCHAR *want = s->Parameters.DeviceIoControl.Type3InputBuffer;
        ULONG qi = (ilen >= 1 && want && *want == HciPacketAclData) ? 1 : 0;
        KeAcquireSpinLock(&d->Lock, &q);
        if (d->RingTail[qi] != d->RingHead[qi]) {
            /* copy the slot out before freeing it: BtDeliver may reuse it once the tail moves */
            ULONG t = d->RingTail[qi], len = d->Ring[qi][t].Len;
            UCHAR type = d->Ring[qi][t].Type, pkt[BT_PKT];
            RtlCopyMemory(pkt, d->Ring[qi][t].Data, len);
            d->RingTail[qi] = (t + 1) % BT_RING;
            KeReleaseSpinLock(&d->Lock, q);
            BtFill(irp, type, pkt, len);
            st = irp->IoStatus.Status;
            break;
        }
        if (0) Tr(d, "read q%u ilen %u olen %u want %02x\n", qi, ilen, olen, (ilen && want) ? *want : 0xEE);
        IoMarkIrpPending(irp);
        InsertTailList(&d->Reads[qi], &irp->Tail.Overlay.ListEntry);
        IoSetCancelRoutine(irp, BtCancel);
        if (irp->Cancel && IoSetCancelRoutine(irp, NULL)) {
            RemoveEntryList(&irp->Tail.Overlay.ListEntry);
            KeReleaseSpinLock(&d->Lock, q);
            irp->IoStatus.Status = STATUS_CANCELLED;
            IoCompleteRequest(irp, IO_NO_INCREMENT);
            return STATUS_PENDING;
        }
        KeReleaseSpinLock(&d->Lock, q);
        return STATUS_PENDING;
    }
    default:
        st = STATUS_INVALID_DEVICE_REQUEST;
    }
    if (code != IOCTL_BTHX_WRITE_HCI || !NT_SUCCESS(st)) Tr(d, "ioctl %x -> %x\n", (code >> 2) & 0xFFF, st);
    irp->IoStatus.Status = st;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return st;
}

static void BtFlushReads(DEV *d)
{
    KIRQL q;
    PIRP irp;
    for (;;) {
        KeAcquireSpinLock(&d->Lock, &q);
        irp = BtPopRead(d, 0);
        if (!irp) irp = BtPopRead(d, 1);
        KeReleaseSpinLock(&d->Lock, q);
        if (!irp) break;
        irp->IoStatus.Status = STATUS_DEVICE_REMOVED;
        irp->IoStatus.Information = 0;
        IoCompleteRequest(irp, IO_NO_INCREMENT);
    }
}

/*
 * ---- Wi-Fi (fn1) once the service thread runs: mwifiex sdio.c "new mode" ----
 *
 * The thread reads the card's register block (fn1 0x00-0xB7, byte-mode
 * CMD53, which also clears the interrupt status 0x03) every millisecond:
 *   0x40 command response  -> length 0xB4/0xB5, read port 0x18000
 *   0x02 download ready    -> write bitmap 0x08-0x0B (free TX ports)
 *   0x01 upload            -> read bitmap 0x04-0x07, length 0x0C + 2 * port,
 *                             read port 0x10000 + port, in port order
 * Uploaded packets carry the 4-byte SDIO header: type 0 data (RxPD +
 * 802.3/LLC/SNAP frame), 3 event (u32 id + body).  TX: SDIO header, TxPD
 * (20 bytes, offset 20), Ethernet II frame, on the next free port.
 */
static NTSTATUS Cmd53Bytes(DEV *d, ULONG fn, ULONG addr, PUCHAR buf, ULONG bytes)
{
    ULONG i, r;
    NTSTATUS st;
    if (d->DmaVa && d->DmaLen) return Cmd53Dma(d, fn, 0x04000000, addr, buf, 1, bytes, FALSE);
    for (i = 0; (rd32(d, R_PRESENT) & 3) && i < 100000; i++) KeStallExecutionProcessor(10);
    wr32(d, R_INTSTS, 0xFFFFFFFF);
    wr16(d, R_BLKSIZE, (USHORT)bytes);
    wr16(d, R_BLKCNT, 1);
    wr32(d, R_ARG, (fn << 28) | 0x04000000 | ((addr & 0x1FFFF) << 9) | (bytes & 0x1FF));   /* read, byte mode, incrementing */
    wr16(d, R_XFER, 0x10);
    wr16(d, R_CMD, (USHORT)((53 << 8) | 0x3A));
    st = WaitInt(d, 1);
    if (!NT_SUCCESS(st)) goto fail;
    r = rd32(d, R_RESP);
    if (r & 0xCB00) { st = STATUS_IO_DEVICE_ERROR; goto fail; }
    st = WaitInt(d, 0x20);
    if (!NT_SUCCESS(st)) goto fail;
    for (i = 0; i < bytes; i += 4) *(ULONG UNALIGNED *)(buf + i) = rd32(d, R_DATA);
    st = WaitInt(d, 2);
    if (NT_SUCCESS(st)) return st;
fail:
    wr8(d, R_RESET, 6);
    for (i = 0; (rd8(d, R_RESET) & 6) && i < 1000; i++) KeStallExecutionProcessor(10);
    return st;
}

static void WlanPacket(DEV *d, UCHAR *p, ULONG n)
{
    ULONG len = p[0] | (p[1] << 8), type = p[2] | (p[3] << 8);
    if (len < 4 || len > n) { d->WDrop++; return; }
    p += 4; len -= 4;
    if (type == 3) {                                        /* event */
        ULONG id;
        if (len < 4) return;
        id = p[0] | (p[1] << 8) | (p[2] << 16) | ((ULONG)p[3] << 24);
        d->WEv++;
        Tr(d, "wevt %x len %u\n", id, len - 4);
        if (d->EvCb) d->EvCb(d->CbCtx, id, p + 4, len - 4);
    } else if (type == 0) {                                 /* data: RxPD + frame */
        ULONG off, plen;
        UCHAR *f;
        if (len < 20) return;
        off = p[4] | (p[5] << 8);
        plen = p[2] | (p[3] << 8);
        if (off + plen > len || plen < 14) { d->WDrop++; return; }
        f = p + off;
        /* 802.3 + LLC/SNAP (AA AA 03 00 00 00|F8 type) -> Ethernet II */
        if (plen >= 22 && f[14] == 0xAA && f[15] == 0xAA && f[16] == 0x03 && f[17] == 0 && f[18] == 0 && (f[19] == 0 || f[19] == 0xF8)) {
            RtlMoveMemory(f + 8, f, 12);
            f += 8; plen -= 8;
        }
        if ((p[6] | (p[7] << 8)) == 0x0A) {
            /* A-MSDU: DA SA length(BE) LLC/SNAP payload, each padded to 4 bytes */
            ULONG o = 0;
            while (o + 14 <= plen) {
                UCHAR *sf = f + o;
                ULONG sl = (sf[12] << 8) | sf[13], next = o + ((14 + sl + 3) & ~3u);
                if (o + 14 + sl > plen || sl < 8) break;
                if (sf[14] == 0xAA && sf[15] == 0xAA && sf[16] == 0x03) {
                    RtlMoveMemory(sf + 8, sf, 12);
                    d->WRx++;
                    if (d->RxCb) d->RxCb(d->CbCtx, sf + 8, 14 + sl - 8, (CHAR)p[10], (CHAR)p[11]);
                } else d->WDrop++;
                o = next;
            }
            return;
        }
        d->WRx++;
        if (d->RxCb) d->RxCb(d->CbCtx, f, plen, (CHAR)p[10], (CHAR)p[11]);
    } else d->WDrop++;
}

static void WlanPoll(DEV *d)
{
    static UCHAR mp[184], pkt[65536 + 256];
    UCHAR st;
    ULONG rd, k;

    if (!NT_SUCCESS(Cmd53Bytes(d, 1, 0, mp, sizeof(mp)))) return;
    st = mp[3];
    if (st & 0x40) {
        ULONG n = mp[0xB4] | (mp[0xB5] << 8);
        static UCHAR ev[4096 + 256];
        if (n && n <= sizeof(ev) - 256 && NT_SUCCESS(Cmd53(d, 1, 0x18000, ev, (n + 255) / 256, FALSE))) {
            if ((ev[2] | (ev[3] << 8)) == 3) {
                /* new mode: firmware events come up the command port too */
                KeReleaseMutex(&d->Bus, FALSE);
                WlanPacket(d, ev, (n + 255) & ~255);
                KeWaitForSingleObject(&d->Bus, Executive, KernelMode, FALSE, NULL);
            } else if (n <= sizeof(d->CmdBuf)) {
                RtlCopyMemory(d->CmdBuf, ev, n);
                d->CmdLen = n;
                KeSetEvent(&d->CmdEvt, IO_NO_INCREMENT, FALSE);
            }
        }
    }
    if (st & 0x02) {
        /* the card's current free-port bitmap replaces ours (mwifiex: mp_wr_bitmap = reg) */
        d->WrBitmap = mp[8] | (mp[9] << 8) | (mp[10] << 16) | ((ULONG)mp[11] << 24);
        KeSetEvent(&d->WrEvt, IO_NO_INCREMENT, FALSE);
    }
    if (st & 0x01) {
        rd = mp[4] | (mp[5] << 8) | (mp[6] << 16) | ((ULONG)mp[7] << 24);
        if (rd && !(rd & (1u << d->CurRd))) {
            /* the card filled a port other than the expected one: follow it instead of stalling */
            ULONG c = d->CurRd, m;
            for (m = 1; m < 32 && !(rd & (1u << ((c + m) % 32))); m++) ;
            Tr(d, "rd bitmap %08x, expected port %u, resync to %u\n", rd, c, (c + m) % 32);
            d->CurRd = (c + m) % 32;
        }
        for (k = 0; k < 32 && (rd & (1u << d->CurRd)); k++) {
            /* multi-port aggregation (mwifiex sdio.c, new mode): consecutive full ports in one
               CMD53 at 0x10000 | 0x1000 | (count - 1) << 8 | first port; each packet is padded
               to the 256-byte block */
            ULONG start = d->CurRd, cnt = 0, total = 0, lens[16], i, off, addr;
            while (cnt < ((d->NoAgg || !(d->AggMask & 1)) ? 1u : 16u) && start + cnt < 32 && (rd & (1u << (start + cnt)))) {
                ULONG n = mp[0x0C + 2 * (start + cnt)] | (mp[0x0D + 2 * (start + cnt)] << 8), nb = (n + 255) & ~255u;
                if (!n || nb > 32768 || total + nb > 65280) break;
                lens[cnt++] = nb; total += nb;
            }
            if (!cnt) {                                     /* empty or oversized: skip the port */
                rd &= ~(1u << start); d->CurRd = (start + 1) % 32; d->WDrop++; continue;
            }
            for (i = 0; i < cnt; i++) rd &= ~(1u << (start + i));
            d->CurRd = (start + cnt) % 32;
            addr = cnt == 1 ? 0x10000 + start : (0x10000 | 0x1000 | ((cnt - 1) << 8)) + start;
            if (NT_SUCCESS(Cmd53(d, 1, addr, pkt, total / 256, FALSE))) {
                if (cnt > 1) d->RxAgg++;
                KeReleaseMutex(&d->Bus, FALSE);             /* callbacks may send */
                for (i = 0, off = 0; i < cnt; off += lens[i], i++) {
                    ULONG hl = pkt[off] | (pkt[off + 1] << 8);
                    if (cnt > 1 && (hl < 4 || hl > lens[i])) {
                        Tr(d, "RX aggregate of %u: packet %u says %u bytes (slot %u): aggregation off\n", cnt, i, hl, lens[i]);
                        d->NoAgg = TRUE;
                        break;
                    }
                    WlanPacket(d, pkt + off, lens[i]);
                }
                KeWaitForSingleObject(&d->Bus, Executive, KernelMode, FALSE, NULL);
            } else if (cnt > 1) { Tr(d, "RX aggregate read of %u ports failed: aggregation off\n", cnt); d->NoAgg = TRUE; }
        }
    }
}

/* interface calls, PASSIVE_LEVEL */
static NTSTATUS IfHostCmd(void *ctx, USHORT id, const UCHAR *pl, USHORT plen, UCHAR *resp, ULONG cap, ULONG *rlen, USHORT *result)
{
    DEV *d = ctx;
    static UCHAR buf[2560];
    static KMUTEX one;                                  /* one command in flight */
    static LONG init;
    ULONG len = 12 + plen, n;
    LARGE_INTEGER to;
    NTSTATUS st;

    if (InterlockedCompareExchange(&init, 1, 0) == 0) KeInitializeMutex(&one, 0);
    if (!d->WlanUp || d->Recovering || d->CmdTimeouts >= 2) return STATUS_DEVICE_NOT_READY;
    if (len > sizeof(buf)) return STATUS_INVALID_PARAMETER;
    KeWaitForSingleObject(&one, Executive, KernelMode, FALSE, NULL);
    RtlZeroMemory(buf, (len + 255) & ~255);
    buf[0] = (UCHAR)len; buf[1] = (UCHAR)(len >> 8); buf[2] = 1;
    buf[4] = (UCHAR)id; buf[5] = (UCHAR)(id >> 8);
    buf[6] = (UCHAR)(8 + plen); buf[7] = (UCHAR)((8 + plen) >> 8);
    buf[8] = ++Seq;
    if (plen) RtlCopyMemory(buf + 12, pl, plen);
    KeClearEvent(&d->CmdEvt);
    KeWaitForSingleObject(&d->Bus, Executive, KernelMode, FALSE, NULL);
    st = Cmd53(d, 1, 0x18000, buf, (len + 255) / 256, TRUE);
    KeReleaseMutex(&d->Bus, FALSE);
    if (NT_SUCCESS(st)) {
        to.QuadPart = -10LL * 1000 * 10000;             /* 10 s (scans) */
        st = KeWaitForSingleObject(&d->CmdEvt, Executive, KernelMode, FALSE, &to);
        if (st == STATUS_TIMEOUT) {
            /* what the card says: status, response length, firmware status word, bitmaps */
            UCHAR is, l0, l1, f0, f1, c0, c1;
            ULONG n2;
            KeWaitForSingleObject(&d->Bus, Executive, KernelMode, FALSE, NULL);
            is = Rf1(d, 0x03); l0 = Rf1(d, 0xB4); l1 = Rf1(d, 0xB5); f0 = Rf1(d, 0xC0); f1 = Rf1(d, 0xC1);
            c0 = Rf1(d, 0x02); c1 = Rf1(d, 0xCD);
            n2 = l0 | (l1 << 8);
            Tr(d, "hcmd %04x timeout: int %02x mask %02x cmdlen %u fwstat %04x cfg %02x\n", id, is, c0, n2, f0 | (f1 << 8), c1);
            st = STATUS_IO_TIMEOUT;
            if (n2 >= 12 && n2 <= sizeof(d->CmdBuf) && NT_SUCCESS(Cmd53(d, 1, 0x18000, d->CmdBuf, (n2 + 255) / 256, FALSE))) {
                Tr(d, "  late response id %04x\n", d->CmdBuf[4] | (d->CmdBuf[5] << 8));
                if ((d->CmdBuf[4] | (d->CmdBuf[5] << 8)) == (id | 0x8000)) st = STATUS_SUCCESS;
            }
            if (c0 != 0xC3) Cmd52W(d, 1, 0x02, 0xC3);     /* interrupt mask lost: restore */
            KeReleaseMutex(&d->Bus, FALSE);
        }
    }
    while (NT_SUCCESS(st)) {
        UCHAR *r = d->CmdBuf;
        n = r[0] | (r[1] << 8);
        if (n > sizeof(d->CmdBuf)) n = sizeof(d->CmdBuf);   /* the length comes from the card */
        if ((r[2] | (r[3] << 8)) != 1 || (r[4] | (r[5] << 8)) != (id | 0x8000) || n < 12) {
            /* not ours (a stale or unsolicited reply): log it and keep waiting */
            Tr(d, "hcmd %04x: reply type %04x id %04x len %u seq %u (ours %u) res %04x\n", id, r[2] | (r[3] << 8),
               r[4] | (r[5] << 8), n, r[8], Seq, r[10] | (r[11] << 8));
            KeClearEvent(&d->CmdEvt);
            to.QuadPart = -10LL * 1000 * 10000;
            st = KeWaitForSingleObject(&d->CmdEvt, Executive, KernelMode, FALSE, &to);
            st = st == STATUS_TIMEOUT ? STATUS_IO_TIMEOUT : STATUS_SUCCESS;
            continue;
        }
        if (result) *result = (USHORT)(r[10] | (r[11] << 8));
        n -= 12;
        if (n > cap) n = cap;
        if (resp && n) RtlCopyMemory(resp, r + 12, n);
        if (rlen) *rlen = n;
        if (id == 0x00A9 || id == 0x00AA) {                 /* FUNC_INIT / FUNC_SHUTDOWN restart the firmware's port counters */
            KeWaitForSingleObject(&d->Bus, Executive, KernelMode, FALSE, NULL);
            d->CurWr = d->CurRd = 0;
            KeReleaseMutex(&d->Bus, FALSE);
        }
        break;
    }
    if (st == STATUS_IO_TIMEOUT) { if (InterlockedIncrement(&d->CmdTimeouts) == 2) KeSetEvent(&d->IrqEvt, IO_NO_INCREMENT, FALSE); }
    else if (NT_SUCCESS(st)) InterlockedExchange(&d->CmdTimeouts, 0);
    Tr(d, "hcmd %04x -> %x res %x\n", id, st, (result && NT_SUCCESS(st)) ? *result : 0);
    KeReleaseMutex(&one, FALSE);
    return st;
}

static NTSTATUS IfTxFrame(void *ctx, const UCHAR *f, ULONG len)
{
    DEV *d = ctx;
    static UCHAR buf[2048];
    ULONG tot = 4 + 20 + len, i, port;
    LARGE_INTEGER to;
    NTSTATUS st;

    if (!d->WlanUp) return STATUS_DEVICE_NOT_READY;
    if (tot > sizeof(buf) || len < 14) return STATUS_INVALID_PARAMETER;
    KeWaitForSingleObject(&d->Bus, Executive, KernelMode, FALSE, NULL);
    for (i = 0; i < 50 && !(d->WrBitmap & (1u << d->CurWr)); i++) {
        KeClearEvent(&d->WrEvt);
        KeReleaseMutex(&d->Bus, FALSE);
        to.QuadPart = -10000;                               /* 1 ms */
        KeWaitForSingleObject(&d->WrEvt, Executive, KernelMode, FALSE, &to);
        KeWaitForSingleObject(&d->Bus, Executive, KernelMode, FALSE, NULL);
    }
    if (!(d->WrBitmap & (1u << d->CurWr))) { KeReleaseMutex(&d->Bus, FALSE); d->WDrop++; return STATUS_DEVICE_BUSY; }
    port = d->CurWr;
    d->WrBitmap &= ~(1u << port);
    d->CurWr = (d->CurWr + 1) % 32;
    RtlZeroMemory(buf, (tot + 255) & ~255);
    buf[0] = (UCHAR)tot; buf[1] = (UCHAR)(tot >> 8);       /* type 0 = data */
    buf[4 + 2] = (UCHAR)len; buf[4 + 3] = (UCHAR)(len >> 8); /* txpd: length, offset 20 */
    buf[4 + 4] = 20;
    RtlCopyMemory(buf + 24, f, len);
    st = Cmd53(d, 1, 0x10000 + port, buf, (tot + 255) / 256, TRUE);
    KeReleaseMutex(&d->Bus, FALSE);
    if (NT_SUCCESS(st)) d->WTx++; else d->WDrop++;
    return st;
}

static NTSTATUS IfTxFrames(void *ctx, const UCHAR *const *f, const ULONG *len, ULONG count, ULONG *sent)
{
    DEV *d = ctx;
    static UCHAR buf[65536];
    ULONG done = 0, i, w;
    LARGE_INTEGER to;
    NTSTATUS st = STATUS_SUCCESS;

    *sent = 0;
    if (!d->WlanUp || d->Recovering || d->CmdTimeouts >= 2) return STATUS_DEVICE_NOT_READY;
    KeWaitForSingleObject(&d->Bus, Executive, KernelMode, FALSE, NULL);
    while (done < count && NT_SUCCESS(st)) {
        ULONG start, cnt = 0, total = 0, addr;
        for (w = 0; w < 50 && !(d->WrBitmap & (1u << d->CurWr)); w++) {
            KeClearEvent(&d->WrEvt);
            KeReleaseMutex(&d->Bus, FALSE);
            to.QuadPart = -10000;                           /* the card's download-ready interrupt */
            KeWaitForSingleObject(&d->WrEvt, Executive, KernelMode, FALSE, &to);
            KeWaitForSingleObject(&d->Bus, Executive, KernelMode, FALSE, NULL);
        }
        if (!(d->WrBitmap & (1u << d->CurWr))) { st = STATUS_DEVICE_BUSY; break; }
        start = d->CurWr;
        /* consecutive free ports from CurWr, no wrap, up to 16 frames / 64 KiB (mwifiex mp_aggr) */
        while (done + cnt < count && cnt < ((d->NoAgg || !(d->AggMask & 2)) ? 1u : 16u) && start + cnt < 32 && (d->WrBitmap & (1u << (start + cnt)))) {
            ULONG l = len[done + cnt], tot = 4 + 20 + l, nb = (tot + 255) & ~255u;
            UCHAR *b;
            if (l < 14 || tot > 2048) { if (!cnt) { done++; d->WDrop++; } break; }
            if (total + nb > sizeof(buf)) break;
            b = buf + total;
            RtlZeroMemory(b, nb);
            b[0] = (UCHAR)tot; b[1] = (UCHAR)(tot >> 8);                 /* SDIO header, type 0 = data */
            b[4 + 2] = (UCHAR)l; b[4 + 3] = (UCHAR)(l >> 8); b[4 + 4] = 20;  /* TxPD: length, offset 20 */
            RtlCopyMemory(b + 24, f[done + cnt], l);
            total += nb; cnt++;
        }
        if (!cnt) continue;
        for (i = 0; i < cnt; i++) d->WrBitmap &= ~(1u << (start + i));
        d->CurWr = (start + cnt) % 32;
        addr = cnt == 1 ? 0x10000 + start : (0x10000 | 0x1000 | ((cnt - 1) << 8)) + start;
        st = Cmd53(d, 1, addr, buf, total / 256, TRUE);
        if (NT_SUCCESS(st)) { d->WTx += cnt; if (cnt > 1) d->TxAgg++; done += cnt; }
        else d->WDrop += cnt;
    }
    KeReleaseMutex(&d->Bus, FALSE);
    *sent = done;
    return done ? STATUS_SUCCESS : st;
}

static void IfSetCallbacks(void *ctx, void *cb, PS4SDIO_RX_FN rx, PS4SDIO_EVENT_FN ev)
{
    DEV *d = ctx;
    KeWaitForSingleObject(&d->Bus, Executive, KernelMode, FALSE, NULL);
    d->CbCtx = cb; d->RxCb = rx; d->EvCb = ev;
    KeReleaseMutex(&d->Bus, FALSE);
}

static void IfRef(PVOID ctx) { UNREFERENCED_PARAMETER(ctx); }

static NTSTATUS WlanQueryInterface(CHILD *c, PIO_STACK_LOCATION s)
{
    DEV *d = c->Parent;
    PS4SDIO_WLAN_IF *w;
    if (!IsEqualGUID(s->Parameters.QueryInterface.InterfaceType, &GUID_PS4SDIO_WLAN_INTERFACE)) return STATUS_NOT_SUPPORTED;
    {
        /* version 1 (ps4wlan, Windows 11) ends before TxFrames */
        USHORT ver = s->Parameters.QueryInterface.Version;
        ULONG sz = ver >= 2 ? sizeof(PS4SDIO_WLAN_IF) : FIELD_OFFSET(PS4SDIO_WLAN_IF, TxFrames);
        if (ver < 1 || s->Parameters.QueryInterface.Size < sz) return STATUS_INVALID_PARAMETER;
        w = (PS4SDIO_WLAN_IF *)s->Parameters.QueryInterface.Interface;
        RtlZeroMemory(w, sz);
        w->If.Size = (USHORT)sz;
        w->If.Version = ver >= 2 ? 2 : 1;
        if (ver >= 2) w->TxFrames = IfTxFrames;
    }
    w->If.Context = d;
    w->If.InterfaceReference = IfRef;
    w->If.InterfaceDereference = IfRef;
    w->HostCmd = IfHostCmd;
    w->TxFrame = IfTxFrame;
    w->SetCallbacks = IfSetCallbacks;
    RtlCopyMemory(w->Mac, d->Mac, 6);
    w->FwRelease = d->FwRel; w->FwCap = d->FwCap; w->HtCap = d->HtCap; w->VhtCap = d->VhtCap;
    return STATUS_SUCCESS;
}

/* ---- card interrupt: SDHCI "card interrupt" (bit 8) is level, so it is masked in the ISR and
   unmasked by the service thread once the card's status registers have been read ---- */
#define SIG_XFER 0x007F0002                /* transfer complete + data/command errors */
static BOOLEAN CardIsr(DEV *d)
{
    ULONG s = rd32(d, R_INTSTS), sig = rd32(d, R_SIGEN), hit = 0;
    if ((sig & 0x100) && (s & 0x100)) {
        hit |= 0x100;
        wr32(d, R_INTEN, rd32(d, R_INTEN) & ~0x100u);
        InterlockedExchange(&d->PendCard, 1);
        InterlockedIncrement(&d->Irqs);
    }
    if ((sig & SIG_XFER) && (s & (SIG_XFER | 0x8000))) {
        hit |= SIG_XFER;
        InterlockedExchange(&d->PendXfer, 1);
    }
    if (!hit) return FALSE;
    wr32(d, R_SIGEN, sig & ~hit);           /* the status bits stay for the thread to read and clear */
    KeInsertQueueDpc(&d->IrqDpc, NULL, NULL);
    return TRUE;
}
static BOOLEAN MsgIsr(PKINTERRUPT i, PVOID ctx, ULONG msg) { UNREFERENCED_PARAMETER(i); UNREFERENCED_PARAMETER(msg); CardIsr(ctx); return TRUE; }
static BOOLEAN LineIsr(PKINTERRUPT i, PVOID ctx) { UNREFERENCED_PARAMETER(i); return CardIsr(ctx); }
static void IrqDpc(PKDPC dpc, PVOID ctx, PVOID a1, PVOID a2)
{
    DEV *d = ctx;
    UNREFERENCED_PARAMETER(dpc); UNREFERENCED_PARAMETER(a1); UNREFERENCED_PARAMETER(a2);
    if (InterlockedExchange(&d->PendXfer, 0)) KeSetEvent(&d->XferEvt, IO_NO_INCREMENT, FALSE);
    if (InterlockedExchange(&d->PendCard, 0)) { d->IrqSeen = TRUE; KeSetEvent(&d->IrqEvt, IO_NO_INCREMENT, FALSE); }
}
/* SIGEN changes from the thread run synchronized with the ISR */
static BOOLEAN SyncArmCard(PVOID ctx)
{
    DEV *d = ctx;
    wr32(d, R_INTEN, rd32(d, R_INTEN) | 0x100);
    wr32(d, R_SIGEN, rd32(d, R_SIGEN) | 0x100);
    return TRUE;
}
static BOOLEAN SyncArmXfer(PVOID ctx) { DEV *d = ctx; wr32(d, R_SIGEN, rd32(d, R_SIGEN) | SIG_XFER); return TRUE; }
static BOOLEAN SyncDisarmXfer(PVOID ctx) { DEV *d = ctx; wr32(d, R_SIGEN, rd32(d, R_SIGEN) & ~SIG_XFER); return TRUE; }
static void IrqArm(DEV *d) { KeSynchronizeExecution(d->Irq, SyncArmCard, d); }

static CHILD *MakeChild(DEV *d, UCHAR kind);
static void SaveLog(DEV *d);
static void Probe(DEV *d);
static void BtInit(DEV *d);

/* the Wi-Fi firmware stopped answering (two command timeouts in a row): take both children
   away, power-cycle the module, load the firmware again, bring the children back - their
   drivers start from scratch (and Windows reconnects) */
static void Recover(DEV *d)
{
    ULONG i;
    d->Recovering = TRUE;
    d->Recoveries++;
    Tr(d, "firmware does not answer: reloading it (recovery %u)\n", d->Recoveries);
    if (d->Bt) d->Bt->Present = FALSE;
    if (d->Wlan) d->Wlan->Present = FALSE;
    IoInvalidateDeviceRelations(d->Pdo, BusRelations);
    for (i = 0; i < 300 && (d->Bt || d->Wlan); i++) Sleep(100);
    Tr(d, "children %s after %u ms\n", (d->Bt || d->Wlan) ? "still there" : "gone", i * 100);
    KeWaitForSingleObject(&d->Bus, Executive, KernelMode, FALSE, NULL);
    d->WlanUp = FALSE; d->BtReady = FALSE; d->FwReady = FALSE;
    d->LogLen = 0; d->Log[0] = 0;
    WlanPower(d);
    Probe(d);
    if (d->FwReady) BtInit(d);
    Cmd52W(d, 0, 0x04, 0x07);
    d->CurWr = d->CurRd = 0; d->WrBitmap = 0;
    InterlockedExchange(&d->CmdTimeouts, 0);
    d->WlanUp = d->FwReady;
    KeReleaseMutex(&d->Bus, FALSE);
    SaveLog(d);
    Tr(d, "firmware %s\n", d->FwReady ? "running again" : "did NOT come back");
    if (d->BtReady && !d->Bt && (d->Bt = MakeChild(d, KIND_BT)) != NULL) d->BtPdo = d->Bt->Self;
    if (d->FwReady && !d->Wlan && (d->Wlan = MakeChild(d, KIND_WLAN)) != NULL) d->WlanPdo = d->Wlan->Self;
    d->Recovering = FALSE;
    IoInvalidateDeviceRelations(d->Pdo, BusRelations);
}

static void Service(PVOID ctx)
{
    DEV *d = ctx;
    static UCHAR pkt[BT_PKT];
    LARGE_INTEGER t;
    ULONG ticks = 0;
    t.QuadPart = -10000;                                /* 1 ms */
    while (!d->Stop) {
        if (d->Irq) {
            /* sleep until the card raises its interrupt; a safety net for a lost one (20 ms), and
               1 ms polling until the first interrupt shows the glue routes this function's MSI */
            LARGE_INTEGER w;
            w.QuadPart = d->IrqSeen ? -200000 : -10000;
            KeWaitForSingleObject(&d->IrqEvt, Executive, KernelMode, FALSE, &w);
        }
        if (d->CmdTimeouts >= 2 && !d->Recovering && !d->Stop) Recover(d);
        if (d->WlanUp) {
            KeWaitForSingleObject(&d->Bus, Executive, KernelMode, FALSE, NULL);
            WlanPoll(d);
            KeReleaseMutex(&d->Bus, FALSE);
        }
        if (d->BtReady) {
            ULONG k;
            for (k = 0; k < 8; k++) {
                UCHAR st, type = 0;
                ULONG n = 0;
                KeWaitForSingleObject(&d->Bus, Executive, KernelMode, FALSE, NULL);
                st = Rf2(d, 0x03);
                if (st & 1) n = BtReadLocked(d, &type, pkt, sizeof(pkt));
                KeReleaseMutex(&d->Bus, FALSE);
                if (!n) break;
                BtDeliver(d, type, pkt, n);
            }
        }
        if (d->Irq) IrqArm(d);
        else KeDelayExecutionThread(KernelMode, FALSE, &t);
        if (d->IrqSeen && d->FineTimer) { ExSetTimerResolution(0, FALSE); d->FineTimer = FALSE; Tr(d, "card interrupts arrive: polling off\n"); }
        {
            static ULONG64 last;
            static ULONG lastSum;
            ULONG64 now = KeQueryInterruptTime();
            if (now - last > 3ULL * 10000000) {
                ULONG sum = d->WRx + d->WTx + d->WEv + d->WDrop + d->Irqs;
                last = now;
                if (sum != lastSum) {
                    lastSum = sum;
                    Tr(d, "wl: rx %u tx %u ev %u drop %u irq %u xfer-irq %u agg rx %u tx %u%s (%s) dma %s\n", d->WRx, d->WTx, d->WEv, d->WDrop, d->Irqs, d->XferIrq, d->RxAgg, d->TxAgg, d->NoAgg ? " OFF" : "",
                       d->Irq ? (d->IrqSeen ? "on" : "none yet") : "polled", d->DmaLen ? "sdma" : "pio");
                }
                TrSave(d);
                {
                    HANDLE k;
                    if (NT_SUCCESS(IoOpenDeviceRegistryKey(d->Pdo, PLUGPLAY_REGKEY_DEVICE, KEY_READ, &k))) {
                        UNICODE_STRING n = RTL_CONSTANT_STRING(L"Agg");
                        UCHAR b[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + 4];
                        ULONG got = 0, m = 7;
                        if (NT_SUCCESS(ZwQueryValueKey(k, &n, KeyValuePartialInformation, b, sizeof(b), &got)) &&
                            ((PKEY_VALUE_PARTIAL_INFORMATION)b)->DataLength == 4)
                            m = *(ULONG *)((PKEY_VALUE_PARTIAL_INFORMATION)b)->Data;
                        ZwClose(k);
                        if (m != d->AggMask) { Tr(d, "aggregation mask %u\n", m); d->AggMask = m; d->NoAgg = FALSE; }
                    }
                }
            }
        }
    }
    TrSave(d);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* ---- PnP / power plumbing ---- */
static NTSTATUS Fwd(PDEVICE_OBJECT o, PIRP irp)
{
    DEV *d = o->DeviceExtension;
    IoSkipCurrentIrpStackLocation(irp);
    return IoCallDriver(d->Lower, irp);
}

static NTSTATUS Done(PIRP irp, NTSTATUS st, ULONG_PTR info)
{
    irp->IoStatus.Status = st;
    irp->IoStatus.Information = info;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return st;
}

static PWCHAR MultiSz(const WCHAR *src, ULONG bytes)
{
    PWCHAR p = ExAllocatePoolWithTag(PagedPool, bytes, 'dsP4');
    if (p) RtlCopyMemory(p, src, bytes);
    return p;
}

static NTSTATUS ChildPnp(CHILD *c, PIRP irp)
{
    PIO_STACK_LOCATION s = IoGetCurrentIrpStackLocation(irp);
    static const WCHAR bhw[] = L"PS4SDIO\\BTH\0MS_BTHX_BTHMINI\0";
    static const WCHAR whw[] = L"PS4SDIO\\WLAN\0";
    static const WCHAR inst[] = L"0";
    static const WCHAR bdesc[] = L"PS4 Bluetooth (Marvell 88W8897 SDIO)";
    static const WCHAR wdesc[] = L"PS4 Wi-Fi (Marvell 88W8897 SDIO)";
    const WCHAR *hw = c->Kind == KIND_WLAN ? whw : bhw, *desc = c->Kind == KIND_WLAN ? wdesc : bdesc;
    ULONG hwlen = c->Kind == KIND_WLAN ? sizeof(whw) : sizeof(bhw), idlen = c->Kind == KIND_WLAN ? sizeof(L"PS4SDIO\\WLAN") : sizeof(L"PS4SDIO\\BTH");
    ULONG desclen = c->Kind == KIND_WLAN ? sizeof(wdesc) : sizeof(bdesc);

    switch (s->MinorFunction) {
    case IRP_MN_START_DEVICE:
        c->Started = TRUE;
        return Done(irp, STATUS_SUCCESS, 0);
    case IRP_MN_QUERY_ID:
        switch (s->Parameters.QueryId.IdType) {
        case BusQueryDeviceID:   return Done(irp, STATUS_SUCCESS, (ULONG_PTR)MultiSz(hw, idlen));
        case BusQueryHardwareIDs:
        case BusQueryCompatibleIDs: return Done(irp, STATUS_SUCCESS, (ULONG_PTR)MultiSz(hw, hwlen));
        case BusQueryInstanceID: return Done(irp, STATUS_SUCCESS, (ULONG_PTR)MultiSz(inst, sizeof(inst)));
        default: break;
        }
        break;
    case IRP_MN_QUERY_DEVICE_TEXT:
        if (s->Parameters.QueryDeviceText.DeviceTextType == DeviceTextDescription)
            return Done(irp, STATUS_SUCCESS, (ULONG_PTR)MultiSz(desc, desclen));
        break;
    case IRP_MN_QUERY_CAPABILITIES: {
        PDEVICE_CAPABILITIES cap = s->Parameters.DeviceCapabilities.Capabilities;
        cap->UniqueID = FALSE;
        cap->SilentInstall = TRUE;
        cap->Removable = FALSE;
        cap->SurpriseRemovalOK = TRUE;
        cap->DeviceState[PowerSystemWorking] = PowerDeviceD0;
        return Done(irp, STATUS_SUCCESS, 0);
    }
    case IRP_MN_QUERY_DEVICE_RELATIONS:
        if (s->Parameters.QueryDeviceRelations.Type == TargetDeviceRelation) {
            PDEVICE_RELATIONS r = ExAllocatePoolWithTag(PagedPool, sizeof(DEVICE_RELATIONS), 'dsP4');
            if (!r) return Done(irp, STATUS_INSUFFICIENT_RESOURCES, 0);
            r->Count = 1; r->Objects[0] = c->Self;
            ObReferenceObject(c->Self);
            return Done(irp, STATUS_SUCCESS, (ULONG_PTR)r);
        }
        break;
    case IRP_MN_QUERY_STOP_DEVICE: case IRP_MN_QUERY_REMOVE_DEVICE:
    case IRP_MN_STOP_DEVICE: case IRP_MN_CANCEL_STOP_DEVICE: case IRP_MN_CANCEL_REMOVE_DEVICE:
    case IRP_MN_SURPRISE_REMOVAL:
        return Done(irp, STATUS_SUCCESS, 0);
    case IRP_MN_QUERY_INTERFACE:
        if (c->Kind == KIND_WLAN) {
            NTSTATUS st = WlanQueryInterface(c, s);
            if (st != STATUS_NOT_SUPPORTED) return Done(irp, st, 0);
        }
        break;
    case IRP_MN_REMOVE_DEVICE:
        c->Started = FALSE;
        if (c->Kind == KIND_BT) BtFlushReads(c->Parent);
        else IfSetCallbacks(c->Parent, NULL, NULL, NULL);
        if (!c->Present) {
            if (c->Kind == KIND_BT) { c->Parent->Bt = NULL; c->Parent->BtPdo = NULL; }
            else { c->Parent->Wlan = NULL; c->Parent->WlanPdo = NULL; }
            IoDeleteDevice(c->Self);
        }
        return Done(irp, STATUS_SUCCESS, 0);
    }
    {
        NTSTATUS st = irp->IoStatus.Status;
        IoCompleteRequest(irp, IO_NO_INCREMENT);
        return st;
    }
}

static CHILD *MakeChild(DEV *d, UCHAR kind)
{
    PDEVICE_OBJECT o;
    CHILD *c;
    /* SYSTEM and Administrators only (the PDO's name is autogenerated, so
       it is reachable from user mode by that name; the function drivers'
       INFs may tighten it further, never loosen it below this default) */
    if (!NT_SUCCESS(IoCreateDeviceSecure(d->Self->DriverObject, sizeof(CHILD), NULL,
                                         kind == KIND_BT ? FILE_DEVICE_BLUETOOTH : FILE_DEVICE_NETWORK,
                                         FILE_AUTOGENERATED_DEVICE_NAME | FILE_DEVICE_SECURE_OPEN, FALSE,
                                         &SDDL_DEVOBJ_SYS_ALL_ADM_ALL, &GUID_PS4SDIO_CHILD_DEVOBJ_CLASS, &o))) return NULL;
    c = o->DeviceExtension;
    RtlZeroMemory(c, sizeof(*c));
    c->Magic = MAGIC_PDO; c->Parent = d; c->Self = o; c->Present = TRUE; c->Kind = kind;
    o->Flags |= DO_POWER_PAGABLE;
    o->Flags &= ~DO_DEVICE_INITIALIZING;
    return c;
}

static NTSTATUS Power(PDEVICE_OBJECT o, PIRP irp)
{
    DEV *d = o->DeviceExtension;
    PoStartNextPowerIrp(irp);
    if (d->Magic == MAGIC_PDO) {
        NTSTATUS st = irp->IoStatus.Status;
        PIO_STACK_LOCATION s = IoGetCurrentIrpStackLocation(irp);
        if (s->MinorFunction == IRP_MN_SET_POWER || s->MinorFunction == IRP_MN_QUERY_POWER) st = STATUS_SUCCESS;
        irp->IoStatus.Status = st;
        IoCompleteRequest(irp, IO_NO_INCREMENT);
        return st;
    }
    IoSkipCurrentIrpStackLocation(irp);
    return PoCallDriver(d->Lower, irp);
}

static NTSTATUS Start(DEV *d, PCM_RESOURCE_LIST res)
{
    ULONG i;
    HANDLE h;
    if (!res || !res->Count) return STATUS_DEVICE_CONFIGURATION_ERROR;
    for (i = 0; i < res->List[0].PartialResourceList.Count; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR r = &res->List[0].PartialResourceList.PartialDescriptors[i];
        if (r->Type == CmResourceTypeMemory && !d->Regs) {
            d->RegLen = r->u.Memory.Length;
            d->Regs = MmMapIoSpaceEx(r->u.Memory.Start, d->RegLen, PAGE_READWRITE | PAGE_NOCACHE);
#if PS4SDIO_DEBUG
            Logf(d, "BAR %I64x len %x\n", r->u.Memory.Start.QuadPart, d->RegLen);
#endif
        }
    }
    if (!d->Regs) return STATUS_DEVICE_CONFIGURATION_ERROR;
    ReadFwFile(d);
    WlanPower(d);
    Probe(d);
    if (d->FwReady) BtInit(d);
    {
        /* SDMA bounce buffer below 2 GiB (Linux: 31-bit DMA mask on the PS4 southbridge) */
        DEVICE_DESCRIPTION dd;
        ULONG maps = 0;
        RtlZeroMemory(&dd, sizeof(dd));
        dd.Version = DEVICE_DESCRIPTION_VERSION2;
        dd.Master = TRUE;
        dd.ScatterGather = TRUE;
        dd.Dma32BitAddresses = TRUE;
        dd.InterfaceType = PCIBus;
        dd.MaximumLength = 65536;
        d->Dma = IoGetDmaAdapter(d->Pdo, &dd, &maps);
        if (d->Dma) {
            d->DmaVa = d->Dma->DmaOperations->AllocateCommonBuffer(d->Dma, 65536, &d->DmaPa, TRUE);
            if (d->DmaVa && (d->DmaPa.QuadPart >> 31)) {
                d->Dma->DmaOperations->FreeCommonBuffer(d->Dma, 65536, d->DmaPa, d->DmaVa, TRUE);
                d->DmaVa = NULL;
            }
            d->DmaLen = d->DmaVa ? 65536 : 0;
        }
#if PS4SDIO_DEBUG
        Logf(d, "SDMA buffer %p at %I64x\n", d->DmaVa, d->DmaPa.QuadPart);
#else
        Logf(d, "SDMA buffer %s\n", d->DmaVa ? "allocated" : "unavailable: PIO");
#endif
    }
    {
        IO_CONNECT_INTERRUPT_PARAMETERS ip;
        NTSTATUS ist;
        KeInitializeDpc(&d->IrqDpc, IrqDpc, d);
        KeInitializeEvent(&d->IrqEvt, SynchronizationEvent, FALSE);
        KeInitializeEvent(&d->XferEvt, NotificationEvent, FALSE);
        RtlZeroMemory(&ip, sizeof(ip));
        ip.Version = CONNECT_MESSAGE_BASED;
        ip.MessageBased.PhysicalDeviceObject = d->Pdo;
        ip.MessageBased.ConnectionContext.Generic = (PVOID *)&d->IrqTable;
        ip.MessageBased.MessageServiceRoutine = MsgIsr;
        ip.MessageBased.ServiceContext = d;
        ip.MessageBased.FallBackServiceRoutine = LineIsr;
        ist = IoConnectInterruptEx(&ip);
        if (NT_SUCCESS(ist)) {
            if (ip.Version == CONNECT_MESSAGE_BASED) d->Irq = ((PIO_INTERRUPT_MESSAGE_INFO)d->IrqTable)->MessageInfo[0].InterruptObject;
            else { d->Irq = (PKINTERRUPT)d->IrqTable; d->IrqTable = NULL; }
        }
        Logf(d, "interrupt %x (%s)\n", ist, ip.Version == CONNECT_MESSAGE_BASED ? "MSI" : "line");
    }
    Cmd52W(d, 0, 0x04, 0x07);                            /* CCCR IEN: master, fn1, fn2 */
    SaveLog(d);
    ExSetTimerResolution(10000, TRUE);                    /* 1 ms polling until the first interrupt */
    d->FineTimer = TRUE;
    d->Stop = FALSE;
    if (NT_SUCCESS(PsCreateSystemThread(&h, THREAD_ALL_ACCESS, NULL, NULL, NULL, Service, d))) {
        ObReferenceObjectByHandle(h, THREAD_ALL_ACCESS, NULL, KernelMode, (PVOID *)&d->Thread, NULL);
        ZwClose(h);
    }
    if (d->FwReady) {
        KeWaitForSingleObject(&d->Bus, Executive, KernelMode, FALSE, NULL);
        d->CurWr = d->CurRd = 0;
        d->WrBitmap = 0;
        d->WlanUp = TRUE;
        d->AggMask = 7;
        KeReleaseMutex(&d->Bus, FALSE);
    }
    if (d->BtReady && !d->BtPdo && (d->Bt = MakeChild(d, KIND_BT)) != NULL) d->BtPdo = d->Bt->Self;
    if (d->FwReady && !d->WlanPdo && (d->Wlan = MakeChild(d, KIND_WLAN)) != NULL) d->WlanPdo = d->Wlan->Self;
    IoInvalidateDeviceRelations(d->Pdo, BusRelations);
    return STATUS_SUCCESS;
}

static void StopAll(DEV *d)
{
    d->Stop = TRUE;
    if (d->Thread) {
        KeWaitForSingleObject(d->Thread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(d->Thread);
        d->Thread = NULL;
        if (d->FineTimer) { ExSetTimerResolution(0, FALSE); d->FineTimer = FALSE; }
    }
    if (d->Regs) wr32(d, R_SIGEN, 0);
    if (d->Irq) {
        IO_DISCONNECT_INTERRUPT_PARAMETERS dp;
        RtlZeroMemory(&dp, sizeof(dp));
        dp.Version = d->IrqTable ? CONNECT_MESSAGE_BASED : CONNECT_LINE_BASED;
        dp.ConnectionContext.Generic = d->IrqTable ? d->IrqTable : (PVOID)d->Irq;
        IoDisconnectInterruptEx(&dp);
        d->Irq = NULL; d->IrqTable = NULL;
    }
    if (d->DmaVa) { d->Dma->DmaOperations->FreeCommonBuffer(d->Dma, 65536, d->DmaPa, d->DmaVa, TRUE); d->DmaVa = NULL; }
    if (d->Dma) { d->Dma->DmaOperations->PutDmaAdapter(d->Dma); d->Dma = NULL; }
    d->BtReady = FALSE;
    d->WlanUp = FALSE;
    BtFlushReads(d);
}

static NTSTATUS Pnp(PDEVICE_OBJECT o, PIRP irp)
{
    DEV *d = o->DeviceExtension;
    PIO_STACK_LOCATION s = IoGetCurrentIrpStackLocation(irp);
    NTSTATUS st;

    if (d->Magic == MAGIC_PDO) return ChildPnp((CHILD *)d, irp);

    switch (s->MinorFunction) {
    case IRP_MN_START_DEVICE:
        st = IoForwardIrpSynchronously(d->Lower, irp) ? irp->IoStatus.Status : STATUS_UNSUCCESSFUL;
        if (NT_SUCCESS(st)) st = Start(d, s->Parameters.StartDevice.AllocatedResourcesTranslated);
        irp->IoStatus.Status = st;
        IoCompleteRequest(irp, IO_NO_INCREMENT);
        return st;
    case IRP_MN_QUERY_DEVICE_RELATIONS:
        if (s->Parameters.QueryDeviceRelations.Type == BusRelations) {
            PDEVICE_RELATIONS r = ExAllocatePoolWithTag(PagedPool, sizeof(DEVICE_RELATIONS) + 2 * sizeof(PDEVICE_OBJECT), 'dsP4');
            if (!r) return Done(irp, STATUS_INSUFFICIENT_RESOURCES, 0);
            r->Count = 0;
            if (d->Bt && d->Bt->Present) { r->Objects[r->Count++] = d->BtPdo; ObReferenceObject(d->BtPdo); }
            if (d->Wlan && d->Wlan->Present) { r->Objects[r->Count++] = d->WlanPdo; ObReferenceObject(d->WlanPdo); }
            irp->IoStatus.Information = (ULONG_PTR)r;
            irp->IoStatus.Status = STATUS_SUCCESS;
        }
        break;
    case IRP_MN_REMOVE_DEVICE:
        StopAll(d);
        if (d->Bt) { d->Bt->Present = FALSE; if (!d->Bt->Started) { IoDeleteDevice(d->BtPdo); } d->Bt = NULL; d->BtPdo = NULL; }
        if (d->Wlan) { d->Wlan->Present = FALSE; if (!d->Wlan->Started) { IoDeleteDevice(d->WlanPdo); } d->Wlan = NULL; d->WlanPdo = NULL; }
        if (d->Regs) { wr8(d, R_POWER, 0); wr16(d, R_CLOCK, 0); MmUnmapIoSpace((PVOID)d->Regs, d->RegLen); d->Regs = NULL; }
        if (d->Fw) { ExFreePool(d->Fw); d->Fw = NULL; }
        irp->IoStatus.Status = STATUS_SUCCESS;
        IoSkipCurrentIrpStackLocation(irp);
        st = IoCallDriver(d->Lower, irp);
        IoDetachDevice(d->Lower);
        IoDeleteDevice(o);
        return st;
    case IRP_MN_SURPRISE_REMOVAL: case IRP_MN_STOP_DEVICE:
        StopAll(d);
        irp->IoStatus.Status = STATUS_SUCCESS;
        break;
    case IRP_MN_QUERY_STOP_DEVICE: case IRP_MN_QUERY_REMOVE_DEVICE:
    case IRP_MN_CANCEL_STOP_DEVICE: case IRP_MN_CANCEL_REMOVE_DEVICE:
        irp->IoStatus.Status = STATUS_SUCCESS;
        break;
    }
    return Fwd(o, irp);
}

static NTSTATUS Ioctl(PDEVICE_OBJECT o, PIRP irp)
{
    DEV *d = o->DeviceExtension;
    if (d->Magic == MAGIC_PDO) {
        if (((CHILD *)d)->Kind == KIND_BT) return BtIoctl((CHILD *)d, irp);
        return Done(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
    }
    return Fwd(o, irp);
}

static NTSTATUS Other(PDEVICE_OBJECT o, PIRP irp)
{
    DEV *d = o->DeviceExtension;
    if (d->Magic == MAGIC_PDO) {
        UCHAR mj = IoGetCurrentIrpStackLocation(irp)->MajorFunction;
        if (mj == IRP_MJ_CREATE || mj == IRP_MJ_CLOSE || mj == IRP_MJ_CLEANUP) return Done(irp, STATUS_SUCCESS, 0);
        {
            NTSTATUS st = irp->IoStatus.Status;
            IoCompleteRequest(irp, IO_NO_INCREMENT);
            return st;
        }
    }
    return Fwd(o, irp);
}

static NTSTATUS AddDevice(PDRIVER_OBJECT drv, PDEVICE_OBJECT pdo)
{
    PDEVICE_OBJECT o;
    NTSTATUS st = IoCreateDevice(drv, sizeof(DEV), NULL, FILE_DEVICE_UNKNOWN, FILE_DEVICE_SECURE_OPEN, FALSE, &o);
    if (!NT_SUCCESS(st)) return st;
    DEV *d = o->DeviceExtension;
    RtlZeroMemory(d, sizeof(*d));
    d->Magic = MAGIC_FDO;
    d->Self = o; d->Pdo = pdo;
    KeInitializeMutex(&d->Bus, 0);
    KeInitializeSpinLock(&d->Lock);
    KeInitializeSpinLock(&d->TLock);
    KeInitializeEvent(&d->CmdEvt, NotificationEvent, FALSE);
    KeInitializeEvent(&d->WrEvt, NotificationEvent, FALSE);
    InitializeListHead(&d->Reads[0]);
    InitializeListHead(&d->Reads[1]);
    d->Lower = IoAttachDeviceToDeviceStack(o, pdo);
    o->Flags |= DO_POWER_PAGABLE;
    o->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

static void Unload(PDRIVER_OBJECT drv) { UNREFERENCED_PARAMETER(drv); }

NTSTATUS DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING reg)
{
    ULONG i;
    UNREFERENCED_PARAMETER(reg);
    for (i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++) drv->MajorFunction[i] = Other;
    drv->MajorFunction[IRP_MJ_PNP] = Pnp;
    drv->MajorFunction[IRP_MJ_POWER] = Power;
    drv->MajorFunction[IRP_MJ_DEVICE_CONTROL] = Ioctl;
    drv->MajorFunction[IRP_MJ_INTERNAL_DEVICE_CONTROL] = Ioctl;
    drv->DriverExtension->AddDevice = AddDevice;
    drv->DriverUnload = Unload;
    return STATUS_SUCCESS;
}
