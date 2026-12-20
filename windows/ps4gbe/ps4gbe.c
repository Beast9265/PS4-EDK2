// SPDX-License-Identifier: GPL-2.0
/*
 * ps4gbe - NDIS 6.30 miniport for the PS4 southbridge Gigabit Ethernet
 * (Belize 104D:90C9 / Aeolia 104D:909E / Baikal 104D:90D8, function 00:14.1).
 *
 * The MAC is a Marvell Yukon-2 (Belize: Optima Prime 0xBD rev 1).  The
 * hardware programming follows the Linux sky2 driver with the PS4 changes of
 * the ps4-linux tree (drivers/net/ethernet/marvell/sky2.c):
 *
 *   - Interrupts reach the CPU through the southbridge glue (00:14.4), not
 *     through the function's own MSI capability.  Windows programs the PCI
 *     MSI capability of 00:14.1 as usual; the PS4 hypervisor (Ps4HvDxe)
 *     mirrors that message into the glue (function 1, subfunction 0, AMD-Vi
 *     remapping entry 23 - the slots Linux uses) and keeps the function's
 *     own MSI off.
 *   - The glue needs an extra acknowledge (AEOLIA_SP_ICR) in the interrupt
 *     handler and at the end of the poll.
 *   - DMA is limited to 31 bits.  All descriptors and packet buffers live in
 *     one physically contiguous block below 2 GiB; packets are copied in and
 *     out (no scatter/gather, no offloads).
 *   - The MAC address is in the southbridge boot parameters: 00:14.6 BAR5 +
 *     0x2F000.
 *
 * One port, MTU 1500, no checksum/LSO/RSS/VLAN offload.
 */

#include <ndis.h>
#include <ntstrsafe.h>
#include "sky2_regs.h"
#include "mts_glue_interface.h"

#define PS4GBE_TAG              'eg4P'
#define PS4GBE_VENDOR_DESC      "Sony PS4 Gigabit Ethernet (Yukon-2)"
#define PS4GBE_DRIVER_VERSION   0x00010000      // 1.0

#define ETH_ALEN                6
#define ETH_HLEN                14
#define VLAN_HLEN               4
#define ETH_DATA_LEN            1500
#define ETH_FRAME_MAX           (ETH_DATA_LEN + ETH_HLEN)

// Rings.  One Rx buffer takes two list elements (ADDR64 + PACKET), one Tx
// frame takes one (the upper address is always 0 below 2 GiB).
// The status ring must not cross a 4 KiB page: on the PS4 the chip's status
// writes past the first page never show up (seen: the driver stuck at
// status index 512 while STAT_PUT_IDX went on).  512 elements = 4 KiB, more
// than the 128 Rx + 128 Tx completions that can be outstanding.
#define RX_LE_SIZE              512
#define RX_PENDING              256         // one list element each (+ one ADDR64 at the start)
#define TX_RING_SIZE            128
#define TX_PENDING              (TX_RING_SIZE - 2)
#define ST_SIZE                 512
#define BUF_SIZE                2048
#define RING_NEXT(x, s)         (((x) + 1) & ((s) - 1))

// Loaned receive buffers (option RxLoan): the stack gets the DMA buffer itself and gives it back
// (MiniportReturnNetBufferLists) instead of a copy. A pool this size keeps RX_PENDING of them in the
// ring while the rest is with the stack; with fewer than RX_POOL_LOW free the stack is told to copy.
#define RX_POOL                 1024
#define RX_POOL_LOW             96
#define RX_BATCH                32
#define LSO_MAX_SIZE            60000       // one large send: 30 Tx buffers of the 126 in the ring

#define RX_DATA_SIZE            ((ETH_DATA_LEN + ETH_HLEN + VLAN_HLEN + 7) & ~7)

#define MAX_MCAST               32

#define PHY_RETRIES             1000

// Linux mii.h bits used by the autoneg result
#define ADVERTISE_PAUSE_CAP     0x0400
#define ADVERTISE_PAUSE_ASYM    0x0800
#define LPA_PAUSE_CAP           0x0400
#define LPA_PAUSE_ASYM          0x0800

#define PCI_STATUS              0x06
#define PCI_STATUS_ERROR_BITS   0xF900
#define PCI_ERR_UNCOR_STATUS    0x04
#define PCI_EXP_LNKCTL_ASPMC    0x0003

#define AEOLIA_SPM_BP_BASE      0x2F000

enum flow_control { FC_NONE = 0, FC_TX = 1, FC_RX = 2, FC_BOTH = 3 };

typedef struct _ADAPTER {
    NDIS_HANDLE             AdapterHandle;
    volatile UCHAR          *Regs;
    PHYSICAL_ADDRESS        RegsPa;
    ULONG                   RegsLen;
    NDIS_HANDLE             InterruptHandle;
    NDIS_INTERRUPT_TYPE     InterruptType;
    NDIS_HANDLE             NblPool;
    NDIS_HANDLE             TimerHandle;

    u8                      ChipId;
    u8                      ChipRev;
    u32                     Flags;          // SKY2_HW_*
    u16                     PhyAddr;
    u16                     DeviceId;
    struct _MTS_DMA_STATE   *MtsDma; /* Baikal unpublished common buffers */
    PUCHAR                  MtsRxIndication; /* CPU-only NDIS receive storage */

    // DMA block (below 2 GiB)
    PVOID                   DmaVa;
    PHYSICAL_ADDRESS        DmaPa;
    SIZE_T                  DmaLen;
    struct sky2_status_le   *StLe;
    u32                     StPa;
    struct sky2_rx_le       *RxLe;
    u32                     RxLePa;
    struct sky2_tx_le       *TxLe;
    u32                     TxLePa;
    PUCHAR                  RxBuf;
    u32                     RxBufPa;
    PUCHAR                  TxBuf;
    u32                     TxBufPa;

    u16                     StIdx;
    u16                     RxPut;
    u16                     RxNext;
    u16                     TxProd;
    u16                     TxCons;

    // Rx indications: one NBL + MDL per Rx buffer
    PNET_BUFFER_LIST        RxNbl[RX_PENDING];
    PMDL                    RxMdl[RX_PENDING];

    NDIS_SPIN_LOCK          TxLock;
    PNET_BUFFER_LIST        TxQHead, TxQTail;   // waiting for room in the ring
    PNET_BUFFER             TxQCur;             // next NB of TxQHead to copy
    ULONG                   TxQLen;
    NDIS_SPIN_LOCK          PollLock;

    UCHAR                   PermAddr[ETH_ALEN];
    UCHAR                   CurrAddr[ETH_ALEN];
    UCHAR                   McList[MAX_MCAST][ETH_ALEN];
    ULONG                   McCount;
    ULONG                   PacketFilter;
    ULONG                   Lookahead;

    BOOLEAN                 LinkUp;
    ULONG                   Speed;          // Mbit/s
    BOOLEAN                 FullDuplex;
    enum flow_control       FlowMode;
    enum flow_control       FlowStatus;
    volatile LONG           Paused;
    volatile LONG           Halting;
    ULONG                   Interrupts;
    ULONG                   Ticks;
    ULONG                   StStalls;       // status elements the chip had announced but not yet written
    ULONG                   LostIrqs;       // work the watchdog found without an interrupt
    ULONG                   PhyLogs;

    // Options: DWORDs in the adapter's registry key, read at initialisation. 0 (or absent) = as before.
    ULONG                   OptRxLoan, OptRxCsum, OptTxCsum, OptLso;
    BOOLEAN                 CsumRx, CsumTx, LsoOn;      // what is switched on now (OID_TCP_OFFLOAD_PARAMETERS)
    u16                     TxLastMss;
    u32                     TxTcpSum;       // the checksum start/write offsets the chip was last given (OP_TCPLISW)

    PUCHAR                  PoolVa;                     // RX_POOL receive buffers of BUF_SIZE
    u32                     PoolPa;
    PNET_BUFFER_LIST        PoolNbl[RX_POOL];
    PMDL                    PoolMdl[RX_POOL];
    u16                     PoolFree[RX_POOL];          // free buffers (a stack), under PoolLock
    ULONG                   PoolFreeCount;
    KSPIN_LOCK              PoolLock;
    u16                     Posted[RX_PENDING];         // buffers in the ring, in the order the chip fills them
    ULONG                   PostedHead, PostedCount;    // under PollLock
    volatile LONG           RxLoaned;                   // buffers the stack holds
    ULONG64                 RxStarved, RxOverrun;

    ULONG64                 TxOk, RxOk, TxBytes, RxBytes, RxErr, RxDrop, TxDrop, TxErr;
    ULONG64                 RxUcast, RxMcast, RxBcast, TxUcast, TxMcast, TxBcast;
    ULONG64                 RxUcastB, RxMcastB, RxBcastB, TxUcastB, TxMcastB, TxBcastB;
} ADAPTER, *PADAPTER;

static NDIS_HANDLE gDriverHandle;

// The kernel loads a driver wherever it likes: the image needs a base
// relocation directory even when the code is all RIP-relative (without one
// the load fails with STATUS_CONFLICTING_ADDRESSES, Code 39).  One absolute
// pointer makes the linker emit it.
volatile void *gRelocAnchor = &gDriverHandle;

static const NDIS_OID gSupportedOids[] = {
    OID_GEN_SUPPORTED_LIST,
    OID_GEN_HARDWARE_STATUS,
    OID_GEN_MEDIA_SUPPORTED,
    OID_GEN_MEDIA_IN_USE,
    OID_GEN_PHYSICAL_MEDIUM,
    OID_GEN_MAXIMUM_LOOKAHEAD,
    OID_GEN_MAXIMUM_FRAME_SIZE,
    OID_GEN_MAXIMUM_TOTAL_SIZE,
    OID_GEN_TRANSMIT_BLOCK_SIZE,
    OID_GEN_RECEIVE_BLOCK_SIZE,
    OID_GEN_TRANSMIT_BUFFER_SPACE,
    OID_GEN_RECEIVE_BUFFER_SPACE,
    OID_GEN_VENDOR_ID,
    OID_GEN_VENDOR_DESCRIPTION,
    OID_GEN_VENDOR_DRIVER_VERSION,
    OID_GEN_DRIVER_VERSION,
    OID_GEN_CURRENT_PACKET_FILTER,
    OID_GEN_CURRENT_LOOKAHEAD,
    OID_GEN_MAC_OPTIONS,
    OID_GEN_LINK_SPEED,
    OID_GEN_MEDIA_CONNECT_STATUS,
    OID_GEN_MAXIMUM_SEND_PACKETS,
    OID_GEN_XMIT_OK,
    OID_GEN_RCV_OK,
    OID_GEN_XMIT_ERROR,
    OID_GEN_RCV_ERROR,
    OID_GEN_RCV_NO_BUFFER,
    OID_GEN_STATISTICS,
    OID_TCP_OFFLOAD_PARAMETERS,
    OID_OFFLOAD_ENCAPSULATION,
    OID_GEN_INTERRUPT_MODERATION,
    OID_802_3_PERMANENT_ADDRESS,
    OID_802_3_CURRENT_ADDRESS,
    OID_802_3_MULTICAST_LIST,
    OID_802_3_MAXIMUM_LIST_SIZE,
    OID_802_3_RCV_ERROR_ALIGNMENT,
    OID_802_3_XMIT_ONE_COLLISION,
    OID_802_3_XMIT_MORE_COLLISIONS,
};

static const NDIS_OID gMtsSupportedOids[] = {
    OID_GEN_SUPPORTED_LIST,
    OID_GEN_HARDWARE_STATUS,
    OID_GEN_MEDIA_SUPPORTED,
    OID_GEN_MEDIA_IN_USE,
    OID_GEN_PHYSICAL_MEDIUM,
    OID_GEN_MAXIMUM_LOOKAHEAD,
    OID_GEN_MAXIMUM_FRAME_SIZE,
    OID_GEN_MAXIMUM_TOTAL_SIZE,
    OID_GEN_TRANSMIT_BLOCK_SIZE,
    OID_GEN_RECEIVE_BLOCK_SIZE,
    OID_GEN_TRANSMIT_BUFFER_SPACE,
    OID_GEN_RECEIVE_BUFFER_SPACE,
    OID_GEN_VENDOR_ID,
    OID_GEN_VENDOR_DESCRIPTION,
    OID_GEN_VENDOR_DRIVER_VERSION,
    OID_GEN_DRIVER_VERSION,
    OID_GEN_CURRENT_PACKET_FILTER,
    OID_GEN_CURRENT_LOOKAHEAD,
    OID_GEN_MAC_OPTIONS,
    OID_GEN_LINK_SPEED,
    OID_GEN_MEDIA_CONNECT_STATUS,
    OID_GEN_MAXIMUM_SEND_PACKETS,
    OID_GEN_XMIT_OK,
    OID_GEN_RCV_OK,
    OID_GEN_XMIT_ERROR,
    OID_GEN_RCV_ERROR,
    OID_GEN_RCV_NO_BUFFER,
    OID_GEN_STATISTICS,
    OID_GEN_INTERRUPT_MODERATION,
    OID_802_3_PERMANENT_ADDRESS,
    OID_802_3_CURRENT_ADDRESS,
    OID_802_3_MULTICAST_LIST,
    OID_802_3_MAXIMUM_LIST_SIZE,
    OID_802_3_RCV_ERROR_ALIGNMENT,
    OID_802_3_XMIT_ONE_COLLISION,
    OID_802_3_XMIT_MORE_COLLISIONS,
};

/* ------------------------------------------------------------------------ */
/* Register access                                                          */

static __forceinline u32 rd32(PADAPTER A, unsigned r) { return READ_REGISTER_ULONG((volatile ULONG *)(A->Regs + r)); }
static __forceinline u16 rd16(PADAPTER A, unsigned r) { return READ_REGISTER_USHORT((volatile USHORT *)(A->Regs + r)); }
static __forceinline u8  rd8 (PADAPTER A, unsigned r) { return READ_REGISTER_UCHAR((volatile UCHAR *)(A->Regs + r)); }
static __forceinline void wr32(PADAPTER A, unsigned r, u32 v) { WRITE_REGISTER_ULONG((volatile ULONG *)(A->Regs + r), v); }
static __forceinline void wr16(PADAPTER A, unsigned r, u16 v) { WRITE_REGISTER_USHORT((volatile USHORT *)(A->Regs + r), v); }
static __forceinline void wr8 (PADAPTER A, unsigned r, u8 v)  { WRITE_REGISTER_UCHAR((volatile UCHAR *)(A->Regs + r), v); }

#define SK_GMAC_REG(port, reg)  (BASE_GMAC_1 + (port) * (BASE_GMAC_2 - BASE_GMAC_1) + (reg))
static __forceinline u16 gma_rd16(PADAPTER A, unsigned r) { return rd16(A, SK_GMAC_REG(0, r)); }
static __forceinline void gma_wr16(PADAPTER A, unsigned r, u16 v) { wr16(A, SK_GMAC_REG(0, r), v); }
static void gma_set_addr(PADAPTER A, unsigned r, const UCHAR *a)
{
    gma_wr16(A, r,     (u16)a[0] | ((u16)a[1] << 8));
    gma_wr16(A, r + 4, (u16)a[2] | ((u16)a[3] << 8));
    gma_wr16(A, r + 8, (u16)a[4] | ((u16)a[5] << 8));
}

static __forceinline u32 pci_rd32(PADAPTER A, unsigned r) { return rd32(A, Y2_CFG_SPC + r); }
static __forceinline u16 pci_rd16(PADAPTER A, unsigned r) { return rd16(A, Y2_CFG_SPC + r); }
static __forceinline void pci_wr32(PADAPTER A, unsigned r, u32 v) { wr32(A, Y2_CFG_SPC + r, v); }
static __forceinline void pci_wr16(PADAPTER A, unsigned r, u16 v) { wr16(A, Y2_CFG_SPC + r, v); }

/* Debug build switch: build with -DPS4GBE_DEBUG=1 for the hypervisor UART
   log, the verbose logs (addresses, MAC, resources) and the OptTrial option
   guard.  Release (the default, the signed build): LOG goes only to the
   kernel debugger at warning level, DLOG is compiled out, and no log prints
   a pointer or a physical address. */
#ifndef PS4GBE_DEBUG
#define PS4GBE_DEBUG 0
#endif

/* Log to the kernel debugger and, in a debug build, to the console UART
   through the PS4 hypervisor (Ps4HvDxe VMMCALL 'PS4L').  Windows on the PS4
   always runs under that hypervisor. */
static void HvLog(const char *fmt, ...)
{
    char    buf[256];
    va_list va;
    size_t  n;

    va_start(va, fmt);
    if (!NT_SUCCESS(RtlStringCbVPrintfA(buf, sizeof(buf) - 2, fmt, va)))
        buf[sizeof(buf) - 3] = 0;
    va_end(va);
    n = strlen(buf);
    buf[n++] = '\n';
    buf[n] = 0;
#if PS4GBE_DEBUG
    DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_ERROR_LEVEL, "%s", buf);
    {
        unsigned long long rax = 0x4C345350;
        __asm__ __volatile__("vmmcall" : "+a"(rax) : "c"(buf), "d"((unsigned long long)n) : "memory");
    }
#else
    DbgPrintEx(DPFLTR_IHVNETWORK_ID, DPFLTR_WARNING_LEVEL, "%s", buf);
#endif
}

#ifndef PS4GBE_STAT_LOG
#define PS4GBE_STAT_LOG 0
#endif

#define LOG(fmt, ...) HvLog("ps4gbe: " fmt, __VA_ARGS__)
#if PS4GBE_DEBUG
#define DLOG(fmt, ...) HvLog("ps4gbe: " fmt, __VA_ARGS__)
#else
#define DLOG(fmt, ...) do { } while (0)
#endif

static PNET_BUFFER_LIST TxDrain(struct _ADAPTER *A);
static PNET_BUFFER_LIST TxFlush(struct _ADAPTER *A, NDIS_STATUS st);

/* ------------------------------------------------------------------------ */
/* PHY (sky2.c gm_phy_write / gm_phy_read)                                  */

static int gm_phy_write(PADAPTER A, u16 reg, u16 val)
{
    gma_wr16(A, GM_SMI_DATA, val);
    gma_wr16(A, GM_SMI_CTRL, GM_SMI_CT_PHY_AD(A->PhyAddr) | GM_SMI_CT_REG_AD(reg));
    for (int i = 0; i < PHY_RETRIES; i++) {
        u16 ctrl = gma_rd16(A, GM_SMI_CTRL);
        if (ctrl == 0xFFFF)
            return -1;
        if (!(ctrl & GM_SMI_CT_BUSY))
            return 0;
        NdisStallExecution(10);
    }
    if (A->PhyLogs++ < 8) LOG("phy write timeout reg %u", reg);
    return -1;
}

static u16 gm_phy_read(PADAPTER A, u16 reg)
{
    gma_wr16(A, GM_SMI_CTRL, GM_SMI_CT_PHY_AD(A->PhyAddr) | GM_SMI_CT_REG_AD(reg) | GM_SMI_CT_OP_RD);
    for (int i = 0; i < PHY_RETRIES; i++) {
        u16 ctrl = gma_rd16(A, GM_SMI_CTRL);
        if (ctrl == 0xFFFF)
            return 0;
        if (ctrl & GM_SMI_CT_RD_VAL)
            return gma_rd16(A, GM_SMI_DATA);
        NdisStallExecution(10);
    }
    if (A->PhyLogs++ < 8) LOG("phy read timeout reg %u", reg);
    return 0;
}

/* ------------------------------------------------------------------------ */
/* Chip bring-up (sky2_init / sky2_reset / sky2_power_on)                   */

static int sky2_init(PADAPTER A)
{
    pci_wr32(A, PCI_DEV_REG3, 0);
    wr8(A, B0_CTST, CS_RST_CLR);

    A->ChipId  = rd8(A, B2_CHIP_ID);
    A->ChipRev = (rd8(A, B2_MAC_CFG) & CFG_CHIP_R_MSK) >> 4;

    switch (A->ChipId) {
    case CHIP_ID_YUKON_OPT:
    case CHIP_ID_YUKON_PRM:
    case CHIP_ID_YUKON_OP_2:
        A->Flags = SKY2_HW_GIGABIT | SKY2_HW_NEW_LE | SKY2_HW_ADV_POWER_CTL;
        break;
    default:
        LOG("unsupported chip type 0x%x", A->ChipId);
        return -1;
    }

    if (rd8(A, B2_E_0))
        A->Flags |= SKY2_HW_RAM_BUFFER;

    LOG("chip type 0x%x rev %u, ram buffer %uK", A->ChipId, A->ChipRev, rd8(A, B2_E_0) * 4);
    return 0;
}

static void sky2_power_on(PADAPTER A)
{
    u32 reg;

    wr8(A, B0_POWER_CTRL, PC_VAUX_ENA | PC_VCC_ENA | PC_VAUX_OFF | PC_VCC_ON);
    wr32(A, B2_Y2_CLK_CTRL, Y2_CLK_DIV_DIS);
    wr8(A, B2_Y2_CLK_GATE, 0);

    if (A->Flags & SKY2_HW_ADV_POWER_CTL) {
        pci_wr32(A, PCI_DEV_REG3, 0);
        reg = pci_rd32(A, PCI_DEV_REG4);
        reg &= P_ASPM_CONTROL_MSK;
        pci_wr32(A, PCI_DEV_REG4, reg);
        reg = pci_rd32(A, PCI_DEV_REG5);
        reg &= P_CTL_TIM_VMAIN_AV_MSK;
        pci_wr32(A, PCI_DEV_REG5, reg);
        pci_wr32(A, PCI_CFG_REG_1, 0);
        wr16(A, B0_CTST, Y2_HW_WOL_ON);
        reg = rd32(A, B2_GP_IO);
        reg |= GLB_GPIO_STAT_RACE_DIS;
        wr32(A, B2_GP_IO, reg);
        rd32(A, B2_GP_IO);
    }

    wr16(A, B0_CTST, Y2_LED_STAT_ON);
}

static u32 sky2_us2clk(u32 us) { return 125 * us; }     // OPT/PRM/OP_2 core clock: 125 MHz

static void sky2_gmac_reset(PADAPTER A)
{
    u16 reg;

    wr8(A, SK_REG(0, GMAC_IRQ_MSK), 0);
    gma_wr16(A, GM_MC_ADDR_H1, 0);
    gma_wr16(A, GM_MC_ADDR_H2, 0);
    gma_wr16(A, GM_MC_ADDR_H3, 0);
    gma_wr16(A, GM_MC_ADDR_H4, 0);
    reg = gma_rd16(A, GM_RX_CTRL);
    reg |= GM_RXCR_UCF_ENA | GM_RXCR_MCF_ENA;
    gma_wr16(A, GM_RX_CTRL, reg);
}

static void sky2_reset(PADAPTER A)
{
    u16 status;
    u32 hwe_mask = Y2_HWE_ALL_MASK;

    if (A->DeviceId == 0x909E) {
        // Aeolia (CUH-10xx): ps4-linux' extra setup
        u32 val1, val2;
        wr32(A, 0x60, 0x32100);
        wr32(A, 0x64, 6);
        wr32(A, 0x68, 0x63b9c);
        wr32(A, 0x6c, 0x300);
        val1 = rd32(A, 0x158);
        val2 = rd32(A, 0x160);
        val1 &= ~0x33333333;
        val2 &= ~0xCC00000;
        wr32(A, 0x158, val1);
        wr32(A, 0x160, val2);
    }

    // disable ASF
    wr8(A, B28_Y2_ASF_STAT_CMD, Y2_ASF_RESET);
    wr16(A, B0_CTST, Y2_ASF_DISABLE);

    // software reset
    wr8(A, B0_CTST, CS_RST_SET);
    wr8(A, B0_CTST, CS_RST_CLR);

    wr8(A, B2_TST_CTRL1, TST_CFG_WRITE_ON);
    status = pci_rd16(A, PCI_STATUS);
    status |= PCI_STATUS_ERROR_BITS;
    pci_wr16(A, PCI_STATUS, status);
    wr8(A, B0_CTST, CS_MRST_CLR);

    // PCI Express endpoint
    wr32(A, Y2_CFG_AER + PCI_ERR_UNCOR_STATUS, 0xFFFFFFFF);
    if (rd32(A, B0_HWE_ISRC) & Y2_IS_PCI_EXP)
        LOG("ignoring stuck error report bit");
    else
        hwe_mask |= Y2_IS_PCI_EXP;

    sky2_power_on(A);
    wr8(A, B2_TST_CTRL1, TST_CFG_WRITE_OFF);

    wr8(A, SK_REG(0, GMAC_LINK_CTRL), GMLC_RST_SET);
    wr8(A, SK_REG(0, GMAC_LINK_CTRL), GMLC_RST_CLR);

    if (A->DeviceId != 0x909E) {        // "Do not perform phy resets on aeolia, it will hang"
        u16 reg;

        if (A->ChipId == CHIP_ID_YUKON_OPT && A->ChipRev == 0) {
            wr32(A, Y2_PEX_PHY_DATA, (0x80UL << 16) | (1 << 7));
            reg = 10;
            wr32(A, Y2_PEX_PHY_DATA, PEX_DB_ACCESS | (0x08UL << 16));
        } else {
            reg = 3;
        }

        reg <<= PSM_CONFIG_REG4_TIMER_PHY_LINK_DETECT_BASE;
        reg |= PSM_CONFIG_REG4_RST_PHY_LINK_DETECT;

        wr8(A, B2_TST_CTRL1, TST_CFG_WRITE_ON);
        pci_wr16(A, PSM_CONFIG_REG4, reg);

        reg = pci_rd16(A, PSM_CONFIG_REG3);
        if (reg & PCI_EXP_LNKCTL_ASPMC) {
            // restore the PCIe Link Control register (PCIe capability)
            u8 cap = (u8)pci_rd16(A, 0x34);
            for (int n = 0; cap && n < 16; n++) {
                u16 hdr = pci_rd16(A, cap);
                if ((hdr & 0xFF) == 0x10) {
                    pci_wr16(A, cap + 0x10, reg);
                    break;
                }
                cap = (u8)(hdr >> 8);
            }
        }

        if (A->ChipId == CHIP_ID_YUKON_PRM && A->ChipRev == CHIP_REV_YU_PRM_A0) {
            reg = rd16(A, GPHY_CTRL);
            wr16(A, GPHY_CTRL, reg | GPC_INTPOL);
            reg = rd16(A, Y2_CFG_SPC + PCI_LDO_CTRL);
            wr16(A, Y2_CFG_SPC + PCI_LDO_CTRL, reg | PHY_M_UNDOC1);
        }

        wr8(A, B2_TST_CTRL1, TST_CFG_WRITE_OFF);
        wr32(A, Y2_PEX_PHY_DATA, PEX_DB_ACCESS | (0x08UL << 16));
    }

    wr32(A, B2_I2C_IRQ, 1);
    wr8(A, B2_TI_CTRL, TIM_STOP);
    wr8(A, B2_TI_CTRL, TIM_CLR_IRQ);
    wr32(A, B28_DPT_CTRL, DPT_STOP);
    wr8(A, GMAC_TI_ST_CTRL, GMT_ST_STOP);
    wr8(A, GMAC_TI_ST_CTRL, GMT_ST_CLR_IRQ);

    wr8(A, SK_REG(0, TXA_CTRL), TXA_ENA_ARB);

    wr8(A, RAM_BUFFER(0, B3_RI_CTRL), RI_RST_CLR);
    wr8(A, RAM_BUFFER(0, B3_RI_WTO_R1), SK_RI_TO_53);
    wr8(A, RAM_BUFFER(0, B3_RI_WTO_XA1), SK_RI_TO_53);
    wr8(A, RAM_BUFFER(0, B3_RI_WTO_XS1), SK_RI_TO_53);
    wr8(A, RAM_BUFFER(0, B3_RI_RTO_R1), SK_RI_TO_53);
    wr8(A, RAM_BUFFER(0, B3_RI_RTO_XA1), SK_RI_TO_53);
    wr8(A, RAM_BUFFER(0, B3_RI_RTO_XS1), SK_RI_TO_53);
    wr8(A, RAM_BUFFER(0, B3_RI_WTO_R2), SK_RI_TO_53);
    wr8(A, RAM_BUFFER(0, B3_RI_WTO_XA2), SK_RI_TO_53);
    wr8(A, RAM_BUFFER(0, B3_RI_WTO_XS2), SK_RI_TO_53);
    wr8(A, RAM_BUFFER(0, B3_RI_RTO_R2), SK_RI_TO_53);
    wr8(A, RAM_BUFFER(0, B3_RI_RTO_XA2), SK_RI_TO_53);
    wr8(A, RAM_BUFFER(0, B3_RI_RTO_XS2), SK_RI_TO_53);

    wr32(A, B0_HWE_IMSK, hwe_mask);

    sky2_gmac_reset(A);

    NdisZeroMemory(A->StLe, ST_SIZE * sizeof(struct sky2_status_le));
    A->StIdx = 0;
    wr32(A, STAT_CTRL, SC_STAT_RST_SET);
    wr32(A, STAT_CTRL, SC_STAT_RST_CLR);
    wr32(A, STAT_LIST_ADDR_LO, A->StPa);
    wr32(A, STAT_LIST_ADDR_HI, 0);
    wr16(A, STAT_LAST_IDX, ST_SIZE - 1);
    wr16(A, STAT_TX_IDX_TH, 10);
    wr8(A, STAT_FIFO_WM, 16);
    wr8(A, STAT_FIFO_ISR_WM, 16);
    wr32(A, STAT_TX_TIMER_INI, sky2_us2clk(1000));
    wr32(A, STAT_ISR_TIMER_INI, sky2_us2clk(20));
    wr32(A, STAT_LEV_TIMER_INI, sky2_us2clk(100));

    wr32(A, STAT_CTRL, SC_STAT_OP_ON);
    wr8(A, STAT_TX_TIMER_CTRL, TIM_START);
    wr8(A, STAT_LEV_TIMER_CTRL, TIM_START);
    wr8(A, STAT_ISR_TIMER_CTRL, TIM_START);
}

/* ------------------------------------------------------------------------ */
/* PHY / MAC setup (sky2_phy_init, sky2_phy_power_up, sky2_mac_init)        */

static const u16 copper_fc_adv[] = {
    [FC_NONE] = 0,
    [FC_TX]   = PHY_M_AN_ASP,
    [FC_RX]   = PHY_M_AN_PC,
    [FC_BOTH] = PHY_M_AN_PC | PHY_M_AN_ASP,
};

static void sky2_phy_init(PADAPTER A)
{
    u16 ctrl, ct1000, adv, reg;

    // auto speed, copper, gigabit; SKY2_HW_NEWER_PHY not set on Optima
    {
        u16 ectrl = gm_phy_read(A, PHY_MARV_EXT_CTRL);
        ectrl &= ~(PHY_M_EC_M_DSC_MSK | PHY_M_EC_S_DSC_MSK | PHY_M_EC_MAC_S_MSK);
        ectrl |= PHY_M_EC_MAC_S(MAC_TX_CLK_25_MHZ);
        ectrl |= PHY_M_EC_M_DSC(0) | PHY_M_EC_S_DSC(1);
        gm_phy_write(A, PHY_MARV_EXT_CTRL, ectrl);
    }

    ctrl = gm_phy_read(A, PHY_MARV_PHY_CTRL);
    ctrl &= ~PHY_M_PC_EN_DET_MSK;                       // disable energy detect
    ctrl |= PHY_M_PC_MDI_XMODE(PHY_M_PC_ENA_AUTO);      // automatic crossover
    gm_phy_write(A, PHY_MARV_PHY_CTRL, ctrl);

    ctrl   = PHY_CT_RESET | PHY_CT_ANE | PHY_CT_RE_CFG;
    ct1000 = PHY_M_1000C_AFD | PHY_M_1000C_AHD;
    adv    = PHY_AN_CSMA | PHY_M_AN_100_FD | PHY_M_AN_100_HD | PHY_M_AN_10_FD | PHY_M_AN_10_HD;
    adv   |= copper_fc_adv[A->FlowMode];                // SKY2_FLAG_AUTO_PAUSE
    reg    = 0;

    gma_wr16(A, GM_GP_CTRL, reg);
    gm_phy_write(A, PHY_MARV_1000T_CTRL, ct1000);
    gm_phy_write(A, PHY_MARV_AUNE_ADV, adv);
    gm_phy_write(A, PHY_MARV_CTRL, ctrl);

    if (A->ChipId == CHIP_ID_YUKON_OPT && A->ChipRev == 0) {
        gm_phy_write(A, PHY_MARV_EXT_ADR, 0x00ff);
        gm_phy_write(A, 24, 0x2800);
        gm_phy_write(A, 23, 0x2001);
        gm_phy_write(A, PHY_MARV_EXT_ADR, 0);
    } else if (A->ChipId == CHIP_ID_YUKON_PRM && (rd8(A, B2_MAC_CFG) & 0xf) == 0x7) {
        static const struct { u16 reg, val; } eee_afe[] = {
            { 0x156, 0x58ce }, { 0x153, 0x99eb }, { 0x141, 0x8064 },
            { 0x000, 0x0000 }, { 0x151, 0x8433 }, { 0x14b, 0x8c44 },
            { 0x14c, 0x0f90 }, { 0x14f, 0x39aa }, { 0x14d, 0xba33 },
            { 0x144, 0x0048 }, { 0x152, 0x2010 }, { 0x140, 0x4444 },
            { 0x154, 0x2f3b }, { 0x158, 0xb203 }, { 0x157, 0x2029 },
        };

        // OptimaEEE Rev.Z0 workaround (vendor values via sky2)
        gm_phy_write(A, PHY_MARV_EXT_ADR, 0x00fb);
        gm_phy_write(A,  1, 0x4099);
        gm_phy_write(A,  3, 0x1120);
        gm_phy_write(A, 11, 0x113c);
        gm_phy_write(A, 14, 0x8100);
        gm_phy_write(A, 15, 0x112a);
        gm_phy_write(A, 17, 0x1008);
        gm_phy_write(A, PHY_MARV_EXT_ADR, 0x00fc);
        gm_phy_write(A,  1, 0x20b0);
        gm_phy_write(A, PHY_MARV_EXT_ADR, 0x00ff);
        for (unsigned i = 0; i < ARRAYSIZE(eee_afe); i++) {
            gm_phy_write(A, 17, eee_afe[i].val);
            gm_phy_write(A, 16, eee_afe[i].reg | 1u << 13);
        }
        gm_phy_write(A, PHY_MARV_EXT_ADR, 0);

        reg = gm_phy_read(A, PHY_MARV_EXT_CTRL);
        gm_phy_write(A, PHY_MARV_EXT_CTRL, reg | PHY_M_10B_TE_ENABLE);
    }

    // phy interrupt on auto-negotiation complete
    gm_phy_write(A, PHY_MARV_INT_MASK, PHY_M_IS_AN_COMPL);
}

static void sky2_phy_power_up(PADAPTER A)
{
    u32 reg1;

    wr8(A, B2_TST_CTRL1, TST_CFG_WRITE_ON);
    reg1 = pci_rd32(A, PCI_DEV_REG1);
    reg1 &= ~PCI_Y2_PHY1_POWD;
    pci_wr32(A, PCI_DEV_REG1, reg1);
    wr8(A, B2_TST_CTRL1, TST_CFG_WRITE_OFF);
    pci_rd32(A, PCI_DEV_REG1);

    if (A->Flags & SKY2_HW_ADV_POWER_CTL)
        wr8(A, SK_REG(0, GPHY_CTRL), GPC_RST_CLR);
}

static void sky2_mac_init(PADAPTER A)
{
    u16 reg;
    u32 rx_reg;

    wr8(A, SK_REG(0, GPHY_CTRL), GPC_RST_SET);
    wr8(A, SK_REG(0, GPHY_CTRL), GPC_RST_CLR);
    wr8(A, SK_REG(0, GMAC_CTRL), GMC_RST_CLR);

    rd16(A, SK_REG(0, GMAC_IRQ_SRC));
    wr8(A, SK_REG(0, GMAC_IRQ_MSK), GMAC_DEF_MSK);

    sky2_phy_power_up(A);
    sky2_phy_init(A);

    // MIB clear
    reg = gma_rd16(A, GM_PHY_ADDR);
    gma_wr16(A, GM_PHY_ADDR, reg | GM_PAR_MIB_CLR);
    for (unsigned i = GM_MIB_CNT_BASE; i <= GM_MIB_CNT_END; i += 4)
        gma_rd16(A, i);
    gma_wr16(A, GM_PHY_ADDR, reg);

    gma_wr16(A, GM_TX_CTRL, TX_COL_THR(TX_COL_DEF));
    gma_wr16(A, GM_RX_CTRL, GM_RXCR_UCF_ENA | GM_RXCR_CRC_DIS | GM_RXCR_MCF_ENA);
    gma_wr16(A, GM_TX_FLOW_CTRL, 0xffff);
    gma_wr16(A, GM_TX_PARAM,
             TX_JAM_LEN_VAL(TX_JAM_LEN_DEF) | TX_JAM_IPG_VAL(TX_JAM_IPG_DEF) |
             TX_IPG_JAM_DATA(TX_IPG_JAM_DEF) | TX_BACK_OFF_LIM(TX_BOF_LIM_DEF));

    reg = DATA_BLIND_VAL(DATA_BLIND_DEF) | GM_SMOD_VLAN_ENA | IPG_DATA_VAL(IPG_DATA_DEF_1000);
    gma_wr16(A, GM_SERIAL_MODE, reg);

    gma_set_addr(A, GM_SRC_ADDR_2L, A->CurrAddr);
    gma_set_addr(A, GM_SRC_ADDR_1L, A->CurrAddr);

    gma_wr16(A, GM_TX_IRQ_MSK, 0);
    gma_wr16(A, GM_RX_IRQ_MSK, 0);
    gma_wr16(A, GM_TR_IRQ_MSK, 0);

    // Rx MAC FIFO
    wr8(A, SK_REG(0, RX_GMF_CTRL_T), GMF_RST_CLR);
    rx_reg = GMF_OPER_ON | GMF_RX_F_FL_ON;
    wr32(A, SK_REG(0, RX_GMF_CTRL_T), rx_reg);
    wr16(A, SK_REG(0, RX_GMF_FL_MSK), GMR_FS_ANY_ERR);
    wr16(A, SK_REG(0, RX_GMF_FL_THR), RX_GMF_FL_THR_DEF + 1);

    // Tx MAC FIFO
    wr8(A, SK_REG(0, TX_GMF_CTRL_T), GMF_RST_CLR);
    wr16(A, SK_REG(0, TX_GMF_CTRL_T), GMF_OPER_ON);

    if (!(A->Flags & SKY2_HW_RAM_BUFFER)) {
        wr16(A, SK_REG(0, RX_GMF_UP_THR), 1024 / 8);
        wr16(A, SK_REG(0, RX_GMF_LP_THR), 768 / 8);
        wr32(A, SK_REG(0, TX_GMF_CTRL_T), TX_STFW_ENA);   // chip_id >= FE_P
    }
}

static void sky2_ramset(PADAPTER A, u16 q, u32 start, u32 space)
{
    u32 end;

    start *= 1024 / 8;
    space *= 1024 / 8;
    end = start + space - 1;

    wr8(A, RB_ADDR(q, RB_CTRL), RB_RST_CLR);
    wr32(A, RB_ADDR(q, RB_START), start);
    wr32(A, RB_ADDR(q, RB_END), end);
    wr32(A, RB_ADDR(q, RB_WP), start);
    wr32(A, RB_ADDR(q, RB_RP), start);

    if (q == Q_R1 || q == Q_R2) {
        u32 tp = space - space / 4;
        wr32(A, RB_ADDR(q, RB_RX_UTHP), tp);
        wr32(A, RB_ADDR(q, RB_RX_LTHP), space / 2);
        tp = space - 8192 / 8;
        wr32(A, RB_ADDR(q, RB_RX_UTPP), tp);
        wr32(A, RB_ADDR(q, RB_RX_LTPP), space / 4);
    } else {
        wr8(A, RB_ADDR(q, RB_CTRL), RB_ENA_STFWD);
    }

    wr8(A, RB_ADDR(q, RB_CTRL), RB_ENA_OP_MD);
    rd8(A, RB_ADDR(q, RB_CTRL));
}

static void sky2_qset(PADAPTER A, u16 q)
{
    wr32(A, Q_ADDR(q, Q_CSR), BMU_CLR_RESET);
    wr32(A, Q_ADDR(q, Q_CSR), BMU_OPER_INIT);
    wr32(A, Q_ADDR(q, Q_CSR), BMU_FIFO_OP_ON);
    wr32(A, Q_ADDR(q, Q_WM), BMU_WM_DEFAULT);
}

static void sky2_prefetch_init(PADAPTER A, u32 q, u32 addr, u32 last)
{
    wr32(A, Y2_QADDR(q, PREF_UNIT_CTRL), PREF_UNIT_RST_SET);
    wr32(A, Y2_QADDR(q, PREF_UNIT_CTRL), PREF_UNIT_RST_CLR);
    wr32(A, Y2_QADDR(q, PREF_UNIT_ADDR_HI), 0);
    wr32(A, Y2_QADDR(q, PREF_UNIT_ADDR_LO), addr);
    wr16(A, Y2_QADDR(q, PREF_UNIT_LAST_IDX), (u16)last);
    wr32(A, Y2_QADDR(q, PREF_UNIT_CTRL), PREF_UNIT_OP_ON);
    rd32(A, Y2_QADDR(q, PREF_UNIT_CTRL));
}

static __forceinline void sky2_put_idx(PADAPTER A, unsigned q, u16 idx)
{
    KeMemoryBarrier();
    wr16(A, Y2_QADDR(q, PREF_UNIT_PUT_IDX), idx);
}

/* ------------------------------------------------------------------------ */
/* Rings                                                                    */

static void PoolPush(PADAPTER A, u16 idx);
static BOOLEAN RxRefill(PADAPTER A);

static void rx_add(PADAPTER A, u32 pa)
{
    struct sky2_rx_le *le;

    // the upper 32 address bits are always 0 (DMA below 2 GiB): the chip
    // keeps the ADDR64 given once at the start (sky2_rx_start)
    le = A->RxLe + A->RxPut;
    A->RxPut = RING_NEXT(A->RxPut, RX_LE_SIZE);
    le->ctrl = 0;
    le->addr = pa;
    le->length = RX_DATA_SIZE;
    le->opcode = OP_PACKET | HW_OWNER;
}

static void tx_init(PADAPTER A)
{
    struct sky2_tx_le *le;

    A->TxProd = A->TxCons = 0;
    A->TxLastMss = 0;
    A->TxTcpSum = 0;
    le = A->TxLe + A->TxProd;
    A->TxProd = RING_NEXT(A->TxProd, TX_RING_SIZE);
    le->ctrl = 0;
    le->addr = 0;
    le->opcode = OP_ADDR64 | HW_OWNER;
}

static void sky2_rx_start(PADAPTER A)
{
    unsigned rxq = Q_R1;
    unsigned thresh;

    A->RxPut = A->RxNext = 0;
    sky2_qset(A, rxq);
    wr32(A, Q_ADDR(rxq, Q_WM), BMU_WM_PEX);
    sky2_prefetch_init(A, rxq, A->RxLePa, RX_LE_SIZE - 1);

    // rx_set_rss without NETIF_F_RXHASH (NEW_LE: no TCPSTART element)
    wr32(A, SK_REG(0, RSS_CFG), HASH_ALL);
    wr32(A, Q_ADDR(rxq, Q_CSR), BMU_DIS_RX_RSS_HASH);

    {
        struct sky2_rx_le *le = A->RxLe + A->RxPut;
        A->RxPut = RING_NEXT(A->RxPut, RX_LE_SIZE);
        le->ctrl = 0;
        le->addr = 0;
        le->opcode = OP_ADDR64 | HW_OWNER;
    }
    if (A->OptRxLoan) {
        // whatever the ring held before goes back to the pool; buffers the stack holds come back by themselves
        while (A->PostedCount) {
            PoolPush(A, A->Posted[A->PostedHead]);
            A->PostedHead = (A->PostedHead + 1) % RX_PENDING;
            A->PostedCount--;
        }
        A->PostedHead = 0;
        RxRefill(A);
    } else {
        for (unsigned i = 0; i < RX_PENDING; i++)
            rx_add(A, A->RxBufPa + i * BUF_SIZE);
    }

    thresh = (RX_DATA_SIZE - 8) / sizeof(u32);
    wr16(A, SK_REG(0, RX_GMF_TR_THR), (u16)thresh);
    wr32(A, SK_REG(0, RX_GMF_CTRL_T), RX_TRUNC_ON);

    sky2_put_idx(A, rxq, A->RxPut);

    // chip_id >= SUPR
    wr16(A, SK_REG(0, RX_GMF_FL_CTRL), RX_IPV6_SA_MOB_ENA | RX_IPV6_DA_MOB_ENA);
    wr32(A, Q_ADDR(Q_XA1, Q_TEST), TBMU_TEST_HOME_ADD_FIX_EN | TBMU_TEST_ROUTING_ADD_FIX_EN);
}

static void sky2_hw_up(PADAPTER A)
{
    u32 ramsize;

    tx_init(A);
    sky2_mac_init(A);

    ramsize = rd8(A, B2_E_0) * 4;
    if (ramsize > 0) {
        u32 rxspace = ramsize < 16 ? ramsize / 2 : 8 + (2 * (ramsize - 16)) / 3;
        sky2_ramset(A, Q_R1, 0, rxspace);
        sky2_ramset(A, Q_XA1, rxspace, ramsize - rxspace);
        wr8(A, RB_ADDR(Q_XS1, RB_CTRL), RB_RST_SET);
    }

    sky2_qset(A, Q_XA1);
    sky2_prefetch_init(A, Q_XA1, A->TxLePa, TX_RING_SIZE - 1);

    // no VLAN offload
    wr32(A, SK_REG(0, RX_GMF_CTRL_T), RX_VLAN_STRIP_OFF);
    wr32(A, SK_REG(0, TX_GMF_CTRL_T), TX_VLAN_TAG_OFF);

    sky2_rx_start(A);
}

/* ------------------------------------------------------------------------ */
/* Link                                                                     */

static void IndicateLink(PADAPTER A)
{
    NDIS_STATUS_INDICATION  ind;
    NDIS_LINK_STATE         ls;

    NdisZeroMemory(&ls, sizeof(ls));
    ls.Header.Revision = NDIS_LINK_STATE_REVISION_1;
    ls.Header.Type     = NDIS_OBJECT_TYPE_DEFAULT;
    ls.Header.Size     = NDIS_SIZEOF_LINK_STATE_REVISION_1;
    if (A->LinkUp) {
        ls.MediaConnectState = MediaConnectStateConnected;
        ls.MediaDuplexState  = A->FullDuplex ? MediaDuplexStateFull : MediaDuplexStateHalf;
        ls.XmitLinkSpeed = ls.RcvLinkSpeed = (ULONG64)A->Speed * 1000000;
        ls.PauseFunctions = (A->FlowStatus == FC_BOTH) ? NdisPauseFunctionsSendAndReceive :
                            (A->FlowStatus == FC_TX)   ? NdisPauseFunctionsSendOnly :
                            (A->FlowStatus == FC_RX)   ? NdisPauseFunctionsReceiveOnly :
                                                         NdisPauseFunctionsUnsupported;
    } else {
        ls.MediaConnectState = MediaConnectStateDisconnected;
        ls.MediaDuplexState  = MediaDuplexStateUnknown;
        ls.XmitLinkSpeed = ls.RcvLinkSpeed = NDIS_LINK_SPEED_UNKNOWN;
    }

    NdisZeroMemory(&ind, sizeof(ind));
    ind.Header.Type     = NDIS_OBJECT_TYPE_STATUS_INDICATION;
    ind.Header.Revision = NDIS_STATUS_INDICATION_REVISION_1;
    ind.Header.Size     = NDIS_SIZEOF_STATUS_INDICATION_REVISION_1;
    ind.SourceHandle    = A->AdapterHandle;
    ind.StatusCode      = NDIS_STATUS_LINK_STATE;
    ind.StatusBuffer    = &ls;
    ind.StatusBufferSize = sizeof(ls);
    NdisMIndicateStatusEx(A->AdapterHandle, &ind);
}

static ULONG sky2_phy_speed(u16 aux)
{
    switch (aux & PHY_M_PS_SPEED_MSK) {
    case PHY_M_PS_SPEED_1000: return 1000;
    case PHY_M_PS_SPEED_100:  return 100;
    default:                  return 10;
    }
}

static void sky2_set_ipg(PADAPTER A)
{
    u16 reg = gma_rd16(A, GM_SERIAL_MODE);
    reg &= ~GM_SMOD_IPG_MSK;
    reg |= (A->Speed > 100) ? IPG_DATA_VAL(IPG_DATA_DEF_1000) : IPG_DATA_VAL(IPG_DATA_DEF_10_100);
    gma_wr16(A, GM_SERIAL_MODE, reg);
}

static void sky2_enable_rx_tx(PADAPTER A)
{
    u16 reg = gma_rd16(A, GM_GP_CTRL);
    reg |= GM_GPCR_RX_ENA | GM_GPCR_TX_ENA;
    gma_wr16(A, GM_GP_CTRL, reg);
}

static void sky2_link_up(PADAPTER A)
{
    sky2_set_ipg(A);
    sky2_enable_rx_tx(A);
    gm_phy_write(A, PHY_MARV_INT_MASK, PHY_M_DEF_MSK);
    wr8(A, SK_REG(0, LNK_LED_REG), LINKLED_ON | LINKLED_BLINK_OFF | LINKLED_LINKSYNC_OFF);

    if (!A->LinkUp) {
        A->LinkUp = TRUE;
        LOG("link up %u Mbps %s duplex, flow %u", A->Speed, A->FullDuplex ? "full" : "half", A->FlowStatus);
        IndicateLink(A);
    }
}

static void sky2_link_down(PADAPTER A)
{
    u16 reg;

    gm_phy_write(A, PHY_MARV_INT_MASK, 0);
    reg = gma_rd16(A, GM_GP_CTRL);
    reg &= ~(GM_GPCR_RX_ENA | GM_GPCR_TX_ENA);
    gma_wr16(A, GM_GP_CTRL, reg);
    wr8(A, SK_REG(0, LNK_LED_REG), LINKLED_OFF);

    if (A->LinkUp) {
        PNET_BUFFER_LIST l;

        A->LinkUp = FALSE;
        LOG("link down");
        IndicateLink(A);

        NdisDprAcquireSpinLock(&A->TxLock);    // queued frames will not go out now
        l = TxFlush(A, NDIS_STATUS_MEDIA_DISCONNECTED);
        NdisDprReleaseSpinLock(&A->TxLock);
        if (l)
            NdisMSendNetBufferListsComplete(A->AdapterHandle, l, NDIS_SEND_COMPLETE_FLAGS_DISPATCH_LEVEL);
    }

    sky2_phy_init(A);
}

static int sky2_autoneg_done(PADAPTER A, u16 aux)
{
    u16 advert = gm_phy_read(A, PHY_MARV_AUNE_ADV);
    u16 lpa    = gm_phy_read(A, PHY_MARV_AUNE_LP);

    if (lpa & PHY_M_AN_RF) {
        LOG("remote fault");
        return -1;
    }
    if (!(aux & PHY_M_PS_SPDUP_RES)) {
        LOG("speed/duplex mismatch");
        return -1;
    }

    A->Speed = sky2_phy_speed(aux);
    A->FullDuplex = (aux & PHY_M_PS_FULL_DUP) != 0;

    A->FlowStatus = FC_NONE;
    if (advert & ADVERTISE_PAUSE_CAP) {
        if (lpa & LPA_PAUSE_CAP)
            A->FlowStatus = FC_BOTH;
        else if (advert & ADVERTISE_PAUSE_ASYM)
            A->FlowStatus = FC_RX;
    } else if (advert & ADVERTISE_PAUSE_ASYM) {
        if ((lpa & LPA_PAUSE_CAP) && (lpa & LPA_PAUSE_ASYM))
            A->FlowStatus = FC_TX;
    }
    if (!A->FullDuplex && A->Speed < 1000)
        A->FlowStatus = FC_NONE;

    wr8(A, SK_REG(0, GMAC_CTRL), (A->FlowStatus & FC_TX) ? GMC_PAUSE_ON : GMC_PAUSE_OFF);
    return 0;
}

static void sky2_phy_intr(PADAPTER A)
{
    u16 istatus = gm_phy_read(A, PHY_MARV_INT_STAT);
    u16 phystat = gm_phy_read(A, PHY_MARV_PHY_STAT);

    DLOG("phy irq istat 0x%x stat 0x%x", istatus, phystat);

    if (istatus & PHY_M_IS_AN_COMPL) {
        if (sky2_autoneg_done(A, phystat) == 0 && !A->LinkUp)
            sky2_link_up(A);
        return;
    }
    if (istatus & PHY_M_IS_LSP_CHANGE)
        A->Speed = sky2_phy_speed(phystat);
    if (istatus & PHY_M_IS_DUP_CHANGE)
        A->FullDuplex = (phystat & PHY_M_PS_FULL_DUP) != 0;
    if (istatus & PHY_M_IS_LST_CHANGE) {
        if (phystat & PHY_M_PS_LINK_UP)
            sky2_link_up(A);
        else
            sky2_link_down(A);
    }
}

static void sky2_qlink_intr(PADAPTER A)
{
    u32 imask;
    u16 phy;

    imask = rd32(A, B0_IMSK);
    imask &= ~Y2_IS_PHY_QLNK;
    wr32(A, B0_IMSK, imask);

    phy = pci_rd16(A, PSM_CONFIG_REG4);
    wr8(A, B2_TST_CTRL1, TST_CFG_WRITE_ON);
    pci_wr16(A, PSM_CONFIG_REG4, phy | 1);
    wr8(A, B2_TST_CTRL1, TST_CFG_WRITE_OFF);

    // quick link does not report speed/duplex: take them from the PHY
    {
        u16 phystat = gm_phy_read(A, PHY_MARV_PHY_STAT);
        if (phystat & PHY_M_PS_SPDUP_RES)
            sky2_autoneg_done(A, phystat);
    }
    sky2_link_up(A);
}

/* ------------------------------------------------------------------------ */
/* Receive / transmit completion                                            */

// ---- the receive pool of the loan mode --------------------------------------------------------------------------

static void PoolPush(PADAPTER A, u16 idx)             // DISPATCH_LEVEL
{
    KeAcquireSpinLockAtDpcLevel(&A->PoolLock);
    A->PoolFree[A->PoolFreeCount++] = idx;
    KeReleaseSpinLockFromDpcLevel(&A->PoolLock);
}

static int PoolPop(PADAPTER A)                        // DISPATCH_LEVEL; -1: none
{
    int idx = -1;
    KeAcquireSpinLockAtDpcLevel(&A->PoolLock);
    if (A->PoolFreeCount)
        idx = A->PoolFree[--A->PoolFreeCount];
    KeReleaseSpinLockFromDpcLevel(&A->PoolLock);
    return idx;
}

/* Fill the ring up to RX_PENDING buffers from the pool. PollLock held. TRUE: the put index moved. */
static BOOLEAN RxRefill(PADAPTER A)
{
    BOOLEAN any = FALSE;

    while (A->PostedCount < RX_PENDING) {
        int idx = PoolPop(A);
        if (idx < 0) {
            A->RxStarved++;                             // the stack holds them all: the ring runs shorter
            break;
        }
        rx_add(A, A->PoolPa + (u32)idx * BUF_SIZE);
        A->Posted[(A->PostedHead + A->PostedCount) % RX_PENDING] = (u16)idx;
        A->PostedCount++;
        any = TRUE;
    }
    return any;
}

// What goes up in one call: all of it loaned, or all of it to be copied by the stack (RESOURCES).
typedef struct {
    PNET_BUFFER_LIST Head, Tail;
    ULONG            Count;
    BOOLEAN          Resources;
    u16              Idx[RX_BATCH];                     // loan mode: the pool buffers of the batch
} RXBATCH;

static void RxFlush(PADAPTER A, RXBATCH *B)
{
    ULONG n = B->Count;

    if (n == 0)
        return;
    if (A->OptRxLoan && !B->Resources)
        InterlockedExchangeAdd(&A->RxLoaned, (LONG)n);
    NdisMIndicateReceiveNetBufferLists(A->AdapterHandle, B->Head, NDIS_DEFAULT_PORT_NUMBER, n,
                                       NDIS_RECEIVE_FLAGS_DISPATCH_LEVEL |
                                       (B->Resources ? NDIS_RECEIVE_FLAGS_RESOURCES : 0));
    // RESOURCES: the buffers are ours again as soon as the call is back
    if (A->OptRxLoan && B->Resources)
        for (ULONG k = 0; k < n; k++)
            PoolPush(A, B->Idx[k]);
    B->Head = B->Tail = NULL;
    B->Count = 0;
}

static BOOLEAN RxAccept(PADAPTER A, const UCHAR *Frame)
{
    ULONG f = A->PacketFilter;

    if (f & NDIS_PACKET_TYPE_PROMISCUOUS)
        return TRUE;
    if (Frame[0] & 1) {
        if (Frame[0] == 0xFF && Frame[1] == 0xFF && Frame[2] == 0xFF &&
            Frame[3] == 0xFF && Frame[4] == 0xFF && Frame[5] == 0xFF)
            return (f & NDIS_PACKET_TYPE_BROADCAST) != 0;
        if (f & NDIS_PACKET_TYPE_ALL_MULTICAST)
            return TRUE;
        if (f & NDIS_PACKET_TYPE_MULTICAST) {
            for (ULONG i = 0; i < A->McCount; i++)
                if (NdisEqualMemory(A->McList[i], Frame, ETH_ALEN))
                    return TRUE;
        }
        return FALSE;
    }
    return (f & NDIS_PACKET_TYPE_DIRECTED) != 0;
}


static void TxComplete(PADAPTER A, u16 done)
{
    PNET_BUFFER_LIST l;

    NdisDprAcquireSpinLock(&A->TxLock);
    if (done < TX_RING_SIZE)
        A->TxCons = done;
    l = TxDrain(A);                             // room again: queued frames go out
    NdisDprReleaseSpinLock(&A->TxLock);
    if (l)
        NdisMSendNetBufferListsComplete(A->AdapterHandle, l, NDIS_SEND_COMPLETE_FLAGS_DISPATCH_LEVEL);
}

/* Process the status ring (sky2_status_intr). Without RxLoan a packet is copied out of the DMA buffer
   and the buffer goes back to the chip right away; with it the buffer itself goes up and another one of
   the pool takes its place. */
static void sky2_status_intr(PADAPTER A)
{
    RXBATCH          b;
    BOOLEAN          rxDone = FALSE;
    u16              idx;
    BOOLEAN          stall = FALSE;
    ULONG            spins = 0;

    b.Head = b.Tail = NULL;
    b.Count = 0;
    b.Resources = TRUE;
    if (A->OptRxLoan && A->PostedCount < RX_PENDING && RxRefill(A))
        rxDone = TRUE;                                  // buffers came back since the ring ran short

    while (!stall && (idx = rd16(A, STAT_PUT_IDX)) != A->StIdx) {
        KeMemoryBarrier();
        do {
            struct sky2_status_le *le = A->StLe + A->StIdx;
            u8  opcode = le->opcode;
            u8  css;
            u16 length;
            u32 status;

            if (!(opcode & HW_OWNER)) {
                stall = TRUE;                           // element not written yet
                break;
            }

            A->StIdx = RING_NEXT(A->StIdx, ST_SIZE);
            length = le->length;
            status = le->status;
            css = le->css;
            le->opcode = 0;

            switch (opcode & ~HW_OWNER) {
            case OP_RXSTAT: {
                u16    slot;
                u16    hwlen = (u16)((status & GMR_FS_LEN) >> 16);
                PUCHAR buf;
                BOOLEAN up = FALSE;

                if (A->OptRxLoan) {
                    if (A->PostedCount == 0) {
                        static ULONG said;
                        if (said++ < 4) LOG("rx status without a posted buffer (status 0x%x)", status);
                        break;
                    }
                    slot = A->Posted[A->PostedHead];
                    A->PostedHead = (A->PostedHead + 1) % RX_PENDING;
                    A->PostedCount--;
                    buf = A->PoolVa + (SIZE_T)slot * BUF_SIZE;
                } else {
                    slot = A->RxNext;
                    buf = A->RxBuf + slot * BUF_SIZE;
                    A->RxNext = (A->RxNext + 1) % RX_PENDING;
                }
                rxDone = TRUE;

                if ((status & GMR_FS_ANY_ERR) || length != hwlen) {
                    A->RxErr++;
                } else if ((status & GMR_FS_RX_OK) && length >= ETH_HLEN && length <= BUF_SIZE &&
                           !A->Paused && RxAccept(A, buf)) {
                    PNET_BUFFER_LIST nbl;
                    PNET_BUFFER      nb;
                    PMDL             mdl;
                    BOOLEAN          res = TRUE;

                    if (A->OptRxLoan) {
                        nbl = A->PoolNbl[slot];
                        mdl = A->PoolMdl[slot];
                        res = A->PoolFreeCount < RX_POOL_LOW;   // little left: the stack copies, we keep it
                    } else {
                        PUCHAR dst;

                        nbl = A->RxNbl[slot];
                        mdl = A->RxMdl[slot];
                        dst = MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority | MdlMappingNoExecute);
                        // the indication must not refer to the DMA buffer: the chip gets it back
                        // below. Copy into this slot's own indication buffer.
                        NdisMoveMemory(dst, buf, length);
                    }
                    if (b.Count && (res != b.Resources || b.Count == RX_BATCH))
                        RxFlush(A, &b);
                    b.Resources = res;
                    nb = NET_BUFFER_LIST_FIRST_NB(nbl);
                    NdisAdjustMdlLength(mdl, length);
                    NET_BUFFER_DATA_LENGTH(nb) = length;
                    NET_BUFFER_DATA_OFFSET(nb) = 0;
                    NET_BUFFER_CURRENT_MDL(nb) = mdl;
                    NET_BUFFER_CURRENT_MDL_OFFSET(nb) = 0;
                    NET_BUFFER_LIST_NEXT_NBL(nbl) = NULL;
                    NET_BUFFER_LIST_STATUS(nbl) = NDIS_STATUS_SUCCESS;
                    {
                        // NEW_LE chips say in the status element what they checked (sky2: CSS_TCPUDPCSOK)
                        NDIS_TCP_IP_CHECKSUM_NET_BUFFER_LIST_INFO ci;
                        ci.Value = NULL;
                        if (A->CsumRx && (css & (CSS_ISIPV4 | CSS_ISIPV6)) && (css & CSS_TCPUDPCSOK) &&
                            !(css & CSS_ISIPFRAG)) {
                            if (css & CSS_ISTCP) ci.Receive.TcpChecksumSucceeded = 1;
                            else if (css & CSS_ISUDP) ci.Receive.UdpChecksumSucceeded = 1;
                        }
                        NET_BUFFER_LIST_INFO(nbl, TcpIpChecksumNetBufferListInfo) = ci.Value;
                    }

                    if (b.Tail) NET_BUFFER_LIST_NEXT_NBL(b.Tail) = nbl; else b.Head = nbl;
                    b.Tail = nbl;
                    b.Idx[b.Count++] = slot;
                    up = TRUE;

                    A->RxOk++;
                    A->RxBytes += length;
                    if (buf[0] & 1) {
                        if (buf[0] == 0xFF && buf[1] == 0xFF) { A->RxBcast++; A->RxBcastB += length; }
                        else { A->RxMcast++; A->RxMcastB += length; }
                    } else {
                        A->RxUcast++; A->RxUcastB += length;
                    }
                } else if (!(status & GMR_FS_RX_OK)) {
                    A->RxDrop++;
                }

                if (A->OptRxLoan) {
                    if (!up)
                        PoolPush(A, slot);              // nothing went up: the buffer is free again
                    RxRefill(A);
                } else {
                    // legacy slots are reused as soon as the indication returns: never let the ring wrap
                    // onto a slot that is still in the pending batch
                    if (b.Count == RX_BATCH)
                        RxFlush(A, &b);
                    rx_add(A, A->RxBufPa + slot * BUF_SIZE);
                }
                break;
            }

            case OP_TXINDEXLE:
                TxComplete(A, (u16)(status & 0xfff));
                break;

            case OP_RXCHKS:
            case OP_RXCHKSVLAN:
            case OP_RXVLAN:
            case OP_RSS_HASH:
                break;

            default: {
                static ULONG unk;                   // DPC path: rate-limited
                if (unk < 8 || (unk % 10000) == 0)
                    LOG("unknown status opcode 0x%x (#%u)", opcode, unk);
                unk++;
            }
            }
        } while (A->StIdx != idx);

        if (stall) {
            // The chip moved its put index before the element was written. sky2 simply reads again (its
            // poll loop); so does this, for a bounded moment. What it must not do is acknowledge the
            // status interrupt with the element still to come: nothing would announce it again, and
            // receive stood still until the watchdog (seen: "pending work without an interrupt", 1 s each).
            RxFlush(A, &b);
            if (++spins <= 200) {
                stall = FALSE;
                KeStallExecutionProcessor(2);
                continue;
            }
            A->StStalls++;
            break;                                      // not acknowledged: the interrupt stands
        }

        wr32(A, STAT_CTRL, SC_STAT_CLR_IRQ);
        // a legacy indication slot can be reused as soon as the call returns, but not while it is in a
        // pending batch: indicate before the ring could wrap onto them
        RxFlush(A, &b);
    }

    RxFlush(A, &b);
    if (rxDone)
        sky2_put_idx(A, Q_R1, A->RxPut);
}

static void sky2_err_intr(PADAPTER A, u32 status)
{
    static ULONG n;
    BOOLEAN      log = (n++ < 10) || (n % 1000 == 0);

    if (log)
        LOG("error interrupt status 0x%x (#%u) hw source 0x%x mask 0x%x", status, n,
            rd32(A, B0_HWE_ISRC), rd32(A, B0_HWE_IMSK));

    if (status & Y2_IS_HW_ERR) {
        u32 hw = rd32(A, B0_HWE_ISRC) & rd32(A, B0_HWE_IMSK);

        if (hw & Y2_IS_TIST_OV)
            wr8(A, GMAC_TI_ST_CTRL, GMT_ST_CLR_IRQ);
        if (hw & (Y2_IS_MST_ERR | Y2_IS_IRQ_STAT)) {
            u16 pci_err;
            wr8(A, B2_TST_CTRL1, TST_CFG_WRITE_ON);
            pci_err = pci_rd16(A, PCI_STATUS);
            if (log)
                LOG("PCI hardware error 0x%x", pci_err);
            pci_wr16(A, PCI_STATUS, pci_err | PCI_STATUS_ERROR_BITS);
            wr8(A, B2_TST_CTRL1, TST_CFG_WRITE_OFF);
        }
        if (hw & Y2_IS_PCI_EXP) {
            u32 err;
            wr8(A, B2_TST_CTRL1, TST_CFG_WRITE_ON);
            err = rd32(A, Y2_CFG_AER + PCI_ERR_UNCOR_STATUS);
            wr32(A, Y2_CFG_AER + PCI_ERR_UNCOR_STATUS, 0xFFFFFFFF);
            if (log)
                LOG("PCI Express error 0x%x", err);
            rd32(A, Y2_CFG_AER + PCI_ERR_UNCOR_STATUS);
            wr8(A, B2_TST_CTRL1, TST_CFG_WRITE_OFF);
        }
        if (hw & Y2_IS_PAR_RD1) wr16(A, RAM_BUFFER(0, B3_RI_CTRL), RI_CLR_RD_PERR);
        if (hw & Y2_IS_PAR_WR1) wr16(A, RAM_BUFFER(0, B3_RI_CTRL), RI_CLR_WR_PERR);
        if (hw & Y2_IS_PAR_MAC1) wr8(A, SK_REG(0, TX_GMF_CTRL_T), GMF_CLI_TX_PE);
        if (hw & Y2_IS_PAR_RX1) wr32(A, Q_ADDR(Q_R1, Q_CSR), BMU_CLR_IRQ_PAR);
        if (hw & Y2_IS_TCP_TXA1) {
            // "TCP length mismatch" on the transmit queue: sky2 only acknowledges it. On the PS4 it fires for
            // ordinary traffic, with or without the offloads (2026-12-03, thousands a second), and frames go out
            // intact (speedtest up 948 Mbit/s). After 64 of them the source is masked: an interrupt per frame
            // for an error nobody acts on was ~5 % of the CPU in DPCs.
            static ULONG txa;
            wr32(A, Q_ADDR(Q_XA1, Q_CSR), BMU_CLR_IRQ_TCP);
            if (++txa == 64) {
                wr32(A, B0_HWE_IMSK, rd32(A, B0_HWE_IMSK) & ~Y2_IS_TCP_TXA1);
                LOG("TCP length mismatch on the transmit queue %u times: source masked", txa);
            }
        }
    }

    if (status & Y2_IS_IRQ_MAC1) {
        u8 st = rd8(A, SK_REG(0, GMAC_IRQ_SRC));
        if (log)
            LOG("  MAC irq src 0x%x (rx fifo overrun 0x%x, tx fifo underrun 0x%x)", st, GM_IS_RX_FF_OR, GM_IS_TX_FF_UR);
        if (st & GM_IS_RX_CO_OV) gma_rd16(A, GM_RX_IRQ_SRC);
        if (st & GM_IS_TX_CO_OV) gma_rd16(A, GM_TX_IRQ_SRC);
        if (st & GM_IS_RX_FF_OR) { A->RxOverrun++; wr8(A, SK_REG(0, RX_GMF_CTRL_T), GMF_CLI_RX_FO); }
        if (st & GM_IS_TX_FF_UR) { A->TxErr++; wr8(A, SK_REG(0, TX_GMF_CTRL_T), GMF_CLI_TX_FU); }
    }

    if (status & Y2_IS_CHK_RX1) {
        if (log)
            LOG("descriptor error rx get %u put %u",
            rd16(A, Y2_QADDR(Q_R1, PREF_UNIT_GET_IDX)), rd16(A, Y2_QADDR(Q_R1, PREF_UNIT_PUT_IDX)));
        wr32(A, Q_ADDR(Q_R1, Q_CSR), BMU_CLR_IRQ_CHK);
    }
    if (status & Y2_IS_CHK_TXA1) {
        if (log)
            LOG("descriptor error tx get %u put %u",
            rd16(A, Y2_QADDR(Q_XA1, PREF_UNIT_GET_IDX)), rd16(A, Y2_QADDR(Q_XA1, PREF_UNIT_PUT_IDX)));
        wr32(A, Q_ADDR(Q_XA1, Q_CSR), BMU_CLR_IRQ_CHK);
    }
}

/* sky2_poll: everything the interrupt asked for.  Runs from the interrupt
   DPC and, for a lost interrupt, from the watchdog timer. */
static void sky2_poll(PADAPTER A)
{
    u32 status;

    NdisDprAcquireSpinLock(&A->PollLock);

    status = rd32(A, B0_Y2_SP_EISR);
    if (status & Y2_IS_ERROR)
        sky2_err_intr(A, status);
    if (status & Y2_IS_IRQ_PHY1)
        sky2_phy_intr(A);
    if (status & Y2_IS_PHY_QLNK)
        sky2_qlink_intr(A);

    sky2_status_intr(A);

    rd32(A, B0_Y2_SP_LISR);                            // re-arm
    wr32(A, AEOLIA_SP_ICR, 1);                          // PS4 glue

    NdisDprReleaseSpinLock(&A->PollLock);
}

/* ------------------------------------------------------------------------ */
/* Interrupts                                                               */

static BOOLEAN Isr(PADAPTER A)
{
    u32 status;

    if (A->Halting)
        return FALSE;

    wr32(A, AEOLIA_SP_ICR, 2);                          // PS4 glue
    status = rd32(A, B0_Y2_SP_ISRC2);
    if (status == 0 || status == 0xFFFFFFFF) {
        wr32(A, B0_Y2_SP_ICR, 2);
        return FALSE;
    }

    A->Interrupts++;
    return TRUE;
}

static BOOLEAN MiniportIsr(NDIS_HANDLE Ctx, PBOOLEAN QueueDpc, PULONG TargetProcessors)
{
    PADAPTER A = Ctx;
    *TargetProcessors = 0;
    *QueueDpc = Isr(A);
    return *QueueDpc;
}

static VOID MiniportDpc(NDIS_HANDLE Ctx, PVOID MiniportDpcContext, PVOID Reserved1, PVOID Reserved2)
{
    UNREFERENCED_PARAMETER(MiniportDpcContext);
    UNREFERENCED_PARAMETER(Reserved1);
    UNREFERENCED_PARAMETER(Reserved2);
    sky2_poll((PADAPTER)Ctx);
}

static BOOLEAN MiniportMsgIsr(NDIS_HANDLE Ctx, ULONG MessageId, PBOOLEAN QueueDpc, PULONG TargetProcessors)
{
    PADAPTER A = Ctx;
    UNREFERENCED_PARAMETER(MessageId);
    *TargetProcessors = 0;
    *QueueDpc = Isr(A);
    return TRUE;                                        // MSI: never shared
}

static VOID MiniportMsgDpc(NDIS_HANDLE Ctx, ULONG MessageId, PVOID MiniportDpcContext, PVOID Reserved1, PVOID Reserved2)
{
    UNREFERENCED_PARAMETER(MessageId);
    UNREFERENCED_PARAMETER(MiniportDpcContext);
    UNREFERENCED_PARAMETER(Reserved1);
    UNREFERENCED_PARAMETER(Reserved2);
    sky2_poll((PADAPTER)Ctx);
}

static VOID MiniportEnableMsg(NDIS_HANDLE Ctx, ULONG MessageId) { UNREFERENCED_PARAMETER(Ctx); UNREFERENCED_PARAMETER(MessageId); }
static VOID MiniportDisableMsg(NDIS_HANDLE Ctx, ULONG MessageId) { UNREFERENCED_PARAMETER(Ctx); UNREFERENCED_PARAMETER(MessageId); }
static VOID MiniportEnableInt(NDIS_HANDLE Ctx) { UNREFERENCED_PARAMETER(Ctx); }
static VOID MiniportDisableInt(NDIS_HANDLE Ctx) { UNREFERENCED_PARAMETER(Ctx); }

/* Once a second: lost interrupts (sky2_watchdog), and the link while no
   interrupt has ever arrived - the glue routing is the part most likely to
   be wrong on a new setup, and a link that never comes up says nothing. */
static VOID WatchdogTimer(PVOID SystemSpecific1, PVOID Ctx, PVOID SystemSpecific2, PVOID SystemSpecific3)
{
    PADAPTER A = Ctx;
    LARGE_INTEGER due;

    UNREFERENCED_PARAMETER(SystemSpecific1);
    UNREFERENCED_PARAMETER(SystemSpecific2);
    UNREFERENCED_PARAMETER(SystemSpecific3);

    if (A->Halting)
        return;

    A->Ticks++;
    if (rd32(A, B0_ISRC) || rd16(A, STAT_PUT_IDX) != A->StIdx) {
        static ULONG lost;
        A->LostIrqs++;
        if (lost++ < 4)
            LOG("watchdog: pending work without an interrupt (isrc 0x%x, %u interrupts so far)",
                rd32(A, B0_ISRC), A->Interrupts);
        sky2_poll(A);
    }

    // the link, every second: a PHY interrupt that never comes (seen after
    // a link drop) must not leave the adapter down for good
    if (A->Ticks % 10 == 0) {
        u16 phystat;

        NdisDprAcquireSpinLock(&A->PollLock);
        phystat = gm_phy_read(A, PHY_MARV_PHY_STAT);
        if ((phystat & PHY_M_PS_LINK_UP) && (phystat & PHY_M_PS_SPDUP_RES) && !A->LinkUp) {
            LOG("watchdog: PHY has link (stat 0x%x) without an interrupt", phystat);
            if (sky2_autoneg_done(A, phystat) == 0)
                sky2_link_up(A);
        } else if (!(phystat & PHY_M_PS_LINK_UP) && A->LinkUp) {
            LOG("watchdog: PHY lost link (stat 0x%x) without an interrupt", phystat);
            sky2_link_down(A);
        }

        /* The periodic stat line is opt-in (build with -DPS4GBE_STAT_LOG=1):
           every hypervisor log call costs a VM exit and UART time (issue #29). */
        if (PS4GBE_STAT_LOG && (A->Ticks % 100 == 0)) {
            LOG("stat: rx %llu tx %llu rxerr %llu rxdrop %llu txdrop %llu txerr %llu irq %u | st %u/%u rx get %u put %u tx get %u put %u cons %u | imsk %x isrc %x gpctrl %x phy %x link %u",
                A->RxOk, A->TxOk, A->RxErr, A->RxDrop, A->TxDrop, A->TxErr, A->Interrupts,
                A->StIdx, rd16(A, STAT_PUT_IDX),
                rd16(A, Y2_QADDR(Q_R1, PREF_UNIT_GET_IDX)), rd16(A, Y2_QADDR(Q_R1, PREF_UNIT_PUT_IDX)),
                rd16(A, Y2_QADDR(Q_XA1, PREF_UNIT_GET_IDX)), rd16(A, Y2_QADDR(Q_XA1, PREF_UNIT_PUT_IDX)), A->TxCons,
                rd32(A, B0_IMSK), rd32(A, B0_ISRC), gma_rd16(A, GM_GP_CTRL), phystat, A->LinkUp);
        }
        NdisDprReleaseSpinLock(&A->PollLock);
    }

    // 100 ms: a lost interrupt costs a tenth of a second, not a whole one (the check is two register reads)
    due.QuadPart = -1000000LL;
    NdisSetTimerObject(A->TimerHandle, due, 0, NULL);
}

/* ------------------------------------------------------------------------ */
/* Send                                                                     */

static ULONG TxAvail(PADAPTER A)
{
    return TX_PENDING - ((A->TxProd - A->TxCons) & (TX_RING_SIZE - 1));
}

#define TXQ_MAX  2048            // NBLs held while the ring is full

static void TxCount(PADAPTER A, const UCHAR *Frame, ULONG Len)
{
    A->TxOk++;
    A->TxBytes += Len;
    if (Frame[0] & 1) {
        if (Frame[0] == 0xFF && Frame[1] == 0xFF) { A->TxBcast++; A->TxBcastB += Len; }
        else { A->TxMcast++; A->TxMcastB += Len; }
    } else {
        A->TxUcast++; A->TxUcastB += Len;
    }
}

/* The MSS of a large send (LSO v2), 0 for an ordinary frame. */
static ULONG TxMss(PADAPTER A, PNET_BUFFER_LIST nbl)
{
    NDIS_TCP_LARGE_SEND_OFFLOAD_NET_BUFFER_LIST_INFO lso;

    if (!A->LsoOn)
        return 0;
    lso.Value = NET_BUFFER_LIST_INFO(nbl, TcpLargeSendNetBufferListInfo);
    if (lso.LsoV2Transmit.Type != NDIS_TCP_LARGE_SEND_OFFLOAD_V2_TYPE)
        return 0;
    return lso.LsoV2Transmit.MSS;
}

/* Ring elements one NET_BUFFER takes. */
static ULONG TxNeed(PADAPTER A, PNET_BUFFER_LIST nbl, PNET_BUFFER nb)
{
    ULONG mss = TxMss(A, nbl);
    ULONG len = NET_BUFFER_DATA_LENGTH(nb);

    ULONG csum = A->CsumTx ? 1 : 0;                     // a possible OP_TCPLISW in front

    if (mss == 0 || len > LSO_MAX_SIZE + 256)
        return 1 + csum;
    return (len + BUF_SIZE - 1) / BUF_SIZE + (mss != A->TxLastMss ? 1 : 0) + csum;
}

/* Transmit checksum on the Yukon-2 Optima Prime (chip 0xbd): no automatic checksum (sky2 gives
   SKY2_HW_AUTO_TX_SUM only to some EX and Supreme chips), so the chip is told where the TCP/UDP checksum
   starts and where it goes (an OP_TCPLISW element when that changes) and the packet carries
   CALSUM | WR_SUM | INIT_SUM | LOCK_SUM (sky2_xmit_frame, the non-AUTO branch). The checksum field holds the
   pseudo-header sum, as NDIS leaves it. With CALSUM alone the chip raised a "TCP length mismatch" hardware
   error for every frame (thousands per second) and some frames left with a wrong checksum.
   Returns the packet's checksum ctrl bits (0: no checksum asked or a header it cannot find); may post one
   element at TxProd. TxLock held. */
static u8 TxCsum(PADAPTER A, const UCHAR *f, ULONG len, BOOLEAN udp)
{
    ULONG start, write;
    u32   sum;
    struct sky2_tx_le *le;

    if (len < ETH_HLEN + 20)
        return 0;
    if (f[12] == 0x08 && f[13] == 0x00) {               // IPv4
        start = ETH_HLEN + (f[ETH_HLEN] & 0xF) * 4;
        if ((f[ETH_HLEN + 9] == 17) != udp && f[ETH_HLEN + 9] != 6 && f[ETH_HLEN + 9] != 17)
            return 0;
    } else if (f[12] == 0x86 && f[13] == 0xDD) {        // IPv6 without extension headers
        if (f[ETH_HLEN + 6] != 6 && f[ETH_HLEN + 6] != 17)
            return 0;
        start = ETH_HLEN + 40;
    } else {
        return 0;
    }
    write = start + (udp ? 6 : 16);
    if (write + 2 > len)
        return 0;
    sum = (start << 16) | write;
    if (sum != A->TxTcpSum) {
        A->TxTcpSum = sum;
        le = A->TxLe + A->TxProd;
        le->addr   = sum;
        le->length = 0;                                 // initial checksum value
        le->ctrl   = 1;                                 // one packet
        le->opcode = OP_TCPLISW | HW_OWNER;
        A->TxProd  = RING_NEXT(A->TxProd, TX_RING_SIZE);
    }
    return (u8)(CALSUM | WR_SUM | INIT_SUM | LOCK_SUM | (udp ? UDPTCP : 0));
}

static u16 csum_fold(u32 sum)
{
    while (sum >> 16)
        sum = (sum & 0xFFFF) + (sum >> 16);
    return (u16)sum;
}

/* A large send. The frame is copied into consecutive Tx buffers (one list element each), the first as
   OP_LARGESEND, the others as OP_BUFFER; an OP_MSS element goes in front when the MSS changed (sky2_xmit_frame,
   NEW_LE). The headers are made what Linux hands sky2 for a TSO frame, since that is what this chip is known
   to take: the IP length of the whole frame (NDIS leaves it 0) and a TCP pseudo header sum that includes the
   TCP length (NDIS leaves the length out). The copy is ours, so the stack's frame is not touched. */
static void TxPostLso(PADAPTER A, PNET_BUFFER_LIST nbl, PNET_BUFFER nb, ULONG mss)
{
    NDIS_TCP_LARGE_SEND_OFFLOAD_NET_BUFFER_LIST_INFO lso;
    ULONG  len = NET_BUFFER_DATA_LENGTH(nb), left = len, n = 0;
    PMDL   mdl = NET_BUFFER_CURRENT_MDL(nb);
    ULONG  moff = NET_BUFFER_CURRENT_MDL_OFFSET(nb);
    u16    slot;
    PUCHAR first;
    struct sky2_tx_le *le;
    ULONG  tcpoff;
    BOOLEAN small = len <= ETH_FRAME_MAX;               // one frame: an ordinary packet with the chip's checksum
    u8      lsoctrl = 0;

    lso.Value = NET_BUFFER_LIST_INFO(nbl, TcpLargeSendNetBufferListInfo);
    tcpoff = lso.LsoV2Transmit.TcpHeaderOffset;
    if (len > LSO_MAX_SIZE + 256 || tcpoff + 20 > len || tcpoff + 20 > BUF_SIZE || tcpoff < ETH_HLEN + 20) {
        A->TxDrop++;
        return;
    }

    if (!small && mss != A->TxLastMss) {
        le = A->TxLe + A->TxProd;
        le->addr   = mss;
        le->length = 0;
        le->ctrl   = 0;
        le->opcode = OP_MSS | HW_OWNER;
        A->TxProd  = RING_NEXT(A->TxProd, TX_RING_SIZE);
        A->TxLastMss = (u16)mss;
    }

    {
        UCHAR hdr[128];
        PUCHAR h;
        // NdisGetDataBuffer copies into hdr when the headers are not contiguous: never more than it holds
        if (tcpoff + 20 > sizeof(hdr)) {
            A->TxDrop++;
            return;
        }
        h = NdisGetDataBuffer(nb, tcpoff + 20, hdr, 1, 0);
        lsoctrl = h ? TxCsum(A, h, tcpoff + 20, FALSE) : 0;
    }

    slot  = A->TxProd;
    first = A->TxBuf + slot * BUF_SIZE;
    while (left) {
        ULONG  chunk = left < BUF_SIZE ? left : BUF_SIZE, done = 0;
        PUCHAR dst = A->TxBuf + slot * BUF_SIZE;

        while (done < chunk && mdl) {
            PUCHAR src = MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority | MdlMappingNoExecute);
            ULONG  have = MmGetMdlByteCount(mdl) - moff;
            ULONG  take = have < chunk - done ? have : chunk - done;

            if (src == NULL) { mdl = NULL; break; }
            NdisMoveMemory(dst + done, src + moff, take);
            done += take;
            moff += take;
            if (moff == MmGetMdlByteCount(mdl)) { mdl = mdl->Next; moff = 0; }
        }
        if (done < chunk)
            NdisZeroMemory(dst + done, chunk - done);    // a short chain: never send what was in the buffer

        le = A->TxLe + slot;
        le->addr   = A->TxBufPa + slot * BUF_SIZE;
        le->length = (u16)chunk;
        le->ctrl   = lsoctrl | (left == chunk ? EOP : 0);
        le->opcode = (u8)((n != 0 ? OP_BUFFER : small ? OP_PACKET : OP_LARGESEND) | HW_OWNER);
        slot = RING_NEXT(slot, TX_RING_SIZE);
        left -= chunk;
        n++;
    }

    // the headers, in the first buffer (they are within its 2048 bytes: checked above)
    {
        u16 tcplen = (u16)(len - tcpoff);
        u32 sum;

        if (lso.LsoV2Transmit.IPVersion == NDIS_TCP_LARGE_SEND_OFFLOAD_IPv4) {
            PUCHAR ip  = first + ETH_HLEN;
            ULONG  ihl = (ip[0] & 0xF) * 4, tot = len - ETH_HLEN;

            ip[2] = (UCHAR)(tot >> 8); ip[3] = (UCHAR)tot;
            ip[10] = ip[11] = 0;
            for (sum = 0, tot = 0; tot < ihl; tot += 2)
                sum += ((u32)ip[tot] << 8) | ip[tot + 1];
            sum = (u16)~csum_fold(sum);
            ip[10] = (UCHAR)(sum >> 8); ip[11] = (UCHAR)sum;
        } else {
            PUCHAR ip  = first + ETH_HLEN;
            ULONG  pay = len - ETH_HLEN - 40;

            ip[4] = (UCHAR)(pay >> 8); ip[5] = (UCHAR)pay;
        }
        // the TCP checksum field keeps NDIS' pseudo-header sum without the length: the chip adds each
        // segment's length itself (Linux hands sky2 the same, tcp_gso's ~csum_tcpudp_magic(.., 0, ..))
        (void)tcplen;
    }

    A->TxProd = slot;
    TxCount(A, first, len);
}

/* Copy one NET_BUFFER into the next ring slot (or slots, for a large send).  TxLock held, room checked. */
static void TxPost(PADAPTER A, PNET_BUFFER_LIST nbl, PNET_BUFFER nb)
{
    ULONG  len = NET_BUFFER_DATA_LENGTH(nb);
    ULONG  mss = TxMss(A, nbl);
    u16    slot;
    PUCHAR dst, src;
    u8     ctrl = EOP;
    struct sky2_tx_le *le;

    if (mss) {
        // also when it fits one frame: the stack left the IP length and the pseudo header sum of a large
        // send in it, which only TxPostLso completes
        TxPostLso(A, nbl, nb, mss);
        return;
    }
    if (len > ETH_FRAME_MAX + VLAN_HLEN || len < ETH_HLEN) {
        A->TxDrop++;
        return;
    }
    if (A->CsumTx) {
        NDIS_TCP_IP_CHECKSUM_NET_BUFFER_LIST_INFO ci;
        ci.Value = NET_BUFFER_LIST_INFO(nbl, TcpIpChecksumNetBufferListInfo);
        if (ci.Transmit.TcpChecksum || ci.Transmit.UdpChecksum) {
            UCHAR hdr[128];
            ULONG hl = len < sizeof(hdr) ? len : sizeof(hdr);
            PUCHAR h = NdisGetDataBuffer(nb, hl, hdr, 1, 0);
            if (h)
                ctrl |= TxCsum(A, h, hl, ci.Transmit.UdpChecksum && !ci.Transmit.TcpChecksum);
        }
    }

    slot = A->TxProd;
    dst  = A->TxBuf + slot * BUF_SIZE;
    src  = NdisGetDataBuffer(nb, len, dst, 1, 0);
    if (src == NULL) {
        A->TxDrop++;
        return;
    }
    if (src != dst)
        NdisMoveMemory(dst, src, len);
    // Short frames go out as they are: the MAC pads them (GM_TXCR_PAD_DIS stays clear, as in sky2, which
    // does not pad either). Padded here, a TCP frame's descriptor length no longer matched its IP length:
    // a "TCP length mismatch" hardware error per ACK (Y2_IS_TCP_TXA1, thousands a second), and with the
    // transmit checksum on, ACKs that the far end dropped (download 199 instead of ~480 Mbit/s).

    le = A->TxLe + slot;
    le->addr   = A->TxBufPa + slot * BUF_SIZE;
    le->length = (u16)len;
    le->ctrl   = ctrl;
    le->opcode = OP_PACKET | HW_OWNER;
    A->TxProd  = RING_NEXT(slot, TX_RING_SIZE);
    TxCount(A, dst, len);
}

/* Move queued frames into the ring while it has room.  TxLock held.
   Returns the NBLs that are fully copied (to be completed by the caller,
   outside the lock). */
static PNET_BUFFER_LIST TxDrain(PADAPTER A)
{
    PNET_BUFFER_LIST done = NULL, *tail = &done;
    BOOLEAN          kick = FALSE;

    while (A->TxQHead) {
        PNET_BUFFER_LIST nbl = A->TxQHead;

        if (A->TxQCur == NULL)
            A->TxQCur = NET_BUFFER_LIST_FIRST_NB(nbl);
        while (A->TxQCur && TxAvail(A) >= TxNeed(A, nbl, A->TxQCur)) {
            TxPost(A, nbl, A->TxQCur);
            A->TxQCur = NET_BUFFER_NEXT_NB(A->TxQCur);
            kick = TRUE;
        }
        if (A->TxQCur)
            break;                              // ring full: the rest waits for TxComplete

        A->TxQHead = NET_BUFFER_LIST_NEXT_NBL(nbl);
        if (A->TxQHead == NULL)
            A->TxQTail = NULL;
        A->TxQLen--;
        NET_BUFFER_LIST_NEXT_NBL(nbl) = NULL;
        NET_BUFFER_LIST_STATUS(nbl) = NDIS_STATUS_SUCCESS;
        *tail = nbl;
        tail = &NET_BUFFER_LIST_NEXT_NBL(nbl);
    }

    if (kick)
        sky2_put_idx(A, Q_XA1, A->TxProd);
    return done;
}

/* Take everything still queued off (pause, halt, link down). TxLock held. */
static PNET_BUFFER_LIST TxFlush(PADAPTER A, NDIS_STATUS st)
{
    PNET_BUFFER_LIST l = A->TxQHead;

    for (PNET_BUFFER_LIST n = l; n; n = NET_BUFFER_LIST_NEXT_NBL(n))
        NET_BUFFER_LIST_STATUS(n) = st;
    A->TxQHead = A->TxQTail = NULL;
    A->TxQCur = NULL;
    A->TxQLen = 0;
    return l;
}

static VOID MiniportSend(NDIS_HANDLE Ctx, PNET_BUFFER_LIST Nbls, NDIS_PORT_NUMBER Port, ULONG Flags)
{
    PADAPTER         A = Ctx;
    PNET_BUFFER_LIST nbl, next, fail = NULL, *ftail = &fail, done;
    BOOLEAN          dpc = NDIS_TEST_SEND_AT_DISPATCH_LEVEL(Flags);
    KIRQL            irql = PASSIVE_LEVEL;

    UNREFERENCED_PARAMETER(Port);

    if (A->DeviceId == 0x90d8U) {
        /* No MTS TX publication yet. Complete every NBL exactly once
         * without looking at the packet contents or Sky2 state. */
        NDIS_STATUS st = A->Paused ? NDIS_STATUS_PAUSED : NDIS_STATUS_MEDIA_DISCONNECTED;
        for (nbl = Nbls; nbl; nbl = NET_BUFFER_LIST_NEXT_NBL(nbl))
            NET_BUFFER_LIST_STATUS(nbl) = st;
        if (Nbls)
            NdisMSendNetBufferListsComplete(A->AdapterHandle, Nbls,
                dpc ? NDIS_SEND_COMPLETE_FLAGS_DISPATCH_LEVEL : 0);
        return;
    }
    if (!dpc) KeRaiseIrql(DISPATCH_LEVEL, &irql);

    NdisDprAcquireSpinLock(&A->TxLock);
    for (nbl = Nbls; nbl; nbl = next) {
        NDIS_STATUS st = NDIS_STATUS_SUCCESS;

        next = NET_BUFFER_LIST_NEXT_NBL(nbl);
        NET_BUFFER_LIST_NEXT_NBL(nbl) = NULL;

        if (A->Paused)
            st = NDIS_STATUS_PAUSED;
        else if (!A->LinkUp)
            st = NDIS_STATUS_MEDIA_DISCONNECTED;
        else if (A->TxQLen >= TXQ_MAX)
            st = NDIS_STATUS_RESOURCES;

        if (st != NDIS_STATUS_SUCCESS) {
            NET_BUFFER_LIST_STATUS(nbl) = st;
            *ftail = nbl;
            ftail = &NET_BUFFER_LIST_NEXT_NBL(nbl);
            A->TxDrop++;
            continue;
        }

        if (A->TxQTail) NET_BUFFER_LIST_NEXT_NBL(A->TxQTail) = nbl; else A->TxQHead = nbl;
        A->TxQTail = nbl;
        A->TxQLen++;
    }
    done = TxDrain(A);
    NdisDprReleaseSpinLock(&A->TxLock);

    // frames are copied: an NBL goes back as soon as all of it is in the ring
    *ftail = done;
    if (fail)
        NdisMSendNetBufferListsComplete(A->AdapterHandle, fail, NDIS_SEND_COMPLETE_FLAGS_DISPATCH_LEVEL);

    if (!dpc) KeLowerIrql(irql);
}

static VOID MiniportCancelSend(NDIS_HANDLE Ctx, PVOID CancelId)
{
    UNREFERENCED_PARAMETER(Ctx);
    UNREFERENCED_PARAMETER(CancelId);
}

static VOID MiniportReturnNbls(NDIS_HANDLE Ctx, PNET_BUFFER_LIST Nbls, ULONG Flags)
{
    // Only loaned buffers come back (RxLoan); everything else is indicated with RESOURCES.
    PADAPTER         A = Ctx;
    PNET_BUFFER_LIST nbl, next;
    KIRQL            irql = PASSIVE_LEVEL;
    BOOLEAN          dpc = NDIS_TEST_RETURN_AT_DISPATCH_LEVEL(Flags);
    LONG             n = 0;

    /* Baikal has never indicated an NBL in this build. */
    if (A->DeviceId == 0x90d8U) return;
    if (!dpc) KeRaiseIrql(DISPATCH_LEVEL, &irql);
    for (nbl = Nbls; nbl; nbl = next) {
        next = NET_BUFFER_LIST_NEXT_NBL(nbl);
        NET_BUFFER_LIST_NEXT_NBL(nbl) = NULL;
        PoolPush(A, (u16)(ULONG_PTR)nbl->MiniportReserved[0]);
        n++;
    }
    InterlockedExchangeAdd(&A->RxLoaned, -n);
    // The ring ran short while the stack held the buffers: fill it now. Never wait for the poll lock: the
    // stack may return buffers from inside our own indication, which holds it.
    if (A->PostedCount < RX_PENDING && !A->Halting && KeTryToAcquireSpinLockAtDpcLevel(&A->PollLock.SpinLock)) {
        if (!A->Halting && RxRefill(A))
            sky2_put_idx(A, Q_R1, A->RxPut);
        KeReleaseSpinLockFromDpcLevel(&A->PollLock.SpinLock);
    }
    if (!dpc) KeLowerIrql(irql);
}

/* Pause and halt: the buffers the stack holds must be back before their memory may go. */
static void RxWaitLoaned(PADAPTER A)
{
    for (int i = 0; i < 500 && A->RxLoaned > 0; i++)
        NdisMSleep(10000);
    if (A->RxLoaned > 0)
        LOG("%d receive buffers still with the stack after 5 s", (int)A->RxLoaned);
}

/* ------------------------------------------------------------------------ */
/* Filters                                                                  */

static u32 ether_crc(const UCHAR *p, int len)
{
    // Linux ether_crc(): bitrev32(crc32_le(~0, p, len))
    u32 crc = 0xFFFFFFFF, r = 0;
    for (int i = 0; i < len; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xEDB88320 : 0);
    }
    for (int b = 0; b < 32; b++)
        if (crc & (1u << b))
            r |= 1u << (31 - b);
    return r;
}

static void sky2_set_multicast(PADAPTER A)
{
    static const UCHAR pause_mc_addr[ETH_ALEN] = { 0x1, 0x80, 0xc2, 0x0, 0x0, 0x1 };
    UCHAR filter[8] = { 0 };
    BOOLEAN rx_pause = (A->FlowStatus == FC_RX || A->FlowStatus == FC_BOTH);
    u16 reg;

    reg = gma_rd16(A, GM_RX_CTRL);
    reg |= GM_RXCR_UCF_ENA;

    if (A->PacketFilter & NDIS_PACKET_TYPE_PROMISCUOUS) {
        reg &= ~(GM_RXCR_UCF_ENA | GM_RXCR_MCF_ENA);
    } else if (A->PacketFilter & NDIS_PACKET_TYPE_ALL_MULTICAST) {
        NdisFillMemory(filter, sizeof(filter), 0xFF);
    } else if (A->McCount == 0 && !rx_pause) {
        reg &= ~GM_RXCR_MCF_ENA;
    } else {
        reg |= GM_RXCR_MCF_ENA;
        if (rx_pause) {
            u32 bit = ether_crc(pause_mc_addr, ETH_ALEN) & 63;
            filter[bit >> 3] |= 1 << (bit & 7);
        }
        for (ULONG i = 0; i < A->McCount; i++) {
            u32 bit = ether_crc(A->McList[i], ETH_ALEN) & 63;
            filter[bit >> 3] |= 1 << (bit & 7);
        }
    }

    gma_wr16(A, GM_MC_ADDR_H1, (u16)filter[0] | ((u16)filter[1] << 8));
    gma_wr16(A, GM_MC_ADDR_H2, (u16)filter[2] | ((u16)filter[3] << 8));
    gma_wr16(A, GM_MC_ADDR_H3, (u16)filter[4] | ((u16)filter[5] << 8));
    gma_wr16(A, GM_MC_ADDR_H4, (u16)filter[6] | ((u16)filter[7] << 8));
    gma_wr16(A, GM_RX_CTRL, reg);
}

/* ------------------------------------------------------------------------ */
/* OIDs                                                                     */

static NDIS_STATUS QueryInfo(PADAPTER A, PNDIS_OID_REQUEST R)
{
    NDIS_OID oid  = R->DATA.QUERY_INFORMATION.Oid;
    PVOID    buf  = R->DATA.QUERY_INFORMATION.InformationBuffer;
    ULONG    blen = R->DATA.QUERY_INFORMATION.InformationBufferLength;
    ULONG    u32v = 0;
    ULONG64  u64v = 0;
    PVOID    src  = &u32v;
    ULONG    slen = sizeof(ULONG);
    NDIS_STATISTICS_INFO stats;
    NDIS_INTERRUPT_MODERATION_PARAMETERS im;

    switch (oid) {
    case OID_GEN_SUPPORTED_LIST:
        if (A->DeviceId == 0x90d8U) { src = (PVOID)gMtsSupportedOids; slen = sizeof(gMtsSupportedOids); }
        else { src = (PVOID)gSupportedOids; slen = sizeof(gSupportedOids); }
        break;
    case OID_GEN_HARDWARE_STATUS:    u32v = NdisHardwareStatusReady; break;
    case OID_GEN_MEDIA_SUPPORTED:
    case OID_GEN_MEDIA_IN_USE:       u32v = NdisMedium802_3; break;
    case OID_GEN_PHYSICAL_MEDIUM:    u32v = NdisPhysicalMedium802_3; break;
    case OID_GEN_MAXIMUM_LOOKAHEAD:
    case OID_GEN_CURRENT_LOOKAHEAD:
    case OID_GEN_MAXIMUM_FRAME_SIZE: u32v = ETH_DATA_LEN; break;
    case OID_GEN_MAXIMUM_TOTAL_SIZE:
    case OID_GEN_TRANSMIT_BLOCK_SIZE:
    case OID_GEN_RECEIVE_BLOCK_SIZE: u32v = ETH_FRAME_MAX; break;
    case OID_GEN_TRANSMIT_BUFFER_SPACE: u32v = ETH_FRAME_MAX * TX_PENDING; break;
    case OID_GEN_RECEIVE_BUFFER_SPACE:  u32v = ETH_FRAME_MAX * RX_PENDING; break;
    case OID_GEN_VENDOR_ID:          u32v = 0xFFFFFF00 | 0x00; break;   // no IEEE OUI of our own
    case OID_GEN_VENDOR_DESCRIPTION:
        if (A->DeviceId == 0x90d8U) { src = "Sony PS4 Baikal MTS Ethernet"; slen = sizeof("Sony PS4 Baikal MTS Ethernet"); }
        else { src = PS4GBE_VENDOR_DESC; slen = sizeof(PS4GBE_VENDOR_DESC); }
        break;
    case OID_GEN_VENDOR_DRIVER_VERSION: u32v = PS4GBE_DRIVER_VERSION; break;
    case OID_GEN_DRIVER_VERSION:     u32v = (NDIS_MINIPORT_MAJOR_VERSION << 8) | NDIS_MINIPORT_MINOR_VERSION; slen = sizeof(USHORT); break;
    case OID_GEN_CURRENT_PACKET_FILTER: u32v = A->PacketFilter; break;
    case OID_GEN_MAC_OPTIONS:
        u32v = NDIS_MAC_OPTION_COPY_LOOKAHEAD_DATA | NDIS_MAC_OPTION_TRANSFERS_NOT_PEND |
               NDIS_MAC_OPTION_NO_LOOPBACK;
        break;
    case OID_GEN_LINK_SPEED:         u32v = A->LinkUp ? A->Speed * 10000 : 0; break;   // 100 bps units
    case OID_GEN_MEDIA_CONNECT_STATUS: u32v = A->LinkUp ? NdisMediaStateConnected : NdisMediaStateDisconnected; break;
    case OID_GEN_MAXIMUM_SEND_PACKETS: u32v = TX_PENDING; break;
    case OID_GEN_XMIT_OK:            u64v = A->TxOk; goto ret64;
    case OID_GEN_RCV_OK:             u64v = A->RxOk; goto ret64;
    case OID_GEN_XMIT_ERROR:         u64v = A->TxErr + A->TxDrop; goto ret64;
    case OID_GEN_RCV_ERROR:          u64v = A->RxErr; goto ret64;
    case OID_GEN_RCV_NO_BUFFER:      u64v = A->RxDrop + A->RxOverrun; goto ret64;
    case OID_802_3_RCV_ERROR_ALIGNMENT:
    case OID_802_3_XMIT_ONE_COLLISION:
    case OID_802_3_XMIT_MORE_COLLISIONS: u32v = 0; break;
    case OID_802_3_PERMANENT_ADDRESS: src = A->PermAddr; slen = ETH_ALEN; break;
    case OID_802_3_CURRENT_ADDRESS:  src = A->CurrAddr; slen = ETH_ALEN; break;
    case OID_802_3_MULTICAST_LIST:   src = A->McList; slen = A->McCount * ETH_ALEN; break;
    case OID_802_3_MAXIMUM_LIST_SIZE: u32v = MAX_MCAST; break;
    case OID_GEN_INTERRUPT_MODERATION:
        NdisZeroMemory(&im, sizeof(im));
        im.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
        im.Header.Revision = NDIS_INTERRUPT_MODERATION_PARAMETERS_REVISION_1;
        im.Header.Size = NDIS_SIZEOF_INTERRUPT_MODERATION_PARAMETERS_REVISION_1;
        im.InterruptModeration = NdisInterruptModerationNotSupported;
        src = &im; slen = sizeof(im);
        break;
    case OID_GEN_STATISTICS:
        NdisZeroMemory(&stats, sizeof(stats));
        stats.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
        stats.Header.Revision = NDIS_STATISTICS_INFO_REVISION_1;
        stats.Header.Size = NDIS_SIZEOF_STATISTICS_INFO_REVISION_1;
        stats.SupportedStatistics =
            NDIS_STATISTICS_FLAGS_VALID_DIRECTED_FRAMES_RCV | NDIS_STATISTICS_FLAGS_VALID_MULTICAST_FRAMES_RCV |
            NDIS_STATISTICS_FLAGS_VALID_BROADCAST_FRAMES_RCV | NDIS_STATISTICS_FLAGS_VALID_BYTES_RCV |
            NDIS_STATISTICS_FLAGS_VALID_RCV_DISCARDS | NDIS_STATISTICS_FLAGS_VALID_RCV_ERROR |
            NDIS_STATISTICS_FLAGS_VALID_DIRECTED_FRAMES_XMIT | NDIS_STATISTICS_FLAGS_VALID_MULTICAST_FRAMES_XMIT |
            NDIS_STATISTICS_FLAGS_VALID_BROADCAST_FRAMES_XMIT | NDIS_STATISTICS_FLAGS_VALID_BYTES_XMIT |
            NDIS_STATISTICS_FLAGS_VALID_XMIT_ERROR | NDIS_STATISTICS_FLAGS_VALID_XMIT_DISCARDS |
            NDIS_STATISTICS_FLAGS_VALID_DIRECTED_BYTES_RCV | NDIS_STATISTICS_FLAGS_VALID_MULTICAST_BYTES_RCV |
            NDIS_STATISTICS_FLAGS_VALID_BROADCAST_BYTES_RCV | NDIS_STATISTICS_FLAGS_VALID_DIRECTED_BYTES_XMIT |
            NDIS_STATISTICS_FLAGS_VALID_MULTICAST_BYTES_XMIT | NDIS_STATISTICS_FLAGS_VALID_BROADCAST_BYTES_XMIT;
        stats.ifInDiscards = A->RxDrop + A->RxErr;
        stats.ifInErrors = A->RxErr;
        stats.ifHCInOctets = A->RxBytes;
        stats.ifHCInUcastPkts = A->RxUcast;
        stats.ifHCInMulticastPkts = A->RxMcast;
        stats.ifHCInBroadcastPkts = A->RxBcast;
        stats.ifHCInUcastOctets = A->RxUcastB;
        stats.ifHCInMulticastOctets = A->RxMcastB;
        stats.ifHCInBroadcastOctets = A->RxBcastB;
        stats.ifHCOutOctets = A->TxBytes;
        stats.ifHCOutUcastPkts = A->TxUcast;
        stats.ifHCOutMulticastPkts = A->TxMcast;
        stats.ifHCOutBroadcastPkts = A->TxBcast;
        stats.ifHCOutUcastOctets = A->TxUcastB;
        stats.ifHCOutMulticastOctets = A->TxMcastB;
        stats.ifHCOutBroadcastOctets = A->TxBcastB;
        stats.ifOutErrors = A->TxErr;
        stats.ifOutDiscards = A->TxDrop;
        src = &stats; slen = sizeof(stats);
        break;
    default:
        return NDIS_STATUS_NOT_SUPPORTED;
    }
    goto copy;

ret64:
    // 32- or 64-bit counters, as the caller asks
    if (blen < sizeof(ULONG)) {
        R->DATA.QUERY_INFORMATION.BytesNeeded = sizeof(ULONG64);
        return NDIS_STATUS_BUFFER_TOO_SHORT;
    }
    if (blen >= sizeof(ULONG64)) { src = &u64v; slen = sizeof(ULONG64); }
    else { u32v = (ULONG)u64v; src = &u32v; slen = sizeof(ULONG); }

copy:
    if (blen < slen) {
        R->DATA.QUERY_INFORMATION.BytesNeeded = slen;
        return NDIS_STATUS_BUFFER_TOO_SHORT;
    }
    NdisMoveMemory(buf, src, slen);
    R->DATA.QUERY_INFORMATION.BytesWritten = slen;
    return NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS SetOffload(PADAPTER A, const NDIS_OFFLOAD_PARAMETERS *P, ULONG Len);

static NDIS_STATUS SetInfo(PADAPTER A, PNDIS_OID_REQUEST R)
{
    NDIS_OID oid  = R->DATA.SET_INFORMATION.Oid;
    PVOID    buf  = R->DATA.SET_INFORMATION.InformationBuffer;
    ULONG    blen = R->DATA.SET_INFORMATION.InformationBufferLength;
    KIRQL    irql;

    switch (oid) {
    case OID_TCP_OFFLOAD_PARAMETERS:
        if (A->DeviceId == 0x90d8U) return NDIS_STATUS_NOT_SUPPORTED;
        return SetOffload(A, (const NDIS_OFFLOAD_PARAMETERS *)buf, blen);
    case OID_OFFLOAD_ENCAPSULATION:
        if (A->DeviceId == 0x90d8U) return NDIS_STATUS_NOT_SUPPORTED;
        return NDIS_STATUS_SUCCESS;                     // Ethernet II, the only one there is here
    case OID_GEN_CURRENT_PACKET_FILTER:
        if (blen < sizeof(ULONG)) {
            R->DATA.SET_INFORMATION.BytesNeeded = sizeof(ULONG);
            return NDIS_STATUS_INVALID_LENGTH;
        }
        if (*(ULONG *)buf & ~(NDIS_PACKET_TYPE_DIRECTED | NDIS_PACKET_TYPE_MULTICAST |
                              NDIS_PACKET_TYPE_ALL_MULTICAST | NDIS_PACKET_TYPE_BROADCAST |
                              NDIS_PACKET_TYPE_PROMISCUOUS))
            return NDIS_STATUS_NOT_SUPPORTED;
        KeRaiseIrql(DISPATCH_LEVEL, &irql);
        NdisDprAcquireSpinLock(&A->PollLock);
        A->PacketFilter = *(ULONG *)buf;
        if (A->DeviceId != 0x90d8U) sky2_set_multicast(A);
        NdisDprReleaseSpinLock(&A->PollLock);
        KeLowerIrql(irql);
        R->DATA.SET_INFORMATION.BytesRead = sizeof(ULONG);
        return NDIS_STATUS_SUCCESS;

    case OID_802_3_MULTICAST_LIST:
        if (blen % ETH_ALEN)
            return NDIS_STATUS_INVALID_LENGTH;
        if (blen / ETH_ALEN > MAX_MCAST)
            return NDIS_STATUS_MULTICAST_FULL;
        KeRaiseIrql(DISPATCH_LEVEL, &irql);
        NdisDprAcquireSpinLock(&A->PollLock);
        NdisMoveMemory(A->McList, buf, blen);
        A->McCount = blen / ETH_ALEN;
        if (A->DeviceId != 0x90d8U) sky2_set_multicast(A);
        NdisDprReleaseSpinLock(&A->PollLock);
        KeLowerIrql(irql);
        R->DATA.SET_INFORMATION.BytesRead = blen;
        return NDIS_STATUS_SUCCESS;

    case OID_GEN_CURRENT_LOOKAHEAD:
        if (blen < sizeof(ULONG))
            return NDIS_STATUS_INVALID_LENGTH;
        A->Lookahead = *(ULONG *)buf;
        R->DATA.SET_INFORMATION.BytesRead = sizeof(ULONG);
        return NDIS_STATUS_SUCCESS;

    case OID_GEN_INTERRUPT_MODERATION:
        return NDIS_STATUS_INVALID_DATA;

    default:
        return NDIS_STATUS_NOT_SUPPORTED;
    }
}

static NDIS_STATUS MiniportOidRequest(NDIS_HANDLE Ctx, PNDIS_OID_REQUEST R)
{
    PADAPTER A = Ctx;

    switch (R->RequestType) {
    case NdisRequestQueryInformation:
    case NdisRequestQueryStatistics:
        return QueryInfo(A, R);
    case NdisRequestSetInformation:
        return SetInfo(A, R);
    default:
        return NDIS_STATUS_NOT_SUPPORTED;
    }
}

static VOID MiniportCancelOid(NDIS_HANDLE Ctx, PVOID RequestId)
{
    UNREFERENCED_PARAMETER(Ctx);
    UNREFERENCED_PARAMETER(RequestId);
}

/* ------------------------------------------------------------------------ */
/* MAC address                                                              */

static BOOLEAN ValidEther(const UCHAR *a)
{
    return !(a[0] & 1) && (a[0] | a[1] | a[2] | a[3] | a[4] | a[5]) != 0;
}

/* The southbridge boot parameters (00:14.6 BAR5 + 0x2F000) start with the
   console's MAC address (ps4-linux aeolia_get_mac_address).  00:14.6 has
   no Windows driver; its BARs keep the firmware values (Ps4HvDxe pins
   them). */
static BOOLEAN ReadSpmMac(PADAPTER A, UCHAR *Mac)
{
    ULONG            id = 0, bar = 0;
    USHORT           expect;
    PHYSICAL_ADDRESS pa;
    PUCHAR           bp;
    ULONG            slot;

    /* The SPM function that goes with this Ethernet function (Sony IDs, see
       Ps4SetupApp HwInfo.c and ps4-linux aeolia.h): Aeolia 909E -> 90A3,
       Belize 90C9 -> 90CE, Baikal 90D8 -> 90DD.  Anything else at 00:14.6
       is not mapped. */
    switch (A->DeviceId) {
    case 0x909E: expect = 0x90A3; break;
    case 0x90C9: expect = 0x90CE; break;
    case 0x90D8: expect = 0x90DD; break;
    default:     return FALSE;
    }

    // 00:14.6 = device 0x14, function 6
    slot = (0x14 & 0x1F) | (6 << 5);
    if (HalGetBusDataByOffset(PCIConfiguration, 0, slot, &id, 0x00, 4) != 4)
        return FALSE;
    if ((id & 0xFFFF) != 0x104D || (id >> 16) != expect) {
        LOG("00:14.6 is %04x:%04x, not the expected SPM: MAC from the chip", id & 0xFFFF, id >> 16);
        return FALSE;
    }
    if (HalGetBusDataByOffset(PCIConfiguration, 0, slot, &bar, 0x24, 4) != 4)
        return FALSE;
    // BAR5: a 32-bit memory BAR (bit 0 = 0: memory; bits 2:1 = 00: 32-bit -
    // BAR5 is the last one and cannot hold a 64-bit address)
    if ((bar & 0x7) != 0)
        return FALSE;
    bar &= ~0xFu;
    if (bar == 0)
        return FALSE;
    /* The boot parameter block lies AEOLIA_SPM_BP_BASE into the BAR; the BAR
       is not sized here (sizing writes the BAR of a live function), so at
       least keep the window below 4 GiB, where a 32-bit BAR decodes. */
    if ((ULONGLONG)bar + AEOLIA_SPM_BP_BASE + ETH_ALEN > 0x100000000ull)
        return FALSE;

    pa.QuadPart = (LONGLONG)bar + AEOLIA_SPM_BP_BASE;
    bp = MmMapIoSpaceEx(pa, ETH_ALEN, PAGE_READONLY | PAGE_NOCACHE);
    if (bp == NULL)
        return FALSE;
    for (int i = 0; i < ETH_ALEN; i++)
        Mac[i] = READ_REGISTER_UCHAR(bp + i);
    MmUnmapIoSpace(bp, ETH_ALEN);

    return ValidEther(Mac);
}

static void GetMacAddress(PADAPTER A)
{
    UCHAR mac[ETH_ALEN];

    if (ReadSpmMac(A, mac)) {
        DLOG("MAC %02x:%02x:%02x:%02x:%02x:%02x (southbridge boot parameters)",
            mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    } else {
        for (int i = 0; i < ETH_ALEN; i++)
            mac[i] = rd8(A, B2_MAC_1 + i);
        if (!ValidEther(mac)) {
            static const UCHAR def[ETH_ALEN] = { 0x52, 0x54, 0x00, 0xf0, 0xff, 0x0f };   // ps4-linux default
            NdisMoveMemory(mac, def, ETH_ALEN);
        }
        DLOG("MAC %02x:%02x:%02x:%02x:%02x:%02x (fallback)", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        LOG("MAC address not in the southbridge boot parameters: fallback%s", "");
    }

    NdisMoveMemory(A->PermAddr, mac, ETH_ALEN);
    NdisMoveMemory(A->CurrAddr, mac, ETH_ALEN);

    // sky2_set_mac_address: the chip's own copies
    for (int i = 0; i < ETH_ALEN; i++) {
        wr8(A, B2_MAC_1 + i, mac[i]);
        wr8(A, B2_MAC_2 + i, mac[i]);
    }
}

/* ------------------------------------------------------------------------ */
/* Initialize / halt                                                        */

static void FreeAdapter(PADAPTER A)
{
    for (int i = 0; i < RX_PENDING; i++) {
        if (A->RxNbl[i]) NdisFreeNetBufferList(A->RxNbl[i]);
        if (A->RxMdl[i]) NdisFreeMdl(A->RxMdl[i]);
    }
    for (int i = 0; i < RX_POOL; i++) {
        if (A->PoolNbl[i]) NdisFreeNetBufferList(A->PoolNbl[i]);
        if (A->PoolMdl[i]) NdisFreeMdl(A->PoolMdl[i]);
    }
    if (A->PoolVa) MmFreeContiguousMemorySpecifyCache(A->PoolVa, (SIZE_T)RX_POOL * BUF_SIZE, MmCached);
    if (A->NblPool) NdisFreeNetBufferListPool(A->NblPool);
    if (A->TimerHandle) NdisFreeTimerObject(A->TimerHandle);
    if (A->InterruptHandle) NdisMDeregisterInterruptEx(A->InterruptHandle);
    if (A->DmaVa) MmFreeContiguousMemorySpecifyCache(A->DmaVa, A->DmaLen, MmCached);
    if (A->Regs) NdisMUnmapIoSpace(A->AdapterHandle, (PVOID)A->Regs, A->RegsLen);
    NdisFreeSpinLock(&A->TxLock);
    NdisFreeSpinLock(&A->PollLock);
    NdisFreeMemory(A, sizeof(*A), 0);
}

static NDIS_STATUS AllocDma(PADAPTER A)
{
    PHYSICAL_ADDRESS lo, hi, bound;
    PUCHAR           va;
    u32              pa;
    SIZE_T           off = 0;

    // layout: status ring, Rx LE ring, Tx LE ring, Rx buffers, Tx buffers,
    // Rx indication buffers (the last ones need not be DMA-able but are
    // simplest here)
    A->DmaLen = ST_SIZE * sizeof(struct sky2_status_le) + RX_LE_SIZE * sizeof(struct sky2_rx_le) +
                TX_RING_SIZE * sizeof(struct sky2_tx_le) + (SIZE_T)RX_PENDING * BUF_SIZE * 2 +
                (SIZE_T)TX_RING_SIZE * BUF_SIZE;

    lo.QuadPart    = 0;
    hi.QuadPart    = 0x7FFFFFFF;                        // 31-bit DMA (ps4-linux: DMA_BIT_MASK(31))
    bound.QuadPart = 0;
    A->DmaVa = MmAllocateContiguousMemorySpecifyCache(A->DmaLen, lo, hi, bound, MmCached);
    if (A->DmaVa == NULL)
        return NDIS_STATUS_RESOURCES;
    NdisZeroMemory(A->DmaVa, A->DmaLen);
    A->DmaPa = MmGetPhysicalAddress(A->DmaVa);

    va = A->DmaVa;
    pa = (u32)A->DmaPa.QuadPart;

#define CARVE(field, fieldpa, len) do { A->field = (void *)(va + off); A->fieldpa = pa + (u32)off; off += (len); } while (0)
    CARVE(StLe,  StPa,    ST_SIZE * sizeof(struct sky2_status_le));
    CARVE(RxLe,  RxLePa,  RX_LE_SIZE * sizeof(struct sky2_rx_le));
    CARVE(TxLe,  TxLePa,  TX_RING_SIZE * sizeof(struct sky2_tx_le));
    CARVE(RxBuf, RxBufPa, (SIZE_T)RX_PENDING * BUF_SIZE);
    CARVE(TxBuf, TxBufPa, (SIZE_T)TX_RING_SIZE * BUF_SIZE);
#undef CARVE

    // Rx indication buffers: one NBL + MDL per slot
    {
        NET_BUFFER_LIST_POOL_PARAMETERS pp;
        PUCHAR ind = va + off;

        NdisZeroMemory(&pp, sizeof(pp));
        pp.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
        pp.Header.Revision = NET_BUFFER_LIST_POOL_PARAMETERS_REVISION_1;
        pp.Header.Size = NDIS_SIZEOF_NET_BUFFER_LIST_POOL_PARAMETERS_REVISION_1;
        pp.ProtocolId = NDIS_PROTOCOL_ID_DEFAULT;
        pp.fAllocateNetBuffer = TRUE;
        pp.PoolTag = PS4GBE_TAG;
        A->NblPool = NdisAllocateNetBufferListPool(A->AdapterHandle, &pp);
        if (A->NblPool == NULL)
            return NDIS_STATUS_RESOURCES;

        for (int i = 0; i < RX_PENDING; i++) {
            A->RxMdl[i] = NdisAllocateMdl(A->AdapterHandle, ind + (SIZE_T)i * BUF_SIZE, BUF_SIZE);
            if (A->RxMdl[i] == NULL)
                return NDIS_STATUS_RESOURCES;
            A->RxNbl[i] = NdisAllocateNetBufferAndNetBufferList(A->NblPool, 0, 0, A->RxMdl[i], 0, 0);
            if (A->RxNbl[i] == NULL)
                return NDIS_STATUS_RESOURCES;
            A->RxNbl[i]->SourceHandle = A->AdapterHandle;
        }
    }

    // RxLoan: the pool, 2 MiB of its own below 2 GiB, one NBL + MDL per buffer for good
    if (A->OptRxLoan) {
        A->PoolVa = MmAllocateContiguousMemorySpecifyCache((SIZE_T)RX_POOL * BUF_SIZE, lo, hi, bound, MmCached);
        if (A->PoolVa == NULL) {
            LOG("no memory for the receive pool: RxLoan off%s", "");
            A->OptRxLoan = 0;
        }
    }
    if (A->OptRxLoan) {
        A->PoolPa = (u32)MmGetPhysicalAddress(A->PoolVa).QuadPart;
        for (int i = 0; i < RX_POOL; i++) {
            A->PoolMdl[i] = NdisAllocateMdl(A->AdapterHandle, A->PoolVa + (SIZE_T)i * BUF_SIZE, BUF_SIZE);
            if (A->PoolMdl[i] == NULL)
                return NDIS_STATUS_RESOURCES;
            A->PoolNbl[i] = NdisAllocateNetBufferAndNetBufferList(A->NblPool, 0, 0, A->PoolMdl[i], 0, 0);
            if (A->PoolNbl[i] == NULL)
                return NDIS_STATUS_RESOURCES;
            A->PoolNbl[i]->SourceHandle = A->AdapterHandle;
            A->PoolNbl[i]->MiniportReserved[0] = (PVOID)(ULONG_PTR)i;
            A->PoolFree[A->PoolFreeCount++] = (u16)i;
        }
    }

    DLOG("DMA block %p phys %x, %u bytes", A->DmaVa, (u32)A->DmaPa.QuadPart, (u32)A->DmaLen);
    return NDIS_STATUS_SUCCESS;
}

static ULONG ReadOption(NDIS_HANDLE Cfg, PCWSTR Name)
{
    NDIS_STRING                     n;
    NDIS_STATUS                     st;
    PNDIS_CONFIGURATION_PARAMETER   v;

    NdisInitUnicodeString(&n, Name);
    NdisReadConfiguration(&st, &v, Cfg, &n, NdisParameterInteger);
    return st == NDIS_STATUS_SUCCESS ? v->ParameterData.IntegerData : 0;
}

/* The options (DWORDs in the adapter's key, HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e972-...}\NNNN):
   RxLoan, RxChecksum, TxChecksum, Lso. The INF sets all four (seen to work on the console 2026-12-03); absent = off.
   OptTrial guards a try: 1 = take the options this once (the driver writes 2); 2 found at a start = the start
   that took them was never confirmed (a crash, a reboot): the options are not taken, OptTrial goes to 0 - a
   machine that died on an option does not die on it again at every boot. Confirmed: OptTrial deleted (or 0).
   OptTrial is a debug-build feature only (PS4GBE_DEBUG): a release driver never writes its own registry options. */
static void ReadOptions(PADAPTER A)
{
    NDIS_CONFIGURATION_OBJECT co;
    NDIS_HANDLE               h;
#if PS4GBE_DEBUG
    ULONG                     trial;
    NDIS_STRING               tn;
    NDIS_CONFIGURATION_PARAMETER v;
#endif

    NdisZeroMemory(&co, sizeof(co));
    co.Header.Type = NDIS_OBJECT_TYPE_CONFIGURATION_OBJECT;
    co.Header.Revision = NDIS_CONFIGURATION_OBJECT_REVISION_1;
    co.Header.Size = NDIS_SIZEOF_CONFIGURATION_OBJECT_REVISION_1;
    co.NdisHandle = A->AdapterHandle;
    if (NdisOpenConfigurationEx(&co, &h) != NDIS_STATUS_SUCCESS)
        return;
#if PS4GBE_DEBUG
    trial = ReadOption(h, L"OptTrial");
    NdisInitUnicodeString(&tn, L"OptTrial");
    NdisZeroMemory(&v, sizeof(v));
    v.ParameterType = NdisParameterInteger;
    if (trial == 2) {
        LOG("options: the last try was never confirmed: options off, OptTrial cleared%s", "");
        v.ParameterData.IntegerData = 0;
        NdisWriteConfiguration((PNDIS_STATUS)&trial, h, &tn, &v);
        NdisCloseConfiguration(h);
        return;
    }
    if (trial == 1) {
        v.ParameterData.IntegerData = 2;
        NdisWriteConfiguration((PNDIS_STATUS)&trial, h, &tn, &v);
    }
#endif
    A->OptRxLoan = ReadOption(h, L"RxLoan");
    A->OptRxCsum = ReadOption(h, L"RxChecksum");
    A->OptTxCsum = ReadOption(h, L"TxChecksum");
    A->OptLso    = ReadOption(h, L"Lso");
    if (A->OptLso)
        A->OptTxCsum = 1;                               // a large send is checksummed by the chip
    NdisCloseConfiguration(h);
    A->CsumRx = A->OptRxCsum != 0;
    A->CsumTx = A->OptTxCsum != 0;
    A->LsoOn  = A->OptLso != 0;
    LOG("options: RxLoan %u RxChecksum %u TxChecksum %u Lso %u", A->OptRxLoan, A->OptRxCsum, A->OptTxCsum, A->OptLso);
}

/* The offload description: what the hardware can do (Hw) or what is switched on now. */
static void FillOffload(PADAPTER A, NDIS_OFFLOAD *O, BOOLEAN Hw)
{
    BOOLEAN rx = Hw ? A->OptRxCsum != 0 : A->CsumRx;
    BOOLEAN tx = Hw ? A->OptTxCsum != 0 : A->CsumTx;
    BOOLEAN lso = Hw ? A->OptLso != 0 : A->LsoOn;

    NdisZeroMemory(O, sizeof(*O));
    O->Header.Type = NDIS_OBJECT_TYPE_OFFLOAD;
    O->Header.Revision = NDIS_OFFLOAD_REVISION_1;
    O->Header.Size = NDIS_SIZEOF_NDIS_OFFLOAD_REVISION_1;
    if (tx) {
        O->Checksum.IPv4Transmit.Encapsulation = NDIS_ENCAPSULATION_IEEE_802_3;
        O->Checksum.IPv4Transmit.IpOptionsSupported = NDIS_OFFLOAD_SUPPORTED;
        O->Checksum.IPv4Transmit.TcpOptionsSupported = NDIS_OFFLOAD_SUPPORTED;
        O->Checksum.IPv4Transmit.TcpChecksum = NDIS_OFFLOAD_SUPPORTED;
        O->Checksum.IPv4Transmit.UdpChecksum = NDIS_OFFLOAD_SUPPORTED;
        O->Checksum.IPv6Transmit.Encapsulation = NDIS_ENCAPSULATION_IEEE_802_3;
        O->Checksum.IPv6Transmit.TcpOptionsSupported = NDIS_OFFLOAD_SUPPORTED;
        O->Checksum.IPv6Transmit.TcpChecksum = NDIS_OFFLOAD_SUPPORTED;
        O->Checksum.IPv6Transmit.UdpChecksum = NDIS_OFFLOAD_SUPPORTED;
    }
    if (rx) {
        O->Checksum.IPv4Receive.Encapsulation = NDIS_ENCAPSULATION_IEEE_802_3;
        O->Checksum.IPv4Receive.IpOptionsSupported = NDIS_OFFLOAD_SUPPORTED;
        O->Checksum.IPv4Receive.TcpOptionsSupported = NDIS_OFFLOAD_SUPPORTED;
        O->Checksum.IPv4Receive.TcpChecksum = NDIS_OFFLOAD_SUPPORTED;
        O->Checksum.IPv4Receive.UdpChecksum = NDIS_OFFLOAD_SUPPORTED;
        O->Checksum.IPv6Receive.Encapsulation = NDIS_ENCAPSULATION_IEEE_802_3;
        O->Checksum.IPv6Receive.TcpOptionsSupported = NDIS_OFFLOAD_SUPPORTED;
        O->Checksum.IPv6Receive.TcpChecksum = NDIS_OFFLOAD_SUPPORTED;
        O->Checksum.IPv6Receive.UdpChecksum = NDIS_OFFLOAD_SUPPORTED;
    }
    if (lso) {
        O->LsoV2.IPv4.Encapsulation = NDIS_ENCAPSULATION_IEEE_802_3;
        O->LsoV2.IPv4.MaxOffLoadSize = LSO_MAX_SIZE;
        O->LsoV2.IPv4.MinSegmentCount = 2;
        O->LsoV2.IPv6.Encapsulation = NDIS_ENCAPSULATION_IEEE_802_3;
        O->LsoV2.IPv6.MaxOffLoadSize = LSO_MAX_SIZE;
        O->LsoV2.IPv6.MinSegmentCount = 2;
        O->LsoV2.IPv6.TcpOptionsSupported = NDIS_OFFLOAD_SUPPORTED;
    }
}

/* OID_TCP_OFFLOAD_PARAMETERS: the stack (or the user) switches offloads; never beyond the options. */
static NDIS_STATUS SetOffload(PADAPTER A, const NDIS_OFFLOAD_PARAMETERS *P, ULONG Len)
{
    NDIS_OFFLOAD            now;
    NDIS_STATUS_INDICATION  si;
    UCHAR                   c;

    if (Len < NDIS_SIZEOF_OFFLOAD_PARAMETERS_REVISION_1)
        return NDIS_STATUS_INVALID_LENGTH;
    c = P->TCPIPv4Checksum != NDIS_OFFLOAD_PARAMETERS_NO_CHANGE ? P->TCPIPv4Checksum : P->UDPIPv4Checksum;
    if (c == NDIS_OFFLOAD_PARAMETERS_NO_CHANGE)
        c = P->TCPIPv6Checksum != NDIS_OFFLOAD_PARAMETERS_NO_CHANGE ? P->TCPIPv6Checksum : P->UDPIPv6Checksum;
    if (c != NDIS_OFFLOAD_PARAMETERS_NO_CHANGE) {
        A->CsumTx = A->OptTxCsum && (c == NDIS_OFFLOAD_PARAMETERS_TX_ENABLED_RX_DISABLED ||
                                     c == NDIS_OFFLOAD_PARAMETERS_TX_RX_ENABLED);
        A->CsumRx = A->OptRxCsum && (c == NDIS_OFFLOAD_PARAMETERS_RX_ENABLED_TX_DISABLED ||
                                     c == NDIS_OFFLOAD_PARAMETERS_TX_RX_ENABLED);
    }
    c = P->LsoV2IPv4 != NDIS_OFFLOAD_PARAMETERS_NO_CHANGE ? P->LsoV2IPv4 : P->LsoV2IPv6;
    if (c != NDIS_OFFLOAD_PARAMETERS_NO_CHANGE)
        A->LsoOn = A->OptLso && c == NDIS_OFFLOAD_PARAMETERS_LSOV2_ENABLED;
    if (!A->CsumTx)
        A->LsoOn = FALSE;

    FillOffload(A, &now, FALSE);
    NdisZeroMemory(&si, sizeof(si));
    si.Header.Type = NDIS_OBJECT_TYPE_STATUS_INDICATION;
    si.Header.Revision = NDIS_STATUS_INDICATION_REVISION_1;
    si.Header.Size = NDIS_SIZEOF_STATUS_INDICATION_REVISION_1;
    si.SourceHandle = A->AdapterHandle;
    si.StatusCode = NDIS_STATUS_TASK_OFFLOAD_CURRENT_CONFIG;
    si.StatusBuffer = &now;
    si.StatusBufferSize = sizeof(now);
    NdisMIndicateStatusEx(A->AdapterHandle, &si);
    return NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS MtsStartAdapter(PADAPTER A, PNDIS_RESOURCE_LIST res);
static void MtsFreeAdapter(PADAPTER A);

/* Baikal MTS backend, M1 observation only. Hardware facts from the
 * Linux MTS2 baseline (meerzulee/linux-psx, 6.18-baikal-mts2) and
 * Gcsman110/ps4-mts-linux-driver's baikal-gbe-register-map.md.
 * M1b: fixed SMI read transactions and the qualified MMD30:0147 restore;
 * no MAC state, glue, PCI configuration or DMA writes are permitted here. */
#define MTS_DIAG_MARKER 0x4D545330UL
#define MTS_BAR_BYTES 0x1000U

enum mts_register {
    MtsSmi = 0x00, MtsMacStatus = 0x04, MtsMacConfig = 0x08,
    MtsControl0C = 0x0c, MtsFilter = 0x10,
    MtsMacHigh = 0x14, MtsMacLow = 0x18,
    MtsConfig30 = 0x30, MtsTxControl = 0x34, MtsRxControl = 0x38,
    MtsTxCurrent = 0x3c, MtsRxCurrent = 0x40,
    MtsTxBase = 0x44, MtsRxBase = 0x48,
    MtsIrqStatus = 0x50, MtsIrqMask = 0x54, MtsConfig74 = 0x74,
    MtsControl78 = 0x78, MtsClock = 0x7c, MtsErrorControl9C = 0x9c,
    MtsConfigAC = 0xac
};

typedef struct _MTS_BASELINE {
    ULONG MacStatus, MacConfig, Filter, TxControl, RxControl, IrqMask;
    ULONG MacHigh, MacLow;
} MTS_BASELINE;

/* These are comparison flags, not approval to start hardware.
 * In particular a zero result does NOT establish DMA or glue ownership. */
static ULONG MtsBaselineIssues(const MTS_BASELINE *s)
{
    ULONG issues = 0;
    if (s->MacStatus == 0xffffffffUL || s->MacConfig == 0xffffffffUL ||
        s->Filter == 0xffffffffUL || s->TxControl == 0xffffffffUL ||
        s->RxControl == 0xffffffffUL || s->IrqMask == 0xffffffffUL ||
        s->MacHigh == 0xffffffffUL || s->MacLow == 0xffffffffUL)
        issues |= 0x01U;
    if (s->TxControl || s->RxControl)
        issues |= 0x02U;
    if ((s->MacStatus & ~0x1dUL) != 0xb00UL ||
        s->MacConfig != 0x0f597c00UL || s->Filter != 0x85UL)
        issues |= 0x04U;
    if (s->IrqMask != 0x1018UL && s->IrqMask != 0x007ffffaUL)
        issues |= 0x08U;
    /* Byte 0 occupies bits 15:8 in the inherited high MAC word. */
    if (((s->MacHigh & 0xffffUL) == 0 && s->MacLow == 0) ||
        (s->MacHigh & 0x0100UL))
        issues |= 0x10U;
    return issues;
}

static ULONG MtsRead32(PUCHAR mapped, enum mts_register reg)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(mapped + reg));
}

/* PHY0 transactions, following the Linux MTS2 SMI protocol.
 * The only MMIO write target is SMI00: W1C completion, Clause 22 reads,
 * the fixed Clause 45 address/read pair and the qualified single zero
 * data write for MMD30 register 0x0147. No MAC/control/IRQ/ring writes or DMA.
 * This probe runs synchronously during miniport initialization, before
 * any timer, other MDIO user or NDIS packet path exists. */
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

static ULONG MtsMdioPhase(PUCHAR mapped, ULONG command, ULONG *value,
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
    raw = *last = MtsRead32(mapped, MtsSmi);
    if (raw == MTS_PHY_UNKNOWN)
        return MtsPhyBusError;
    if (raw & MTS_SMI_BUSY)
        return MtsPhyBusy;

    WRITE_REGISTER_ULONG((volatile ULONG *)(mapped + MtsSmi), MTS_SMI_DONE);
    raw = *last = MtsRead32(mapped, MtsSmi);
    if (raw == MTS_PHY_UNKNOWN || (raw & (MTS_SMI_DONE | MTS_SMI_BUSY)))
        return MtsPhyClearFailed;
    /* Log an attempted write even if completion subsequently times out. */
    if (issued) *issued = 1;
    WRITE_REGISTER_ULONG((volatile ULONG *)(mapped + MtsSmi), command);

    /* Init runs at PASSIVE_LEVEL. No unbounded spins or IRQL elevation.
     * First sample immediately, then up to ten nominal 1 ms sleeps
     * (Windows scheduling can lengthen them). On timeout do not retry
     * or submit any later command. */
    for (ULONG attempt = 0; ; ++attempt) {
        raw = *last = MtsRead32(mapped, MtsSmi);
        if (raw == MTS_PHY_UNKNOWN)
            return MtsPhyBusError;
        if (raw & MTS_SMI_DONE)
            break;
        if (attempt == 10)
            return MtsPhyTimeout;
        NdisMSleep(1000);
    }
    if (raw & MTS_SMI_BUSY)
        return MtsPhyBadCompletion;
    /* The native Clause 45 read uses a second completed data sample. */
    if (command == 0x00001ee0UL) {
        raw = *last = MtsRead32(mapped, MtsSmi);
        if (raw == MTS_PHY_UNKNOWN || !(raw & MTS_SMI_DONE) ||
            (raw & MTS_SMI_BUSY))
            return MtsPhyRereadFailed;
    }
    *value = raw >> 16;
    return MtsPhyOk;
}

static ULONG MtsMdioReadPhase(PUCHAR mapped, ULONG command, ULONG *value,
                             ULONG *last)
{
    return MtsMdioPhase(mapped, command, value, last, 0, NULL);
}

/* M1b, after M1a qualified the exact PHY, page, control and native MMD
 * contents in this same synchronous initialize invocation. Only 0x0010
 * may be changed, to zero; 0 is already restored. Never mask unknown bits
 * or retry a failed write. Use the native address phase again before
 * the write, as in Linux MTS2. This is volatile PHY state, not firmware. */
static ULONG MtsPhyRestore(NDIS_HANDLE h, PUCHAR mapped, ULONG before,
                          ULONG priorBmsr, ULONG priorSmi)
{
    ULONG reason = MtsPhyOk, step = 0, attempted = 0, waits = 0;
    ULONG after = MTS_PHY_UNKNOWN, bmsr1 = MTS_PHY_UNKNOWN, bmsr2 = MTS_PHY_UNKNOWN;
    ULONG raw = priorSmi, scratch, mac = MTS_PHY_UNKNOWN, tx, rx;

    if (before != 0x10U && before != 0U) {
        reason = MtsPhyUnexpectedMmd;
        goto done;
    }
    if (priorBmsr == 0 || priorBmsr >= 0xffffU) {
        reason = MtsPhyInvalidStatus;
        goto done;
    }
    mac = MtsRead32(mapped, MtsMacStatus);
    if ((mac & ~0x1dUL) != 0xb00UL ||
        MtsRead32(mapped, MtsTxControl) || MtsRead32(mapped, MtsRxControl)) {
        reason = MtsPhyUnsafeBaseline;
        goto done;
    }

#define MTS_RESTORE_READ(number, command, destination) do { \
        step = (number); \
        reason = MtsMdioReadPhase(mapped, (command), &(destination), &raw); \
        if (reason != MtsPhyOk) goto done; \
    } while (0)
    if (before == 0x10U) {
        MTS_RESTORE_READ(1, 0x01471e20UL, scratch);
        step = 2;
        /* Only this call has permission to write PHY data. No write if
         * the engine controls changed since the initial qualification. */
        if (MtsRead32(mapped, MtsTxControl) || MtsRead32(mapped, MtsRxControl)) {
            reason = MtsPhyUnsafeBaseline;
            goto done;
        }
        reason = MtsMdioPhase(mapped, 0x00001e60UL, &scratch, &raw, 1, &attempted);
        if (reason != MtsPhyOk)
            goto done;
    }
    MTS_RESTORE_READ(3, 0x01471e20UL, scratch);
    MTS_RESTORE_READ(4, 0x00001ee0UL, after);
    if (after != 0) {
        reason = MtsPhyRestoreMismatch;
        goto done;
    }
    /* Carrier may be delayed or absent (unplugged cable). Wait at most
     * twenty nominal 50 ms sleeps, never retry the PHY setting. */
    step = 5;
    for (;;) {
        mac = MtsRead32(mapped, MtsMacStatus);
        if (mac == MTS_PHY_UNKNOWN) {
            reason = MtsPhyBusError;
            goto done;
        }
        if ((mac & 1U) || waits == 20)
            break;
        NdisMSleep(50000);
        ++waits;
    }
    MTS_RESTORE_READ(6, 0x4100UL, bmsr1);
    MTS_RESTORE_READ(7, 0x4100UL, bmsr2);
    if (bmsr2 == 0 || bmsr2 >= 0xffffU)
        reason = MtsPhyInvalidStatus;
    mac = MtsRead32(mapped, MtsMacStatus);
    if ((mac & ~0x1dUL) != 0xb00UL && reason == MtsPhyOk)
        reason = MtsPhyUnsafeBaseline;
#undef MTS_RESTORE_READ
done:
    tx = MtsRead32(mapped, MtsTxControl);
    rx = MtsRead32(mapped, MtsRxControl);
    if ((tx || rx) && reason == MtsPhyOk)
        reason = MtsPhyUnsafeBaseline;
    NdisWriteErrorLogEntry(h, NDIS_ERROR_CODE_UNSUPPORTED_CONFIGURATION, 9,
        MTS_DIAG_MARKER, (ULONG)16, reason, step, before, after, attempted, mac, waits);
    NdisWriteErrorLogEntry(h, NDIS_ERROR_CODE_UNSUPPORTED_CONFIGURATION, 9,
        MTS_DIAG_MARKER, (ULONG)17, reason, bmsr1, bmsr2, raw, tx, rx, mac);
    return reason;
}

static ULONG MtsPhyProbe(NDIS_HANDLE h, PUCHAR mapped, const MTS_BASELINE *s,
                        ULONGLONG barAddress, ULONG pciCommand, ULONG pciClass,
                        ULONG clock, ULONG smi)
{
    ULONG id2 = MTS_PHY_UNKNOWN, id3 = MTS_PHY_UNKNOWN;
    ULONG page = MTS_PHY_UNKNOWN, bmcr = MTS_PHY_UNKNOWN;
    ULONG mmd = MTS_PHY_UNKNOWN, bmsr1 = MTS_PHY_UNKNOWN, bmsr2 = MTS_PHY_UNKNOWN;
    ULONG scratch, raw = smi, step = 0, reason, macAfter = s->MacStatus;

    /* Only the hardware-backed CUH-2002B baseline is eligible:
     * exact BAR, configuration, idle mask, ring controls and 25 MHz clock.
     * A previously observed zero glue gate is not a live DMA contract;
     * this step does not touch the glue device or enable either engine. */
    if (barAddress != 0xc2000000ULL || (pciCommand & 0xffffU) != 0x0546U ||
        pciClass != 0x08800100U || clock != 0x017d7840U ||
        MtsBaselineIssues(s) || s->IrqMask != 0x1018U) {
        reason = MtsPhyUnsafeBaseline;
        goto done;
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        reason = MtsPhyWrongIrql;
        goto done;
    }
    /* Recheck controls immediately before the first SMI write. */
    if (MtsRead32(mapped, MtsTxControl) || MtsRead32(mapped, MtsRxControl)) {
        reason = MtsPhyUnsafeBaseline;
        goto done;
    }

#define MTS_PHY_PHASE(number, command, destination) do { \
        step = (number); \
        reason = MtsMdioReadPhase(mapped, (command), &(destination), &raw); \
        if (reason != MtsPhyOk) goto done; \
    } while (0)
    MTS_PHY_PHASE(1, 0x4200UL, id2);
    MTS_PHY_PHASE(2, 0x4300UL, id3);
    if (id2 != 0x03a2U || id3 != 0x9441U) {
        reason = MtsPhyUnknownId;
        goto done;
    }
    MTS_PHY_PHASE(3, 0x5f00UL, page);
    MTS_PHY_PHASE(4, 0x4000UL, bmcr);
    if (page != 0 || bmcr != 0x1040U) {
        reason = MtsPhyUnexpectedPageOrControl;
        goto done;
    }
    MTS_PHY_PHASE(5, 0x01471e20UL, scratch);
    MTS_PHY_PHASE(6, 0x00001ee0UL, mmd);
    MTS_PHY_PHASE(7, 0x4100UL, bmsr1);
    MTS_PHY_PHASE(8, 0x4100UL, bmsr2);
    macAfter = MtsRead32(mapped, MtsMacStatus);
#undef MTS_PHY_PHASE
done:
    /* 0xffffffff means not sampled; 16-bit 0xffff is a real bus sample. */
    NdisWriteErrorLogEntry(h, NDIS_ERROR_CODE_UNSUPPORTED_CONFIGURATION, 9,
        MTS_DIAG_MARKER, (ULONG)14, reason, step, id2, id3, page, bmcr, raw);
    NdisWriteErrorLogEntry(h, NDIS_ERROR_CODE_UNSUPPORTED_CONFIGURATION, 9,
        MTS_DIAG_MARKER, (ULONG)15, reason, step, mmd, bmsr1, bmsr2, macAfter, raw);
    if (reason == MtsPhyOk)
        return MtsPhyRestore(h, mapped, mmd, bmsr2, raw);
    return reason;
}

/* M2a: NDIS common-buffer allocation qualification. Sizes follow the
 * current Linux MTS2 contract (256 slots of 16 bytes in 16 KiB-aligned
 * ring extents; 256 x 0x600 byte contiguous packet pools).
 * The returned address is the NIC logical address, NOT MmGetPhysicalAddress.
 * M2b initializes and verifies the unpublished MTS descriptors in CPU memory.
 * M3a retains qualified buffers only for the disconnected NDIS lifetime.
 * No DMA address is written into any hardware register.
 * The extra alignment room is part of the original allocation and is
 * always freed using the original virtual/logical address and length. */
#define MTS_DMA_RING_BYTES 0x4000U
#define MTS_DMA_POOL_BYTES 0x60000U
#define MTS_DMA_BUFFER_BYTES 0x600U
#define MTS_DMA_EXTENTS 4U
#define MTS_DMA_SLOTS 256U
#define MTS_DESC_COWN 0x80000000U
#define MTS_DESC_EOR  0x40000000U
#define MTS_DESC_TX_SENTINEL 0xffff0000U

typedef struct _MTS_DESCRIPTOR {
    ULONG Word[4];
} MTS_DESCRIPTOR;
/* Fixed layout on the x86-64 little-endian target. */
typedef char MtsDescriptorSizeCheck[(sizeof(MTS_DESCRIPTOR) == 16) ? 1 : -1];

typedef struct _MTS_DMA_EXTENT {
    PVOID Cpu;
    NDIS_PHYSICAL_ADDRESS Raw;
    ULONG RawLength, UsableLength, Alignment;
    ULONGLONG Logical;
} MTS_DMA_EXTENT;

typedef struct _MTS_DMA_STATE {
    MTS_DMA_EXTENT Extent[MTS_DMA_EXTENTS];
    NDIS_HANDLE Dma;
} MTS_DMA_STATE;

enum mts_dma_result {
    MtsDmaOk = 0, MtsDmaPrecondition = 1, MtsDmaRegisterFailed = 2,
    MtsDmaBadAlignment = 3, MtsDmaAllocFailed = 4, MtsDmaRange = 5,
    MtsDmaFit = 6, MtsDmaOverlap = 7, MtsDmaInheritedOverlap = 8,
    MtsDmaStateChanged = 9, MtsDmaDescriptorMismatch = 10
};

static int MtsDmaRangeValid(ULONGLONG base, ULONG length)
{
    return base != 0 && length != 0 && base <= 0xffffffffULL &&
           (ULONGLONG)(length - 1U) <= 0xffffffffULL - base;
}

/* Call only on validated nonempty extents. */
static int MtsDmaOverlapRange(ULONGLONG a, ULONG aLength, ULONGLONG b, ULONG bLength)
{
    return a <= b + bLength - 1U && b <= a + aLength - 1U;
}

static ULONG MtsDmaPlan(MTS_DMA_EXTENT *m, const MTS_DMA_EXTENT *previous,
                        ULONG count, ULONG inheritedTx, ULONG inheritedRx, ULONG cpuAlignment)
{
    ULONGLONG raw = (ULONGLONG)m->Raw.QuadPart, aligned, offset;
    m->Logical = 0;
    if (!m->Cpu)
        return MtsDmaAllocFailed;
    if (!MtsDmaRangeValid(raw, m->RawLength))
        return MtsDmaRange;
    if (!m->Alignment || (m->Alignment & (m->Alignment - 1U)) ||
        !cpuAlignment || (cpuAlignment & (cpuAlignment - 1U)))
        return MtsDmaBadAlignment;
    aligned = (raw + m->Alignment - 1U) & ~((ULONGLONG)m->Alignment - 1U);
    offset = aligned - raw;
    if (!MtsDmaRangeValid(aligned, m->UsableLength) || offset > m->RawLength ||
        m->UsableLength > m->RawLength - offset)
        return MtsDmaFit;
    if (((ULONG_PTR)m->Cpu + (ULONG_PTR)offset) & (cpuAlignment - 1U))
        return MtsDmaBadAlignment;
    if (MtsDmaOverlapRange(raw, m->RawLength, inheritedTx, MTS_DMA_RING_BYTES) ||
        MtsDmaOverlapRange(raw, m->RawLength, inheritedRx, MTS_DMA_RING_BYTES))
        return MtsDmaInheritedOverlap;
    for (ULONG i = 0; i < count; ++i)
        if (MtsDmaOverlapRange(raw, m->RawLength,
                               (ULONGLONG)previous[i].Raw.QuadPart, previous[i].RawLength))
            return MtsDmaOverlap;
    m->Logical = aligned;
    return MtsDmaOk;
}

/* Separate descriptor construction from verification so the same layout can
 * be reused by a future, lifetime-qualified NDIS packet path. The Linux
 * MTS2 reference (GPL-2.0-only) documents the ownership/EOR/size encoding.
 * Call only after all four extents passed MtsDmaPlan; these pointers are
 * entirely CPU-private, and logically aligned within their raw allocation. */
static PUCHAR MtsDmaCpu(const MTS_DMA_EXTENT *e)
{
    return (PUCHAR)e->Cpu + (ULONG_PTR)(e->Logical - (ULONGLONG)e->Raw.QuadPart);
}

static void MtsPrepareDescriptors(const MTS_DMA_EXTENT *m)
{
    MTS_DESCRIPTOR *tx = (MTS_DESCRIPTOR *)MtsDmaCpu(&m[0]);
    MTS_DESCRIPTOR *rx = (MTS_DESCRIPTOR *)MtsDmaCpu(&m[1]);
    for (ULONG i = 0; i < MTS_DMA_EXTENTS; ++i)
        NdisZeroMemory(MtsDmaCpu(&m[i]), m[i].UsableLength);

    for (ULONG i = 0; i < MTS_DMA_SLOTS; ++i) {
        ULONG eor = i == MTS_DMA_SLOTS - 1U ? MTS_DESC_EOR : 0U;
        tx[i].Word[0] = MTS_DESC_COWN | eor;
        tx[i].Word[2] = MTS_DESC_TX_SENTINEL;
        rx[i].Word[1] = (ULONG)(m[3].Logical + i * MTS_DMA_BUFFER_BYTES);
        rx[i].Word[0] = MTS_DMA_BUFFER_BYTES | eor;
    }
    KeMemoryBarrier();
}

/* Count verified descriptors and check all remaining bytes of ring and
 * packet storage. Volatile reads force a CPU readback, not a DMA test.
 * No hardware can see the RX-ready ownership bits in these buffers. */
static ULONG MtsVerifyDescriptors(const MTS_DMA_EXTENT *m,
                                  ULONG *txCount, ULONG *rxCount, ULONG *zeroBytes)
{
    const volatile MTS_DESCRIPTOR *tx = (const volatile MTS_DESCRIPTOR *)MtsDmaCpu(&m[0]);
    const volatile MTS_DESCRIPTOR *rx = (const volatile MTS_DESCRIPTOR *)MtsDmaCpu(&m[1]);
    *txCount = *rxCount = *zeroBytes = 0;
    for (ULONG i = 0; i < MTS_DMA_SLOTS; ++i) {
        ULONG eor = i == MTS_DMA_SLOTS - 1U ? MTS_DESC_EOR : 0U;
        if (tx[i].Word[0] != (MTS_DESC_COWN | eor) || tx[i].Word[1] ||
            tx[i].Word[2] != MTS_DESC_TX_SENTINEL || tx[i].Word[3])
            return MtsDmaDescriptorMismatch;
        ++*txCount;
        if (rx[i].Word[0] != (MTS_DMA_BUFFER_BYTES | eor) ||
            rx[i].Word[1] != (ULONG)(m[3].Logical + i * MTS_DMA_BUFFER_BYTES) ||
            rx[i].Word[2] || rx[i].Word[3])
            return MtsDmaDescriptorMismatch;
        ++*rxCount;
    }
    for (ULONG i = 0; i < MTS_DMA_EXTENTS; ++i) {
        const volatile UCHAR *p = MtsDmaCpu(&m[i]);
        ULONG first = i < 2 ? MTS_DMA_SLOTS * (ULONG)sizeof(MTS_DESCRIPTOR) : 0;
        for (ULONG j = first; j < m[i].UsableLength; ++j) {
            if (p[j]) return MtsDmaDescriptorMismatch;
            ++*zeroBytes;
        }
    }
    return MtsDmaOk;
}

/* Packet core following Linux MTS2's four-DWORD descriptors. This build
 * only executes it on unpublished buffers; no hardware sees ownership. */
#define MTS_DESC_FS 0x20000000U
#define MTS_DESC_LS 0x10000000U
#define MTS_RX_BAD_FLAGS (0x01000000U | 0x02000000U | 0x00100000U)
#define MTS_FRAME_MIN 14U
#define MTS_FRAME_MAX 1514U
#define MTS_FRAME_PAD 60U

typedef struct _MTS_TX_QUEUE {
    ULONG Head, Tail, Count;
    ULONG Length[MTS_DMA_SLOTS];
} MTS_TX_QUEUE;

static ULONG MtsNextSlot(ULONG slot)
{
    return (slot + 1U) & (MTS_DMA_SLOTS - 1U);
}

static int MtsFrameSupported(const UCHAR *frame, ULONG n)
{
    if (!frame || n < MTS_FRAME_MIN || n > MTS_FRAME_MAX) return 0;
    if ((frame[12] == 0x81 && frame[13] == 0) ||
        (frame[12] == 0x88 && frame[13] == 0xa8)) return 0;
    return 1;
}

/* -1: unexpected ledger/descriptor; 0: no room/invalid frame;
 * 1: prepared. Ownership changes last, after a coherent barrier.
 * Future live caller must serialize TX publication/reclaim. */
static int MtsTxPrepare(const MTS_DMA_EXTENT *m, MTS_TX_QUEUE *q,
                        const UCHAR *frame, ULONG n)
{
    ULONG slot = q->Head, size, eor, word0;
    volatile MTS_DESCRIPTOR *ring = (volatile MTS_DESCRIPTOR *)MtsDmaCpu(&m[0]);
    volatile MTS_DESCRIPTOR *d;
    PUCHAR buf;
    if (slot >= MTS_DMA_SLOTS || q->Tail >= MTS_DMA_SLOTS || q->Count > MTS_DMA_SLOTS)
        return -1;
    if (!MtsFrameSupported(frame, n) || q->Count == MTS_DMA_SLOTS) return 0;
    if (q->Length[slot]) return -1;
    eor = slot == MTS_DMA_SLOTS - 1U ? MTS_DESC_EOR : 0;
    d = &ring[slot];
    if (d->Word[0] != (MTS_DESC_COWN | eor) || d->Word[2] != MTS_DESC_TX_SENTINEL)
        return -1;
    size = n < MTS_FRAME_PAD ? MTS_FRAME_PAD : n;
    buf = MtsDmaCpu(&m[2]) + slot * MTS_DMA_BUFFER_BYTES;
    for (ULONG i = 0; i < n; ++i) buf[i] = frame[i];
    for (ULONG i = n; i < size; ++i) buf[i] = 0;
    d->Word[1] = (ULONG)(m[2].Logical + slot * MTS_DMA_BUFFER_BYTES);
    d->Word[2] = d->Word[3] = 0;
    word0 = MTS_DESC_COWN | eor | MTS_DESC_FS | MTS_DESC_LS | size;
    d->Word[0] = word0;
    q->Length[slot] = size;
    q->Head = MtsNextSlot(slot);
    ++q->Count;
    KeMemoryBarrier();
    d->Word[0] = word0 & ~MTS_DESC_COWN;
    return 1;
}

static int MtsTxRetire(const MTS_DMA_EXTENT *m, MTS_TX_QUEUE *q, ULONG *length)
{
    ULONG slot = q->Tail, eor;
    volatile MTS_DESCRIPTOR *ring = (volatile MTS_DESCRIPTOR *)MtsDmaCpu(&m[0]);
    volatile MTS_DESCRIPTOR *d;
    *length = 0;
    if (q->Head >= MTS_DMA_SLOTS || slot >= MTS_DMA_SLOTS || q->Count > MTS_DMA_SLOTS)
        return -1;
    if (!q->Count) return 0;
    if (!q->Length[slot]) return -1;
    d = &ring[slot];
    if (!(d->Word[0] & MTS_DESC_COWN)) return 0;
    KeMemoryBarrier();
    if (d->Word[2] >= MTS_DESC_TX_SENTINEL) return 0;
    if (d->Word[1] != (ULONG)(m[2].Logical + slot * MTS_DMA_BUFFER_BYTES))
        return -1;
    *length = q->Length[slot];
    eor = slot == MTS_DMA_SLOTS - 1U ? MTS_DESC_EOR : 0;
    d->Word[1] = d->Word[3] = 0;
    d->Word[2] = MTS_DESC_TX_SENTINEL;
    d->Word[0] = MTS_DESC_COWN | eor;
    q->Length[slot] = 0;
    q->Tail = MtsNextSlot(slot);
    --q->Count;
    return 1;
}

/* 0=no packet, 1=independent frame copy, 2=invalid frame recycled,
 * -1=bad descriptor address/index, no recycle. Never dereference
 * a virtual/physical address supplied in a device descriptor. */
static int MtsRxTake(const MTS_DMA_EXTENT *m, ULONG *tail,
                     PUCHAR copy, ULONG capacity, ULONG *length)
{
    ULONG slot = *tail, raw, bytes, eor, expected;
    volatile MTS_DESCRIPTOR *ring = (volatile MTS_DESCRIPTOR *)MtsDmaCpu(&m[1]);
    volatile MTS_DESCRIPTOR *d;
    PUCHAR buf;
    int result = 2;
    *length = 0;
    if (slot >= MTS_DMA_SLOTS) return -1;
    d = &ring[slot];
    raw = d->Word[0];
    if (!(raw & MTS_DESC_COWN)) return 0;
    KeMemoryBarrier();
    expected = (ULONG)(m[3].Logical + slot * MTS_DMA_BUFFER_BYTES);
    if (d->Word[1] != expected) return -1;
    buf = MtsDmaCpu(&m[3]) + slot * MTS_DMA_BUFFER_BYTES;
    bytes = raw & 0x7ffU;
    if ((raw & (MTS_DESC_FS | MTS_DESC_LS)) == (MTS_DESC_FS | MTS_DESC_LS) &&
        !(raw & MTS_RX_BAD_FLAGS) && bytes <= capacity && MtsFrameSupported(buf, bytes)) {
        for (ULONG i = 0; i < bytes; ++i) copy[i] = buf[i];
        *length = bytes;
        result = 1;
    }
    eor = slot == MTS_DMA_SLOTS - 1U ? MTS_DESC_EOR : 0;
    d->Word[0] = MTS_DESC_COWN | MTS_DMA_BUFFER_BYTES | eor;
    d->Word[1] = expected;
    KeMemoryBarrier();
    d->Word[0] = MTS_DMA_BUFFER_BYTES | eor;
    *tail = MtsNextSlot(slot);
    return result;
}

/* CPU simulation only. Verify ring full/wrap, completion, RX copy/drop,
 * and restore every byte to the qualified initial state. */
static ULONG MtsPacketSelfTest(NDIS_HANDLE h, MTS_DMA_STATE *held)
{
    MTS_DMA_EXTENT *m = held->Extent;
    MTS_TX_QUEUE q = {0};
    UCHAR frame[60] = {0}, copy[60];
    volatile MTS_DESCRIPTOR *tx = (volatile MTS_DESCRIPTOR *)MtsDmaCpu(&m[0]);
    volatile MTS_DESCRIPTOR *rx = (volatile MTS_DESCRIPTOR *)MtsDmaCpu(&m[1]);
    ULONG sent = 0, retired = 0, accepted = 0, dropped = 0, full = 0, length, tail = 0;
    ULONG tc, rc, zeros, verified, reason = 1;
    frame[0] = 2; frame[6] = 2; frame[12] = 0x08;
    for (ULONG i = 0; i < MTS_DMA_SLOTS; ++i) {
        if (MtsTxPrepare(m, &q, frame, 14) != 1) goto restore;
        ++sent;
    }
    if (MtsTxPrepare(m, &q, frame, 14) != 0) goto restore;
    full = 1;
    if (MtsTxRetire(m, &q, &length) != 0) goto restore;
    for (ULONG i = 0; i < MTS_DMA_SLOTS; ++i) {
        /* Inject completion in CPU-only buffers. */
        tx[i].Word[2] = 0;
        tx[i].Word[0] |= MTS_DESC_COWN;
        if (MtsTxRetire(m, &q, &length) != 1 || length != 60) goto restore;
        ++retired;
    }
    if (q.Count || q.Head || q.Tail || MtsTxPrepare(m, &q, frame, 60) != 1) goto restore;
    ++sent;
    tx[0].Word[2] = 0; tx[0].Word[0] |= MTS_DESC_COWN;
    if (MtsTxRetire(m, &q, &length) != 1) goto restore;
    ++retired;
    for (ULONG i = 0; i < MTS_DMA_SLOTS; ++i) {
        PUCHAR buf = MtsDmaCpu(&m[3]) + i * MTS_DMA_BUFFER_BYTES;
        for (ULONG j = 0; j < sizeof(frame); ++j) buf[j] = frame[j];
        rx[i].Word[0] = MTS_DESC_COWN | MTS_DESC_FS | MTS_DESC_LS | 60 |
            (i == MTS_DMA_SLOTS - 1U ? MTS_DESC_EOR : 0) |
            ((i & 1U) ? 0x01000000U : 0);
        int result = MtsRxTake(m, &tail, copy, sizeof(copy), &length);
        if (i & 1U) {
            if (result != 2 || length) goto restore;
            ++dropped;
        } else {
            if (result != 1 || length != sizeof(frame)) goto restore;
            for (ULONG j = 0; j < sizeof(frame); ++j)
                if (copy[j] != frame[j]) goto restore;
            ++accepted;
        }
    }
    if (tail || MtsRxTake(m, &tail, copy, sizeof(copy), &length) != 0) goto restore;
    reason = 0;
restore:
    MtsPrepareDescriptors(m);
    verified = MtsVerifyDescriptors(m, &tc, &rc, &zeros) == MtsDmaOk &&
        tc == MTS_DMA_SLOTS && rc == MTS_DMA_SLOTS && zeros == 0xc6000U;
    if (!verified) reason = 2;
    NdisWriteErrorLogEntry(h, NDIS_ERROR_CODE_UNSUPPORTED_CONFIGURATION, 9,
        MTS_DIAG_MARKER, (ULONG)29, reason, sent, retired, accepted, dropped, full, verified);
    return reason;
}

/* Required callback for SG registration; no NBL/SG operation is ever
 * submitted by this probe. NDIS cannot invoke it for any requested work. */
static MINIPORT_PROCESS_SG_LIST MtsDmaProbeSgComplete;
static VOID MtsDmaProbeSgComplete(PDEVICE_OBJECT device, PVOID reserved,
                                PSCATTER_GATHER_LIST list, PVOID context)
{
    UNREFERENCED_PARAMETER(device);
    UNREFERENCED_PARAMETER(reserved);
    UNREFERENCED_PARAMETER(list);
    UNREFERENCED_PARAMETER(context);
}

/* Only used for buffers that were never published to the NIC. */
static ULONG MtsFreeUnpublishedDma(NDIS_HANDLE h, MTS_DMA_EXTENT *m, NDIS_HANDLE dma)
{
    ULONG freed = 0;
    for (ULONG i = MTS_DMA_EXTENTS; i != 0; --i) {
        MTS_DMA_EXTENT *e = &m[i - 1U];
        if (e->Cpu) {
            NdisMFreeSharedMemory(h, e->RawLength, TRUE, e->Cpu, e->Raw);
            e->Cpu = NULL;
            ++freed;
        }
    }
    if (dma) NdisMDeregisterScatterGatherDma(dma);
    return freed;
}

static ULONG MtsDmaProbe(NDIS_HANDLE h, PUCHAR mapped, ULONG phyResult,
                         ULONG txBase, ULONG rxBase, MTS_DMA_STATE *held)
{
    MTS_DMA_EXTENT m[MTS_DMA_EXTENTS] = {0};
    NDIS_SG_DMA_DESCRIPTION desc = {0};
    NDIS_HANDLE dma = NULL;
    NDIS_STATUS status = NDIS_STATUS_NOT_SUPPORTED;
    ULONG reason = MtsDmaPrecondition, alignment = 0, allocated = 0, freed = 0;
    ULONG total = 0, txCtrl, rxCtrl, txAfter, rxAfter;

    /* Test only the measured idle hardware layout and a successful PHY
     * restore/qualification. The inherited rings are NEVER accessed. */
    if (phyResult != MtsPhyOk || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        txBase != 0x10000000U || rxBase != 0x10004000U ||
        MtsRead32(mapped, MtsTxBase) != txBase ||
        MtsRead32(mapped, MtsRxBase) != rxBase ||
        MtsRead32(mapped, MtsTxControl) || MtsRead32(mapped, MtsRxControl) ||
        MtsRead32(mapped, MtsIrqMask) != 0x1018U)
        goto done;

    desc.Header.Type = NDIS_OBJECT_TYPE_SG_DMA_DESCRIPTION;
    desc.Header.Revision = NDIS_SG_DMA_DESCRIPTION_REVISION_1;
    desc.Header.Size = NDIS_SIZEOF_SG_DMA_DESCRIPTION_REVISION_1;
    desc.Flags = 0; /* 32-bit DMA only. No 64-bit flag. */
    desc.MaximumPhysicalMapping = MTS_DMA_BUFFER_BYTES;
    desc.ProcessSGListHandler = MtsDmaProbeSgComplete;
    /* No async allocation is requested, hence no completion callback. */
    status = NdisMRegisterScatterGatherDma(h, &desc, &dma);
    if (status != NDIS_STATUS_SUCCESS || !dma) {
        reason = MtsDmaRegisterFailed;
        dma = NULL;
        goto done;
    }
    alignment = NdisMGetDmaAlignment(h);
    if (!alignment || (alignment & (alignment - 1U)) ||
        MTS_DMA_BUFFER_BYTES % alignment) {
        reason = MtsDmaBadAlignment;
        goto done;
    }
    reason = MtsDmaOk;
    for (ULONG i = 0; i < MTS_DMA_EXTENTS; ++i) {
        MTS_DMA_EXTENT *e = &m[i];
        e->Alignment = i < 2 ? MTS_DMA_RING_BYTES : 0x1000U;
        e->UsableLength = i < 2 ? MTS_DMA_RING_BYTES : MTS_DMA_POOL_BYTES;
        e->RawLength = e->UsableLength + e->Alignment;
        NdisMAllocateSharedMemory(h, e->RawLength, TRUE, &e->Cpu, &e->Raw);
        if (e->Cpu) {
            ++allocated;
            total += e->RawLength;
        }
        reason = MtsDmaPlan(e, m, i, txBase, rxBase,
                            alignment < sizeof(ULONG) ? (ULONG)sizeof(ULONG) : alignment);
        NdisWriteErrorLogEntry(h, NDIS_ERROR_CODE_UNSUPPORTED_CONFIGURATION, 9,
            MTS_DIAG_MARKER, (ULONG)19, i, reason, e->Raw.LowPart,
            (ULONG)e->Raw.HighPart, e->RawLength, (ULONG)e->Logical, e->UsableLength);
        if (reason != MtsDmaOk)
            break;
    }
    if (reason == MtsDmaOk) {
        ULONG txCount, rxCount, zeroBytes;
        MtsPrepareDescriptors(m);
        reason = MtsVerifyDescriptors(m, &txCount, &rxCount, &zeroBytes);
        NdisWriteErrorLogEntry(h, NDIS_ERROR_CODE_UNSUPPORTED_CONFIGURATION, 9,
            MTS_DIAG_MARKER, (ULONG)21, reason, txCount, rxCount, zeroBytes,
            (ULONG)m[0].Logical, (ULONG)m[1].Logical, (ULONG)m[3].Logical);
    }

done:
    /* M3a can retain an unpublished generation through the NDIS lifetime.
     * Failure and observation-only callers still free the original extents. */
    if (!held || reason != MtsDmaOk) {
        freed = MtsFreeUnpublishedDma(h, m, dma);
        dma = NULL;
    }
    txCtrl = MtsRead32(mapped, MtsTxControl);
    rxCtrl = MtsRead32(mapped, MtsRxControl);
    txAfter = MtsRead32(mapped, MtsTxBase);
    rxAfter = MtsRead32(mapped, MtsRxBase);
    if (reason == MtsDmaOk &&
        (txCtrl || rxCtrl || txAfter != txBase || rxAfter != rxBase))
        reason = MtsDmaStateChanged;
    if (held && reason == MtsDmaOk) {
        for (ULONG i = 0; i < MTS_DMA_EXTENTS; ++i)
            held->Extent[i] = m[i];
        held->Dma = dma;
    } else if (dma) {
        freed = MtsFreeUnpublishedDma(h, m, dma);
    }
    NdisWriteErrorLogEntry(h, NDIS_ERROR_CODE_UNSUPPORTED_CONFIGURATION, 9,
        MTS_DIAG_MARKER, (ULONG)18, reason, (ULONG)status, desc.ScatterGatherListSize,
        alignment, allocated, freed, total);
    NdisWriteErrorLogEntry(h, NDIS_ERROR_CODE_UNSUPPORTED_CONFIGURATION, 9,
        MTS_DIAG_MARKER, (ULONG)20, reason, txBase, rxBase, txAfter, rxAfter, txCtrl, rxCtrl);
    return reason;
}

/* Read-only standard PCI capability inventory. Only read through NDIS,
 * never write PCI command, MSI or FLR bits owned by the bus driver. A
 * reported FLR capability is evidence for further reset-interface work,
 * not permission to publish DMA or proof of drain. */
enum mts_cap_result {
    MtsCapsOk = 0, MtsCapsNoList = 1, MtsCapsReadFailed = 2,
    MtsCapsWrongHeader = 3, MtsCapsMalformed = 4, MtsCapsNoPcie = 5
};

static int MtsReadConfigDword(NDIS_HANDLE h, ULONG off, ULONG *v)
{
    *v = 0xffffffffU;
    return off <= 0xfcU && !(off & 3U) &&
        NdisMGetBusData(h, PCI_WHICHSPACE_CONFIG, off, v, sizeof(*v)) == sizeof(*v) &&
        *v != 0xffffffffU;
}

static ULONG MtsPciCapabilities(NDIS_HANDLE h, ULONG pciCommand)
{
    ULONG reason = MtsCapsReadFailed, count = 0, off, data, id;
    ULONG pcie = 0, pcieHeader = 0, devCaps = 0xffffffffU, devCtrlStatus = 0xffffffffU;
    ULONG irqFlags = 0;
    ULONGLONG seen = 0;

    if (!(pciCommand & 0x00100000U)) {
        reason = MtsCapsNoList;
        goto done;
    }
    if (!MtsReadConfigDword(h, 0x0c, &data)) goto done;
    if ((data >> 16) & 0x7fU) {
        reason = MtsCapsWrongHeader; /* only type 0 endpoint layout */
        goto done;
    }
    if (!MtsReadConfigDword(h, 0x34, &data)) goto done;
    off = data & 0xffU;
    if (!off) {
        reason = MtsCapsMalformed;
        goto done;
    }
    while (off) {
        reason = MtsCapsMalformed;
        if (off < 0x40U || off > 0xfcU || (off & 3U) ||
            (seen & (1ULL << (off / 4U)))) goto done;
        seen |= 1ULL << (off / 4U);
        reason = MtsCapsReadFailed;
        if (!MtsReadConfigDword(h, off, &data)) goto done;
        ++count;
        id = data & 0xffU;
        reason = MtsCapsMalformed;
        if (!id || id == 0xffU) goto done;
        if (id == 0x10U) {
            ULONG next = (data >> 8) & 0xffU;
            if (pcie || off > 0xf4U || (next > off && next <= off + 8U) ||
                !((data >> 16) & 0xfU)) goto done;
            /* Mark the two PCIe device DWORDs too; a later/earlier
             * capability header cannot alias either of them. */
            ULONGLONG deviceWords = 6ULL << (off / 4U);
            if (seen & deviceWords) goto done;
            seen |= deviceWords;
            pcie = off;
            pcieHeader = data;
            reason = MtsCapsReadFailed;
            if (!MtsReadConfigDword(h, off + 4U, &devCaps) ||
                !MtsReadConfigDword(h, off + 8U, &devCtrlStatus)) goto done;
        } else if (id == 5U) {
            if (irqFlags & 1U) goto done;
            irqFlags |= 1U | ((data & 0x00010000U) ? 2U : 0U);
        } else if (id == 0x11U) {
            if (irqFlags & 4U) goto done;
            irqFlags |= 4U | ((data & 0x80000000U) ? 8U : 0U);
        }
        off = (data >> 8) & 0xffU;
    }
    reason = pcie ? MtsCapsOk : MtsCapsNoPcie;
done:
    NdisWriteErrorLogEntry(h, NDIS_ERROR_CODE_UNSUPPORTED_CONFIGURATION, 9,
        MTS_DIAG_MARKER, (ULONG)22, reason, count, pcie, pcieHeader,
        devCaps, devCtrlStatus, irqFlags);
    return reason == MtsCapsOk ? pcie : 0;
}

/* Qualify Linux MTS2's stop acknowledgement on the already-idle
 * inherited layout only, after a live gate sample. No new ring base,
 * DMA address, start bit or IRQ acknowledgement. Restore exactly the
 * inherited mask on success. This is NOT proof of draining active DMA. */
static ULONG MtsIdleStopProbe(NDIS_HANDLE h, PUCHAR mapped, ULONG txBase, ULONG rxBase)
{
    ULONG reason = 1, tx = 0xffffffffU, rx = 0xffffffffU, before = 0xffffffffU;
    ULONG mask = 0xffffffffU, txCurrent, rxCurrent, txStable = 0, rxStable = 0;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) goto done;
    tx = MtsRead32(mapped, MtsTxControl);
    rx = MtsRead32(mapped, MtsRxControl);
    before = mask = MtsRead32(mapped, MtsIrqMask);
    txCurrent = MtsRead32(mapped, MtsTxCurrent);
    rxCurrent = MtsRead32(mapped, MtsRxCurrent);
    if (tx || rx || mask != 0x1018U || txBase != 0x10000000U || rxBase != 0x10004000U ||
        MtsRead32(mapped, MtsTxBase) != txBase || MtsRead32(mapped, MtsRxBase) != rxBase ||
        txCurrent < txBase || txCurrent >= txBase + MTS_DMA_RING_BYTES ||
        rxCurrent < rxBase || rxCurrent >= rxBase + MTS_DMA_RING_BYTES ||
        (txCurrent & 15U) || (rxCurrent & 15U)) goto done;

    WRITE_REGISTER_ULONG((volatile ULONG *)(mapped + MtsIrqMask), 0x007ffffaU);
    mask = MtsRead32(mapped, MtsIrqMask);
    reason = 2;
    if (mask != 0x007ffffaU) goto done;
    for (ULONG engine = 0; engine < 2; ++engine) {
        enum mts_register control = engine ? MtsRxControl : MtsTxControl;
        ULONG *v = engine ? &rx : &tx;
        reason = 3U + engine;
        WRITE_REGISTER_ULONG((volatile ULONG *)(mapped + control), 2);
        for (ULONG attempt = 0; ; ++attempt) {
            *v = MtsRead32(mapped, control);
            if (*v == 0xffffffffU) goto done;
            if (!*v) break;
            if (attempt == 100) goto done;
            NdisMSleep(1000);
        }
    }
    reason = 5;
    tx = MtsRead32(mapped, MtsTxControl);
    rx = MtsRead32(mapped, MtsRxControl);
    mask = MtsRead32(mapped, MtsIrqMask);
    txStable = MtsRead32(mapped, MtsTxCurrent) == txCurrent &&
        MtsRead32(mapped, MtsTxBase) == txBase;
    rxStable = MtsRead32(mapped, MtsRxCurrent) == rxCurrent &&
        MtsRead32(mapped, MtsRxBase) == rxBase;
    if (tx || rx || mask != 0x007ffffaU || !txStable || !rxStable) goto done;
    WRITE_REGISTER_ULONG((volatile ULONG *)(mapped + MtsIrqMask), before);
    mask = MtsRead32(mapped, MtsIrqMask);
    reason = mask == before ? 0 : 6;
done:
    NdisWriteErrorLogEntry(h, NDIS_ERROR_CODE_UNSUPPORTED_CONFIGURATION, 9,
        MTS_DIAG_MARKER, (ULONG)30, reason, tx, rx, before, mask, txStable, rxStable);
    return reason;
}

/* Read the standard PCIe Transaction Pending bit after validating the
 * standard capability list. Clear samples during idle are useful evidence,
 * NOT an assertion that a later active DMA generation can safely be freed. */
static ULONG MtsPcieQuietProbe(NDIS_HANDLE h, ULONG pcie, ULONG phase)
{
    ULONG reason = 1, count = 0, pending = 0, first = 0xffffffffU, last = 0xffffffffU, header;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL || pcie < 0x40U || pcie > 0xf4U || (pcie & 3U))
        goto done;
    if (!MtsReadConfigDword(h, pcie, &header) || (header & 0xffU) != 0x10U)
        goto done;
    reason = 2;
    for (ULONG i = 0; i < 8; ++i) {
        if (!MtsReadConfigDword(h, pcie + 8U, &last)) goto done;
        if (!count) first = last;
        ++count;
        if (last & 0x00200000U) ++pending;
        if (i != 7) NdisMSleep(1000);
    }
    reason = pending ? 3U : 0U;
done:
    NdisWriteErrorLogEntry(h, NDIS_ERROR_CODE_UNSUPPORTED_CONFIGURATION, 9,
        MTS_DIAG_MARKER, (ULONG)32, phase, reason, pcie, count, pending, first, last);
    return reason;
}

static int MtsIdleRingStable(PUCHAR mapped, ULONG mask)
{
    return MtsRead32(mapped, MtsTxControl) == 0 &&
        MtsRead32(mapped, MtsRxControl) == 0 &&
        MtsRead32(mapped, MtsIrqMask) == mask &&
        MtsRead32(mapped, MtsTxBase) == 0x10000000U &&
        MtsRead32(mapped, MtsRxBase) == 0x10004000U;
}

/* M4a: rehearse the Linux MTS2 base/current register sequence using
 * ONLY the already-inherited addresses, with both engines stopped.
 * The 256-entry active descriptor interval is narrower than the
 * 16 KiB ring alignment. Never inspect inherited memory, publish a
 * new DMA address, set START/RESUME, or acknowledge interrupts.
 * Restore the inherited cursors/mask before success. */
static ULONG MtsIdleRingProbe(NDIS_HANDLE h, PUCHAR mapped)
{
    const ULONG txBase = 0x10000000U, rxBase = 0x10004000U;
    ULONG reason = 1, txOld = 0xffffffffU, rxOld = 0xffffffffU;
    ULONG txAt = 0xffffffffU, rxAt = 0xffffffffU, txRestored = 0, rxRestored = 0;
    const ULONG span = MTS_DMA_SLOTS * (ULONG)sizeof(MTS_DESCRIPTOR);
    if (KeGetCurrentIrql() != PASSIVE_LEVEL || !MtsIdleRingStable(mapped, 0x1018U))
        goto done;
    txOld = MtsRead32(mapped, MtsTxCurrent);
    rxOld = MtsRead32(mapped, MtsRxCurrent);
    if ((txOld & 15U) || txOld < txBase || txOld >= txBase + span ||
        (rxOld & 15U) || rxOld < rxBase || rxOld >= rxBase + span)
        goto done;

    reason = 2;
    WRITE_REGISTER_ULONG((volatile ULONG *)(mapped + MtsIrqMask), 0x007ffffaU);
    if (!MtsIdleRingStable(mapped, 0x007ffffaU)) goto done;
    reason = 3;
    WRITE_REGISTER_ULONG((volatile ULONG *)(mapped + MtsTxBase), txBase);
    if (!MtsIdleRingStable(mapped, 0x007ffffaU)) goto done;
    WRITE_REGISTER_ULONG((volatile ULONG *)(mapped + MtsTxCurrent), txBase);
    txAt = MtsRead32(mapped, MtsTxCurrent);
    if (txAt != txBase || !MtsIdleRingStable(mapped, 0x007ffffaU)) goto restore;
    reason = 4;
    WRITE_REGISTER_ULONG((volatile ULONG *)(mapped + MtsRxBase), rxBase);
    if (!MtsIdleRingStable(mapped, 0x007ffffaU)) goto done;
    WRITE_REGISTER_ULONG((volatile ULONG *)(mapped + MtsRxCurrent), rxBase);
    rxAt = MtsRead32(mapped, MtsRxCurrent);
    if (rxAt != rxBase || !MtsIdleRingStable(mapped, 0x007ffffaU)) goto restore;
    reason = 5;
    for (ULONG i = 0; i < 8; ++i) {
        if (!MtsIdleRingStable(mapped, 0x007ffffaU) ||
            MtsRead32(mapped, MtsTxCurrent) != txBase ||
            MtsRead32(mapped, MtsRxCurrent) != rxBase) goto restore;
        if (i != 7) NdisMSleep(1000);
    }
    reason = 0;

restore:
    /* Never write again if the engine, mask or base state changed. */
    if (!MtsIdleRingStable(mapped, 0x007ffffaU)) {
        if (!reason) reason = 6;
        goto done;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(mapped + MtsTxCurrent), txOld);
    txRestored = MtsRead32(mapped, MtsTxCurrent) == txOld;
    if (!MtsIdleRingStable(mapped, 0x007ffffaU)) {
        if (!reason) reason = 6;
        goto done;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(mapped + MtsRxCurrent), rxOld);
    rxRestored = MtsRead32(mapped, MtsRxCurrent) == rxOld;
    if (!txRestored || !rxRestored || !MtsIdleRingStable(mapped, 0x007ffffaU) ||
        MtsRead32(mapped, MtsTxCurrent) != txOld) {
        if (!reason) reason = 6;
        goto done;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(mapped + MtsIrqMask), 0x1018U);
    if (!MtsIdleRingStable(mapped, 0x1018U) ||
        MtsRead32(mapped, MtsTxCurrent) != txOld ||
        MtsRead32(mapped, MtsRxCurrent) != rxOld) {
        if (!reason) reason = 7;
    }
done:
    NdisWriteErrorLogEntry(h, NDIS_ERROR_CODE_UNSUPPORTED_CONFIGURATION, 9,
        MTS_DIAG_MARKER, (ULONG)31, reason, txOld, rxOld, txAt, rxAt, txRestored, rxRestored);
    return reason;
}

/* Baikal owns a 4 KiB resource, not the Sky2 register aperture.
 * The mapping never reaches ADAPTER.Regs or any legacy reset/cleanup path. */
static NDIS_STATUS MtsProbeEx(NDIS_HANDLE h, PNDIS_RESOURCE_LIST res,
                              MTS_DMA_STATE *held, UCHAR *mac, int testStop)
{
    ULONG bar0 = 0, barHigh = 0, pciCommand = 0, pciClass = 0;
    ULONGLONG barAddress = 0;
    int barValid = 0;
    ULONG count = res ? res->Count : 0;
    ULONG valid = 0;
    PVOID mapped = NULL;
    PCM_PARTIAL_RESOURCE_DESCRIPTOR match = NULL;
    NDIS_STATUS st;
    MTS_BASELINE s;
    ULONG txCurrent, rxCurrent, txBase, rxBase, irqStatus, clock;
    ULONG smi, control0c, config30, config74, control78, error9c, configAc;

    if (NdisMGetBusData(h, PCI_WHICHSPACE_CONFIG, 0x10, &bar0,
                        sizeof(bar0)) == sizeof(bar0))
        valid |= 1;
    if (NdisMGetBusData(h, PCI_WHICHSPACE_CONFIG, 0x04, &pciCommand,
                        sizeof(pciCommand)) == sizeof(pciCommand))
        valid |= 2;
    if (NdisMGetBusData(h, PCI_WHICHSPACE_CONFIG, 0x08, &pciClass,
                        sizeof(pciClass)) == sizeof(pciClass))
        valid |= 4;
    /* BAR0 is a PCI memory BAR, not a raw address. On the CUH-2002B
     * the physical probe reported 0xc2000004: type 64-bit, low base
     * 0xc2000000. Read the upper dword only for type 64; never size
     * a BAR by writing all ones while the device is assigned. */
    if ((valid & 1U) && !(bar0 & 1U)) {
        ULONG type = bar0 & 6U;
        if (type == 4U &&
            NdisMGetBusData(h, PCI_WHICHSPACE_CONFIG, 0x14, &barHigh,
                           sizeof(barHigh)) == sizeof(barHigh))
            valid |= 8U;
        if (type == 0U || (type == 4U && (valid & 8U))) {
            barAddress = ((ULONGLONG)barHigh << 32) | (bar0 & ~0xfU);
            barValid = barAddress != 0 &&
                       (barAddress & (MTS_BAR_BYTES - 1U)) == 0 &&
                       barAddress <= 0x7ffffffffffff000ULL;
        }
    }
    /* Stage 7: validity mask, BAR0, PCI command/status, class/revision,
     * number of allocated resources. Bit 3 means the upper BAR read
     * succeeded, when applicable. No config-space writes. */
    NdisWriteErrorLogEntry(h, NDIS_ERROR_CODE_UNSUPPORTED_CONFIGURATION, 7,
        MTS_DIAG_MARKER, (ULONG)7, valid, bar0, pciCommand, pciClass, count);

    /* Stage 9: raw low/high BAR, decoded full address, valid decode. */
    NdisWriteErrorLogEntry(h, NDIS_ERROR_CODE_UNSUPPORTED_CONFIGURATION, 7,
        MTS_DIAG_MARKER, (ULONG)9, bar0, barHigh, (ULONG)barAddress,
        (ULONG)(barAddress >> 32), (ULONG)barValid);

    if ((valid & 3U) != 3U || !(pciCommand & 2U) || !barValid || !res) {
        NdisWriteErrorLogEntry(h, NDIS_ERROR_CODE_UNSUPPORTED_CONFIGURATION, 3,
            MTS_DIAG_MARKER, (ULONG)1, bar0);
        return NDIS_STATUS_RESOURCE_CONFLICT;
    }
    for (ULONG n = 0; n < count; ++n) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &res->PartialDescriptors[n];
        if (d->Type != CmResourceTypeMemory ||
            (ULONGLONG)d->u.Memory.Start.QuadPart != barAddress ||
            d->u.Memory.Length != MTS_BAR_BYTES)
            continue;
        /* Ambiguous resource ownership is a hard refusal. */
        if (match) {
            match = NULL;
            break;
        }
        match = d;
    }
    if (!match) {
        NdisWriteErrorLogEntry(h, NDIS_ERROR_CODE_RESOURCE_CONFLICT, 4,
            MTS_DIAG_MARKER, (ULONG)4, bar0, count);
        /* Stage 5: bounded inventory of assigned memory resources.
         * It is diagnostic only; never guess a replacement BAR. */
        for (ULONG n = 0; n < count && n < 16; ++n) {
            PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &res->PartialDescriptors[n];
            if (d->Type == CmResourceTypeMemory)
                NdisWriteErrorLogEntry(h, NDIS_ERROR_CODE_RESOURCE_CONFLICT, 7,
                    MTS_DIAG_MARKER, (ULONG)5, n, d->u.Memory.Start.LowPart,
                    (ULONG)d->u.Memory.Start.HighPart, d->u.Memory.Length, (ULONG)d->Flags);
        }
        return NDIS_STATUS_RESOURCE_CONFLICT;
    }
    st = NdisMMapIoSpace(&mapped, h, match->u.Memory.Start, match->u.Memory.Length);
    if (st != NDIS_STATUS_SUCCESS || !mapped) {
        if (st == NDIS_STATUS_SUCCESS)
            st = NDIS_STATUS_RESOURCES;
        NdisWriteErrorLogEntry(h, NDIS_ERROR_CODE_RESOURCE_CONFLICT, 3,
            MTS_DIAG_MARKER, (ULONG)2, (ULONG)st);
        return st;
    }

    s.MacStatus = MtsRead32(mapped, MtsMacStatus);
    s.MacConfig = MtsRead32(mapped, MtsMacConfig);
    s.Filter = MtsRead32(mapped, MtsFilter);
    s.TxControl = MtsRead32(mapped, MtsTxControl);
    s.RxControl = MtsRead32(mapped, MtsRxControl);
    s.IrqMask = MtsRead32(mapped, MtsIrqMask);
    s.MacHigh = MtsRead32(mapped, MtsMacHigh);
    s.MacLow = MtsRead32(mapped, MtsMacLow);
    txCurrent = MtsRead32(mapped, MtsTxCurrent);
    rxCurrent = MtsRead32(mapped, MtsRxCurrent);
    txBase = MtsRead32(mapped, MtsTxBase);
    rxBase = MtsRead32(mapped, MtsRxBase);
    irqStatus = MtsRead32(mapped, MtsIrqStatus);
    clock = MtsRead32(mapped, MtsClock);
    /* Read the inherited SMI port only; no MDIO command is sent. */
    smi = MtsRead32(mapped, MtsSmi);
    control0c = MtsRead32(mapped, MtsControl0C);
    config30 = MtsRead32(mapped, MtsConfig30);
    config74 = MtsRead32(mapped, MtsConfig74);
    control78 = MtsRead32(mapped, MtsControl78);
    error9c = MtsRead32(mapped, MtsErrorControl9C);
    configAc = MtsRead32(mapped, MtsConfigAC);

    /* Keep M0's stage 3 format compatible with previous captures. */
    NdisWriteErrorLogEntry(h, NDIS_ERROR_CODE_UNSUPPORTED_CONFIGURATION, 8,
        MTS_DIAG_MARKER, (ULONG)3, s.MacStatus, s.MacConfig,
        s.Filter, s.TxControl, s.RxControl, s.IrqMask);
    /* Stage 6: inherited ring pointers, IRQ status and reference clock. */
    NdisWriteErrorLogEntry(h, NDIS_ERROR_CODE_UNSUPPORTED_CONFIGURATION, 8,
        MTS_DIAG_MARKER, (ULONG)6, txCurrent, rxCurrent,
        txBase, rxBase, irqStatus, clock);
    /* Stage 8: inherited MAC words and Linux baseline comparison flags. */
    NdisWriteErrorLogEntry(h, NDIS_ERROR_CODE_UNSUPPORTED_CONFIGURATION, 5,
        MTS_DIAG_MARKER, (ULONG)8, s.MacHigh, s.MacLow, MtsBaselineIssues(&s));

    /* Stage 13: MAC control/PHY-port observations to investigate MAC04=0.
     * This cannot establish PHY ID or link negotiation without an MDIO transaction. */
    NdisWriteErrorLogEntry(h, NDIS_ERROR_CODE_UNSUPPORTED_CONFIGURATION, 9,
        MTS_DIAG_MARKER, (ULONG)13, smi, control0c, config30, config74,
        control78, error9c, configAc);

    ULONG phyResult = MtsPhyProbe(h, (PUCHAR)mapped, &s, barAddress, pciCommand, pciClass, clock, smi);
    ULONG dmaResult = MtsDmaPrecondition;
    if (phyResult == MtsPhyOk) {
        ULONG pcie = MtsPciCapabilities(h, pciCommand);
        dmaResult = MtsDmaProbe(h, (PUCHAR)mapped, phyResult, txBase, rxBase, mac ? held : NULL);
        if (dmaResult == MtsDmaOk && testStop && held && mac) {
            if (MtsIdleStopProbe(h, (PUCHAR)mapped, txBase, rxBase) ||
                MtsPcieQuietProbe(h, pcie, 1) ||
                MtsIdleRingProbe(h, (PUCHAR)mapped) ||
                MtsPcieQuietProbe(h, pcie, 2))
                dmaResult = MtsDmaStateChanged;
        }
    }
    NdisMUnmapIoSpace(h, mapped, match->u.Memory.Length);

    /* M3a starts a disconnected, CPU-only NDIS path. Decode the observed
     * MAC register words in native byte order. The mapping is gone and
     * the common buffers are retained but NEVER given to hardware. */
    if (held && mac && dmaResult == MtsDmaOk) {
        mac[0] = (UCHAR)(s.MacHigh >> 8);
        mac[1] = (UCHAR)s.MacHigh;
        mac[2] = (UCHAR)(s.MacLow >> 24);
        mac[3] = (UCHAR)(s.MacLow >> 16);
        mac[4] = (UCHAR)(s.MacLow >> 8);
        mac[5] = (UCHAR)s.MacLow;
        return NDIS_STATUS_SUCCESS;
    }
    return NDIS_STATUS_NOT_SUPPORTED;
}

static NDIS_STATUS MiniportInitialize(NDIS_HANDLE AdapterHandle, NDIS_HANDLE DriverContext,
                                      PNDIS_MINIPORT_INIT_PARAMETERS Params)
{
    PADAPTER    A;
    NDIS_STATUS st;
    PNDIS_RESOURCE_LIST res = Params->AllocatedResources;
    NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES  reg;
    NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES       gen;
    NDIS_MINIPORT_INTERRUPT_CHARACTERISTICS        ic;
    NDIS_TIMER_CHARACTERISTICS                     tc;
    NDIS_PM_CAPABILITIES                           pm;
    ULONG       devven = 0;
    LARGE_INTEGER due;

    UNREFERENCED_PARAMETER(DriverContext);

    A = NdisAllocateMemoryWithTagPriority(AdapterHandle, sizeof(*A), PS4GBE_TAG, NormalPoolPriority);
    if (A == NULL)
        return NDIS_STATUS_RESOURCES;
    NdisZeroMemory(A, sizeof(*A));
    A->AdapterHandle = AdapterHandle;
    A->FlowMode = FC_BOTH;
    A->PhyAddr = PHY_ADDR_MARV;
    A->Lookahead = ETH_DATA_LEN;
    NdisAllocateSpinLock(&A->TxLock);
    NdisAllocateSpinLock(&A->PollLock);
    KeInitializeSpinLock(&A->PoolLock);
    ReadOptions(A);

    NdisZeroMemory(&reg, sizeof(reg));
    reg.Header.Type = NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES;
    reg.Header.Revision = NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES_REVISION_2;
    reg.Header.Size = NDIS_SIZEOF_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES_REVISION_2;
    reg.MiniportAdapterContext = A;
    reg.AttributeFlags = NDIS_MINIPORT_ATTRIBUTES_HARDWARE_DEVICE | NDIS_MINIPORT_ATTRIBUTES_BUS_MASTER;
    reg.CheckForHangTimeInSeconds = 0;
    reg.InterfaceType = NdisInterfacePci;
    st = NdisMSetMiniportAttributes(AdapterHandle, (PNDIS_MINIPORT_ADAPTER_ATTRIBUTES)&reg);
    if (st != NDIS_STATUS_SUCCESS)
        goto fail;

    // which southbridge (Aeolia needs extra setup)
    if (NdisMGetBusData(AdapterHandle, PCI_WHICHSPACE_CONFIG, 0, &devven,
                        sizeof(devven)) != sizeof(devven) ||
        (devven & 0xFFFFU) != 0x104DU ||
        ((devven >> 16) != 0x90C9U && (devven >> 16) != 0x909EU &&
         (devven >> 16) != 0x90D8U)) {
        st = NDIS_STATUS_ADAPTER_NOT_FOUND;
        goto fail;
    }
    A->DeviceId = (u16)(devven >> 16);


    if (devven == 0x90D8104DUL) {
        st = MtsStartAdapter(A, res);
        if (st != NDIS_STATUS_SUCCESS) MtsFreeAdapter(A);
        return st;
    }

    // BAR0: the memory resource at the address in the BAR (not just the
    // first one: the expansion ROM may be listed too)
    {
        ULONG bar0 = 0;

        NdisMGetBusData(AdapterHandle, PCI_WHICHSPACE_CONFIG, 0x10, &bar0, sizeof(bar0));
        DLOG("BAR0 %08x, %u resources", bar0, res ? res->Count : 0);
        if (res) {
            for (ULONG i = 0; i < res->Count; i++) {
                PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &res->PartialDescriptors[i];
                DLOG("  resource %u: type %u flags %x start %llx len %x", i, d->Type, d->Flags,
                    d->Type == CmResourceTypeMemory ? d->u.Memory.Start.QuadPart : 0,
                    d->Type == CmResourceTypeMemory ? d->u.Memory.Length : 0);
                if (d->Type == CmResourceTypeMemory && A->Regs == NULL &&
                    (ULONG)d->u.Memory.Start.QuadPart == (bar0 & ~0xFu)) {
                    A->RegsPa = d->u.Memory.Start;
                    A->RegsLen = d->u.Memory.Length;
                    st = NdisMMapIoSpace((PVOID *)&A->Regs, AdapterHandle, A->RegsPa, A->RegsLen);
                    DLOG("  map %llx+%x: %x", A->RegsPa.QuadPart, A->RegsLen, st);
                    if (st != NDIS_STATUS_SUCCESS) {
                        A->Regs = NULL;
                        goto fail;
                    }
                }
            }
        }
    }
    if (A->Regs == NULL || A->RegsLen < 0x4000) {
        LOG("no register BAR");
        st = NDIS_STATUS_RESOURCE_CONFLICT;
        goto fail;
    }
    DLOG("device %04x, registers at %llx", A->DeviceId, A->RegsPa.QuadPart);
    LOG("device %04x", A->DeviceId);

    if (sky2_init(A) != 0) {
        st = NDIS_STATUS_ADAPTER_NOT_FOUND;
        goto fail;
    }

    st = AllocDma(A);
    if (st != NDIS_STATUS_SUCCESS)
        goto fail;

    sky2_reset(A);
    GetMacAddress(A);

    // general attributes
    NdisZeroMemory(&pm, sizeof(pm));
    pm.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
    pm.Header.Revision = NDIS_PM_CAPABILITIES_REVISION_1;
    pm.Header.Size = NDIS_SIZEOF_NDIS_PM_CAPABILITIES_REVISION_1;
    pm.MinMagicPacketWakeUp = NdisDeviceStateUnspecified;
    pm.MinPatternWakeUp = NdisDeviceStateUnspecified;
    pm.MinLinkChangeWakeUp = NdisDeviceStateUnspecified;

    NdisZeroMemory(&gen, sizeof(gen));
    gen.Header.Type = NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES;
    gen.Header.Revision = NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES_REVISION_2;
    gen.Header.Size = NDIS_SIZEOF_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES_REVISION_2;
    gen.MediaType = NdisMedium802_3;
    gen.PhysicalMediumType = NdisPhysicalMedium802_3;
    gen.MtuSize = ETH_DATA_LEN;
    gen.MaxXmitLinkSpeed = gen.MaxRcvLinkSpeed = 1000000000ULL;
    gen.XmitLinkSpeed = gen.RcvLinkSpeed = NDIS_LINK_SPEED_UNKNOWN;
    gen.MediaConnectState = MediaConnectStateUnknown;
    gen.MediaDuplexState = MediaDuplexStateUnknown;
    gen.LookaheadSize = ETH_DATA_LEN;
    gen.PowerManagementCapabilitiesEx = &pm;
    gen.MacOptions = NDIS_MAC_OPTION_COPY_LOOKAHEAD_DATA | NDIS_MAC_OPTION_TRANSFERS_NOT_PEND |
                     NDIS_MAC_OPTION_NO_LOOPBACK;
    gen.SupportedPacketFilters = NDIS_PACKET_TYPE_DIRECTED | NDIS_PACKET_TYPE_MULTICAST |
                                 NDIS_PACKET_TYPE_ALL_MULTICAST | NDIS_PACKET_TYPE_BROADCAST |
                                 NDIS_PACKET_TYPE_PROMISCUOUS;
    gen.MaxMulticastListSize = MAX_MCAST;
    gen.MacAddressLength = ETH_ALEN;
    NdisMoveMemory(gen.PermanentMacAddress, A->PermAddr, ETH_ALEN);
    NdisMoveMemory(gen.CurrentMacAddress, A->CurrAddr, ETH_ALEN);
    gen.RecvScaleCapabilities = NULL;
    gen.AccessType = NET_IF_ACCESS_BROADCAST;
    gen.DirectionType = NET_IF_DIRECTION_SENDRECEIVE;
    gen.ConnectionType = NET_IF_CONNECTION_DEDICATED;
    gen.IfType = IF_TYPE_ETHERNET_CSMACD;
    gen.IfConnectorPresent = TRUE;
    gen.SupportedStatistics =
        NDIS_STATISTICS_XMIT_OK_SUPPORTED | NDIS_STATISTICS_RCV_OK_SUPPORTED |
        NDIS_STATISTICS_XMIT_ERROR_SUPPORTED | NDIS_STATISTICS_RCV_ERROR_SUPPORTED |
        NDIS_STATISTICS_RCV_NO_BUFFER_SUPPORTED | NDIS_STATISTICS_DIRECTED_FRAMES_RCV_SUPPORTED |
        NDIS_STATISTICS_MULTICAST_FRAMES_RCV_SUPPORTED | NDIS_STATISTICS_BROADCAST_FRAMES_RCV_SUPPORTED |
        NDIS_STATISTICS_DIRECTED_FRAMES_XMIT_SUPPORTED | NDIS_STATISTICS_MULTICAST_FRAMES_XMIT_SUPPORTED |
        NDIS_STATISTICS_BROADCAST_FRAMES_XMIT_SUPPORTED | NDIS_STATISTICS_BYTES_RCV_SUPPORTED |
        NDIS_STATISTICS_BYTES_XMIT_SUPPORTED | NDIS_STATISTICS_GEN_STATISTICS_SUPPORTED;
    gen.SupportedPauseFunctions = NdisPauseFunctionsSendAndReceive;
    gen.AutoNegotiationFlags = NDIS_LINK_STATE_XMIT_LINK_SPEED_AUTO_NEGOTIATED |
                               NDIS_LINK_STATE_RCV_LINK_SPEED_AUTO_NEGOTIATED |
                               NDIS_LINK_STATE_DUPLEX_AUTO_NEGOTIATED |
                               NDIS_LINK_STATE_PAUSE_FUNCTIONS_AUTO_NEGOTIATED;
    gen.SupportedOidList = (PNDIS_OID)gSupportedOids;
    gen.SupportedOidListLength = sizeof(gSupportedOids);
    st = NdisMSetMiniportAttributes(AdapterHandle, (PNDIS_MINIPORT_ADAPTER_ATTRIBUTES)&gen);
    if (st != NDIS_STATUS_SUCCESS)
        goto fail;

    if (A->OptRxCsum || A->OptTxCsum || A->OptLso) {
        static NDIS_OFFLOAD                         hw, def;
        NDIS_MINIPORT_ADAPTER_OFFLOAD_ATTRIBUTES    oa;

        FillOffload(A, &hw, TRUE);
        FillOffload(A, &def, FALSE);
        NdisZeroMemory(&oa, sizeof(oa));
        oa.Header.Type = NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_OFFLOAD_ATTRIBUTES;
        oa.Header.Revision = NDIS_MINIPORT_ADAPTER_OFFLOAD_ATTRIBUTES_REVISION_1;
        oa.Header.Size = NDIS_SIZEOF_MINIPORT_ADAPTER_OFFLOAD_ATTRIBUTES_REVISION_1;
        oa.DefaultOffloadConfiguration = &def;
        oa.HardwareOffloadCapabilities = &hw;
        st = NdisMSetMiniportAttributes(AdapterHandle, (PNDIS_MINIPORT_ADAPTER_ATTRIBUTES)&oa);
        if (st != NDIS_STATUS_SUCCESS) {
            LOG("offload attributes refused 0x%x: offloads off", st);
            A->OptRxCsum = A->OptTxCsum = A->OptLso = 0;
            A->CsumRx = A->CsumTx = A->LsoOn = FALSE;
        }
    }

    // interrupt
    NdisZeroMemory(&ic, sizeof(ic));
    ic.Header.Type = NDIS_OBJECT_TYPE_MINIPORT_INTERRUPT;
    ic.Header.Revision = NDIS_MINIPORT_INTERRUPT_REVISION_1;
    ic.Header.Size = NDIS_SIZEOF_MINIPORT_INTERRUPT_CHARACTERISTICS_REVISION_1;
    ic.InterruptHandler = MiniportIsr;
    ic.InterruptDpcHandler = MiniportDpc;
    ic.DisableInterruptHandler = MiniportDisableInt;
    ic.EnableInterruptHandler = MiniportEnableInt;
    ic.MsiSupported = TRUE;
    ic.MsiSyncWithAllMessages = TRUE;
    ic.MessageInterruptHandler = MiniportMsgIsr;
    ic.MessageInterruptDpcHandler = MiniportMsgDpc;
    ic.DisableMessageInterruptHandler = MiniportDisableMsg;
    ic.EnableMessageInterruptHandler = MiniportEnableMsg;
    st = NdisMRegisterInterruptEx(AdapterHandle, A, &ic, &A->InterruptHandle);
    if (st != NDIS_STATUS_SUCCESS) {
        LOG("NdisMRegisterInterruptEx failed %x", st);
        A->InterruptHandle = NULL;
        goto fail;
    }
    A->InterruptType = ic.InterruptType;
    LOG("interrupt type %u (%s)", ic.InterruptType,
        ic.InterruptType == NDIS_CONNECT_MESSAGE_BASED ? "MSI" : "line");

    // sky2_setup_irq + sky2_open
    wr32(A, B0_IMSK, Y2_IS_BASE);
    rd32(A, B0_IMSK);
    sky2_hw_up(A);
    {
        u32 imask = rd32(A, B0_IMSK);
        imask |= Y2_IS_PHY_QLNK | Y2_IS_PORT_1;
        wr32(A, B0_IMSK, imask);
        rd32(A, B0_IMSK);
    }

    // watchdog
    NdisZeroMemory(&tc, sizeof(tc));
    tc.Header.Type = NDIS_OBJECT_TYPE_TIMER_CHARACTERISTICS;
    tc.Header.Revision = NDIS_TIMER_CHARACTERISTICS_REVISION_1;
    tc.Header.Size = NDIS_SIZEOF_TIMER_CHARACTERISTICS_REVISION_1;
    tc.AllocationTag = PS4GBE_TAG;
    tc.TimerFunction = WatchdogTimer;
    tc.FunctionContext = A;
    st = NdisAllocateTimerObject(AdapterHandle, &tc, &A->TimerHandle);
    if (st != NDIS_STATUS_SUCCESS) {
        A->TimerHandle = NULL;
        goto fail;
    }
    due.QuadPart = -10000000LL;
    NdisSetTimerObject(A->TimerHandle, due, 0, NULL);

    A->Paused = TRUE;                                   // until MiniportRestart
    return NDIS_STATUS_SUCCESS;

fail:
    LOG("initialize failed %x", st);
    if (A->Regs)
        wr8(A, B0_CTST, CS_RST_SET);
    FreeAdapter(A);
    return st;
}

/* Standard bus-provided reset interface: query only, immediately release
 * any reference. No reset is invoked, even if reported supported. */
static const GUID MtsResetInterfaceGuid =
    {0x649fdf26, 0x3bc0, 0x4813, {0xad, 0x24, 0x7e, 0x0c, 0x1e, 0xda, 0x3f, 0xa3}};

static NTSTATUS MtsQueryCompletion(PDEVICE_OBJECT device, PIRP irp, PVOID context)
{
    UNREFERENCED_PARAMETER(device);
    UNREFERENCED_PARAMETER(irp);
    KeSetEvent((PKEVENT)context, IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

/* Query the live gate through its separately PnP-owned device.
 * The file reference lives only across this internal kernel request. */
static NTSTATUS MtsGlueQuery(NDIS_HANDLE h)
{
    PWSTR links = NULL;
    UNICODE_STRING name;
    PFILE_OBJECT file = NULL;
    PDEVICE_OBJECT target = NULL;
    MTS_GLUE_SNAPSHOT snap = {0};
    IO_STATUS_BLOCK ios = {0};
    KEVENT done;
    PIRP irp;
    ULONG found = 0;
    NTSTATUS st = IoGetDeviceInterfaces(&MtsGlueInterfaceGuid, NULL, 0, &links);
    if (!NT_SUCCESS(st)) goto out;
    if (!links || !*links) { st = STATUS_NOT_FOUND; goto out; }
    RtlInitUnicodeString(&name, links);
    found = 1;
    if (links[name.Length / sizeof(WCHAR) + 1]) {
        found = 2; st = STATUS_DEVICE_CONFIGURATION_ERROR; goto out;
    }
    st = IoGetDeviceObjectPointer(&name, FILE_READ_DATA, &file, &target);
    if (!NT_SUCCESS(st)) goto out;
    KeInitializeEvent(&done, NotificationEvent, FALSE);
    ios.Status = STATUS_UNSUCCESSFUL;
    irp = IoBuildDeviceIoControlRequest(IOCTL_MTS_GLUE_SNAPSHOT, target,
        NULL, 0, &snap, sizeof(snap), TRUE, &done, &ios);
    if (!irp) { st = STATUS_INSUFFICIENT_RESOURCES; goto out; }
    IoGetNextIrpStackLocation(irp)->FileObject = file;
    st = IoCallDriver(target, irp);
    if (st == STATUS_PENDING) {
        KeWaitForSingleObject(&done, Executive, KernelMode, FALSE, NULL);
        st = ios.Status;
    }
    if (NT_SUCCESS(st) &&
        (ios.Information != sizeof(snap) || snap.Version != MTS_GLUE_SNAPSHOT_VERSION ||
         snap.VendorDevice != 0x90db104dU || snap.Bus != 0 || snap.DeviceFunction != 0x00140004U ||
         !snap.Generation || snap.Flags != MTS_GLUE_LIVE_GATE || snap.GateValue))
        st = STATUS_DEVICE_CONFIGURATION_ERROR;
out:
    if (file) ObDereferenceObject(file);
    if (links) ExFreePool(links);
    NdisWriteErrorLogEntry(h, NDIS_ERROR_CODE_UNSUPPORTED_CONFIGURATION, 9,
        MTS_DIAG_MARKER, (ULONG)28, (ULONG)st, found, snap.Version, snap.VendorDevice,
        snap.GateValue, snap.Generation, snap.Flags);
    return st;
}

static void MtsResetInterfaceProbe(NDIS_HANDLE h)
{
    PDEVICE_OBJECT lower = NULL;
    DEVICE_RESET_INTERFACE_STANDARD iface = {0};
    KEVENT done;
    PIRP irp;
    NTSTATUS status = STATUS_NOT_SUPPORTED;
    ULONG size = 0, version = 0, types = 0, hasReset = 0, released = 0;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) goto log;
    NdisMGetDeviceProperty(h, NULL, NULL, &lower, NULL, NULL);
    if (!lower) goto log;
    irp = IoAllocateIrp(lower->StackSize, FALSE);
    if (!irp) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto log;
    }
    KeInitializeEvent(&done, NotificationEvent, FALSE);
    irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
    PIO_STACK_LOCATION sp = IoGetNextIrpStackLocation(irp);
    sp->MajorFunction = IRP_MJ_PNP;
    sp->MinorFunction = IRP_MN_QUERY_INTERFACE;
    sp->Parameters.QueryInterface.InterfaceType = &MtsResetInterfaceGuid;
    /* Version 1 layout through Reserved. Later optional operations are
     * deliberately not requested by this compatibility probe. */
    sp->Parameters.QueryInterface.Size = (USHORT)RTL_SIZEOF_THROUGH_FIELD(DEVICE_RESET_INTERFACE_STANDARD, Reserved);
    sp->Parameters.QueryInterface.Version = 1;
    sp->Parameters.QueryInterface.Interface = (PINTERFACE)&iface;
    sp->Parameters.QueryInterface.InterfaceSpecificData = NULL;
    IoSetCompletionRoutine(irp, MtsQueryCompletion, &done, TRUE, TRUE, TRUE);
    status = IoCallDriver(lower, irp);
    if (status == STATUS_PENDING)
        KeWaitForSingleObject(&done, Executive, KernelMode, FALSE, NULL);
    status = irp->IoStatus.Status;
    IoFreeIrp(irp);
    if (NT_SUCCESS(status)) {
        size = iface.Size; version = iface.Version;
        if (size >= RTL_SIZEOF_THROUGH_FIELD(DEVICE_RESET_INTERFACE_STANDARD, SupportedResetTypes))
            types = iface.SupportedResetTypes;
        hasReset = iface.DeviceReset != NULL;
        if (iface.InterfaceDereference) {
            iface.InterfaceDereference(iface.Context);
            released = 1;
        }
    }
log:
    NdisWriteErrorLogEntry(h, NDIS_ERROR_CODE_UNSUPPORTED_CONFIGURATION, 9,
        MTS_DIAG_MARKER, (ULONG)23, (ULONG)status, size, version, types,
        hasReset, released, (ULONG)0);
}

/* M3a: prove the NDIS registration and PnP lifetime separately from hardware
 * DMA activation. No timer/ISR, no receive indications, no TX submission,
 * no MMIO mapping retained. CPU receive storage is separate from DMA. */
static NDIS_STATUS MtsStartAdapter(PADAPTER A, PNDIS_RESOURCE_LIST res)
{
    NDIS_HANDLE h = A->AdapterHandle;
    NDIS_STATUS st = NDIS_STATUS_RESOURCES;
    NET_BUFFER_LIST_POOL_PARAMETERS pp = {0};
    NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES gen = {0};
    ULONG mdls = 0, nbls = 0, checked = 0;
    A->OptRxLoan = A->OptRxCsum = A->OptTxCsum = A->OptLso = 0;
    A->CsumRx = A->CsumTx = A->LsoOn = FALSE;
    A->MtsDma = NdisAllocateMemoryWithTagPriority(h, sizeof(*A->MtsDma), PS4GBE_TAG, NormalPoolPriority);
    if (!A->MtsDma) goto done;
    NdisZeroMemory(A->MtsDma, sizeof(*A->MtsDma));
    /* Gate query is optional for disconnected starts, but required for
     * idle stop qualification; not a durable glue lease. */
    st = MtsProbeEx(h, res, A->MtsDma, A->PermAddr, NT_SUCCESS(MtsGlueQuery(h)));
    if (st != NDIS_STATUS_SUCCESS) goto done;
    if (!ValidEther(A->PermAddr)) {
        st = NDIS_STATUS_INVALID_DATA;
        goto done;
    }
    NdisMoveMemory(A->CurrAddr, A->PermAddr, ETH_ALEN);
    MtsResetInterfaceProbe(h);
    if (MtsPacketSelfTest(h, A->MtsDma)) {
        st = NDIS_STATUS_INVALID_DATA;
        goto done;
    }

    st = NDIS_STATUS_RESOURCES;
    A->MtsRxIndication = NdisAllocateMemoryWithTagPriority(h,
        MTS_DMA_POOL_BYTES, PS4GBE_TAG, NormalPoolPriority);
    if (!A->MtsRxIndication) goto done;
    NdisZeroMemory(A->MtsRxIndication, MTS_DMA_POOL_BYTES);
    pp.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
    pp.Header.Revision = NET_BUFFER_LIST_POOL_PARAMETERS_REVISION_1;
    pp.Header.Size = NDIS_SIZEOF_NET_BUFFER_LIST_POOL_PARAMETERS_REVISION_1;
    pp.ProtocolId = NDIS_PROTOCOL_ID_DEFAULT;
    pp.fAllocateNetBuffer = TRUE;
    pp.PoolTag = PS4GBE_TAG;
    A->NblPool = NdisAllocateNetBufferListPool(h, &pp);
    if (!A->NblPool) goto done;

    for (ULONG i = 0; i < MTS_DMA_SLOTS; ++i) {
        PUCHAR buf = A->MtsRxIndication + i * MTS_DMA_BUFFER_BYTES;
        PNET_BUFFER nb;
        A->RxMdl[i] = NdisAllocateMdl(h, buf, MTS_DMA_BUFFER_BYTES);
        if (!A->RxMdl[i]) goto done;
        ++mdls;
        A->RxNbl[i] = NdisAllocateNetBufferAndNetBufferList(A->NblPool, 0, 0,
            A->RxMdl[i], 0, MTS_DMA_BUFFER_BYTES);
        if (!A->RxNbl[i]) goto done;
        ++nbls;
        A->RxNbl[i]->SourceHandle = h;
        nb = NET_BUFFER_LIST_FIRST_NB(A->RxNbl[i]);
        /* Offline NDIS buffer accessor test; no packet is indicated. */
        if (!nb || NET_BUFFER_NEXT_NB(nb) || NET_BUFFER_DATA_LENGTH(nb) != MTS_DMA_BUFFER_BYTES ||
            NdisGetDataBuffer(nb, MTS_DMA_BUFFER_BYTES, NULL, 1, 0) != buf) {
            st = NDIS_STATUS_INVALID_DATA;
            goto done;
        }
        NET_BUFFER_DATA_LENGTH(nb) = 0;
        ++checked;
    }

    gen.Header.Type = NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES;
    gen.Header.Revision = NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES_REVISION_2;
    gen.Header.Size = NDIS_SIZEOF_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES_REVISION_2;
    gen.MediaType = NdisMedium802_3;
    gen.PhysicalMediumType = NdisPhysicalMedium802_3;
    gen.MtuSize = ETH_DATA_LEN;
    gen.MaxXmitLinkSpeed = gen.MaxRcvLinkSpeed = 1000000000ULL;
    gen.XmitLinkSpeed = gen.RcvLinkSpeed = NDIS_LINK_SPEED_UNKNOWN;
    gen.MediaConnectState = MediaConnectStateDisconnected;
    gen.MediaDuplexState = MediaDuplexStateUnknown;
    gen.LookaheadSize = ETH_DATA_LEN;
    gen.PowerManagementCapabilitiesEx = NULL;
    gen.MacOptions = NDIS_MAC_OPTION_COPY_LOOKAHEAD_DATA | NDIS_MAC_OPTION_TRANSFERS_NOT_PEND |
                     NDIS_MAC_OPTION_NO_LOOPBACK;
    gen.SupportedPacketFilters = NDIS_PACKET_TYPE_DIRECTED | NDIS_PACKET_TYPE_MULTICAST |
        NDIS_PACKET_TYPE_ALL_MULTICAST | NDIS_PACKET_TYPE_BROADCAST | NDIS_PACKET_TYPE_PROMISCUOUS;
    gen.MaxMulticastListSize = MAX_MCAST;
    gen.MacAddressLength = ETH_ALEN;
    NdisMoveMemory(gen.PermanentMacAddress, A->PermAddr, ETH_ALEN);
    NdisMoveMemory(gen.CurrentMacAddress, A->CurrAddr, ETH_ALEN);
    gen.AccessType = NET_IF_ACCESS_BROADCAST;
    gen.DirectionType = NET_IF_DIRECTION_SENDRECEIVE;
    gen.ConnectionType = NET_IF_CONNECTION_DEDICATED;
    gen.IfType = IF_TYPE_ETHERNET_CSMACD;
    gen.IfConnectorPresent = TRUE;
    gen.SupportedStatistics =
        NDIS_STATISTICS_XMIT_OK_SUPPORTED | NDIS_STATISTICS_RCV_OK_SUPPORTED |
        NDIS_STATISTICS_XMIT_ERROR_SUPPORTED | NDIS_STATISTICS_RCV_ERROR_SUPPORTED |
        NDIS_STATISTICS_RCV_NO_BUFFER_SUPPORTED | NDIS_STATISTICS_DIRECTED_FRAMES_RCV_SUPPORTED |
        NDIS_STATISTICS_MULTICAST_FRAMES_RCV_SUPPORTED | NDIS_STATISTICS_BROADCAST_FRAMES_RCV_SUPPORTED |
        NDIS_STATISTICS_DIRECTED_FRAMES_XMIT_SUPPORTED | NDIS_STATISTICS_MULTICAST_FRAMES_XMIT_SUPPORTED |
        NDIS_STATISTICS_BROADCAST_FRAMES_XMIT_SUPPORTED | NDIS_STATISTICS_BYTES_RCV_SUPPORTED |
        NDIS_STATISTICS_BYTES_XMIT_SUPPORTED | NDIS_STATISTICS_GEN_STATISTICS_SUPPORTED;
    gen.SupportedPauseFunctions = NdisPauseFunctionsUnsupported;
    gen.SupportedOidList = (PNDIS_OID)gMtsSupportedOids;
    gen.SupportedOidListLength = sizeof(gMtsSupportedOids);
    A->Paused = TRUE;
    st = NdisMSetMiniportAttributes(h, (PNDIS_MINIPORT_ADAPTER_ATTRIBUTES)&gen);
done:
    NdisWriteErrorLogEntry(h, NDIS_ERROR_CODE_UNSUPPORTED_CONFIGURATION, 9,
        MTS_DIAG_MARKER, (ULONG)24, (ULONG)st, mdls, nbls, checked,
        (ULONG)(A->MtsDma && A->MtsDma->Dma != NULL),
        (ULONG)(A->NblPool != NULL), (ULONG)0);
    return st;
}

static void MtsFreeAdapter(PADAPTER A)
{
    NDIS_HANDLE h = A->AdapterHandle;
    ULONG mdls = 0, nbls = 0, freed = 0, dmaReleased = 0;
    for (ULONG i = MTS_DMA_SLOTS; i != 0; --i) {
        if (A->RxNbl[i-1]) { NdisFreeNetBufferList(A->RxNbl[i-1]); ++nbls; }
        if (A->RxMdl[i-1]) { NdisFreeMdl(A->RxMdl[i-1]); ++mdls; }
    }
    if (A->NblPool) NdisFreeNetBufferListPool(A->NblPool);
    if (A->MtsRxIndication) NdisFreeMemory(A->MtsRxIndication, MTS_DMA_POOL_BYTES, 0);
    if (A->MtsDma) {
        dmaReleased = A->MtsDma->Dma != NULL;
        freed = MtsFreeUnpublishedDma(h, A->MtsDma->Extent, A->MtsDma->Dma);
        NdisFreeMemory(A->MtsDma, sizeof(*A->MtsDma), 0);
    }
    NdisWriteErrorLogEntry(h, NDIS_ERROR_CODE_UNSUPPORTED_CONFIGURATION, 9,
        MTS_DIAG_MARKER, (ULONG)26, mdls, nbls, freed, dmaReleased,
        (ULONG)0, (ULONG)0, (ULONG)0);
    NdisFreeSpinLock(&A->TxLock);
    NdisFreeSpinLock(&A->PollLock);
    NdisFreeMemory(A, sizeof(*A), 0);
}

static void MtsLogLifecycle(PADAPTER A, ULONG action)
{
    NdisWriteErrorLogEntry(A->AdapterHandle, NDIS_ERROR_CODE_UNSUPPORTED_CONFIGURATION, 9,
        MTS_DIAG_MARKER, (ULONG)25, action, (ULONG)A->Paused, (ULONG)A->Halting,
        (ULONG)0, (ULONG)0, (ULONG)0, (ULONG)0);
}

static void sky2_hw_down(PADAPTER A)
{
    u16 ctrl;

    wr32(A, B0_IMSK, 0);
    rd32(A, B0_IMSK);

    wr8(A, SK_REG(0, GMAC_CTRL), GMC_PAUSE_OFF);
    wr32(A, Q_ADDR(Q_XA1, Q_CSR), BMU_STOP);
    rd32(A, Q_ADDR(Q_XA1, Q_CSR));
    wr32(A, RB_ADDR(Q_XA1, RB_CTRL), RB_RST_SET | RB_DIS_OP_MD);

    ctrl = gma_rd16(A, GM_GP_CTRL);
    ctrl &= ~(GM_GPCR_TX_ENA | GM_GPCR_RX_ENA);
    gma_wr16(A, GM_GP_CTRL, ctrl);

    wr8(A, SK_REG(0, GPHY_CTRL), GPC_RST_SET);
    wr8(A, SK_REG(0, GMAC_CTRL), GMC_RST_SET);
    wr8(A, SK_REG(0, RX_GMF_CTRL_T), GMF_RST_SET);

    // sky2_rx_stop: RAM buffer off, BMU reset
    wr8(A, RB_ADDR(Q_R1, RB_CTRL), RB_DIS_OP_MD);
    wr32(A, Q_ADDR(Q_R1, Q_CSR), BMU_RST_SET | BMU_FIFO_RST);
    wr32(A, Y2_QADDR(Q_R1, PREF_UNIT_CTRL), PREF_UNIT_RST_SET);

    // sky2_tx_reset
    wr8(A, SK_REG(0, TXA_CTRL), TXA_DIS_FSYNC | TXA_DIS_ALLOC | TXA_STOP_RC);
    wr32(A, SK_REG(0, TXA_ITI_INI), 0);
    wr32(A, SK_REG(0, TXA_LIM_INI), 0);
    wr32(A, Q_ADDR(Q_XA1, Q_CSR), BMU_RST_SET | BMU_FIFO_RST);
    wr32(A, Y2_QADDR(Q_XA1, PREF_UNIT_CTRL), PREF_UNIT_RST_SET);
    wr32(A, RB_ADDR(Q_XA1, RB_CTRL), RB_RST_SET);
    wr8(A, SK_REG(0, TX_GMF_CTRL_T), GMF_RST_SET);
    rd32(A, B0_CTST);

    wr16(A, B0_CTST, Y2_LED_STAT_OFF);
    wr8(A, B0_CTST, CS_RST_SET);                        // no DMA after this
}

static VOID MiniportHalt(NDIS_HANDLE Ctx, NDIS_HALT_ACTION Action)
{
    PADAPTER A = Ctx;

    UNREFERENCED_PARAMETER(Action);

    InterlockedExchange(&A->Halting, 1);
    if (A->DeviceId == 0x90d8U) {
        MtsLogLifecycle(A, 3);
        MtsFreeAdapter(A);
        return;
    }
    if (A->TimerHandle)
        NdisCancelTimerObject(A->TimerHandle);
    sky2_hw_down(A);
    RxWaitLoaned(A);
    FreeAdapter(A);
}

static VOID MiniportShutdown(NDIS_HANDLE Ctx, NDIS_SHUTDOWN_ACTION Action)
{
    PADAPTER A = Ctx;

    UNREFERENCED_PARAMETER(Action);
    // may run at high IRQL: registers only
    InterlockedExchange(&A->Halting, 1);
    if (A->DeviceId == 0x90d8U) return; /* no MMIO or logging at elevated IRQL */
    wr32(A, B0_IMSK, 0);
    wr8(A, B0_CTST, CS_RST_SET);
}

static NDIS_STATUS MiniportPause(NDIS_HANDLE Ctx, PNDIS_MINIPORT_PAUSE_PARAMETERS P)
{
    PADAPTER A = Ctx;
    UNREFERENCED_PARAMETER(P);
    // Rx indications are synchronous (RESOURCES); queued sends go back now
    PNET_BUFFER_LIST l;
    KIRQL            irql;

    InterlockedExchange(&A->Paused, 1);
    if (A->DeviceId == 0x90d8U) {
        MtsLogLifecycle(A, 1);
        return NDIS_STATUS_SUCCESS;
    }
    KeRaiseIrql(DISPATCH_LEVEL, &irql);
    NdisDprAcquireSpinLock(&A->TxLock);
    l = TxFlush(A, NDIS_STATUS_PAUSED);
    NdisDprReleaseSpinLock(&A->TxLock);
    if (l)
        NdisMSendNetBufferListsComplete(A->AdapterHandle, l, NDIS_SEND_COMPLETE_FLAGS_DISPATCH_LEVEL);
    KeLowerIrql(irql);
    RxWaitLoaned(A);
    return NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS MiniportRestart(NDIS_HANDLE Ctx, PNDIS_MINIPORT_RESTART_PARAMETERS P)
{
    PADAPTER A = Ctx;
    UNREFERENCED_PARAMETER(P);
    InterlockedExchange(&A->Paused, 0);
    if (A->DeviceId == 0x90d8U) MtsLogLifecycle(A, 2);
    IndicateLink(A);
    return NDIS_STATUS_SUCCESS;
}

static VOID MiniportDevicePnpEvent(NDIS_HANDLE Ctx, PNET_DEVICE_PNP_EVENT E)
{
    UNREFERENCED_PARAMETER(Ctx);
    UNREFERENCED_PARAMETER(E);
}

static NDIS_STATUS MiniportSetOptions(NDIS_HANDLE DriverHandle, NDIS_HANDLE DriverContext)
{
    UNREFERENCED_PARAMETER(DriverHandle);
    UNREFERENCED_PARAMETER(DriverContext);
    return NDIS_STATUS_SUCCESS;
}

static VOID DriverUnload(PDRIVER_OBJECT DriverObject)
{
    UNREFERENCED_PARAMETER(DriverObject);
    NdisMDeregisterMiniportDriver(gDriverHandle);
}

DRIVER_INITIALIZE DriverEntry;

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    NDIS_MINIPORT_DRIVER_CHARACTERISTICS ch;
    NDIS_STATUS st;

    NdisZeroMemory(&ch, sizeof(ch));
    ch.Header.Type = NDIS_OBJECT_TYPE_MINIPORT_DRIVER_CHARACTERISTICS;
    ch.Header.Revision = NDIS_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_2;
    ch.Header.Size = NDIS_SIZEOF_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_2;
    ch.MajorNdisVersion = NDIS_MINIPORT_MAJOR_VERSION;
    ch.MinorNdisVersion = NDIS_MINIPORT_MINOR_VERSION;
    ch.MajorDriverVersion = 1;
    ch.MinorDriverVersion = 0;
    ch.SetOptionsHandler = MiniportSetOptions;
    ch.InitializeHandlerEx = MiniportInitialize;
    ch.HaltHandlerEx = MiniportHalt;
    ch.UnloadHandler = DriverUnload;
    ch.PauseHandler = MiniportPause;
    ch.RestartHandler = MiniportRestart;
    ch.OidRequestHandler = MiniportOidRequest;
    ch.SendNetBufferListsHandler = MiniportSend;
    ch.ReturnNetBufferListsHandler = MiniportReturnNbls;
    ch.CancelSendHandler = MiniportCancelSend;
    ch.DevicePnPEventNotifyHandler = MiniportDevicePnpEvent;
    ch.ShutdownHandlerEx = MiniportShutdown;
    ch.CancelOidRequestHandler = MiniportCancelOid;

    LOG("driver loaded");
    st = NdisMRegisterMiniportDriver(DriverObject, RegistryPath, NULL, &ch, &gDriverHandle);
    return st == NDIS_STATUS_SUCCESS ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
}
