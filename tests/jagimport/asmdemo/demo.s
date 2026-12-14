; demo.s: the 68000 sums a table many times (the hot loop for the profile); two GPU blocks that are only assembled,
; never started: one with a hardware bug 13 pattern, one larger than Tom's 4 KB.
	.include "hw.inc"
	.68000
	.text
start:
	move.w	#$2700,sr
	lea	$200000,sp
	move.l	#0,G_CTRL
	move.l	#0,D_CTRL
	clr.l	a3			; rmac writes suba.l a3,a3 (there is no clr on an address register)
	moveq	#0,d7
	move.w	#199,d6
.outer:	bsr	sum_table
	add.l	d0,d7
	dbra	d6,.outer
	move.l	d7,result+4
	move.l	#$4A434F4B,result
idle:	stop	#$2000
	bra.s	idle

sum_table:
	lea	table,a0
	moveq	#0,d0
	move.w	#255,d1
.sum:	add.w	(a0)+,d0
	rol.l	#1,d0
	dbra	d1,.sum
	rts

	.long
gpu_small:
	.gpu
	.org	G_RAM
	add	r1,r2
	moveq	#3,r2			; writes r2 right after the add: hardware bug 13
	jr	t,*
	nop
	.68000

	.long
gpu_big:
	.gpu
	.org	G_RAM
	movei	#G_RAM,r0
	.dcb.l	1050,0			; 4200 bytes: does not fit into 4 KB
	.68000

	.data
	.even
table:
	.dcb.w	256,$1234
result:	.dc.l	0, 0, 0, 0
