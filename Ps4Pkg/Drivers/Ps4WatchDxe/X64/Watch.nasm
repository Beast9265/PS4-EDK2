;------------------------------------------------------------------------------
; PS4 AP watcher: an AP started by INIT-SIPI after ExitBootServices runs this
; from a reserved page below 1 MiB, goes to long mode with our own page tables
; and keeps printing a list of MMIO registers plus a VRAM checksum to the
; Belize UART while the OS runs on the BSP.
; Patch slots are filled in by Ps4WatchDxe before the SIPI.
;------------------------------------------------------------------------------
    DEFAULT REL
    SECTION .text

global ASM_PFX(WatchStart)
global ASM_PFX(WatchEnd)
global ASM_PFX(WatchGdtrBase)
global ASM_PFX(WatchPm32Off)
global ASM_PFX(WatchBaseImm)
global ASM_PFX(WatchLm64Off)
global ASM_PFX(WatchCr3)
global ASM_PFX(WatchStack)
global ASM_PFX(WatchCfg)
global ASM_PFX(WatchRanges)
global ASM_PFX(WatchKern)
global ASM_PFX(WatchNmi)
global ASM_PFX(WatchBm)
global ASM_PFX(WatchBspId)
global ASM_PFX(WatchPm32Entry)
global ASM_PFX(WatchLm64Entry)

%define UART      0xD0340000
%define CFG_MAX   48

ASM_PFX(WatchStart):
BITS 16
    cli
    mov     ax, cs
    mov     ds, ax
    o32 lgdt [WatchGdtr - ASM_PFX(WatchStart)]
    mov     eax, cr0
    or      eax, 1
    mov     cr0, eax
    db      0x66, 0xEA                     ; jmp dword 0x08:pm32
ASM_PFX(WatchPm32Off):
    dd      0
    dw      0x08

BITS 32
ASM_PFX(WatchPm32Entry):
    mov     ax, 0x10
    mov     ds, ax
    mov     es, ax
    mov     ss, ax
    db      0xBB                           ; mov ebx, imm32 (page base)
ASM_PFX(WatchBaseImm):
    dd      0
    mov     eax, cr4
    or      eax, 0x20                      ; PAE
    mov     cr4, eax
    mov     eax, [ebx + (ASM_PFX(WatchCr3) - ASM_PFX(WatchStart))]
    mov     cr3, eax
    mov     ecx, 0xC0000080
    rdmsr
    or      eax, 0x100                     ; LME
    wrmsr
    mov     eax, cr0
    or      eax, 0x80000000                ; PG
    mov     cr0, eax
    db      0xEA                           ; jmp 0x18:lm64
ASM_PFX(WatchLm64Off):
    dd      0
    dw      0x18

BITS 64
ASM_PFX(WatchLm64Entry):
    mov     ax, 0x10
    mov     ds, ax
    mov     es, ax
    mov     ss, ax
    mov     rsp, [ASM_PFX(WatchStack)]
    xor     r15, r15                       ; iteration counter
    ; optional: wait WatchNmi TSC ticks, then NMI the BSP every iteration
    mov     r8, [ASM_PFX(WatchNmi)]
    test    r8, r8
    jz      .loop
    rdtsc
    shl     rdx, 32
    or      rax, rdx
    mov     r9, rax
.nw:
    pause
    mov     r8, [ASM_PFX(WatchNmi)]
    test    r8, r8
    jz      .loop                          ; cancelled (ExitBootServices)
    rdtsc
    shl     rdx, 32
    or      rax, rdx
    sub     rax, r9
    cmp     rax, r8
    jb      .nw
    mov     qword [ASM_PFX(WatchNmi)], 1   ; 1 = NMI sampling active
.loop:
    lea     rsi, [MsgHdr]
    call    Puts
    mov     rax, r15
    mov     ecx, 4
    call    PutHex
    ; registers: Cfg = { u32 count; u32 pad; u64 addr[count]; u64 sumBase; u64 sumLen }
    lea     r12, [ASM_PFX(WatchCfg)]
    mov     r13d, [r12]
    lea     r14, [r12 + 8]
.reg:
    test    r13d, r13d
    jz      .sum
    mov     al, ' '
    call    Putc
    mov     rbx, [r14]
    mov     eax, [rbx]
    mov     ecx, 8
    call    PutHex
    add     r14, 8
    dec     r13d
    jmp     .reg
.sum:
    lea     rsi, [MsgSum]
    call    Puts
    mov     rbx, [r14]                     ; sum base
    mov     rcx, [r14 + 8]                 ; sum length (bytes)
    shr     rcx, 2
    xor     edx, edx
.s1:
    test    rcx, rcx
    jz      .s2
    add     edx, [rbx]
    rol     edx, 1
    add     rbx, 4
    dec     rcx
    jmp     .s1
.s2:
    mov     eax, edx
    mov     ecx, 8
    call    PutHex
    ; diff ranges: WatchRanges = { u32 nranges; u32 pad; { u64 base; u64 count; u64 snap }[] }
    lea     r12, [ASM_PFX(WatchRanges)]
    mov     r13d, [r12]
    lea     r14, [r12 + 8]
.rg:
    test    r13d, r13d
    jz      .rgdone
    mov     rbx, [r14]          ; base
    mov     rcx, [r14 + 8]      ; dword count
    mov     rdi, [r14 + 16]     ; snapshot
.rd:
    test    rcx, rcx
    jz      .rnext
    mov     eax, [rbx]
    cmp     r15, 0
    je      .rstore             ; first pass: only record
    cmp     eax, [rdi]
    je      .rstore
    ; print " @addr:old>new"
    push    rax
    push    rcx
    mov     r8d, eax
    mov     al, ' '
    call    Putc
    mov     al, '@'
    call    Putc
    mov     rax, rbx
    mov     ecx, 10
    call    PutHex
    mov     al, ':'
    call    Putc
    mov     eax, [rdi]
    mov     ecx, 8
    call    PutHex
    mov     al, '>'
    call    Putc
    mov     eax, r8d
    mov     ecx, 8
    call    PutHex
    pop     rcx
    pop     rax
.rstore:
    mov     [rdi], eax
    add     rbx, 4
    add     rdi, 4
    dec     rcx
    jmp     .rd
.rnext:
    add     r14, 24
    dec     r13d
    jmp     .rg
.rgdone:
    ; kernel probe: WatchKern = { u32 timestamp; u32 noff; u64 base; u32 off[8] }
    lea     r12, [ASM_PFX(WatchKern)]
    mov     r13d, [r12]
    test    r13d, r13d
    jz      .kdone
    mov     rbx, [r12 + 8]
    test    rbx, rbx
    jnz     .kfound
    mov     rbx, 0x100000
.ks:
    cmp     word [rbx], 0x5A4D
    jne     .kn
    mov     eax, [rbx + 0x3C]
    cmp     eax, 0x800
    jae     .kn
    cmp     dword [rbx + rax], 0x4550
    jne     .kn
    cmp     [rbx + rax + 8], r13d
    je      .kgot
.kn:
    add     rbx, 0x1000
    mov     rax, 0x80000000
    cmp     rbx, rax
    jne     .kn2
    mov     rbx, 0x180000000                ; skip MMIO + VRAM carve-out
.kn2:
    mov     rax, 0x280000000
    cmp     rbx, rax
    jb      .ks
    lea     rsi, [MsgKno]
    call    Puts
    jmp     .kdone
.kgot:
    mov     [r12 + 8], rbx
.kfound:
    lea     rsi, [MsgKrn]
    call    Puts
    mov     rax, rbx
    mov     ecx, 9
    call    PutHex
    mov     r13d, [r12 + 4]
    lea     r14, [r12 + 16]
.ko:
    test    r13d, r13d
    jz      .kdone
    mov     al, ' '
    call    Putc
    mov     eax, [r14]
    mov     rax, [rbx + rax]
    mov     ecx, 16
    call    PutHex
    add     r14, 4
    dec     r13d
    jmp     .ko
.kdone:
    cmp     qword [ASM_PFX(WatchNmi)], 1
    jne     .bmdone
    mov     ecx, 0x1B
    rdmsr
    test    eax, 0x400
    jz      .xapic
    mov     edx, [ASM_PFX(WatchBspId)]
    mov     eax, 0x00004400
    mov     ecx, 0x830
    wrmsr                                  ; x2APIC NMI -> BSP
    jmp     .nsent
.xapic:
    mov     rdi, 0xFEE00000
    mov     eax, [ASM_PFX(WatchBspId)]
    shl     eax, 24
    mov     [rdi + 0x310], eax
    mov     dword [rdi + 0x300], 0x00004400   ; NMI -> BSP
.nsent:
    mov     ecx, 20000000
.nd:
    pause
    dec     ecx
    jnz     .nd
    lea     rsi, [MsgBm]
    call    Puts
    mov     rbx, [ASM_PFX(WatchBm)]          ; UINT64 sample[12] in Ps4WatchDxe
    mov     r13d, 12
.bp:
    mov     rax, [rbx]
    mov     ecx, 16
    call    PutHex
    mov     al, ' '
    call    Putc
    add     rbx, 8
    dec     r13d
    jnz     .bp
.bmdone:
    inc     r15
    ; ~2^32 TSC ticks (~2.7 s)
    rdtsc
    shl     rdx, 32
    or      rax, rdx
    mov     r8, rax
.w:
    pause
    rdtsc
    shl     rdx, 32
    or      rax, rdx
    sub     rax, r8
    shr     rax, 31
    jz      .w
    jmp     .loop

; PatchStub rdi = stub, eax = absolute slot (< 2 GiB)
;   48 8B 04 24  mov rax,[rsp] ; 48 89 04 25 imm32  mov [imm32],rax ; EB FE
PatchStub:
    mov     dword [rdi], 0x24048B48
    mov     dword [rdi + 4], 0x25048948
    mov     [rdi + 8], eax
    mov     word [rdi + 12], 0xFEEB
    ret

; Putc al
Putc:
    push    rdx
    push    rdi
    mov     rdi, UART
.p:
    mov     edx, [rdi + 0x14]              ; LSR (32-bit register stride)
    test    edx, 0x20
    jz      .p
    movzx   edx, al
    mov     [rdi], edx
    pop     rdi
    pop     rdx
    ret

; Puts rsi (NUL terminated)
Puts:
    lodsb
    test    al, al
    jz      .d
    call    Putc
    jmp     Puts
.d: ret

; PutHex rax, ecx = digits
PutHex:
    push    rbx
    mov     rbx, rax
    lea     edx, [rcx * 4]
.h:
    sub     edx, 4
    mov     rax, rbx
    push    rcx
    mov     ecx, edx
    shr     rax, cl
    pop     rcx
    and     eax, 0xF
    cmp     al, 10
    jb      .n
    add     al, 'a' - 10
    jmp     .o
.n: add     al, '0'
.o: call    Putc
    test    edx, edx
    jnz     .h
    pop     rbx
    ret

MsgHdr: db 13, 10, 'PS4W ', 0
MsgSum: db ' S', 0
MsgKrn: db ' K', 0
MsgBm:  db ' BM ', 0
MsgBmOk: db 13, 10, 'PS4W bootmgr stubs patched', 0
MsgBmNo: db 13, 10, 'PS4W bootmgr not found', 0
MsgNmi: db 13, 10, 'PS4W NMI -> BSP', 0
MsgKno: db ' Knone', 0

    ALIGN 8
WatchGdt:
    dq      0
    dq      0x00CF9A000000FFFF             ; 0x08 code32
    dq      0x00CF92000000FFFF             ; 0x10 data
    dq      0x00AF9A000000FFFF             ; 0x18 code64
WatchGdtr:
    dw      WatchGdtr - WatchGdt - 1
ASM_PFX(WatchGdtrBase):
    dd      0
    ALIGN 8
ASM_PFX(WatchCr3):
    dq      0
ASM_PFX(WatchStack):
    dq      0
ASM_PFX(WatchCfg):
    times   (8 + 8 * CFG_MAX + 16) db 0
ASM_PFX(WatchRanges):
    times   (8 + 24 * 16) db 0
    ALIGN 8
ASM_PFX(WatchNmi):
    dq      0
ASM_PFX(WatchBm):
    dq      0
ASM_PFX(WatchBspId):
    dq      0
ASM_PFX(WatchKern):
    times   (16 + 4 * 8) db 0
ASM_PFX(WatchEnd):
