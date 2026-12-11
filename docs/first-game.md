# Your first Jaguar game

From nothing to a game that runs in the emulator and on a real console, in about half an hour. You need Windows
10 or 11 and Python 3 (python.org, any 3.x from 3.9 on). Commands run in a terminal in the jaguar-tools folder.

## 1. Make a project

```
python tools\jagnew.py stars
cd stars
build.bat run
```

jagnew writes a small game into `stars\`: catch the falling stars with the ship. `build.bat run` converts the
pictures and sounds, builds the program and starts it in the emulator. The arrow keys are the joypad.

The project:

| File | What it is |
|---|---|
| `game.jc` | the whole game, about 50 lines |
| `assets\ship.png`, `assets\star.png` | 16 x 16 pictures; paint over them with any paint program |
| `assets\blip.wav` | the sound when you catch a star |
| `build.py`, `build.bat`, `build.sh` | the build: `build.bat`, `build.bat run`, `build.bat cart`, `build.bat test` |
| `build\` | everything the build makes (delete it any time) |

## 2. Read the game

Open `game.jc`. The important lines:

```
import "build/assets.jc";                    // the pictures and sounds from assets\, converted
screen scr: 320 x 240 rgb16 sprites 8;      // a 320 x 240 picture with 8 hardware sprites on top
sound mix: 22050 voices 4;                   // Jerry, the sound processor, mixes 4 voices

gpu fn main() -> u32 {                       // runs on Tom, the Jaguar's fast RISC processor
    blit_fill(scr, 38400, $02040204);       // the blitter paints the background once
    frame {                                  // the game loop: once per picture, 60 times a second
        let t = pad(0);                      // joypad 1
        if (t & PAD_LEFT) != 0 && x > 0 { x -= 4; }
        ...
        sprite(0, ship, 16, 16, x, SHIP_Y);  // show the ship; nothing has to be erased
    }
}
```

Sprites are drawn by the Jaguar's Object Processor on top of the picture: you only say where they are. `ship`,
`star` and `blip` are the names of the files in `assets\`. The language is in [language.md](language.md).

## 3. Change something

- Make the ship faster: `x -= 4` and `x += 4` to 6. `build.bat run`.
- A new picture: save a 16 x 16 PNG as `assets\rock.png` (transparent pixels stay transparent). After the next
  build it is the data `rock`: `sprite(7, rock, 16, 16, 100, 50);`.
- A new sound: put `assets\boom.wav` there (any rate, mono or stereo). It becomes `boom` with the length
  `boom_len`: `play(1, boom, boom_len, $10223, 256);`.
- The build tells you how much of the picture time one pass of `frame` needs, from jagcc's simulator:
  `Slowest pass: 1507 cycles with the OP, 0.3 % of the budget`. Below 100 % the game keeps 60 pictures per second;
  the table above that line names the most expensive source line of each pass.

## 4. Run it on a Jaguar

```
build.bat cart
```

writes `build\game.j64`, a 2 MB cartridge image with a signed boot block: copy it to a GameDrive's SD card or load
it in MiSTer's Jaguar core. On a Skunkboard, upload `build\game.cof` with jcp. The emulator starts all of these too:
`bin\jagemu.exe build\game.j64`.

## 5. When something is wrong

- The build prints how much of Tom's 4 KB and Jerry's 8 KB is used. When Tom's RAM is full, make rarely used parts
  `gpu overlay fn` ([language.md](language.md)).
- `python playtest.py` plays the game without a window: a small bot reads the game's data, presses the buttons and
  checks the score. Change it along with your game.
- `build.bat test` runs 300 pictures without a window and saves the last one as `build\shot.png`.
- `bin\jagrun.exe build\game.cof --frames 600 --advise` tells you what slows the game down and what a change
  would gain.
- `bin\jagrun.exe build\game.cof --frames 600 --audit` looks for traps of the real console.
- `bin\jagrun.exe build\game.cof --agent` is a debugger session on the command line (breakpoints with jc names and
  source lines, memory, registers, screenshots), also for AI agents: [agent.md](agent.md).
- The emulator reports the Jaguar's hardware bugs it sees (with `--dev`): the console would hang or draw wrong
  there, even if the emulator copes.

## Why jc, and where C fits

The Jaguar has five processors. The 68000 is the one C compilers know, but it is the slowest and shares the bus
with everything else. Tom and Jerry are 32-bit RISC processors at 26.6 MHz with their own fast RAM; Tom also drives
the blitter. jc is made for them: no C compiler targets them well, and jagcc predicts the cycles of every line.

The same two jobs measured in jagrun (`python tools\speedcheck.py`, `examples\speed.c` with
`examples\speed_gpu.jc`; C as jagc compiles it for the 68000, jc on Tom):

| Job | C on the 68000 | jc on Tom | faster |
|---|---:|---:|---:|
| sum of squares, 1000 values in main memory | 276570 cycles (10.40 ms) | 31216 cycles (1.17 ms) | 8.9 x |
| fill the screen, 320 x 240 x 16 bit | 2071016 cycles (77.88 ms) | 46442 cycles (1.75 ms) | 44.6 x |

One picture at 60 Hz lasts 16.7 ms: in C on the 68000 the screen fill alone takes almost five pictures.

C is still useful for game logic that is not time-critical, or when you bring C code along. `python tools\jagnew.py
stars --lang c` makes the same game with the logic in `main.c` on the 68000; `gfx.jc` sets up the picture, the
sprites and the sound and has small functions that Tom runs for C. C calls them with `jc_gpu_call(JC_GPU_show, ...)`
and waits for the next picture with `jc_wait_field()`. More in [program-build.md](program-build.md).

## Next steps

- `examples\` in the tools folder: `sprites.jc` (8 bouncing sprites), `pad.jc`, `sound.jc` (four voices),
  `jobs.jc` (Tom and Jerry at the same time), `starfall.jc` (a whole small shooter), `hello.c` and `mix.c` (C).
- [language.md](language.md): the language; [language-details.md](language-details.md): what each feature costs.
- [tools.md](tools.md): every command line, including the picture and sound converters `jagimg.py` and `jagsnd.py`.
- `starter\`: the same kind of program written in assembler, for those who want to see every register.
