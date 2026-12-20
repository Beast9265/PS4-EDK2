#!/usr/bin/env python3
"""Test actual glue BAR/resource validation without Windows or MMIO."""
from pathlib import Path
import os
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[1] / 'glue' / 'ps4mtsglue.c').read_text()
constants = source[source.index('#define GLUE_BAR_BASE'):source.index('typedef struct _GLUE_EXTENSION')]
validation = source[source.index('static NTSTATUS GlueDecodeBar'):source.index('/* End pure validation.')]
prefix = r'''#include <stdint.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
typedef uint32_t ULONG;
typedef int64_t LONGLONG;
typedef uint64_t ULONGLONG;
typedef int NTSTATUS;
typedef union {LONGLONG QuadPart;} PHYSICAL_ADDRESS;
typedef struct {
    ULONG Type;
    union { struct { PHYSICAL_ADDRESS Start; ULONG Length; } Memory; } u;
} CM_PARTIAL_RESOURCE_DESCRIPTOR, *PCM_PARTIAL_RESOURCE_DESCRIPTOR;
typedef struct {
    ULONG Count;
    CM_PARTIAL_RESOURCE_DESCRIPTOR PartialDescriptors[4];
} CM_PARTIAL_RESOURCE_LIST, *PCM_PARTIAL_RESOURCE_LIST;
typedef struct { CM_PARTIAL_RESOURCE_LIST PartialResourceList; } FULL;
typedef struct { ULONG Count; FULL List[1]; } CM_RESOURCE_LIST, *PCM_RESOURCE_LIST;
#define STATUS_SUCCESS 0
#define STATUS_DEVICE_CONFIGURATION_ERROR 1
#define CmResourceTypeMemory 3
#define PAGE_SIZE 4096
'''
cases = r'''static CM_RESOURCE_LIST raw, translated;
static PHYSICAL_ADDRESS gate;
static void setup(void) {
    memset(&raw,0,sizeof raw);
    raw.Count=1; raw.List[0].PartialResourceList.Count=3;
    const ULONGLONG addr[]={0xc8000000ULL,0xc8800000ULL,0xc9000000ULL};
    const ULONG len[]={0x2000,0x200000,0x200000};
    for (unsigned i=0;i<3;i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d=&raw.List[0].PartialResourceList.PartialDescriptors[i];
        d->Type=CmResourceTypeMemory; d->u.Memory.Start.QuadPart=addr[i]; d->u.Memory.Length=len[i];
    }
    translated=raw; gate.QuadPart=0;
}
int main(void) {
    ULONGLONG base=0;
    assert(GlueDecodeBar(0xc8800004U,0,&base)==0 && base==0xc8800000ULL);
    assert(GlueDecodeBar(0xc8800008U,0xdeadbeefU,&base)==0 && base==0xc8800000ULL);
    assert(GlueDecodeBar(0xc8800004U,1,&base)==1);
    assert(GlueDecodeBar(0xc8800001U,0,&base)==1);
    assert(GlueDecodeBar(0xc8800002U,0,&base)==1);
    assert(GlueDecodeBar(0xc8800006U,0,&base)==1);
    assert(GlueDecodeBar(0xc9000004U,0,&base)==1);
    setup(); assert(GlueSelectGateResource(&raw,&translated,GLUE_BAR_BASE,&gate)==0 && gate.QuadPart==0xc8910450ULL);
    setup(); translated.List[0].PartialResourceList.PartialDescriptors[1].u.Memory.Start.QuadPart=0x1c8800000ULL;
    assert(GlueSelectGateResource(&raw,&translated,GLUE_BAR_BASE,&gate)==0 && gate.QuadPart==0x1c8910450ULL);
    setup(); raw.List[0].PartialResourceList.PartialDescriptors[1].u.Memory.Length=0x1000;
    assert(GlueSelectGateResource(&raw,&translated,GLUE_BAR_BASE,&gate)==1 && gate.QuadPart==0);
    setup(); translated.List[0].PartialResourceList.PartialDescriptors[1].u.Memory.Length=0x1000;
    assert(GlueSelectGateResource(&raw,&translated,GLUE_BAR_BASE,&gate)==1);
    setup(); translated.List[0].PartialResourceList.PartialDescriptors[1].Type=1;
    assert(GlueSelectGateResource(&raw,&translated,GLUE_BAR_BASE,&gate)==1);
    setup(); raw.List[0].PartialResourceList.PartialDescriptors[2]=raw.List[0].PartialResourceList.PartialDescriptors[1];
    assert(GlueSelectGateResource(&raw,&translated,GLUE_BAR_BASE,&gate)==1 && gate.QuadPart==0);
    setup(); translated.List[0].PartialResourceList.Count=2;
    assert(GlueSelectGateResource(&raw,&translated,GLUE_BAR_BASE,&gate)==1);
    setup(); translated.List[0].PartialResourceList.PartialDescriptors[1].u.Memory.Start.QuadPart=0;
    assert(GlueSelectGateResource(&raw,&translated,GLUE_BAR_BASE,&gate)==1);
    setup(); translated.List[0].PartialResourceList.PartialDescriptors[1].u.Memory.Start.QuadPart=0x7ffffffffffff000ULL;
    assert(GlueSelectGateResource(&raw,&translated,GLUE_BAR_BASE,&gate)==1);
    setup(); translated.List[0].PartialResourceList.PartialDescriptors[1].u.Memory.Start.QuadPart=0xc8800001ULL;
    assert(GlueSelectGateResource(&raw,&translated,GLUE_BAR_BASE,&gate)==1);
    setup(); assert(GlueSelectGateResource(NULL,&translated,GLUE_BAR_BASE,&gate)==1);
    setup(); assert(GlueSelectGateResource(&raw,&translated,0xc9000000ULL,&gate)==1);
    puts("MTS glue BAR/resource tests: 19 passed");
}
'''
with tempfile.TemporaryDirectory(prefix='mts-glue-test-') as d:
    p = Path(d) / 'test.c'
    exe = Path(d) / 'test'
    p.write_text(prefix + constants + validation + cases)
    subprocess.run([os.environ.get('CC','gcc'),'-std=c11','-Wall','-Wextra','-Werror',
                    '-fsanitize=undefined','-fno-sanitize-recover=all',str(p),'-o',str(exe)],check=True)
    subprocess.run([str(exe)],check=True)

# Compile the real gate snapshot and revocation routines with a lock/MMIO mock.
revoke = source[source.index('static void GlueRevokeGate'):source.index('static void GlueDisableInterface')]
snapshot = source[source.index('static NTSTATUS GlueLiveSnapshot'):source.index('static NTSTATUS GlueComplete')]
header = (Path(__file__).resolve().parents[1] / 'mts_glue_interface.h').read_text()
snapshot_type = header[header.index('typedef struct _MTS_GLUE_SNAPSHOT'):header.index('#endif')]
gate_prefix = r'''#include <stdint.h>
#include <string.h>
#include <assert.h>
#include <stdio.h>
typedef uint32_t ULONG;
typedef int NTSTATUS;
typedef int BOOLEAN;
typedef int KIRQL;
typedef void *PVOID;
#define TRUE 1
#define FALSE 0
#define STATUS_SUCCESS 0
#define STATUS_DEVICE_NOT_READY 1
#define STATUS_DEVICE_DATA_ERROR 2
#define GLUE_ID 0x90db104dUL
#define MTS_GLUE_SNAPSHOT_VERSION 1U
#define RtlZeroMemory(p,n) memset(p,0,n)
typedef struct {
    int GateLock;
    volatile ULONG *Gate;
    ULONG Generation;
    BOOLEAN GateAvailable;
} GLUE_EXTENSION;
static int locked, reads, unmaps;
static void KeAcquireSpinLock(int *l, KIRQL *irql) {
    assert(!locked && !*l); locked=1; *l=1; *irql=0;
}
static void KeReleaseSpinLock(int *l, KIRQL irql) {
    assert(locked && *l && !irql); locked=0; *l=0;
}
static ULONG READ_REGISTER_ULONG(volatile ULONG *gate) {
    assert(locked); ++reads; return *gate;
}
static void MmUnmapIoSpace(PVOID gate, size_t size) {
    assert(!locked && gate && size==sizeof(ULONG)); ++unmaps;
}
'''
gate_cases = r'''int main(void) {
    ULONG gate = 0;
    GLUE_EXTENSION e = {0};
    MTS_GLUE_SNAPSHOT s;
    memset(&s,255,sizeof s);
    assert(GlueLiveSnapshot(&e,&s)==STATUS_DEVICE_NOT_READY && !s.Flags && !reads);
    e.Gate=&gate; e.GateAvailable=TRUE; e.Generation=3;
    assert(GlueLiveSnapshot(&e,&s)==STATUS_SUCCESS && s.GateValue==0 &&
        s.VendorDevice==GLUE_ID && s.Generation==3 && s.Version==1 && s.Flags==1 && reads==1);
    gate=7;
    assert(GlueLiveSnapshot(&e,&s)==STATUS_SUCCESS && s.GateValue==7 && reads==2);
    gate=0xffffffffU;
    assert(GlueLiveSnapshot(&e,&s)==STATUS_DEVICE_DATA_ERROR && !s.Flags && reads==3);
    GlueRevokeGate(&e,FALSE);
    assert(!e.GateAvailable && e.Gate && !unmaps);
    assert(GlueLiveSnapshot(&e,&s)==STATUS_DEVICE_NOT_READY && reads==3);
    GlueRevokeGate(&e,TRUE);
    assert(!e.Gate && unmaps==1);
    GlueRevokeGate(&e,TRUE);
    assert(unmaps==1 && GlueLiveSnapshot(&e,&s)==STATUS_DEVICE_NOT_READY && reads==3);
    puts("MTS glue live snapshot/revocation tests passed");
}
'''
with tempfile.TemporaryDirectory(prefix='mts-glue-gate-test-') as d:
    p = Path(d) / 'test.c'
    exe = Path(d) / 'test'
    p.write_text(gate_prefix + snapshot_type + revoke + snapshot + gate_cases)
    subprocess.run([os.environ.get('CC','gcc'),'-std=c11','-Wall','-Wextra','-Werror',
                    '-fsanitize=undefined','-fno-sanitize-recover=all',str(p),'-o',str(exe)],check=True)
    subprocess.run([str(exe)],check=True)
