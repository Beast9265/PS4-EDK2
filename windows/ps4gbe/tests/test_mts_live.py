#!/usr/bin/env python3
"""Test the actual combined-ring core on host memory, not real DMA."""
from pathlib import Path
import subprocess,tempfile,os
root=Path(__file__).resolve().parents[1]
src=(root/'txprobe/ps4mtstxprobe.c').read_text()
core=(root/'txprobe/live_core.h').read_text()
const=src[src.index('#define TX_RING_BYTES'):src.index('typedef struct {\n    volatile TX_DESC *Ring;')]
rx=src[src.index('#define RX_POOL_BYTES'):src.index('typedef struct {\n    ULONG Seen, Good')]
plan=src[src.index('static int RxPlan('):src.index('/* Count actual hardware completions')]
guards=src[src.index('static ULONG RxCheckGuards('):src.index('/* End portable RX probe core.') ]
mmio=src[src.index('static ULONG TxRead('):src.index('static void TxWrite(')]
shim=r'''
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
typedef uint32_t ULONG;
typedef uint64_t ULONGLONG;
typedef uintptr_t ULONG_PTR;
typedef uint8_t UCHAR,*PUCHAR;
typedef void *PVOID;
#define RtlZeroMemory(p,n) memset(p,0,n)
#define RtlFillMemory(p,n,v) memset(p,v,n)
#define RtlCopyMemory(p,s,n) memcpy(p,s,n)
#define KeMemoryBarrier() __sync_synchronize()
#define MTS_NET_TX_LIMIT 128U
#define READ_REGISTER_ULONG(p) (*(p))
'''
case=r'''
static _Alignas(4096) UCHAR raw[RX_RAW_BYTES*2],frame[1514],copy[1514];
static ULONG regs[1024];
int main(void) {
    LIVE_RING l={0};
    assert(RxPlan(raw,0x20001000,&l.Tx));
    assert(RxPlan(raw+RX_RAW_BYTES,0x20001000+RX_RAW_BYTES,&l.Rx));
    assert(l.Tx.PoolBus+RX_POOL_BYTES<=l.Rx.RingBus);
    memset(raw,0xa5,sizeof(raw));
    LivePrepare(&l);
    regs[0x44/4]=regs[0x3c/4]=l.Tx.RingBus;
    regs[0x48/4]=regs[0x40/4]=l.Rx.RingBus;
    regs[0x54/4]=TX_MASK;
    assert(LiveLayout((PUCHAR)regs,&l));
    regs[0x40/4]+=4096;
    assert(!LiveLayout((PUCHAR)regs,&l));
    regs[0x40/4]=l.Rx.RingBus;
    memset(frame,0xab,sizeof frame);
    frame[12]=8;frame[13]=0;
    for(ULONG i=0;i<600;++i) {
        ULONG slot=i%256, eor=slot==255?TX_EOR:0, n=i%2?1514:42,length=0;
        volatile TX_DESC *tx=&l.Tx.Ring[slot],*rx=&l.Rx.Ring[slot];
        assert(LiveSubmit(&l,frame,n,i)==1);
        assert(l.TxCount==1);
        assert(!LiveRetire(&l));
        assert(tx->Word[1]==l.Tx.PoolBus+slot*1536);
        assert(!memcmp(l.Tx.Pool+slot*1536,frame,n));
        if(n==42) for(ULONG j=n;j<60;++j) assert(!l.Tx.Pool[slot*1536+j]);
        tx->Word[0]|=TX_COWN;tx->Word[2]=0;
        assert(LiveRetire(&l)==1);
        assert(tx->Word[0]==(TX_COWN|eor)&&tx->Word[2]==TX_SENTINEL);
        memcpy(l.Rx.Pool+slot*1536,frame,n);
        rx->Word[0]=TX_COWN|eor|0x30000000U|n;
        assert(LiveReceive(&l,copy,&length)==1&&length==n&&!memcmp(copy,frame,n));
        assert(rx->Word[0]==(eor|1536));
    }
    assert(l.Submitted==600&&l.Completed==600&&l.RxGood==600);
    /* Fill the whole in-flight window and retire only a completed prefix,
     * including wrap through descriptor 255. Do not reclaim COWN without
     * valid writeback; refuse overwriting an outstanding slot. */
    for(ULONG round=0;round<15;++round) {
        ULONG tail=l.TxTail;
        for(ULONG j=0;j<MTS_NET_TX_LIMIT;++j) {
            assert(LiveSubmit(&l,frame,1514,100+round)==1);
        }
        assert(l.TxCount==128&&LiveSubmit(&l,frame,42,100)==0);
        assert(LiveTimedOut(&l,10000200ULL));
        assert(!LiveTimedOut(&l,200));
        volatile TX_DESC *later=&l.Tx.Ring[(tail+1)%256];
        later->Word[0]|=TX_COWN; later->Word[2]=0;
        assert(!LiveRetire(&l));
        volatile TX_DESC *first=&l.Tx.Ring[tail];
        first->Word[0]|=TX_COWN; first->Word[2]=TX_SENTINEL;
        assert(!LiveRetire(&l));
        first->Word[2]=0;
        assert(LiveRetire(&l)==1&&LiveRetire(&l)==1);
        for(ULONG j=2;j<MTS_NET_TX_LIMIT;++j) {
            ULONG slot=(tail+j)%256;
            l.Tx.Ring[slot].Word[0]|=TX_COWN;
            l.Tx.Ring[slot].Word[2]=0;
            assert(LiveRetire(&l)==1);
        }
        assert(!l.TxCount&&l.TxHead==l.TxTail&&LiveLedgerValid(&l));
    }
    assert(l.Submitted==2520&&l.Completed==2520);
    l.Completed=l.Submitted=0xfffffffeU;
    for(ULONG j=0;j<3;++j) {
        ULONG i=l.TxHead;
        assert(LiveSubmit(&l,frame,60,100)==1);
        l.Tx.Ring[i].Word[0]|=TX_COWN; l.Tx.Ring[i].Word[2]=0;
        assert(LiveRetire(&l)==1);
    }
    assert(l.Completed==1&&l.Submitted==1&&LiveLedgerValid(&l));
    ULONG snapshot[7], g[7]={0,0,0,0,0,1,0};
    LiveStopSnapshot((PUCHAR)regs,snapshot);
    assert(LiveStopValid(&l,snapshot));
    regs[0x34/4]=8;
    LiveStopSnapshot((PUCHAR)regs,snapshot);
    assert(!LiveStopValid(&l,snapshot));
    regs[0x34/4]=0;
    regs[0x40/4]+=1;
    LiveStopSnapshot((PUCHAR)regs,snapshot);
    assert(!LiveStopValid(&l,snapshot));
    regs[0x40/4]-=1;
    LiveStopGuards(&l,raw,g);
    assert(g[0]==0&&g[1]==256&&g[2]==256&&g[3]&&g[4]);
    raw[0]=0;
    LiveStopGuards(&l,raw,g);
    assert(g[0]&&!g[4]);
    raw[0]=0xa5;
    ((UCHAR *)l.Tx.Ring)[TX_SLOTS*16]=1;
    LiveStopGuards(&l,raw,g);
    assert(g[0]&&!g[3]);
    ((UCHAR *)l.Tx.Ring)[TX_SLOTS*16]=0;
    l.Tx.Ring[0].Word[3]=1;
    LiveStopGuards(&l,raw,g);
    assert(g[0]&&g[1]==255);
    l.Tx.Ring[0].Word[3]=0;
    l.Rx.Ring[0].Word[1]^=4;
    LiveStopGuards(&l,raw,g);
    assert(g[0]&&g[2]==255);
    l.Rx.Ring[0].Word[1]^=4;
    LiveStopGuards(&l,raw,g);
    assert(!g[0]);
    puts("M9 stop evidence: controls, cursors, TX descriptor, RX address, ring padding and raw guards checked");
    ULONG slot=l.RxSlot,len;
    volatile TX_DESC *r=&l.Rx.Ring[slot];
    r->Word[0]=0xb100003c;
    assert(LiveReceive(&l,copy,&len)==2&&len==0);
    r=&l.Rx.Ring[l.RxSlot];r->Word[0]=0xb000003c;r->Word[1]^=4;
    assert(LiveReceive(&l,copy,&len)==-1&&(r->Word[0]&TX_COWN));
    frame[12]=0x81;frame[13]=0;
    assert(LiveSubmit(&l,frame,60,0)==-2);
    assert(LiveSubmit(&l,frame,0xffffffffU,0)==-2);
    frame[12]=8;
    assert(LiveSubmit(&l,frame,60,0)==1);
    volatile TX_DESC *t=&l.Tx.Ring[l.TxTail];
    t->Word[0]|=TX_COWN;t->Word[1]^=4;t->Word[2]=0;
    assert(LiveRetire(&l)==-1&&l.TxLength[l.TxTail]==60);
    puts("M8 ring core: 2523 TX, 600 RX, full 128-slot batches, prefix retirement, counter/ring wrap, timeout, VLAN/CRC/address rejection passed");
}
'''
with tempfile.TemporaryDirectory() as d:
    p=Path(d)/'test.c'; p.write_text(shim+const+rx+plan+mmio+guards+core+case)
    subprocess.run([os.environ.get('CC','cc'),'-std=c11','-Wall','-Wextra','-Werror','-O2',str(p),'-o',str(Path(d)/'test')],check=True)
    subprocess.run([str(Path(d)/'test')],check=True)


