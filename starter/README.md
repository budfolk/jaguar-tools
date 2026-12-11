# Jaguar starter

Your first Atari Jaguar program, from **Budfolk's Atari Jaguar Almanac**: https://atari-jaguar.com/beta/learn/

A 320 x 240 picture in 16-bit RGB, double buffered, 60 frames a second. Every frame the GPU tells the blitter to
move eight bouncing boxes, clear the back buffer and fill the boxes; the Object Processor shows the finished
buffer; the 68000 only starts the GPU once per frame and sleeps the rest of the time.

Tested on a real Jaguar (German console, NTSC timing, Skunkboard): 300 frames in 300 fields. It builds with the
almanac's own tools and runs in its emulator; no other tool is needed.

## Files

| File | What it is |
|---|---|
| `start.s` | the whole program: boot, video, object lists, video interrupt, GPU code for the box logic and the drawing |
| `jag.inc` | the registers it uses, with the names from Atari's Technical Reference Manual |
| `build.bat`, `build.sh` | build `build/start.cof`; with the argument `run` they also start it in the emulator |

## Build and run

1. Get the Jaguar tools (assembler `jagasm`, linker `jaglink`, emulator `jagemu` and `jagrun`; Windows 10 or 11,
   x86-64) from https://atari-jaguar.com/beta/emulator/getting-started.html and unpack them.
2. Put this folder next to the `jaguar-tools` folder or inside it. Anywhere else works too: set `JAGTOOLS` to the
   `jaguar-tools` folder or put its `bin` folder on your PATH.
3. Run `build.bat run` (command prompt) or `./build.sh run` (Git Bash). Without `run` the scripts only build.

`jagemu build/start.cof` opens the program in a window with the debugger. `jagrun build/start.cof --frames 300
--shot shot.png` runs it without a window and saves a picture; `jagrun build/start.cof --agent` is a JSON session
for scripts and AI agents.

The build also writes `build/start.lst` (the assembler listing) and `build/start.sym` (the symbols from the
linker). jagrun reads both on its own, so the debugger, `--break gpu:gpu_draw` and the profiler show labels and
source lines. The assembler warns about the hardware bugs it can see in the source (bug 13, late writers, bug 2,
jumps in a delay slot); `--no-errata` turns that off.

On a real console there are two ways:

- **Skunkboard (development cartridge):** send `build/start.cof` with its loader; it runs from RAM at $4000.
- **GameDrive or a burned cartridge:** run `build.bat cart` or `./build.sh cart`. It links the program a second time for the cartridge (code at $802000, variables and stack in RAM at $4000) and writes `build/start.j64`. Copy it to the GameDrive's SD card and start it from the menu; eight coloured boxes bounce, as in the emulator (tested). The console's boot ROM only starts a cartridge whose first 8 KB carry an encrypted boot block; without one the screen stays red with the Jaguar logo. `jagcart --boot` writes the tools' own boot block: a short GPU program that adds up the cartridge and lets the console start only if the sum is right (so a dirty contact gives the red screen instead of a crash), signed with the Atari key published in 2003. No Atari file is needed. `--boot nocheck` skips the sum; `--header FILE` takes another boot block, such as Atari's `UNIV.BIN`.
- **Emulators** (jagemu, jagrun) also start `build/start.j64` without the boot block.

## Where to go next

The tutorial explains every part of `start.s`: https://atari-jaguar.com/beta/learn/
Tested building blocks with measured costs: https://atari-jaguar.com/beta/learn/blocks.html
The rules for real hardware in one page: https://atari-jaguar.com/beta/ai/start.md

Made by Budfolk (https://youtube.com/@budfolk). If this helps your project, a credit is appreciated.
