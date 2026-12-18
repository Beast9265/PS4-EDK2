/*
 * Entry point of the protected-mode part of the bzImage.
 * The PS4 kexec loader jumps to offset 0x200 in 64-bit long mode with
 * %rsi = struct boot_params *, like Linux's startup_64.
 */
	.section .text.head, "ax"
	.code32
	.globl start32
start32:
	/* 32-bit entry is never used on PS4; just halt. */
1:	cli
	hlt
	jmp 1b

	.org 0x200
	.code64
	.globl startup_64
startup_64:
	cli
	cld
	/* warm re-entry breadcrumb 'L' (identity-mapped UART only then) */
	movabs	$0x5453524D52415734, %rax
	cmp	%rax, %rdi
	jne	1f
	movq	phase4_uart_base(%rip), %rax
	test	%rax, %rax
	jz	1f
	movl	$0x4C, (%rax)
1:
	lea	stack_top(%rip), %rsp
	mov	%rsi, %r12		/* boot_params */
	mov	%rdi, %r13		/* warm re-entry magic (garbage on first boot) */
	mov	%rdx, %r14		/* warm re-entry action */
	/* Own GDT: the kexec stub's GDT lives in memory we don't control
	 * (same approach as PSWloader's bootstrap.S). 0x08 code64, 0x10 data. */
	lea	gdt_ptr(%rip), %rax
	lea	gdt(%rip), %rcx
	mov	%rcx, 2(%rax)
	lgdt	(%rax)
	pushq	$0x08
	lea	1f(%rip), %rax
	pushq	%rax
	lretq
1:	mov	$0x10, %eax
	mov	%eax, %ds
	mov	%eax, %es
	mov	%eax, %ss
	xor	%eax, %eax
	mov	%eax, %fs
	mov	%eax, %gs
	/* CR4: drop SMEP/SMAP/PGE, keep PAE, enable OSFXSR|OSXMMEXCPT */
	mov	%cr4, %rax
	and	$~((1 << 20) | (1 << 21) | (1 << 7)), %rax
	or	$0x620, %rax
	mov	%rax, %cr4
	/* CR0: clear EM|TS, set MP|NE (kexec leaves TS=1 -> #NM on SSE) */
	mov	%cr0, %rax
	and	$~((1 << 2) | (1 << 3)), %rax
	or	$0x22, %rax
	mov	%rax, %cr0
	/* EFER: clear SVME (bit 12) and bit 16, as PSWloader's bootstrap */
	mov	$0xc0000080, %ecx
	rdmsr
	btr	$16, %eax
	btr	$12, %eax
	wrmsr
	fninit
	mov	%r12, %rdi		/* arg0 = boot_params */
	mov	%r13, %rsi		/* arg1 = magic */
	mov	%r14, %rdx		/* arg2 = action */
	call	kmain
2:	cli
	hlt
	jmp	2b

/*
 * Exception stubs: push (fake) error code + vector, then call exc_report(frame).
 * Vectors with a CPU-pushed error code: 8, 10-14, 17, 21, 29, 30.
 */
	.macro EXC n
	.globl exc_stub_\n
exc_stub_\n:
	.if (\n == 8) || ((\n >= 10) && (\n <= 14)) || (\n == 17) || (\n == 21) || (\n == 29) || (\n == 30)
	.else
	pushq	$0
	.endif
	pushq	$\n
	jmp	exc_common
	.endm

	.text
	.irp n, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
	EXC \n
	.endr

exc_common:
	/* stack: vector, errcode, rip, cs, rflags, rsp, ss */
	mov	%rsp, %rdi
	and	$-16, %rsp
	call	exc_report
3:	cli
	hlt
	jmp	3b

	/* external interrupt (vector >= 32): acknowledge at the LAPIC and return.
	 * Used to drain interrupts left pending (IRR) by the previous OS. */
	.globl irq_drain_stub
irq_drain_stub:
	push	%rax
	movq	phase4_uart_base(%rip), %rax	/* breadcrumb: '+' straight to UART THR */
	test	%rax, %rax
	jz	2f
	movl	$0x2b, (%rax)
2:
	movl	$0xfee000b0, %eax
	movl	$0, (%rax)
	lock incl drained_irqs(%rip)
	/* storm guard: after 256 hits return with IF=0 so the drain loop
	 * always finishes (frame: rax, rip, cs, rflags, ...) */
	cmpl	$256, drained_irqs(%rip)
	jb	1f
	andq	$~0x200, 24(%rsp)
1:	pop	%rax
	iretq

	.globl drained_irqs
	.section .data
	.balign 4
drained_irqs:
	.long 0
	.text

	/* table of stub addresses, filled at runtime (no absolute relocs) */
	.globl exc_stub_table_fill
exc_stub_table_fill:
	/* rdi = uint64_t out[32] */
	.irp n, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
	lea	exc_stub_\n(%rip), %rax
	mov	%rax, (\n*8)(%rdi)
	.endr
	ret

	.section .data
	.balign 16
gdt:
	.quad 0
	.quad 0x00af9a000000ffff	/* 0x08: 64-bit code */
	.quad 0x00cf92000000ffff	/* 0x10: data */
gdt_end:
	.balign 8
gdt_ptr:
	.word gdt_end - gdt - 1
	.quad 0				/* filled at runtime (no abs relocs) */

	.section .bss
	.balign 16
stack_bottom:
	.skip 0x40000
	.globl stack_top
stack_top:
