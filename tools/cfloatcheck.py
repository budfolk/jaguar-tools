"""jagc and floating point (E155): every arithmetic, conversion or condition with float/double must fail with exit
code 1 and the message "floating point is not supported"; declaring, copying, pointers and sizeof keep working.

Reason (audit): `float fadd(float a, float b) { return a + b; }` produced `add.l` without an error, an integer sum
of the bit patterns (1.0 + 1.0 = $7F000000, about 1.7e38).

Usage: python tools/cfloatcheck.py
"""
import os, subprocess, sys, tempfile
from pathlib import Path

COMP = Path(__file__).resolve().parent.parent
JAGC = COMP / "build" / ("jagc.exe" if os.name == "nt" else "jagc")

REJECT = [
    "float f(float a, float b) { return a + b; }",
    "double f(double a, double b) { return a * b; }",
    "int f(float a, float b) { return a < b; }",
    "int f(float a) { return a; }",
    "float f(int a) { return a; }",
    "double f(float a) { return a; }",
    "float f(float a) { return -a; }",
    "void f(float a) { a++; }",
    "void f(float *a) { --*a; }",
    "void f(float *a, float b) { *a += b; }",
    "int f(float a) { if (a) return 1; return 0; }",
    "int f(float a) { while (a) return 1; return 0; }",
    "int f(float a) { return !a; }",
    "int f(float a, int b) { return a && b; }",
    "int f(float a) { return a ? 1 : 2; }",
    "float f(void) { return 1; }",
    "int g(double); int f(float a) { return g(a); }",
    # E158 (report after E155): explicit conversion and negation of double
    "float f(int a) { return (float)a; }",
    "int f(float a) { return (int)a; }",
    "double f(double a) { return -a; }",
    "double f(float a) { return (double)a; }",
    "float f(double a) { return (float)a; }",
    "unsigned char f(double a) { return (unsigned char)a; }",
    "long long f(double a) { return (long long)a; }",
    "double f(char *p) { return (double)(long)p; }",
    "int f(double a) { return (int)(a); }",
    "int f(int a) { return (int)(float)a; }",
    "double f(double a) { return +a; }",
    "float f(float a) { return +a; }",
    "int f(double a) { return !a; }",
    "int f(float a) { return ~a; }",
    "int f(double a, double b) { return (int)a < (int)b; }",
    "int f(int a, double b) { return (double)a < b; }",
    "int f(double a) { return (int)a == 3; }",
    "void g(float); void f(int a) { g(a); }",
    "void g(float); void f(void) { g(3); }",
    "void g(int); void f(double a) { g(a); }",
    "void g(int, ...); void f(float a) { g(1, a); }",
    "int f(double a) { return a; }",
    "double f(void) { return 0; }",
    "float x = 1;",
    "int i = 2.5;",
    "double d = 1.5f;",
    "void f(int a) { float x = a; (void)x; }",
    "void f(double a) { int x = a; (void)x; }",
    "void f(double a) { double x = -a; (void)x; }",
    "float t[2] = { 1, 2 };",
    "struct S { float x; } s = { 1 };",
    "void f(int a) { struct S { float x; } s = { a }; (void)s; }",
    "double f(int c, double a, int b) { return c ? a : b; }",
    "double f(int c, double a, double b) { return c ? -a : b; }",
    "void f(double *a, int b) { *a *= b; }",
    "void f(int *a, double b) { *a += b; }",
    "void f(double *a, double b) { *a -= b; }",
    "void f(float *a, int b) { *a = b; }",
    "void f(int *a, float b) { *a = b; }",
    "void f(float *a, double b) { *a = b; }",
    "void f(double a) { a--; }",
    "void f(double a) { ++a; }",
    "int f(double a) { return a > 0; }",
    "int f(double a) { for (; a;) return 1; return 0; }",
    "int f(double a) { do return 1; while (a); }",
    "int f(double a) { switch ((int)a) { default: return 1; } }",
    "double f(double a, double b) { return a / b; }",
    "double f(double a) { return a != a; }",
    "int f(float a, float b) { return a || b; }",
    "float f(float a) { return (float)-a; }",
]
ACCEPT = [
    "float f(float a) { return a; }",
    "struct P { float x, y; }; void f(struct P *d, const struct P *s) { *d = *s; d->x = s->y; }",
    "float *f(float *p) { return p + 1; }",
    "int f(void) { return sizeof(float) + sizeof(double); }",
    "float g(float); float f(float a) { return g(a); }",
    "void f(float a) { (void)a; }",
    "double f(double a) { return (double)a; }",
    "float f(const float *p) { return (float)*p; }",
    "int f(double a) { return sizeof(-a) + sizeof((int)a) + sizeof a; }",
    "double g(void); void f(void) { (void)g(); }",
    "union U { float f; unsigned u; }; unsigned f(float a) { union U x; x.f = a; return x.u; }",
    "struct S { double d; } s1, s2; void f(void) { s1 = s2; }",
    "float t[2]; float f(int i) { return t[i]; }",
    "void f(float *a, const float *b) { *a = *b; }",
    "float x; float *p = &x;",
    # E159: ?: with the same floating point type only selects a bit pattern
    "double f(int c, double a, double b) { return c ? a : b; }",
    "long double f(int c, long double a, long double b) { return c ? a : b; }",
    "float f(int c, float a, float b) { return c ? a : b; }",
    "double g; double f(int k) { return (k++, g); }",
]

ok = bad = 0
d = Path(tempfile.mkdtemp(prefix="cfloat"))
for want_ok, cases in ((False, REJECT), (True, ACCEPT)):
    for k, src in enumerate(cases):
        f = d / f"t{int(want_ok)}_{k}.c"
        f.write_text(src + "\n", encoding="utf-8")
        r = subprocess.run([str(JAGC), "-S", str(f), "-o", str(f.with_suffix(".s"))], capture_output=True, text=True)
        msg = r.stdout + r.stderr
        good = r.returncode == 0 if want_ok else (r.returncode == 1 and "floating point is not supported" in msg)
        if good:
            ok += 1
        else:
            bad += 1
            print(f"WRONG ({'accept' if want_ok else 'reject'}): {src}\n  rc {r.returncode}: {msg.strip()}")
# E159: complete copies (double 8, long double 12 bytes): tests/fcopy.c in the emulator, byte comparison per copy path
src = COMP / "tests" / "fcopy.c"
exe = ".exe" if os.name == "nt" else ""
jr = os.environ.get("JAGRUN") or next((str(c) for c in (COMP / "bin" / f"jagrun{exe}",
                                                       COMP / "build" / "pkg" / "emu" / f"jagrun{exe}") if c.exists()), None)
if not jr or not src.exists():
    print("cfloatcheck: fcopy.c skipped (no jagrun)")
else:
    r = subprocess.run([sys.executable, str(COMP / "tools" / "cbuild.py"), str(src), "--out", str(d / "fcopy"),
                        "--run", "20"], capture_output=True, text=True, env=dict(os.environ, JAGRUN=jr))
    if r.returncode == 0 and "4A 43 4F 4B 00 00 00 00" in r.stdout:
        ok += 1
    else:
        bad += 1
        print(f"WRONG fcopy.c (error count*1000 + first check in the 2nd long word):\n{(r.stdout + r.stderr).strip()[-400:]}")
print(f"cfloatcheck: {ok} right, {bad} wrong")
sys.exit(1 if bad else 0)
