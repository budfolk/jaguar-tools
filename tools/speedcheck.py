"""C on the 68000 against jc on Tom: builds examples/speed.c with examples/speed_gpu.jc, runs it in jagrun with
--profile and sums the cycles per function (from its address to the next symbol) for the 68000 and for Tom.

Usage: python tools/speedcheck.py [--md]   (--md prints a Markdown table)
"""
import csv
import os
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
COMP = HERE.parent
OUT = COMP / "build" / "speedcheck"
JOBS = [("sum of squares, 1000 values", "sumsq_c", "sumsq"),
        ("fill the screen, 320 x 240 x 16 bit", "clear_c", "clear")]


def tool(name):
    p = os.environ.get(name.upper())
    if p:
        return p
    for d in (COMP / "build", COMP / "build" / "pkg" / "emu", COMP / "bin"):
        for e in (".exe", ""):
            if (d / f"{name}{e}").is_file():
                return str(d / f"{name}{e}")
    sys.exit(f"speedcheck: {name} not found")


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ, JAGRUN=tool("jagrun"))
    r = subprocess.run([sys.executable, str(HERE / "cbuild.py"), str(COMP / "examples" / "speed.c"),
                        str(COMP / "examples" / "speed_gpu.jc"), "--out", str(OUT), "--run", "60"],
                       capture_output=True, text=True, env=env)
    if r.returncode or "4A 43 4F 4B 00 00 00 00" not in r.stdout:
        sys.exit("speedcheck: build or run failed\n" + r.stdout[-800:] + r.stderr[-800:])
    syms = {}
    for ln in (OUT / "speed.sym").read_text(encoding="utf-8").splitlines():
        f = ln.split()
        if len(f) == 2 and not ln.startswith(";"):
            syms[f[0]] = int(f[1], 16)
    prof = OUT / "speed_profile.csv"
    subprocess.run([tool("jagrun"), str(OUT / "speed.cof"), "--frames", "60", "--profile", str(prof)],
                   capture_output=True, text=True)
    rows = list(csv.DictReader(prof.open(encoding="utf-8")))

    def cycles(proc, name):
        a = syms[name]
        # up to the next symbol that is not a local label of this function (NAME_L3, .L1)
        nxt = min((v for k, v in syms.items() if v > a and not k.startswith(name + "_") and not k.startswith(".")),
                  default=a + 0x1000)
        return sum(int(x["ticks"]) for x in rows if x["proc"] == proc and x["pc"] != "STOP" and
                   a <= int(x["pc"], 16) < nxt)
    md = "--md" in sys.argv
    if md:
        print("| Job | C on the 68000 | jc on Tom | faster |\n|---|---:|---:|---:|")
    for what, cf, jf in JOBS:
        c, j = cycles("68000", cf), cycles("GPU", jf)
        ms = lambda t: t / 26_590.906  # noqa: E731
        if md:
            print(f"| {what} | {c} cycles ({ms(c):.2f} ms) | {j} cycles ({ms(j):.2f} ms) | {c / j:.1f} x |")
        else:
            print(f"speedcheck: {what}: C {c} cycles ({ms(c):.2f} ms), jc on Tom {j} ({ms(j):.2f} ms), "
                  f"{c / j:.1f} times faster")


if __name__ == "__main__":
    main()
