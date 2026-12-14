; startup.s: stack, Tom and Jerry stopped, main() called, its result kept, then wait.
	.68000
	.text
	.globl	_start
	.extern	main
_start:
	move.w	#$2700,sr
	lea	$200000,sp
	move.l	#0,$F02114		; G_CTRL: stop Tom
	move.l	#0,$F1A114		; D_CTRL: stop Jerry
	suba.l	a0,a0
	jsr	main
	move.l	d0,result+4
	move.l	#$4A434F4B,result	; 'JCOK'
idle:	stop	#$2000
	bra.s	idle

	.data
	.even
	.globl	result
result:	.dc.l	0, 0, 0, 0
