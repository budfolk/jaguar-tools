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
<https://atari-jaguar.com/tools/>. The source of the emulator is not in this repository.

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

## Working with an AI agent

Coding agents (Claude Code, Cursor, Copilot and others) can read everything about the Jaguar and these tools at
<https://atari-jaguar.com/ai/>: start with `/llms.txt` or `/ai/start.md`. For agents that read skills there is one
skill folder with a `SKILL.md`: <https://atari-jaguar.com/ai/atari-jaguar-dev-skill.zip>. Unpack it into the agent's
skills folder (for Claude Code `~/.claude/skills/`). `jagrun PROGRAM --agent` gives the agent a JSON session with the
emulator, `jagrun PROGRAM --advise` says what slows a program down.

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

Support is not promised. Bug reports and corrections are welcome, best with the smallest program that shows the problem.
