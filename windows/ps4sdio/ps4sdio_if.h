/*
 * ps4sdio_if.h - interface the PS4 SDIO bus driver (ps4sdio.sys) gives the
 * Wi-Fi function driver (ps4wlan.sys) on the PS4SDIO\WLAN child, obtained
 * with IRP_MN_QUERY_INTERFACE.  All calls at PASSIVE_LEVEL; the callbacks
 * run on ps4sdio's service thread (PASSIVE_LEVEL).
 *
 * The Marvell SD8897 firmware is already running when the child appears.
 */
#pragma once

/* {6f3a91d2-5b7e-4c1a-9e43-2d8b07c4a1f5} */
DEFINE_GUID(GUID_PS4SDIO_WLAN_INTERFACE,
    0x6f3a91d2, 0x5b7e, 0x4c1a, 0x9e, 0x43, 0x2d, 0x8b, 0x07, 0xc4, 0xa1, 0xf5);

#define PS4SDIO_WLAN_IF_VERSION 2   /* 2: TxFrames */

/* an Ethernet II frame from the air (RxPD and LLC/SNAP already removed) */
typedef void (*PS4SDIO_RX_FN)(void *CbCtx, const unsigned char *Frame, unsigned long Len, long Snr, long Nf);
/* a firmware event: mwifiex event id and its body */
typedef void (*PS4SDIO_EVENT_FN)(void *CbCtx, unsigned long EventId, const unsigned char *Body, unsigned long Len);

typedef struct _PS4SDIO_WLAN_IF {
    INTERFACE If;
    /* one host command; *Result = firmware result code, Resp = payload after the 8-byte command header */
    NTSTATUS (*HostCmd)(void *Ctx, unsigned short Id, const unsigned char *Payload, unsigned short PayloadLen,
                        unsigned char *Resp, unsigned long RespCap, unsigned long *RespLen, unsigned short *Result);
    /* send one Ethernet II frame */
    NTSTATUS (*TxFrame)(void *Ctx, const unsigned char *Frame, unsigned long Len);
    void (*SetCallbacks)(void *Ctx, void *CbCtx, PS4SDIO_RX_FN Rx, PS4SDIO_EVENT_FN Event);
    unsigned char Mac[6];
    unsigned long FwRelease;      /* GET_HW_SPEC fw_release_number */
    unsigned long FwCap;          /* GET_HW_SPEC fw_cap_info */
    unsigned long HtCap;          /* dot_11n_dev_cap */
    unsigned long VhtCap;         /* dot_11ac_dev_cap */
    /* version 2: several Ethernet II frames in as few SDIO transfers as the free ports allow
       (multi-port aggregation); *Sent = how many went out, in order */
    NTSTATUS (*TxFrames)(void *Ctx, const unsigned char *const *Frames, const unsigned long *Lens, unsigned long Count, unsigned long *Sent);
} PS4SDIO_WLAN_IF;
