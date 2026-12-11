; copystub.s - copy stub at $802000: disable interrupts, stop the GPU and DSP,
; turn off Tom interrupts and VI, copy the program image from the cartridge (IMGSRC) to RUNADDR (IMGLONGS longwords), jump.
; With AUTOBASE only "jmp AUTOBASE" (auto variant: the start code there tests the ROM timing).
; Build: jagasm -fr -4 -dIMGSRC=.. -dRUNADDR=.. -dIMGLONGS=.. [-dAUTOBASE=..] -o stub.bin copystub.s
	.68000
	.org	$802000
	.if	^^defined AUTOBASE
	jmp	AUTOBASE
	.else
	move	#$2700,sr
	move.l	#0,$F02114		; G_CTRL: stop the GPU (no clr.l on $Fxxxxx: the 68000 reads first)
	move.l	#0,$F1A114		; D_CTRL: stop the DSP
	move.w	#$1F00,$F000E0		; INT1: all Tom interrupts off and acknowledged
	move.w	#$FFFF,$F0004E		; VI: no video interrupt
	movea.l	#IMGSRC,a0
	movea.l	#RUNADDR,a1
	move.l	#IMGLONGS,d0
.loop:	move.l	(a0)+,(a1)+
	subq.l	#1,d0
	bne.s	.loop
	jmp	RUNADDR
	.endif
