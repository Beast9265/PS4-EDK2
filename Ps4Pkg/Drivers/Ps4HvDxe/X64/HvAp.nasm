;------------------------------------------------------------------------------
; Ps4HvDxe AP trampoline (copied below 1 MiB): real mode -> long mode on the
; host's identity page tables, then jump to HvApMain (rbx = AP table).
;------------------------------------------------------------------------------
    DEFAULT REL
    SECTION .text

global ASM_PFX(HvApStart)
global ASM_PFX(HvApEnd)
global ASM_PFX(HvApGdtrBase)
global ASM_PFX(HvApPm32Off)
global ASM_PFX(HvApBaseImm)
global ASM_PFX(HvApLm64Off)
global ASM_PFX(HvApLm64Entry)
global ASM_PFX(HvApPm32Entry)
global ASM_PFX(HvApCr3)
global ASM_PFX(HvApTarget)
global ASM_PFX(HvApTable)

ASM_PFX(HvApStart):
BITS 16
    cli
    mov     ax, cs
    mov     ds, ax
    o32 lgdt [ApGdtr - ASM_PFX(HvApStart)]
    mov     eax, cr0
    or      eax, 1
    mov     cr0, eax
    db      0x66, 0xEA
ASM_PFX(HvApPm32Off):
    dd      0
    dw      0x08

BITS 32
ASM_PFX(HvApPm32Entry):
    mov     ax, 0x10
    mov     ds, ax
    mov     es, ax
    mov     ss, ax
    db      0xBB
ASM_PFX(HvApBaseImm):
    dd      0
    mov     eax, cr4
    or      eax, 0x620                      ; PAE, OSFXSR, OSXMMEXCPT
    mov     cr4, eax
    mov     eax, [ebx + (ASM_PFX(HvApCr3) - ASM_PFX(HvApStart))]
    mov     cr3, eax
    mov     ecx, 0xC0000080
    rdmsr
    or      eax, 0x100                      ; LME
    wrmsr
    mov     eax, cr0
    and     eax, ~0x6000000C                ; CD NW EM TS off
    or      eax, 0x80000022                 ; PG MP NE
    mov     cr0, eax
    db      0xEA
ASM_PFX(HvApLm64Off):
    dd      0
    dw      0x18

BITS 64
ASM_PFX(HvApLm64Entry):
    mov     ax, 0x10
    mov     ds, ax
    mov     es, ax
    mov     ss, ax
    mov     rbx, [rel ASM_PFX(HvApTable)]
    mov     rax, [rel ASM_PFX(HvApTarget)]
    jmp     rax

    ALIGN 8
ApGdt:
    dq      0
    dq      0x00CF9A000000FFFF              ; 0x08 code32
    dq      0x00CF92000000FFFF              ; 0x10 data
    dq      0x00AF9A000000FFFF              ; 0x18 code64
ApGdtr:
    dw      ApGdtr - ApGdt - 1
ASM_PFX(HvApGdtrBase):
    dd      0
    ALIGN 8
ASM_PFX(HvApCr3):
    dq      0
ASM_PFX(HvApTarget):
    dq      0
ASM_PFX(HvApTable):
    dq      0
ASM_PFX(HvApEnd):
