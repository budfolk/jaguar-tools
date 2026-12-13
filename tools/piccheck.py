"""Picture check of the examples in jagrun (E153): builds each program, runs N fields, takes a screenshot and looks
for dotted fills (colour and black alternating over at least 6 pixels of a line).

Reason: blit_span with the colour from a variable set only every second pixel (jagcc overwrote the low half of the
colour). jagemu showed this correctly, but no check looked at the picture; the build reported JCOK.

Usage: python tools/piccheck.py [--jagrun PATH]   (otherwise JAGRUN, bin/jagrun in the package or build/pkg/emu/jagrun.exe)
"""
import argparse, os, subprocess, sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
COMP = HERE.parent
sys.path.insert(0, str(HERE))
from jagimg import read_png  # noqa: E402

# (source, fields, at least this many pixels of this colour in the picture)
PROGS = [("examples/starfall.jc", 120, None)]
RUN = 6  # this many alternating pixels count as dotted
ROWS = 4  # only this many such lines on top of each other make a fill (the font has at most 3)


def dotted(rows):
    """List (x, y, colour) of the dotted fills: alternation in ROWS lines on top of each other at the same place."""
    line = dotted_rows(rows)
    at = {(x, y) for x, y, _ in line}
    return [(x, y, c) for x, y, c in line if all((x, y + k) in at for k in range(1, ROWS))]


def dotted_rows(rows):
    """List (x, y, colour) of the dotted places per line."""
    hits = []
    for y, row in enumerate(rows):
        px = [p[:3] for p in row]
        x = 0
        while x + RUN <= len(px):
            c = px[x]
            if c != (0, 0, 0) and all(px[x + k] == (c if k % 2 == 0 else (0, 0, 0)) for k in range(RUN)):
                hits.append((x, y, c))
                x += RUN
            else:
                x += 1
    return hits


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--jagrun")
    a = ap.parse_args()
    jr = a.jagrun or os.environ.get("JAGRUN")
    if not jr:  # in the package bin/ next to tools/, in the repo the package build
        for c in (COMP / "bin" / "jagrun.exe", COMP / "bin" / "jagrun", COMP / "build" / "pkg" / "emu" / "jagrun.exe"):
            if c.exists():
                jr = str(c)
                break
    if not jr:
        sys.exit("piccheck: jagrun not found (--jagrun PATH or JAGRUN)")
    out = COMP / "build" / "piccheck"
    out.mkdir(parents=True, exist_ok=True)
    bad = 0
    for src, fields, _ in PROGS:
        name = Path(src).stem
        r = subprocess.run([sys.executable, str(HERE / "jcbuild.py"), str(COMP / src), "--out", str(out / name)],
                           capture_output=True, text=True)
        if r.returncode != 0:
            print(r.stdout + r.stderr)
            print(f"piccheck {name}: build FAILED")
            bad += 1
            continue
        shot = out / f"{name}.png"
        r = subprocess.run([jr, str(out / name / f"{name}.cof"), "--frames", str(fields), "--shot", str(shot)],
                           capture_output=True, text=True)
        if r.returncode != 0 or not shot.exists():
            print(r.stdout + r.stderr)
            print(f"piccheck {name}: jagrun FAILED")
            bad += 1
            continue
        _, _, rows = read_png(shot)
        hits = dotted(rows)
        if hits:
            bad += 1
            x, y, c = hits[0]
            print(f"piccheck {name}: DOTTED, {len(hits)} places, first at x {x} y {y} colour {c}")
        else:
            print(f"piccheck {name}: solid")
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
