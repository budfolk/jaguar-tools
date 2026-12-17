"""Frame budget of a jc program: prediction of jagcc against jagrun.

Usage: python tools/framecheck.py SOURCE.jc [--out DIR] [--jagrun PATH] [--passes N]
       python tools/framecheck.py SOURCE.jc --meter [--log JAGUAR.log] [--frames N]

Builds the program with jcbuild.py, reads the frame budget from NAME.map (cycles per pass of `frame`, with the
Object Processor's share of the bus) and measures the same passes in jagrun: breakpoints at the first instruction
of a pass and at the first instruction of its wait (addresses from the map), cycles from the tick counter of the
agent mode. Goal: deviation within 5 %. The first two passes in jagrun include start-up effects and are shown but
not judged.

With --meter the measuring build is used (jcbuild.py --meter, output in DIR/meter): the program stamps HC/VC
itself and prints `T,<passes>,<sum of cycles>,<r0>` when main returns, so the same program can run on the console
(RAM load with the Skunkboard, console log). The table then shows the mean cycles per pass: predicted, jagrun and,
with --log, the Jaguar. The stamps measure from the first stamp to the second: compared with the breakpoints the
read of the field counter is missing and the second stamp's load is added (about 10 cycles together); passes longer
than one field cannot be measured this way. The program must leave `frame` with `break` and return.
"""
import argparse
import json
import os
import re
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
TOL = 5.0


def main():
    ap = argparse.ArgumentParser(description="Frame budget: jagcc prediction against jagrun")
    ap.add_argument("src")
    ap.add_argument("--out")
    ap.add_argument("--jagrun")
    ap.add_argument("--passes", type=int, default=8)
    ap.add_argument("--meter", action="store_true")
    ap.add_argument("--no-frame-local", action="store_true", help="passed to jcbuild.py")
    ap.add_argument("--log", help="console log of the measuring build from the Jaguar")
    ap.add_argument("--frames", type=int, default=600, help="fields to run in jagrun with --meter (default 600)")
    a = ap.parse_args()
    src = Path(a.src).resolve()
    out = Path(a.out).resolve() if a.out else src.parent / "build"
    if a.meter:
        out = out / "meter"
    r = subprocess.run([sys.executable, str(HERE / "jcbuild.py"), str(src), "--out", str(out)] + (["--meter"] if a.meter else [])
                       + (["--no-frame-local"] if a.no_frame_local else []),
                       capture_output=True, text=True)
    if r.returncode:
        sys.exit(r.stdout + r.stderr)
    mp = (out / (src.stem + ".map")).read_text(encoding="utf-8")
    m = re.search(r"pass starts at \$([0-9A-F]+), waiting starts at \$([0-9A-F]+)", mp)
    if not m:
        sys.exit(f"{src.name}: no frame budget in the map (no `frame` in main)")
    begin, wait = m.group(1), m.group(2)
    pred = [float(x.split("|")[3]) for x in mp.splitlines() if re.match(r"\| \d+ \|", x)]
    if not pred:
        sys.exit(f"{src.name}: jagcc predicts no pass of this frame loop; measure it: jagrun PROGRAM.cof --frames 600 --advise")
    jagrun = a.jagrun or os.environ.get("JAGRUN")
    for c in (REPO / "build" / "release" / "jagrun.exe", REPO / "build" / "release" / "jagrun", HERE.parent / "bin" / "jagrun.exe", HERE.parent / "bin" / "jagrun"):
        if not jagrun and c.exists():
            jagrun = str(c)
    if not jagrun or not Path(jagrun).exists():
        sys.exit("jagrun not found (--jagrun or JAGRUN)")
    if a.meter:
        def tline(text):
            t = re.search(r"^T,([0-9A-F]+),([0-9A-F]+),([0-9A-F]+)", text, re.M)
            return (int(t.group(1), 16), int(t.group(2), 16), int(t.group(3), 16)) if t else None
        res = subprocess.run([jagrun, str(out / (src.stem + ".cof")), "--frames", str(a.frames), "--console"],
                             capture_output=True, text=True, timeout=900)
        em = tline(res.stdout)
        if not em:
            sys.exit(f"no T line from jagrun after {a.frames} fields (does main return?)")
        pm = sum(pred[2:]) / len(pred[2:]) if len(pred) > 2 else pred[0]
        print("| Source | Passes | Cycles per pass | Against the prediction % | r0 |\n|---|---:|---:|---:|---:|")
        print(f"| predicted (with the OP, passes 3 to {len(pred)}) | | {pm:.0f} | | |")
        print(f"| jagrun | {em[0]} | {em[1] / em[0]:.0f} | {(pm - em[1] / em[0]) / (em[1] / em[0]) * 100:+.1f} | ${em[2]:X} |")
        if a.log:
            jm = tline(Path(a.log).read_text(encoding="utf-8", errors="replace"))
            if not jm:
                sys.exit(f"no T line in {a.log}")
            print(f"| Jaguar | {jm[0]} | {jm[1] / jm[0]:.0f} | {(pm - jm[1] / jm[0]) / (jm[1] / jm[0]) * 100:+.1f} | ${jm[2]:X} |")
            print(f"\njagrun against the Jaguar: {(em[1] / em[0] - jm[1] / jm[0]) / (jm[1] / jm[0]) * 100:+.1f} %"
                  f"{'' if jm[2] == em[2] and jm[0] == em[0] else '  (passes or r0 differ!)'}")
        print(f"\ncof for the console: {out / (src.stem + '.cof')}\njagrun: {jagrun}")
        return
    cmds = f"break gpu {begin}\nbreak gpu {wait}\n" + "continue\n" * (2 * a.passes)
    res = subprocess.run([jagrun, str(out / (src.stem + ".cof")), "--agent"], input=cmds, capture_output=True, text=True, timeout=900)
    t0, meas = None, []
    for line in res.stdout.splitlines():
        try:
            j = json.loads(line)
        except ValueError:
            continue
        if j.get("reason") != "breakpoint":
            continue
        pc = j["stop_pc"].upper()
        if pc == begin:
            t0 = j["tick"]
        elif pc == wait and t0 is not None:
            meas.append(j["tick"] - t0)
            t0 = None
    print("| Pass | predicted (with the OP) | jagrun | Dev. % |\n|---:|---:|---:|---:|")
    ok = bool(meas)
    for k, mc in enumerate(meas):
        if k >= len(pred):
            break
        dev = (pred[k] - mc) / mc * 100.0
        if k >= 2 and abs(dev) > TOL:
            ok = False
        print(f"| {k + 1} | {pred[k]:.0f} | {mc} | {dev:+.1f} |")
    print(f"\n{'within' if ok else 'NOT within'} ±{TOL:g} % from pass 3 on. jagrun: {jagrun}")
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
