"""Program build for C on the 68000 with jagc: C sources -> 68000 assembler -> .cof (loaded and started at $4000).
A jc source for Tom and Jerry can be part of the program: C's main() calls its functions.

Usage: python tools/cbuild.py SOURCE.c [MORE.c | MORE.s | GPU.jc ...] [--out DIR] [-I DIR] [-D SYM[=VAL]]
       [--run [FIELDS]] [--name NAME] [--cart]

  SOURCE.c   C sources (jagc) and 68000 assembler sources (jagasm), one of them with main()
  --cart     also write DIR/NAME.j64, a cartridge image with a signed boot block (tools/cofcart.py)
  GPU.jc     at most one jc source (more jc files through `import`): jagcc --build --lib makes the code for Tom and
             Jerry, the 68000 runtime (jc_init, jc_gpu_call, jc_gpu_start, jc_gpu_wait, the same for dsp) and the C
             header DIR/GPU.h with the function addresses (JC_GPU_name, JC_DSP_name) and DRAM data (JC_DRAM_name);
             C includes it with #include "GPU.h" (DIR is on the include path). Call jc_init() once before the first
             call. jc's DRAM data lies at fixed addresses from $100000: the C program (from $4000) must stay below.
  --out      output directory (default: next to the first source, subfolder build/)
  --name     program name (default: the first source's name)
  -I, -D     include directories and macros for jagc and jagasm
  --run      then run it in jagrun for FIELDS fields (default 10) and read the result block: 'JCOK' (4A 43 4F 4B),
             main's return value, 0, runs

What is linked (rt/ next to this script's folder):
  crt0.s     start: interrupts off, stack at $200000, Tom and Jerry stopped, .bss cleared, main() called, result block
  your objects, then libc.c (memcpy, memmove, memset, memcmp, strlen, strcmp, strncmp, strcpy, strchr),
  jagrt32.s (32-bit multiply/divide), jagrt.s (64-bit shifts and divide), crt_end.s (end of .bss)
Headers: rt/include (stdint.h, stddef.h, stdbool.h, limits.h, string.h, jaguar.h with hardware registers).

Output in DIR: NAME.cof (program), NAME.sym (names and addresses, read by jagrun on its own), NAME.s per C source
(readable 68000 assembler with the C source lines as comments) and the objects.

Tools: jagc, jagasm and jaglink from build/ in the compiler folder, or from bin/ next to this script's folder in a
tools package; $JAGC, $JAGASM, $JAGLINK override. jagrun from bin/ or $JAGRUN.
"""
import argparse
import os
import re
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
COMPILER = HERE.parent
REPO = COMPILER.parent
RT = COMPILER / "rt"
BIN = [COMPILER / "build", COMPILER / "bin", HERE / "bin"]   # repository build, tools package
ASM_FLAGS = ["-fb", "-4", "+oall"]


sys.path.insert(0, str(Path(__file__).resolve().parent))


def find(cands, what):
    for c in cands:
        if c and Path(c).exists():
            return Path(c)
    sys.exit(f"{what} not found")


def tool(name, env):
    return find([os.environ.get(env)] + [d / (name + e) for d in BIN for e in (".exe", "")], name)


def run(cmd, cwd=None, timeout=600):
    r = subprocess.run([str(c) for c in cmd], cwd=cwd, capture_output=True, text=True, timeout=timeout,
                       encoding="utf-8", errors="replace")
    if r.returncode != 0:
        sys.stderr.write(r.stdout + r.stderr)
        sys.exit(r.returncode or 1)
    return r.stdout


def show_ram(mapfile):
    """Local RAM of Tom and Jerry in use, from jagcc's address list."""
    for m in re.finditer(r"^(Tom|Jerry): image \$\w+ to \$\w+ \((\d+) bytes, (\d+) free\)",
                         mapfile.read_text(encoding="utf-8"), re.M):
        used, left = int(m.group(2)), int(m.group(3))
        print(f"{m.group(1)}'s local RAM: {used} of {used + left} bytes used ({100 * used // (used + left)} %), {left} free")


def main():
    ap = argparse.ArgumentParser(description="Build a C program for the Jaguar's 68000 with jagc into a .cof")
    ap.add_argument("src", nargs="+")
    ap.add_argument("--out")
    ap.add_argument("--name")
    ap.add_argument("-I", dest="inc", action="append", default=[])
    ap.add_argument("-D", dest="defs", action="append", default=[])
    ap.add_argument("--run", nargs="?", const=10, type=int)
    ap.add_argument("--cart", action="store_true")
    a = ap.parse_args()
    srcs = [Path(s).resolve() for s in a.src]
    out = Path(a.out).resolve() if a.out else srcs[0].parent / "build"
    out.mkdir(parents=True, exist_ok=True)
    name = a.name or srcs[0].stem
    jagc, asm, link = tool("jagc", "JAGC"), tool("jagasm", "JAGASM"), tool("jaglink", "JAGLINK")
    incdirs = [Path(i).resolve() for i in a.inc]
    cdefs = [f"-D{d}" for d in a.defs]
    adefs = [f"-d{d}" for d in a.defs]

    def obj_of(src, stem):
        o = out / (stem + ".o")
        if src.suffix.lower() == ".c":
            s = out / (stem + ".s")
            run([jagc, "-S", "-isystem", RT / "include"] + [f"-I{d}" for d in incdirs] + cdefs + [src, "-o", s])
            run([asm] + ASM_FLAGS + [f"-i{d}" for d in incdirs] + adefs + ["-o", o, s])
        else:
            run([asm] + ASM_FLAGS + [f"-i{d}" for d in incdirs] + adefs + ["-o", o, src])
        return o

    seen = set()
    user = []
    jcs = [s for s in srcs if s.suffix.lower() == ".jc"]
    if len(jcs) > 1:
        sys.exit("cbuild: one jc source per program (more jc files through import)")
    for s in jcs:  # first: C includes the header jagcc writes
        jagcc = tool("jagcc", "JAGCC")
        base = out / s.stem
        run([jagcc, s, "--build", base, "--lib"])
        print(f"jagcc: {s.name} -> {base.with_suffix('.h')} (code for Tom and Jerry, jc_init and jc_*_call, header)")
        o = out / (s.stem + ".o")
        run([asm, "-fb", "-4", "-o", o, base.with_suffix(".s")])
        seen.add(s.stem)
        user.append(o)
    incdirs.append(out)
    for s in srcs:
        if s.suffix.lower() == ".jc":
            continue
        stem = s.stem if s.stem not in seen else f"{s.stem}_{len(seen)}"
        seen.add(stem)
        user.append(obj_of(s, stem))
    rt = {n: obj_of(RT / f, "rt_" + Path(f).stem) for n, f in
          (("crt0", "crt0.s"), ("libc", "libc.c"), ("rt32", "jagrt32.s"), ("rt64", "jagrt.s"), ("end", "crt_end.s"))}
    cof = out / (name + ".cof")
    objs = [rt["crt0"]] + user + [rt["libc"], rt["rt32"], rt["rt64"], rt["end"]]
    run([link, "-a", "4000", "x", "x", "-rq", "-w", "-e", "-o", cof] + objs)
    print(f"built: {cof}")
    for s in jcs:  # local RAM of Tom and Jerry used by the jc functions
        show_ram((out / s.stem).with_suffix(".map"))
    if a.cart:
        from cofcart import make_cart
        make_cart(cof)
    if a.run is not None:
        sym = cof.with_suffix(".sym")
        m = re.search(r"^c_result\s+([0-9A-Fa-f]+)", sym.read_text(encoding="utf-8", errors="replace"), re.M)
        if not m:
            sys.exit(f"c_result not found in {sym}")
        jagrun = find([os.environ.get("JAGRUN"), REPO / "build" / "release" / "jagrun.exe"]
                      + [d / ("jagrun" + e) for d in BIN[1:] for e in (".exe", "")], "jagrun")
        sys.stdout.write(run([jagrun, cof, "--frames", str(a.run), "--dev", "8", "--peek", f"{m.group(1)},16"],
                             timeout=900))


if __name__ == "__main__":
    main()
