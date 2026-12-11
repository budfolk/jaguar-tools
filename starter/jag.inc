; jag.inc - the Atari Jaguar registers this starter uses, written from the Technical Reference Manual.
; Budfolk's Atari Jaguar Almanac, https://atari-jaguar.com/learn/
; Only what the starter needs; add more as you go. Names follow the manual so you can look them up.

; ---------------------------------------------------------------- Tom: video and interrupts
MEMCON1		.equ	$F00000		; memory controller 1 (cartridge width and speed)
HC		.equ	$F00004		; horizontal count (read: where the beam is)
VC		.equ	$F00006		; vertical count, in half-lines
OLP		.equ	$F00020		; object list pointer (write from the GPU, halves swapped)
VMODE		.equ	$F00028		; video mode
BORD1		.equ	$F0002A		; border colour, red and green
BORD2		.equ	$F0002C		; border colour, blue
HDB1		.equ	$F00038		; horizontal display begin 1
HDB2		.equ	$F0003A		; horizontal display begin 2
HDE		.equ	$F0003C		; horizontal display end
VDB		.equ	$F00046		; vertical display begin
VDE		.equ	$F00048		; vertical display end: always $FFFF on a real console
VI		.equ	$F0004E		; line of the video interrupt (half-lines, use an odd value)
BG		.equ	$F00058		; background colour (line buffer clear value)
INT1		.equ	$F000E0		; interrupt control: enable bits 0-4, clear bits 8-12
INT2		.equ	$F000E2		; write anything to give the bus back after an interrupt

; VMODE bits
VIDEN		.equ	$0001		; video on
RGB16		.equ	$0006		; 16-bit RGB pixels: RRRRR BBBBB GGGGGG
CSYNC		.equ	$0040		; composite sync
BGEN		.equ	$0080		; clear the line buffer to BG every line
PWIDTH4		.equ	$0600		; a pixel is 4 video clocks wide (320 pixels)

; INT1 bits
C_VIDENA	.equ	$0001		; video interrupt on
C_VIDCLR	.equ	$0100		; acknowledge a pending video interrupt

; ---------------------------------------------------------------- Tom: GPU
G_FLAGS		.equ	$F02100
G_PC		.equ	$F02110		; GPU program counter
G_CTRL		.equ	$F02114		; bit 0 = GO
G_RAM		.equ	$F03000		; 4 KB GPU local RAM

; ---------------------------------------------------------------- Tom: blitter
A1_BASE		.equ	$F02200		; destination base address (phrase aligned)
A1_FLAGS	.equ	$F02204		; pitch, pixel size, width, how X advances
A1_CLIP		.equ	$F02208		; clipping size: write 0
A1_PIXEL	.equ	$F0220C		; start pixel: y << 16 | x
A1_STEP		.equ	$F02210		; added after each line: dy << 16 | dx
B_CMD		.equ	$F02238		; write: command, starts the blit. read: bit 0 = idle
B_COUNT		.equ	$F0223C		; lines << 16 | pixels per line
B_PATD		.equ	$F02268		; pattern data, 64 bits (two longs)

; A1_FLAGS bits
PIXEL16		.equ	$00000020	; 16 bits per pixel
WID320		.equ	$00004200	; window width 320 (1.25 x 2^8)
XADDPHR		.equ	$00000000	; X advances a phrase (4 pixels at 16 bit) at a time

; B_CMD bits
UPDA1		.equ	$00000200	; add A1_STEP after each line
PATDSEL		.equ	$00010000	; write the pattern data: a fill, no reads

; ---------------------------------------------------------------- Jerry
D_CTRL		.equ	$F1A114		; DSP control, bit 0 = GO
JOYSTICK	.equ	$F14000
JOYBUTS		.equ	$F14002		; bit 4 of the byte at $F14003: 1 = NTSC console, 0 = PAL

; ---------------------------------------------------------------- 68000
LEVEL0		.equ	$100		; autovector 64: Tom's interrupts arrive here
