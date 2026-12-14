"""Program build with jagcc: jc source -> .s/.h/.map/.jdb -> .cof (loaded at $4000).

Usage: python tools/jcbuild.py SOURCE.jc [--out DIR] [--lib] [--obj X.o ...] [--run [FIELDS]] [--profile N]
       [--rmac] [--meter] [--cart]

  --out      output directory (default: next to the source, subfolder build/)
  --lib      without own start (jc_start); own 68000 code comes in through --obj and calls jc_init, jc_gpu_call ...
  --obj      more object files (a.out) or .s sources to link, e.g. a 68000 main program
  --run      then run it in jagrun and read the result block ('JCOK', r0 Tom, r0 Jerry, runs)
  --profile N  run it in jagrun and evaluate the first N instructions of Tom and Jerry per function and line
             (jagcc profile); report in DIR/NAME_profile.md (--profil is still accepted)

  --meter    measuring build of a program with `frame`: Tom stamps HC/VC at the start of a pass and before
             its wait and sums the cycles; when main returns, the 68000 prints `T,<passes>,<sum>,<r0>` (hex) on the
             Skunkboard console. Evaluate with tools/framecheck.py --log FILE

  --no-frame-local  keep DRAM data in DRAM (default for a program with `frame`: jagcc moves indexed-only DRAM
             tables into Tom's local RAM where the frame budget gains)

  --cart     also write DIR/NAME.j64, a cartridge image with a signed boot block (tools/cofcart.py): starts on a
             real console (GameDrive, MiSTer, burned cartridge) and in the emulators
  --rmac     assemble and link with rmac/rln from $JAGLAB/tools/bin instead (comparison only)

Output in DIR: NAME.cof (program), NAME.sym (names and addresses, read by jagrun on its own), NAME.jdb (functions,
data, source line per address), NAME.map, NAME.h, NAME.s.

Tools: jagcc, jagasm and jaglink (the project's own assembler and linker) from build/ in the compiler folder, or from bin/ next to
this script's folder in a tools package; $JAGCC, $JAGASM, $JAGLINK override. jagrun from build/release, bin/ or $JAGRUN.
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
JAGLAB = Path(os.environ.get("JAGLAB", "jaglab"))
BIN = [COMPILER / "build", HERE.parent / "bin", HERE / "bin"]   # repository build, tools package


def tool(name, env):
    return find([os.environ.get(env)] + [d / (name + e) for d in BIN for e in (".exe", "")], name)


def run(cmd, cwd=None, timeout=600):
    r = subprocess.run([str(c) for c in cmd], cwd=cwd, capture_output=True, text=True, timeout=timeout,
                       encoding="utf-8", errors="replace")
    if r.returncode != 0:
        sys.stderr.write(r.stdout + r.stderr)
        sys.exit(r.returncode or 1)
    return r.stdout


def find(cands, what):
    for c in cands:
        if c and Path(c).exists():
            return Path(c)
    sys.exit(f"{what} not found")


def main():
    ap = argparse.ArgumentParser(description="Build a jc program with jagcc into a .cof")
    ap.add_argument("src")
    ap.add_argument("--out")
    ap.add_argument("--lib", action="store_true")
    ap.add_argument("--obj", nargs="*", default=[])
    ap.add_argument("--run", nargs="?", const=10, type=int)
    ap.add_argument("--profile", "--profil", dest="profil", type=int)
    ap.add_argument("--frames", type=int, default=10)
    ap.add_argument("--rmac", action="store_true")
    ap.add_argument("--meter", action="store_true")
    ap.add_argument("--no-frame-local", action="store_true")
    ap.add_argument("--cart", action="store_true")
    a = ap.parse_args()
    src = Path(a.src).resolve()
    out = Path(a.out).resolve() if a.out else src.parent / "build"
    out.mkdir(parents=True, exist_ok=True)
    jagcc = tool("jagcc", "JAGCC")
    if a.rmac:
        asm = find([JAGLAB / "tools" / "bin" / "rmac.exe"], "rmac")
        link = find([JAGLAB / "tools" / "bin" / "rln.exe"], "rln")
    else:
        asm, link = tool("jagasm", "JAGASM"), tool("jaglink", "JAGLINK")
    base = out / src.stem
    cmd = [jagcc, src, "--build", base] + (["--lib"] if a.lib else []) + (["--frame-meter"] if a.meter else [])
    cmd += ["--no-frame-local"] if a.no_frame_local else []
    sys.stdout.write(run(cmd))
    obj = out / (src.stem + ".o")
    run([asm, "-fb", "-4", "-o", obj, base.with_suffix(".s")])
    cof = base.with_suffix(".cof")
    extra = []
    for o in a.obj:  # assemble .s files here; with --lib they are linked first (their code starts at $4000)
        o = Path(o).resolve()
        if o.suffix.lower() == ".s":
            oo = out / (o.stem + ".o")
            run([asm, "-fb", "-4", "-o", oo, o])
            o = oo
        extra.append(o)
    if a.meter:  # console of the Skunkboard: skunk.s from a Skunkboard library (free licence, not copied into this repository)
        sk = next((Path(c) for c in [os.environ.get("SKUNK_S"), JAGLAB / "vendor" / "inc" / "skunk.s"] if c and Path(c).exists()), None)
        if sk is None:
            sys.exit("--meter needs skunk.s, the console code of the Skunkboard tools (it prints the measured cycles on "
                     "the Jaguar and in jagrun). It is not part of this package: set SKUNK_S to the path of skunk.s from "
                     "your Skunkboard tools. framecheck.py without --meter needs no skunk.s.")
        so = out / "skunk.o"
        run([asm, "-fb", "-4", "-o", so, sk])
        extra.append(so)
    objs = extra + [obj] if a.lib else [obj] + extra
    run([link, "-a", "4000", "x", "x", "-rq", "-w", "-e", "-o", cof] + objs)
    print(f"built: {cof}")
    # local RAM: the 4 KB of Tom and 8 KB of Jerry are the scarce memory of a jc program
    for m in re.finditer(r"^(Tom|Jerry): image \$\w+ to \$\w+ \((\d+) bytes, (\d+) free\)",
                         base.with_suffix(".map").read_text(encoding="utf-8"), re.M):
        used, left = int(m.group(2)), int(m.group(3))
        print(f"{m.group(1)}'s local RAM: {used} of {used + left} bytes used ({100 * used // (used + left)} %), {left} free")
    if a.cart:
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        from cofcart import make_cart
        make_cart(cof)
    # Symbols for jagrun: it reads PROGRAM.sym next to the program by itself (name and hex address per line), so
    # breakpoints, dis and sym work with jc names (functions and data from the .jdb).
    jdb = base.with_suffix(".jdb")
    if jdb.exists():
        seen, lines = set(), []
        for ln in jdb.read_text(encoding="utf-8").splitlines():
            f = ln.split()
            if f and f[0] in ("FUNC", "DATA") and f[1] not in seen:
                seen.add(f[1])
                lines.append(f"{f[1]} {f[3] if f[0] == 'FUNC' else f[2]}")
        # frame budget : first instruction of a pass and of its wait, for breakpoints
        fm = re.search(r"pass starts at \$([0-9A-F]+), waiting starts at \$([0-9A-F]+)",
                       base.with_suffix(".map").read_text(encoding="utf-8"))
        if fm:
            lines += [f"jc_frame_begin {fm.group(1)}", f"jc_frame_wait {fm.group(2)}"]
        # labels jaglink found in the objects (start code, --obj assembler code) that the .jdb does not name
        symf = base.with_suffix(".sym")
        if symf.exists():
            for ln in symf.read_text(encoding="utf-8", errors="replace").splitlines():
                f = ln.split()
                if len(f) == 2 and not ln.startswith(";") and f[0] not in seen:
                    seen.add(f[0])
                    lines.append(ln.strip())
        base.with_suffix(".sym").write_text("\n".join(lines) + "\n", encoding="utf-8")
        print(f"symbols: {base.with_suffix('.sym')} ({len(lines)} names, read by jagrun automatically); "
              f"source lines per address: {jdb}")
    jagrun = None
    if a.run is not None or a.profil:
        jagrun = find([os.environ.get("JAGRUN"), REPO / "build" / "release" / "jagrun.exe", REPO / "build" / "release" / "jagrun"]
                      + [d / ("jagrun" + e) for d in BIN[1:] for e in (".exe", "")], "jagrun")
    if a.profil:
        rep = []
        for flag, name in (("--gpu-trace", "Tom"), ("--dsp-trace", "Jerry")):
            tr = run([jagrun, cof, "--frames", str(a.frames), flag, "-", str(a.profil)], timeout=900)
            r = subprocess.run([str(jagcc), "profile", str(base.with_suffix(".jdb")), "20"], input=tr, capture_output=True,
                               text=True, encoding="utf-8", errors="replace")
            rep.append(f"## {name}\n\n" + (r.stdout if r.returncode == 0 else r.stderr.strip() + "\n"))
        pf = out / (src.stem + "_profile.md")
        pf.write_text(f"# Profile {src.name} (jagrun, {a.frames} fields, first {a.profil} instructions per core)\n\n"
                      + "\n".join(rep), encoding="utf-8")
        sys.stdout.write(pf.read_text(encoding="utf-8"))
    if a.run is not None:
        mp = base.with_suffix(".map").read_text(encoding="utf-8")
        res = re.search(r"(?:Ergebnisblock|Result block) \$([0-9A-F]+)", mp).group(1)
        # with a screen: jc_vlate counts fields whose object list was switched only at or after the first display line
        sym = base.with_suffix(".sym")
        late = re.search(r"^jc_vlate ([0-9A-F]+)$", sym.read_text(encoding="utf-8"), re.M) if sym.exists() else None
        log = run([jagrun, cof, "--frames", str(a.run), "--dev", "8", "--peek", f"{res},16"]
                  + (["--peek", f"{late.group(1)},2"] if late else [])
                  + (["--console"] if a.meter else []), timeout=900)
        if late:
            m = re.search(r"^0*" + late.group(1).lstrip("0") + r": ([0-9A-F]{2}) ([0-9A-F]{2})", log, re.M | re.I)
            n = int(m.group(1) + m.group(2), 16) if m else 0
            log = "\n".join(x for x in log.splitlines() if not (m and x.startswith(m.group(0)))) + "\n"
            log = (f"WARNING: in {n} of {a.run} fields the object list was switched only at or after the first display "
                    "line: the picture started late (see the build report: fewer sprite slots or layers)\n" if n else
                    "object list in time in every field (jc_vlate 0)\n") + log   # the result block stays the last line
        sys.stdout.write(log)


if __name__ == "__main__":
    main()
