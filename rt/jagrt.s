; jagrt.s - runtime for jagc: the 64-bit helpers that gcc code otherwise takes from libgcc.
; Written from scratch (no libgcc code). Calling convention as gcc m68k-elf: arguments on the stack, each 64-bit
; value high longword first, then low; result in d0 (high) and d1 (low); d0, d1, a0, a1 are scratch, all other
; registers are preserved.
;
;   __ashrdi3(int64 a, int n)    a >> n arithmetic, 0 <= n < 64
;   __lshrdi3(uint64 a, int n)   a >> n logical
;   __ashldi3(int64 a, int n)    a << n
;   __udivdi3(uint64 a, uint64 b) a / b
;   __umoddi3(uint64 a, uint64 b) a % b
;   __divdi3, __moddi3           signed (as in C: quotient truncated, remainder with the sign of a)
;
; Cycles (68000): shift by n < 32 about 90 + 4n, division 64 loops of 40..60 cycles each.

	.68000
	.text

	.globl	__ashrdi3
	.even
__ashrdi3:
	movem.l	d2-d3,-(sp)
	movem.l	12(sp),d0-d1		; d0 = high, d1 = low
	move.l	20(sp),d2		; n
	beq.s	.ar_end
	cmp.l	#32,d2
	bge.s	.ar_big
	move.l	d0,d3
	asr.l	d2,d0			; high >> n
	lsr.l	d2,d1			; low >>> n
	neg.l	d2
	add.l	#32,d2
	lsl.l	d2,d3			; bits from high to low
	or.l	d3,d1
	bra.s	.ar_end
.ar_big:
	sub.l	#32,d2
	move.l	d0,d1
	asr.l	d2,d1			; low = high >> (n - 32)
	add.l	d0,d0
	subx.l	d0,d0			; high = 0 or -1 (sign)
.ar_end:
	movem.l	(sp)+,d2-d3
	rts

	.globl	__lshrdi3
	.even
__lshrdi3:
	movem.l	d2-d3,-(sp)
	movem.l	12(sp),d0-d1
	move.l	20(sp),d2
	beq.s	.lr_end
	cmp.l	#32,d2
	bge.s	.lr_big
	move.l	d0,d3
	lsr.l	d2,d0
	lsr.l	d2,d1
	neg.l	d2
	add.l	#32,d2
	lsl.l	d2,d3
	or.l	d3,d1
	bra.s	.lr_end
.lr_big:
	sub.l	#32,d2
	move.l	d0,d1
	lsr.l	d2,d1
	moveq	#0,d0
.lr_end:
	movem.l	(sp)+,d2-d3
	rts

	.globl	__ashldi3
	.even
__ashldi3:
	movem.l	d2-d3,-(sp)
	movem.l	12(sp),d0-d1
	move.l	20(sp),d2
	beq.s	.al_end
	cmp.l	#32,d2
	bge.s	.al_big
	move.l	d1,d3
	lsl.l	d2,d0
	lsl.l	d2,d1
	neg.l	d2
	add.l	#32,d2
	lsr.l	d2,d3			; bits from low to high
	or.l	d3,d0
	bra.s	.al_end
.al_big:
	sub.l	#32,d2
	move.l	d1,d0
	lsl.l	d2,d0
	moveq	#0,d1
.al_end:
	movem.l	(sp)+,d2-d3
	rts

; Core: d0:d1 = dividend, d2:d3 = divisor -> d0:d1 = quotient, d4:d5 = remainder (shift and subtract, 64 steps).
; The remainder can overflow 64 bits while shifting (divisor >= 2^63): then it is certainly >= divisor.
	.even
jagrt_udivmod:
	moveq	#0,d4
	moveq	#0,d5
	moveq	#63,d6
.ud_loop:
	add.l	d1,d1
	addx.l	d0,d0
	addx.l	d5,d5
	addx.l	d4,d4
	bcs.s	.ud_sub
	cmp.l	d2,d4
	bhi.s	.ud_sub
	bcs.s	.ud_next
	cmp.l	d3,d5
	bcs.s	.ud_next
.ud_sub:
	sub.l	d3,d5
	subx.l	d2,d4
	addq.l	#1,d1
.ud_next:
	dbra	d6,.ud_loop
	rts

	.globl	__udivdi3
	.even
__udivdi3:
	movem.l	d2-d6,-(sp)
	movem.l	24(sp),d0-d3
	bsr	jagrt_udivmod
	movem.l	(sp)+,d2-d6
	rts

	.globl	__umoddi3
	.even
__umoddi3:
	movem.l	d2-d6,-(sp)
	movem.l	24(sp),d0-d3
	bsr	jagrt_udivmod
	move.l	d4,d0
	move.l	d5,d1
	movem.l	(sp)+,d2-d6
	rts

; signed: divide the magnitudes, apply the signs afterwards (d7 holds the signs)
	.globl	__divdi3
	.even
__divdi3:
	movem.l	d2-d7,-(sp)
	movem.l	28(sp),d0-d3
	moveq	#0,d7
	tst.l	d0
	bpl.s	.dv_a
	neg.l	d1
	negx.l	d0
	not.l	d7
.dv_a:
	tst.l	d2
	bpl.s	.dv_b
	neg.l	d3
	negx.l	d2
	not.l	d7
.dv_b:
	bsr	jagrt_udivmod
	tst.l	d7
	beq.s	.dv_end
	neg.l	d1
	negx.l	d0
.dv_end:
	movem.l	(sp)+,d2-d7
	rts

	.globl	__moddi3
	.even
__moddi3:
	movem.l	d2-d7,-(sp)
	movem.l	28(sp),d0-d3
	moveq	#0,d7
	tst.l	d0
	bpl.s	.md_a
	neg.l	d1
	negx.l	d0
	moveq	#-1,d7
.md_a:
	tst.l	d2
	bpl.s	.md_b
	neg.l	d3
	negx.l	d2
.md_b:
	bsr	jagrt_udivmod
	move.l	d4,d0
	move.l	d5,d1
	tst.l	d7
	beq.s	.md_end
	neg.l	d1
	negx.l	d0
.md_end:
	movem.l	(sp)+,d2-d7
	rts
