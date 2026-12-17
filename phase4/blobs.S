/* Pre-relocated Universal Payload pieces produced by prep_upl.py */
	.section .rodata.blobs, "a"
	.balign 4096
	.globl upl_bin_start, upl_bin_end
upl_bin_start:
	.incbin "build/upl.bin"
upl_bin_end:

	.balign 4096
	.globl uefi_fv_start, uefi_fv_end
uefi_fv_start:
	.incbin "build/uefi_fv.bin"
uefi_fv_end:

	.balign 4096
	.globl bds_fv_start, bds_fv_end
bds_fv_start:
	.incbin "build/bds_fv.bin"
bds_fv_end:
