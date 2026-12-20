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
