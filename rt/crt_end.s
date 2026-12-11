; crt_end.s - end marker of the .bss for crt0.s; tools/cbuild.py links it after every other object.

	.68000
	.bss
	.even
	.globl	c_bss_end
c_bss_end:
