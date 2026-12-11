; 68000 main program for examples/call.jc: calls the jc functions through jc_gpu_call / jc_dsp_start (cdecl, like
; gcc) and writes the results to $1FF000: 'JCOK', weigh, sum, divide.
	.extern	jc_init
	.extern	jc_gpu_call
	.extern	jc_dsp_start
	.extern	jc_dsp_wait
	.extern	weigh
	.extern	sum
	.extern	divide
	.extern	values

	.68000
	.text
start68::
	move.w	#$2700,sr
	lea	$1FE000,sp
	jsr	jc_init
	move.l	#7,-(sp)		; Jerry computes alongside: divide(1000000, 7)
	move.l	#1000000,-(sp)
	move.l	#divide,-(sp)
	jsr	jc_dsp_start
	lea	12(sp),sp
	moveq	#8,d1			; weigh(1, 2, ..., 8)
.a:	move.l	d1,-(sp)
	subq.l	#1,d1
	bne.s	.a
	move.l	#weigh,-(sp)
	jsr	jc_gpu_call
	lea	36(sp),sp
	move.l	d0,$1FF004
	move.l	#8,-(sp)		; sum(values, 8)
	move.l	#values,-(sp)
	move.l	#sum,-(sp)
	jsr	jc_gpu_call
	lea	12(sp),sp
	move.l	d0,$1FF008
	jsr	jc_dsp_wait
	move.l	d0,$1FF00C
	move.l	#$4A434F4B,$1FF000
.idle:	bra.s	.idle
