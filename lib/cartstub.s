; cartstub.s - start of a cartridge built by tools/cofcart.py: the program image (text and data, linked for RAM)
; lies in the cartridge at IMGSRC; the stub copies it to RUNADDR, clears .bss and jumps to the entry.
; Build: jagasm -fr -4 -dIMGSRC=.. -dRUNADDR=.. -dIMGLONGS=.. -dBSSADDR=.. -dBSSLONGS=.. -dENTRY=.. -o stub.bin
; License: MIT No Attribution (see LICENSE-games.md).
	.68000
	.org	$802000
	move	#$2700,sr
	lea	$200000,sp
	move.l	#0,$F02114		; G_CTRL: Tom's RISC stopped (no clr.l on $Fxxxxx: the 68000 reads first)
	move.l	#0,$F1A114		; D_CTRL: Jerry's RISC stopped
	move.w	#$1F00,$F000E0		; INT1: Tom's interrupts off and acknowledged
	movea.l	#IMGSRC,a0
	movea.l	#RUNADDR,a1
	move.l	#IMGLONGS,d0
.copy:	move.l	(a0)+,(a1)+
	subq.l	#1,d0
	bne.s	.copy
	.if	BSSLONGS > 0
	movea.l	#BSSADDR,a1
	move.l	#BSSLONGS,d0
	moveq	#0,d1
.clear:	move.l	d1,(a1)+
	subq.l	#1,d0
	bne.s	.clear
	.endif
	jmp	ENTRY
