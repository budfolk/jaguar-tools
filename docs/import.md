# Bringing an existing project over: `jagnew --import`

You have a Jaguar project that builds with a Makefile or a build script (rmac, rln, an m68k gcc). The import moves
the build to the Jaguar tools without rewriting anything: the same commands, with jagasm instead of rmac, jaglink
instead of rln and jagc for C. It then builds the project, compares the result with the old tools byte by byte and
writes a report.

```
python tools\jagnew.py --import path\to\project
cd path\to\project
python jagbuild.py run
```

## What it reads

- **A Makefile** (GNU make): variables (`=`, `:=`, `?=`, `+=`, `override`), `ifeq` / `ifneq` / `ifdef` / `ifndef`
  with `else`, `include`, explicit, pattern (`%.o: %.s`), static pattern and old suffix rules (`.s.o:`), target
  variables (`debug: FLAGS += -g`), `.ONESHELL`, automatic variables (`$@ $< $^ $* $(@F) $(<D)` ...) and the usual
  functions (`patsubst`, `subst`, `wildcard`, `addprefix`, `foreach`, `if`, `call` ...). It lists the commands of the
  target as `make -B -n` would; make itself is not needed. `$(shell ...)` is not run (only `uname -s` and `pwd`).
- **A build script** when there is no Makefile: `build.bat` / `make.bat`, `build.sh`, `build.ps1`; also when a make
  rule calls one (`powershell -File build.ps1`, `sh build.sh`). Variables, `cd` / `pushd`, simple `if` conditions
  and `exit` are followed; arguments with `--arg` (`--arg cart` for `build.bat cart`).
- Variables that the build expects from the environment can be given with `--var NAME=VALUE`. If a variable is used
  as a path prefix (`$(SDK)/inc`) and set nowhere, the import looks for it in the folders above the project and
  says what it took.

## What it writes

| File | What it is |
|---|---|
| `jagbuild.py` | the build with the Jaguar tools: `python jagbuild.py [build\|run\|test\|cart\|compare]`; `cart` writes `jagbuild/NAME.j64` (signed boot block) from the .cof |
| `jagbuild.bat`, `jagbuild.sh` | the same |
| `IMPORT.md` | the report (below) |
| `jagbuild/shipped/` | the files the build overwrites, as they were before the first import |
| `jagbuild/ref/` | the outputs of the old tools (when they were found) |

The steps in `jagbuild.py` are a plain list and can be edited. The Makefile and the sources stay as they are; the
build writes its outputs where the old build wrote them.

How each command is carried over:

| Before | With the Jaguar tools |
|---|---|
| `rmac`, `mac`, `smac` | `jagasm`, same arguments (same bytes as rmac 2.5.2) |
| `rln`, `aln` | `jaglink`, same arguments (same bytes as rln 1.7.7) |
| `gcc -c file.c -o file.o` (any m68k gcc, vbcc) | `jagc` and `jagasm`; files with floating point through an m68k-elf gcc when `JAGGCC` is set (see below); the small C library and multiply/divide helpers are added to the link |
| `cat`, `cp`, `mv`, `bzcat`, `truncate`, `mkdir` | done in Python (also on Windows without a Unix shell) |
| `jcp`, emulators, flashing | left out (`python jagbuild.py run` starts jagemu) |
| anything else (`lyxass`, `jagcrypt`, packers ...) | reported; if its output file is in the folder, the build uses that file as it is |

## The byte comparison

The import builds the project once with the old tools when it finds them: the path the build names, `--ref-tools
DIR`, a `toolchain/bin` or `tools/bin` folder in or above the project, or the PATH. Every output (objects, programs,
ROM images; not listings) is then compared with the build of the Jaguar tools. Program files that were in the folder
before the import (`jagbuild/shipped`) are compared too; they may come from another version of the sources.

C compiled with jagc is not the same code as gcc's: for C files the comparison is the program's behaviour (run it
with `python jagbuild.py test`), not its bytes.

## The report (`IMPORT.md`)

- **Build steps**: each command, what replaces it, and how the old and the new build ended.
- **Byte comparison**: identical outputs, and for each other one the first differing byte.
- **What the Jaguar tools cannot do here**: unsupported commands, errors of jagasm or jaglink, lines of the build
  that were not understood.
- **C sources**: whether jagc takes each file. Floating point: the 68000 has no FPU and soft float costs hundreds of
  cycles per operation, so rewrite such code in fixed point (16.16 in an `int32_t`). If that is not possible, set
  `JAGGCC` to an m68k-elf gcc: the import builds those files with it (as `cbuild.py --with-gcc` does).
- **Hardware traps**: jagasm's warnings for known Tom/Jerry bugs (hardware bug 13, late writers, instructions in a
  delay slot), `b13scan.py`, and `jagrun --audit` over a run of the program.
- **GPU and DSP code against the local RAM**: each `.gpu` / `.dsp` block with its `.org` and size; a block that runs
  past the end of Tom's 4 KB or Jerry's 8 KB is marked.
- **Candidates for jc**: the 68000's time per function over a run (`jagrun --profile`, names from the linker's symbol
  file), the most expensive ones first. Loops over arrays, pixels, sound or maths gain most when they move to Tom as
  jc functions (C calls them with `jc_gpu_call`, see [program-build.md](program-build.md) and `examples/mix.c`).

## Options

```
python tools\jagnew.py --import FOLDER [--target T] [--var NAME=VALUE] [--arg A] [--ref-tools DIR]
                                       [--frames N] [--no-run]
```

| Option | Meaning |
|---|---|
| `--target T` | the make target (default: the Makefile's default goal) |
| `--var NAME=VALUE` | a make or environment variable, also to override the Makefile (`--var DEBUG=1`) |
| `--arg A` | an argument for a build script |
| `--ref-tools DIR` | where the old rmac, rln, gcc are |
| `--frames N` | fields for the profile and the audit (default 300) |
| `--no-run` | no emulator run |

Environment: `JAGTOOLS` (the jaguar-tools folder), `JAGGCC` (an m68k-elf gcc for C with floating point).

## Examples

`examples/import` in the package (`tests/jagimport` in the sources) holds two small test projects: `asmdemo` (rmac and rln with an include folder, a RAM program and
a cartridge image made with `cat` and `truncate`; it contains a hardware bug 13 pattern and a GPU block larger than
4 KB on purpose, so the report has something to show) and `cgame` (startup in rmac, C with gcc, one file with
floating point). `python tools\importcheck.py` imports both and checks the reports.

Tested with free projects: the starter (`build.bat`), public-domain demos with GNU makefiles (pattern rules, target
variables, `include`, `cat` / `bzcat` / `truncate`), an own project whose Makefile calls a PowerShell script, and the
two examples. All outputs of the assembler projects were byte-identical to rmac 2.5.2 and rln 1.7.7 (18 of 18 in five
projects); demos whose GPU code is written for lyxass are reported as needing it.

## Limits

- GNU make features that need a shell (`$(shell ...)`, `!=`) are not run; recursive `$(MAKE) -C dir` is not
  followed yet.
- jagasm reads rmac syntax: JRISC sources for other assemblers (lyxass, tjass) are not translated.
- jaglink reads BSD a.out objects; gcc's ELF objects go through `tools/elf2aout.py` (done for you with `JAGGCC`).
  rln options without effect on the bytes are accepted; `-b` and command files (`-c`) are not.
