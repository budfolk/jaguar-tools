; start.s - your first Atari Jaguar program.
; Budfolk's Atari Jaguar Almanac, https://atari-jaguar.com/learn/
;
; What it does: a 320 x 240 picture in 16-bit RGB, double buffered. Every frame the GPU (Tom's RISC core)
; tells the blitter to clear the back buffer and fill eight bouncing boxes. The Object Processor shows the
; finished buffer. The 68000 only starts the GPU once per frame and otherwise sleeps.
;
; Who does what:
;   68000      boot, video setup, the video interrupt (rebuilds the object list), starts the GPU
;   GPU        game logic (moves the boxes) in its own RAM, then drives the blitter for one frame,
;              reports "done" and stops itself
;   blitter    fills rectangles, 4 pixels (one 64-bit phrase) per step
;   OP         reads the shown buffer line by line and sends it to the TV
;
; The rules behind every unusual line are on https://atari-jaguar.com/learn/ and in /ai/start.md.

	.include "jag.inc"

; ---------------------------------------------------------------- memory map (2 MB DRAM at $000000)
FB0		.equ	$100000		; frame buffer 0: 320 x 240 x 2 bytes = $25800
FB1		.equ	$140000		; frame buffer 1
OPLIST_A	.equ	$1E0000		; object list A
OPLIST_B	.equ	$1E0400		; object list B: differs from A only in LINK bit 7
OPHEAD		.equ	$1E0800		; OLP points here: a branch object that always jumps to A or B
GBOXES		.equ	G_RAM+$400	; GPU RAM: the boxes, 7 longs each (x, dx, w, y, dy, h, colour)
GBLITS		.equ	G_RAM+$500	; GPU RAM: one blit order per box and one for the background

SCREEN_W	.equ	320
SCREEN_H	.equ	240
NBOX		.equ	8		; bouncing boxes
VI_LINE		.equ	17		; video interrupt: odd, and above the picture (VDB is 25 NTSC, 35 PAL)

; NTSC and PAL timing (half-lines and video clocks)
NTSC_WIDTH	.equ	1409
NTSC_HMID	.equ	823
NTSC_HEIGHT	.equ	241
NTSC_VMID	.equ	266
PAL_WIDTH	.equ	1381
PAL_HMID	.equ	843
PAL_HEIGHT	.equ	287
PAL_VMID	.equ	322

	.68000
	.text

; ================================================================ boot
start::
	move.w	#$2700,sr		; no interrupts while we set up
	move.l	#0,G_CTRL		; stop the GPU and the DSP: a reset does not stop them
	move.l	#0,D_CTRL
	move.w	#$1F00,INT1		; all Tom interrupt sources off, anything pending acknowledged
	move.w	#0,INT2			; a pending interrupt with SR $2700 would starve the blitter
	lea	stack_top,sp

	lea	bss_start,a0		; clear the BSS: a reset keeps the RAM of the previous program
	lea	bss_end,a1
	moveq	#0,d0
.clr:	move.l	d0,(a0)+
	cmp.l	a1,a0
	blo.s	.clr

	bsr	video_init
	bsr	clear_fb1		; FB1 is shown first, so it should not be noise
	bsr	boxes_init
	bsr	op_init			; object lists, and OLP through the GPU
	move.w	#RGB16|CSYNC|BGEN|PWIDTH4|VIDEN,VMODE	; video on only once OLP points at a valid list

	move.l	#vbl_isr,LEVEL0		; Tom's interrupts arrive at autovector 64
	move.w	#VI_LINE,VI
	move.w	#C_VIDENA|C_VIDCLR,INT1	; video interrupt on
	move.w	#1,flipped		; nothing is drawing yet: start the first frame at once
	move.w	#$2000,sr		; interrupts on

; ================================================================ main loop
; Sleep until the video interrupt. When it reports that the last frame is on screen (flipped), start the
; GPU on the buffer that is no longer shown: it moves the boxes and draws them. 60 frames a second if the
; GPU keeps up. Game logic does not belong on the 68000: it is slow, and while it runs it takes bus time
; from the GPU.
main:
	stop	#$2000			; sleep; costs the bus nothing
	tst.w	flipped
	beq.s	main
	move.w	#0,flipped

	.if ^^defined VERIFY
	.extern	verify_tick
	jsr	verify_tick		; test build only (lab/verify.s): reports on the Skunkboard console
	.endif

	move.l	#FB0,d0			; draw into the buffer that is not on screen
	cmp.l	fb_show,d0
	bne.s	.back
	move.l	#FB1,d0
.back:	move.l	d0,fb_back
	move.l	d0,gpu_fb		; 68000 writes to GPU RAM: whole longs only
	move.l	#0,frame_done
	move.l	#gpu_draw,G_PC
	move.l	#1,G_CTRL		; GO
	bra.s	main

; ================================================================ video interrupt
; Runs at VI_LINE, before the picture starts. Order matters on real hardware:
;  1. acknowledge in INT1 first,
;  2. rebuild the object list (the OP rewrote the old one while showing it) in the list it is NOT reading,
;  3. switch the branch object with one word write,
;  4. write INT2 last: until then Tom gives the 68000 the bus ahead of the GPU and the blitter.
vbl_isr:
	.if ^^defined VERIFY
	move.l	HC,isr_t0		; test build: HC and VC at entry
	.endif
	movem.l	d0-d2/a0-a1,-(sp)
	move.w	#C_VIDENA|C_VIDCLR,INT1

	tst.l	frame_done		; the GPU finished a frame: show it from now on
	beq.s	.keep
	move.l	#0,frame_done
	move.l	fb_back,fb_show
	move.w	#1,flipped
.keep:
	move.l	fb_show,d0
	tst.w	op_side
	bne.s	.toA
	lea	OPLIST_B,a1		; A is active: build B, then point the branch at B
	bsr	make_list
	move.w	#$8000,OPHEAD+4		; LINK bit 7 set = list B (one word: the OP never sees half a link)
	move.w	#1,op_side
	bra.s	.done
.toA:
	lea	OPLIST_A,a1
	bsr	make_list
	move.w	#$0000,OPHEAD+4		; LINK bit 7 clear = list A
	move.w	#0,op_side
.done:
	addq.l	#1,vbl_count
	.if ^^defined VERIFY
	move.l	HC,isr_t1
	.endif
	move.w	#0,INT2
	movem.l	(sp)+,d0-d2/a0-a1
	rte

; ================================================================ object list
; make_list: a1 = list (32-byte aligned), d0 = frame buffer. Writes a bitmap object and a STOP.
; Bitmap object, phrase 0: DATA (bits 43-63) | LINK (24-42) | HEIGHT (14-23) | YPOS (3-13) | TYPE 0
;                phrase 1: IWIDTH (28-37) | DWIDTH (18-27) | PITCH (15-17) | DEPTH (12-14) | XPOS (0-11)
PHRASES		.equ	SCREEN_W*2/8	; 80 phrases per line
make_list:
	move.l	a1,d1
	add.l	#16,d1			; LINK = the STOP object right behind the bitmap
	lsr.l	#3,d1			; addresses are stored in phrases
	lsl.l	#8,d0			; DATA: (fb >> 3) << 11
	move.l	d1,d2
	lsr.l	#8,d2			; LINK bits 8-18 -> bits 0-10 of the upper long
	or.l	d2,d0
	move.l	d0,(a1)
	and.l	#$FF,d1
	ror.l	#8,d1			; LINK bits 0-7 -> bits 24-31 of the lower long
	or.l	#SCREEN_H<<14,d1	; HEIGHT in lines
	or.w	ypos3,d1		; YPOS << 3, centred for NTSC or PAL (TYPE 0 = bitmap)
	move.l	d1,4(a1)
	move.l	#PHRASES>>4,8(a1)	; IWIDTH bits 4-9
	move.l	#((PHRASES&15)<<28)|(PHRASES<<18)|(1<<15)|(4<<12)|0,12(a1)	; DEPTH 4 = 16 bit, PITCH 1, XPOS 0
	.if ^^defined SPRITES		; test build: SPRITES objects of 32 x 32 x 16 bit between bitmap and STOP
	move.l	a1,d1
	add.l	#16,d1
	lsr.l	#3,d1
	move.l	d1,d2
	lsr.l	#8,d2
	and.l	#$FFFFF800,(a1)		; bitmap LINK -> first sprite (was the STOP)
	or.l	d2,(a1)
	and.l	#$00FFFFFF,4(a1)
	and.l	#$FF,d1
	ror.l	#8,d1
	or.l	d1,4(a1)
	lea	16(a1),a0
	moveq	#0,d2			; sprite number
.spr:	move.l	a0,d1
	add.l	#16,d1			; LINK -> next object
	lsr.l	#3,d1
	move.l	d1,d0
	lsr.l	#8,d0
	or.l	#$180000<<8,d0		; DATA: any 2 KB in DRAM
	move.l	d0,(a0)
	and.l	#$FF,d1
	ror.l	#8,d1
	or.l	#32<<14,d1		; HEIGHT 32
	move.w	d2,d0
	mulu	#13,d0
	and.w	#127,d0
	add.w	d0,d0
	lsl.w	#3,d0
	add.w	ypos3,d0
	or.w	d0,d1			; YPOS spread over the picture
	move.l	d1,4(a0)
	move.l	#0,8(a0)
	move.w	d2,d0
	mulu	#37,d0
	and.l	#255,d0			; XPOS
	or.l	#(8<<28)|(8<<18)|(1<<15)|(4<<12),d0
	move.l	d0,12(a0)
	lea	16(a0),a0
	addq.w	#1,d2
	cmp.w	#SPRITES,d2
	bne	.spr
	move.l	#0,(a0)			; STOP
	move.l	#4,4(a0)
	.else
	move.l	#0,16(a1)		; STOP object
	move.l	#4,20(a1)
	.endif
	rts

; op_init: both lists, the branch object, and OLP. The OP must never read a half-written list, so the
; lists are complete before OLP is set.
op_init:
	move.l	#FB1,fb_show
	move.l	#FB1,d0
	lea	OPLIST_A,a1
	bsr	make_list
	move.l	#FB1,d0
	lea	OPLIST_B,a1
	bsr	make_list
	move.l	#OPLIST_A>>11,OPHEAD		; branch: LINK bits 8-18 (the same for A and B)
	move.l	#($7FF<<3)|3,OPHEAD+4		; CC 0 with YPOS $7FF = always; TYPE 3 = branch; LINK bits 0-7 = A
	move.l	#0,OPHEAD+8			; STOP behind it (never reached)
	move.l	#4,OPHEAD+12
	move.w	#0,op_side

	lea	gpu_olp_src,a0		; OLP is set from the GPU, as the manual asks
	lea	G_RAM,a1
	move.w	#(gpu_olp_end-gpu_olp)/4-1,d0
.cp:	move.l	(a0)+,(a1)+		; GPU RAM takes long writes only
	dbra	d0,.cp
	move.l	#G_RAM,G_PC
	move.l	#1,G_CTRL
.wt:	move.l	G_CTRL,d0		; nothing else runs yet, so polling is safe here
	btst	#0,d0
	bne.s	.wt

	lea	gpu_draw_src,a0		; the drawing program stays in GPU RAM for good
	lea	gpu_draw,a1
	move.w	#(gpu_draw_end-gpu_draw)/4-1,d0
.cp2:	move.l	(a0)+,(a1)+
	dbra	d0,.cp2
	rts

; ================================================================ video setup
; Display window for 320 pixels at PWIDTH4, centred, from the NTSC or PAL values.
video_init:
	lea	ntsc_tab,a0
	btst	#4,JOYBUTS+1		; 1 = NTSC console
	bne.s	.ntsc
	lea	pal_tab,a0
.ntsc:	move.w	(a0)+,HDB1
	move.w	(a0)+,HDB2
	move.w	(a0)+,HDE
	move.w	(a0)+,VDB
	move.w	#$FFFF,VDE		; on a real console VDE must be $FFFF, or it hangs now and then
	move.w	(a0)+,ypos3
	move.w	#-1,VI			; no video interrupt until we are ready
	move.w	#0,BG
	move.w	#0,BORD1
	move.w	#0,BORD2
	rts

ntsc_tab:
	dc.w	NTSC_HMID-(NTSC_WIDTH>>1)+4		; HDB1
	dc.w	NTSC_HMID-(NTSC_WIDTH>>1)+4		; HDB2
	dc.w	((NTSC_WIDTH>>1)-1)|$0400		; HDE
	dc.w	NTSC_VMID-NTSC_HEIGHT			; VDB
	dc.w	(NTSC_VMID-SCREEN_H)<<3			; YPOS << 3 of our 240-line picture
pal_tab:
	dc.w	PAL_HMID-(PAL_WIDTH>>1)+4
	dc.w	PAL_HMID-(PAL_WIDTH>>1)+4
	dc.w	((PAL_WIDTH>>1)-1)|$0400
	dc.w	PAL_VMID-PAL_HEIGHT
	dc.w	(PAL_VMID-SCREEN_H)<<3

clear_fb1:
	lea	FB1,a0
	move.w	#SCREEN_W*SCREEN_H*2/16-1,d1
	moveq	#0,d0
.lp:	move.l	d0,(a0)+
	move.l	d0,(a0)+
	move.l	d0,(a0)+
	move.l	d0,(a0)+
	dbra	d1,.lp
	rts

; ================================================================ the boxes: start values
; The boxes live in GPU RAM, where the GPU reads and writes them without using the bus. Each box is seven
; longs: x, dx, w, y, dy, h, colour (16-bit RGB, twice). x and w are multiples of 4, so every fill starts
; and ends on a phrase.
BLONGS	.equ	7

boxes_init:
	lea	box_start,a0
	lea	GBOXES,a1
	move.w	#NBOX*BLONGS-1,d0
.lp:	move.l	(a0)+,(a1)+		; 68000 writes to GPU RAM: whole longs only
	dbra	d0,.lp
	; blit 0 is the background: the whole screen, dark blue
	lea	GBLITS,a1
	move.l	#0,(a1)+				; A1_PIXEL: y 0, x 0
	move.l	#(SCREEN_H<<16)|SCREEN_W,(a1)+		; B_COUNT
	move.l	#$02800280,(a1)+			; B_PATD: the colour twice per long
	move.l	#(1<<16)|((-SCREEN_W)&$FFFF),(a1)+	; A1_STEP: next line, back to x 0
	rts

	.long
box_start:	;  x,  dx,   w,   y,  dy,   h, colour (RGB16: RRRRR BBBBB GGGGGG)
	dc.l	 16,   4,  64,  20,   1,  40, $F800F800		; red
	dc.l	 80,  -4,  48,  60,   2,  48, $003F003F		; green
	dc.l	200,   4,  32,  30,  -1,  64, $07C007C0		; blue
	dc.l	120,  -4,  96, 150,  -2,  24, $F83FF83F		; yellow
	dc.l	 40,   4,  24, 180,   3,  24, $07FF07FF		; cyan
	dc.l	240,  -4,  40, 100,   1,  80, $FFC0FFC0		; magenta
	dc.l	160,   4, 128,  10,   2,  16, $FFFFFFFF		; white
	dc.l	  8,  -4,  56, 120,  -3,  56, $F81FF81F		; orange

; ================================================================ GPU programs
; Assembled for GPU addresses, copied to GPU RAM by op_init. Code with jumps must run from GPU RAM,
; never from DRAM (hardware bug 15 in the manual's list).

	.long
gpu_olp_src:
	.gpu
	.org	G_RAM
gpu_olp:
	movei	#OPHEAD,r0
	rorq	#16,r0			; OLP wants the address with its halves swapped
	movei	#OLP,r1
	store	r0,(r1)
	movei	#G_CTRL,r1
	moveq	#0,r0
	store	r0,(r1)			; the GPU stops itself
	nop				; the manual's bug list: two instructions after the stop may still run
	nop
	.long
gpu_olp_end:
	.68000

	.long
gpu_draw_src:
	.gpu
	.org	G_RAM+$100
gpu_draw:
	.if ^^defined VERIFY
	movei	#HC,r0			; test build: time stamp HC << 16 | VC into log_t0
	load	(r0),r1
	movei	#log_t0,r0
	store	r1,(r0)
	.endif
; ---------------------------------------------------------------- game logic: move the boxes
; Everything here stays in registers and GPU RAM, so it costs no bus time. Only additions and compares.
; A box bounces when x is negative or x + w is past the edge: as unsigned numbers that is one test,
; x > edge - w. Stores go through plain (r14) and (r15): an indexed store may take stale data (bug 2).
	movei	#GBOXES,r15		; box table
	movei	#GBLITS+16,r14		; blit orders 1..NBOX
	movei	#SCREEN_W,r20
	movei	#SCREEN_H,r21
	moveq	#NBOX,r22
	movei	#.box,r23		; the loop is too long for jr (16 instructions back at most)
.box:
	load	(r15),r0		; x
	load	(r15+1),r2		; dx
	load	(r15+2),r4		; w
	move	r20,r6
	sub	r4,r6			; right limit for x
	add	r2,r0			; x + dx
	cmp	r0,r6			; limit - x: borrow if x is negative or too far right
	jr	cc,.xok
	nop
	neg	r2			; bounce: reverse, and take the step back
	add	r2,r0
	add	r2,r0
.xok:	store	r0,(r15)
	addq	#4,r15
	store	r2,(r15)
	addq	#8,r15			; skip w
	load	(r15),r1		; y
	load	(r15+1),r3		; dy
	load	(r15+2),r5		; h
	move	r21,r6
	sub	r5,r6
	add	r3,r1
	cmp	r1,r6
	jr	cc,.yok
	nop
	neg	r3
	add	r3,r1
	add	r3,r1
.yok:	store	r1,(r15)
	addq	#4,r15
	store	r3,(r15)
	addq	#8,r15			; skip h
	load	(r15),r8		; colour, twice
	addq	#4,r15			; next box
	; the four longs the blitter gets for this box
	move	r1,r7
	shlq	#16,r7
	or	r0,r7			; A1_PIXEL = y << 16 | x
	move	r5,r9
	shlq	#16,r9
	or	r4,r9			; B_COUNT = h << 16 | w
	store	r7,(r14)
	addq	#4,r14
	store	r9,(r14)
	addq	#4,r14
	neg	r4
	shlq	#16,r4
	shrq	#16,r4
	bset	#16,r4			; A1_STEP = 1 << 16 | -w: next line, back to the left edge
	store	r8,(r14)		; B_PATD
	addq	#4,r14
	store	r4,(r14)
	subq	#1,r22
	jump	ne,(r23)
	addq	#4,r14			; delay slot: runs whether or not the jump is taken
	.if ^^defined VERIFY
	movei	#HC,r0			; test build: logic ends, drawing starts
	load	(r0),r1
	movei	#log_t1,r0
	store	r1,(r0)
	movei	#gpu_t0,r0
	store	r1,(r0)
	.endif
; ---------------------------------------------------------------- drawing: one blit per order
	movei	#B_CMD,r10
	movei	#gpu_fb,r0
	load	(r0),r1
	movei	#A1_BASE,r2
	store	r1,(r2)			; destination: the back buffer
	movei	#A1_FLAGS,r2
	.if ^^defined PIXMODE
	movei	#PIXEL16|WID320|$10000,r3	; test build: pixel mode (XADDPIX)
	.else
	movei	#PIXEL16|WID320|XADDPHR,r3
	.endif
	store	r3,(r2)
	movei	#A1_CLIP,r2
	moveq	#0,r3
	store	r3,(r2)
	movei	#A1_PIXEL,r11
	movei	#A1_STEP,r12
	movei	#B_PATD,r13
	movei	#B_PATD+4,r16
	movei	#B_COUNT,r17
	movei	#PATDSEL|UPDA1,r5	; fill with the pattern, step A1 after each line
	movei	#GBLITS,r14		; the orders written above, background first
	.if ^^defined CLEARONLY
	moveq	#1,r21			; test build: background only
	.else
	movei	#NBOX+1,r21
	.endif

.next:
	load	(r10),r0		; wait until the blitter is idle before touching its registers
	btst	#0,r0
	jr	eq,.next
	nop
	load	(r14),r1		; A1_PIXEL
	load	(r14+1),r2		; B_COUNT
	load	(r14+2),r3		; B_PATD
	load	(r14+3),r4		; A1_STEP
	store	r1,(r11)
	store	r4,(r12)
	store	r3,(r13)
	store	r3,(r16)		; the pattern is 64 bits: write both halves
	store	r2,(r17)
	store	r5,(r10)		; writing B_CMD starts the blit
	subq	#1,r21
	jr	ne,.next
	addq	#16,r14			; delay slot: runs whether or not the jump is taken

.last:	load	(r10),r0		; the last blit must be finished before we say "done"
	btst	#0,r0
	jr	eq,.last
	nop
	.if ^^defined VERIFY
	movei	#HC,r0
	load	(r0),r1
	movei	#gpu_t1,r0
	store	r1,(r0)
	.endif
	movei	#frame_done,r0
	moveq	#1,r1
	store	r1,(r0)			; tell the 68000 (read in its video interrupt)
	movei	#G_CTRL,r0
	moveq	#0,r1
	store	r1,(r0)			; and stop
	nop
	nop
	.long
gpu_fb:	.dc.l	0			; set by the 68000 before each start: the back buffer
gpu_draw_end:
	.68000

; ================================================================ variables
	.bss
	.long
bss_start:
fb_show::	.ds.l	1		; buffer on screen
fb_back:	.ds.l	1		; buffer being drawn
frame_done:	.ds.l	1		; GPU sets 1 when the back buffer is complete
vbl_count::	.ds.l	1
flipped:	.ds.w	1		; set by the interrupt when a new frame went on screen
op_side:	.ds.w	1		; 0 = list A active, 1 = list B
ypos3:		.ds.w	1
	.if ^^defined VERIFY
	.long
isr_t0::	.ds.l	1		; test build time stamps (HC << 16 | VC)
isr_t1::	.ds.l	1
log_t0::	.ds.l	1
log_t1::	.ds.l	1
gpu_t0::	.ds.l	1
gpu_t1::	.ds.l	1
	.endif
		.ds.b	4096		; 68000 stack
stack_top:
bss_end:
