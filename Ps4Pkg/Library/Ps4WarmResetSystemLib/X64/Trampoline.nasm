;------------------------------------------------------------------------------
; PS4 warm-reset trampoline. Copied into an EfiRuntimeServicesCode page and
; called (MS x64 ABI) as:
;   Trampoline (Cr3 = RCX, Entry = RDX, BootParams = R8, Action = R9)
; Cr3 maps this page at its current virtual address and identity-maps the
; low 16 GiB. Uses no stack after the CR3 switch.
;
; SPDX-License-Identifier: BSD-2-Clause-Patent
;------------------------------------------------------------------------------

    DEFAULT REL
    SECTION .text

global ASM_PFX(Ps4WarmTrampoline)
global ASM_PFX(Ps4WarmTrampolineEnd)

ASM_PFX(Ps4WarmTrampoline):
    cli
    mov     r10, rdx                    ; loader entry (physical)
    mov     cr3, rcx                    ; our page tables
    mov     eax, 0x54585350             ; 'PSXT': a running PS4 hypervisor leaves SVM here
    cpuid                               ; (plain CPUID otherwise; keeps r8-r10)
    ; the OS leaves its interrupt state in the local APIC (Windows: TPR 0x20,
    ; maybe in-service vectors): firmware timer ticks would never arrive
    xor     eax, eax
    mov     cr8, rax                    ; TPR = 0
    mov     eax, 0xFEE000B0             ; EOI register
    mov     ecx, 64
.eoi:
    mov     dword [rax], 0
    dec     ecx
    jnz     .eoi
    mov     eax, 0xD0340000             ; debug breadcrumb 'T' -> UART THR
    mov     dword [rax], 0x54
    mov     rdx, r9                     ; conversion status digit ('0'+bits 8..15)
    shr     rdx, 8
    and     edx, 7
    add     edx, 0x30
    mov     ecx, 0x100000
.w1:
    dec     ecx
    jnz     .w1
    mov     dword [rax], edx
    ; put every other CPU into wait-for-SIPI (INIT IPI, all excluding self)
    mov     eax, 0xFEE00300             ; LAPIC ICR low (identity mapped, UC)
    mov     dword [rax], 0x000C4500
    mov     ecx, 0x1000000
.wait:
    pause
    dec     ecx
    jnz     .wait
    mov     eax, 0xD0340000             ; breadcrumb 'I' (APs sent INIT)
    mov     dword [rax], 0x49
    mov     rsi, r8                     ; boot_params
    mov     rdx, r9                     ; action
    mov     rdi, 0x5453524D52415734     ; PS4_WARM_MAGIC
    jmp     r10
ASM_PFX(Ps4WarmTrampolineEnd):
