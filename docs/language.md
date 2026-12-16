# The jc language: reference

jc is a small language for the Jaguar's two fast RISC processors: Tom (the GPU, 26.6 MHz, 4 KB of local RAM, drives
the blitter and the Object Processor) and Jerry (the DSP, 8 KB, sound). jagcc compiles it to JRISC assembler and
predicts the cycles of every function. A whole game can be written in jc; C on the 68000 can call jc functions too.

Start with [first-game.md](first-game.md). Costs, compiler behaviour and measurements are in
[language-details.md](language-details.md), the build in [program-build.md](program-build.md), the command lines in
[tools.md](tools.md). Paths (`tools/...`, `examples/...`) are relative to the tools folder.

## A first look

```
screen scr: 320 x 240 rgb16 sprites 8;    // picture: 320 x 240, 16-bit colour, 8 sprites

data ship: dram u32[128] = { ... };        // a 16 x 16 picture (tools/jagimg.py writes this)

gpu fn main() -> u32 {                     // Tom starts here
    var x: i32 = 152;
    frame {                                // once per picture, 60 times a second
        let t = pad(0);
        if (t & PAD_LEFT) != 0 { x -= 4; }
        if (t & PAD_RIGHT) != 0 { x += 4; }
        sprite(0, ship, 16, 16, x, 208);
    }
    return 0;
}
```

## Functions

```
gpu fn name(a: u32, b: i32) -> u32 { ... }   // runs on Tom
dsp fn name(...) -> u32 { ... }              // runs on Jerry
fn name(...) -> u32 { ... }                  // Tom or Jerry: the compiler picks the faster (with start/finish)
gpu call fn name(...)                        // a real call instead of inlining (saves local RAM)
gpu overlay fn name(...)                     // code loaded from DRAM when called; also dsp overlay fn
```

Overlays share one place in Tom's RAM (those of Jerry one in his). **An overlay cannot call another overlay**: call them one after the other from
`main` or from a normal function. Switching costs about 2.6 cycles per longword; calling the same one again is free.

- `gpu fn main()` and `dsp fn dsp_main()` without arguments are the entry points of a program.
- Functions call each other; calls are inlined unless declared `call` or `overlay`. No recursion. A function cannot
  call a function of the other processor directly: use `start`/`finish` (below).
- Several results: `gpu fn divmod(a: u32, b: u32) -> (u32, u32) { return (a / b, a % b); }`,
  `let (q, r) = divmod(n, 10);`. Structs as parameters and results are passed by value.
- `test f(args) == value;` is an acceptance line: jagcc runs it in its simulator and prints the cycles.

## Values, types, statements

```
var x: u32 = 0;   let k = 5;               // let takes the type of its value
const N = 4;   const START = 100 + N * 2;  // compile-time numbers
if c { } else { }   while c { }   for i in 0..n { }   break;   continue;   return x;
x += y;   x >>= 1;   a && b;   a || b;   !a
```

- Types: `u32`, `i32`, `bool`; pointers `*local T`, `*dram T`, `*io T` (Tom's or Jerry's own RAM, main memory,
  hardware registers). Pointers count in bytes: `p += 4` is the next longword; `p[i]` indexes in elements.
- Numbers: decimal, `$1F` or `0x1F`. Negative literals: `0 - 16` or `-16` in data lists.
- Arithmetic: `+ - * / % << >> & | ^`. `*` of two 32-bit values does not exist on the hardware: use
  `mul16(a, b)` (unsigned 16 x 16) or `imul16(a, b)` (signed), or fixed point below. Signed `%` is not available;
  signed comparisons work (`i32`).
- Built-ins: `abs`, `normi`, `mul16`, `imul16`, `mac(a0, b0, a1, b1, ...)` (sum of 16 x 16 products),
  `fxmul(a, b)` and `fxdiv(a, b)` (16.16 fixed point), `sat8`, `sat16`, `sat24` (Tom), `sat16s`, `sat32s`,
  `mirror` (Jerry).

## Data

```
data table: local u32[16] = { 1, 2, 3 };   // in the processor's own RAM (fast, small)
data big: dram i32[600];                   // in main memory (2 MB), fixed address from $100000
data score: local u32 = 0;                 // a single value
data clip: dram u16[4000];                 // narrow values: u16, i16, u8, i8 (main memory only)
data scroll: extern dram u16;              // a symbol from an assembler program
```

Local data lives in the RAM of the processor whose functions use it. Data without initial values starts at 0.

A string literal `"Score"` is data in main memory: four characters per longword (the first in the high byte), a 0
at the end, its value a `*dram u32` pointer. ASCII 32 to 126; `\"` and `\\` write a quote and a backslash.

## Structs

```
struct Rock { x: i32, y: i32, dy: i32, on: u32 }
data rocks: dram Rock[8];
rocks[i].y += rocks[i].dy;
let r = &rocks[i];   r.y = 0;              // a pointer to an element
var c = rocks[i];   c.y += 1;   rocks[i] = c;   // a local copy in registers
struct Packed { x: i16, y: i16, health: u8, kind: u4, active: u1, dir: i3, points: u16 }
```

Fields are `u32`/`i32` (one longword), narrow (`u8`, `i16`, `uN`/`iN` with 1 to 31 bits, packed into longwords),
structs or arrays. `sizeof(Rock)` is the size in bytes.

## Several files

```
import "enemies.jc";                       // alone on its line, path relative to this file
```

Everything in the imported file becomes part of the program. Each file is taken once.

## Picture: `screen`, `frame`, `sprite`, `pad`

```
screen scr: 320 x 240 rgb16;               // one buffer
screen scr: 320 x 240 rgb16 double;        // two buffers: draw one while the other is shown
screen scr: 320 x 240 rgb16 sprites 8;     // with 1 to 62 sprites on top
screen scr: 320 x 240 rgb16 sprites 8 scaled;   // 1 to 30 sprites that can also be scaled
screen scr: 320 x 240 rgb16 sprites 8 sorted;   // drawn in the order of their feet: sprite_sort()
```

- `scr` is the frame buffer in main memory (16 bits per pixel; `rgb16`: red bits 15..11, blue 10..6, green 5..0;
  or `cry16`). `scr_ctl` holds control words: `[0]` the buffer to show (double), `[1]` the TV pictures since the
  start (60 per second on NTSC, it goes on counting when the game is slower or a buffer stays),
   `[2]` the buffer shown now, `[4]` and `[5]` the joypads.
- `frame { ... }` in `gpu fn main` is the game loop: one pass per picture (60 per second on NTSC); `frame 2 { }` one
  pass per two pictures. `break` leaves it. The build prints how much of the picture time a pass takes.
- `sprite(i, image, w, h, x, y)` shows sprite i (16-bit pixels, `w` a multiple of 4, pixel 0 transparent, a higher
  i in front; x, y may be off the screen). `sprite_off(i)` hides it. A sprite stays until the next call.
- `sprite_clut(i, image, w, h, x, y, depth, base)`: the same with 1, 2, 4 or 8 bits per pixel through the colour
  table: pixel value v shows `palette` entry base + v (8 bits: entry v; base a multiple of 2, 4, 16 for 1, 2, 4 bits).
  A line of the image is a multiple of 64 bits (64 pixels at 1 bit, 32 at 2, 16 at 4, 8 at 8); pixel 0 is
  transparent. 8-bit sprites cost the Object Processor a third less than 16-bit ones.
- `palette(colours, first, n)` writes n colour table entries from a `dram u32` table (one 16-bit colour per
  longword) from entry `first` on (first and n even); best before `frame` or at its start.
- `sprite_scale(i, sx, sy)` (screen with `scaled`): sprite i from its next `sprite` / `sprite_clut` call on drawn
  sx/32 times as wide and sy/32 times as tall (`$20` = 1.0, `$10` = half, `$40` double, up to 7.9); 0, 0 turns it
  off. A scaled sprite needs at least 2 lines; its last line shows once even when enlarged (the Object Processor
  ends an object there): leave it empty.
- Cost on Tom: about 200 cycles per `sprite` call (jagrun), 250 scaled. Example: `examples/sprite_kinds.jc`.
- Scrolling: `layer far: 512 x 240 depth 8;` (an image larger than the screen) and `tilemap near: tiles 16 x 16
  trans;` (a tile map from `tools/jagmap.py`) after the screen add background layers behind the sprites;
  `far_show(image, x, y)`, `near_show(map, mw, mh, tiles, x, y)` scroll them. `sprites N sorted` with
  `sprite_sort()` puts lower sprites in front; `screen_buffer(0)` hides the frame buffer (a game section after a
  title). Example: `examples/scroll.jc`; details in language-details.md.
- `pad(0)`, `pad(1)`: the buttons held on joypad 1 and 2 as bits: `PAD_UP`, `PAD_DOWN`, `PAD_LEFT`, `PAD_RIGHT`,
  `PAD_A`, `PAD_B`, `PAD_C`, `PAD_OPTION`, `PAD_PAUSE`, `PAD_0` to `PAD_9`, `PAD_STAR`, `PAD_HASH`.

## Blitter (Tom)

```
blit_fill(dest, n, value);                 // fill n longwords (two 16-bit pixels each: $F800F800)
blit_copy(dest, src, n);                   // copy n longwords (n even, addresses on 8 bytes)
blit_wait();                               // wait until the blitter is done
blit_span(image, width, depth, x, y, n, colour);              // n pixels of one line; colour = one pixel ($F800)
blit_gouraud(image, width, x, y, n, colour, i, di);           // shaded line (CRY)
blit_zspan(image, width, x, y, n, colour, i, di, z, dz);      // shaded line with a Z buffer
blit_tex(image, width, depth, x, y, n, tex, twidth, u, v, du, dv);   // textured line
blit_sprite(image, width, depth, x, y, src, swidth, sx, sy, n[, key]);   // copy a line, optional key colour
```

A blit starts and the function goes on at once; the next blit waits for the last one by itself.

## Polygons (Tom): `tri`, `quad`

```
data v: local i32[16];                     // corners: x, y, a, b per corner, 16.16 screen coordinates
tri(image, width, height, depth, v, colour);           // filled triangle, colour = one pixel ($F800)
quad(image, width, height, depth, v, colour);          // convex quad, 4 corners
tri_gouraud(image, width, height, v, colour);          // shaded (CRY): a = intensity 0 .. 255 per corner
quad_gouraud(image, width, height, v, colour);
tri_tex(image, width, height, depth, v, tex, twidth);  // affine texture: a = u, b = v in texels per corner
quad_tex(image, width, height, depth, v, tex, twidth);
```

- Corners clockwise or counterclockwise, both are filled; a quad must be convex. A pixel is filled when its centre
  lies inside (top-left rule), so two polygons with a common edge leave neither a gap nor an overlap.
- Clipped at the image edges: x to 0 .. `width`-1, y to 0 .. `height`-1. Texture coordinates are not wrapped: keep u
  and v inside the texture (0.5 .. 63.5 for 64 texels).
- `width`, `height`, `depth` and `twidth` are numbers in the source (like `blit_span`); `v` is local data.
- Cost (jagrun, 320 x 240, 16 bits): flat triangle of 50 pixels 3593 cycles, 1800 pixels 12172, quad 64 x 64 12721;
  Gouraud 1800 pixels 33200; texture 1800 pixels 43373, quad 64 x 64 64668. Tom's RAM: 1.5 to 2.2 KB for the shared
  code and its data (names starting with poly_ are taken), each call site 300 to 450 bytes more. Example:
  `examples/cube.jc` (a rotating textured cube).

## 3D camera: `camera`

```
screen scr: 320 x 240 rgb16 double;
camera cam: focal 160;                 // [near 16] [faces 512] [vertices 1024] [objects 64] [textures 64] [ahead]
import "village_data.jc";              // models from tools/jagobj.py (OBJ files)

cam_light(x, y, z, ambient);           // direction toward the light (length 16384) and ambient light 0..256
cam_look(x, y, z, yaw, pitch);         // a new picture: camera position and view (angles 0..255 a full turn)
cam_floor(field, x, y, z);             // ground first, whatever its depth
cam_model(house, x, y, z, yaw);        // a model turned about the y axis
cam_draw(image);                       // Jerry: turn, project, cull, clip, sort; Tom: draw far to near
```

- World in whole units (i32), y up; yaw 0 looks along +z, 64 along +x; pitch 64 straight up, 192 down.
- Jerry computes the geometry with the MAC chain (a job like `start`/`finish`), Tom draws flat shaded polygons with
  the built-in `quad`. Faces that look away are dropped, polygons crossing the near plane or far outside the screen
  are clipped, the rest are sorted by depth (painter's algorithm).
- Limits of the silicon in the design: corners in camera space stay within 16 bits (objects further than 32767
  units from the camera are left out); `faces` and `vertices` per picture.
- `tools/jagobj.py MODEL.obj [--scale S] [-o MODEL.jc]` writes a model; colours from the `.mtl` file.
- Textured models: `camera cam: focal 160 textures 64;`, convert all models in one call
  (`tools/jagobj.py A.obj B.obj --textures pics -o models.jc`, pictures from `map_Kd FILE.png`) and call
  `cam_textures(pics);` once. Faces without a picture stay plain. Call `cam_draw` from `main` or a `call fn`, not from
  an overlay. Example: `examples/street.jc`, about 14 pictures per second with music and `ahead`.
- `ahead` at the end of the declaration: Jerry computes the next picture while Tom draws the one before. Faster
  (`examples/street.jc`: 14 instead of 10 pictures per second), but every picture appears one `cam_draw` later, so steering
  answers later, and the polygon list takes twice the memory. The first `cam_draw` draws nothing.
- `sound` and `music` work next to the camera: Jerry mixes between small portions of the geometry.
- Cost (examples/village.jc, 11 objects, about 140 faces, 320 x 240): 20 pictures per second. Example:
  `examples/village.jc`; details in language-details.md.

## Text (Tom): `text`, `num`, `hex`

```
text(image, width, depth, x, y, "Score", colour);     // a string (literal or *dram u32 pointer)
num(image, width, depth, x, y, value, digits, colour);  // decimal, leading zeros: num(..., 42, 5, ...) = 00042
hex(image, width, depth, x, y, value, digits, colour);  // hexadecimal, 0-9 A-F
```

- Built-in font, 6 x 8 pixels per character (ASCII 32 to 127; descenders in the 8th row), drawn with the blitter in
  any colour; the background stays. One character moves 6 pixels to the right.
- Clipped at the left and right edge; rows above the image are left out, the rows must end inside the image.
- `num` and `hex` show the lowest `digits` digits (1 to 10) of an unsigned value.
- `width` and `depth` are numbers in the source (like `blit_span`).
- Cost (jagrun, 320 x 240, 16 bits): about 1700 cycles per character (19 characters 32508, a 5-digit number 8193 to
  13095). Tom's RAM: about 0.7 KB for the shared code and its data (names starting with text_ are taken), each call
  site about 300 bytes more: for many texts put one call into a `gpu call fn` of your own. Example:
  `examples/text.jc`; `examples/starfall.jc` shows its score with `num`.

## Saving (Tom): `eeprom_read`, `eeprom_write`, `eeprom_busy`

```
var best: u32 = eeprom_read(0);          // word 0..63 of the cartridge EEPROM (16 bits), erased: $FFFF
eeprom_write(0, best);                    // keep 16 bits; reaches the chip shortly after
if eeprom_busy() == 0 { ... }             // 0 when every written word is in the chip
```

- The cartridge EEPROM (93C46, 64 words of 16 bits). Tom works on a copy in main memory: `eeprom_read` and
  `eeprom_write` cost a DRAM access each. The 68000 reads the chip at the start (about 15 ms) and writes changed
  words back, one per field while a `screen` runs; without a screen after `main` has returned. A word that did not
  change is never written (the chip lasts about a million writes per word).
- A check word against a damaged or fresh EEPROM is up to you: `examples/eeprom.jc` stores a counter and its
  complement. jagemu and `jagrun --eeprom FILE` keep the EEPROM in a file across starts.

## Sound

```
sound snd: 22050 voices 4;                 // Jerry mixes 4 voices at 22050 Hz
play(v, sample, len, step, vol);           // 16-bit samples (dram i32 table, tools/jagsnd.py writes it)
play8(v, sample, len, step, vol);          // 8-bit samples, four per longword
play_loop(v, sample, len, step, vol, from);   play8_loop(...)   // loop back to sample `from`
voice_off(v);
```

`step` is the pitch in 16.16 (`$10000` = the mixer's rate; jagsnd.py prints the step that plays a sound at its own
pitch; `tools/jagnote.py` turns notes into steps), `vol` is 8.8 (256 = full). Jerry runs the mixer by himself; `snd_blocks[0]` counts the mixed blocks.

Music next to the effects: `sound snd: 22050 voices 6 music 4;` gives voices 0 to 3 to a music player on Jerry.
`tools/jagmusic.py` turns a song (its own text format `.jmt` with made-up instruments, or a ProTracker `.mod`) into a
dram table; Tom plays it with `music_play(song)`, `music_stop()`, `music_tempo(t)` and `music_volume(v)` (8.8, 256 =
normal), `music_loop(0|1)`, and asks `music_playing()`. Effects use the other voices with `play`. Example:
`examples/music.jc`.

## Work for Jerry: `start` and `finish`

```
dsp fn sum_j(n: u32) -> u32 { ... }
gpu fn main() -> u32 {
    start sum_j(400);                      // Jerry starts, Tom goes on at once
    let a = sum_t(400);                    // Tom's own work meanwhile
    let b = finish sum_j();                // wait for Jerry's result
    ...
}
```

## Interrupts

```
gpu irq pit 2000 fn tick() { ... }         // Tom's timer, every 2000 cycles
dsp irq i2s 22050 fn tone() { ... }        // Jerry's sound interrupt, 22050 times a second
```

Sources on Tom: `cpu`, `dsp`, `pit`, `op`, `blitter`; on Jerry: `cpu`, `i2s`, `timer1`, `timer2`, `ext0`, `ext1`.
Handlers take no arguments and return nothing.

## Hardware rules the compiler keeps for you

jagcc knows the measured traps of the Jaguar and works around them: Jerry does not read the cartridge (a
precaution: such reads failed in one port), a store by Jerry to main memory is followed by a read of the same address or written as two words, Tom waits between reads of
Jerry's RAM in a loop so the 68000 still gets the bus, the multiply-accumulate chain stays unbroken. When something
cannot be made safe, the build stops with an error that names the rule.

What is left for you, next to the errata checklist for assembler programmers:

| Errata checklist | In jc |
|---|---|
| Code with branches in local RAM, delay slots, `move` after a computed result (bug 13), two divides in a row (bug 25), the MAC chain, Jerry's stores | done by jagcc |
| No `LOADP`/`STOREP`, no `BUSHI`, no `DMAEN` | jagcc never uses them |
| `A1_CLIP`, `B_COUNT`, `DSTEN` with a Z test, no phrase blits below 8 bits | done in the `blit_...` functions |
| Two object lists, rewritten every picture | done by `screen` |
| Registers and Tom's and Jerry's RAM at the start | `jc_init` sets what it uses; `data` starts with the values you give (0 without) |
| Pointers to hardware (`*io u32 = $F0...`) | **check yourself**: jagcc does not know what your own register writes do |
| Waiting for another processor in your own loop | **check yourself**: leave the bus some time, do not poll `B_CMD` from Jerry |
| A `double` screen | **check yourself**: wait until `scr_ctl[2]` shows your buffer before you draw into the other one |
| Cartridge data during the game | **check yourself**: read it only with `blit_copy`, not with pointers from Tom |
| Your own 68000 code (C or assembler) | **check yourself**: no `clr.l` on `$Fxxxxx`, no cartridge reads during the game |
| Timing, hangs, flicker | **check on a console**: an emulator does not show all of it |

`jagrun GAME.cof --frames 600 --audit` looks for several of these while the game runs; a jc program without register
pointers of its own should report no finding.

## Calling jc from C or assembler

`jagcc X.jc --build NAME --lib` (or `tools/cbuild.py main.c X.jc`) gives C the functions `jc_init()`,
`jc_gpu_call(fn, args...)`, `jc_dsp_start(...)`, `jc_dsp_wait()` and a header with the addresses
(`JC_GPU_name`, `JC_DRAM_name`) and, with a `screen`, `jc_wait_field()`, `jc_pad(n)` and `JC_PAD_*`. See
[program-build.md](program-build.md).
