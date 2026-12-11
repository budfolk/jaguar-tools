; jagrt32.s - runtime for jagc: the 32-bit multiply and divide helpers that gcc code otherwise takes from libgcc.
; Written from scratch (no libgcc code). The 68000 multiplies only 16 x 16 bits and divides only 32 / 16 bits.
; Calling convention as gcc m68k-elf: arguments on the stack, result in d0; d0, d1, a0, a1 are scratch, all other
; registers are preserved. tools/cbuild.py links this file; projects with their own helpers (a large C game) leave it out.
;
;   __mulsi3(a, b)    a * b (low 32 bits, the same for signed and unsigned)
;   __udivsi3(a, b)   a / b unsigned        __umodsi3(a, b)   a % b unsigned
;   __divsi3(a, b)    a / b signed (truncated toward zero)
;   __modsi3(a, b)    a % b signed (sign of a)
;
; Division by zero gives the quotient $FFFFFFFF and the dividend as remainder (no trap).
; Cycles (68000, without the call): multiply about 150; divide by a divisor below 65536 about 330 (two divu),
; otherwise 32 steps of about 30 cycles.

	.68000
	.text

	.globl	__mulsi3
	.even
__mulsi3:
	move.l	d2,a0
	move.l	4(sp),d0		; a
	move.l	d0,d2
	swap	d2			; high word of a
	mulu.w	10(sp),d2		; a.hi * b.lo
	move.w	8(sp),d1		; high word of b
	mulu.w	d0,d1			; b.hi * a.lo
	add.w	d1,d2			; only the low 16 bits of the cross products count
	swap	d2
	clr.w	d2			; (a.hi * b.lo + a.lo * b.hi) << 16
	mulu.w	10(sp),d0		; a.lo * b.lo
	add.l	d2,d0
	move.l	a0,d2
	rts

; Core: d0 = dividend, d1 = divisor -> d0 = quotient, d1 = remainder. Uses d2, d3 (the callers save them).
	.even
jagrt_udiv32:
	tst.l	d1
	beq.s	.slow			; no divu by zero (trap): the slow loop gives $FFFFFFFF
	cmp.l	#$FFFF,d1
	bhi.s	.slow
	move.l	d0,d2			; divisor below 65536: long division in two divu steps
	clr.w	d2
	swap	d2			; high word of the dividend
	divu.w	d1,d2			; d2 = remainder : quotient high
	move.l	d2,d3
	move.w	d0,d2			; remainder : low word of the dividend
	divu.w	d1,d2			; d2 = remainder : quotient low
	swap	d3
	move.w	d2,d3			; d3 = quotient high : quotient low
	clr.w	d2
	swap	d2
	move.l	d2,d1			; remainder
	move.l	d3,d0
	rts
.slow:
	move.l	d1,d3			; divisor
	moveq	#0,d1			; remainder
	moveq	#31,d2
.loop:
	add.l	d0,d0			; next dividend bit into the remainder, quotient bit 0 becomes free
	addx.l	d1,d1
	bcs.s	.sub			; remainder overflowed 32 bits: certainly >= divisor
	cmp.l	d3,d1
	bcs.s	.next
.sub:
	sub.l	d3,d1
	addq.l	#1,d0
.next:
	dbra	d2,.loop
	rts

	.globl	__udivsi3
	.even
__udivsi3:
	movem.l	d2-d3,-(sp)
	movem.l	12(sp),d0-d1
	bsr	jagrt_udiv32
	movem.l	(sp)+,d2-d3
	rts

	.globl	__umodsi3
	.even
__umodsi3:
	movem.l	d2-d3,-(sp)
	movem.l	12(sp),d0-d1
	bsr	jagrt_udiv32
	move.l	d1,d0
	movem.l	(sp)+,d2-d3
	rts

; signed: divide the magnitudes, apply the signs afterwards (d4 holds the signs)
	.globl	__divsi3
	.even
__divsi3:
	movem.l	d2-d4,-(sp)
	movem.l	16(sp),d0-d1
	moveq	#0,d4
	tst.l	d0
	bpl.s	.dv_a
	neg.l	d0
	not.l	d4
.dv_a:
	tst.l	d1
	bpl.s	.dv_b
	neg.l	d1
	not.l	d4
.dv_b:
	bsr	jagrt_udiv32
	tst.l	d4
	beq.s	.dv_end
	neg.l	d0
.dv_end:
	movem.l	(sp)+,d2-d4
	rts

	.globl	__modsi3
	.even
__modsi3:
	movem.l	d2-d4,-(sp)
	movem.l	16(sp),d0-d1
	moveq	#0,d4
	tst.l	d0
	bpl.s	.md_a
	neg.l	d0
	moveq	#-1,d4
.md_a:
	tst.l	d1
	bpl.s	.md_b
	neg.l	d1
.md_b:
	bsr	jagrt_udiv32
	move.l	d1,d0
	tst.l	d4
	beq.s	.md_end
	neg.l	d0
.md_end:
	movem.l	(sp)+,d2-d4
	rts
