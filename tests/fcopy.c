/* E159: jagc copies float, double and long double completely (4, 8, 12 bytes) without computing with them.
   Each copy path writes a bit pattern and compares it byte by byte; main returns error count * 1000 + first
   failed check (0 = all correct). Built and run by tools/cfloatcheck.py (cbuild --run). */
#include <string.h>

typedef long double ld;
struct S { char c; double d; short s; ld l; float f; };

float gf, gf2;
double gd, gd2, ad[3];
ld gl, gl2, al[3];
struct S gs, gs2;
static int nfail, first, step;
static void bad(void) { ++nfail; if (!first) first = step; }

static void fill(void *p, int n, int seed) {
    unsigned char *b = p;
    for (int i = 0; i < n; ++i) b[i] = (unsigned char)(seed * 37 + i * 11 + 1);
}
static void same(const void *a, const void *b, int n) {
    ++step;
    if (memcmp(a, b, n) != 0) bad();
}

double ret_d(void) { return gd; }
ld ret_l(void) { return gl; }
float ret_f(void) { return gf; }
double ret_dp(const double *p) { return *p; }
ld ret_lp(const ld *p) { return *p; }
static int argn;
void take(int a, double d, short b, ld l, char c, float f, int e) {
    gd2 = d; gl2 = l; gf2 = f;
    argn = a + b + c + e;
}
double pass_d(double d) { return d; }
ld pass_l(ld l) { return l; }
struct S ret_s(void) { return gs; }

int main(void) {
    fill(&gd, 8, 1); fill(&gl, 12, 2); fill(&gf, 4, 3); fill(&gs, sizeof gs, 4);
    /* 1 assignment */
    gd2 = gd; same(&gd2, &gd, 8);
    gl2 = gl; same(&gl2, &gl, 12);
    gf2 = gf; same(&gf2, &gf, 4);
    /* 4 return */
    memset(&gd2, 0, 8); gd2 = ret_d(); same(&gd2, &gd, 8);
    memset(&gl2, 0, 12); gl2 = ret_l(); same(&gl2, &gl, 12);
    memset(&gf2, 0, 4); gf2 = ret_f(); same(&gf2, &gf, 4);
    /* 7 passing, mixed with other arguments */
    memset(&gd2, 0, 8); memset(&gl2, 0, 12); memset(&gf2, 0, 4);
    take(1, gd, 20, gl, 3, gf, 400);
    same(&gd2, &gd, 8); same(&gl2, &gl, 12); same(&gf2, &gf, 4);
    ++step; if (argn != 424) bad();
    /* 11 pass through (argument -> return) */
    { double x = pass_d(gd); same(&x, &gd, 8); }
    { ld x = pass_l(gl); same(&x, &gl, 12); }
    /* 13 initializers (local) */
    { double x = gd; ld y = gl; float z = gf; same(&x, &gd, 8); same(&y, &gl, 12); same(&z, &gf, 4); }
    { struct S s = { 'q', gd, 7, gl, gf }; same(&s.d, &gd, 8); same(&s.l, &gl, 12); same(&s.f, &gf, 4); }
    { double t[2] = { gd, gd }; same(&t[1], &gd, 8); }
    /* 20 struct fields and whole structs */
    memset(&gs2, 0, sizeof gs2);
    gs2.d = gs.d; gs2.l = gs.l; gs2.f = gs.f;
    same(&gs2.d, &gs.d, 8); same(&gs2.l, &gs.l, 12); same(&gs2.f, &gs.f, 4);
    memset(&gs2, 0, sizeof gs2); gs2 = gs; same(&gs2, &gs, sizeof gs);
    memset(&gs2, 0, sizeof gs2); gs2 = ret_s(); same(&gs2, &gs, sizeof gs);
    /* 25 arrays */
    for (int i = 0; i < 3; ++i) { ad[i] = gd; al[i] = gl; }
    for (int i = 0; i < 3; ++i) { same(&ad[i], &gd, 8); same(&al[i], &gl, 12); }
    { int i = 2; ad[0] = ad[i]; al[0] = al[i]; same(&ad[0], &gd, 8); same(&al[0], &gl, 12); }
    /* 33 pointers */
    { double *p = &gd2, *q = &gd; ld *r = &gl2, *s = &gl;
      memset(p, 0, 8); memset(r, 0, 12); *p = *q; *r = *s; same(p, q, 8); same(r, s, 12);
      memset(p, 0, 8); memset(r, 0, 12); *p = ret_dp(q); *r = ret_lp(s); same(p, q, 8); same(r, s, 12); }
    /* 37 ?: with floating point operands */
    { volatile int c = 1; double a, b; ld x, y; fill(&b, 8, 9); fill(&y, 12, 10);
      a = gd; x = gl;
      double r1 = c ? a : b; same(&r1, &gd, 8);
      double r2 = !c ? b : a; same(&r2, &gd, 8);
      ld r3 = c ? x : y; same(&r3, &gl, 12);
      ld r4 = !c ? y : x; same(&r4, &gl, 12);
      float f1 = c ? gf : gf2; same(&f1, &gf, 4); }
    /* 42 comma */
    { int k = 0; double r = (k++, gd); ld s = (k++, gl); same(&r, &gd, 8); same(&s, &gl, 12);
      ++step; if (k != 2) bad(); }
    /* 45 chained assignment */
    { double a, b; ld x, y; a = b = gd; x = y = gl; same(&a, &gd, 8); same(&b, &gd, 8); same(&x, &gl, 12);
      same(&y, &gl, 12); }
    return nfail * 1000 + first;
}
