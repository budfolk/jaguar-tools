# Program build

`jagcc SOURCE.jc --build PREFIX` generates a complete Jaguar program; `tools/jcbuild.py` turns it into a .cof with
rmac/rln (loaded at $4000, like `jcp` on the Skunkboard) and optionally runs it in jagrun.

```
python tools/jcbuild.py examples/demo.jc --run
python tools/jcbuild.py examples/call.jc --lib --obj examples/call68k.s --run
```

## Output files

| File | Contents |
|---|---|
| PREFIX.s | 68000 start `jc_start` (omitted with `--lib`), runtime, images for Tom and Jerry, DRAM initial values |
| PREFIX.h | C header: addresses of every function (`JC_GPU_name`), of the data and of the result block; calls |
| PREFIX.map | addresses for lookup, command line for `jagrun --peek` |
| PREFIX.jdb | symbol and line table of both images (jdb-format.md) |

## Sequence with the built-in start

1. `jc_start` ($4000): interrupts off, own stack, `jc_init`.
2. `jc_init`: stop Tom and Jerry, integer divider (DIVCTRL 0), copy the images into the local RAMs and verify them
   (a long word can get lost, then copy again), DRAM data to its fixed addresses.
3. `dsp fn dsp_main()` starts first (Jerry computes in parallel), then `gpu fn main()`; the 68000 waits for both.
4. Result block (address in .map, behind the DRAM data): `'JCOK'`, r0 of main, r0 of dsp_main, number of runs.

## Call interface (68000, gcc C, cdecl)

| Call | Effect |
|---|---|
| `jc_init()` | as above |
| `jc_gpu_call(fn, a0, ..., a7)` | fill the mailbox, start Tom at `jc_entry_gpu`, wait; result r0 in d0 |
| `jc_gpu_start(fn, ...)` / `jc_gpu_wait()` | the same split in two: start, wait later |
| `jc_dsp_call`, `jc_dsp_start`, `jc_dsp_wait` | for Jerry |

The names exist with and without a leading underscore (gcc a.out). Only d0-d1/a0-a1 are clobbered. `fn` is the address
of the function in local RAM (`JC_GPU_name` from the header, in assembler simply the function name).

Mailbox at the end of local RAM (Tom $F03FD0, Jerry $F1CFD0): function, r0..r7, result. The RISC entry reads it,
calls the function, stores r0 and stops the processor itself (GO = 0); the 68000 polls G_CTRL/D_CTRL
bit 0. The images may extend up to the mailbox (Tom 4048, Jerry 8144 bytes).

## Tests

- jccheck: entry points in the simulator (values), local data in the right image, rejections (no main, main with an
  argument, local data on both processors).
- jagrun: demo.jc yields 'JCOK', Tom 1586, Jerry 1060, as predicted by the simulator; call.jc with its own 68000 main
  program: 8 arguments (204), DRAM pointer (1028), Jerry in parallel (142858).

## Interrupts

With handlers, the vector table sits at the start of the image, the entry enables bank 1 and the sources, and
`jc_init` sets up the timers or I2S. `examples/irq.jc` in jagrun: Tom's timer every 2000 cycles counts 133 interrupts
during main (260,025 cycles predicted, about 266,000 with handler time); Jerry plays a square wave at 21,867.5 Hz via
the I2S interrupt (SCLK 18), 2000 samples, period 64 samples, ±12288 (`jagrun --wav`).

## Video output

```
screen scr: 320 x 240 rgb16 double;
gpu fn main() -> u32 {
    ...  draw into scr (buffer 0) or scr + 153600 (buffer 1), e.g. blit_fill
    scr_ctl[0] = b;                 // show this buffer
    while scr_ctl[2] != b { }       // wait until the VBL has taken it: the other one is free
}
```

- jc_init: video off, HDB1/HDB2/HDE/VDB/VI per standard (JOYBUTS bit 4), VDE = $FFFF, BG and border 0, two lists with
  only STOP and a head behind them (branch YPOS $7FF to list 0, STOP), Tom sets OLP once to the head through a
  stub (the images are loaded afterwards), vector $100 = jc_vbl; at the end INT1 = $101, VMODE ($6C7 RGB16, $6C1 CRY16,
  4 cycles per pixel) and 68000 interrupts enabled.
- Large empty DRAM data (from 1024 long words) is cleared by the blitter (300 KB in under 2 fields instead of 20).
- jc_vbl runs twice per field (`jc_vph`). After the last display line (VI = VDB + 2 x height + 1): set VI to the top
  first, clear the latch, write the list that is not running from the template (YPOS = VDB) with the sprites, read the
  joypads, and only then `ctl[1] += 1` and buffer from `ctl[0]` to `ctl[2]`, INT2 last. Tom's pass starts with that
  report, so Tom and his blitter never compete with the 68000 while it writes the list, and the joypads are those of
  this field. At the top (VI = VDB - 15): switch the link word of the head to the new list and INT2 at once; if the
  switch comes at or after VDB, `jc_vlate` counts the field. The OP reads only the list that is running, so writing
  the other one below is safe; switching the head below would not be (the OP shows an object as soon as VC >= YPOS, so
  the new list would start in the blanking lines). If writing takes longer than up to the top interrupt, that interrupt
  waits in the latch and comes right after the rte. OLP never from the 68000.
- Time for the list: 43 half lines (36335 cycles, NTSC 320 x 240) from the lower interrupt to the first display line.
  The build reports the estimate (about 1950 cycles, 216 plus 477 per sprite slot, 80 more sorted, 172 more scaled,
  2070 for the joypads, more with layers taller than the screen) and warns when the list would not be written before
  the first display line. In jagrun: `jagrun X.cof --agent`, `mem jc_vlate 2` (fields with a late list).
- Address list (.map): buffers, `NAME_ctl`, lists; C header: `JC_SCREEN_W`, `JC_SCREEN_H`, `JC_DRAM_bild`.

Example examples/picture.jc (8 color stripes, moving bar, 8 frames): jagrun shows 320 x 240, stripes of 30 lines each,
bar at line 168 after the last frame, main reports 7 buffer flips.

## C programs for the 68000 (jagc)

`python tools/cbuild.py SOURCE.c [MORE.c | MORE.s ...] [-I DIR] [-D SYM] [--out DIR] [--run [FIELDS]]` translates
each C source with jagc into 68000 assembler (`build/NAME.s`, with the C lines as comments), assembles it with jagasm
and links a program that is loaded and started at $4000.

**Limits (E155):** jagc is the C compiler of this package and the normal way to build C for the 68000. It has no
floating point (the 68000 has no FPU): `float` and `double` may be declared and copied, but any arithmetic,
comparison or conversion with them stops the build with an error.

**First choice: rewrite the code.** When jagc rejects something, changing the code is better than switching
compilers, because the result runs faster on the Jaguar: floats become fixed point (for example 16.16 in an `int`,
what Jaguar games do anyway; Tom and Jerry have no floats either). A fixed-point addition is one 68000 instruction and
a multiply a few, while gcc's soft float calls a libgcc routine of many instructions for every `+`, `*` or
conversion. A rejected construct usually needs only its one line rewritten.

**When rewriting is not possible: gcc as the alternative (E157).** Only if a piece of code cannot be rewritten for
now, an m68k-elf gcc (not part of this package) can take over just those files, at the cost of speed. Examples:
- C ported from a PC game that computes with `float` or `double` (a physics step, a 3D camera, a random number
  generator with `double`), and rewriting it in fixed point is not worth it now: jagc stops with "floating point is
  not supported".
- Wide character literals such as `L'x'` (jagc: "wide character literal not supported").
- A larger existing C library that uses a construct jagc rejects; jagc names the line, and only that file moves to
  gcc.
Everything else stays with jagc. cbuild.py compiles the files you name with gcc and links them with the jagc parts;
both use the same calling convention and call each other:

    python tools/cbuild.py main.c --gcc /opt/m68k/bin/m68k-elf-gcc --with-gcc physics.c --run

cbuild runs `gcc -m68000 -O2 -fomit-frame-pointer -fno-common -c` per file, links the gcc objects with libgcc (soft
float, found with `-print-libgcc-file-name`, or `--libgcc FILE`) by `ld -r`, and converts the result with
`tools/elf2aout.py` into the BSD a.out objects jaglink reads (libgcc's `__` names become local, so they do not clash
with rt/jagrt32.s). `$JAGGCC` can replace `--gcc`. A ready ELF object from `gcc -c` can also be given as `FILE.o`;
cbuild converts it, but it then may not need libgcc. `python tools/gcccheck.py --gcc PATH` checks the whole path
(bytes equal to GNU ld, float and double results in jagrun).

The parts cbuild.py links in:

| Part | What it does |
|---|---|
| `rt/crt0.s` | interrupts off, stack at $200000, Tom and Jerry stopped, `.bss` cleared, `main()` called; afterwards the result block `c_result` holds 'JCOK', main's return value, 0 and a run counter (the same layout as for jc programs), then the 68000 waits in STOP with interrupts on (a screen set up by `jc_init` stays) |
| `rt/libc.c` | memcpy, memmove, memset, memcmp, strlen, strcmp, strncmp, strcpy, strchr (no file I/O, no malloc) |
| `rt/jagrt32.s` | 32-bit multiply and divide (`__mulsi3`, `__divsi3`, `__udivsi3`, `__modsi3`, `__umodsi3`): the 68000 multiplies only 16 x 16 and divides 32 / 16 bits |
| `rt/jagrt.s` | 64-bit shifts and divide |
| `rt/include` | stdint.h, stddef.h, stdbool.h, limits.h, string.h and jaguar.h (hardware registers such as `BG`, `VC`, `G_CTRL`, `JOYSTICK`) |

Types: `int`, `long` and pointers 32 bits, `short` 16, `char` 8 and signed, structs aligned to 2 bytes. Every
multiplication or division of two 32-bit values is a call into the runtime (about 150 cycles to multiply, 330 to
divide by a value below 65536); two `short` operands are multiplied with `muls` directly.

Example: `python tools/cbuild.py examples/hello.c --run 30` (eight bouncing balls in 8.8 fixed point, main returns
355149 = $56B4D). The C code runs on the 68000, which shares the bus with Tom, the blitter and the Object Processor:
for the work of a game, jc functions on Tom and Jerry are the faster choice, and C calls them:

```
python tools/cbuild.py examples/mix.c examples/mix_gpu.jc --run 30
```

cbuild.py builds the jc source with `jagcc --build --lib` (code for Tom and Jerry and the 68000 runtime of the call
interface above) and writes `build/mix_gpu.h` with `JC_GPU_sumsq`, `JC_DSP_gcd` and the DRAM data addresses; mix.c
includes it, calls `jc_init()` once, starts Jerry with `jc_dsp_start`, lets Tom compute with `jc_gpu_call` meanwhile
and collects Jerry's result with `jc_dsp_wait`. Pointers into the C program's memory can be passed (`*dram`
parameters). One jc source per program (more through `import`); jc's DRAM data lies at fixed addresses from $100000,
the C program loaded at $4000 must stay below. mix.c returns 0 when Tom's and Jerry's results equal the same
computation in C.

### C with a screen, sprites and sound

When the jc source of a C program has a `screen` (and a `sound`), `jc_init()` sets up the picture, the sprites, the
joypads and Jerry's mixer, and the generated header gives C what it needs besides the jc functions:

| In the header | What it is |
|---|---|
| `JC_DRAM_scr`, `JC_SCREEN_W`, `JC_SCREEN_H` | the frame buffer (16 bits per pixel) and its size |
| `jc_wait_field()` | wait for the next picture (60 per second) |
| `jc_pad(0)`, `jc_pad(1)`, `JC_PAD_LEFT` ... | the joypads, read once per picture, the same bits as jc's `pad(n)` |
| `jc_fields()`, `JC_CTL[n]` | pictures shown so far; the control words of the screen |
| `JC_GPU_name`, `JC_DRAM_name` | jc functions to call with `jc_gpu_call` and data such as pictures from `assets/` |

`python tools/jagnew.py NAME --lang c` writes such a project (main.c and gfx.jc); [first-game.md](first-game.md)
walks through it.

## Cartridge images

`jcbuild.py --cart`, `cbuild.py --cart` or `python tools/cofcart.py PROGRAM.cof` write `PROGRAM.j64` next to the
program: jagcart's signed boot block at $800000, at $802000 a stub (`lib/cartstub.s`) that stops Tom and Jerry,
copies the program to its RAM address, clears `.bss` and jumps to it, from $802400 the program. The size is the
next power of two, at least 2 MB. The image starts on a real console (GameDrive, MiSTer, a burned cartridge) and in
jagemu and jagrun; the program sees the same memory as when the `.cof` is loaded.
