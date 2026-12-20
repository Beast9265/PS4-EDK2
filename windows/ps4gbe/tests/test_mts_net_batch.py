#!/usr/bin/env python3
"""Exercise the real M8 NBL job/descriptor ledger with a small NDIS shim."""
from pathlib import Path
import os,subprocess,tempfile
root=Path(__file__).resolve().parents[1]
src=(root/'net/ps4mtsnet.c').read_text()
iface=(root/'mts_net_interface.h').read_text()
abi=iface[iface.index('#define MTS_NET_VERSION'):iface.rindex('#endif')]
types=src[src.index('#define NET_QUEUE'):src.index('static NDIS_HANDLE DriverHandle;')]
classify=src[src.index('static ULONG Classify('):src.index('/* The caller holds Lock. */')]
append=src[src.index('static void AppendNbl('):src.index('static void RxBatch(')]
pop=src[src.index('static PNET_BUFFER_LIST Pop('):src.index('static void Complete(')]
logic=src[src.index('static VOID FinishJobs('):src.index('static NTSTATUS Exchange(')]
shim=r'''
#include <assert.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
typedef uint32_t ULONG;
typedef uint64_t ULONGLONG;
typedef uint8_t UCHAR,*PUCHAR,BOOLEAN;
typedef int32_t LONG,NDIS_STATUS;
typedef void VOID,*NDIS_HANDLE,*HANDLE,*PDEVICE_OBJECT,*PFILE_OBJECT,*PMDL;
typedef int NDIS_SPIN_LOCK,KEVENT;
#define TRUE 1
#define FALSE 0
#define NET_MCAST 32U
#define FIELD_OFFSET(t,f) offsetof(t,f)
#define CTL_CODE(a,b,c,d) (b)
#define FILE_DEVICE_UNKNOWN 0
#define METHOD_BUFFERED 0
#define FILE_READ_ACCESS 0
#define NDIS_STATUS_SUCCESS 0
#define NDIS_STATUS_PAUSED 1
#define NDIS_STATUS_FAILURE 2
#define NDIS_STATUS_INVALID_DATA 3
#define NDIS_STATUS_INVALID_LENGTH 4
#define NDIS_STATUS_RESOURCES 5
typedef struct NB { struct NB *next; ULONG length; UCHAR data[1514]; } NB,*PNET_BUFFER;
typedef struct NBL { struct NBL *next; NB *nb; NDIS_STATUS status; int completed; } NBL,*PNET_BUFFER_LIST;
#define NET_BUFFER_LIST_NEXT_NBL(n) ((n)->next)
#define NET_BUFFER_LIST_FIRST_NB(n) ((n)->nb)
#define NET_BUFFER_LIST_STATUS(n) ((n)->status)
#define NET_BUFFER_NEXT_NB(n) ((n)->next)
#define NET_BUFFER_DATA_LENGTH(n) ((n)->length)
#define RtlZeroMemory(p,n) memset(p,0,n)
#define RtlCopyMemory(p,s,n) memcpy(p,s,n)
static size_t RtlCompareMemory(const void *a,const void *b,size_t n) {
  size_t j=0;for(;j<n&&((const char*)a)[j]==((const char*)b)[j];++j){} return j;
}
#define NdisAcquireSpinLock(p) ((void)(p))
#define NdisReleaseSpinLock(p) ((void)(p))
static UCHAR *NdisGetDataBuffer(NB *b,ULONG len,UCHAR *p,ULONG align,ULONG offset) {
  (void)p;(void)align;(void)offset;return len==b->length?b->data:NULL;
}
static void NdisMSendNetBufferListsComplete(NDIS_HANDLE h,NBL *n,ULONG flags) {
  (void)h;(void)flags;while(n){assert(!n->completed);n->completed=1;n=n->next;}
}
'''
case=r'''
static MTS_NET_BATCH_IN input;
static NET_ADAPTER a;
static NB nb[400];
static NBL nbl[300];
static void init(void) {
    memset(&a,0,sizeof(a)); memset(nb,0,sizeof(nb)); memset(nbl,0,sizeof(nbl));
    a.Tx=&input; a.JobFill=NO_JOB; a.Mac[0]=2;
    for(unsigned i=0;i<400;++i){nb[i].length=60;nb[i].data[6]=2;nb[i].data[12]=8;}
}
static void enqueue(NBL *n) {
    AppendNbl(&a.Head,&a.Tail,n); ++a.Queued;
}
int main(void) {
    assert(MTS_NET_IN_BYTES(32)==sizeof(MTS_NET_BATCH_IN));
    assert(MTS_NET_OUT_BYTES(32)==sizeof(MTS_NET_BATCH_OUT));
    init();
    /* One NBL spans two batches, followed by dozens of independent NBLs. */
    nbl[0].nb=&nb[0];
    for(unsigned i=0;i<39;++i) nb[i].next=&nb[i+1];
    enqueue(&nbl[0]);
    for(unsigned i=1;i<=100;++i){nbl[i].nb=&nb[39+i];enqueue(&nbl[i]);}
    assert(FillBatch(&a)==32 && a.TrackCount==32 && !a.Jobs[0].Finished);
    assert(RetireBatch(&a,16)); FinishJobs(&a); assert(!nbl[0].completed);
    assert(FillBatch(&a)==32 && a.TrackCount==48 && a.Jobs[0].Finished);
    assert(RetireBatch(&a,39)); FinishJobs(&a); assert(!nbl[0].completed);
    assert(RetireBatch(&a,40)); FinishJobs(&a); assert(nbl[0].completed&&!nbl[1].completed);
    while(a.Queued||a.JobCount) {
        FillBatch(&a); assert(RetireBatch(&a,a.DoneSeq+a.TrackCount)); FinishJobs(&a);
    }
    for(unsigned i=0;i<=100;++i) assert(nbl[i].completed&&nbl[i].status==NDIS_STATUS_SUCCESS);
    assert(a.TxOk==140 && a.JobCount==0 && a.TrackCount==0);
    /* A full frontend ledger refuses another batch, without losing jobs. */
    init();
    for(unsigned i=0;i<200;++i) {nbl[i].nb=&nb[i];enqueue(&nbl[i]);}
    for(unsigned i=0;i<4;++i) assert(FillBatch(&a)==32);
    assert(a.TrackCount==128&&FillBatch(&a)==0);
    assert(!RetireBatch(&a,129));
    assert(RetireBatch(&a,64));FinishJobs(&a);
    for(unsigned i=0;i<64;++i) assert(nbl[i].completed);
    for(unsigned i=64;i<200;++i) assert(!nbl[i].completed);
    AbortJobs(&a,NDIS_STATUS_PAUSED);
    for(unsigned i=64;i<200;++i) assert(nbl[i].completed&&nbl[i].status==NDIS_STATUS_PAUSED);
    assert(!a.TrackCount&&!a.Queued&&!a.JobCount&&a.JobFill==NO_JOB&&!a.Synced);
    /* A malformed later NB must not prematurely complete a partly sent NBL. */
    init(); nbl[0].nb=&nb[0]; nb[0].next=&nb[1]; nb[1].length=10;
    enqueue(&nbl[0]);assert(FillBatch(&a)==1);FinishJobs(&a);assert(!nbl[0].completed);
    assert(RetireBatch(&a,1));FinishJobs(&a);assert(nbl[0].status==NDIS_STATUS_INVALID_LENGTH&&nbl[0].completed);
    /* 32-bit sequence wrap and completed count validation. */
    init(); a.DoneSeq=0xfffffffeU;
    for(unsigned i=0;i<3;++i) {nbl[i].nb=&nb[i];enqueue(&nbl[i]);}
    assert(FillBatch(&a)==3);assert(RetireBatch(&a,1));FinishJobs(&a);
    assert(a.DoneSeq==1&&a.TxOk==3&&nbl[2].completed);
    puts("M8 NDIS ledger: multi-NB batches, partial retirement, full queue, exactly-once pause flush, invalid NB, counter wrap passed");
}
'''
with tempfile.TemporaryDirectory() as d:
    p=Path(d)/'test.c'
    p.write_text(shim+abi+types+classify+'static BOOLEAN Running(NET_ADAPTER *a){return !a->Paused;}\n'+append+pop+logic+case)
    subprocess.run([os.environ.get('CC','cc'),'-std=c11','-Wall','-Wextra','-Werror','-O2',str(p),'-o',str(Path(d)/'test')],check=True)
    subprocess.run([str(Path(d)/'test')],check=True)
