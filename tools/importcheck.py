"""Checks tools/jagimport.py: the make reader on small makefiles, then the import of the test projects in
tests/jagimport (copied to a temporary folder): build, byte comparison with rmac/rln when they are there ($JAGREF or
--ref DIR), the report (hardware bug 13, GPU block over 4 KB, floating point in C, the hottest 68000 routine) and the
result of the program in jagrun.

Usage: python tools/importcheck.py [--ref DIR] [--gcc GCC]   (gcc: $JAGGCC, an m68k-elf gcc for the float file)
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import jagimport  # noqa: E402

ok = bad = 0
WANT_ASM = "FF CD FF 38"  # 200 x sum_table, computed in Python


def check(cond, what):
    global ok, bad
    if cond:
        ok += 1
    else:
        bad += 1
        print("FAILED:", what)


def make_cases(tmp):
    """the make reader against hand-written expectations"""
    cases = [
        ("""A = x
B := $(A) y
A = z
C ?= c
C ?= d
D = 1
D += 2
SRC = a.c b.c
OBJ = $(SRC:.c=.o) $(patsubst %.c,%.s,$(SRC))
ifeq ($(D),1 2)
E = yes
else
E = no
endif
ifdef UNSET
F = 1
endif
all:
\techo $(B) $(A) $(C) $(D) $(OBJ) $(E) $(F)!
""", "all", ["echo x y z c 1 2 a.o b.o a.s b.s yes !"]),
        ("""FLAGS = -a
debug: FLAGS += -g
all: prog
debug: prog
prog: m.o
\tlink $(FLAGS) -o $@ $^
%.o: %.s
\tasm $(FLAGS) $< -o $@
""", "debug", ["asm -a -g m.s -o m.o", "link -a -g -o prog m.o"]),
        ("""OBJS = a.o b.o
all: $(OBJS)
$(OBJS): %.o: %.s
\tas $< -o $@ # $*
""", None, ["as a.s -o a.o", "as b.s -o b.o"]),
        (""".s.o:
\tasm $<
x: y.o
\t@cd sub && tool $(@F) $(<D)
""", "x", ["asm y.s", "tool x ."]),
    ]
    for i, (mk, goal, want) in enumerate(cases):
        d = tmp / f"mk{i}"
        d.mkdir()
        (d / "Makefile").write_text(mk, encoding="utf-8")
        for f in ("m.s", "a.s", "b.s", "y.s"):
            (d / f).write_text("", encoding="utf-8")
        m = jagimport.Make(d / "Makefile", {}, {})
        _, cmds = m.plan(goal)
        got = []
        for c in cmds:
            for cwd, argv, red, t in jagimport.split_recipe(c, d, c["oneshell"]):
                got.append(" ".join(argv))
        check(got == want, f"make case {i}: {got} != {want}")


def run_import(folder, extra, env):
    r = subprocess.run([sys.executable, str(HERE / "jagimport.py"), str(folder), "--frames", "60"] + extra,
                       capture_output=True, text=True, env=env, encoding="utf-8", errors="replace", timeout=1800)
    rep = (folder / "IMPORT.md").read_text(encoding="utf-8") if (folder / "IMPORT.md").exists() else ""
    return r.returncode, r.stdout + r.stderr, rep


def peek(prog, sym, env):
    own = Path(prog).parent / "jagbuild" / "sym" / (Path(prog).name + ".sym")
    s = (own if own.exists() else Path(prog).with_suffix(".sym")).read_text(encoding="utf-8", errors="replace")
    m = re.search(rf"^{sym}\s+([0-9A-Fa-f]+)", s, re.M)
    r = subprocess.run([jagimport.jag_tool("jagrun"), str(prog), "--frames", "20", "--peek", f"{m.group(1)},8"],
                       capture_output=True, text=True, env=env)
    return r.stdout.strip().split("\n")[-1]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--ref", default=os.environ.get("JAGREF"))
    ap.add_argument("--gcc", default=os.environ.get("JAGGCC"))
    a = ap.parse_args()
    tmp = Path(tempfile.mkdtemp(prefix="importcheck_"))
    try:
        make_cases(tmp)
        src = HERE.parent / "tests" / "jagimport"
        if not src.exists():
            src = HERE.parent / "examples" / "import"
        env = dict(os.environ)
        env.pop("JAGGCC", None)
        ref = ["--ref-tools", a.ref] if a.ref else []
        # assembler project
        shutil.copytree(src / "asmdemo", tmp / "asmdemo")
        rc, out, rep = run_import(tmp / "asmdemo", ref, env)
        check(rc == 0, "asmdemo: import failed\n" + out)
        if a.ref:
            check("4 of 4 outputs byte-identical" in rep, "asmdemo: not byte-identical to rmac/rln\n" + rep[:3000])
        check("TRM-BUG 13" in rep, "asmdemo: bug 13 not reported")
        check(re.search(r"GPU \| \$F03000 \| 4206 \| \*\*no\*\*", rep) is not None, "asmdemo: GPU block over 4 KB")
        check("| `sum_table` | 9" in rep, "asmdemo: sum_table not the hottest routine")
        if rc == 0:
            p = peek(tmp / "asmdemo" / "demo.cof", "result", env)
            check(f"4A 43 4F 4B {WANT_ASM}" in p, f"asmdemo: result {p} (expected JCOK {WANT_ASM})")
        # C project, without gcc: the float file stops the build, the report says why
        shutil.copytree(src / "cgame", tmp / "cgame")
        rc, out, rep = run_import(tmp / "cgame", [], env)
        check(rc != 0, "cgame without gcc: the build should stop at physics.c")
        check("`physics.c`: floating point (line 6)" in rep, "cgame: float not reported\n" + rep[:3000])
        check("`game.c`: jagc compiles it." in rep and "`world.c`: jagc compiles it." in rep, "cgame: jagc files")
        if a.gcc:
            shutil.copytree(src / "cgame", tmp / "cgame2")
            env2 = dict(env, JAGGCC=a.gcc)
            rc, out, rep = run_import(tmp / "cgame2", [], env2)
            check(rc == 0, "cgame with gcc: import failed\n" + out)
            if rc == 0:
                p = peek(tmp / "cgame2" / "cgame.cof", "result", env2)
                check("4A 43 4F 4B 81 E3 D4 FB" in p, f"cgame: result {p} (expected JCOK $81E3D4FB)")
                check("| `step_world` |" in rep, "cgame: step_world not in the profile")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    print(f"importcheck: {ok} passed, {bad} failed")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
