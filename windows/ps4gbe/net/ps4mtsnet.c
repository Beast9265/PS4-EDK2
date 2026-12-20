/* SPDX-License-Identifier: GPL-2.0-only
 * Baikal native Ethernet: NDIS 6 frontend to the boot-lifetime DMA owner.
 * One kernel polling thread, bounded NBL queue, independent copied RX
 * buffers. No DMA mappings, offloads, VLAN or power-resume in M7.
 */
#include <ntifs.h> /* ZwWaitForSingleObject thread-join declaration */
#include <ndis.h>
#include "../mts_net_interface.h"
#define NET_TAG 'nTmP'
#define NET_FILTERS (NDIS_PACKET_TYPE_DIRECTED|NDIS_PACKET_TYPE_MULTICAST|NDIS_PACKET_TYPE_ALL_MULTICAST|NDIS_PACKET_TYPE_BROADCAST|NDIS_PACKET_TYPE_PROMISCUOUS)
#define NET_MCAST 32U
#define NET_QUEUE 64U
typedef struct {
    NDIS_HANDLE Handle, Pool;
    PDEVICE_OBJECT Target;
    PFILE_OBJECT File;
    HANDLE Thread;
    NDIS_SPIN_LOCK Lock;
    KEVENT Wake, Idle;
    volatile LONG Paused, Stopping, Shutdown;
    PNET_BUFFER_LIST Head,Tail;
    ULONG Queued,Filter,Lookahead,McCount;
    UCHAR Mac[6],Mc[NET_MCAST][6];
    volatile LONG Connected;
    MTS_NET_FRAME Tx,Rx;
    UCHAR RxCopy[MTS_NET_MAX_FRAME];
    PMDL Mdl;
    PNET_BUFFER_LIST Nbl;
    ULONGLONG TxOk,RxOk,TxErr,RxDrop,TxBytes,RxBytes;
    ULONGLONG TxClass[3],RxClass[3],TxClassBytes[3],RxClassBytes[3];
} NET_ADAPTER;
static NDIS_HANDLE DriverHandle;
static volatile LONG Instance;
static const NDIS_OID Oids[]={
    OID_GEN_SUPPORTED_LIST,OID_GEN_HARDWARE_STATUS,OID_GEN_MEDIA_SUPPORTED,
    OID_GEN_MEDIA_IN_USE,OID_GEN_PHYSICAL_MEDIUM,OID_GEN_MAXIMUM_LOOKAHEAD,
    OID_GEN_CURRENT_LOOKAHEAD,OID_GEN_MAXIMUM_FRAME_SIZE,OID_GEN_MAXIMUM_TOTAL_SIZE,
    OID_GEN_TRANSMIT_BLOCK_SIZE,OID_GEN_RECEIVE_BLOCK_SIZE,OID_GEN_TRANSMIT_BUFFER_SPACE,
    OID_GEN_RECEIVE_BUFFER_SPACE,OID_GEN_VENDOR_ID,OID_GEN_VENDOR_DESCRIPTION,
    OID_GEN_VENDOR_DRIVER_VERSION,OID_GEN_DRIVER_VERSION,OID_GEN_CURRENT_PACKET_FILTER,
    OID_GEN_MAC_OPTIONS,OID_GEN_LINK_SPEED,OID_GEN_MEDIA_CONNECT_STATUS,
    OID_GEN_MAXIMUM_SEND_PACKETS,OID_GEN_XMIT_OK,OID_GEN_RCV_OK,OID_GEN_XMIT_ERROR,
    OID_GEN_RCV_ERROR,OID_GEN_RCV_NO_BUFFER,OID_802_3_RCV_ERROR_ALIGNMENT,
    OID_802_3_XMIT_ONE_COLLISION,OID_802_3_XMIT_MORE_COLLISIONS,OID_802_3_PERMANENT_ADDRESS,
    OID_802_3_CURRENT_ADDRESS,OID_802_3_MULTICAST_LIST,OID_802_3_MAXIMUM_LIST_SIZE,
    OID_GEN_STATISTICS,OID_GEN_INTERRUPT_MODERATION,OID_PNP_SET_POWER,OID_PNP_QUERY_POWER
};
static NTSTATUS CallOwner(NET_ADAPTER *a,ULONG code,PVOID in,ULONG ni,PVOID out,ULONG no)
{
    IO_STATUS_BLOCK ios={0};
    KEVENT event;
    KeInitializeEvent(&event,NotificationEvent,FALSE);
    PIRP irp=IoBuildDeviceIoControlRequest(code,a->Target,in,ni,out,no,TRUE,&event,&ios);
    if(!irp) return STATUS_INSUFFICIENT_RESOURCES;
    IoGetNextIrpStackLocation(irp)->FileObject=a->File;
    NTSTATUS s=IoCallDriver(a->Target,irp);
    if(s==STATUS_PENDING) {
        KeWaitForSingleObject(&event,Executive,KernelMode,FALSE,NULL);
        s=ios.Status;
    }
    if(NT_SUCCESS(s)&&ios.Information!=no) return STATUS_DEVICE_DATA_ERROR;
    return s;
}
static NTSTATUS Info(NET_ADAPTER *a,MTS_NET_INFO *i)
{
    RtlZeroMemory(i,sizeof(*i));
    NTSTATUS s=CallOwner(a,IOCTL_MTS_NET_INFO,NULL,0,i,sizeof(*i));
    if(NT_SUCCESS(s)&&(i->Version!=MTS_NET_VERSION||!i->Active||
        i->Fault||(i->Mac[0]&1U)||!(i->Mac[0]|i->Mac[1]|i->Mac[2]|i->Mac[3]|i->Mac[4]|i->Mac[5])))
        s=STATUS_DEVICE_NOT_READY;
    return s;
}
static NTSTATUS Connect(NET_ADAPTER *a)
{
    PWSTR links=NULL;
    UNICODE_STRING name;
    MTS_NET_INFO info;
    NTSTATUS s=IoGetDeviceInterfaces(&MtsNetInterfaceGuid,NULL,0,&links);
    if(!NT_SUCCESS(s)) return s;
    if(!links||!*links) { s=STATUS_NOT_FOUND; goto out; }
    RtlInitUnicodeString(&name,links);
    if(links[name.Length/sizeof(WCHAR)+1]) { s=STATUS_DEVICE_CONFIGURATION_ERROR; goto out; }
    s=IoGetDeviceObjectPointer(&name,FILE_READ_DATA,&a->File,&a->Target);
    if(!NT_SUCCESS(s)) goto out;
    s=Info(a,&info);
    if(NT_SUCCESS(s)) RtlCopyMemory(a->Mac,info.Mac,6);
out:
    if(links) ExFreePool(links);
    return s;
}
static void Link(NET_ADAPTER *a,BOOLEAN up)
{
    if(InterlockedExchange(&a->Connected,up?1:0)==(up?1:0)) return;
    NDIS_LINK_STATE link={0};
    NDIS_STATUS_INDICATION ind={0};
    link.Header.Type=NDIS_OBJECT_TYPE_DEFAULT; link.Header.Revision=NDIS_LINK_STATE_REVISION_1;
    link.Header.Size=NDIS_SIZEOF_LINK_STATE_REVISION_1;
    link.MediaConnectState=up?MediaConnectStateConnected:MediaConnectStateDisconnected;
    link.MediaDuplexState=up?MediaDuplexStateFull:MediaDuplexStateUnknown;
    link.XmitLinkSpeed=link.RcvLinkSpeed=up?1000000000ULL:NDIS_LINK_SPEED_UNKNOWN;
    link.PauseFunctions=NdisPauseFunctionsUnsupported;
    ind.Header.Type=NDIS_OBJECT_TYPE_STATUS_INDICATION;
    ind.Header.Revision=NDIS_STATUS_INDICATION_REVISION_1;
    ind.Header.Size=NDIS_SIZEOF_STATUS_INDICATION_REVISION_1;
    ind.SourceHandle=a->Handle; ind.StatusCode=NDIS_STATUS_LINK_STATE;
    ind.StatusBuffer=&link; ind.StatusBufferSize=sizeof(link);
    NdisMIndicateStatusEx(a->Handle,&ind);
}
static ULONG Classify(const UCHAR *p)
{
    if(!(p[0]&1U)) return 0;
    for(ULONG i=0;i<6;++i) if(p[i]!=0xff) return 1;
    return 2;
}
static BOOLEAN Accept(NET_ADAPTER *a,const UCHAR *p)
{
    BOOLEAN ok=FALSE;
    ULONG c=Classify(p);
    NdisAcquireSpinLock(&a->Lock);
    ULONG f=a->Filter;
    if(f&NDIS_PACKET_TYPE_PROMISCUOUS) ok=TRUE;
    else if(c==2) ok=(f&NDIS_PACKET_TYPE_BROADCAST)!=0;
    else if(c==0) ok=(f&NDIS_PACKET_TYPE_DIRECTED)&&RtlCompareMemory(p,a->Mac,6)==6;
    else if(f&NDIS_PACKET_TYPE_ALL_MULTICAST) ok=TRUE;
    else if(f&NDIS_PACKET_TYPE_MULTICAST)
        for(ULONG j=0;j<a->McCount;++j) if(RtlCompareMemory(p,a->Mc[j],6)==6) { ok=TRUE; break; }
    NdisReleaseSpinLock(&a->Lock);
    return ok;
}
static BOOLEAN Running(NET_ADAPTER *a)
{
    return !InterlockedCompareExchange(&a->Paused,0,0)&&
           !InterlockedCompareExchange(&a->Stopping,0,0)&&
           !InterlockedCompareExchange(&a->Shutdown,0,0);
}
static void Count(NET_ADAPTER *a,BOOLEAN tx, const UCHAR *p,ULONG n)
{
    ULONG c=Classify(p);
    NdisAcquireSpinLock(&a->Lock);
    if(tx) { ++a->TxOk; a->TxBytes+=n; ++a->TxClass[c]; a->TxClassBytes[c]+=n; }
    else { ++a->RxOk; a->RxBytes+=n; ++a->RxClass[c]; a->RxClassBytes[c]+=n; }
    NdisReleaseSpinLock(&a->Lock);
}
static void RxPoll(NET_ADAPTER *a,ULONG budget)
{
    for(ULONG j=0;j<budget&&Running(a);++j) {
        NTSTATUS s=CallOwner(a,IOCTL_MTS_NET_RX,NULL,0,&a->Rx,sizeof(a->Rx));
        if(s==STATUS_NO_MORE_ENTRIES) break;
        if(!NT_SUCCESS(s)) { Link(a,FALSE); break; }
        ULONG n=a->Rx.Length;
        if(n<14||n>MTS_NET_MAX_FRAME||!Accept(a,a->Rx.Data)) {
            if(!n) { NdisAcquireSpinLock(&a->Lock); ++a->RxDrop; NdisReleaseSpinLock(&a->Lock); }
            continue;
        }
        if(!Running(a)) break;
        RtlCopyMemory(a->RxCopy,a->Rx.Data,n);
        PNET_BUFFER nb=NET_BUFFER_LIST_FIRST_NB(a->Nbl);
        NET_BUFFER_DATA_LENGTH(nb)=n;
        NET_BUFFER_LIST_STATUS(a->Nbl)=NDIS_STATUS_SUCCESS;
        Count(a,FALSE,a->RxCopy,n);
        NdisMIndicateReceiveNetBufferLists(a->Handle,a->Nbl,0,1,NDIS_RECEIVE_FLAGS_RESOURCES);
        NET_BUFFER_DATA_LENGTH(nb)=0;
    }
}
static PNET_BUFFER_LIST Pop(NET_ADAPTER *a)
{
    PNET_BUFFER_LIST n;
    NdisAcquireSpinLock(&a->Lock);
    n=a->Head;
    if(n) {
        a->Head=NET_BUFFER_LIST_NEXT_NBL(n);
        if(!a->Head) a->Tail=NULL;
        NET_BUFFER_LIST_NEXT_NBL(n)=NULL;
        --a->Queued;
    }
    NdisReleaseSpinLock(&a->Lock);
    return n;
}
static void Complete(NET_ADAPTER *a,PNET_BUFFER_LIST n,NDIS_STATUS s,ULONG flags)
{
    NET_BUFFER_LIST_STATUS(n)=s;
    NdisMSendNetBufferListsComplete(a->Handle,n,flags);
}
/* The worker is the sole sender and receiver. A send is completed only
 * after hardware retires its descriptor; an in-flight packet is bounded. */
static NDIS_STATUS Transmit(NET_ADAPTER *a,PNET_BUFFER_LIST n)
{
    for(PNET_BUFFER b=NET_BUFFER_LIST_FIRST_NB(n);b;b=NET_BUFFER_NEXT_NB(b)) {
        MTS_NET_INFO i;
        ULONG len=NET_BUFFER_DATA_LENGTH(b);
        if(!Running(a)) return NDIS_STATUS_PAUSED;
        if(len<14||len>MTS_NET_MAX_FRAME) return NDIS_STATUS_INVALID_LENGTH;
        PUCHAR data=NdisGetDataBuffer(b,len,a->Tx.Data,1,0);
        if(!data) return NDIS_STATUS_RESOURCES;
        if(data!=a->Tx.Data) RtlCopyMemory(a->Tx.Data,data,len);
        a->Tx.Length=len;
        if(!NT_SUCCESS(Info(a,&i))||i.Link!=0xb19U) return NDIS_STATUS_MEDIA_DISCONNECTED;
        /* A previous in-flight send can remain when a pause occurs.
         * Wait for its retirement before publishing any new descriptor. */
        ULONGLONG start=KeQueryInterruptTime();
        while(i.Submitted!=i.Completed) {
            if(!Running(a)) return NDIS_STATUS_PAUSED;
            if(KeQueryInterruptTime()-start>11000000ULL||!NT_SUCCESS(Info(a,&i))) return NDIS_STATUS_FAILURE;
            RxPoll(a,8);
            LARGE_INTEGER d; d.QuadPart=-10000;
            KeDelayExecutionThread(KernelMode,FALSE,&d);
        }
        ULONG expected=i.Completed+1;
        NTSTATUS s=CallOwner(a,IOCTL_MTS_NET_TX,&a->Tx,sizeof(a->Tx),NULL,0);
        if(!NT_SUCCESS(s)) return NDIS_STATUS_FAILURE;
        start=KeQueryInterruptTime();
        for(;;) {
            if(!NT_SUCCESS(Info(a,&i))) return NDIS_STATUS_FAILURE;
            if(i.Completed==expected) { Count(a,TRUE,a->Tx.Data,len); break; }
            if(!Running(a)) return NDIS_STATUS_PAUSED;
            if(KeQueryInterruptTime()-start>11000000ULL) return NDIS_STATUS_FAILURE;
            RxPoll(a,8);
            LARGE_INTEGER d; d.QuadPart=-10000;
            KeDelayExecutionThread(KernelMode,FALSE,&d);
        }
    }
    return NDIS_STATUS_SUCCESS;
}
static VOID Worker(PVOID ctx)
{
    NET_ADAPTER *a=ctx;
    for(;;) {
        if(!Running(a)) {
            PNET_BUFFER_LIST n;
            while((n=Pop(a))!=NULL) Complete(a,n,NDIS_STATUS_PAUSED,0);
            KeSetEvent(&a->Idle,IO_NO_INCREMENT,FALSE);
            if(InterlockedCompareExchange(&a->Stopping,0,0)) break;
            KeWaitForSingleObject(&a->Wake,Executive,KernelMode,FALSE,NULL);
            continue;
        }
        MTS_NET_INFO i;
        BOOLEAN up=NT_SUCCESS(Info(a,&i)) && i.Link==0xb19U;
        Link(a,up);
        if(up) RxPoll(a,32);
        for(ULONG j=0;j<16&&Running(a);++j) {
            PNET_BUFFER_LIST n=Pop(a);
            if(!n) break;
            NDIS_STATUS s=up?Transmit(a,n):NDIS_STATUS_MEDIA_DISCONNECTED;
            if(s!=NDIS_STATUS_SUCCESS) {
                NdisAcquireSpinLock(&a->Lock); ++a->TxErr; NdisReleaseSpinLock(&a->Lock);
            }
            Complete(a,n,s,0);
        }
        LARGE_INTEGER d; d.QuadPart=-10000;
        KeWaitForSingleObject(&a->Wake,Executive,KernelMode,FALSE,&d);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}
static VOID Send(NDIS_HANDLE ctx,PNET_BUFFER_LIST list,NDIS_PORT_NUMBER port,ULONG flags)
{
    NET_ADAPTER *a=ctx;
    ULONG completeFlags=(flags&NDIS_SEND_FLAGS_DISPATCH_LEVEL)?NDIS_SEND_COMPLETE_FLAGS_DISPATCH_LEVEL:0;
    UNREFERENCED_PARAMETER(port);
    while(list) {
        PNET_BUFFER_LIST n=list;
        list=NET_BUFFER_LIST_NEXT_NBL(n);
        NET_BUFFER_LIST_NEXT_NBL(n)=NULL;
        NDIS_STATUS s=NDIS_STATUS_SUCCESS;
        NdisAcquireSpinLock(&a->Lock);
        if(!Running(a)) s=NDIS_STATUS_PAUSED;
        else if(a->Queued>=NET_QUEUE) s=NDIS_STATUS_RESOURCES;
        else {
            if(a->Tail) NET_BUFFER_LIST_NEXT_NBL(a->Tail)=n; else a->Head=n;
            a->Tail=n; ++a->Queued;
        }
        NdisReleaseSpinLock(&a->Lock);
        if(s!=NDIS_STATUS_SUCCESS) Complete(a,n,s,completeFlags);
        else KeSetEvent(&a->Wake,IO_NO_INCREMENT,FALSE);
    }
}
static VOID CancelSend(NDIS_HANDLE ctx,PVOID id)
{
    NET_ADAPTER *a=ctx;
    BOOLEAN dispatch=KeGetCurrentIrql()==DISPATCH_LEVEL;
    PNET_BUFFER_LIST cancel=NULL,prev=NULL,n;
    NdisAcquireSpinLock(&a->Lock);
    n=a->Head;
    while(n) {
        PNET_BUFFER_LIST next=NET_BUFFER_LIST_NEXT_NBL(n);
        if(NDIS_GET_NET_BUFFER_LIST_CANCEL_ID(n)==id) {
            if(prev) NET_BUFFER_LIST_NEXT_NBL(prev)=next; else a->Head=next;
            if(a->Tail==n) a->Tail=prev;
            --a->Queued;
            NET_BUFFER_LIST_NEXT_NBL(n)=cancel; cancel=n;
        } else prev=n;
        n=next;
    }
    NdisReleaseSpinLock(&a->Lock);
    while(cancel) {
        n=cancel; cancel=NET_BUFFER_LIST_NEXT_NBL(n);
        NET_BUFFER_LIST_NEXT_NBL(n)=NULL;
        Complete(a,n,NDIS_STATUS_REQUEST_ABORTED,dispatch?NDIS_SEND_COMPLETE_FLAGS_DISPATCH_LEVEL:0);
    }
}
static VOID ReturnNbl(NDIS_HANDLE ctx,PNET_BUFFER_LIST n,ULONG flags)
{
    UNREFERENCED_PARAMETER(ctx); UNREFERENCED_PARAMETER(n); UNREFERENCED_PARAMETER(flags);
    /* All indications use RESOURCES and are synchronously returned. */
}
static NDIS_STATUS Pause(NDIS_HANDLE ctx,PNDIS_MINIPORT_PAUSE_PARAMETERS p)
{
    NET_ADAPTER *a=ctx;
    UNREFERENCED_PARAMETER(p);
    NdisAcquireSpinLock(&a->Lock);
    KeClearEvent(&a->Idle);
    InterlockedExchange(&a->Paused,1);
    NdisReleaseSpinLock(&a->Lock);
    KeSetEvent(&a->Wake,IO_NO_INCREMENT,FALSE);
    KeWaitForSingleObject(&a->Idle,Executive,KernelMode,FALSE,NULL);
    return NDIS_STATUS_SUCCESS;
}
static NDIS_STATUS Restart(NDIS_HANDLE ctx,PNDIS_MINIPORT_RESTART_PARAMETERS p)
{
    NET_ADAPTER *a=ctx;
    UNREFERENCED_PARAMETER(p);
    KeClearEvent(&a->Idle);
    InterlockedExchange(&a->Paused,0);
    KeSetEvent(&a->Wake,IO_NO_INCREMENT,FALSE);
    return NDIS_STATUS_SUCCESS;
}
static VOID Cleanup(NET_ADAPTER *a)
{
    if(a->Thread) {
        InterlockedExchange(&a->Stopping,1);
        KeSetEvent(&a->Wake,IO_NO_INCREMENT,FALSE);
        ZwWaitForSingleObject(a->Thread,FALSE,NULL);
        ZwClose(a->Thread);
    }
    if(a->Nbl) NdisFreeNetBufferList(a->Nbl);
    if(a->Mdl) NdisFreeMdl(a->Mdl);
    if(a->Pool) NdisFreeNetBufferListPool(a->Pool);
    if(a->File) ObDereferenceObject(a->File);
    NdisFreeSpinLock(&a->Lock);
    NdisFreeMemory(a,0,0);
    InterlockedExchange(&Instance,0);
}
static VOID Halt(NDIS_HANDLE ctx,NDIS_HALT_ACTION action)
{
    UNREFERENCED_PARAMETER(action);
    Cleanup(ctx);
}
static VOID Shutdown(NDIS_HANDLE ctx,NDIS_SHUTDOWN_ACTION action)
{
    UNREFERENCED_PARAMETER(action);
    NET_ADAPTER *a=ctx;
    InterlockedExchange(&a->Shutdown,1);
    /* May run at high IRQL. Hardware owner's shutdown/power path stops DMA. */
}
static NDIS_STATUS Oid(NDIS_HANDLE ctx,PNDIS_OID_REQUEST r)
{
    NET_ADAPTER *a=ctx;
    if(r->RequestType==NdisRequestSetInformation) {
        ULONG n=r->DATA.SET_INFORMATION.InformationBufferLength;
        PVOID p=r->DATA.SET_INFORMATION.InformationBuffer;
        ULONG v;
        r->DATA.SET_INFORMATION.BytesRead=r->DATA.SET_INFORMATION.BytesNeeded=0;
        switch(r->DATA.SET_INFORMATION.Oid) {
        case OID_GEN_CURRENT_PACKET_FILTER:
        case OID_GEN_CURRENT_LOOKAHEAD:
            if(n!=sizeof(ULONG)) {
                r->DATA.SET_INFORMATION.BytesNeeded=sizeof(ULONG); return NDIS_STATUS_INVALID_LENGTH;
            }
            RtlCopyMemory(&v,p,sizeof(v));
            if(r->DATA.SET_INFORMATION.Oid==OID_GEN_CURRENT_PACKET_FILTER) {
                if(v&~NET_FILTERS) return NDIS_STATUS_NOT_SUPPORTED;
                NdisAcquireSpinLock(&a->Lock); a->Filter=v; NdisReleaseSpinLock(&a->Lock);
            } else {
                if(v>1500) return NDIS_STATUS_INVALID_DATA;
                NdisAcquireSpinLock(&a->Lock); a->Lookahead=v; NdisReleaseSpinLock(&a->Lock);
            }
            break;
        case OID_PNP_SET_POWER:
            if(n!=sizeof(NDIS_DEVICE_POWER_STATE)) {
                r->DATA.SET_INFORMATION.BytesNeeded=sizeof(NDIS_DEVICE_POWER_STATE); return NDIS_STATUS_INVALID_LENGTH;
            }
            RtlCopyMemory(&v,p,sizeof(v));
            if(v!=NdisDeviceStateD0) InterlockedExchange(&a->Shutdown,1);
            break;
        case OID_802_3_MULTICAST_LIST:
            if(n%6) return NDIS_STATUS_INVALID_LENGTH;
            if(n>sizeof(a->Mc)) return NDIS_STATUS_MULTICAST_FULL;
            NdisAcquireSpinLock(&a->Lock);
            if(n) RtlCopyMemory(a->Mc,p,n);
            a->McCount=n/6;
            NdisReleaseSpinLock(&a->Lock);
            break;
        default: return NDIS_STATUS_NOT_SUPPORTED;
        }
        r->DATA.SET_INFORMATION.BytesRead=n;
        return NDIS_STATUS_SUCCESS;
    }
    if(r->RequestType!=NdisRequestQueryInformation&&r->RequestType!=NdisRequestQueryStatistics)
        return NDIS_STATUS_NOT_SUPPORTED;
    ULONG len=r->DATA.QUERY_INFORMATION.InformationBufferLength;
    ULONG v=0,size=sizeof(v);
    ULONGLONG big=0;
    PVOID src=&v;
    NDIS_STATISTICS_INFO stats={0};
    NDIS_INTERRUPT_MODERATION_PARAMETERS im={0};
    NDIS_STATUS result=NDIS_STATUS_SUCCESS;
    r->DATA.QUERY_INFORMATION.BytesWritten=r->DATA.QUERY_INFORMATION.BytesNeeded=0;
    NdisAcquireSpinLock(&a->Lock);
    switch(r->DATA.QUERY_INFORMATION.Oid) {
    case OID_PNP_QUERY_POWER: size=0; break;
    case OID_GEN_SUPPORTED_LIST: src=(PVOID)Oids; size=sizeof(Oids); break;
    case OID_GEN_HARDWARE_STATUS: v=NdisHardwareStatusReady; break;
    case OID_GEN_MEDIA_SUPPORTED: case OID_GEN_MEDIA_IN_USE: v=NdisMedium802_3; break;
    case OID_GEN_PHYSICAL_MEDIUM: v=NdisPhysicalMedium802_3; break;
    case OID_GEN_MAXIMUM_LOOKAHEAD: case OID_GEN_MAXIMUM_FRAME_SIZE: v=1500; break;
    case OID_GEN_CURRENT_LOOKAHEAD: v=a->Lookahead; break;
    case OID_GEN_MAXIMUM_TOTAL_SIZE: case OID_GEN_TRANSMIT_BLOCK_SIZE:
    case OID_GEN_RECEIVE_BLOCK_SIZE: v=MTS_NET_MAX_FRAME; break;
    case OID_GEN_TRANSMIT_BUFFER_SPACE: case OID_GEN_RECEIVE_BUFFER_SPACE: v=256*1536; break;
    case OID_GEN_VENDOR_ID: v=((ULONG)a->Mac[0]<<24)|((ULONG)a->Mac[1]<<16)|((ULONG)a->Mac[2]<<8); break;
    case OID_GEN_VENDOR_DESCRIPTION: src="PS4 Baikal native MTS Ethernet"; size=sizeof("PS4 Baikal native MTS Ethernet"); break;
    case OID_GEN_VENDOR_DRIVER_VERSION: v=0x1000f; break;
    case OID_GEN_DRIVER_VERSION: v=(NDIS_MINIPORT_MAJOR_VERSION<<8)|NDIS_MINIPORT_MINOR_VERSION; size=sizeof(USHORT); break;
    case OID_GEN_CURRENT_PACKET_FILTER: v=a->Filter; break;
    case OID_GEN_MAC_OPTIONS: v=NDIS_MAC_OPTION_COPY_LOOKAHEAD_DATA|NDIS_MAC_OPTION_TRANSFERS_NOT_PEND|NDIS_MAC_OPTION_NO_LOOPBACK; break;
    case OID_GEN_LINK_SPEED: v=a->Connected?10000000U:0; break;
    case OID_GEN_MEDIA_CONNECT_STATUS: v=a->Connected?NdisMediaStateConnected:NdisMediaStateDisconnected; break;
    case OID_GEN_MAXIMUM_SEND_PACKETS: v=NET_QUEUE; break;
    case OID_GEN_XMIT_OK: big=a->TxOk; goto counter;
    case OID_GEN_RCV_OK: big=a->RxOk; goto counter;
    case OID_GEN_XMIT_ERROR: big=a->TxErr; goto counter;
    case OID_GEN_RCV_ERROR: big=a->RxDrop; goto counter;
    case OID_GEN_RCV_NO_BUFFER: big=0; goto counter;
    case OID_802_3_RCV_ERROR_ALIGNMENT: case OID_802_3_XMIT_ONE_COLLISION:
    case OID_802_3_XMIT_MORE_COLLISIONS: v=0; break;
    case OID_802_3_PERMANENT_ADDRESS: case OID_802_3_CURRENT_ADDRESS: src=a->Mac; size=6; break;
    case OID_802_3_MULTICAST_LIST: src=a->Mc; size=a->McCount*6; break;
    case OID_802_3_MAXIMUM_LIST_SIZE: v=NET_MCAST; break;
    case OID_GEN_INTERRUPT_MODERATION:
        im.Header.Type=NDIS_OBJECT_TYPE_DEFAULT;
        im.Header.Revision=NDIS_INTERRUPT_MODERATION_PARAMETERS_REVISION_1;
        im.Header.Size=NDIS_SIZEOF_INTERRUPT_MODERATION_PARAMETERS_REVISION_1;
        im.InterruptModeration=NdisInterruptModerationNotSupported;
        src=&im; size=sizeof(im); break;
    case OID_GEN_STATISTICS:
        stats.Header.Type=NDIS_OBJECT_TYPE_DEFAULT;
        stats.Header.Revision=NDIS_STATISTICS_INFO_REVISION_1;
        stats.Header.Size=NDIS_STATISTICS_INFO_REVISION_1;
        stats.SupportedStatistics=NDIS_STATISTICS_FLAGS_VALID_DIRECTED_FRAMES_RCV |
            NDIS_STATISTICS_FLAGS_VALID_MULTICAST_FRAMES_RCV | NDIS_STATISTICS_FLAGS_VALID_BROADCAST_FRAMES_RCV |
            NDIS_STATISTICS_FLAGS_VALID_BYTES_RCV | NDIS_STATISTICS_FLAGS_VALID_RCV_DISCARDS |
            NDIS_STATISTICS_FLAGS_VALID_RCV_ERROR | NDIS_STATISTICS_FLAGS_VALID_DIRECTED_FRAMES_XMIT |
            NDIS_STATISTICS_FLAGS_VALID_MULTICAST_FRAMES_XMIT | NDIS_STATISTICS_FLAGS_VALID_BROADCAST_FRAMES_XMIT |
            NDIS_STATISTICS_FLAGS_VALID_BYTES_XMIT | NDIS_STATISTICS_FLAGS_VALID_XMIT_ERROR |
            NDIS_STATISTICS_FLAGS_VALID_XMIT_DISCARDS |
            NDIS_STATISTICS_FLAGS_VALID_DIRECTED_BYTES_RCV | NDIS_STATISTICS_FLAGS_VALID_MULTICAST_BYTES_RCV |
            NDIS_STATISTICS_FLAGS_VALID_BROADCAST_BYTES_RCV | NDIS_STATISTICS_FLAGS_VALID_DIRECTED_BYTES_XMIT |
            NDIS_STATISTICS_FLAGS_VALID_MULTICAST_BYTES_XMIT | NDIS_STATISTICS_FLAGS_VALID_BROADCAST_BYTES_XMIT;
        stats.ifInDiscards=a->RxDrop; stats.ifInErrors=a->RxDrop;
        stats.ifHCInOctets=a->RxBytes; stats.ifHCOutOctets=a->TxBytes;
        stats.ifHCInUcastPkts=a->RxClass[0]; stats.ifHCInMulticastPkts=a->RxClass[1]; stats.ifHCInBroadcastPkts=a->RxClass[2];
        stats.ifHCOutUcastPkts=a->TxClass[0]; stats.ifHCOutMulticastPkts=a->TxClass[1]; stats.ifHCOutBroadcastPkts=a->TxClass[2];
        stats.ifHCInUcastOctets=a->RxClassBytes[0]; stats.ifHCInMulticastOctets=a->RxClassBytes[1]; stats.ifHCInBroadcastOctets=a->RxClassBytes[2];
        stats.ifHCOutUcastOctets=a->TxClassBytes[0]; stats.ifHCOutMulticastOctets=a->TxClassBytes[1]; stats.ifHCOutBroadcastOctets=a->TxClassBytes[2];
        stats.ifOutErrors=a->TxErr; stats.ifOutDiscards=a->TxErr;
        src=&stats; size=sizeof(stats); break;
    default: result=NDIS_STATUS_NOT_SUPPORTED; goto done;
    }
    goto copy;
counter:
    if(len>=sizeof(big)) { src=&big; size=sizeof(big); }
    else { v=(ULONG)big; size=sizeof(v); }
copy:
    if(len<size) {
        r->DATA.QUERY_INFORMATION.BytesNeeded=size;
        result=NDIS_STATUS_BUFFER_TOO_SHORT;
    } else {
        if(size) RtlCopyMemory(r->DATA.QUERY_INFORMATION.InformationBuffer,src,size);
        r->DATA.QUERY_INFORMATION.BytesWritten=size;
    }
done:
    NdisReleaseSpinLock(&a->Lock);
    return result;
}
static VOID CancelOid(NDIS_HANDLE ctx,PVOID id)
{
    UNREFERENCED_PARAMETER(ctx); UNREFERENCED_PARAMETER(id);
}
static VOID PnpEvent(NDIS_HANDLE ctx,PNET_DEVICE_PNP_EVENT event)
{
    UNREFERENCED_PARAMETER(ctx); UNREFERENCED_PARAMETER(event);
}
static NDIS_STATUS Initialize(NDIS_HANDLE h,NDIS_HANDLE context,PNDIS_MINIPORT_INIT_PARAMETERS params)
{
    UNREFERENCED_PARAMETER(context); UNREFERENCED_PARAMETER(params);
    if(InterlockedCompareExchange(&Instance,1,0)) return NDIS_STATUS_ADAPTER_NOT_FOUND;
    NET_ADAPTER *a=NdisAllocateMemoryWithTagPriority(h,sizeof(*a),NET_TAG,NormalPoolPriority);
    if(!a) { InterlockedExchange(&Instance,0); return NDIS_STATUS_RESOURCES; }
    RtlZeroMemory(a,sizeof(*a));
    a->Handle=h; a->Paused=1; a->Lookahead=1500;
    NdisAllocateSpinLock(&a->Lock);
    KeInitializeEvent(&a->Wake,SynchronizationEvent,FALSE);
    KeInitializeEvent(&a->Idle,NotificationEvent,FALSE);
    NDIS_STATUS s=NDIS_STATUS_ADAPTER_NOT_FOUND;
    if(!NT_SUCCESS(Connect(a))) goto fail;
    NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES reg={0};
    reg.Header.Type=NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES;
    reg.Header.Revision=NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES_REVISION_2;
    reg.Header.Size=NDIS_SIZEOF_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES_REVISION_2;
    reg.MiniportAdapterContext=a;
    reg.InterfaceType=NdisInterfaceInternal;
    s=NdisMSetMiniportAttributes(h,(PNDIS_MINIPORT_ADAPTER_ATTRIBUTES)&reg);
    if(s!=NDIS_STATUS_SUCCESS) goto fail;
    NET_BUFFER_LIST_POOL_PARAMETERS pp={0};
    pp.Header.Type=NDIS_OBJECT_TYPE_DEFAULT;
    pp.Header.Revision=NET_BUFFER_LIST_POOL_PARAMETERS_REVISION_1;
    pp.Header.Size=NDIS_SIZEOF_NET_BUFFER_LIST_POOL_PARAMETERS_REVISION_1;
    pp.ProtocolId=NDIS_PROTOCOL_ID_DEFAULT; pp.fAllocateNetBuffer=TRUE; pp.PoolTag=NET_TAG;
    s=NDIS_STATUS_RESOURCES;
    a->Pool=NdisAllocateNetBufferListPool(h,&pp);
    if(!a->Pool) goto fail;
    a->Mdl=NdisAllocateMdl(h,a->RxCopy,sizeof(a->RxCopy));
    if(!a->Mdl) goto fail;
    a->Nbl=NdisAllocateNetBufferAndNetBufferList(a->Pool,0,0,a->Mdl,0,sizeof(a->RxCopy));
    if(!a->Nbl) goto fail;
    a->Nbl->SourceHandle=h;
    NET_BUFFER_DATA_LENGTH(NET_BUFFER_LIST_FIRST_NB(a->Nbl))=0;
    NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES gen={0};
    gen.Header.Type=NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES;
    gen.Header.Revision=NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES_REVISION_2;
    gen.Header.Size=NDIS_SIZEOF_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES_REVISION_2;
    gen.MediaType=NdisMedium802_3; gen.PhysicalMediumType=NdisPhysicalMedium802_3;
    gen.MtuSize=1500; gen.MaxXmitLinkSpeed=gen.MaxRcvLinkSpeed=1000000000ULL;
    gen.XmitLinkSpeed=gen.RcvLinkSpeed=NDIS_LINK_SPEED_UNKNOWN;
    gen.MediaConnectState=MediaConnectStateDisconnected; gen.MediaDuplexState=MediaDuplexStateUnknown;
    gen.LookaheadSize=1500; gen.MacOptions=NDIS_MAC_OPTION_COPY_LOOKAHEAD_DATA|NDIS_MAC_OPTION_TRANSFERS_NOT_PEND|NDIS_MAC_OPTION_NO_LOOPBACK;
    gen.SupportedPacketFilters=NET_FILTERS; gen.MaxMulticastListSize=NET_MCAST;
    gen.MacAddressLength=6;
    RtlCopyMemory(gen.PermanentMacAddress,a->Mac,6); RtlCopyMemory(gen.CurrentMacAddress,a->Mac,6);
    gen.AccessType=NET_IF_ACCESS_BROADCAST; gen.DirectionType=NET_IF_DIRECTION_SENDRECEIVE;
    gen.ConnectionType=NET_IF_CONNECTION_DEDICATED; gen.IfType=IF_TYPE_ETHERNET_CSMACD;
    gen.IfConnectorPresent=TRUE; gen.SupportedPauseFunctions=NdisPauseFunctionsUnsupported;
    gen.SupportedStatistics=NDIS_STATISTICS_XMIT_OK_SUPPORTED|NDIS_STATISTICS_RCV_OK_SUPPORTED|
        NDIS_STATISTICS_XMIT_ERROR_SUPPORTED|NDIS_STATISTICS_RCV_ERROR_SUPPORTED|NDIS_STATISTICS_RCV_NO_BUFFER_SUPPORTED|
        NDIS_STATISTICS_DIRECTED_FRAMES_RCV_SUPPORTED|NDIS_STATISTICS_MULTICAST_FRAMES_RCV_SUPPORTED|
        NDIS_STATISTICS_BROADCAST_FRAMES_RCV_SUPPORTED|NDIS_STATISTICS_DIRECTED_FRAMES_XMIT_SUPPORTED|
        NDIS_STATISTICS_MULTICAST_FRAMES_XMIT_SUPPORTED|NDIS_STATISTICS_BROADCAST_FRAMES_XMIT_SUPPORTED|
        NDIS_STATISTICS_BYTES_RCV_SUPPORTED|NDIS_STATISTICS_BYTES_XMIT_SUPPORTED|NDIS_STATISTICS_GEN_STATISTICS_SUPPORTED;
    gen.SupportedOidList=(PNDIS_OID)Oids; gen.SupportedOidListLength=sizeof(Oids);
    s=NdisMSetMiniportAttributes(h,(PNDIS_MINIPORT_ADAPTER_ATTRIBUTES)&gen);
    if(s!=NDIS_STATUS_SUCCESS) goto fail;
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa,NULL,OBJ_KERNEL_HANDLE,NULL,NULL);
    if(!NT_SUCCESS(PsCreateSystemThread(&a->Thread,THREAD_ALL_ACCESS,&oa,NULL,NULL,Worker,a))) {
        a->Thread=NULL; s=NDIS_STATUS_RESOURCES; goto fail;
    }
    NdisWriteErrorLogEntry(h,NDIS_ERROR_CODE_UNSUPPORTED_CONFIGURATION,3,0x4d545330UL,47UL,(ULONG)0);
    return NDIS_STATUS_SUCCESS;
fail:
    NdisWriteErrorLogEntry(h,NDIS_ERROR_CODE_UNSUPPORTED_CONFIGURATION,3,0x4d545330UL,47UL,(ULONG)s);
    Cleanup(a);
    return s;
}
static NDIS_STATUS SetOptions(NDIS_HANDLE h,NDIS_HANDLE c)
{
    UNREFERENCED_PARAMETER(h); UNREFERENCED_PARAMETER(c); return NDIS_STATUS_SUCCESS;
}
static VOID Unload(PDRIVER_OBJECT driver)
{
    UNREFERENCED_PARAMETER(driver); NdisMDeregisterMiniportDriver(DriverHandle);
}
DRIVER_INITIALIZE DriverEntry;
NTSTATUS DriverEntry(PDRIVER_OBJECT driver,PUNICODE_STRING path)
{
    NDIS_MINIPORT_DRIVER_CHARACTERISTICS c={0};
    c.Header.Type=NDIS_OBJECT_TYPE_MINIPORT_DRIVER_CHARACTERISTICS;
    c.Header.Revision=NDIS_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_2;
    c.Header.Size=NDIS_SIZEOF_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_2;
    c.MajorNdisVersion=NDIS_MINIPORT_MAJOR_VERSION; c.MinorNdisVersion=NDIS_MINIPORT_MINOR_VERSION;
    c.MajorDriverVersion=1; c.MinorDriverVersion=0;
    c.SetOptionsHandler=SetOptions; c.InitializeHandlerEx=Initialize; c.HaltHandlerEx=Halt;
    c.UnloadHandler=Unload; c.PauseHandler=Pause; c.RestartHandler=Restart;
    c.OidRequestHandler=Oid; c.SendNetBufferListsHandler=Send; c.ReturnNetBufferListsHandler=ReturnNbl;
    c.CancelSendHandler=CancelSend; c.DevicePnPEventNotifyHandler=PnpEvent;
    c.ShutdownHandlerEx=Shutdown; c.CancelOidRequestHandler=CancelOid;
    return NdisMRegisterMiniportDriver(driver,path,NULL,&c,&DriverHandle)==NDIS_STATUS_SUCCESS?
        STATUS_SUCCESS:STATUS_UNSUCCESSFUL;
}
