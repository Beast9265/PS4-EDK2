#!/usr/bin/env python3
"""Compile actual MTS TX-only portable core against MMIO and coherent-memory mocks."""
from pathlib import Path
import subprocess, tempfile, os
src=(Path(__file__).resolve().parents[1]/'txprobe'/'ps4mtstxprobe.c').read_text()
core=src[src.index('/* Begin portable TX probe core'):src.index('/* End portable TX probe core. */')]
shim=r'''
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
typedef uint32_t ULONG;
typedef uint64_t ULONGLONG;
typedef uintptr_t ULONG_PTR;
typedef unsigned char UCHAR, *PUCHAR;
typedef void *PVOID;
#define RtlZeroMemory(p,n) memset(p,0,n)
static ULONG regs[1024], writes, kick, waits, failmode, starts, stops, rxwrites;
static volatile ULONG *desc0;
static ULONG ringbus;
static void KeMemoryBarrier(void) {}
static ULONG READ_REGISTER_ULONG(volatile ULONG *p) {
    assert(p>=regs && p<regs+1024); return *p;
}
static void WRITE_REGISTER_ULONG(volatile ULONG *p, ULONG v) {
    unsigned off=(unsigned)(p-regs)*4;
    ++writes;
    if(off==0x54) {assert(v==0x007ffffaU); if(failmode!=1)*p=v;}
    else if(off==0x44) {assert(v==ringbus); if(failmode!=2)*p=v;}
    else if(off==0x3c) {assert(v==ringbus); *p=v;}
    else if(off==0x34) {
        if(v==1) {++starts; assert(desc0[0]==0x80000000U); *p=failmode==3?1:0;}
        else if(v==4) {
            ++kick; assert(desc0[0]==0x3000003cU && desc0[1]==ringbus+0x4000);
            if(failmode!=4 && failmode!=5) {
                desc0[0]|=0x80000000U; if(failmode==6)desc0[1]^=4;
                regs[0x3c/4]=ringbus+16;
            }
            *p=8;
        } else if(v==2) {++stops; *p=failmode==5?8:0;}
        else assert(0);
    } else if(off==0x38) { ++rxwrites; assert(v==2); *p=0; }
    else assert(0 && "unexpected MMIO write");
}
static void TxWait1ms(void) {++waits;}
'''
cases=r'''
static _Alignas(4096) UCHAR raw[TX_RAW_BYTES];
static const UCHAR mac[]={2,1,2,3,4,5};
static TX_LAYOUT setup(unsigned mode) {
    TX_LAYOUT l={0};
    memset(raw,0xa5,sizeof raw);
    memset(regs,0,sizeof regs);
    regs[0x3c/4]=0x10000f00; regs[0x40/4]=0x100044f0;
    regs[0x44/4]=0x10000000; regs[0x48/4]=0x10004000; regs[0x54/4]=0x1018;
    writes=kick=waits=starts=stops=rxwrites=0; failmode=mode;
    assert(TxPlan(raw,0x20001000ULL,&l));
    assert(l.RingBus==0x20004000U && l.FrameBus==0x20008000U);
    TxPrepare(&l,mac);
    ringbus=l.RingBus;
    desc0=l.Ring[0].Word;
    return l;
}
int main(void) {
    TX_LAYOUT l={0};
    assert(!TxPlan(raw,0,&l));
    assert(!TxPlan(raw,0xfffff000ULL,&l));
    assert(!TxPlan(raw,0x10002000ULL,&l));
    assert(!TxPlan(raw+1,0x20001000ULL,&l));
    for(unsigned mode=0;mode<=6;mode++) {
        l=setup(mode);
        ULONG pub=0,polls=0,idle=0,frame=0;
        assert(!TxCheckGuards(&l,mac,&idle,&frame) && idle==255 && frame);
        ULONG r=TxRunOne((PUCHAR)regs,&l,&pub,&polls);
        if(mode==0)assert(r==0 && pub && polls==1 && kick==1 && starts==1 && desc0[0]==0xb000003cU);
        if(mode==1)assert(r==2 && !pub && !kick);
        if(mode==2)assert(r==3 && pub && !starts);
        if(mode==3)assert(r==4 && pub && starts==1 && !kick);
        if(mode==4 || mode==5)assert(r==7 && pub && polls==500 && kick==1);
        if(mode==6)assert(r==6 && pub && kick==1);
        if(pub) {
            ULONG halted=TxStopOne((PUCHAR)regs);
            assert(stops==1 && (mode==5?halted==5:halted==0));
            assert(!rxwrites && regs[0x48/4]==RX_INHERITED && regs[0x40/4]==0x100044f0);
            assert(!TxCheckGuards(&l,mac,&idle,&frame));
            assert(TxRunOne((PUCHAR)regs,&l,&pub,&polls)==1 && kick<=1);
        }
    }
    l=setup(0); regs[0x38/4]=8; ULONG pub=0,polls=0;
    assert(TxRunOne((PUCHAR)regs,&l,&pub,&polls)==1 && !pub && !writes);
    l=setup(0); l.Frame[59]=1; ULONG idle,frame;
    assert(TxCheckGuards(&l,mac,&idle,&frame)==1 && !frame);
    puts("MTS TX probe: allocation bounds, single descriptor, start/readback, timeout, stop, RX isolation, guard tests passed");
}
'''
with tempfile.TemporaryDirectory(prefix="mts-txprobe-") as tmp:
    p=Path(tmp)/'test.c'
    exe=Path(tmp)/'test'
    p.write_text(shim+core+cases)
    subprocess.run([os.environ.get('CC','gcc'),'-std=c11','-Wall','-Wextra','-Werror','-fsanitize=undefined','-fno-sanitize-recover=all',str(p),'-o',str(exe)],check=True)
    subprocess.run([str(exe)],check=True)
