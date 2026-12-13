"""Check the gcc path (E157): C with floating point from an m68k-elf gcc, via ld -r, elf2aout.py and jaglink
together with jagc C.

1. elf2aout + jaglink against GNU ld: the same ELF (gcc -c, ld -r with libgcc) linked at the same addresses, TEXT
   and DATA must be byte-identical.
2. cbuild.py --gcc --with-gcc: jagc's main calls gcc functions with float and double, gcc calls a jagc function
   back; jagrun returns the result in the result block.
3. A ready ELF object (gcc -c, no libgcc needed) as OBJ.o in cbuild.

gcc: --gcc PATH, $JAGGCC or m68k-elf-gcc in the PATH. Without gcc: "skipped", exit code 0.
Usage: python tools/gcccheck.py [--gcc PATH] [--jagrun PATH]
"""
import argparse, os, struct, subprocess, sys, tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
COMP = HERE.parent
sys.path.insert(0, str(HERE))
import elf2aout  # noqa: E402

FLOAT_C = """
int twice(int x);                                     /* in jagc C */
static float scale = 0.5f;
float acc[4];
int fmul_test(int a, int b) { float x = a, y = b; acc[0] = x * y; return (int)(acc[0] * scale + 0.5f); }
double dsum(int n) { double s = 0; for (int i = 1; i <= n; ++i) s += 1.0 / i; return s; }
int dsum_x1000(int n) { return (int)(dsum(n) * 1000.0); }
int back(int v) { return twice(v) + (int)(v * 0.25f); }
"""
MAIN_C = """
int fmul_test(int a, int b);
int dsum_x1000(int n);
int back(int v);
int twice(int x) { return 2 * x; }
int main(void) {
    return fmul_test(7, 9) * 100000 + dsum_x1000(10) * 10 + (back(8) == 18);  /* 32*100000 + 29280 + 1 */
}
"""
WANT_MAIN = 32 * 100000 + 29280 + 1
# E159: double (d0:d1) and long double (hidden pointer in a0) in both directions between gcc and jagc
ABI_GCC = """
typedef long double ld;
double gd; ld gl;
double j_pass_d(double d);
ld j_pass_l(int a, ld l, short b);
double g_ret_d(void) { return gd; }
ld g_ret_l(void) { return gl; }
double g_pass_d(int a, double d, char c) { return a + c == 5 ? d : gd; }
ld g_pass_l(ld l) { return l; }
double g_call_d(double d) { return j_pass_d(d); }
ld g_call_l(ld l) { return j_pass_l(1, l, 2); }
struct T { int a, b, c; };
struct T j_ret_t(int k);
struct T g_ret_t(int k) { struct T t = { k, k + 1, k + 2 }; return t; }
int g_call_t(void) { struct T t = j_ret_t(5); return t.a + t.b * 10 + t.c * 100; }
"""
ABI_MAIN = """
#include <string.h>
typedef long double ld;
extern double gd; extern ld gl;
double g_ret_d(void); ld g_ret_l(void); double g_pass_d(int a, double d, char c); ld g_pass_l(ld l);
double g_call_d(double d); ld g_call_l(ld l);
struct T { int a, b, c; };
struct T g_ret_t(int k); int g_call_t(void);
struct T j_ret_t(int k) { struct T t = { k, k * 2, k * 3 }; return t; }
double j_pass_d(double d) { return d; }
ld j_pass_l(int a, ld l, short b) { return a + b == 3 ? l : gl; }
static double md; static ld ml;
int main(void) {
    unsigned char *p = (unsigned char *)&md, *q = (unsigned char *)&ml;
    int i, f = 0;
    for (i = 0; i < 8; ++i) p[i] = 0x11 * (i + 1);
    for (i = 0; i < 12; ++i) q[i] = 0x13 * (i + 1);
    gd = md; gl = ml;
    { double x = g_ret_d(); if (memcmp(&x, &md, 8)) f |= 1; }
    { ld x = g_ret_l(); if (memcmp(&x, &ml, 12)) f |= 2; }
    memset(&gd, 0, 8); memset(&gl, 0, 12);
    { double x = g_pass_d(2, md, 3); if (memcmp(&x, &md, 8)) f |= 4; }
    { ld x = g_pass_l(ml); if (memcmp(&x, &ml, 12)) f |= 8; }
    { double x = g_call_d(md); if (memcmp(&x, &md, 8)) f |= 16; }
    { ld x = g_call_l(ml); if (memcmp(&x, &ml, 12)) f |= 32; }
    { struct T t = g_ret_t(7); if (t.a != 7 || t.b != 8 || t.c != 9) f |= 64; }
    if (g_call_t() != 5 + 100 + 1500) f |= 128;
    return f;
}
"""
PLAIN_C = "int add3(int a, int b, int c) { return a + b + c; }\n"
MAIN2_C = "int add3(int a, int b, int c);\nint main(void) { return add3(1, 20, 300); }\n"


def main():
    ap = argparse.ArgumentParser()
    import shutil
    ap.add_argument("--gcc", default=os.environ.get("JAGGCC") or shutil.which("m68k-elf-gcc") or "m68k-elf-gcc")
    ap.add_argument("--jagrun")
    a = ap.parse_args()
    gcc = Path(a.gcc)
    if not gcc.exists():
        print(f"gcccheck: skipped (no gcc at {gcc})")
        return 0
    k = gcc.name.rfind("gcc")
    ld = gcc.with_name(gcc.name[:k] + "ld" + gcc.name[k + 3:])
    objcopy = gcc.with_name(gcc.name[:k] + "objcopy" + gcc.name[k + 3:])
    exe = ".exe" if os.name == "nt" else ""
    link = next((c for c in (COMP / "build" / f"jaglink{exe}", COMP / "bin" / f"jaglink{exe}") if c.exists()),
                COMP / "build" / f"jaglink{exe}")
    jr = a.jagrun or os.environ.get("JAGRUN") or next(
        (str(c) for c in (COMP / "bin" / f"jagrun{exe}", COMP / "build" / "pkg" / "emu" / f"jagrun{exe}") if c.exists()),
        None)
    d = Path(tempfile.mkdtemp(prefix="gcccheck"))
    B = ["-B" + str(gcc.parent) + os.sep, "-m68000", "-O2", "-fomit-frame-pointer", "-fno-common"]
    ok = bad = 0

    def check(cond, what, info=""):
        nonlocal ok, bad
        if cond:
            ok += 1
        else:
            bad += 1
            print(f"WRONG {what}: {info}")

    # 1. byte comparison with GNU ld
    (d / "fl.c").write_text(FLOAT_C + "int twice(int x) { return x << 1; }\n")
    lib = gcc.parent.parent / "lib" / "libgcc.a"
    r = subprocess.run([str(gcc), "-m68000", "-print-libgcc-file-name"], capture_output=True, text=True)
    if Path(r.stdout.strip()).is_absolute() and Path(r.stdout.strip()).exists():
        lib = Path(r.stdout.strip())
    subprocess.run([str(gcc)] + B + ["-c", str(d / "fl.c"), "-o", str(d / "fl.elf")], check=True)
    subprocess.run([str(ld), "-r", "-o", str(d / "all.elf"), str(d / "fl.elf"), str(lib)], check=True)
    (d / "all.o").write_bytes(elf2aout.convert((d / "all.elf").read_bytes(), ("__",)))
    r = subprocess.run([str(link), "-a", "4000", "x", "x", "-e", "-o", str(d / "j.cof"), str(d / "all.o")],
                       capture_output=True, text=True)
    cof = (d / "j.cof").read_bytes() if r.returncode == 0 else b""
    secs = {}
    for n in (".text", ".data", ".bss"):
        i = cof.index(n.encode()) if cof else -1
        secs[n] = struct.unpack_from(">4I", cof, i + 8) if i >= 0 else (0, 0, 0, 0)
    subprocess.run([str(ld), "-o", str(d / "g.elf"), "-e", "0", f"-Ttext=0x{secs['.text'][0]:X}",
                    f"-Tdata=0x{secs['.data'][0]:X}", f"-Tbss=0x{secs['.bss'][0]:X}", str(d / "all.elf")],
                   check=True, capture_output=True)
    for n in (".text", ".data"):
        subprocess.run([str(objcopy), "-O", "binary", "-j", n, str(d / "g.elf"), str(d / f"g{n}")], check=True)
        g = (d / f"g{n}").read_bytes()
        addr, _, size, ptr = secs[n]
        check(len(g) > 0 and cof[ptr:ptr + len(g)] == g, f"elf2aout+jaglink {n} = GNU ld",
              f"{len(g)} bytes, jaglink rc {r.returncode} {r.stderr.strip()}")

    # 2. cbuild with --with-gcc, calls in both directions
    if not jr:
        print("gcccheck: jagrun not found, steps 2 and 3 skipped")
    else:
        env = dict(os.environ, JAGRUN=jr)
        (d / "fl2.c").write_text(FLOAT_C)
        (d / "main.c").write_text(MAIN_C)
        r = subprocess.run([sys.executable, str(HERE / "cbuild.py"), str(d / "main.c"), "--gcc", str(gcc),
                            "--with-gcc", str(d / "fl2.c"), "--out", str(d / "b"), "--run", "30"],
                           capture_output=True, text=True, env=env)
        want = "4A 43 4F 4B " + " ".join(f"{b:02X}" for b in WANT_MAIN.to_bytes(4, "big"))
        check(r.returncode == 0 and want in r.stdout, "cbuild --with-gcc (float, double, gcc calls jagc)",
              (r.stdout + r.stderr).strip()[-300:])
        # 3. ready ELF as .o
        (d / "plain.c").write_text(PLAIN_C)
        (d / "main2.c").write_text(MAIN2_C)
        subprocess.run([str(gcc)] + B + ["-c", str(d / "plain.c"), "-o", str(d / "plain.o")], check=True)
        r = subprocess.run([sys.executable, str(HERE / "cbuild.py"), str(d / "main2.c"), str(d / "plain.o"),
                            "--out", str(d / "b2"), "--run", "10"], capture_output=True, text=True, env=env)
        check(r.returncode == 0 and "4A 43 4F 4B 00 00 01 41" in r.stdout, "cbuild with ELF object (gcc -c)",
              (r.stdout + r.stderr).strip()[-300:])
        # 4. double and long double across the gcc <-> jagc boundary (E159)
        (d / "abig.c").write_text(ABI_GCC)
        (d / "abim.c").write_text(ABI_MAIN)
        r = subprocess.run([sys.executable, str(HERE / "cbuild.py"), str(d / "abim.c"), "--gcc", str(gcc),
                            "--with-gcc", str(d / "abig.c"), "--out", str(d / "b3"), "--run", "10"],
                           capture_output=True, text=True, env=env)
        check(r.returncode == 0 and "4A 43 4F 4B 00 00 00 00" in r.stdout,
              "double/long double/12-byte struct between gcc and jagc (return, arguments, both directions)",
              (r.stdout + r.stderr).strip()[-300:])
    print(f"gcccheck: {ok} right, {bad} wrong")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
