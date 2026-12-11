; crt0.s - start code for C programs built with jagc (tools/cbuild.py links it first, loaded and started at $4000).
; Written from scratch for this project. License: MIT No Attribution (see LICENSE-games.md).
;
; 1. interrupts off, stack at the top of the 2 MB DRAM, Tom and Jerry stopped
; 2. the .bss of all objects cleared (from c_bss_start here to c_bss_end in crt_end.s, which is linked last)
; 3. main() called; afterwards the result block c_result holds 'JCOK', main's return value and a run counter,
;    the same layout as the result block of jc programs, so jcbuild.py and cbuild.py read it the same way
; 4. the 68000 then waits in STOP with interrupts on: a screen set up by jc_init (a jc source with `screen`)
;    stays visible, its vertical blank interrupt keeps running; without one no interrupt is enabled
;
; The header after the first branch ('JCRT' and the address of the result block) lets tools find the result block
; without a symbol table.

	.68000
	.text

	.globl	c_start
	.extern	main
	.extern	c_bss_end
c_start:
	bra.w	c_boot
	.dc.b	'JCRT'
	.dc.l	c_result
c_boot:
	move.w	#$2700,sr
	lea	$200000,sp		; top of the 2 MB DRAM; the stack grows down
	moveq	#7,d0		; jc_gpu_call always copies eight arguments from the stack: zeros above main
.c_zero:
	clr.l	-(sp)
	dbra	d0,.c_zero
	move.l	#0,$F02114		; G_CTRL: stop Tom (no clr.l on $Fxxxxx: the 68000 reads first)
	move.l	#0,$F1A114		; D_CTRL: stop Jerry
	lea	c_bss_start,a0
	lea	c_bss_end,a1
	moveq	#0,d0
.clr:	cmp.l	a1,a0
	bcc.s	.clr_end
	move.w	d0,(a0)+		; .bss is word aligned (jagc aligns to 2 bytes)
	bra.s	.clr
.clr_end:
	jsr	main
	move.l	d0,c_result+4		; return value of main
	addq.l	#1,c_result+12
	move.l	#$4A434F4B,c_result	; 'JCOK' last: the block is complete
c_idle:
	stop	#$2000
	bra.s	c_idle

	.data
	.even
	.globl	c_result
c_result:
	.dc.l	0, 0, 0, 0		; 'JCOK', main's return value, 0 (Jerry in jc programs), runs

	.bss
	.even
	.globl	c_bss_start
c_bss_start:
