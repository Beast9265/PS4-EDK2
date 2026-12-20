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
    if(e->Live&&e->Live->Active) {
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
static NTSTATUS LiveRequest(PDEVICE_OBJECT fdo, PIRP irp, PIO_STACK_LOCATION sp,ULONG_PTR *bytes)
{
    TX_EXTENSION *e=fdo->DeviceExtension;
    ULONG code=sp->Parameters.DeviceIoControl.IoControlCode;
    ULONG in=sp->Parameters.DeviceIoControl.InputBufferLength;
    ULONG out=sp->Parameters.DeviceIoControl.OutputBufferLength;
    MTS_NET_FRAME *frame=irp->AssociatedIrp.SystemBuffer;
    NTSTATUS status=STATUS_INVALID_DEVICE_REQUEST;
    KIRQL irql;
    *bytes=0;
    if(irp->RequestorMode!=KernelMode||!sp->FileObject) return STATUS_ACCESS_DENIED;
    if(code==IOCTL_MTS_NET_INFO) {
        if(in||out!=sizeof(MTS_NET_INFO)||!frame) return STATUS_INVALID_PARAMETER;
    } else if(code==IOCTL_MTS_NET_TX) {
        if(in!=sizeof(*frame)||out||!frame) return STATUS_INVALID_PARAMETER;
    } else if(code==IOCTL_MTS_NET_RX) {
        if(in||out!=sizeof(*frame)||!frame) return STATUS_INVALID_PARAMETER;
    } else if(code==IOCTL_MTS_NET_STOP) {
        if(in||out) return STATUS_INVALID_PARAMETER;
    } else return STATUS_INVALID_DEVICE_REQUEST;
    KeAcquireSpinLock(&e->LiveLock,&irql);
    MTS_LIVE_OWNER *l=e->Live;
    if(!l) { status=STATUS_DEVICE_NOT_READY; goto done; }
    ULONG oldFault=l->Fault;
    if(l->Active) {
        if(!LiveLayout(l->Mapped,&l->Ring)) LiveTrip(l,1,TRUE);
        else {
            ULONG link=TxRead(l->Mapped,4);
            if(link==~0U) LiveTrip(l,2,FALSE);
            else {
                l->Link=link;
                int n=LiveRetire(&l->Ring);
                if(n<0) LiveTrip(l,3,TRUE);
                else if(l->Ring.TxLength&&
                        KeQueryInterruptTime()-l->Ring.TxStarted>10000000ULL) LiveTrip(l,4,TRUE);
            }
        }
    }
    if(code==IOCTL_MTS_NET_INFO) {
        MTS_NET_INFO *info=(MTS_NET_INFO *)frame;
        RtlZeroMemory(info,sizeof(*info));
        info->Version=MTS_NET_VERSION; info->Active=l->Active;
        info->Link=l->Link; info->Fault=l->Fault;
        info->Submitted=l->Ring.Submitted; info->Completed=l->Ring.Completed;
        info->RxGood=l->Ring.RxGood; info->RxDropped=l->Ring.RxDropped;
        RtlCopyMemory(info->Mac,l->Mac,6);
        *bytes=sizeof(*info); status=STATUS_SUCCESS;
    } else if(!l->Active) status=STATUS_DEVICE_NOT_READY;
    else if(code==IOCTL_MTS_NET_STOP) {
        LiveTrip(l,9,TRUE); status=STATUS_SUCCESS;
    } else if(code==IOCTL_MTS_NET_TX) {
        if(l->Link!=0xb19U) status=STATUS_DEVICE_NOT_CONNECTED;
        else if(!LiveFrameValid(frame->Data,frame->Length)||
                RtlCompareMemory(frame->Data+6,l->Mac,6)!=6) status=STATUS_INVALID_PARAMETER;
        else {
            int n=LiveSubmit(&l->Ring,frame->Data,frame->Length,KeQueryInterruptTime());
            if(n<0) { LiveTrip(l,5,TRUE); status=STATUS_IO_DEVICE_ERROR; }
            else if(!n) status=STATUS_DEVICE_BUSY;
            else {
                ULONG ctl=TxRead(l->Mapped,0x34);
                if(ctl&~8U) { LiveTrip(l,5,TRUE); status=STATUS_IO_DEVICE_ERROR; }
                else { TxWrite(l->Mapped,0x34,ctl|4U); status=STATUS_SUCCESS; }
            }
        }
    } else {
        RtlZeroMemory(frame,sizeof(*frame));
        int n=LiveReceive(&l->Ring,frame->Data,&frame->Length);
        if(n<0) { LiveTrip(l,6,TRUE); status=STATUS_IO_DEVICE_ERROR; }
        else {
            ULONG ctl=TxRead(l->Mapped,0x38);
            if(ctl&~8U) { LiveTrip(l,6,TRUE); status=STATUS_IO_DEVICE_ERROR; goto report; }
            TxWrite(l->Mapped,0x38,ctl|4U);
            if(n) { *bytes=sizeof(*frame); status=STATUS_SUCCESS; }
            else status=STATUS_NO_MORE_ENTRIES;
        }
    }
report:
    if(l->Fault!=oldFault) LiveReport(fdo,l,46);
    if((l->Ring.Completed!=l->ReportTx &&
        (l->Ring.Completed && !(l->Ring.Completed&(l->Ring.Completed-1U))))||
       (l->Ring.RxGood!=l->ReportRx &&
        (l->Ring.RxGood && !(l->Ring.RxGood&(l->Ring.RxGood-1U))))) {
        LiveReport(fdo,l,45);
        l->ReportTx=l->Ring.Completed; l->ReportRx=l->Ring.RxGood;
    }
done:
    KeReleaseSpinLock(&e->LiveLock,irql);
    return status;
}
