# Command-line options of the jagcc tools

Every tool prints this list with `-h`, `--help` or `-?`. Options without a space between switch and value (`-iDIR`,
`-lFILE`, `-dSYM=1`) are written as one word, as in rmac.

## Version and update check (all five tools)

| Option | Meaning |
|---|---|
| `--version` | One line on stdout: tool, package version, commit, e.g. `jagasm 20261210-0052 (467a575)`; `dev` for a build without a package version. |
| `--check-update` | Only when asked: reads `https://atari-jaguar.com/downloads/version.txt` (line 1 `version X`, line 2 `url ...`). Prints `up to date (X)` (exit 0), `newer version Y: URL` (exit 1), `dev build (latest Y: URL)` (exit 0) or `cannot reach URL` (exit 2). The environment variable `JAG_UPDATE_URL` replaces the address (also `file://`). |

The tools never contact the network on their own. Package builds set the version with
`cmake -DJAG_VERSION=20261210-0052 -DJAG_COMMIT=467a575`; Windows uses WinHTTP from the system, no extra library.

## jagasm (assembler, rmac 2.5.2 compatible: same bytes)

| Option | Meaning |
|---|---|
| `-o FILE` | Output file (default: source name with `.o`). |
| `-fb` | BSD a.out object (default; `-fa` is the same here). |
| `-fr` | Raw binary of the text section, no header and no relocations. |
| `-4` | C-like operator precedence in expressions (as rmac `-4`). |
| `-iDIR`, `-i DIR` | Add include directories, several separated by `;`. |
| `-dSYM[=VAL]`, `-D` | Define a symbol; without a value it is 0, as in rmac. |
| `+oall`, `~oall`, `+oN`, `~oN` | Switch all 68000 optimisations, or optimisation N, on or off. |
| `-n` | No NOP before a MOVEI that follows JUMP/JR (rmac inserts one by default). |
| `-rw` `-rl` `-rp` `-rd` `-rq` | Pad sections to 2, 4, 8, 16 or 32 bytes (default word). |
| `-l`, `-lFILE` | Listing to `SOURCE.prn`, or to FILE (no space after `-l`). |
| `--no-errata` | No warnings for known silicon traps (Tom/Jerry errata) in GPU/DSP code. |
| `--relax` | Shorten forward 68000 branches without a size to `.s` where they fit (not rmac). |
| `--trace FILE` | Write which source line produced which object byte (byte comparisons). |
| `--opt DIR` | Reorder straight GPU/DSP blocks against wait cycles (jc scheduler and silicon timing model) and write the changed sources to DIR, plus `opt-report.txt` (each block, cycles before and after). The object itself is still built from the original source. Check the result with `tools/optcheck.py`. |
| `--opt-dry` | Like `--opt`, only the summary line, no files. |
| `-u` `-v` `-s` `-x` `-yN` | Accepted for rmac compatibility, no effect. |

Example: `jagasm -fb -4 +oall -ivendor\inc -dSOUND=1 -o game.o game.s`

## jaglink (linker, rln 1.7.7 compatible: same bytes)

| Option | Meaning |
|---|---|
| `-a TEXT DATA BSS` | Section addresses in hex; `x` = directly after the previous section (`-a 4000 x x`). |
| `-o FILE` | Output file. |
| `-e` | COFF executable (`.cof`, header $A8 bytes, as rln `-e`); loads with jcp and jagrun. |
| `-n` | Raw image of text and data without header (`.abs`, as rln `-n`). |
| `-rw` `-rl` `-rp` `-rd` `-rq` | Align each object's sections to 2, 4, 8, 16 or 32 bytes (default 8, phrase). |
| `-m` | Also write `OUT.map`: sections and all symbols by address, with their object file. |
| `--no-sym` | Do not write `OUT.sym` (by default one line per symbol, name and address; jagrun reads it). |
| `-w` `-v` `-z` `-l` `-s` `-u` `-g` | Accepted for rln compatibility, no effect. |

Example: `jaglink -a 4000 x x -rq -w -e -m -o game.cof boot.o game.o`

## jagcart (cartridge image)

| Option | Meaning |
|---|---|
| `--size N` | Image size in bytes (e.g. `0x200000` for 2 MB). |
| `--fill B` | Byte for unused space (default `0xFF`). |
| `--put ADDR FILE [MAX]` | Copy FILE to ADDR, a cartridge address ($800000 = start) or an offset; MAX limits the file size. Overlapping parts are an error. |
| `--boot` | jagcc's own signed boot block: the image starts on a real console from a GameDrive card or as a burned cartridge. The boot checks a sum over $802000 to the end of the image. |
| `--boot nocheck` | The same without the sum check (faster start, a bad read is not detected). |
| `--header FILE` | Someone else's boot block at $800000 (up to $802000, larger is an error); sets MEMCON1 at $800400 and the start address at $800404. |
| `--bus 16\|32` | Cartridge bus width written as MEMCON1: 32 = `$04040404` (default), 16 = `$02020202` (Skunkboard images are 16 bit). |
| `--entry ADDR` | Start address written to $800404 (default `$802000`). |
| `-o FILE` | Output; repeat for several names with the same bytes (`.j64`, `.rom`, `.bin`). |

Numbers: decimal, `0x...` or `$...`.

**The boot block.** A real Jaguar starts a burned cartridge only if its first 8 KB hold a boot block signed with
Atari's key. `--boot` writes jagcc's own block: our code ([rt/boot/jagboot.s](../rt/boot/jagboot.s), 116 bytes), signed
once with the Atari key published in 2003 and built into jagcart (`src/cart/jagboot_blk.h`), so no Atari file is
needed. A changed `jagboot.s` needs a new signature, which only that key can make; the key is not part of jagcc. The
block checks a sum over the game area ($802000 to the end of the image, computed after all `--put`); `--boot nocheck`
skips that. Layout: $800000 the block, the rest up to $802000 $FF; $800400 MEMCON1, $800404 start address, $800408 0,
$800410 start of the check, $800414 number of longwords, $800418 their sum + $03D0DEAD.
`--header FILE` takes another block instead (for example `UNIV.BIN` from the Atari developer kit, not included).
Without `--boot` or `--header`, jagcart still writes MEMCON1 and the start address (unless a `--put` file covers
them), so the image starts in emulators (jagemu, jagrun, BigPEmu) and on the Skunkboard through jcp, and jagcart says
so. GameDrive and burned cartridges need `--boot` (a GameDrive shows the red screen without it); MiSTer is untested.

Examples:
`jagcart --size 0x200000 --put 0x802000 game.abs -o game.j64` (emulators, Skunkboard through jcp)
`jagcart --size 0x200000 --boot --put 0x802000 game.abs -o game_burn.rom` (real console: GameDrive or burned cartridge)

## jagc (C compiler for the 68000, writes rmac source)

| Option | Meaning |
|---|---|
| `-S` | Compile to 68000 assembler source (rmac syntax). |
| `-E` | Preprocess only. |
| `-o FILE` | Output file (default: standard output). |
| `-IDIR`, `-I DIR` | Add an include directory. |
| `-isystem DIR` | Add a system include directory. |
| `-DSYM[=VAL]` | Define a macro (default value 1). |
| `-USYM` | Undefine a macro. |
| `--syms` | Also print the symbol table. |
| `--dump` | Also print the syntax tree. |
| `--ppcmp FILE.i` | Compare the preprocessor tokens with a `gcc -E` output. |
| other `-options` | gcc switches (`-O2`, `-m68000`, `-f...`) are accepted and ignored. |

Environment variables `JAGC_NO...=1` switch single optimisations off.
Example: `jagc -S -Isrc -DSOUND=1 game.c -o game.s`, then `jagasm -fb -4 +oall -o game.o game.s`. A whole program with
start code and runtime: `python tools/cbuild.py game.c --run` ([program-build.md](program-build.md), C programs).

## jagcc (jc compiler for Tom and Jerry)

`jagcc --help` prints its own full list (build, report, hot fields, jobs, sound); the language and the options are
described in [language.md](language.md) and [program-build.md](program-build.md).
Example: `jagcc game.jc --build out/game` or `python tools/jcbuild.py game.jc`

Errors name the file and line (also inside an imported file), show the line and, for an unknown name, the closest
known one: `game.jc:12: unknown name PAD_LFT`, `    did you mean PAD_LEFT?`.

## Python tools (Python 3.9 or newer, no extra packages)

| Command | What it does |
|---|---|
| `python tools/jagnew.py NAME [--lang jc\|c]` | a new game project with a picture, sprites, joypad and sound, `build.bat run\|cart\|test` ([first-game.md](first-game.md)) |
| `python tools/jagnew.py --import FOLDER` | an existing project (Makefile or build script with rmac, rln, gcc) built with the Jaguar tools: `jagbuild.py`, byte comparison with the old tools, report `IMPORT.md` ([import.md](import.md)) |
| `python tools/importcheck.py [--ref DIR] [--gcc GCC]` | checks the import on `examples/import` |
| `python tools/jcbuild.py GAME.jc [--run [N]] [--cart]` | builds a jc program into a `.cof` (and a `.j64`), runs it in jagrun |
| `python tools/cbuild.py MAIN.c [MORE.c MORE.s GFX.jc] [--run [N]] [--cart]` | builds a C program for the 68000, with one jc source for Tom and Jerry ([program-build.md](program-build.md)) |
| `python tools/cofcart.py PROGRAM.cof [-o OUT.j64]` | cartridge image with a signed boot block from any `.cof` |
| `python tools/jagimg.py PICTURE.png [--format rgb16\|cry16\|clut8] [--lang jc\|c\|asm\|bin]` | picture converter: 16-bit RGB, 16-bit CRY or 8-bit palette, as jc data, C array, assembler table or raw file; transparent pixels become 0 |
| `python tools/jagsnd.py SOUND.wav [--rate HZ] [--format s16\|u8] [--lang jc\|c\|asm\|bin]` | sound converter: mono, new rate, 16 or 8 bit; prints the pitch step for jc's `play` |
| `python tools/jagmap.py LEVEL.png [--tile 16x16] [--format rgb16\|clut8] [--name N] [-o OUT.jc]` | tile maps: a large picture of a level to tiles (equal ones merged) and a map for jc's `tilemap` layers |
| `python tools/scrollcheck.py` | scrolling acceptance: `examples/scroll.jc` in jagrun against a model of layers and sorted sprites, pixel by pixel |
| `python tools/jagobj.py MODEL.obj [MORE.obj ...] [--scale S\|--fit N] [--split N] [--tex W] [--shades N] [--textures NAME] [--no-textures] [--colour RRGGBB] [--name N] [-o OUT.jc]` | 3D models: OBJ with the colours and PNG pictures of its .mtl to jc tables for the built-in `camera` |
| `python tools/cam3dcheck.py` | 3D acceptance: camera scenes (plain and textured) and `examples/village.jc` in jagrun against a model, pixel by pixel |
| `python tools/jagmusic.py SONG.jmt\|SONG.mod [-o OUT.jc] [--name N] [--rate HZ] [--wav OUT.wav]` | music for the player on Jerry (`sound ... music M`): own text songs with made-up instruments or ProTracker modules to a jc table; `--wav` to listen first ([language-details.md](language-details.md)) |
| `python tools/musiccheck.py` | music acceptance: a module and the example song in jagrun against the model, sample by sample |
| `python tools/jagnote.py TUNE.txt [--lang jc]` | music: notes (`C4:2 E4 G4:4 -`) to pitch steps and lengths for jc's `play`, with a player in jc |
| `python tools/framecheck.py GAME.jc` | frame budget: jagcc's prediction against jagrun |
| `python tools/speedcheck.py [--md]` | the same two jobs in C on the 68000 and jc on Tom, cycles from jagrun's profile |
| `python tools/piccheck.py [--jagrun PATH]` | builds the drawing examples, runs them in jagrun and looks at the screenshot: a fill where colour and black alternate over 6 or more pixels is reported as DOTTED |
| `python tools/cfloatcheck.py` | jagc and floating point: every arithmetic, comparison, conversion or condition with float/double must fail with a clear message; declaring and copying must still work (E155) |
| `python tools/linkcheck.py` | jaglink robustness: overlapping sections and damaged a.out objects must fail; a normal link must equal rln (E156) |
| `python tools/elf2aout.py IN.elf OUT.o [--localize __]` | ELF32 m68k object (gcc -c or ld -r) to the BSD a.out object jaglink reads; used by cbuild.py --with-gcc (E157) |
| `python tools/gcccheck.py [--gcc PATH]` | the gcc path: elf2aout+jaglink bytes equal to GNU ld, float/double C from gcc called from jagc C in jagrun (skipped without gcc) |
| `python tools/optcheck.py` | checks a `jagasm --opt` result |
| `python tools/b13scan.py FILE.s [--late]` | hardware bug 13 and late writers in JRISC sources |

Each prints its options with `-h`. Editor support: `editor/vscode-jc` (syntax colours for VS Code, see its README).
