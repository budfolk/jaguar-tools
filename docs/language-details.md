# jc in depth: compiler behaviour, costs and measurements

The short reference is [language.md](language.md); this file has the details behind it: what the compiler does with
the code, what each feature costs in cycles and how the predictions compare with jagrun and the console.
Paths such as `tools/...`, `examples/...` and `docs/...` are relative to the compiler folder (the root of the
tools package). `tests/...` are test programs in the source repository; the timing
model is based on measurements on a real console.

```
gpu fn name(a: u32, p: *local i32) -> u32 { ... }   // Tom; dsp fn for Jerry
var x: u32 = 0;   let k = 5;                         // types u32, i32, bool, *local|dram|io u32|i32
if c { } else { }   while c { }   for i in a..b { }   break; continue; return x;
x += y;  x >>= 1;  *p = v;  p[i]  (pointers in bytes: p += 4)
data feld: local u32[16] = { ... };                   // local RAM
data gross: dram u32[600];                             // DRAM, fixed address from $100000
test f(args) == wert;                                  // acceptance and prediction run
```

Built-ins: `sat8 sat16 sat24` (Tom; on silicon `sat8` ignores bits 16..23, clear them first or use `sat16` first), `sat16s sat32s mirror` (Jerry), `abs normi mul16 imul16`.
Rejected with an explanation: 32x32 multiplication (no instruction), signed `%`,
signed comparisons go through `xor $80000000` (no overflow flag).

Options: `-o X.s`, `--jdb X.jdb`, `--report X.md`, `--harness PREFIX`, `--no-sched`, `--no-hoist`, `--no-jumpreg`, `--no-reuse`,
`--no-induce`, `--unroll`, `--no-auto` (variant selection off);
`jagcc annotate X.jdb < trace`.

Memory: `*dram` and `*io` pointers read and write over the bus. A STORE by Jerry to external memory is
automatically followed by a load over the bus: `*dram` reads the same address back, `*io` reads address 0 in main
memory, because reading a register back can have side effects. A load from Jerry's own RAM is not enough: measured on
the console, longwords came out with the upper half in both halves, depending on the distance between stores. Only
stores to a known address in Jerry's own registers keep the cheap load. Word stores (`storew`) to main memory were always
right and need no load: inside a loop jagcc writes a longword as two of them. Jerry is not allowed to
read the cartridge; the simulator aborts in that case. This is a precaution, not a rule of the console: in one port, on a
Skunkboard and with the blitter texturing from the same cartridge, such reads gave wrong data and crashes. A `test` must finish 256 iterations before half-line
520, otherwise jagcc reports the error with the cycle count.

Arithmetic:
- `mac(a0, b0, a1, b1, ...)`: sum of signed 16 x 16 products via the MAC chain `imultn, imacn..., resmac`
  (3x3 corner in 21.5 instead of 43.5 cycles). Only the lower 16 bits count. Tom computes 32 bits, Jerry
  40 bits (the result is the lower 32). The chain stays unbroken; otherwise the simulator reports a hardware error.
- Signed `/`: `abs`, `div`, sign without a branch (32 cycles); by a power of two only a shift with
  rounding toward zero (5 instructions).
- Unsigned `%`: remainder from REMAIN (`G_REMAIN`/`D_REMAIN`), read only after the quotient (measured on silicon).

Functions: jc functions call each other (`let y = clampi(x, 0, 319);`, also as a statement without a result). The
call is inlined, constant arguments are substituted. Not allowed: recursion, calling a function of
the other processor.

Real calls: `gpu call fn name(...)` is not inlined but called
(`movei #name,r29; move pc,r30; jump T,(r29); addqt #6,r30`, return with `jump T,(r30)`). Arguments in r0.., result in
r0. After compiling the callee, the caller knows which registers it overwrites and keeps its own values in other
registers across the call or spills them to local RAM. Worth it for large, frequently called functions to save local
RAM: a call costs about 20 cycles (tests/ruf.jc). Recursion, also across several functions, is an error. Values that
live across a call are spilled to bank 1 by jagcc: every function gets its own area there, callees below,
callers above.

Overlays: `gpu overlay fn name(...)` is a real call whose code does not stay in
local RAM. All overlays share one area behind the fixed code (as large as the largest one); their images lie in DRAM
behind the data. Before every call the caller checks the word `jc_ovl_cur`: if another overlay is in the area, the
blitter copies the image through the write mirror (2.56 cycles per long word) and Tom waits. Calling the
same overlay several times in a row loads it only on the first call. An overlay does not call an overlay, also not through a `call fn`
(jagcc reports both), a `test`
calls an overlay only through a caller. `dsp overlay fn` does the same in Jerry's RAM; he must not drive the
blitter (JERRY-BUG 3) and copies the code himself with loads and stores (`jc_ovl_load_j`), so a change of overlay
costs him more: load them for steps that run for a while, not in an inner loop.

Blitter (Tom only):
- `blit_copy(dest, src, n)`: copy n long words (n even, 2 to 65534; addresses aligned to 8 bytes, `data` is aligned
  accordingly). Starts the blit and returns immediately; a destination in Tom's RAM is written through the write
  mirror +$8000. Source and destination: DRAM, cartridge (source only), Tom's RAM, Jerry's RAM.
- `blit_fill(dest, n, value)`: fill n long words with `value` (16-bit pixels: give the colour twice, `$F800F800`), in DRAM or in Tom's RAM (`*local`, through the write
  mirror +$8000, 1.02 cycles per long word).
- `blit_wait()`: wait until the blitter is idle. Every blit waits by itself first; the test harness waits after every
  test.

Spans on images (one line per call, destination in DRAM, `image` aligned to 8 bytes, `width` a
blitter width such as 64, 256, 320; positions in pixels):
- `blit_span(image, width, depth, x, y, n, color)`: fill n pixels from (x, y); depth 16 (via A1) or 8 / 32 (via A2).
  `color` is one pixel in the image depth (16 bits: `$F800`); jagcc keeps the low `depth` bits and repeats them over
  the phrase, so `$F800F800` gives the same picture. A constant or a variable both work (a variable drew only every
  second pixel before E153). The same holds for the `key` of blit_sprite. Unlike this, `blit_fill` takes a whole
  long word: two 16-bit pixels (`$F800F800`).
- `blit_gouraud(image, width, x, y, n, color, i, di)`: 16-bit CRY, upper byte from `color`, intensity i (16.16) rises
  by di per pixel and saturates at 0 and 255. The blitter computes four lanes from the phrase of x: lane 0 starts at
  i - (x & 3) * di. A lane start below 0 or above 255.x saturates that lane for the whole line (every fourth pixel
  wrong); with x not on a phrase and a steep di, split the line at the next phrase (the polygons do that).
- `blit_zspan(image, width, x, y, n, color, i, di, z, dz)`: like blit_gouraud with a Z buffer (16 bits, z and dz
  16.16); pixel and Z phrases alternate in the image (PITCH2, ZOFFS1), a more distant point is left unchanged
  (ZMODEGT).
- `blit_tex(image, width, depth, x, y, n, tex, twidth, u, v, du, dv)`: affine texture line in pixel mode, u/v and
  du/dv in 16.16; texture in DRAM, cartridge or Jerry's RAM (11.20 / 8.16 / 9.19 cycles per pixel).
  Negative du and dv work.
- `blit_sprite(image, width, depth, x, y, src, swidth, sx, sy, n[, key])`: copy of one line from a source image (8, 16,
  32 bits, same position within the phrase as the destination); with a key, pixels equal to the key are left unchanged
  (DCOMPEN with DSTEN, 1.68 / 3.33 cycles per pixel at 8 / 16 bits).
  Without DSTEN the blitter would write the old B_DSTD into the keyed pixels in phrase mode (measured), so jagcc
  always sets it: a transparent copy costs twice a plain one (into the line buffer 15.33 instead of 7.15 per phrase).
- CLUT and line buffer as blit targets (measured on the Jaguar): the CLUT ($F00400, 512 bytes;
  $F00600 repeats $F00400) and the line buffers ($F00800..$F01FFF) cost what Tom's RAM costs: DRAM to CLUT or line
  buffer 7.15 cycles per phrase, back 11.24, from Tom's RAM or the CLUT 13.3, a fill 4.11. `blit_copy` into a
  `*local` pointer goes through the write mirror +$8000 only in Tom's RAM: CLUT + $8000 ($F08400) is no write path
  (the blit runs, the CLUT keeps its old contents), and jagcc reports a blit there as an error. A blit into or out of
  the line buffer in the `frame` part is an error too: while the display runs, writes into the buffer the video puts
  out are lost and reads return wrong data; before the frame loop it works. `palette()` writes the CLUT with Tom's
  stores, not with the blitter.

Programs (docs/program-build.md): `gpu fn main()` and `dsp fn dsp_main()`
without arguments are the entry points of a program (`--build`). Local data lives in the RAM of the processor whose
functions use it; the same local data on both processors is an error.

Interrupts: `gpu irq pit 2000 fn tick() { ... }`, `dsp irq i2s 22050 fn tone() { ... }`. Sources
on Tom: cpu, dsp, pit, op, blitter; on Jerry: cpu, i2s, timer1, timer2, ext0, ext1. For pit/timer1/timer2 the number
is the period in system cycles, for i2s the sample rate. Handlers have no arguments and no result, no DIV, no MAC.
Pointers from numbers: `let p: *io u32 = $F1A148;` (L_I2S/R_I2S).

Video output (docs/program-build.md): `screen scr: 320 x 240 rgb16 double;` creates `scr` (frame buffer in
DRAM, 16 bits per pixel, two buffers back to back) and `scr_ctl`: `scr_ctl[0] = b;` shows buffer b from the next
frame on, `scr_ctl[1]` counts the TV pictures since the start (60 per second on NTSC, also without a flip), `scr_ctl[2]` is the buffer the OP shows from now on (wait for it,
then the other one is free). Color mode `rgb16` (red 15..11, blue 10..6, green 5..0) or `cry16`.

Joypads: `pad(0)` and `pad(1)` return the state of pad 1 and pad 2 as a bit mask: `PAD_UP`, `PAD_DOWN`,
`PAD_LEFT`, `PAD_RIGHT`, `PAD_A`, `PAD_B`, `PAD_C`, `PAD_OPTION`, `PAD_PAUSE`, `PAD_0` to `PAD_9`, `PAD_STAR`,
`PAD_HASH` (a set bit means pressed). Needs a `screen`: the 68000 reads both pads once per field in the vertical
blank and stores them in `scr_ctl[4]` and `[5]`; `pad(n)` is one DRAM load (about 10 cycles), so read it once per
frame into a `let` and test the bits there. The scan code is only built into programs that use `pad`. Example:
`examples/pad.jc`; in jagrun hold keys with `--pad 5:right+a` or the agent command `pad right+a`.

Sprites: `screen scr: 320 x 240 rgb16 sprites 8;` adds up to 8 Object Processor sprites above the frame
buffer (1 to 62). `sprite(i, image, w, h, x, y)` sets sprite i: `image` is DRAM data with 16 bits per pixel, `w` a
multiple of 4 pixels, pixel value 0 is transparent, a higher i is in front; x and y are signed screen positions, the
sprite is clipped at all four edges and switched off when it is outside. `sprite_off(i)` hides it. i must be below
the count. Nothing is drawn or erased: Tom writes a template of four longwords into `scr_spr` (about 136 cycles per
call with a variable position), the 68000 copies the templates into the object list after the last display line of
every field (134 68000 cycles per sprite). A sprite keeps its place until the next `sprite` call. The map file and `--advise` show the
Object Processor time per display line against its budget of about 1610 cycles. Example: `examples/sprites.jc`.
Not yet: scaled sprites, other depths than 16 bits, sorting by y for long lists (every sprite of the list costs up to 5
cycles on every line it does not cover).

Game loop and frame budget: `frame { ... }` in `gpu fn main` is the game loop. One pass per field (60 Hz
NTSC); `frame 2 { ... }` one pass per two fields (1 to 8). At the end of a pass it waits for the vertical blank; with
a `double` screen it also waits until the buffer requested in `scr_ctl[0]` is shown, so write `scr_ctl[0] = b;` at
the end of the pass and draw into the other buffer next. `break` leaves the loop. One `frame` per program, needs a
`screen`. The build simulates the first 8 passes and prints the frame budget (also in the map file): cycles per pass,
the same with the Object Processor's share of the bus, percent of the field time, waits for the bus, blitter time,
the most expensive source line, and a warning when the slowest pass does not fit. `tools/framecheck.py X.jc`
measures the same passes in jagrun. Some programs cannot be simulated up to the end of a pass (with `camera`, for example); the
map then only names the addresses, and `jagrun PROGRAM.cof --advise` measures the loop. jcbuild.py writes the first
instruction of a pass and of its wait into the `.sym` as `jc_frame_begin` and `jc_frame_wait`; jagrun and jagemu count
the pictures per second with them. The Object Processor's share counts only for the part of a pass that lies
in display lines. A pass starts when the 68000 has written the object list after the last display line of the field
before (it reports the new frame only then; until then it has the bus before Tom's DRAM accesses): about 1950 cycles
without sprites, 216 plus 477 per sprite slot (557 sorted, 649 scaled), 2070 more for the joypads. The first display
line comes 43 half lines (36335 cycles) after that interrupt, so a pass of a few thousand cycles runs entirely in the
blanking interval. In display lines the blitter's time is stretched by the OP's share, and Tom waits for the OP at his
own DRAM accesses: the OP holds the bus in one block per line, so a pass that loads or stores more often than once per
block waits for almost the whole block on every line, a sparse one only now and then. The build warns when the list
would not be written before the first display line (the picture would start late); jagrun counts such fields in
`jc_vlate`. Against the console (cycles
per pass): framelocal in DRAM 1795 predicted, 1793 measured; pad.jc 45201 and 46178 (-2.1 %); sprites.jc
1579 and 1646 (-4.1 %). While Tom runs, the 68000 of a program with `screen` sleeps in `stop`. The simulator counts fields like the
vertical blank, so a program that waits on `scr_ctl[1]` or `[2]` and returns gets a prediction as well.

Fixed point 16.16: `fxmul(a, b)` (full precision, 37.5 cycles) and `fxdiv(a, b)` (16.16 mode of the
divider, signed about 32 cycles), both `i32`, rounding toward zero. A function with `fxdiv` sets DIVCTRL at the start
and resets it before every return; `/` and `%` must not appear in the same function then. Cheaper when one factor fits
in 16 bits: `imul16` (1 to 2 cycles).

Advisor: `jagcc X.jc --advise X.md` (profiles, what-if) and `--local NAME` (DRAM data into local RAM).

Register pressure: when more values are live at the same time than r0..r19 can hold, jagcc spills the cheapest
ones itself (weight 8 per loop depth): constants (movei/moveq) are reloaded before use, other values go to the other
register bank (moveta/movefa, 2 cycles each, up to 32 values) or, when interrupt handlers run on the core or the bank
is full, to local RAM behind the function (movei + store/load). The report lists every spill.
`JC_SPILL=ram` forces local RAM (test aid), `JC_SPILLDBG=1` shows the chosen values.

Base registers: in the variant "with base register", jagcc puts up to two read-only pointers or local data
arrays with several constant indices (`m[0]`..`m[32]`) into r14/r15 and accesses them with `load (r14+n)`. Variant
selection takes this only when it saves cycles across the test lines.

Size budget: `--budget-gpu N` / `--budget-dsp N` limits the bytes of a core's functions. jagcc then swaps
variants (unrolled -> basic form -> small) where each byte saved costs the fewest cycles, and lists every swap.
`--build` does this by itself when the image does not fit into local RAM.

Structs and constants:
```
const N = 4;   const START = 100 + N * 2;            // numbers, consts, sizeof, + - * << >> & |
struct Point { x: i32, y: i32, farbe: u32 }          // fields u32 or i32, one long word each, in source order
data hero: local Point = { 10, -20, 3 };             // one struct; initial values flat
data enemies: dram Point[N];                          // array of structs
gpu fn f(p: *dram Point, i: u32) -> i32 { return hero.x + enemies[i].y + p.x + p[i].y; }
```
`NAME.field` works on struct data and on parameters or variables declared as `*space STRUCT` (a `let` without a type
does not carry the struct). `NAME[i]` alone is an error, a struct element needs a field. `sizeof(STRUCT)` is the size
in bytes (pointers count in bytes: `p += sizeof(Point);`). A field access is an index with a constant offset, so
induction pointers in `for` loops and base registers apply unchanged; the field type decides signedness.
Only long-word fields: word and byte accesses overwrite the whole long word in local RAM; packed fields below.

## Single values and addresses of elements

```
data score: local u32 = 0;                 // one value: no [N], initial value without braces
data lives: dram i32 = 3;
gpu fn hit() { score += 10; lives -= 1; }  // read and written by name, like n[0]
let p = &rock[i];                          // address of a struct element; p carries the struct
p.y += p.v;                                // fields through p, also p[k].field
let q = &rock[i].y;  *q = 0;               // address of a 32-bit field: a pointer to u32/i32
move_one(&rock[i]);                        // pass an element to a function taking *space STRUCT
```
A single value is a one-element array underneath; `&score` is its address. A parameter or local variable of the same
name hides it inside its function. `&NAME[i]`, `&NAME[i].field`, `&NAME.field` and `&p[i]` give byte addresses
(base + 4 x long-word index, so `&t[3] - &t[1]` is twice the struct size). Packed fields (u8, u16, bit fields) have no
address of their own; a table split by `--hot` has none either.

## Structs and arrays as fields

```
struct V { x: i32, y: i32 }
struct O { id: u32, pos: V, vel: V, h: u32[3], parts: V[2] }
data o: dram O[16];
o[i].pos.x += o[i].vel.x;                  // a struct inside a struct
o[i].h[k] = 0;                             // an array field of u32/i32
o[i].parts[1].y = 5;                       // an array of structs as a field
let p = &o[i].vel;   p.x = 0;              // address of a struct field carries its struct
let h = &o[i].h;     h[2] = 1;             // address of an array field: its first element
```
A struct or array field starts on a long word and takes whole long words (struct size x count); packed fields inside
the embedded struct keep their packing. `sizeof(O)` counts everything. An array field needs an index, a struct field
needs a field (`o[i].pos` alone is an error). Not supported yet: initial values for a packed struct that has struct or
array fields, and `--hot` on such a table.

`let p = &t[i]` costs nothing extra when p, t and the names in i are declared once and never assigned: every `p.field`
becomes `t[i].field`, so pointer stepping and base registers in loops apply as if `t[i].field` were written out.

Measured in jagrun (3x3 rotation plus translation on 8 points): jc 414.01 cycles per call, hand-written JRISC
412.01 (+0.5 %).

## Local structs and several results

```
var p = t[i];                              // a local copy of an element: its fields live in registers
p.vy += 40;  p.y += p.vy;
t[i] = p;                                  // back into the table (unchanged fields are not stored again)
var v: V;                                  // all fields 0;  var w: V = v;  let u = v;  v = w;
gpu fn add(a: V, b: V) -> V { var r: V; r.x = a.x + b.x; r.y = a.y + b.y; return r; }
let s = add(v, w);                         // structs as parameters and results, by value
gpu fn divmod(a: u32, b: u32) -> (u32, u32) { return (a / b, a % b); }
let (q, r) = divmod(n, 10);                // several results
```
A local struct takes no memory: each field is a variable of its own. Narrow fields (u8, i16, bit fields) are cut to
their width on every write (an i8 field holding 255 reads -1). Arrays inside a local struct need constant indices.
`&v` is not possible. Whole copies work between a local struct and a table element (`p = t[i]`, `t[i] = p`), between
local structs, as parameters (`f(v)` passes the fields) and as results (`return v;`, `return t[i];`, `return g(x);`).
Several results and struct results are for embedded functions only (not `call fn` / `overlay fn`); a function that is
called directly as a test returns its first result in r0. `t[i] = u[j]` between two tables is an error: copy through
a local struct. `t[i] = p` leaves out fields p never changed when nothing between `var p = t[i]` and `t[i] = p`
stores to memory, calls a function or changes a name of the index.

Measured in jagrun (16 particles, gravity, movement, bounce at the floor): jc 568.11 cycles
per call, hand-written JRISC 557.00 (+2.0 %).

## Several source files: `import`

```
import "enemies.jc";            // alone on its line, path relative to the importing file
```

Everything the imported file declares (struct, const, data, functions, screens) becomes part of the program, as if it
stood at the place of the `import`. Each file is taken once, at its first import, so two modules may import the same
table and a cycle (a imports b, b imports a) is harmless. `test` lines of an imported file are left out; they run when
that file is compiled on its own, so a module can carry its own tests. Errors name the file and line they come from
(`tests/import/gegner.jc:6: ...`); the report, the advisor and the `.jdb` use the line numbers of the combined text,
and the `.jdb` adds `ORIGIN` lines for lines from imported files (docs/jdb-format.md). There are no namespaces: a name
declared twice is an error as in one file. Example: `tests/import.jc` with `tests/import/`.

## Hot fields of a struct table: `--hot NAME=field,field`

```
jagcc game.jc --hot enemies=x,y,dx,dy
```

The named fields of the DRAM struct table `enemies` become a table of their own in the processor's local RAM, the other
fields stay in DRAM as a smaller table. The source does not change: `enemies[i].x` reads the local table,
`enemies[i].points` the DRAM one. Conditions: the table is declared `dram` with a struct type, it is only used as
`NAME[i].field` or `NAME.field` (passing it as a pointer is an error), and at least one field stays. The hot fields
live in local RAM for good, nothing is fetched or written back, so the other processor does not see them. The advisor
(`--advise`) counts the accesses per field, proposes the fields used in loops and gives the gain per test
(`tests/heiss.jc`: bewege 573.61 to 240.01 cycles with 32 of 48 longwords local).

## Packed struct fields: bytes, words, bit fields

```
struct Enemy {
    x: i16, y: i16,                                             // longword 0
    health: u8, kind: u4, active: u1, dir: i3, points: u16    // longword 1
}
data enemies: dram Enemy[4] = { 100, -50, 3, 2, 1, -1, 500,  ... };   // one value per field
```

Field types besides `u32`/`i32`: `u8`, `i8`, `u16`, `i16` and `uN`/`iN` with N = 1 to 31 bits (`i` is signed, at
least 2 bits). Fields share longwords in source order, the first one in the high bits, so `u8, u8, u16` are bytes 0,
1 and 2..3 as in a 68000 struct. A field never crosses a longword: if it does not fit, it starts the next one.
`sizeof` counts the longwords. Reading loads the longword, shifts and masks (signed fields are sign-extended);
writing loads it, replaces the field and stores it back, the neighbours stay. Values wrap to the field width.
In local RAM no byte instructions are used (`storeb`/`storew` overwrite the whole longword). In DRAM,
`u8`/`u16` fields aligned to their width use `loadb`/`loadw` and `storeb`/`storew` (see below).
Cost (`tests/pack.jc` against the same struct with seven longword fields, 2 instead of 7 longwords per element):
reading in a loop 219.57 against 211.57 cycles, three field updates 212.23 against 159.95, in local RAM 107.63
against 62.44; on Jerry 82.58 against 101.71 (two fields from one DRAM longword need one load). `--hot` works with packed
structs too: the hot fields and the remaining fields are each packed again in their own table, in the order of the
struct.

Consecutive assignments to fields of the same longword are merged into one load and one store:
`g[i].health -= v; g[i].points += 10; g[i].dir = 0 - g[i].dir;` writes the longword once. The compiler
merges only when it is safe: the statements follow each other directly, the element expression is the same, and a
later value reads only registers and fields of this longword that the group has not written yet. Reading another
table, a pointer or calling a function in the value ends the group. Measured on `tests/pack.jc`: `hit` 212.23
to 157.77 cycles (-25.7 %), `lokal_test` 103.63 to 93.82 (-9.5 %).

## Narrow values in DRAM: `loadb`/`loadw`, `storeb`/`storew`

```
struct EC { z: u16, os: u16, flags: u8, pad: u8, hw: u16 }
data ec: dram EC[30];
data osl: dram u16[3900] = { ... };      // also i16, u8, i8: arrays of narrow values, DRAM only
o.os = imul16(os, xs) >> 8;              // storew, the neighbour z stays (no load of the longword)
let os = osl[z - 8];                     // loadw from base + 2 i
```

A `u8`/`u16` field of a struct in DRAM that is aligned to its width is written with `storeb`/`storew` and read with
`loadb`/`loadw` (unsigned fields only; a signed field reads the longword and shifts, same number of instructions; a
field whose longword is already held in a register is shifted out of it). In DRAM these cost as much as a longword
(16.3 cycles per load used at once, 4.2 per store); on Jerry a narrow load is one 16-bit bus cycle (20
instead of 28). Consecutive writes to the same longword are still merged into one store.
`data t: dram u16[N]` (also `i16`, `u8`, `i8`) is an array of narrow values: `t[i]` reads and writes one element
(`i16`/`i8` are sign-extended by hand: `loadw` fills with zeros). Only in DRAM (local RAM has no narrow stores) and only
as `t[i]`: no address, no pointer. Initial values are packed, the first in the high bits as on the 68000.
`--no-narrow` switches the struct fields back to longword access (arrays stay narrow).
Measured in jagrun: `tests/pack.jc` `jerry_test` 64.59 to 56.57 cycles (-12.4 %).

A larger example, the edge projection of a racing game (Tom, about 300 instructions, 17 words written per edge, 30
edges): the hand-written version takes 14484 cycles, the jc version 12958 (0.895), and 12063 (0.833) built with
`--regs 32 --keep 26`.

## jc code inside an assembler program

```
data scroll: extern dram u16;          // the symbol comes from the assembler program: no space, no initial values
data SEG_ATTR: extern dram SA[512];
data view_xs_g: extern local i32;
gpu fn jc_edges() { ... }
```
`jagcc X.jc --no-bank --regs 32 --keep 26 -o X.s`: `--no-bank` spills to local RAM behind the function instead of bank 1 (the
program around it keeps state there), `--regs N` (21 to 32) lets the allocator use r0..rN-1 instead of r0..r19 (r30, the return address, never) (only
without real calls, not with `--harness`, whose frame holds r20..r31), `--keep 26` or `--keep 23,26` never allocates
those registers (for example a frame buffer address the surrounding program holds there). The function returns with `jump T,(r30)`; the
caller sets r30.

## Long tests: `passes N`

`test f(args) [== v] passes N;` runs N iterations (1 to 256) instead of 256, for calls that would not fit 256 times
into one field. Cycles per call are (test minus an empty loop of N passes) / N; the harness adds one empty
loop per pass count.

## Reuse of values within a block

Inside a straight piece of code (no branch, loop boundary or call in between) the compiler computes an expression
once: the address of `p[i]`, a longword loaded from DRAM, an arithmetic result. Reading `g[i].health` and `g[i].kind`
from the same longword costs one load; a value just stored with `p[i] = v` is used for the next `p[i]` without loading.
An assignment to a variable drops every value computed from it. A store drops the loaded values it could have changed:
all of them when it goes through a pointer; after a store to a named table, values from other named tables and from
the same table at the same index with a different field or fixed offset stay (`g[i].x` survives `g[i].y = ...`).

What this means for shared memory: two reads of the same DRAM place in one block see the same value, even if the
other processor or an interrupt changed it in between. Hardware registers (`io` pointers) are always read. Use
`--no-reuse` to switch it off. Loads from local RAM are not reused (a load costs the same as a register copy there).

Numbers (`tests/pack.jc`, `tests/import.jc`): `hit` 157.77 to 84.19 cycles (-46.6 %), `jerry_test` 82.58 to 64.58
(-21.8 %), `runde` 350.45 to 286.69 (-18.2 %).

Measuring the frame budget on the console: `jcbuild.py X.jc --meter` (or `jagcc --build ... --frame-meter`)
builds a measuring version of a program with `frame`. Tom reads HC/VC at the start of each pass and before its
wait and adds the cycles up (`scr_ctl[6]` sum, `[7]` passes); when main returns, the 68000 prints
`T,<passes>,<sum>,<r0>` in hex on the Skunkboard console (it needs `skunk.s`, the free Skunkboard library, named by the environment variable `SKUNK_S`). `tools/framecheck.py
X.jc --meter [--log FILE]` compares prediction, jagrun and the console log. Only for passes shorter than one field.

Local data for the whole frame: when a program with `frame` is built, jagcc tries every DRAM table that is
only used with an index (`name[i]`, never passed on as a pointer, so neither the blitter, the Object Processor nor a
pointer sees it; at most 512 longwords; Tom only) in Tom's local RAM, and moves the one with the largest gain per
pass, as long as the image still fits and the gain is at least 0.2 % or 8 cycles; then it tries again with the rest.
The build prints what it moved and the cycles per pass before and after. `--no-frame-local` (also in jcbuild.py)
keeps everything in DRAM. Not chosen automatically: tables handed to functions as pointers (use `--local NAME`).

## Sound: `sound NAME: RATE voices N [block B];`

```
sound snd: 22050 voices 4;               // Jerry mixes 4 voices at 22050 Hz (really 21867.5, SCLK 18)
play(v, sample, len, step, vol);         // Tom: start voice v, sample is a dram i32 table, len in samples
play_loop(v, sample, len, step, vol, from);   // loops back to sample `from` at the end
play8(v, sample, len, step, vol);        // 8 bit: sample is a dram u32 table, four samples per longword
play8_loop(v, sample, len, step, vol, from);
voice_off(v);                            // stop it; the same with _j (play_j, play8_j ...) for Jerry
```

`play`: one signed 16-bit sample per longword (the lower word counts). `play8`: unsigned 8-bit samples, four
per longword, the first in the high byte, $80 is silence (a common raw 8-bit format); `len` counts
samples. `step` is 16.16 (`$10000` plays at the output rate,
`$8000` one octave lower), `vol` is 8.8 (256 = full). The compiler writes the mixer in jc and runs it on Jerry:

- An I2S interrupt (`dsp irq i2s`) writes one value per sample from a ring of 2 x B longwords in Jerry's
  RAM to both channels (mono).
- `mix()` fills the half the interrupt has just left: every playing voice reads the nearest sample from DRAM,
  multiplies with `imul16` and adds into a block of B values; end and loop are checked once per run, not per sample
  (). `sat16s` clips the sum.
- Commands go through `NAME_cmd` in DRAM with a sequence number per voice; Jerry takes them at the start of the next
  block, so a voice starts at most one block (B samples, 2.9 ms at B = 64) late. Jerry writes only
  `NAME_blocks[0]` (blocks mixed so far) to DRAM; Tom can wait on it.
- Without an own `dsp fn dsp_main`, Jerry runs `while 1 == 1 { mix(); }` and the start code does not wait for Jerry.
  With an own `dsp_main`, call `mix()` often enough (at least once per B samples).

The build reports Jerry's load, from the simulator: cycles per voice and output sample, the fixed part and the share
of Jerry with all voices playing, plus how many voices fit. If the voices do not fit, the build stops with an error.
The share uses the dearer format. `examples/sound.jc`: 4 voices at 21867.5 Hz cost 47.4 cycles per voice and sample
with 16-bit samples, 57.3 with 8-bit, 114.7 fixed, 28.3 % of Jerry, at most 19 voices. `tools/toncheck.py` compares the WAV of `jagrun --wav` sample by sample with a model of the mixer.

## Music: `sound NAME: RATE voices N music M;`

```
sound snd: 22050 voices 6 music 4;       // voices 0..3 play the song, 4 and 5 stay free for play()
music_play(song);                        // Tom: start a song table (tools/jagmusic.py) from its beginning
music_stop();                            // silence the music voices
music_tempo(t);                          // 8.8: 256 as written, 512 twice as fast
music_volume(v);                         // 8.8: 256 as written, scales every music voice
music_loop(on);                          // 1 (default): jump back where the song says, 0: stop at its end
music_playing()                          // 1 while the song plays, 0 after stop or its end
```

The player runs on Jerry inside `mix()`, once per block, before the voices are mixed: it counts the song's ticks
(samples per tick x 256, kept with a remainder so the tempo stays exact on average) and carries out the events of each
tick: start a note (instrument, volume, step, optionally from a sample offset), change volume or pitch, release, new
tempo, end or loop. A note therefore starts at most one block (B samples, 2.9 ms at B = 64) after its exact time, like
a `play` command. The music voices use the same mixer as the effects (8-bit samples from DRAM); Tom's commands go
through `NAME_mcmd` in DRAM and take effect at the next block. Volume envelopes, slides and vibrato are worked out by
the converter as volume and pitch events per tick, so Jerry only follows the list.

`tools/jagmusic.py SONG.jmt -o song.jc --name song` writes the table. The `.jmt` text format describes instruments
made from simple waves (square with duty, saw, triangle, sine; one-shot noise, kick, snare and hat made by the tool),
with attack, decay, sustain and release in ms, patterns with one column per voice (`C-4 lead v200`, `off`, `---`), the
song order and an optional loop point (`loop NAME`: after the end the song goes on at the first NAME in the order). `#` at the
start of a line or after a space starts a comment; `C#4` is a note. `.mod` files with 4 to 8 channels are converted with their samples and the
usual effects (arpeggio, slides, tone portamento, vibrato, sample offset, volume slide and set, pattern break and jump,
pattern loop and delay, note cut and delay, retrigger, speed and tempo); other effects are named and ignored.
`--wav OUT.wav` writes what Jerry will play, from the same model the acceptance test uses, so a song can be heard
before building. The table and the steps belong to the rate of the `sound` line (`--rate`, default 22050).

The build report adds a line about the player: which voices belong to the music, how many cycles it takes per block
without a tick and in a block whose tick starts notes on all music voices; that busiest block is counted in Jerry's
share. `examples/music.jc` (6 voices, 4 for music): 49.4 cycles per voice and sample, 121.4 fixed, the player 216
cycles per block, 1810 when four notes start (28.3 per sample), 45.7 % of Jerry with all voices playing.
`tools/musiccheck.py` builds a test program, runs it in jagrun with `--wav` and compares every sample with the model:
a module made by the test (with the common effects) for 11.6 s and the example song with tempo, volume and stop
commands from Tom for 24.9 s.

## Tom reading Jerry's RAM in a loop

On silicon, Tom reading Jerry's local RAM ($F1B000..$F1CFFF) in a tight loop while Jerry runs does not hang by
itself, but the 68000 gets no bus at all while the loop lasts: with a count of 0 or 2 between the reads it ran not a
single instruction; against a count of 32 it got about 4 % of the bus time with 4, 40 % with 8, 80 % with 16. A loop that waits for
something the 68000 must do therefore never ends, and the Jaguar looks stopped. jagcc puts a count of 16 (`moveq #16;
subq; jr NE`) before every Tom load from a known address in that range inside a loop. It cannot see addresses that
come from data (a pointer loaded from memory): poll DRAM instead, as `start`/`finish` do.

## Work for Jerry: `start f(...)` and `finish f()`

```
dsp fn quot_j(n: u32, k: u32) -> u32 { ... }    // an ordinary Jerry function

gpu fn main() -> u32 {
    start quot_j(400, 5);                         // Jerry starts on it, Tom goes on at once
    let a = quot_t(400, 9);                       // Tom's own work meanwhile
    let b = finish quot_j();                      // waits for Jerry, gives its result (0 without a result type)
    ...
}
```

`start` waits until the last job of the same function is finished, writes the arguments to `f_box` in DRAM, counts
up the job number and raises Jerry's CPU interrupt with `D_CTRL = DSPGO | DSPINT0` (b 2b.1: Jerry's handler
starts 58 to 72 cycles after Tom's write). The handler only sets a flag in Jerry's RAM; `jobs()` in Jerry's main loop
sees it, loads the arguments, calls `f` and writes result and job number back. Jerry reads no DRAM while there is no
job. Without an own `dsp_main` the compiler makes one that runs `jobs()` (with `sound` also `mix()`) forever; with an
own `dsp_main` call `jobs()` in its loop. One job per function at a time; arguments are `u32`, `i32`, `bool` or
`*dram` pointers (a pointer into Jerry's local RAM means nothing to Tom). A long job holds up `mix()`: keep jobs
shorter than one sound block, or split them and call `mix()` in between, as the built-in camera does.

Prediction: the simulator runs Tom's `main` and, at each `start`, Jerry's job on the DRAM state of that moment; Tom
sees Jerry's writes 68 + 37 + handler + job cycles later (2b.1). Bus contention between Tom and Jerry is not in the
model. `examples/jobs.jc` (`tools/maintime.py PROGRAM.cof` times `main` in jagrun):

| | prediction | jagrun |
|---|---:|---:|
| both sums on Tom | 20838 | 20827 |
| one sum on Jerry with `start`/`finish` | 11223 | 11200 |
| gain | -46.1 % | -46.2 % |
| both sum a DRAM table, on Tom | 22845 | 27403 |
| the same with one on Jerry | 18034 | 21346 |
| gain | -21.1 % | -22.1 % |

Letting the compiler choose: declare the function without a processor, `fn f(...)`, and use it
with `start`/`finish`. The build predicts Tom's `main` (one call, or a pass of `frame`) with `f` on Jerry and with
`f` on Tom (then `start` computes the result at once and `finish` reads it from Tom's RAM) and keeps the faster one.
A function that uses a Jerry-only built-in (`sat16s`, `mirror` ...) stays on Jerry. For a `dsp fn` the report only
says what Tom would cost. `--on-tom NAME` forces Tom, `--no-auto-jobs` keeps every `fn` on Jerry. Example
`tests/autojob.jc`:

```
Work for Jerry (start/finish, cost of Tom's main per call or per frame pass):
  klein: on Jerry 11837 cycles, on Tom 11409 (-3.6 %): runs on Tom
  gross: on Jerry 11409 cycles, on Tom 18690 (+63.8 %): runs on Jerry
  satt: on Jerry; on Tom not possible (sat16s exists only on Jerry (dsp fn) ())
```

jagrun: 11444 cycles for main (prediction 11409, -0.3 %), result right. On the console (tests/s68_*.jc):
divisions in local RAM, Tom only 21640, with Jerry 11146 cycles (prediction 20838 / 11223); both summing a DRAM table
27596 / 21179 (prediction 22845 / 18034: the model is 17 % low for Tom's DRAM loop, jagrun within 0.6 %).

## Polygons: `tri`, `quad` and their shaded and textured forms

jagcc adds `lib/jc/poly.jc` (built into jagcc) by itself when a program calls `tri`, `quad`, `tri_gouraud`,
`quad_gouraud`, `tri_tex` or `quad_tex` without defining them, and only the parts for the kinds it uses (flat,
Gouraud, texture). Corners: four longwords each in local data (x, y, a, b in 16.16; a = intensity or u, b = v).

How it works: poly_begin copies the corners, finds the top and bottom corner and clips the rows to the image;
poly_next sets up the left and right edge (start x, slope per row, for shaded kinds a and b per row) whenever an edge
ends; poly_row walks up to 7 rows (flat) or 3 rows (shaded) with x in registers and writes one span per row into
poly_o: x and the row rounded by the top-left rule (first pixel whose centre +0.5 is inside), clipped to 0 .. width,
for shaded kinds the start value and the step across the row (one fxdiv per value and row, start values below 0
count as 0, Gouraud above 255.x as 255.x). These three are `call fn`s: one copy in Tom's RAM for all call sites. At
the call site only a short loop remains that starts one blit per span, so the last blit of a batch runs while
poly_row computes the next one. Gouraud rows whose lane start would saturate (see blit_gouraud) go in two blits.

Cost per polygon (one call with blit_wait, 320 x 240 x 16 bits, tests/poly_speed_*.jc):

| Polygon | Simulator | jagrun | Pure blits (simulator) |
|---|---:|---:|---:|
| flat triangle, 50 pixels (10 rows) | 3709 | 3593 | |
| flat triangle, 1800 pixels (59 rows) | 12510 | 12172 | 3912 (59 spans of 30) |
| flat quad 64 x 64 | 13126 | 12721 | |
| Gouraud triangle, 1800 pixels | 34995 | 33200 | |
| Gouraud quad 64 x 64 | 35150 | 33224 | |
| textured triangle, 1800 pixels | 45498 | 43373 | |
| textured quad 64 x 64 | 66848 | 64668 | |

The fixed part per polygon is about 1500 cycles (corners, three or four edge setups), each row with pixels about 145
cycles of Tom's work next to the blit (flat). Shaded rows add two fxdiv and two fxmul. The simulator predicts 3 to 6 %
more than jagrun for these lines (blitter in pixel mode; still to be measured on a console).

Code in Tom's RAM (bytes): poly_begin 366; poly_next 412 / 546 / 682 and poly_row 316 / 858 / 760 (flat / Gouraud /
texture); data poly_s 112, poly_v 64, poly_o 256 (flat) or 128. Every call site of tri/quad adds its loop (300 to 450
bytes); call a polygon function once in a loop (as in examples/cube.jc), not once per face.

Checked against an independent model of the same rules in Python: tests/poly_{flat,gouraud,tex}_*.jc hold (seven triangles and four quads per kind: both windings, fractional corners,
clipped on all sides, flat top, thin, smaller than a pixel); all 33 image checksums are right in jagcc's simulator and
in jagrun.

## Text: `text`, `num`, `hex` and string literals

String literals: the lexer turns every `"..."` in the program into a name jc_str_N and appends
`data jc_str_N: dram u32[...]` with the characters (four per longword, the first in the high byte, 0 at the end).
The value is a `*dram u32`; Tom reads it like any DRAM table. Escapes: `\"` and `\\` only; a string ends on its line.

jagcc adds `lib/jc/text.jc` and the font `lib/jc/text_font.jc` when a program calls `text`, `num` or `hex` without
defining them (calls inside strings and comments do not count); num and hex bring their digit code only when used.
The font (`tools/gen_font.py`, drawn for jagcc) is stored as runs: per glyph an index longword (first run, count)
and per run one halfword (row << 8 | x << 4 | length), 492 longwords in DRAM, on average 8.2 runs per glyph.
text_next walks characters and runs in registers and writes up to 8 runs (x, y, pixels) into text_o; the call site
starts one `blit_span` per run. Why runs and not BCOMPEN with a 1-bit font: the blitter's bit expansion and
blits of several lines are not measured on a console yet (the simulator refuses them), and Tom has no narrow stores
through pointers. The run blits are the measured fill path.

Cost per call (one call with blit_wait, 320 x 240 x 16 bits, tests/text_speed.jc):

| Text | Simulator | jagrun |
|---|---:|---:|
| "A" (12 runs) | 2683 | 2653 |
| "SCORE 0123456789 HI" (19 characters, 155 runs) | 32744 | 32508 |
| num 12345, 5 digits | 8253 | 8193 |
| num 0, 5 digits ("00000", 65 runs) | 13206 | 13095 |

Per run about 94 cycles at the call site (blit setup and wait) and about 80 in text_next; per character about 70
more. A blit of a whole glyph (8 lines) would cost one setup per character; it waits for a measurement on a console.
Code in Tom's RAM: text_next 430 bytes, text_num 116 (num/hex only), data 168 bytes; per call site about 300.
Checked against an independent model in Python (clipping left and right and at the top, descenders,
leading zeros, cut digits, all 10 digits, hexadecimal): 9 image checksums right in the simulator and in jagrun.
`examples/starfall.jc` draws its score with `num` (first pass with the score 20024 cycles, before 21153 with
seven-segment rectangles); its image setup moved into the overlay `setup` so that the text engine fits.

## EEPROM: `eeprom_read`, `eeprom_write`, `eeprom_busy`

The cartridge EEPROM hangs on Jerry's joystick port and GPIO lines (TRM p. 96): a write to GPIO_0 ($F14800) clocks
one bit with DI = bit 0, a read there clocks without data, every access to GPIO_1 ($F15000) pulses CS (ends a
command, starts programming after WRITE), DO is bit 0 of JOYSTICK ($F14000). Commands from the 93Cx6 datasheet:
start bit, two command bits, six address bits; READ returns a dummy 0 and 16 bits, WRITE takes 16 bits and programs
itself for up to 10 ms; EWEN before and EWDS after each write.

The 68000 drives it, not Tom: the joystick port belongs to the 68000 (it reads the pads there in the vertical
blank), and Tom would wait for every access to Jerry's slow bus. jagcc adds `lib/jc/eeprom.jc` when a program calls
the names; Tom's side is a 66-longword array `jc_eep` in DRAM ([0..63] the words, [64] Tom's request, [65] the
68000 is still writing). The 68000 side (in the generated start code, also callable from C):
`jc_eep_load` (in jc_init, before Tom starts and before interrupts), `jc_eep_serve` (one step: EWDS after the last
write, then the first word that differs from its own copy of the chip: EWEN, WRITE, CS), `jc_eep_flush` (all, 11 ms
per word). With a screen the 68000 calls `jc_eep_serve` once per field, after writing the object list: a field (16.7 ms)
is longer than the programming time, so it never polls the chip. Clock: about 9.5 microseconds per bit in jagrun
(the datasheet allows 1 microsecond).

Checked in jagrun with `--eeprom FILE` over restarts (`examples/eeprom.jc`: counts 1, 2, 3, 4; word 2 with the same
value written once: 68 commands for 64 reads and two writes); with a screen 8 words in 8 fields, `eeprom_busy` 0 from
the 10th field on; load at the start 404814 system cycles (15 ms). On a console still open: the Skunkboard has a
serial EEPROM that `jcp -k 1` selects, `jcp -g` reads and `jcp -p` writes.

## Sprites in colour table depths and scaled

`sprite_clut` writes a BITMAP object with DEPTH 0 to 3 (1 to 8 bits) and INDEX = base / 2 (TRM: for 1 to 4 bits
the top bits of the colour index come from INDEX, the low bits from the pixel). `screen ... sprites N scaled` gives
every sprite a 32-byte slot (a SCBITMAP object has three phrases and needs 32-byte alignment); the VBL copies the
third phrase too (186 instead of 134 68000 cycles per sprite), so at most 30 sprites fit into the 2 KB block of
both lists. A scaled sprite is a SCBITMAP with HSCALE = sx, VSCALE = sy, REMAINDER = max(sy, 1.0) and HEIGHT = h - 1.
The Object Processor steps REMAINDER down by 1.0 per display line and, while it is negative, adds VSCALE and moves
on one source line; the line in which HEIGHT reaches 0 is still drawn (measured on a console). With these start values
source line 0 shows in the first line. Cut at the top by D lines, jagcc sets the state after D lines in closed form
(k source lines on with k x VSCALE >= 32 D - REMAINDER, one division), so the visible part matches the uncut sprite.
`sprite_put` (shared by `sprite_clut` and, on a scaled screen, by `sprite`) is a real call; programs without
`sprite_clut` and `scaled` keep the inline `sprite` unchanged.

Checked: `tools/gen_sprites.py` has its own model of the Object Processor (TRM fields and the measured rule above) and compares
the jagrun picture of `examples/sprite_kinds.jc` (12 sprites: 16, 8, 4, 2, 1 bit, scaled 2.0, 0.5, 1.5 x 0.75,
1.25 x 2.75, cut at the top, left and right) pixel by pixel: 76480 of 76480 equal (the jagrun picture shows the
first display line in its line 1, frame buffer and sprites alike). Cost on Tom (tests/sprite_speed.jc):

| Call | Simulator | jagrun |
|---|---:|---:|
| `sprite` (scaled screen, not scaled) | 208.4 | 198.4 |
| `sprite_clut`, 8 bits | 208.4 | 198.4 |
| `sprite_scale` + `sprite`, 2.0 | 263.6 | 249.1 |
| the same at 1.5, cut at the top | 336.6 | 314.4 |

The simulator lies 5 to 7 % above jagrun here (eight stores into the list in DRAM, as with tri/quad).
The Object Processor report (`--advise`) counts scaled sprites as 12 cycles plus 0.72 per pixel (the larger of
source and shown pixels): the measured 77 / 77 / 58 sprites per line at 8 source pixels and scale 0.5 / 1 / 2 and
58 / 37 at 16 pixels, 8 bits, scale 1 / 2 (measured on a console) lie within 6 % of it; 1 to 8-bit sprites 9.5 plus 0.5 per
pixel. The list order is the sprite number (a higher i is in front) unless the screen sorts by y (next section).

## Scrolling: `layer`, `tilemap`, sorted sprites, sections

```
screen scr: 320 x 240 rgb16 sprites 6 sorted;   // sprites drawn in the order of their feet (y + h)
layer far: 512 x 240 depth 8;                   // an image larger than the screen, wraps in x and y
tilemap near: tiles 16 x 16 trans;              // a tile map, redrawn into a ring buffer while it scrolls

far_show(image, x, y);                          // show the layer with its pixel (x, y) at the top left of the screen
near_show(map, mw, mh, tiles, x, y);            // the same for a tile map (tools/jagmap.py writes map and tiles)
far_off();  near_off();  near_reset();          // hide; draw the whole tile window again at the next near_show
sprite_sort();                                  // once per frame after the sprite() calls (sorted screens)
screen_buffer(0);  screen_buffer(1);            // hide or show the frame buffer (sections: title, game)
```

Layers are Object Processor bitmaps between the frame buffer and the sprites, in the order they are declared (the
first is furthest back). Two layers moving at different speeds give parallax. `depth` is 16 (default), 8, 4, 2 or 1
bits; below 16 bits the pixel is an index into the colour table (`palette`). `trans` makes pixel 0 transparent so
the layer behind shows through (free for the Object Processor, measured).

- `layer NAME: W x H` takes any image of W x H pixels (W whole phrases: a multiple of 4 pixels at 16 bits, 8 at 8
  bits ...; at most 1023 phrases per line) from main memory. `NAME_show(image, x, y)` shows it from pixel (x, y)
  on; x and y wrap around (also negative values), so a 512-pixel image repeats endlessly. Where the screen crosses
  the right or bottom edge of the image the layer needs a second object beside or below the first: every layer
  has four object slots (left/right, top/bottom). The left object starts at the phrase before x and stands up to
  one phrase left of the screen (negative XPOS, the Object Processor cuts it).
- `tilemap NAME: tiles TW x TH` keeps a ring buffer NAME_buf of one tile more than the screen in each direction
  (336 x 256 pixels for 320 x 240 and 16 x 16 tiles) and shows it as a layer. `NAME_show(map, mw, mh, tiles, x,
  y)`: map is mw x mh tile numbers (16 bits, two per longword, the first in the high half), tiles the tile images one
  after the other; x, y from 0 on, the map repeats. The first call draws the whole window; after that only the
  columns and rows that come into view are drawn (blit_copy per tile line, the blitter runs while Tom goes on), so
  scrolling by up to a tile per frame costs one column and one row. Jumping further than the window redraws all.
- `screen ... sprites N sorted`: `sprite_sort()` orders the sprites by their feet, y + h of the last `sprite` call
  (stable: equal feet keep the sprite numbers' order); lower on the screen is in front, as in a top-down game. It
  writes the order into the free half of a double table and switches only at the end, so the VBL never sees half a
  sort; the VBL takes the slots in that order (about 24 68000 cycles more per slot).
- Sections: one screen per program, but `screen_buffer(0)` hides the frame buffer (the VBL sets its HEIGHT to 0, so
  the Object Processor skips it: 250 cycles per line less at 320 pixels) and `NAME_off()` hides a layer; a title
  section can show the frame buffer alone and the game section the layers and sprites (examples/scroll.jc).
- Up to 62 slots per screen (both lists share 2 KB): the sprites plus 4 per layer; 30 with `scaled`.

The build report (and `--advise`) lists every layer's time per display line with the measured Object Processor costs
(measured: 9.5 cycles per object, 0.75 per pixel at 16 bits, 0.5 at 8 bits and below, at most 5 per object
walked over): `examples/scroll.jc` frame buffer 249.5, far layer (8 bits) 197.0 where it wraps, tile map (16 bits)
275.0, together 721.5 of about 1610 cycles (45 %), 477.0 (30 %) with the frame buffer hidden. It also gives the
blitter's price of a new tile column and row (measured: 37 + 3.31 cycles per pixel and line at 16 bits). Layers
read from main memory: from the cartridge a phrase costs the Object Processor about 20 cycles instead of 3
(measured), a whole layer would not fit into a line.

`tools/jagmap.py LEVEL.png --tile 16x16 [--format clut8] --name level -o level.jc` cuts a large picture of a level
into tiles, merges equal tiles and writes `level_tiles`, `level_map`, `level_mw`, `level_mh` (and `level_pal` for 8
bits). `tools/scrollcheck.py` builds `examples/scroll.jc` and compares two jagrun pictures pixel by pixel with its own
model: the title (frame buffer) and the last game picture after scrolling right and back, down and up (ring buffer
redrawn in all four directions, far layer wrapped, six sprites in sorted order, which differs there from the order
of their numbers): 76480 of 76480 pixels equal for both.

## 3D camera: `camera`

```
camera cam: focal 160 [near 16] [faces 512] [vertices 1024] [objects 64] [textures W] [ahead];
```

One camera per program, after the screen. `focal` is the distance of the screen in pixels (160 at 320 pixels wide
is a 90 degree view), `near` the near plane in units, `faces`, `vertices` and `objects` the most polygons, corners and
objects per picture (they size the lists in main memory: 96 bytes per face, 32 per corner, 96 per object). The
declaration brings `cam_light`, `cam_look`, `cam_floor`, `cam_model`, `cam_draw` and the sine table `cam_sin`
(256 entries, 2.14: 16384 = 1.0) with it; jagcc adds `lib/jc/camera.jc`, which you can read.

Per picture: `cam_look` starts it, `cam_floor` and `cam_model` add objects, `cam_draw(image)` draws into a 16-bit
image of the screen's size and returns when it is done. Inside:

1. Jerry (a job, `start`/`finish`): per object the turning matrix and the offset in camera space; objects behind the
   camera or so far away that a corner would not fit into 16 bits are left out. Every corner goes through the MAC
   chain (three products per coordinate) into camera space (20.12), gets its outside code (near plane, guard band
   around the screen) and, in front of the near plane, its screen position (one division per corner). A face that
   looks away (normal against the camera seen from the model, one MAC sum) is dropped. Visible faces get their
   light (normal against the light, ambient part) and a depth key; a face with a corner outside is clipped
   (Sutherland-Hodgman, only at the planes it crosses) to up to 9 corners. A radix sort of the keys (3 passes of 5
   bits) gives the order far to near.
2. Tom draws the faces in that order with `quad`, polygons with more corners as fans of quads.

Rules from the silicon in the design: the MAC chain multiplies 16 by 16 bits, so corners (within +-16383 in the
model), the camera seen from the model and the offsets stay in 16 bits (camera space 16 bits); Jerry's code is
checked for hardware bug 13 (a store right after a division or a multiplication) like all jc code. The guard band
(clipping only where a corner lies more than one screen beyond the edge) keeps clipping rare and the 16.16 screen
coordinates of `quad` in range.

The painter's algorithm draws by the middle depth of each face. Large flat ground polygons can then cover what
stands on them; `cam_floor` puts a model's faces before all others (ground, roads, water). Within one object, keep
faces convex and avoid long thin polygons beside small ones.

Models (`tools/jagobj.py`): `[0]` corners, `[1]` faces, `[2]` radius, `[3]` 0, four longs per corner (x, y, z, 0),
ten longs per face (corners 3 or 4, colour rgb16, four corner numbers, normal 2.14, normal times first corner). The
converter reads `v` and `f` lines of an OBJ file (y up), the colours (`Kd`) of its `.mtl` file, splits polygons with
more corners and non-flat quads into triangles and scales (`--scale S`, `--fit N`: the largest coordinate becomes N).

Cost (jagrun, `examples/village.jc`: field, 4 houses, 6 trees, about 140 faces of which about 45 visible): 20
pictures per second (a new picture every 3 fields). Per picture Jerry computes for about 13.5 ms, Tom draws for
about 23.5 ms and the blitter fills for 12.3 ms; Jerry and Tom overlap only when the program gives Tom other work
while Jerry computes. RAM: Jerry 3.3 of 8 KB, Tom 3.9 of 4 KB with the polygon
engine and the example's own code; `cam_draw` itself is 154 bytes.

### `ahead`: geometry and drawing at the same time

Without `ahead` Tom waits in `cam_draw` until Jerry has the sorted list, then draws it. With `ahead` there are two
lists: `cam_draw(image)` starts Jerry on the scene given since `cam_look` and draws the scene of the `cam_draw` before
in the meantime; it returns when both are done. So the scene may be changed freely between two calls, as without it.

- Every picture of the camera appears one `cam_draw` later than without `ahead`; the first call draws nothing. What the program
  draws itself (sky, text, sprites) is not delayed. To show the last scene of a still camera, call `cam_look`, the models and
  `cam_draw` once more.
- `cam_look` hands the finished list to Tom: call it before every `cam_draw` (as always).
- Memory: the list and its keys twice, 100 (with `textures` 164) bytes per face more.
- Speed (jagrun, `examples/street.jc`, 256 pictures of the flight): 1078 instead of 1545 fields with music, 14.2
  instead of 9.9 pictures per second; without sound 1069 instead of 1303. On the console 13.9 instead of 9.7 with music. It gains most when Jerry and Tom
  need about the same time.

### Camera and sound

The five steps of the geometry (objects, corners, faces, clipping, sorting) are overlays and share one place in
Jerry's RAM, so there is room for the mixer, the music player or your own jobs: `examples/village.jc` uses 3304 of 8128
bytes, `examples/street.jc` with textures, 6 voices, music and `ahead` 7232. With a `sound` every step works in small portions
(one object, 16 corners, 8 faces, one polygon to clip, 256 sort keys) and Jerry calls `mix()` after each.

A sound block must last longer than the mixer plus the longest portion with its overlay load. The build warns when a
block leaves less than 35000 cycles besides the mixer. Tried in jagrun: 35800 cycles (22050 Hz, 6 voices, music,
block 64) without a wrong sample, 22000 cycles with drop-outs. Then take a lower rate, fewer voices or a longer block.
Jerry mixes during the geometry and reads the samples from DRAM while Tom draws, so sound costs pictures:
`examples/street.jc` draws 9.9 pictures per second over its flight without `ahead`, 11.8 without sound; on the console 9.7 with sound.

### Textured models

`textures W` (32, 64, 128 or 256, the width of every picture) brings `cam_textures(table)` and the textured painter
with it. `tools/jagobj.py` reads `vt` and the `map_Kd` pictures (PNG) and writes the models and one texture table; all
models of a program go into one call, so that shared pictures are stored once. Without `textures`, or before
`cam_textures`, the same models are drawn in the mean colours of their pictures (a cheap version for far objects in
another program, or to compare the speed).

- Light: the blitter cannot darken an rgb16 texture, so the table holds each picture at several brightness levels
  (`--shades`, default 4: 1/4, 1/2, 3/4, 1) and Jerry picks the nearest for each face. Memory: W x height x 2 x levels
  bytes, 32 KB for 64 x 64 with four levels.
- Repeated pictures (u, v outside 0..1): the converter cuts the face along the borders, since the blitter does not wrap
  a texture in this mode. A wall with 4 x 3 repeats becomes 12 faces; for large areas draw the repeats into the picture.
- Affine textures: u, v run linearly on the screen. Large faces seen at a steep angle bend; `--split N` cuts faces until
  no edge is longer than N units. At the near plane u, v are cut in camera space, so a cut itself adds no error.
- `faces` counts after cutting. A list entry needs 160 instead of 96 bytes (512 faces: 80 KB).
- The painter is an overlay: `cam_draw` must not be called from an overlay (jagcc reports it). Your own overlays share
  its space in Tom's RAM (about 1 KB): put the setup of the scene there, as `examples/street.jc` does.
- Transparent pixels of a picture are drawn opaque.

Model format with textures: header `[3]` = 6, sixteen longs per face: `[10]` place in the table in bytes, `[11]` bytes / 8
of one level (0 = face without texture), `[12..15]` u << 16 | v per corner (8.8 texels). Table: `[0]` levels, `[1]`
width, `[2..3]` 0, then the pictures, each from dark to full brightness.

Cost (jagrun, the scene of `examples/street.jc` without its music: three cottages, four crates, two trees, ground):
over the whole flight (without `ahead`) 11.8 pictures per second, close walls
cost the most. Before the overlays the same scene took 890 000 to 980 000 cycles in plain colours against
1 520 000 to 1 620 000 with textures. Prediction of jagcc 13 % above jagrun; with music 7 to 12 % below, because Jerry's
mixing is not in it.

`tools/cam3dcheck.py` builds four scenes (a turned cube, the village from above, the camera close to a house so that
walls and the field cross the near plane, the camera low over the field) and the last picture of the flight in
`examples/village.jc`, and compares them pixel by pixel with its own model (`tools/cam3dmodel.py`, the same integer
steps in Python): 5 pictures, 382400 of 382400 pixels equal, 23 polygons clipped of which 11 at the near plane. Five
more scenes check the textures (turned crate, repeated pictures beside plain models, walls across the near plane, cut
faces, textured models without `textures`), three run again with music (the geometry in portions): 13 pictures, 994240
of 994240 pixels equal. The music of `examples/street.jc` is the same with and without `cam_draw`, sample by sample.

## A 3D example: `examples/cube.jc`

A cube of six textured quads turns in a double-buffered 320 x 240 screen: Tom rotates the eight corners with a sine
table, projects them (fxdiv per corner), drops the faces that look away (sign of the screen cross product) and fills
the others with `quad_tex`. turn and draw are `gpu overlay fn` so that the polygon engine fits next to them in
Tom's 4 KB (4008 of 4048 bytes used). Per field: 233 000 to 295 000 cycles in jagrun (prediction within 3.3 %), about
55 to 69 % of the 60 Hz field.

    python tools/jcbuild.py examples/cube.jc
    jagrun examples/build/cube.cof --frames 120 --shot-every 60 cube

## A whole game: `examples/starfall.jc`

A small shooter written only in jc: rocks fall, the ship shoots with A, three lives, score and best score with `num`.
It shows how the parts fit in Tom's 4 KB: `frame` in `main`, and the steering (`steer`), new rocks and shots
(`spawn`), the world update (`fall`), the sprite output (`draw`), the score drawing (`show_score`), the image setup
(`setup`) and the star layers (`stars`) as `gpu overlay fn`, which the blitter loads from DRAM when they are called;
the rock and shot tables lie in DRAM. Ship, shots and rocks are 20 Object Processor sprites; two `layer`s of stars
scroll at different speeds for parallax; the score is drawn with the blitter only when it changes. The best score is
kept in the cartridge EEPROM (word 0, word 1 as its complement for a check). Jerry mixes three 8-bit effects
(`tools/gen_starfall.py` writes `examples/starfall_data.jc`) and plays the music from `examples/starfall_music.jmt`
on four more voices; Tom starts the song again when `music_playing()` reports its end.
Tom's RAM: 3856 of 4048 bytes. Budget per field: 6352 to 6393 cycles predicted (1.4 %), jagrun (framecheck) 6740 to
7352 per pass from pass 3 on (5 to 14 % more: Jerry's music and effects in DRAM). The 68000 writes the 32 object slots
after the last display line in about 23500 cycles (two layers 256 lines high are still read below the picture), so a
pass starts in the blanking interval and ends long before the first display line. Either
way a pass takes about 3 % of a field: 60 fps in jagrun and on a console.

    python tools/jagmusic.py examples/starfall_music.jmt -o examples/starfall_music.jc --name song --rate 16000
    python tools/jcbuild.py examples/starfall.jc
    jagrun examples/build/starfall.cof --frames 900 --pad 30:a+left,34:left,38:a,42:none --shot-every 300 sf
