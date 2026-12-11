// jagasm: command line like rmac (switches from left to right).
//   jagasm [-4] [-fb|-fr] [-i<path>] [-d<sym>[=value]] [+oall|~oall|+oN|~oN] [-n] [-r<w|l|p|d|q>] [-o file]
//          [--trace file] [--relax] source.s   (--relax: 68K jumps without size forward short, not rmac)
//   -l / -lFILE / -l*FILE: listing (rmac layout, jagrun --lst); --no-errata: no warnings from the errata list
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>

#include "asm/jasm.h"
#include "common/jagver.h"

namespace jagopt {
int run(const jasm::Result& res, const std::string& main_src, const std::string& out_dir, bool write, FILE* log);
}

static const char* kHelp =
    "jagasm - rmac-compatible assembler for the Atari Jaguar (68000, GPU, DSP); same bytes as rmac 2.5.2\n"
    "\n"
    "Usage: jagasm [options] SOURCE.s\n"
    "\n"
    "  -o FILE         output file (default: SOURCE with .o)\n"
    "  -fb             BSD a.out object (default; -fa is the same here)\n"
    "  -fr             raw binary of the text section (no header, no relocations)\n"
    "  -4              C-like operator precedence in expressions (as rmac -4)\n"
    "  -iDIR, -i DIR   add include directories, several separated by ';'\n"
    "  -dSYM[=VAL]     define a symbol (also -D); without a value it is 0, as in rmac\n"
    "  +oall, ~oall    switch all 68000 optimisations on or off (+oN / ~oN: optimisation N)\n"
    "  -n              no NOP before a MOVEI that follows JUMP/JR (rmac inserts one by default)\n"
    "  -rw|-rl|-rp|-rd|-rq  pad sections to 2, 4, 8, 16 or 32 bytes (default word)\n"
    "  -l              write a listing to SOURCE.prn; -lFILE writes it to FILE (no space after -l)\n"
    "  --no-errata     no warnings for known silicon traps (Tom/Jerry errata) in GPU/DSP code\n"
    "  --relax         shorten forward 68000 branches without a size to .s where they fit (not rmac)\n"
    "  --trace FILE    write which source line produced which object byte (byte comparisons)\n"
    "  --opt DIR       also write a faster version of the source: straight GPU/DSP blocks reordered by jagcc's\n"
    "                  silicon timing model, only changed files, into DIR (plus DIR/opt-report.txt); the object\n"
    "                  file is still built from the original source. --opt-dry: report on stderr, write nothing\n"
    "  -u -v -s -x -yN accepted for rmac compatibility, no effect\n"
    "  -h, --help, -?  this help\n"
    "  --version       print the version: tool, version, commit\n"
    "  --check-update  ask the jagcc website for a newer version (only when asked; exit 0 up to date,\n"
    "                  1 newer version, 2 not reachable; JAG_UPDATE_URL overrides the address)\n"
    "\n"
    "Map and symbol files (.map, .sym) come from the linker: see jaglink -m.\n"
    "\n"
    "Example: jagasm -fb -4 +oall -ivendor\\inc -dSOUND=1 -o game.o game.s\n";

int main(int argc, char** argv) {
  if (int v = jagver::handle("jagasm", argc, argv); v >= 0) return v;
  for (int i = 1; i < argc; ++i)
    if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help") || !strcmp(argv[i], "-?")) { fputs(kHelp, stdout); return 0; }
  jasm::Options o;
  std::string out, src, opt_dir;
  bool opt_dry = false;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "-4") o.c_prec = true;
    else if (a == "-n") o.legacy = false;
    else if (a.rfind("-l", 0) == 0) {
      // like rmac: -l writes SOURCE.prn, -lFILE and -l*FILE (without pages, the listing has none) to FILE
      std::string p = a.substr(2);
      if (!p.empty() && p[0] == '*') p = p.substr(1);
      o.list_path = p.empty() ? "*" : p;
    } else if (a == "--no-errata") o.errata = false;
    else if (a == "-u" || a == "-v" || a == "-s" || a == "-x" || a.rfind("-y", 0) == 0) {}
    else if (a.rfind("-f", 0) == 0) o.format = a.size() > 2 ? a[2] : 'a';
    else if (a.rfind("-i", 0) == 0) {
      std::string p = a.size() > 2 ? a.substr(2) : (i + 1 < argc ? argv[++i] : "");
      size_t s = 0;
      while (s <= p.size()) {
        size_t e = p.find_first_of(";", s);
        if (e == std::string::npos) e = p.size();
        if (e > s) o.include_paths.push_back(p.substr(s, e - s));
        s = e + 1;
      }
    } else if (a.rfind("-d", 0) == 0 || a.rfind("-D", 0) == 0) {
      std::string d = a.size() > 2 ? a.substr(2) : (i + 1 < argc ? argv[++i] : "");
      size_t eq = d.find('=');
      if (eq == std::string::npos) o.defines.push_back({d, ""});
      else o.defines.push_back({d.substr(0, eq), d.substr(eq + 1)});
    } else if (a == "+oall") o.opt = 0xFFFFFFFFu;
    else if (a == "~oall") o.opt = 0;
    else if (a.rfind("+o", 0) == 0) o.opt |= 1u << std::stoi(a.substr(2));
    else if (a.rfind("~o", 0) == 0) o.opt &= ~(1u << std::stoi(a.substr(2)));
    else if (a.rfind("-r", 0) == 0) {
      char c = a.size() > 2 ? a[2] : 'w';
      o.seg_pad = c == 'w' ? 2 : c == 'l' ? 4 : c == 'p' ? 8 : c == 'd' ? 16 : c == 'q' ? 32 : 2;
    } else if (a == "-o") out = i + 1 < argc ? argv[++i] : "";
    else if (a == "--trace") o.trace_path = i + 1 < argc ? argv[++i] : "";
    else if (a == "--relax") o.relax = true;
    else if (a == "--opt") { opt_dir = i + 1 < argc ? argv[++i] : ""; o.collect_lines = true; }
    else if (a == "--opt-dry") { opt_dry = true; o.collect_lines = true; }
    else if (a[0] == '-' || a[0] == '+' || a[0] == '~') { fprintf(stderr, "jagasm: unknown option %s\n", a.c_str()); return 2; }
    else src = a;
  }
  if (src.empty()) { fprintf(stderr, "jagasm: no input file\n"); return 2; }
  if (o.list_path == "*") o.list_path = src.substr(0, src.rfind('.')) + ".prn";
  jasm::Result r = jasm::assemble(src, o);
  // --relax: repeat until no long forward jump fits short any more (distances only shrink)
  for (int pass = 0; o.relax && r.ok && !r.relax_more.empty() && pass < 64; ++pass) {
    o.short_br.insert(r.relax_more.begin(), r.relax_more.end());
    r = jasm::assemble(src, o);
  }
  for (auto& p : r.prints) printf("%s\n", p.c_str());
  for (auto& m : r.messages) fprintf(stderr, "%s\n", m.c_str());
  if (!r.ok) return 1;
  if (o.collect_lines && jagopt::run(r, src, opt_dir, !opt_dry && !opt_dir.empty(), stderr) < 0) return 1;
  if (out.empty()) out = src.substr(0, src.rfind('.')) + ".o";
  std::ofstream f(out, std::ios::binary);
  f.write((const char*)r.object.data(), (std::streamsize)r.object.size());
  return f ? 0 : 1;
}
