#!/usr/bin/env python3
"""Host tests of actual MTS observations and allowlisted PHY reads, one qualified restore and unpublished DMA allocations, descriptor layout and PCI capability reads."""
import os
from pathlib import Path
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[1] / "ps4gbe.c").read_text()
begin = source.index("/* Baikal MTS backend, M1 observation only.")
end = source.index("static NDIS_STATUS MiniportInitialize(", begin)
probe = source[begin:end]
life_begin = source.index("/* M3a: prove the NDIS registration", end)
life_end = source.index("static void sky2_hw_down(", life_begin)
lifecycle = source[life_begin:life_end]

# Only SMI command writes are permitted by the mock; no other writes or DMA API.
preamble = r'''#include <stdint.h>
#include <stdarg.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
typedef uint32_t ULONG;
typedef int32_t LONG;
typedef int64_t LONGLONG;
typedef uint64_t ULONGLONG;
typedef void *PVOID, *NDIS_HANDLE, *PDEVICE_OBJECT, *PSCATTER_GATHER_LIST;
typedef void VOID;
typedef uintptr_t ULONG_PTR;
typedef void MINIPORT_PROCESS_SG_LIST(PDEVICE_OBJECT,PVOID,PSCATTER_GATHER_LIST,PVOID);
#define TRUE 1
#define UNREFERENCED_PARAMETER(x) (void)(x)
typedef unsigned char *PUCHAR;
typedef int NDIS_STATUS;
typedef union { LONGLONG QuadPart; struct {ULONG LowPart; LONG HighPart;}; } PHYSICAL_ADDRESS, NDIS_PHYSICAL_ADDRESS;
typedef struct { struct { unsigned Type,Revision,Size; } Header; ULONG Flags, MaximumPhysicalMapping; MINIPORT_PROCESS_SG_LIST *ProcessSGListHandler; ULONG ScatterGatherListSize; } NDIS_SG_DMA_DESCRIPTION;
#define NDIS_OBJECT_TYPE_SG_DMA_DESCRIPTION 1
#define NDIS_SG_DMA_DESCRIPTION_REVISION_1 1
#define NDIS_SIZEOF_SG_DMA_DESCRIPTION_REVISION_1 sizeof(NDIS_SG_DMA_DESCRIPTION)
typedef struct { unsigned Type, Flags; union { struct {PHYSICAL_ADDRESS Start; ULONG Length;} Memory;} u;} CM_PARTIAL_RESOURCE_DESCRIPTOR, *PCM_PARTIAL_RESOURCE_DESCRIPTOR;
typedef struct { ULONG Count; CM_PARTIAL_RESOURCE_DESCRIPTOR PartialDescriptors[4];} NDIS_RESOURCE_LIST, *PNDIS_RESOURCE_LIST;
#define CmResourceTypeMemory 3
#define PCI_WHICHSPACE_CONFIG 0
#define NDIS_STATUS_SUCCESS 0
#define NDIS_STATUS_RESOURCE_CONFLICT 1
#define NDIS_STATUS_RESOURCES 2
#define NDIS_STATUS_NOT_SUPPORTED 3
#define NDIS_ERROR_CODE_RESOURCE_CONFLICT 10
#define NDIS_ERROR_CODE_UNSUPPORTED_CONFIGURATION 11
static ULONG regs[1024], pci[64];
static unsigned reads, maps, unmaps, fail_off, map_mode, stage_count[33], lastissues, lastBarHigh, lastBarValid;
static ULONG phy_log[4][7], dma_log[5][7], lifecycle_log[4][7], packet_log[7], stop_log[7], ring_log[7], quiet_log[7];
static unsigned dma_mode, dma_registered, dma_deregistered, dma_alloc_calls, dma_allocated, dma_freed;
static ULONG dma_corrupt_mode;
static ULONG dma_lengths[4]; static ULONGLONG dma_raw[4];
static _Alignas(4096) unsigned char dma_tokens[4][0x62000];
typedef unsigned char UCHAR;
#define NdisZeroMemory(p,n) memset((p),0,(n))
static void KeMemoryBarrier(void) {
    if (dma_corrupt_mode == 1) dma_tokens[0][0x3000] ^= 1;
    if (dma_corrupt_mode == 2) dma_tokens[1][0x3000+4] ^= 1;
    if (dma_corrupt_mode == 3) dma_tokens[2][0x5ffff] ^= 1;
}
static ULONG phy_values[14], smi_expected[]={0x4200,0x4300,0x5f00,0x4000,0x01471e20,0x1ee0,0x4100,0x4100,0x01471e20,0x1e60,0x01471e20,0x1ee0,0x4100,0x4100};
static unsigned smi_writes, smi_calls, smi_mode, smi_reads, sleeps, test_irql;
static unsigned data_writes, link_waits, link_delay, post_index, fail_write;
static unsigned stop_test, stop_writes, stop_failure;
static unsigned ring_test, ring_writes, ring_failure, quiet_pending_after, quiet_reads;
#define PASSIVE_LEVEL 0
static unsigned KeGetCurrentIrql(void) { return test_irql; }
static ULONGLONG expectedPa;
static ULONG NdisMGetBusData(NDIS_HANDLE h, unsigned space, unsigned off, void *out, unsigned len) {
    (void)h; (void)space; assert(len==4);
    assert(off<=0xfc && !(off&3));
    if (off==fail_off) return 0;
    if (off==0x88 && quiet_pending_after && ++quiet_reads >= quiet_pending_after) pci[off/4] |= 0x00200000U;
    memcpy(out,&pci[off/4],4); return 4;
}
static NDIS_STATUS NdisMMapIoSpace(PVOID *out, NDIS_HANDLE h, PHYSICAL_ADDRESS pa, ULONG len) {
    (void)h; ++maps; assert((ULONGLONG)pa.QuadPart==expectedPa && len==0x1000);
    if (map_mode==1) return NDIS_STATUS_RESOURCE_CONFLICT;
    if (map_mode==2) return NDIS_STATUS_SUCCESS;
    *out=regs; return NDIS_STATUS_SUCCESS;
}
static void NdisMUnmapIoSpace(NDIS_HANDLE h, PVOID va, ULONG len) {
    (void)h; ++unmaps; assert(va==regs && len==4096);
}
static ULONG READ_REGISTER_ULONG(volatile ULONG *p) {
    assert(p>=regs && p<regs+1024); ++reads;
    if (p==regs && smi_calls) {
        ++smi_reads;
        if (smi_mode==6 && smi_calls==6 && smi_reads>=2) return 0;
    }
    return *p;
}
static void WRITE_REGISTER_ULONG(volatile ULONG *p, ULONG value) {
    if (ring_test && (!stop_test || stop_writes>=4) && p != regs) {
        ++ring_writes;
        unsigned off=(unsigned)(p-regs)*4;
        if(off==0x54) assert(value==0x007ffffaU || value==0x1018U);
        else if(off==0x44) assert(value==0x10000000U);
        else if(off==0x48) assert(value==0x10004000U);
        else if(off==0x3c) assert(value==0x10000000U || value==0x10000fa0U);
        else if(off==0x40) assert(value==0x10004000U || value==0x10004150U);
        else assert(0 && "unexpected hardware write");
        if (ring_failure==1 && off==0x3c && value==0x10000000U) return;
        if (ring_failure==2 && off==0x40 && value==0x10004000U) return;
        if (ring_failure==4 && off==0x3c && value==0x10000fa0U) return;
        *p=value;
        if (ring_failure==5 && off==0x44) regs[0x34/4]=1;
        return;
    }
    if (stop_test && p != regs) {
        ++stop_writes;
        if (p==regs+0x54/4) {
            assert(value==0x007ffffa || value==0x1018);
            *p=value;
        } else {
            assert((p==regs+0x34/4 || p==regs+0x38/4) && value==2);
            *p=(stop_failure==1 && p==regs+0x34/4) ? 2 : 0;
            if(stop_failure==2 && p==regs+0x38/4) regs[0x3c/4]+=16;
        }
        return;
    }
    /* Any other non-SMI write or non-allowlisted command fails the test. */
    assert(p==regs); ++smi_writes;
    if (value==0x8000) {
        assert((smi_writes&1)==1);
        regs[0]=smi_mode==1 ? 0x8000 : 0; smi_reads=0;
        return;
    }
    post_index=smi_calls;
    if (phy_values[5]==0 && smi_calls>=8) post_index+=2;
    assert((smi_writes&1)==0 && post_index<14 && value==smi_expected[post_index]);
    ++smi_calls; smi_reads=0;
    if (value==0x1e60) {
        assert(phy_values[5]==0x10 && data_writes==0);
        ++data_writes;
        if (fail_write) { regs[0]=0x4000; return; }
    }
    if (smi_mode==2 || smi_mode==5) regs[0]=0x4000;
    else if (smi_mode==3) regs[0]=0xc000;
    else if (smi_mode==4) regs[0]=~0U;
    else regs[0]=(phy_values[post_index]<<16)|0x8000;
}
static void NdisMSleep(ULONG us) {
    assert(test_irql==PASSIVE_LEVEL);
    if (us==50000) {
        ++link_waits;
        if (link_waits==link_delay) regs[4/4]|=1;
        return;
    }
    assert(us==1000); ++sleeps;
    if(ring_test && ring_failure==3) regs[0x40/4]+=16;
    if(smi_mode==5) regs[0]=(phy_values[post_index]<<16)|0x8000;
}
/* Mock backed common buffers; no device sees these addresses. */
static NDIS_STATUS NdisMRegisterScatterGatherDma(NDIS_HANDLE h, NDIS_SG_DMA_DESCRIPTION *desc, NDIS_HANDLE *handle) {
    (void)h; ++dma_registered;
    assert(desc->Header.Type==1 && desc->Header.Revision==1 && desc->Flags==0 && desc->MaximumPhysicalMapping==0x600 && desc->ProcessSGListHandler);
    if (dma_mode==2) { *handle=NULL; return 3; }
    *handle=(void*)dma_tokens; desc->ScatterGatherListSize=128; return 0;
}
static ULONG NdisMGetDmaAlignment(NDIS_HANDLE h) { (void)h; return dma_mode==3 ? 3 : (dma_mode==10 ? 0x400 : (dma_mode==12 ? 1 : 64)); }
static void NdisMAllocateSharedMemory(NDIS_HANDLE h, ULONG n, int cached, PVOID *cpu, NDIS_PHYSICAL_ADDRESS *pa) {
    (void)h; assert(cached==1 && dma_registered==1 && dma_alloc_calls<4);
    unsigned i=dma_alloc_calls++;
    assert(n==(i<2?0x8000:0x61000)); 
    if(dma_mode==4 && i==2) { *cpu=NULL; pa->QuadPart=0; return; }
    ULONGLONG base=0x20001000ULL+i*0x100000ULL;
    if(dma_mode==12 && i<2) base=0x7fdd0000ULL-i*0x8000ULL;
    if(dma_mode==5 && i==0) base=0x100000000ULL;
    if(dma_mode==6 && i==1) base=dma_raw[0]+0x1000;
    if(dma_mode==7 && i==0) base=0x10001000ULL;
    if(dma_mode==8 && i==0) base=0xfffff000ULL;
    if(dma_mode==9 && i==0) base+=1;
    dma_lengths[i]=n; dma_raw[i]=base;
    memset(dma_tokens[i],0xa5,sizeof dma_tokens[i]);
    *cpu=dma_tokens[i]; pa->QuadPart=base; ++dma_allocated;
}
static void NdisMFreeSharedMemory(NDIS_HANDLE h, ULONG n, int cached, PVOID cpu, NDIS_PHYSICAL_ADDRESS pa) {
    (void)h; assert(cached==1 && dma_allocated>dma_freed && !dma_deregistered);
    unsigned i=dma_allocated-1-dma_freed;
    assert(cpu==(void*)dma_tokens[i] && n==dma_lengths[i] && (ULONGLONG)pa.QuadPart==dma_raw[i]);
    ++dma_freed;
}
static void NdisMDeregisterScatterGatherDma(NDIS_HANDLE d) {
    assert(d==(void*)dma_tokens && dma_allocated==dma_freed); ++dma_deregistered;
    if(dma_mode==11) regs[0x44/4]+=0x4000; /* injected external modification */
}
static void NdisWriteErrorLogEntry(NDIS_HANDLE h, int err, ULONG n, ...) {
    (void)h; (void)err; va_list v; va_start(v,n);
    /* Marker has type unsigned long in the host test, Windows ULONG on target. */
    assert(va_arg(v,unsigned long)==0x4d545330UL); ULONG stage=va_arg(v,ULONG);
    assert(stage>=1 && stage<=32); ++stage_count[stage];
    const unsigned expected[]={0,3,3,8,4,7,8,7,5,7,0,0,0,9,9,9,9,9,9,9,9,9,9,9,9,9,9,0,9,9,9,9,9}; assert(n==expected[stage]);
    for (ULONG i=2;i<n;i++) {
        ULONG x=va_arg(v,ULONG);
        if(stage==8 && i==4) lastissues=x;
        if(stage==9 && i==5) lastBarHigh=x;
        if(stage==9 && i==6) lastBarValid=x;
        if(stage>=14 && stage<=17) phy_log[stage-14][i-2]=x;
        if(stage>=18 && stage<=22) dma_log[stage-18][i-2]=x;
        if(stage>=23 && stage<=26) lifecycle_log[stage-23][i-2]=x;
        if(stage==29) packet_log[i-2]=x;
        if(stage==30) stop_log[i-2]=x;
        if(stage==31) ring_log[i-2]=x;
        if(stage==32) quiet_log[i-2]=x;
    }
    va_end(v);
}
'''
lifecycle_shim = r'''// Minimal host shim to exercise the real MTS NDIS storage/lifetime code.
#define NormalPoolPriority 1U
#define NDIS_OBJECT_TYPE_DEFAULT 2U
#define NET_BUFFER_LIST_POOL_PARAMETERS_REVISION_1 3U
#define NDIS_SIZEOF_NET_BUFFER_LIST_POOL_PARAMETERS_REVISION_1 4U
#define NDIS_PROTOCOL_ID_DEFAULT 5U
#define NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES 6U
#define NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES_REVISION_2 7U
#define NDIS_SIZEOF_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES_REVISION_2 8U
#define NdisMedium802_3 9U
#define NdisPhysicalMedium802_3 10U
#define MediaConnectStateDisconnected 11U
#define MediaDuplexStateUnknown 12U
#define NDIS_MAC_OPTION_COPY_LOOKAHEAD_DATA 13U
#define NDIS_MAC_OPTION_TRANSFERS_NOT_PEND 14U
#define NDIS_MAC_OPTION_NO_LOOPBACK 15U
#define NDIS_PACKET_TYPE_DIRECTED 16U
#define NDIS_PACKET_TYPE_MULTICAST 17U
#define NDIS_PACKET_TYPE_ALL_MULTICAST 18U
#define NDIS_PACKET_TYPE_BROADCAST 19U
#define NDIS_PACKET_TYPE_PROMISCUOUS 20U
#define NET_IF_ACCESS_BROADCAST 21U
#define NET_IF_DIRECTION_SENDRECEIVE 22U
#define NET_IF_CONNECTION_DEDICATED 23U
#define IF_TYPE_ETHERNET_CSMACD 24U
#define NDIS_STATISTICS_XMIT_OK_SUPPORTED 25U
#define NDIS_STATISTICS_RCV_OK_SUPPORTED 26U
#define NDIS_STATISTICS_XMIT_ERROR_SUPPORTED 27U
#define NDIS_STATISTICS_RCV_ERROR_SUPPORTED 28U
#define NDIS_STATISTICS_RCV_NO_BUFFER_SUPPORTED 29U
#define NDIS_STATISTICS_DIRECTED_FRAMES_RCV_SUPPORTED 30U
#define NDIS_STATISTICS_MULTICAST_FRAMES_RCV_SUPPORTED 31U
#define NDIS_STATISTICS_BROADCAST_FRAMES_RCV_SUPPORTED 32U
#define NDIS_STATISTICS_DIRECTED_FRAMES_XMIT_SUPPORTED 33U
#define NDIS_STATISTICS_MULTICAST_FRAMES_XMIT_SUPPORTED 34U
#define NDIS_STATISTICS_BROADCAST_FRAMES_XMIT_SUPPORTED 35U
#define NDIS_STATISTICS_BYTES_RCV_SUPPORTED 36U
#define NDIS_STATISTICS_BYTES_XMIT_SUPPORTED 37U
#define NDIS_STATISTICS_GEN_STATISTICS_SUPPORTED 38U
#define NdisPauseFunctionsUnsupported 39U
#include <stdlib.h>
#define FALSE 0
#define ETH_ALEN 6
#define ETH_DATA_LEN 1500
#define MAX_MCAST 32
#define PS4GBE_TAG 42
#define NDIS_STATUS_INVALID_DATA 4
#define NDIS_LINK_SPEED_UNKNOWN UINT64_MAX
#define NdisMoveMemory(d,s,n) memcpy(d,s,n)
typedef struct {ULONG Type,Revision,Size;} OBJ_HEADER;
typedef struct { OBJ_HEADER Header; ULONG ProtocolId,fAllocateNetBuffer,PoolTag; } NET_BUFFER_LIST_POOL_PARAMETERS;
typedef struct _NB {PUCHAR data; ULONG length; struct _NB *next;} NB,*PNET_BUFFER;
typedef struct {NDIS_HANDLE SourceHandle; NB nb;} NBL,*PNET_BUFFER_LIST;
#define NET_BUFFER_LIST_FIRST_NB(nbl) (&(nbl)->nb)
#define NET_BUFFER_NEXT_NB(nb) ((nb)->next)
#define NET_BUFFER_DATA_LENGTH(nb) ((nb)->length)
typedef struct {
    OBJ_HEADER Header;
    ULONG MediaType,PhysicalMediumType,MtuSize,MediaConnectState,MediaDuplexState,LookaheadSize;
    ULONGLONG MaxXmitLinkSpeed,MaxRcvLinkSpeed,XmitLinkSpeed,RcvLinkSpeed;
    void *PowerManagementCapabilitiesEx;
    ULONG MacOptions,SupportedPacketFilters,MaxMulticastListSize,MacAddressLength;
    UCHAR PermanentMacAddress[6],CurrentMacAddress[6];
    ULONG AccessType,DirectionType,ConnectionType,IfType,IfConnectorPresent,SupportedStatistics,SupportedPauseFunctions;
    ULONG *SupportedOidList,SupportedOidListLength;
} NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES,*PNDIS_MINIPORT_ADAPTER_ATTRIBUTES;
typedef ULONG *PNDIS_OID;
static const ULONG gMtsSupportedOids[]={1,2,3};
typedef struct {
    NDIS_HANDLE AdapterHandle,NblPool;
    MTS_DMA_STATE *MtsDma;
    PUCHAR MtsRxIndication, RxMdl[256];
    PNET_BUFFER_LIST RxNbl[256];
    UCHAR PermAddr[6],CurrAddr[6];
    ULONG Paused,Halting,TxLock,PollLock,OptRxLoan,OptRxCsum,OptTxCsum,OptLso,CsumRx,CsumTx,LsoOn;
} ADAPTER,*PADAPTER;
static unsigned lm, ln, lpool, lmem, lspin, alloc_calls, fail_mem, fail_mdl, fail_nbl, fail_buf, fail_attr, fail_pool, reset_queries;
static int ValidEther(const UCHAR *a) {return !(a[0]&1) && (a[0]|a[1]|a[2]|a[3]|a[4]|a[5]);}
static void MtsResetInterfaceProbe(NDIS_HANDLE h) {(void)h; ++reset_queries;}
#define NT_SUCCESS(x) ((x)==0)
static NDIS_STATUS MtsGlueQuery(NDIS_HANDLE h) {(void)h; return 3;}
static void *NdisAllocateMemoryWithTagPriority(NDIS_HANDLE h,ULONG n,ULONG tag,ULONG pri) {
    (void)h;(void)tag;(void)pri; if(++alloc_calls==fail_mem) return NULL;
    ++lmem; return calloc(1,n);
}
static void NdisFreeMemory(void *p,ULONG n,ULONG flags) {(void)n;(void)flags;assert(lmem);--lmem;free(p);}
static void *NdisAllocateNetBufferListPool(NDIS_HANDLE h,NET_BUFFER_LIST_POOL_PARAMETERS *pp) {
    (void)h;assert(pp->fAllocateNetBuffer); if(fail_pool) return NULL; ++lpool; return &lpool;
}
static void NdisFreeNetBufferListPool(void *p) {assert(p==&lpool && lpool==1 && ln==0);--lpool;}
static PUCHAR NdisAllocateMdl(NDIS_HANDLE h,PUCHAR p,ULONG n) {
    (void)h; assert(n==0x600); if(lm+1==fail_mdl)return NULL; ++lm;return p;
}
static void NdisFreeMdl(PUCHAR p) {assert(p && lm);--lm;}
static PNET_BUFFER_LIST NdisAllocateNetBufferAndNetBufferList(void *pool,ULONG c,ULONG b,PUCHAR mdl,ULONG off,ULONG n) {
    (void)c;(void)b;assert(pool==&lpool && mdl && off==0 && n==0x600);
    if(ln+1==fail_nbl)return NULL;
    NBL *r=calloc(1,sizeof *r);++ln;r->nb.data=mdl;r->nb.length=n;return r;
}
static void NdisFreeNetBufferList(PNET_BUFFER_LIST p) {assert(p && ln);--ln;free(p);}
static PUCHAR NdisGetDataBuffer(PNET_BUFFER nb,ULONG n,void *storage,ULONG align,ULONG off) {
    assert(n==0x600 && !storage && align==1 && !off);
    return ln==fail_buf ? NULL : nb->data;
}
static NDIS_STATUS NdisMSetMiniportAttributes(NDIS_HANDLE h,PNDIS_MINIPORT_ADAPTER_ATTRIBUTES gen) {
    (void)h;assert(gen->MediaConnectState==MediaConnectStateDisconnected &&
        gen->XmitLinkSpeed==NDIS_LINK_SPEED_UNKNOWN && gen->RcvLinkSpeed==NDIS_LINK_SPEED_UNKNOWN &&
        gen->PowerManagementCapabilitiesEx==NULL && gen->PermanentMacAddress[0]==2);
    return fail_attr ? NDIS_STATUS_INVALID_DATA : NDIS_STATUS_SUCCESS;
}
static void NdisFreeSpinLock(ULONG *p) {(void)p; ++lspin;}
'''
cases = r'''static NDIS_RESOURCE_LIST r;
#define MtsProbe(h,r) MtsProbeEx(h,r,NULL,NULL,0)
static void setup(void) {
    memset(pci,0,sizeof pci); memset(regs,0,sizeof regs); memset(stage_count,0,sizeof stage_count);
    maps=unmaps=reads=map_mode=lastissues=lastBarHigh=lastBarValid=0; fail_off=~0U;
    smi_writes=smi_calls=smi_mode=smi_reads=sleeps=test_irql=0;
    stop_test=stop_writes=stop_failure=0;
    ring_test=ring_writes=ring_failure=quiet_pending_after=quiet_reads=0;
    data_writes=link_waits=post_index=fail_write=0; link_delay=1;
    memset(phy_log,0,sizeof phy_log); memset(dma_log,0,sizeof dma_log);
    dma_mode=dma_registered=dma_deregistered=dma_alloc_calls=dma_allocated=dma_freed=dma_corrupt_mode=0;
    expectedPa=0xc2000000ULL;
    pci[0x10/4]=0xc2000000U; pci[4/4]=0x0546; pci[8/4]=0x02000000;
    r=(NDIS_RESOURCE_LIST){0}; r.Count=1; r.PartialDescriptors[0].Type=3;
    r.PartialDescriptors[0].u.Memory.Start.QuadPart=0xc2000000ULL;
    r.PartialDescriptors[0].u.Memory.Length=4096;
    regs[4/4]=0xb18; regs[8/4]=0x0f597c00; regs[0x10/4]=0x85;
    regs[0x14/4]=0x0201; regs[0x18/4]=0x02030405; regs[0x54/4]=0x1018;
}
static void phy_setup(void) {
    setup(); pci[4]=0xc2000004U; pci[1]=0x00100546U; pci[2]=0x08800100U;
    regs[0]=0x79498100; regs[0x7c/4]=0x017d7840;
    ULONG samples[]={0x03a2,0x9441,0,0x1040,0,0x10,0x7969,0x7969,0,0,0,0,0x7969,0x796d};
    memcpy(phy_values,samples,sizeof samples);
}
static void dma_setup(unsigned mode) {
    phy_setup(); dma_mode=mode;
    regs[0x44/4]=0x10000000; regs[0x48/4]=0x10004000;
}
int main(void) {
    setup(); assert(MtsProbe(NULL,&r)==3 && maps==1 && unmaps==1 && reads==21 && lastissues==0);
    assert(stage_count[3]==1 && stage_count[6]==1 && stage_count[7]==1 && stage_count[8]==1 && stage_count[13]==1);
    setup(); regs[0x34/4]=1; assert(MtsProbe(NULL,&r)==3 && lastissues==2);
    setup(); regs[4/4]=~0U; assert(MtsProbe(NULL,&r)==3 && (lastissues&5)==5);
    setup(); regs[0x14/4]=0x0101; assert(MtsProbe(NULL,&r)==3 && (lastissues&16));
    setup(); fail_off=0x10; assert(MtsProbe(NULL,&r)==1 && maps==0 && stage_count[1]==1);
    setup(); pci[1]=0; assert(MtsProbe(NULL,&r)==1 && maps==0 && stage_count[1]==1);
    setup(); pci[4]=1; assert(MtsProbe(NULL,&r)==1 && maps==0);
    setup(); assert(MtsProbe(NULL,NULL)==1 && maps==0);
    setup(); r.PartialDescriptors[0].u.Memory.Length=16384; assert(MtsProbe(NULL,&r)==1 && maps==0 && stage_count[4]==1 && stage_count[5]==1);
    setup(); r.Count=2; r.PartialDescriptors[1]=r.PartialDescriptors[0]; assert(MtsProbe(NULL,&r)==1 && maps==0 && stage_count[5]==2);
    setup(); map_mode=1; assert(MtsProbe(NULL,&r)==1 && reads==0 && unmaps==0 && stage_count[2]==1);
    setup(); map_mode=2; assert(MtsProbe(NULL,&r)==2 && reads==0 && unmaps==0 && stage_count[2]==1);
    /* Actual CUH-2002B report: memory BAR type 64-bit, upper zero. */
    setup(); pci[4]=0xc2000004U; assert(MtsProbe(NULL,&r)==3 && maps==1 && reads==21 && lastBarValid==1 && lastBarHigh==0 && stage_count[9]==1);
    setup(); pci[4]=0xc2000004U; fail_off=0x14; assert(MtsProbe(NULL,&r)==1 && maps==0 && lastBarValid==0 && stage_count[1]==1);
    setup(); pci[4]=0xc2000004U; pci[5]=1; expectedPa=0x1c2000000ULL; r.PartialDescriptors[0].u.Memory.Start.QuadPart=expectedPa;
    assert(MtsProbe(NULL,&r)==3 && maps==1 && unmaps==1 && lastBarHigh==1 && lastBarValid==1);
    setup(); pci[4]=0xc2000004U; pci[5]=1; assert(MtsProbe(NULL,&r)==1 && maps==0 && stage_count[4]==1);
    setup(); pci[4]=0xc2000002U; assert(MtsProbe(NULL,&r)==1 && maps==0 && lastBarValid==0);
    setup(); pci[4]=0xc2000006U; assert(MtsProbe(NULL,&r)==1 && maps==0 && lastBarValid==0);
    setup(); pci[4]=0xc2000014U; assert(MtsProbe(NULL,&r)==1 && maps==0 && lastBarValid==0);
    setup(); pci[4]=0xc2000008U; pci[5]=0xdeadbeefU; assert(MtsProbe(NULL,&r)==3 && maps==1 && lastBarHigh==0);
    setup(); pci[4]=0x00000004U; pci[5]=0; assert(MtsProbe(NULL,&r)==1 && maps==0 && lastBarValid==0);
    /* Hardware-like PHY read sequence. All observations still unmap and
     * deliberately fail NDIS start. Only the exact MMD zero write is allowed. */
    phy_setup(); assert(MtsProbe(NULL,&r)==3 && smi_calls==14 && smi_writes==28 && data_writes==1 && unmaps==1);
    assert(phy_log[0][0]==0 && phy_log[0][2]==0x03a2 && phy_log[0][3]==0x9441 && phy_log[0][5]==0x1040);
    assert(phy_log[1][2]==0x10 && phy_log[1][3]==0x7969 && phy_log[1][4]==0x7969);
    phy_setup(); regs[0]=0x4000; assert(MtsProbe(NULL,&r)==3 && smi_writes==0 && phy_log[0][0]==4);
    phy_setup(); regs[0]=~0U; assert(MtsProbe(NULL,&r)==3 && smi_writes==0 && phy_log[0][0]==3);
    phy_setup(); smi_mode=1; assert(MtsProbe(NULL,&r)==3 && smi_writes==1 && phy_log[0][0]==5);
    phy_setup(); smi_mode=2; assert(MtsProbe(NULL,&r)==3 && smi_writes==2 && sleeps==10 && phy_log[0][0]==6);
    phy_setup(); smi_mode=3; assert(MtsProbe(NULL,&r)==3 && smi_writes==2 && phy_log[0][0]==7);
    phy_setup(); smi_mode=4; assert(MtsProbe(NULL,&r)==3 && smi_writes==2 && phy_log[0][0]==3);
    phy_setup(); smi_mode=5; assert(MtsProbe(NULL,&r)==3 && smi_writes==28 && sleeps==14 && phy_log[0][0]==0);
    phy_setup(); smi_mode=6; assert(MtsProbe(NULL,&r)==3 && smi_calls==6 && phy_log[0][0]==8);
    phy_setup(); phy_values[0]=0xffff; assert(MtsProbe(NULL,&r)==3 && smi_calls==2 && phy_log[0][0]==9);
    phy_setup(); phy_values[2]=1; assert(MtsProbe(NULL,&r)==3 && smi_calls==4 && phy_log[0][0]==10);
    phy_setup(); phy_values[3]=0; assert(MtsProbe(NULL,&r)==3 && smi_calls==4 && phy_log[0][0]==10);
    phy_setup(); regs[4/4]=0; assert(MtsProbe(NULL,&r)==3 && smi_writes==0 && phy_log[0][0]==1);
    phy_setup(); regs[0x34/4]=1; assert(MtsProbe(NULL,&r)==3 && smi_writes==0 && phy_log[0][0]==1);
    phy_setup(); test_irql=2; assert(MtsProbe(NULL,&r)==3 && smi_writes==0 && phy_log[0][0]==2);
    phy_setup(); regs[0x7c/4]=0; assert(MtsProbe(NULL,&r)==3 && smi_writes==0 && phy_log[0][0]==1);
    phy_setup(); ULONG v,last; assert(MtsMdioReadPhase((PUCHAR)regs,0x1e60,&v,&last)==11 && smi_writes==0);
    /* M1b: one qualified write, readback, bounded wait and no engine writes. */
    phy_setup(); assert(MtsProbe(NULL,&r)==3 && data_writes==1 && phy_log[2][0]==0 && phy_log[2][3]==0 && phy_log[2][4]==1 && phy_log[2][5]==0xb19 && phy_log[3][2]==0x796d);
    phy_setup(); phy_values[5]=0; assert(MtsProbe(NULL,&r)==3 && data_writes==0 && smi_calls==12 && phy_log[2][0]==0 && phy_log[2][4]==0);
    phy_setup(); phy_values[5]=0x11; assert(MtsProbe(NULL,&r)==3 && data_writes==0 && smi_calls==8 && phy_log[2][0]==12);
    phy_setup(); phy_values[7]=0xffff; assert(MtsProbe(NULL,&r)==3 && data_writes==0 && smi_calls==8 && phy_log[2][0]==14);
    phy_setup(); phy_values[11]=0x10; assert(MtsProbe(NULL,&r)==3 && data_writes==1 && smi_calls==12 && phy_log[2][0]==13 && link_waits==0);
    phy_setup(); fail_write=1; assert(MtsProbe(NULL,&r)==3 && data_writes==1 && smi_calls==10 && phy_log[2][0]==6 && phy_log[2][4]==1 && sleeps==10);
    phy_setup(); link_delay=999; phy_values[13]=0x7969; assert(MtsProbe(NULL,&r)==3 && data_writes==1 && link_waits==20 && phy_log[2][0]==0 && phy_log[2][5]==0xb18 && phy_log[3][2]==0x7969);
    phy_setup(); phy_values[13]=0xffff; assert(MtsProbe(NULL,&r)==3 && data_writes==1 && phy_log[2][0]==14);
    phy_setup(); phy_values[0]=0xffff; assert(MtsProbe(NULL,&r)==3 && stage_count[16]==0 && data_writes==0);
    /* M2a: NDIS 32-bit registration, alignment, cleanup and refusal. */
    dma_setup(1); assert(MtsProbe(NULL,&r)==3 && dma_registered==1 && dma_allocated==4 && dma_freed==4 && dma_deregistered==1 && dma_log[0][0]==0 && dma_log[0][4]==4 && dma_log[0][5]==4 && stage_count[19]==4 && unmaps==1);
    assert(dma_log[2][1]==0x10000000 && dma_log[2][3]==0x10000000 && dma_log[2][2]==dma_log[2][4]);
    dma_setup(2); assert(MtsProbe(NULL,&r)==3 && dma_log[0][0]==2 && dma_allocated==0 && dma_deregistered==0);
    dma_setup(3); assert(MtsProbe(NULL,&r)==3 && dma_log[0][0]==3 && dma_allocated==0 && dma_deregistered==1);
    dma_setup(4); assert(MtsProbe(NULL,&r)==3 && dma_log[0][0]==4 && dma_allocated==2 && dma_freed==2 && dma_deregistered==1);
    dma_setup(5); assert(MtsProbe(NULL,&r)==3 && dma_log[0][0]==5 && dma_allocated==1 && dma_freed==1 && dma_deregistered==1);
    dma_setup(6); assert(MtsProbe(NULL,&r)==3 && dma_log[0][0]==7 && dma_allocated==2 && dma_freed==2 && dma_deregistered==1);
    dma_setup(7); assert(MtsProbe(NULL,&r)==3 && dma_log[0][0]==8 && dma_allocated==1 && dma_freed==1 && dma_deregistered==1);
    dma_setup(8); assert(MtsProbe(NULL,&r)==3 && dma_log[0][0]==5 && dma_freed==1);
    dma_setup(9); assert(MtsProbe(NULL,&r)==3 && dma_log[0][0]==3 && dma_freed==1);
    dma_setup(10); assert(MtsProbe(NULL,&r)==3 && dma_log[0][0]==3 && dma_freed==0 && dma_deregistered==1);
    dma_setup(11); assert(MtsProbe(NULL,&r)==3 && dma_log[0][0]==9 && dma_freed==4 && dma_deregistered==1);
    dma_setup(1); regs[0x44/4]=0; assert(MtsProbe(NULL,&r)==3 && dma_registered==0 && dma_log[0][0]==1);
    dma_setup(1); phy_values[11]=0x10; assert(MtsProbe(NULL,&r)==3 && dma_registered==0 && stage_count[18]==0);
    /* Pure layout, including 16 KiB alignment subrange and 32-bit edges. */
    MTS_DMA_EXTENT e={.Cpu=dma_tokens[0], .Raw.QuadPart=0x20001000, .RawLength=0x8000, .UsableLength=0x4000, .Alignment=0x4000};
    assert(MtsDmaPlan(&e,NULL,0,0x10000000,0x10004000,64)==0 && e.Logical==0x20004000);
    e.RawLength=0x4000; assert(MtsDmaPlan(&e,NULL,0,0x10000000,0x10004000,64)==6 && e.Logical==0);
    assert(MtsDmaRangeValid(0xffffc000ULL,0x4000) && !MtsDmaRangeValid(0xffffc000ULL,0x4001) && !MtsDmaRangeValid(0,1));
    /* M2b: verify backing memory, alignment padding, ownership and wrap. */
    dma_setup(1); assert(MtsProbe(NULL,&r)==3 && dma_log[3][0]==0 &&
        dma_log[3][1]==256 && dma_log[3][2]==256 && dma_log[3][3]==0xc6000 &&
        stage_count[21]==1 && dma_freed==4);
    ULONG word;
    memcpy(&word,dma_tokens[0]+0x3000,4); assert(word==0x80000000U);
    memcpy(&word,dma_tokens[0]+0x3000+255*16,4); assert(word==0xc0000000U);
    memcpy(&word,dma_tokens[0]+0x3000+255*16+8,4); assert(word==0xffff0000U);
    memcpy(&word,dma_tokens[1]+0x3000+255*16,4); assert(word==0x40000600U);
    memcpy(&word,dma_tokens[1]+0x3000+255*16+4,4); assert(word==0x20360a00U);
    assert(dma_tokens[0][0x2fff]==0xa5 && dma_tokens[0][0x7000]==0xa5 &&
        dma_tokens[3][0x60000]==0xa5);
    for (unsigned fail=1;fail<=3;fail++) {
        dma_setup(1); dma_corrupt_mode=fail;
        assert(MtsProbe(NULL,&r)==3 && dma_log[3][0]==10 && dma_log[0][0]==10 &&
            dma_freed==4 && dma_deregistered==1);
    }
    dma_setup(4); assert(MtsProbe(NULL,&r)==3 && stage_count[21]==0 &&
        dma_tokens[0][0x3000]==0xa5 && dma_tokens[1][0x3000]==0xa5);
    dma_setup(12); assert(MtsProbe(NULL,&r)==3 && dma_log[0][3]==1 && dma_log[3][0]==0 &&
        dma_log[3][4]==0x7fdd0000 && dma_log[3][5]==0x7fdc8000 && dma_freed==4);
    /* DMA alignment=1 still needs 4-byte alignment for CPU descriptor words. */
    e.RawLength=0x8000; e.Raw.QuadPart=0x20001001;
    assert(MtsDmaPlan(&e,NULL,0,0x10000000,0x10004000,4)==3);

    /* Standard PCI cap chain: MSI -> PCIe -> MSI-X, simulated FLR/pending. */
    dma_setup(1);
    pci[0x34/4]=0x40; pci[0x40/4]=0x00015005;
    pci[0x50/4]=0x00026010; pci[0x54/4]=0x10000000; pci[0x58/4]=0x00200000;
    pci[0x60/4]=0x80000011;
    assert(MtsProbe(NULL,&r)==3 && dma_log[4][0]==0 && dma_log[4][1]==3 &&
        dma_log[4][2]==0x50 && dma_log[4][4]==0x10000000 &&
        dma_log[4][5]==0x00200000 && dma_log[4][6]==15);
    pci[0x60/4]=0x00004011; MtsPciCapabilities(NULL,pci[1]); assert(dma_log[4][0]==4);
    pci[0x60/4]=0x00000011; fail_off=0x54; MtsPciCapabilities(NULL,pci[1]); assert(dma_log[4][0]==2);
    fail_off=~0U; pci[0x34/4]=0x41; MtsPciCapabilities(NULL,pci[1]); assert(dma_log[4][0]==4);
    pci[0x34/4]=0xfc; pci[0xfc/4]=0x00020010; MtsPciCapabilities(NULL,pci[1]); assert(dma_log[4][0]==4);
    pci[0x34/4]=0x40; pci[0x40/4]=0x5; MtsPciCapabilities(NULL,pci[1]); assert(dma_log[4][0]==5);
    MtsPciCapabilities(NULL,0x546); assert(dma_log[4][0]==1);
    pci[0x0c/4]=0x00010000; MtsPciCapabilities(NULL,pci[1]); assert(dma_log[4][0]==3);
    pci[0x0c/4]=0; pci[0x34/4]=0; MtsPciCapabilities(NULL,pci[1]); assert(dma_log[4][0]==4);
    pci[0x34/4]=0x50; pci[0x50/4]=0x00025410; MtsPciCapabilities(NULL,pci[1]); assert(dma_log[4][0]==4);
    /* M3a: retain only a completely verified unpublished generation.
     * Halt/failure cleanup must free every extent and deregister exactly once. */
    MTS_DMA_STATE held = {0}; UCHAR mac[6]={0};
    dma_setup(12); assert(MtsProbeEx(NULL,&r,&held,mac,0)==0 &&
        dma_log[0][0]==0 && dma_allocated==4 && dma_freed==0 && !dma_deregistered && held.Dma && unmaps==1);
    assert(mac[0]==2 && mac[1]==1 && mac[2]==2 && mac[3]==3 && mac[4]==4 && mac[5]==5);
    assert(MtsFreeUnpublishedDma(NULL,held.Extent,held.Dma)==4 && dma_freed==4 && dma_deregistered==1);
    held=(MTS_DMA_STATE){0}; dma_setup(4);
    assert(MtsProbeEx(NULL,&r,&held,mac,0)==3 && !held.Dma && dma_freed==2 && dma_deregistered==1);
    held=(MTS_DMA_STATE){0}; dma_setup(1); dma_corrupt_mode=2;
    assert(MtsProbeEx(NULL,&r,&held,mac,0)==3 && !held.Dma && dma_freed==4 && dma_deregistered==1);
    /* Actual storage start/cleanup tested against mock NDIS APIs.
     * No fake hardware actions, all buffers private. */
    for (unsigned mode=0;mode<8;mode++) {
        dma_setup(12);
        lm=ln=lpool=lspin=alloc_calls=reset_queries=0;
        fail_mem=fail_mdl=fail_nbl=fail_buf=fail_attr=fail_pool=0;
        ADAPTER *a=calloc(1,sizeof *a); lmem=1;
        if(mode==1) fail_mem=1;
        if(mode==2) fail_mem=2;
        if(mode==3) fail_pool=1;
        if(mode==4) fail_mdl=17;
        if(mode==5) fail_nbl=17;
        if(mode==6) fail_buf=17;
        if(mode==7) fail_attr=1;
        NDIS_STATUS st=MtsStartAdapter(a,&r);
        if(mode==0) {
            assert(st==0 && a->Paused && lm==256 && ln==256 && lpool==1 &&
                lifecycle_log[1][1]==256 && lifecycle_log[1][2]==256 && lifecycle_log[1][3]==256 &&
                dma_freed==0 && a->MtsDma->Dma);
            assert(packet_log[0]==0 && packet_log[1]==257 && packet_log[2]==257 &&
                packet_log[3]==128 && packet_log[4]==128 && packet_log[5]==1 && packet_log[6]==1);
            MtsLogLifecycle(a,2); assert(lifecycle_log[2][0]==2);
        } else assert(st!=0);
        MtsFreeAdapter(a);
        assert(lm==0 && ln==0 && lpool==0 && lmem==0 && lspin==2 &&
            dma_freed==dma_allocated && dma_registered==dma_deregistered);
        if(mode==0) assert(lifecycle_log[3][0]==256 && lifecycle_log[3][1]==256 &&
            lifecycle_log[3][2]==4 && lifecycle_log[3][3]==1);
    }
    /* Exact mask/stop writes; timeout and changed pointer refuse. */
    dma_setup(1); stop_test=1;
    regs[0x3c/4]=0x10000fa0; regs[0x40/4]=0x10004150;
    assert(MtsIdleStopProbe(NULL,(PUCHAR)regs,0x10000000,0x10004000)==0 &&
        stop_writes==4 && stop_log[4]==0x1018 && stop_log[5]==1 && stop_log[6]==1);
    dma_setup(1); stop_test=1; stop_failure=1;
    regs[0x3c/4]=0x10000fa0; regs[0x40/4]=0x10004150;
    assert(MtsIdleStopProbe(NULL,(PUCHAR)regs,0x10000000,0x10004000)==3 &&
        stop_writes==2 && sleeps==100 && regs[0x54/4]==0x007ffffa);
    dma_setup(1); stop_test=1; stop_failure=2;
    regs[0x3c/4]=0x10000fa0; regs[0x40/4]=0x10004150;
    assert(MtsIdleStopProbe(NULL,(PUCHAR)regs,0x10000000,0x10004000)==5 && stop_writes==3);
    dma_setup(1); stop_test=1;
    assert(MtsIdleStopProbe(NULL,(PUCHAR)regs,0x10000000,0x10004000)==1 && !stop_writes);
    /* M4a: exercise actual inherited register sequence and restoration.
     * Refuse non-idle, out-of-active-ring pointers, readback failure,
     * autonomous progress and restore failure. No engine enable or address
     * from the driver's allocation is ever written. */
    for (unsigned mode=0;mode<6;mode++) {
        dma_setup(1); ring_test=1; ring_failure=mode;
        regs[0x3c/4]=0x10000fa0; regs[0x40/4]=0x10004150;
        ULONG answer=MtsIdleRingProbe(NULL,(PUCHAR)regs);
        assert(stage_count[31]==1);
        if(mode==0) assert(!answer && ring_writes==8 && sleeps==7 &&
            ring_log[3]==0x10000000 && ring_log[4]==0x10004000 &&
            ring_log[5]==1 && ring_log[6]==1 && regs[0x54/4]==0x1018);
        if(mode==1) assert(answer==3 && regs[0x3c/4]==0x10000fa0 && regs[0x54/4]==0x1018);
        if(mode==2) assert(answer==4 && regs[0x40/4]==0x10004150 && regs[0x54/4]==0x1018);
        if(mode==3) assert(answer==5 && ring_log[5] && ring_log[6]);
        if(mode==4) assert(answer==6 && !ring_log[5] && regs[0x54/4]==0x007ffffa);
        if(mode==5) assert(answer==3 && ring_writes==2 && regs[0x34/4]==1);
    }
    dma_setup(1); ring_test=1; regs[0x3c/4]=0x10001000; regs[0x40/4]=0x10004150;
    assert(MtsIdleRingProbe(NULL,(PUCHAR)regs)==1 && ring_writes==0);
    dma_setup(1); ring_test=1; regs[0x34/4]=1;
    assert(MtsIdleRingProbe(NULL,(PUCHAR)regs)==1 && ring_writes==0);
    dma_setup(1); pci[0x80/4]=0x0002e010; pci[0x88/4]=0x000b0910;
    assert(MtsPcieQuietProbe(NULL,0x80,1)==0 && quiet_log[0]==1 && quiet_log[3]==8 &&
        quiet_log[4]==0 && quiet_log[5]==0x000b0910 && sleeps==7);
    quiet_pending_after=3; quiet_reads=0;
    assert(MtsPcieQuietProbe(NULL,0x80,2)==3 && quiet_log[4]==6 &&
        quiet_log[6]==0x002b0910);
    fail_off=0x88;
    assert(MtsPcieQuietProbe(NULL,0x80,2)==2 && quiet_log[3]==0);
    assert(MtsPcieQuietProbe(NULL,0,1)==1 && quiet_log[3]==0);
    /* Integration: actual probe performs stop, pre/post quiet samples and
     * ring rebase only after a qualified glue snapshot and DMA allocation. */
    held=(MTS_DMA_STATE){0}; dma_setup(12);
    stop_test=ring_test=1; regs[0x3c/4]=0x10000fa0; regs[0x40/4]=0x10004150;
    pci[0x34/4]=0x80; pci[0x80/4]=0x00020010;
    pci[0x84/4]=0x8560; pci[0x88/4]=0x000b0910;
    assert(MtsProbeEx(NULL,&r,&held,mac,1)==0 && stage_count[30]==1 &&
        stage_count[31]==1 && stage_count[32]==2 && stop_writes==4 &&
        ring_writes==8 && !dma_freed && held.Dma);
    MtsFreeUnpublishedDma(NULL,held.Extent,held.Dma);
    /* Faults cannot access an RX DMA address chosen by descriptor contents. */
    held=(MTS_DMA_STATE){0}; dma_setup(12);
    assert(MtsProbeEx(NULL,&r,&held,mac,0)==0);
    MTS_DESCRIPTOR *rdesc=(MTS_DESCRIPTOR*)MtsDmaCpu(&held.Extent[1]);
    ULONG tail=0,len=0; UCHAR copy[60]={0};
    rdesc->Word[0]=0xb000003c; rdesc->Word[1]=0xdeadcafe;
    assert(MtsRxTake(held.Extent,&tail,copy,sizeof(copy),&len)==-1 && tail==0 && len==0);
    MtsFreeUnpublishedDma(NULL,held.Extent,held.Dma);
    puts("MTS probe tests: M0-M4a passed");
}
'''
with tempfile.TemporaryDirectory(prefix="ps4-mts-probe-") as tmp:
    p = Path(tmp) / "probe.c"
    exe = Path(tmp) / "probe"
    p.write_text(preamble + probe + lifecycle_shim + lifecycle + cases)
    subprocess.run([os.environ.get("CC", "gcc"), "-std=c11", "-Wall", "-Wextra",
                    "-Werror", "-fsanitize=undefined", "-fno-sanitize-recover=all",
                    str(p), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
