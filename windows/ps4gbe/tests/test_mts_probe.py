#!/usr/bin/env python3
"""Host tests for the actual read-only MTS probe; no WDK or hardware needed."""
import os
from pathlib import Path
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[1] / "ps4gbe.c").read_text()
begin = source.index("/* Baikal MTS backend, M1 observation only.")
end = source.index("static NDIS_STATUS MiniportInitialize(", begin)
probe = source[begin:end]

# Deliberately provide read-only register/config mocks, no write or DMA API.
preamble = r'''#include <stdint.h>
#include <stdarg.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
typedef uint32_t ULONG;
typedef int32_t LONG;
typedef int64_t LONGLONG;
typedef uint64_t ULONGLONG;
typedef void *PVOID, *NDIS_HANDLE;
typedef unsigned char *PUCHAR;
typedef int NDIS_STATUS;
typedef union { LONGLONG QuadPart; struct {ULONG LowPart; LONG HighPart;}; } PHYSICAL_ADDRESS;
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
static unsigned reads, maps, unmaps, fail_off, map_mode, stage_count[14], lastissues, lastBarHigh, lastBarValid;
static ULONGLONG expectedPa;
static ULONG NdisMGetBusData(NDIS_HANDLE h, unsigned space, unsigned off, void *out, unsigned len) {
    (void)h; (void)space; assert(len==4);
    if (off==fail_off) return 0;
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
    assert(p>=regs && p<regs+1024); ++reads; return *p;
}
static void NdisWriteErrorLogEntry(NDIS_HANDLE h, int err, ULONG n, ...) {
    (void)h; (void)err; va_list v; va_start(v,n);
    /* Marker has type unsigned long in the host test, Windows ULONG on target. */
    assert(va_arg(v,unsigned long)==0x4d545330UL); ULONG stage=va_arg(v,ULONG);
    assert(stage>=1 && stage<=13); ++stage_count[stage];
    const unsigned expected[]={0,3,3,8,4,7,8,7,5,7,0,0,0,9}; assert(n==expected[stage]);
    for (ULONG i=2;i<n;i++) {
        ULONG x=va_arg(v,ULONG);
        if(stage==8 && i==4) lastissues=x;
        if(stage==9 && i==5) lastBarHigh=x;
        if(stage==9 && i==6) lastBarValid=x;
    }
    va_end(v);
}
'''
cases = r'''static NDIS_RESOURCE_LIST r;
static void setup(void) {
    memset(pci,0,sizeof pci); memset(regs,0,sizeof regs); memset(stage_count,0,sizeof stage_count);
    maps=unmaps=reads=map_mode=lastissues=lastBarHigh=lastBarValid=0; fail_off=~0U;
    expectedPa=0xc2000000ULL;
    pci[0x10/4]=0xc2000000U; pci[4/4]=0x0546; pci[8/4]=0x02000000;
    r=(NDIS_RESOURCE_LIST){0}; r.Count=1; r.PartialDescriptors[0].Type=3;
    r.PartialDescriptors[0].u.Memory.Start.QuadPart=0xc2000000ULL;
    r.PartialDescriptors[0].u.Memory.Length=4096;
    regs[4/4]=0xb18; regs[8/4]=0x0f597c00; regs[0x10/4]=0x85;
    regs[0x14/4]=0x0201; regs[0x18/4]=0x02030405; regs[0x54/4]=0x1018;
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
    puts("MTS probe tests: 21 passed");
}
'''
with tempfile.TemporaryDirectory(prefix="ps4-mts-probe-") as tmp:
    p = Path(tmp) / "probe.c"
    exe = Path(tmp) / "probe"
    p.write_text(preamble + probe + cases)
    subprocess.run([os.environ.get("CC", "gcc"), "-std=c11", "-Wall", "-Wextra",
                    "-Werror", "-fsanitize=undefined", "-fno-sanitize-recover=all",
                    str(p), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
