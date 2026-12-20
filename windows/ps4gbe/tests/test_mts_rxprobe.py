#!/usr/bin/env python3
"""Compile actual RX-only probe core and exercise guarded live logic with mocked MMIO."""
from pathlib import Path
import subprocess,tempfile,os
src=(Path(__file__).resolve().parents[1]/'txprobe'/'ps4mtstxprobe.c').read_text()
tx=src[src.index('#define TX_RING_BYTES'):src.index('typedef struct {\n    volatile TX_DESC *Ring;')]
mmio=src[src.index('static ULONG TxRead('):src.index('static int TxLiveLayout(')]
rx=src[src.index('/* Begin portable RX probe core'):src.index('/* End portable RX probe core. */')]
shim=r'''
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
typedef uint32_t ULONG;
typedef uint64_t ULONGLONG;
typedef uintptr_t ULONG_PTR;
typedef unsigned char UCHAR,*PUCHAR;
typedef void* PVOID;
#define RtlZeroMemory(p,n) memset(p,0,n)
#define RtlFillMemory(p,n,v) memset(p,v,n)
static ULONG regs[1024], writes, starts, kicks, stops, txwrites, waits, mode;
static ULONG ringbus,poolbus,phy_calls,phy_writes,phy_mode;
static volatile ULONG *ring;
static UCHAR *pool;
static void KeMemoryBarrier(void) {}
static ULONG READ_REGISTER_ULONG(volatile ULONG *p) {
    assert(p>=regs && p<regs+1024); return *p;
}
static void receive(unsigned slot,unsigned kind) {
    volatile ULONG *d=ring+4*slot;
    assert(!(d[0]&0x80000000U) && d[1]==poolbus+slot*0x600);
    UCHAR *p=pool+slot*0x600;
    memset(p,0,60);
    memset(p,0xff,6); p[6]=2; p[12]=0x88; p[13]=kind==2?0xb6:0xb7;
    memcpy(p+14,"PS4-MTS-RX-01",13);
    d[0]=0xb000003cU | (slot==255?0x40000000U:0) | (kind==0?0x01000000U:0);
}
static void WRITE_REGISTER_ULONG(volatile ULONG *p, ULONG v) {
    unsigned off=(unsigned)(p-regs)*4;
    ++writes;
    if(off==0) {
        if(v==0x8000U) {*p=0; return;}
        const unsigned command[]={0x4200,0x4300,0x5f00,0x4000,0x01471e20,0x1ee0,0x4100,0x4100,0x01471e20,0x1e60,0x01471e20,0x1ee0,0x4100,0x4100};
        const unsigned values[]={0x3a2,0x9441,0,0x1040,0,0x10,0x7969,0x7969,0,0,0,0,0x7969,0x796d};
        assert(phy_calls<14 && v==command[phy_calls]);
        if(v==0x1e60) {++phy_writes; regs[4/4]=0xb19;}
        *p=((phy_mode==1 && phy_calls==1?0xffff:values[phy_calls])<<16)|0x8000;
        ++phy_calls;
        return;
    }
    if(off==0x54) {assert(v==0x007ffffaU); if(mode!=1)*p=v;}
    else if(off==0x48) {assert(v==ringbus); if(mode!=2)*p=v;}
    else if(off==0x40) {assert(v==ringbus); *p=v;}
    else if(off==0x38) {
        if(v==1) {
            ++starts;
            for(unsigned i=0;i<256;i++)assert(!(ring[i*4]&0x80000000U));
            *p=mode==3?1:8;
        } else if(v==4) {
            ++kicks;
            if(mode==0 || mode==5 || mode==7) {
                receive(0,0); receive(1,1); receive(2,2);
                if(mode==5)ring[1]^=4;
                regs[0x40/4]=ringbus+48;
            } else if(mode==6) {
                for(unsigned i=0;i<256;i++)receive(i,1);
            }
            *p=8;
        } else if(v==2) {++stops; *p=mode==7?8:0;}
        else assert(0);
    } else if(off==0x34) {++txwrites; assert(v==2); *p=0;}
    else assert(0 && "unexpected MMIO write");
}
static void TxWait1ms(void) {++waits;}
'''
cases=r'''
static _Alignas(4096) UCHAR raw[RX_RAW_BYTES];
static RX_LAYOUT setup(unsigned m) {
    RX_LAYOUT l={0};
    memset(raw,0xa5,sizeof raw); memset(regs,0,sizeof regs);
    regs[0x3c/4]=0x10000f00;regs[0x40/4]=0x100044f0;
    regs[0x44/4]=0x10000000;regs[0x48/4]=0x10004000;regs[0x54/4]=0x1018;
    writes=starts=kicks=stops=txwrites=waits=0;phy_calls=phy_writes=phy_mode=0;mode=m;
    assert(RxPlan(raw,0x20001000ULL,&l));
    assert(l.RingBus==0x20004000U && l.PoolBus==0x20008000U);
    RxPrepare(&l);
    ringbus=l.RingBus;poolbus=l.PoolBus;ring=l.Ring[0].Word;pool=l.Pool;
    return l;
}
int main(void) {
    RX_LAYOUT l={0};
    assert(!RxPlan(raw,0,&l) && !RxPlan(raw,0xffffd000ULL,&l));
    assert(!RxPlan(raw,0x10002000ULL,&l) && !RxPlan(raw+1,0x20001000ULL,&l));
    for(unsigned m=0;m<=7;m++){
        l=setup(m);
        ULONG pub=0,addresses,padding,owned;
        RX_OBS o={0};
        assert(!RxCheckGuards(&l,&addresses,&padding,&owned) && addresses==256 && padding && owned==256);
        ULONG r=RxRunOne((PUCHAR)regs,&l,&pub,&o);
        if(m==0 || m==7) assert(r==0 && pub && o.Seen==3 && o.Good==2 && o.Dropped==1 &&
            o.Matched && o.MatchSlot==2 && o.MatchLength==60 && kicks==1);
        if(m==1)assert(r==2&&!pub&&!starts);
        if(m==2)assert(r==3&&pub&&!starts);
        if(m==3)assert(r==4&&pub&&starts==1&&!kicks);
        if(m==4)assert(r==7&&pub&&waits==1000&&!o.Seen);
        if(m==5)assert(r==6&&pub&&!o.Seen);
        if(m==6)assert(r==8&&pub&&o.Seen==256&&!o.Matched);
        if(pub) {
            ULONG stopped=RxStopOne((PUCHAR)regs);
            assert(stops==1 && (m==7?stopped==5:!stopped));
            assert(!txwrites && regs[0x44/4]==TX_INHERITED && regs[0x3c/4]==0x10000f00);
            assert((m==5?1U:0U)==RxCheckGuards(&l,&addresses,&padding,&owned));
            assert(RxRunOne((PUCHAR)regs,&l,&pub,&o)==1 && kicks<=1);
        }
    }
    l=setup(0);regs[0x34/4]=8;ULONG pub=0;RX_OBS o={0};
    assert(RxRunOne((PUCHAR)regs,&l,&pub,&o)==1&&!pub&&!writes);
    l=setup(0);regs[4/4]=0xb18;ULONG phy[7];
    assert(RxRestoreCarrier((PUCHAR)regs,phy)==0 && phy_calls==14 && phy_writes==1 && phy[5]==0x10 && phy[6]==0);
    l=setup(0);regs[4/4]=0xb18;phy_mode=1;
    assert(RxRestoreCarrier((PUCHAR)regs,phy)==9 && phy_calls==2 && !phy_writes);
    puts("MTS RX diagnostic: bounds, marker, bad address/CRC, ring full, timeout, stop and TX isolation tests passed");
}
'''
with tempfile.TemporaryDirectory(prefix='mts-rxprobe-') as tmp:
    p=Path(tmp)/'test.c'; exe=Path(tmp)/'test'
    p.write_text(shim+tx+mmio+rx+cases)
    subprocess.run([os.environ.get('CC','gcc'),'-std=c11','-Wall','-Wextra','-Werror','-fsanitize=undefined','-fno-sanitize-recover=all',str(p),'-o',str(exe)],check=True)
    subprocess.run([str(exe)],check=True)
