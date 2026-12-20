/* SPDX-License-Identifier: GPL-2.0-only
 * Persistent, explicitly armed native hardware owner for the NDIS frontend.
 * Included in ps4mtstxprobe.c after the proven diagnostic support routines.
 */
#include "../mts_net_interface.h"
#include "live_core.h"

#define LIVE_BYTES (2U*RX_RAW_BYTES)
typedef struct _MTS_LIVE_OWNER {
    LIVE_RING Ring;
    PUCHAR Mapped;
    UCHAR Mac[6];
    ULONG Active, Fault, Link, Published, ReportTx, ReportRx;
    ULONG Exchanges, TxBatches, RxBatches, TxHighWater, RxHighWater, RxBudgetHits, EmptyPolls;
} MTS_LIVE_OWNER;
static TX_MEMORY LiveHeld;

/* Spin lock held; no blocking IO or allocations. Never attempt rebase
 * or release after publication. On inaccessible hardware, no more writes. */
static void LiveTrip(MTS_LIVE_OWNER *l, ULONG reason, BOOLEAN touch)
{
    l->Active=0;
    l->Link=0;
    if(!l->Fault) l->Fault=reason;
    if(touch && l->Mapped && TxRead(l->Mapped,0x54)==TX_MASK &&
       TxRead(l->Mapped,0x34)!=~0U && TxRead(l->Mapped,0x38)!=~0U) {
        TxWrite(l->Mapped,0x38,2);
        TxWrite(l->Mapped,0x34,2);
        (void)TxRead(l->Mapped,0x34);
    }
}
static void LiveReport(PDEVICE_OBJECT fdo,MTS_LIVE_OWNER *l,ULONG stage)
{
    ULONG v[7]={l->Fault,l->Active,l->Ring.Submitted,l->Ring.Completed,
                l->Ring.RxGood,l->Ring.RxDropped,l->Link};
    TxLog(fdo,stage,l->Fault?STATUS_IO_DEVICE_ERROR:STATUS_SUCCESS,v,7);
}
/* Called during START, before advertising any interface. */
static void LiveProbe(PDEVICE_OBJECT fdo,PIO_STACK_LOCATION sp)
{
    TX_EXTENSION *e=fdo->DeviceExtension;
    MTS_LIVE_OWNER *l=NULL;
    ULONG cfg[0x90/4]={0}, v[7]={0}, maps=0, state=1, hi,lo,link=0,pub=0;
    PHYSICAL_ADDRESS pa={0};
    DEVICE_DESCRIPTION desc={0};
    NTSTATUS status=STATUS_UNSUCCESSFUL,gate=STATUS_NOT_SUPPORTED;
    BOOLEAN claimed=FALSE;
    if(InterlockedCompareExchange(&TxPublished,1,0)) goto out;
    claimed=TRUE;
    state=2;
    status=TxSelectBar(e,sp,cfg,&pa);
    if(!NT_SUCCESS(status)) goto out;
    gate=TxQueryGate();
    if(!NT_SUCCESS(gate)) goto out;
    state=3;
    l=ExAllocatePoolWithTag(NonPagedPoolNx,sizeof(*l),TX_TAG);
    if(!l) goto out;
    RtlZeroMemory(l,sizeof(*l));
    l->Mapped=MmMapIoSpaceEx(pa,0x1000,PAGE_READWRITE|PAGE_NOCACHE);
    if(!l->Mapped) goto out;
    PUCHAR m=l->Mapped;
    state=4;
    link=TxRead(m,4); hi=TxRead(m,0x14); lo=TxRead(m,0x18);
    if((link&~1U)!=0xb18U || TxRead(m,8)!=0x0f597c00U ||
       TxRead(m,0x10)!=0x85U || TxRead(m,0x7c)!=0x017d7840U ||
       hi==~0U||lo==~0U||((hi>>8)&1U)||!((hi&0xffffU)|lo)||
       !TxInheritedIdle(m,0x1018U)) goto out;
    if(link==0xb18U) {
        ULONG phy;
        if((cfg[1]&0xffffU)!=0x0546U) goto out;
        phy=RxRestoreCarrier(m,v);
        TxLog(fdo,43,phy?STATUS_IO_DEVICE_ERROR:STATUS_SUCCESS,v,7);
        if(phy) goto out;
        link=TxRead(m,4);
    }
    if(link!=0xb19U) goto out;
    l->Mac[0]=(UCHAR)(hi>>8); l->Mac[1]=(UCHAR)hi;
    l->Mac[2]=(UCHAR)(lo>>24); l->Mac[3]=(UCHAR)(lo>>16);
    l->Mac[4]=(UCHAR)(lo>>8); l->Mac[5]=(UCHAR)lo;
    state=5;
    desc.Version=DEVICE_DESCRIPTION_VERSION;
    desc.Master=TRUE; desc.ScatterGather=TRUE; desc.Dma32BitAddresses=TRUE;
    desc.InterfaceType=PCIBus; desc.BusNumber=0; desc.MaximumLength=LIVE_BYTES;
    LiveHeld.Adapter=IoGetDmaAdapter(e->Pdo,&desc,&maps);
    if(!LiveHeld.Adapter||!LiveHeld.Adapter->DmaOperations||
       !LiveHeld.Adapter->DmaOperations->AllocateCommonBuffer||
       !LiveHeld.Adapter->DmaOperations->FreeCommonBuffer||
       !LiveHeld.Adapter->DmaOperations->PutDmaAdapter) goto out;
    LiveHeld.Raw=LiveHeld.Adapter->DmaOperations->AllocateCommonBuffer(
        LiveHeld.Adapter,LIVE_BYTES,&LiveHeld.Logical,TRUE);
    ULONGLONG bus=(ULONGLONG)LiveHeld.Logical.QuadPart;
    if(!LiveHeld.Raw||bus>0xffffffffULL-(LIVE_BYTES-1U)||
       !RxPlan(LiveHeld.Raw,bus,&l->Ring.Tx)||
       !RxPlan((PUCHAR)LiveHeld.Raw+RX_RAW_BYTES,bus+RX_RAW_BYTES,&l->Ring.Rx)) goto out;
    RtlFillMemory(LiveHeld.Raw,LIVE_BYTES,0xa5);
    LivePrepare(&l->Ring);
    state=6;
    if(!NT_SUCCESS(TxReadConfig(e,cfg,sizeof(cfg)))||cfg[0]!=TX_ID||
       (cfg[1]&6U)!=6U||cfg[4]!=0xc2000004U||cfg[5]||
       cfg[0x88/4]==~0U||(cfg[0x88/4]&0x00200000U)) goto out;
    gate=TxQueryGate();
    if(!NT_SUCCESS(gate)||!TxInheritedIdle(m,0x1018U)) goto out;
    TxWrite(m,0x54,TX_MASK);
    if(!TxInheritedIdle(m,TX_MASK)) goto out;
    ObReferenceObject(e->Pdo); LiveHeld.PdoReference=e->Pdo;
    pub=1; l->Published=1;
    KeMemoryBarrier();
    state=7;
    TxWrite(m,0x44,l->Ring.Tx.RingBus);
    TxWrite(m,0x3c,l->Ring.Tx.RingBus);
    TxWrite(m,0x48,l->Ring.Rx.RingBus);
    TxWrite(m,0x40,l->Ring.Rx.RingBus);
    if(!LiveLayout(m,&l->Ring)||TxRead(m,0x34)||TxRead(m,0x38)||
       TxRead(m,0x3c)!=l->Ring.Tx.RingBus||TxRead(m,0x40)!=l->Ring.Rx.RingBus) goto out;
    for(ULONG i=0;i<TX_SLOTS;++i) l->Ring.Rx.Ring[i].Word[0]&=~TX_COWN;
    KeMemoryBarrier();
    state=8;
    TxWrite(m,0x34,1);
    if(!LiveLayout(m,&l->Ring)) goto out;
    TxWrite(m,0x38,1);
    if(!LiveLayout(m,&l->Ring)) goto out;
    TxWrite(m,0x38,4);
    if(!LiveLayout(m,&l->Ring)) goto out;
    l->Link=link; l->Active=1;
    e->Live=l;
    status=IoRegisterShutdownNotification(fdo);
    if(!NT_SUCCESS(status)) goto out;
    e->ShutdownRegistered=TRUE;
    status=IoSetDeviceInterfaceState(&e->LiveLink,TRUE);
    if(!NT_SUCCESS(status)) goto out;
    e->InterfaceEnabled=TRUE;
    state=9;
out:
    if(pub && l && l->Mapped) {
        PUCHAR m=l->Mapped;
        ULONG snapshot[7]={state,TxRead(m,0x34),TxRead(m,0x38),TxRead(m,0x3c),
            TxRead(m,0x40),TxRead(m,0x54),TxRead(m,4)};
        TxLog(fdo,48,STATUS_SUCCESS,snapshot,7);
    }
    if(state!=9 && pub) {
        l->Fault=100U+state;
        LiveTrip(l,l->Fault,TRUE);
    }
    v[0]=state; v[1]=pub; v[2]=l?l->Ring.Tx.RingBus:0; v[3]=l?l->Ring.Rx.RingBus:0;
    v[4]=link; v[5]=(ULONG)status; v[6]=(ULONG)gate;
    TxLog(fdo,44,state==9?STATUS_SUCCESS:STATUS_IO_DEVICE_ERROR,v,7);
    if(state==9) return;
    if(e->ShutdownRegistered) { IoUnregisterShutdownNotification(fdo); e->ShutdownRegistered=FALSE; }
    e->Live=NULL;
    if(l) {
        if(l->Mapped) MmUnmapIoSpace(l->Mapped,0x1000);
        ExFreePoolWithTag(l,TX_TAG);
    }
    if(claimed&&!pub) {
        if(LiveHeld.Raw) LiveHeld.Adapter->DmaOperations->FreeCommonBuffer(
            LiveHeld.Adapter,LIVE_BYTES,LiveHeld.Logical,LiveHeld.Raw,TRUE);
        if(LiveHeld.Adapter&&LiveHeld.Adapter->DmaOperations&&
           LiveHeld.Adapter->DmaOperations->PutDmaAdapter)
            LiveHeld.Adapter->DmaOperations->PutDmaAdapter(LiveHeld.Adapter);
        RtlZeroMemory(&LiveHeld,sizeof(LiveHeld));
        InterlockedExchange(&TxPublished,0);
    }
}
/* Stop/invalidations are serialized against all datapath operations even
 * if a power IRP arrives at elevated IRQL. A power loss permanently trips
 * this generation; no automatic re-arm or resume after D3. */
static void LiveInvalidate(PDEVICE_OBJECT fdo, ULONG reason, BOOLEAN touch)
{
    TX_EXTENSION *e=fdo->DeviceExtension;
    KIRQL irql;
    KeAcquireSpinLock(&e->LiveLock,&irql);
    if(e->StopInProgress) e->StopInterrupted=TRUE;
    if(e->Live&&(e->Live->Active||e->StopInProgress)) {
        LiveTrip(e->Live,reason,touch);
        LiveReport(fdo,e->Live,46);
    }
    KeReleaseSpinLock(&e->LiveLock,irql);
}
static void LiveRemove(PDEVICE_OBJECT fdo)
{
    TX_EXTENSION *e=fdo->DeviceExtension;
    MTS_LIVE_OWNER *l;
    KIRQL irql;
    LiveInvalidate(fdo,8,FALSE);
    if(e->InterfaceEnabled) { IoSetDeviceInterfaceState(&e->LiveLink,FALSE); e->InterfaceEnabled=FALSE; }
    if(e->ShutdownRegistered) { IoUnregisterShutdownNotification(fdo); e->ShutdownRegistered=FALSE; }
    KeAcquireSpinLock(&e->LiveLock,&irql);
    l=e->Live; e->Live=NULL;
    KeReleaseSpinLock(&e->LiveLock,irql);
    if(l) { if(l->Mapped) MmUnmapIoSpace(l->Mapped,0x1000); ExFreePoolWithTag(l,TX_TAG); }
}
static void LiveInfo(MTS_LIVE_OWNER *l,MTS_NET_INFO *info)
{
    RtlZeroMemory(info,sizeof(*info));
    info->Version=MTS_NET_VERSION; info->Active=l->Active;
    info->Link=l->Link; info->Fault=l->Fault;
    info->Submitted=l->Ring.Submitted; info->Completed=l->Ring.Completed;
    info->RxGood=l->Ring.RxGood; info->RxDropped=l->Ring.RxDropped;
    RtlCopyMemory(info->Mac,l->Mac,6);
}
static void LiveReclaim(MTS_LIVE_OWNER *l)
{
    /* Terminate on an invalid descriptor; COWN and writeback must both
     * agree before the prefix of the queue may be retired. */
    for(ULONG j=0;j<MTS_NET_TX_LIMIT;++j) {
        int n=LiveRetire(&l->Ring);
        if(n<0) { LiveTrip(l,3,TRUE); return; }
        if(!n) break;
    }
    if(LiveTimedOut(&l->Ring,KeQueryInterruptTime())) LiveTrip(l,4,TRUE);
}
static int LiveKick(MTS_LIVE_OWNER *l,ULONG offset)
{
    ULONG ctl=TxRead(l->Mapped,offset);
    if(ctl&~8U) return 0;
    TxWrite(l->Mapped,offset,ctl|4U);
    return TxRead(l->Mapped,offset)!=~0U;
}
#include "live_stop.h"

static NTSTATUS LiveRequest(PDEVICE_OBJECT fdo, PIRP irp, PIO_STACK_LOCATION sp,ULONG_PTR *bytes)
{
    TX_EXTENSION *e=fdo->DeviceExtension;
    ULONG code=sp->Parameters.DeviceIoControl.IoControlCode;
    ULONG in=sp->Parameters.DeviceIoControl.InputBufferLength;
    ULONG out=sp->Parameters.DeviceIoControl.OutputBufferLength;
    PVOID buffer=irp->AssociatedIrp.SystemBuffer;
    NTSTATUS status=STATUS_INVALID_DEVICE_REQUEST;
    KIRQL irql;
    ULONG want=0;
    *bytes=0;
    if(irp->RequestorMode!=KernelMode||!sp->FileObject) return STATUS_ACCESS_DENIED;
    if(code==IOCTL_MTS_NET_INFO) {
        if(in||out!=sizeof(MTS_NET_INFO)||!buffer) return STATUS_INVALID_PARAMETER;
    } else if(code==IOCTL_MTS_NET_EXCHANGE) {
        MTS_NET_BATCH_IN *req=buffer;
        if(!req||in<MTS_NET_IN_BYTES(0)||out!=sizeof(MTS_NET_BATCH_OUT)||
           req->Version!=MTS_NET_VERSION||req->Count>MTS_NET_BATCH||
           in!=MTS_NET_IN_BYTES(req->Count)) return STATUS_INVALID_PARAMETER;
        want=req->Count;
    } else if(code==IOCTL_MTS_NET_STOP) {
        if(in||out) return STATUS_INVALID_PARAMETER;
        return LiveMeasureStop(fdo);
    } else return STATUS_INVALID_DEVICE_REQUEST;
    KeAcquireSpinLock(&e->LiveLock,&irql);
    MTS_LIVE_OWNER *l=e->Live;
    if(!l) { status=STATUS_DEVICE_NOT_READY; goto done; }
    ULONG oldFault=l->Fault, oldCompleted=l->Ring.Completed;
    if(l->Active) {
        if(!LiveLayout(l->Mapped,&l->Ring)) LiveTrip(l,1,TRUE);
        else {
            ULONG link=TxRead(l->Mapped,4);
            if(link==~0U) LiveTrip(l,2,FALSE);
            else {
                l->Link=link;
                LiveReclaim(l);
            }
        }
    }
    if(code==IOCTL_MTS_NET_INFO) {
        LiveInfo(l,buffer);
        *bytes=sizeof(MTS_NET_INFO); status=STATUS_SUCCESS;
    } else {
        MTS_NET_BATCH_IN *req=buffer;
        MTS_NET_BATCH_OUT *reply=buffer;
        ULONG accepted=0, examined=0, rx=0;
        ++l->Exchanges;
        /* Validate the entire requested batch before any publication.
         * The sole frontend never requests more than its tracked space.
         * No partial success on bad input. On a hardware fault, report
         * exactly how many were published and retain the entire DMA pool. */
        if(l->Active && l->Link==0xb19U && want &&
           want<=MTS_NET_TX_LIMIT-l->Ring.TxCount) {
            BOOLEAN valid=TRUE;
            for(ULONG j=0;j<want;++j)
                if(!LiveFrameValid(req->Frame[j].Data,req->Frame[j].Length)||
                   RtlCompareMemory(req->Frame[j].Data+6,l->Mac,6)!=6) { valid=FALSE; break; }
            if(valid) {
                ULONGLONG now=KeQueryInterruptTime();
                for(ULONG j=0;j<want;++j) {
                    int n=LiveSubmit(&l->Ring,req->Frame[j].Data,req->Frame[j].Length,now);
                    if(n!=1) { LiveTrip(l,5,TRUE); break; }
                    ++accepted;
                }
                if(accepted) ++l->TxBatches;
                if(l->Ring.TxCount>l->TxHighWater) l->TxHighWater=l->Ring.TxCount;
                if(l->Active && accepted && !LiveKick(l,0x34)) LiveTrip(l,5,TRUE);
            }
        }
        /* The input and output alias in a METHOD_BUFFERED request.
         * All input is consumed at this point, and only populated output
         * bytes are returned. Each returned frame's unused tail is zero. */
        if(l->Active && l->Link==0xb19U) {
            while(examined<MTS_NET_BATCH) {
                MTS_NET_FRAME *f=&reply->Frame[rx];
                RtlZeroMemory(f,sizeof(*f));
                int n=LiveReceive(&l->Ring,f->Data,&f->Length);
                if(n<0) { LiveTrip(l,6,TRUE); break; }
                if(!n) break;
                ++examined;
                if(n==1) ++rx;
            }
            if(l->Active && !LiveKick(l,0x38)) LiveTrip(l,6,TRUE);
            if(rx) ++l->RxBatches;
            if(rx>l->RxHighWater) l->RxHighWater=rx;
            if(examined==MTS_NET_BATCH) ++l->RxBudgetHits;
        }
        if(l->Active && accepted) LiveReclaim(l);
        if(!accepted&&!examined&&oldCompleted==l->Ring.Completed) ++l->EmptyPolls;
        LiveInfo(l,&reply->Info);
        reply->Accepted=accepted; reply->Examined=examined; reply->RxCount=rx;
        *bytes=MTS_NET_OUT_BYTES(rx); status=STATUS_SUCCESS;
        if(l->Exchanges && !(l->Exchanges&(l->Exchanges-1U))) {
            ULONG v[7]={l->Exchanges,l->TxBatches,l->RxBatches,l->TxHighWater,
                        l->RxHighWater,l->RxBudgetHits,l->EmptyPolls};
            TxLog(fdo,49,STATUS_SUCCESS,v,7);
        }
    }
    if(l->Fault!=oldFault) LiveReport(fdo,l,46);
    /* Batch completions can skip an exact power of two; report at
     * doubling thresholds instead. */
    if((l->Ring.Completed && (!l->ReportTx || l->Ring.Completed-l->ReportTx>=l->ReportTx))||
       (l->Ring.RxGood && (!l->ReportRx || l->Ring.RxGood-l->ReportRx>=l->ReportRx))) {
        LiveReport(fdo,l,45);
        l->ReportTx=l->Ring.Completed; l->ReportRx=l->Ring.RxGood;
    }
done:
    KeReleaseSpinLock(&e->LiveLock,irql);
    return status;
}

