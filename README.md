# Jaguar tools

Compilers, an assembler, a linker and a cartridge builder for the **Atari Jaguar**, from
[Budfolk's Atari Jaguar Almanac](https://atari-jaguar.com/). Plain C++20 without dependencies.

| Program | What it does |
|---|---|
| `jagcc` | compiles **jc**, a small language for the Jaguar's GPU (Tom) and DSP (Jerry), and predicts the cycles |
| `jagc` | compiles C for the 68000 |
| `jagasm` | assembler for the 68000, GPU and DSP, with the same command line and the same bytes as rmac 2.5.2 |
| `jaglink` | linker, command line like rln |
| `jagcart` | cartridge images, with a signed boot block |

The cycle model behind `jagcc` is calibrated with measurements on a real console. An independent fan project, not
affiliated with Atari. Written with AI assistance.

## Just use it

Ready-made packages for Windows, Linux and macOS, together with the emulator:
<https://atari-jaguar.com/tools/>. The source of the emulator is not in this repository yet; it will follow once its code is ready.

## Build

CMake 3.24 or newer and a C++20 compiler (developed with Clang):

```
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build
```

## First program

Python 3 and the programs in `build/` are enough to build a game; to run it, set the environment variable `JAGRUN` to
the `jagrun` of the downloaded package.

```
python tools/jagnew.py mygame
```

The walk-through is [docs/first-game.md](docs/first-game.md), the language is in [docs/language.md](docs/language.md).

An existing project with a Makefile or build script (rmac, rln, an m68k gcc) moves over with
`python tools/jagnew.py --import FOLDER`: the same build with these tools, a byte comparison with the old tools and a
report ([docs/import.md](docs/import.md)).

## Working with an AI agent

Coding agents (Claude Code, Cursor, Copilot and others) can read everything about the Jaguar and these tools at
<https://atari-jaguar.com/ai/>: start with `/llms.txt` or `/ai/start.md`. `jagrun PROGRAM --agent` gives the agent a JSON session with the
emulator, `jagrun PROGRAM --advise` says what slows a program down. The tools are updated often: an agent should run `jagrun --check-update` at the start of a session and tell the user
when a newer version is available.

## Starting with your own boot ROM

The emulator in the packages (jagemu, jagrun) starts programs without a boot ROM, with its own start code; no Atari
boot ROM is included. If you have your own boot ROM image, cartridges can start through it:

- Command line: `jagemu --bios FILE cartridge.j64` (also `jagrun --bios FILE ...`).
- Menu: File > Boot ROM > "Choose boot ROM file ..." and "Start cartridges with the boot ROM" (saved in
  `jagemu.ini`, section `[boot]`).

The boot ROM only starts cartridges; COF and ABS programs start without it.

Free boot ROM: `rt/boot/budboot.s` (MIT) is a boot ROM written only from observed behaviour, with no Atari code. The
emulator has it built in: `--bios budboot` (or `boot.rom=budboot` in the ini) starts cartridges through a real boot
path without Atari's ROM. With `boot.check=signature` it verifies the cartridge's signed boot block like a console;
for this it contains the console's public key, which is present in every Jaguar. The default `boot.check=any` starts
every cartridge. Build: `jagasm -fr budboot.s -o budboot.bin`, then pad to 128 KB with $FF.

Red screen: a real Jaguar's boot ROM checks the signed boot block at the start of the cartridge and shows a red
screen if it is missing or not signed with the console key. The emulator does the same with your boot ROM and says
why ("cartridge not signed ..."). Remedies: start without the boot ROM, give the cartridge a valid boot block
(`jagcart --boot`), or skip the check with `--ignore-signature` (together with `--bios`) or File > Boot ROM > "Ignore
cartridge signature" (off by default). An unsigned cartridge then passes the check; neither the boot ROM file nor the
cartridge file is changed. On a real console the same cartridge still shows the red screen.

## Folders

| Folder | Contents |
|---|---|
| `src/` | jagcc; `src/c68` jagc, `src/asm` jagasm, `src/link` jaglink, `src/cart` jagcart |
| `rt/`, `lib/` | start code, small C library and headers for programs |
| `tools/` | Python helpers: new project, build scripts, picture and sound conversion, checks |
| `examples/`, `starter/`, `templates/` | programs to learn from and start with |
| `editor/` | syntax colours for VS Code |
| `tests/` | the self test (`jccheck`) and its programs |

## License

The tools are under the [MIT license](LICENSE): free for everything, with the copyright notice kept. Code that ends up
in a game (`rt/`, `lib/`, examples, generated code) is under MIT-0 and needs no credit:
[LICENSE-games.md](LICENSE-games.md).

The emulator programs in the downloaded packages (jagemu, jagrun) are free of charge for any purpose, also for
commercial games, and may be passed on only unchanged; their source will follow later. Each package lists all terms in
its `LICENSE.md`.

Support is not promised. Bug reports and corrections are welcome, best with the smallest program that shows the problem.
