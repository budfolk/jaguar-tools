// jaglink: rln-compatible linker for BSD a.out objects. Own code; behaviour follows probes against
// rln 1.7.7 from the outside:
// - Sections per object aligned to -r (default phrase), total sizes likewise; -a text data bss with x =
//   following.
// - Relocation: longword + base; MOVEI flag bit 1: words swapped; OP flag bit 4 (rln quirk, reproduced):
//   new = ((((old & 0xFFFFF800) >> 11) + base) << 8) & 0xFFFFF800 | (old & 0x7FF).
// - -e: COFF with a 0xA8-byte header (time stamp 0, nsyms 3, no symbol data), -n: raw image text+data.
// - Not rln: next to the output comes OUTPUT.sym (name and address per line, jagrun
//   reads it itself): labels from text, data, BSS and absolute labels in Tom's and Jerry's local RAM (this is how rmac
//   stores labels after .org $F03000), without local .labels. -m also writes OUTPUT.map (sections, all symbols by
//   address, with object file). --no-sym turns the .sym off.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <algorithm>
#include <map>
#include <string>
#include <vector>

#include "common/jagver.h"

namespace {

struct Obj {
  std::string name;
  std::vector<uint8_t> T, D;
  uint32_t bss = 0;
  struct R { uint32_t addr, info; };
  std::vector<R> TR, DR;
  struct S { std::string n; uint8_t type; uint32_t val; };
  std::vector<S> syms;
  uint32_t tb = 0, db = 0, bb = 0;  // layout addresses
};

uint32_t rd32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
void wr32(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
void be32(std::vector<uint8_t>& o, uint32_t v) { o.push_back((uint8_t)(v >> 24)); o.push_back((uint8_t)(v >> 16)); o.push_back((uint8_t)(v >> 8)); o.push_back((uint8_t)v); }
void be16(std::vector<uint8_t>& o, uint32_t v) { o.push_back((uint8_t)(v >> 8)); o.push_back((uint8_t)v); }

bool load(const std::string& path, Obj& o) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return false;
  std::vector<uint8_t> d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
  if (d.size() < 32 || rd32(&d[0]) != 0x107) { fprintf(stderr, "jaglink: not an a.out object: %s\n", path.c_str()); return false; }
  uint32_t t = rd32(&d[4]), da = rd32(&d[8]), b = rd32(&d[12]), s = rd32(&d[16]), tr = rd32(&d[24]), dr = rd32(&d[28]);
  // E156: check the sizes in the header against the file (audit: a 32-byte file with 512 bytes of TEXT in the
  // header was accepted and read outside the buffer)
  auto bad = [&](const char* why) {
    fprintf(stderr, "jaglink: damaged a.out object %s: %s\n", path.c_str(), why);
    return false;
  };
  if (tr % 8 || dr % 8) return bad("relocation table size not a multiple of 8");
  if (s % 12) return bad("symbol table size not a multiple of 12");
  if ((uint64_t)32 + t + da + tr + dr + s > d.size()) return bad("section sizes in the header exceed the file");
  size_t p = 32;
  o.name = path;
  o.T.assign(d.begin() + p, d.begin() + p + t); p += t;
  o.D.assign(d.begin() + p, d.begin() + p + da); p += da;
  for (uint32_t i = 0; i < tr / 8; ++i, p += 8) o.TR.push_back({rd32(&d[p]), rd32(&d[p + 4])});
  for (uint32_t i = 0; i < dr / 8; ++i, p += 8) o.DR.push_back({rd32(&d[p]), rd32(&d[p + 4])});
  size_t so = p, st = so + s;
  for (uint32_t i = 0; i < s / 12; ++i) {
    const uint8_t* e = &d[so + i * 12];
    uint32_t x = rd32(e);
    if ((uint64_t)st + x >= d.size()) return bad("symbol name outside the string table");
    const uint8_t* nb = &d[st + x];
    const void* z = memchr(nb, 0, d.size() - (st + x));
    if (!z) return bad("symbol name not terminated");
    std::string n((const char*)nb, (const char*)z);
    o.syms.push_back({n, e[4], rd32(e + 8)});
  }
  o.bss = b;
  return true;
}

uint32_t align_up(uint32_t v, uint32_t a) { return (v + a - 1) / a * a; }

}  // namespace

static const char* kHelp =
    "jaglink - rln-compatible linker for BSD a.out objects (Atari Jaguar); same bytes as rln 1.7.7\n"
    "\n"
    "Usage: jaglink -a TEXT DATA BSS [options] -o OUT OBJ...\n"
    "\n"
    "  -a TEXT DATA BSS  section addresses in hex; x = directly after the previous section (e.g. -a 4000 x x)\n"
    "  -o FILE           output file\n"
    "  -e                COFF executable (.cof, header $A8 bytes, as rln -e; loads with jcp and jagrun)\n"
    "  -n                raw image of text and data without header (.abs, as rln -n)\n"
    "  -rw|-rl|-rp|-rd|-rq  align each object's sections to 2, 4, 8, 16 or 32 bytes (default 8, phrase)\n"
    "  -m                also write OUT.map: sections and all symbols by address, with their object file\n"
    "  --no-sym          do not write OUT.sym (by default one line per symbol, name and address; jagrun reads it)\n"
    "  -w -v -z -l -s -u -g  accepted for rln compatibility, no effect\n"
    "  -h, --help, -?    this help\n"
    "  --version         print the version: tool, version, commit\n"
    "  --check-update    ask the jagcc website for a newer version (only when asked; exit 0 up to date,\n"
    "                    1 newer version, 2 not reachable; JAG_UPDATE_URL overrides the address)\n"
    "\n"
    "Example: jaglink -a 4000 x x -rq -w -e -m -o game.cof boot.o game.o\n";

int main(int argc, char** argv) {
  if (int v = jagver::handle("jaglink", argc, argv); v >= 0) return v;
  for (int i = 1; i < argc; ++i) {
    std::string h = argv[i];
    if (h == "-h" || h == "--help" || h == "-?") { fputs(kHelp, stdout); return 0; }
  }
  std::string out;
  bool coff = false, raw = false;
  uint32_t al = 8;
  std::string a_t = "", a_d = "x", a_b = "x";
  bool have_a = false, want_map = false, want_sym = true;
  std::vector<std::string> inputs;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "-a" && i + 3 < argc) { have_a = true; a_t = argv[++i]; a_d = argv[++i]; a_b = argv[++i]; }
    else if (a == "-e") coff = true;
    else if (a == "-n") raw = true;
    else if (a == "-o" && i + 1 < argc) out = argv[++i];
    else if (a.rfind("-r", 0) == 0 && a.size() == 3) {
      char c = a[2];
      al = c == 'w' ? 2 : c == 'l' ? 4 : c == 'p' ? 8 : c == 'd' ? 16 : c == 'q' ? 32 : 8;
    } else if (a == "-m") want_map = true;
    else if (a == "--no-sym") want_sym = false;
    else if (a == "-w" || a == "-v" || a == "-z" || a == "-l" || a == "-s" || a == "-u" || a == "-g") {}
    else if (a[0] == '-') { fprintf(stderr, "jaglink: unsupported option: %s\n", a.c_str()); return 2; }
    else inputs.push_back(a);
  }
  if (!have_a || out.empty() || inputs.empty()) { fprintf(stderr, "usage: jaglink -a text data bss [-e|-n] [-r?] -o out obj...\n"); return 2; }
  std::vector<Obj> objs(inputs.size());
  for (size_t i = 0; i < inputs.size(); ++i)
    if (!load(inputs[i], objs[i])) { fprintf(stderr, "jaglink: cannot read %s\n", inputs[i].c_str()); return 1; }
  for (const std::string* a : {&a_t, &a_d, &a_b})
    if (a->empty() || (*a != "x" && a->find_first_not_of("0123456789abcdefABCDEF") != std::string::npos)) {
      fprintf(stderr, "jaglink: -a expects three hex addresses or x, found '%s'\n", a->c_str());
      return 2;
    }

  // layout: text of all objects, then data, then BSS
  uint32_t tstart = (uint32_t)std::stoul(a_t, nullptr, 16);
  uint32_t tsz = 0;
  for (auto& o : objs) { o.tb = tstart + tsz; tsz = align_up(tsz + (uint32_t)o.T.size(), al); }
  uint32_t dstart = a_d == "x" ? tstart + tsz : (uint32_t)std::stoul(a_d, nullptr, 16);
  uint32_t dsz = 0;
  for (auto& o : objs) { o.db = dstart + dsz; dsz = align_up(dsz + (uint32_t)o.D.size(), al); }
  uint32_t bstart = a_b == "x" ? dstart + dsz : (uint32_t)std::stoul(a_b, nullptr, 16);
  uint32_t bsz = 0;
  for (auto& o : objs) { o.bb = bstart + bsz; bsz = align_up(bsz + o.bss, al); }
  // E156: sections must not overlap (like rln 1.7.7: "Start of DATA inside TEXT segment", "BSS overlaps
  // DATA segment"); previously jaglink wrote the program without a message
  {
    struct Rg { const char* n; uint64_t a, z; };
    const Rg rg[3] = {{"TEXT", tstart, (uint64_t)tstart + tsz}, {"DATA", dstart, (uint64_t)dstart + dsz},
                      {"BSS", bstart, (uint64_t)bstart + bsz}};
    for (int i = 0; i < 3; ++i)
      for (int j = i + 1; j < 3; ++j)
        if (rg[i].z > rg[i].a && rg[j].z > rg[j].a && rg[i].a < rg[j].z && rg[j].a < rg[i].z) {
          fprintf(stderr, "jaglink: %s ($%llX-$%llX) overlaps %s ($%llX-$%llX); check the addresses after -a\n", rg[j].n,
                  (unsigned long long)rg[j].a, (unsigned long long)rg[j].z - 1, rg[i].n, (unsigned long long)rg[i].a,
                  (unsigned long long)rg[i].z - 1);
          return 1;
        }
  }

  // global symbols
  auto symaddr = [&](const Obj& o, uint8_t type, uint32_t v) -> uint32_t {
    uint32_t t = (uint32_t)o.T.size(), d = (uint32_t)o.D.size();
    switch (type & 0x1E) {
      case 4: return o.tb + v;
      case 6: return o.db + (v - t);
      case 8: return o.bb + (v - t - d);
      default: return v;
    }
  };
  // duplicate global symbols as in rln: the first definition wins (rln -w: "Duplicate symbol X: a.o used, b.o
  // discarded"). Silent for the same value (an equ from the same include file in several objects), else a warning.
  std::map<std::string, uint32_t> globals;
  std::map<std::string, std::string> owner;
  for (auto& o : objs)
    for (auto& s : o.syms)
      if ((s.type & 1) && (s.type & 0x1E)) {
        const uint32_t v = symaddr(o, s.type, s.val);
        auto it = globals.find(s.n);
        if (it != globals.end()) {
          if (it->second != v)
            fprintf(stderr, "jaglink: warning: duplicate symbol %s: %s used ($%X), %s discarded ($%X), as rln does\n",
                    s.n.c_str(), owner[s.n].c_str(), it->second, o.name.c_str(), v);
          continue;
        }
        globals[s.n] = v;
        owner[s.n] = o.name;
      }

  int errs = 0;
  auto apply = [&](Obj& o, std::vector<uint8_t>& sec, std::vector<Obj::R>& rel) {
    uint32_t t = (uint32_t)o.T.size(), d = (uint32_t)o.D.size();
    for (auto& r : rel) {
      uint32_t sym = r.info >> 8, fl = r.info & 0xFF;
      uint32_t base;
      if (fl & 0x10) {
        if (sym >= o.syms.size()) { fprintf(stderr, "jaglink: invalid symbol index %u in %s\n", sym, o.name.c_str()); ++errs; continue; }
        auto it = globals.find(o.syms[sym].n);
        if (it == globals.end()) { fprintf(stderr, "jaglink: undefined symbol: %s (%s)\n", o.syms[sym].n.c_str(), o.name.c_str()); ++errs; continue; }
        base = it->second;
      } else {
        base = sym == 4 ? o.tb : sym == 6 ? o.db - t : sym == 8 ? o.bb - t - d : 0;
      }
      int len = (fl >> 5) & 3;
      if ((uint64_t)r.addr + (len == 2 ? 4 : len == 1 ? 2 : 1) > sec.size()) {  // E156
        fprintf(stderr, "jaglink: relocation at $%X outside its section in %s\n", r.addr, o.name.c_str());
        ++errs;
        continue;
      }
      uint8_t* p = &sec[r.addr];
      if (fl & 0x80) { fprintf(stderr, "jaglink: pc-relative relocation not supported\n"); ++errs; continue; }
      if (len == 2) {
        uint32_t v = rd32(p);
        if (fl & 1) v = (v << 16) | (v >> 16);
        if (fl & 4) v = (((((v & 0xFFFFF800u) >> 11) + base) << 8) & 0xFFFFF800u) | (v & 0x7FFu);
        else v += base;
        if (fl & 1) v = (v << 16) | (v >> 16);
        wr32(p, v);
      } else if (len == 1) {
        uint32_t v = ((uint32_t)p[0] << 8 | p[1]) + base;
        p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v;
      } else {
        p[0] = (uint8_t)(p[0] + base);
      }
    }
  };
  std::vector<uint8_t> text(tsz, 0), data(dsz, 0);
  for (auto& o : objs) {
    apply(o, o.T, o.TR);
    apply(o, o.D, o.DR);
    std::copy(o.T.begin(), o.T.end(), text.begin() + (o.tb - tstart));
    std::copy(o.D.begin(), o.D.end(), data.begin() + (o.db - dstart));
  }
  if (errs) return 1;

  std::vector<uint8_t> f;
  if (!raw) {
    if (!coff) { fprintf(stderr, "jaglink: only -e (COFF) or -n (raw) output is supported\n"); return 2; }
    uint32_t symptr = 0xA8 + tsz + dsz;
    be16(f, 0x150); be16(f, 3); be32(f, 0); be32(f, symptr); be32(f, (uint32_t)globals.size() + 3); be16(f, 0x1C); be16(f, 3);
    // nsyms as in rln: global symbols + 3 (a large C game: 492 + 3 = 0x1EF; a program without globals: 3)
    be32(f, 0x107); be32(f, tsz); be32(f, dsz); be32(f, bsz); be32(f, tstart); be32(f, tstart); be32(f, dstart);
    auto sh = [&](const char* n, uint32_t addr, uint32_t size, uint32_t ptr, uint32_t flags) {
      char nm[8] = {};
      memcpy(nm, n, strlen(n));
      f.insert(f.end(), nm, nm + 8);
      be32(f, addr); be32(f, addr); be32(f, size); be32(f, ptr); be32(f, 0); be32(f, 0); be32(f, 0); be32(f, flags);
    };
    sh(".text", tstart, tsz, 0xA8, 0x20);
    sh(".data", dstart, dsz, 0xA8 + tsz, 0x40);
    sh(".bss", bstart, bsz, symptr, 0x80);
  }
  f.insert(f.end(), text.begin(), text.end());
  f.insert(f.end(), data.begin(), data.end());
  std::ofstream of(out, std::ios::binary);
  of.write((const char*)f.data(), (std::streamsize)f.size());
  if (!of) return 1;
  of.close();

  // symbols for jagrun and the map (not rln)
  struct MS { uint32_t addr; std::string name; char sect; const Obj* o; bool global; };
  std::vector<MS> all;
  auto in_local_ram = [](uint32_t a) { return (a >= 0xF03000 && a < 0xF04000) || (a >= 0xF1B000 && a < 0xF1D000); };
  for (auto& o : objs)
    for (auto& s : o.syms) {
      const uint8_t t = s.type & 0x1E;
      if (t != 2 && t != 4 && t != 6 && t != 8) continue;
      all.push_back({symaddr(o, s.type, s.val), s.n, t == 2 ? 'a' : t == 4 ? 't' : t == 6 ? 'd' : 'b', &o, (s.type & 1) != 0});
    }
  std::stable_sort(all.begin(), all.end(), [](const MS& a, const MS& b) { return a.addr < b.addr; });
  const size_t dot = out.find_last_of('.'), sep = out.find_last_of("/\\");
  const std::string stem = dot != std::string::npos && (sep == std::string::npos || dot > sep) ? out.substr(0, dot) : out;
  if (want_sym) {
    std::ofstream sf(stem + ".sym");
    sf << "; jaglink: labels of " << out << " (name, hex address), read by jagrun next to the program\n";
    for (auto& m : all) {
      if (m.name.empty() || m.name[0] == '.') continue;
      if (m.sect == 'a' && !in_local_ram(m.addr)) continue;  // equates (registers, constants)
      char b[32];
      snprintf(b, sizeof b, " %06X\n", m.addr);
      sf << m.name << b;
    }
    if (!sf) { fprintf(stderr, "jaglink: cannot write %s.sym\n", stem.c_str()); return 1; }
  }
  if (want_map) {
    std::ofstream mf(stem + ".map");
    char b[240];
    snprintf(b, sizeof b, "%s\n\nsection  start    size\n.text    %06X   %06X\n.data    %06X   %06X\n.bss     %06X   %06X\n\n",
             out.c_str(), tstart, tsz, dstart, dsz, bstart, bsz);
    mf << b << "objects\n";
    for (auto& o : objs) {
      snprintf(b, sizeof b, "  text %06X +%06X  data %06X +%06X  bss %06X +%06X  ", o.tb, (unsigned)o.T.size(), o.db,
               (unsigned)o.D.size(), o.bb, o.bss);
      mf << b << o.name << "\n";
    }
    mf << "\nsymbols by address (t text, d data, b bss, a absolute; g global)\n";
    for (auto& m : all) {
      snprintf(b, sizeof b, "  %08X %c%c ", m.addr, m.sect, m.global ? 'g' : ' ');
      mf << b << m.name << "  (" << m.o->name << ")\n";
    }
    if (!mf) { fprintf(stderr, "jaglink: cannot write %s.map\n", stem.c_str()); return 1; }
  }
  return 0;
}
