; jagboot: boot block code for Jaguar cartridges built with jagcart (signed once, shipped as a binary).
; Own code (jagcc). The signed block is src/cart/jagboot_blk.h; a changed jagboot.s needs a new signature, which only
; Atari's key (published 2003, not in this repository) can make.
;
; The console's boot ROM decrypts this code into GPU RAM at $F035AC and runs it; the CD unit's boot ROM runs a copy
; on the DSP ($180B8 higher) and enters at offset $48. The code adds up a range of the cartridge described by three
; longwords at $800410 (start address, number of longwords, expected sum + $03D0DEAD), subtracting every longword
; from the third value. The result is written to the first longword of the running core's RAM: the boot ROM starts
; the cartridge only if it reads $03D0DEAD there, so a bad read gives the red screen. With a range of one $FFFFFFFF
; longword and $03D0DEAC as the third value the check always passes.
;
; Layout constraints (offsets from $F035AC): the CD boot overwrites offsets $20..$47 before it runs the DSP copy,
; and patches the immediate of an instruction at $48; everything the DSP path needs lies outside $20..$47.

	.gpu
	.org	$F035AC

base:
	jr	gpu_path		; $00 console entry
	nop

; $04: add up the range; returns to r6 with the result in r8
sum:
	movei	#$800410,r14
	load	(r14),r15		; first address
	load	(r14+1),r2		; number of longwords
	load	(r14+2),r8		; expected sum + $03D0DEAD
.loop:
	load	(r15),r4
	addqt	#4,r15
	subq	#1,r2
	jr	ne,.loop
	sub	r4,r8			; delay slot
	jump	(r6)
	nop

	nop				; pad to $20
; $20: console path (GPU only; the CD boot overwrites this area before its DSP run)
gpu_path:
	move	pc,r6
	addq	#14,r6			; return to .done below
	movei	#sum,r0
	jump	(r0)
	nop
.done:
	movei	#$FFF000,r1
	and	r1,r6			; r6 = $F03000, start of GPU RAM
	moveq	#0,r3
	movei	#$EEC,r2
	store	r8,(r6)			; result for the boot ROM
	sub	r2,r6			; r6 = G_CTRL
.halt:	jr	.halt
	store	r3,(r6)			; delay slot: stop the GPU

	nop				; pad to $48
; $48: CD unit path, running on the DSP at $F1B664
cd_path:
	movei	#0,r9			; the CD boot patches this immediate
	move	pc,r6
	addq	#14,r6			; return to .done below
	movei	#sum+$180B8,r0
	jump	(r0)
	nop
.done:
	movei	#$FFF000,r1
	and	r1,r6			; r6 = $F1B000, start of DSP RAM
	moveq	#0,r3
	movei	#$EEC,r2
	store	r8,(r6)
	sub	r2,r6			; r6 = D_CTRL
.halt:	jr	.halt
	store	r3,(r6)			; delay slot: stop the DSP
end:
	.end
