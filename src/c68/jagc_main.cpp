// jagc: C to 68000 assembler.
//   jagc -S [-I dir] [-isystem dir] [-D x[=y]] file.c [-o out.s]   rmac source
//   jagc -E [-I dir] [-isystem dir] [-D x[=y]] file.c [-o out.i]
//   jagc --ppcmp gcc.i [switches as above] file.c   token comparison with gcc -E
#include <algorithm>
#include <cstdio>
#include <fstream>
#include <sstream>

#include "common/jagver.h"
#include "gen68.h"
#include "parse.h"
#include "pp.h"

using namespace jagc;

static const char* kHelp =
    "jagc - C compiler for the Atari Jaguar's 68000; writes rmac assembler source (for jagasm or rmac)\n"
    "\n"
    "Usage: jagc -S [options] FILE.c [-o OUT.s]\n"
    "       jagc -E [options] FILE.c [-o OUT.i]\n"
    "\n"
    "  -S              compile to 68000 assembler source (rmac syntax)\n"
    "  -E              preprocess only\n"
    "  -o FILE         output file (default: standard output)\n"
    "  -IDIR, -I DIR   add an include directory\n"
    "  -isystem DIR    add a system include directory\n"
    "  -DSYM[=VAL]     define a macro (default value 1)\n"
    "  -USYM           undefine a macro\n"
    "  --syms          also print the symbol table\n"
    "  --dump          also print the syntax tree\n"
    "  --ppcmp FILE.i  compare the preprocessor tokens with a gcc -E output\n"
    "  other -options  gcc switches (-O2, -m68000, -f...) are accepted and ignored\n"
    "  -h, --help, -?  this help\n"
    "  --version       print the version: tool, version, commit\n"
    "  --check-update  ask the jagcc website for a newer version (only when asked; exit 0 up to date,\n"
    "                  1 newer version, 2 not reachable; JAG_UPDATE_URL overrides the address)\n"
    "Environment variables JAGC_NO...=1 switch single optimisations off.\n"
    "\n"
    "Example: jagc -S -Isrc -DSOUND=1 game.c -o game.s, then jagasm -fb -4 +oall -o game.o game.s\n";

int main(int argc, char** argv) {
  if (int v = jagver::handle("jagc", argc, argv); v >= 0) return v;
  for (int i = 1; i < argc; ++i) {
    std::string h = argv[i];
    if (h == "-h" || h == "--help" || h == "-?") { fputs(kHelp, stdout); return 0; }
  }
  Preprocessor pp;
  pp.predefine_m68k();
  std::string in, out, cmp;
  bool E = false, syms = false, dump = false, S = false;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto val = [&](size_t n) { return a.size() > n ? a.substr(n) : (i + 1 < argc ? std::string(argv[++i]) : std::string()); };
    if (a == "-E") E = true;
    else if (a == "-S") S = true;
    else if (a == "--syms") syms = true;
    else if (a == "--dump") syms = dump = true;
    else if (a == "--ppcmp") cmp = argv[++i];
    else if (a.rfind("-isystem", 0) == 0) pp.system_paths.push_back(val(8));
    else if (a.rfind("-I", 0) == 0) pp.include_paths.push_back(val(2));
    else if (a.rfind("-D", 0) == 0) { std::string d = val(2); size_t e = d.find('='); pp.define(e == std::string::npos ? d : d.substr(0, e), e == std::string::npos ? "1" : d.substr(e + 1)); }
    else if (a.rfind("-U", 0) == 0) pp.undef(val(2));
    else if (a == "-o") out = argv[++i];
    else if (a[0] == '-') {}  // GCC switches without meaning for the preprocessor
    else in = a;
  }
  if (in.empty()) { fprintf(stderr, "jagc: no input file\n"); return 2; }
  std::vector<Token> toks;
  bool ok = pp.run(in, toks);
  for (auto& e : pp.errors) fprintf(stderr, "%s\n", e.c_str());
  if (!ok) return 1;
  if (!cmp.empty()) {
    std::ifstream f(cmp, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    std::vector<Token> g, gf;
    Preprocessor lx;
    lx.lex_text(ss.str(), g);
    for (size_t i = 0; i < g.size();) {
      if (g[i].bol && g[i].s == "#") { size_t j = i + 1; while (j < g.size() && !g[j].bol) ++j; i = j; continue; }
      gf.push_back(g[i++]);
    }
    size_t n = std::min(gf.size(), toks.size());
    for (size_t i = 0; i < n; ++i)
      if (gf[i].s != toks[i].s) {
        fprintf(stderr, "mismatch at token %zu: gcc '%s' (line %d), jagc '%s' (%s:%d)\n", i, gf[i].s.c_str(), gf[i].line,
                toks[i].s.c_str(), pp.files[toks[i].file].c_str(), toks[i].line);
        for (size_t k = i > 5 ? i - 5 : 0; k < i + 5 && k < n; ++k) fprintf(stderr, "  %s | %s\n", gf[k].s.c_str(), toks[k].s.c_str());
        return 1;
      }
    if (gf.size() != toks.size()) { fprintf(stderr, "length: gcc %zu, jagc %zu\n", gf.size(), toks.size()); return 1; }
    printf("EQUAL %zu tokens\n", toks.size());
    return 0;
  }
  if (!E) {
    Unit u;
    ParseResult pr = parse_unit(toks, pp.files, u);
    for (auto& e : pr.errors) fprintf(stderr, "%s\n", e.c_str());
    if (!pr.ok) return 1;
    if (S) {
      GenResult gr;
      try {
        gr = gen_unit(u, pp.files, in);
      } catch (std::exception& ex) {
        fprintf(stderr, "jagc: internal error: %s\n", ex.what());
        return 3;
      }
      for (auto& e : gr.errors) fprintf(stderr, "%s\n", e.c_str());
      if (!gr.ok) return 1;
      if (out.empty()) fwrite(gr.text.data(), 1, gr.text.size(), stdout);
      else { std::ofstream o(out, std::ios::binary); o << gr.text; }
      return 0;
    }
    if (syms) {
      // name, size, section (text/rodata/data/bss) of each defined object, as gcc would place it
      for (Obj* o : u.globals) {
        if (!o->is_def || o->is_func || o->is_extern) continue;
        bool allzero = true;
        for (auto b : o->data) if (b) { allzero = false; break; }
        if (!o->relocs.empty()) allzero = false;
        TypeP t = o->ty;
        while (unqual(t)->k == TY_ARRAY) t = unqual(t)->base;
        const char* sec = !o->has_init || allzero ? "bss" : t->is_const ? "rodata" : "data";
        printf("%s %d %s %s", o->asm_name.c_str(), o->ty->size, sec, o->is_static ? "local" : "global");
        if (dump && !o->data.empty()) {
          printf(" ");
          for (auto b : o->data) printf("%02x", b);
          for (auto& r : o->relocs) {
            if (r.target) printf(" @%d=%s%+lld", r.offset, r.target->asm_name.c_str(), r.addend);
            else {
              // string literal: contents instead of label (labels are named differently in gcc)
              std::string s;
              for (auto& st : u.strings) if (st.first == r.label) s = st.second;
              printf(" @%d=\"", r.offset);
              for (unsigned char c : s) printf("%02x", c);
              printf("\"%+lld", r.addend);
            }
          }
        }
        printf("\n");
      }
      for (Obj* o : u.globals)
        if (o->is_func && o->is_def) printf("%s 0 text %s\n", o->asm_name.c_str(), o->is_static ? "local" : "global");
    }
    return 0;
  }
  std::string r = Preprocessor::render(toks);
  if (out.empty()) fwrite(r.data(), 1, r.size(), stdout);
  else { std::ofstream o(out, std::ios::binary); o << r; }
  return 0;
}
