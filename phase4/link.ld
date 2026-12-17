OUTPUT_FORMAT("elf64-x86-64")
ENTRY(startup_64)

SECTIONS
{
	. = 0;
	.text : {
		KEEP(*(.text.head))
		*(.text .text.*)
	}
	.rodata : { *(.rodata .rodata.*) }
	.data : { *(.data .data.*) }
	/* R_X86_64_RELATIVE entries for pointers in data (function tables of the
	 * ATOM interpreter, ...): applied by kmain's self_relocate() */
	. = ALIGN(8);
	.rela.dyn : {
		__rela_start = .;
		*(.rela.dyn .rela.*)
		__rela_end = .;
	}
	. = ALIGN(16);
	_image_end = .;
	.bss (NOLOAD) : {
		*(.bss .bss.*) *(COMMON)
		. = ALIGN(4096);
		_bss_end = .;   /* section-relative so -fPIE code sees the runtime address */
	}
	/DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) *(.dynamic) *(.dynsym) *(.dynstr) *(.hash) *(.gnu.hash) }
}
