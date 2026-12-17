# Changes

What changed in each version of the tools package, newest first. Every program shows its version with `--version`; `jagrun --check-update` tells whether a newer package exists.

## 20261217-1602

- New download: JagEmu for macOS, the emulator with its window as an app of its own, for macOS 13 or newer. Tested on an Intel Mac with macOS 13, not yet on Apple silicon.
- Fixed: the Python tools, `jagnew.py` first of all, stopped with Python 3.9, the version Apple ships. They now run with Python 3.9 and newer.
- Fixed: `starter/build.sh` did not find the tools on macOS and Linux. Without the emulator window, `run` plays 300 fields in jagrun and saves the last picture.
- Emulator: a missing sound device no longer slows it down, and the sound comes back by itself.
- Emulator: `--exact` and `--super` apply to that start only and are no longer saved.

## 20261217-1224

- The emulator and jagrun play Jaguar CD images (`.cue`, `.cdi`), without a CD BIOS. All 22 images tested start. Changing discs while a game runs and the saved games of CD titles do not work yet.
- New in the emulator window: hold K, or the left shoulder button of a gamepad, to see the Jaguar keypad with the functions the current game uses, and choose a key there.
- The emulator and jagrun are faster in Super Fast mode: about 20 % on average over 91 programs, up to twice as fast in single CD games.
- Advisor: it now warns when its count of pictures per second looks wrong, for standing pictures and for games that draw into the picture on screen, and says how to get the exact number with `--frame-counter`.
- Advisor: when one processor sets the frame rate, its hints come first, and hints for the others no longer promise a gain.
- Programs with a 3D camera now carry the frame loop marker in their symbol file, so the Advisor counts their pictures per second correctly. Rebuild the program once.
- jagemu.exe has its own icon.
- First preview version of the emulator for Android (20261217-0910), as a download of its own: cartridge games and CD images, touch buttons or a gamepad. This build has not been tried on a phone yet; reports are welcome.

## 20261216-0938

- Fixed: the emulator ignored SINGLE_STEP and SINGLE_GO in G_CTRL and D_CTRL. Games that pause the GPU this way and let the 68000 resume it hung with a black screen.
- The emulator and jagrun are faster: 4 to 26 % in Super Fast mode, 28 to 40 % in exact mode (measured on Windows with nine and five games).
- G_CTRL and D_CTRL: bit 3 now reads whether the processor is stopped, bit 4 always reads 0.
- The emulator window shows a short start screen; a click or key skips it.

## 20261216-0006

- Emulator: games that test the cartridge speed at start now get 5 cycle ROM access with the default cartridge setting, like on the MiSTer core. `--cart gd` keeps the strict 10 cycles of a GameDrive or retail cartridge.
- `jagrun --dev` reports ROM reads faster than the cartridge header asks for, because they return wrong data on a GameDrive or retail cartridge.
- Fixed: the agent command `hw video` always showed MEMCON1 and MEMCON2 as 0.
- 3D camera: new option `ahead`. Jerry computes the next picture while Tom draws the current one. The `street.jc` example runs at about 14 instead of 10 pictures per second with music on the console. Every picture appears one step later, and the polygon list takes twice the memory.
- Longs that Jerry writes to main memory inside loops are faster again and stay safe: jagcc writes them as two words, which needs no read back.

## 20261215-2043

- Fixed: longs that Jerry writes to main memory or to Tom's RAM could arrive damaged on a real console, with the upper half in both halves, depending on the code around the write. In 3D scenes models jumped. Emulators do not show it. **Please rebuild programs that use Jerry.** Older packages are affected too.
- Fixed: a loop around `mac()` could end after its first pass.
- The safe write costs time: the `street.jc` example now runs at about 9 pictures per second with music on the console (10.6 before).
- The simulator in jagcc reports Jerry writes that lack the safe read.
- Emulator and jagrun: Super Fast mode is faster.
- Fixed: in Super Fast mode the GPU could stay asleep when the blitter stopped on a collision.

## 20261215-1747

- 3D camera: textured models. `camera ... textures W` draws OBJ models with pictures; `jagobj.py` reads texture coordinates and PNG files and puts several models into one texture table. New example: `street.jc`.
- Sound and music now work next to the 3D camera. Jerry mixes between small portions of the geometry; the build warns when the sound settings leave too little time.
- New: `dsp overlay fn`. Jerry can load rarely used functions from DRAM too. The camera now uses about 3 KB of his RAM instead of 7.8 KB.
- jagcc: the message for Jerry reading the cartridge no longer says that the console hangs. It is a precaution: such reads failed in one port, other programs do it without trouble.
- In the emulator, blits with SRCSHADE follow the console in more cases: the colour compare in phrase mode looks at the brightened pixel, and SRCSHADE without Z buffering adds the increment or the destination data register as measured.

## 20261214-1602

- Display: the 68000 now writes the object list right after the last display line and switches to it just before the picture starts. The list is ready in time even with many sprites or layers (about 36000 instead of 12700 cycles), and Tom's pass starts only when the list is written.
- Joypads are read before Tom's pass starts, so a pass sees this field's buttons and the 68000 no longer slows Tom's blitter.
- The build warns when the object list could still be late and suggests fewer sprite slots or layers; `jcbuild --run` reports fields with a late list.
- In the emulator, `--audit` no longer reports "picture off centre" for objects the object processor does not draw (height 0, below the display), such as the idle half of a double-buffered object list.
- In the emulator, the centring check and `--dump-hw` now give scaled objects with their on-screen width (source width times HSCALE).

## 20261214-1347

- Music: a song with `loop` now jumps back to the right event. It used to jump into the instrument headers; this also affected .mod files and the example song.
- .jmt: `C#4` is a note; `#` starts a comment only at the start of a line or after a space.
- Frame budget: the prediction now includes the 68000 writing the object list in the vertical blank and Tom waiting for the Object Processor in display lines. For a game with two layers it now lies within 5 to 16 % of jagrun, instead of 45 to 52 % below.
- jaglink accepts duplicate global symbols as rln does: the first definition wins, with a warning when the values differ. `--meter` explains how to provide skunk.s.

## 20261214-1236

- jagcc costs blits into the CLUT and the line buffer as measured on the console: 7.15 cycles per phrase in, 11.24 out, transparent copies 15.3.
- jagcc reports a blit to CLUT + $8000, and a blit into or out of the line buffer while the display runs, as build errors.
- `blit_copy` and `blit_fill` use Tom's write mirror only for Tom's RAM, so a palette loaded by blit now arrives.
- In the emulator, blitter copies into the line buffer and the CLUT cost what they cost on the console (like Tom's RAM), within 1 % of the measurements.
- In the emulator, a blit into the line buffer that the video is putting out is lost, as on the console; a blit to CLUT + $8000 runs but writes nothing.
- `--audit` and developer mode warn about blits into or out of the displayed line buffer, blits to CLUT + $8000, and colour-key copies without DSTEN in phrase mode.

## 20261214-1213

- New built-in 3D camera: `camera` with `cam_look`, `cam_model`, `cam_floor`, `cam_light` and `cam_draw`. Jerry transforms with the MAC chain, clips at the near plane and sorts by depth; Tom draws.
- `jagobj.py` converts OBJ models with their .mtl colours to jc tables. New example `village.jc` with own models: 11 objects, 142 faces, 20 frames per second.
- `cam3dcheck.py` compares 3D pictures from jagrun pixel by pixel with a reference model.
- Fixed `for i in 0..n` with a signed bound loaded from memory; overlays now share one loader.

## 20261214-1104

- Scrolling background layers: `layer` shows an image larger than the screen that wraps in x and y; `tilemap` keeps a ring buffer and redraws only the tile columns and rows that scroll into view. Two layers give parallax.
- `sprites N sorted` with `sprite_sort()` draws lower sprites in front; `screen_buffer(0)` hides the frame buffer for a game section after a title screen.
- The build report and `--advise` show each layer's Object Processor time per line and the blitter cost of a new tile column and row.
- New tools: `jagmap.py` cuts a level picture into tiles and a map; `scrollcheck.py` checks the scroll example pixel by pixel against a model. New example `scroll.jc`.

## 20261214-0858

- New: music player on Jerry next to the sound effect voices: `sound NAME: RATE voices N music M;` and `music_play`, `music_stop`, `music_tempo`, `music_volume`, `music_loop`, `music_playing` from jc.
- New tool `jagmusic.py`: songs in a small text format (instruments from simple waves with envelopes) or ProTracker modules (4 to 8 channels, common effects) to a jc table; `--wav` lets you listen before building.
- The build report counts the music player in Jerry's shared mixer budget; `musiccheck.py` compares jagrun's audio with the player model sample by sample.
- New example `music.jc` with an original four-voice song.

## 20261214-0750

- New: `jagnew.py --import FOLDER` moves an existing project with a Makefile or build script (rmac, rln, an m68k gcc) to these tools without rewriting it. It writes `jagbuild.py`, compares every output byte by byte with the old tools and writes a report.
- The import report lists floating point in C (fixed-point hint, or gcc for that file), known hardware bugs, GPU/DSP code larger than the local RAM, and the 68000 functions that cost the most time as candidates for jc.
- jagasm: `clr` on an address register now gives the same bytes as rmac (`suba An,An`) instead of an invalid instruction.
- Docs: `docs/import.md`; two test projects for the import.

## 20261214-0041

- jc: `text()`, `num()` and `hex()` draw with a built-in 6 x 8 font; string literals `"..."` in jc programs.
- jc: `eeprom_read()`, `eeprom_write()` and `eeprom_busy()` save up to 64 words in the cartridge EEPROM; only changed words are written back.
- jc: `sprite_clut()` for 1, 2, 4 and 8-bit sprites through the colour table, `palette()`, and scaled sprites with `sprites N scaled` and `sprite_scale()`.
- New examples `text.jc`, `eeprom.jc` and `sprite_kinds.jc`; the starfall example shows its score with `num()`.

## 20261213-2347

- jc: triangles and convex quads on Tom, flat, Gouraud-shaded and textured (`tri`, `quad`, `tri_gouraud`, `quad_gouraud`, `tri_tex`, `quad_tex`). New example `cube.jc`.

## 20261213-2211

- Emulator: starts on systems without Direct3D 12 or Vulkan, for example Windows in a virtual machine. It then uses a simpler renderer (Direct3D 11, OpenGL or software). `--renderer gpu|sdl` chooses by hand.

## 20261213-1943

- Emulator: opens raw Skunkboard `.bin` files without a cartridge header and starts them at $802000.

## 20261213-1509

- budboot: a free boot ROM under the MIT license, written from observed behaviour. Source included.
- Emulator: `--ignore-signature`, a clear message for unsigned cartridges when starting through a boot ROM, boot ROM choice in the window.
- Emulator: timing refined from new measurements on real hardware (blitter shading, 24-bit modes, Gouraud and Z at 8 and 32 bits per pixel).

## 20261213-0219

- jagc: copies of `double` and `long double`, structure results like gcc.
- jagc: floating point is rejected with a clear message; fixed point is faster on the Jaguar. `cbuild --with-gcc` remains as a way out.
- jagasm: object list alignment and `F_OPLINK` like rmac. jaglink checks its input objects.
- jagcc: `blit_span` with a colour from a variable drew only every second pixel; fixed. A size error lists the largest functions.
- jagrun: `--dev` always prints a summary, `--advise` warns about a wrong frame counter.

## 20261212-2345

- jagasm: `//` comments and shifted section labels like rmac 2.5.2.
- Emulator: CD audio through Jerry, cartridge and CD at the same time, CD+G subcode.
- Working with AI agents: `llms.txt`, `jagrun --agent` and `--advise`.
- Linux build with libstdc++ fixed. The update check reads the new site address.

## 20261211-1853

- First release of the source code on GitHub: jagcc, jagc, jagasm, jaglink, jagcart.
- Start-up code without `clr.l` on hardware registers, local RAM use in the build output, `jagnote.py` and `playtest.py`.
- `--advise` counts the passes of a jc program's frame loop.

## 20261211-0842

- Packages for Linux (Intel/AMD and ARM) and macOS (Apple silicon and Intel).
- C for the 68000 in the package: `cbuild.py` with start-up code and a small C library; jc and C in one program.
- Image and sound converters, the project skeleton `jagnew`, a beginner's guide.

## Earlier

- First downloadable packages with the emulator, `jagrun` and the jc compiler.
