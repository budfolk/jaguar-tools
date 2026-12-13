// jagc: output as rmac source: frame and register saving, operands, peephole improvements,
// data (initializers as dc.b/dc.l with address references), literals, top-level asm (gas -> rmac).
#include <cstdint>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <tuple>

#include "genctx.h"
#include "parse.h"

namespace jagc {

// ---- Names
static bool valid_rmac_name(const std::string& s) {
  static const char* reserved[] = {"d0", "d1", "d2", "d3", "d4", "d5", "d6", "d7", "a0", "a1", "a2", "a3", "a4",
                                   "a5", "a6", "a7", "sp", "pc", "sr", "ccr", "usp", "fp"};
  std::string l = s;
  for (auto& c : l) c = (char)tolower((unsigned char)c);
  for (auto r : reserved)
    if (l == r) return false;
  return true;
}

const std::string& GenCtx::name_of(const Obj* o) {
  auto it = names.find(o);
  if (it != names.end()) return it->second;
  std::string n = o->asm_name.empty() ? o->name : o->asm_name;
  for (auto& c : n)
    if (c == '.') c = '_';
  if (o->is_static && o->is_local) n = "__" + n;  // static locals: name.N -> __name_N
  if (!valid_rmac_name(n)) n = "_" + n;
  if (o->is_static || o->is_local) {
    std::string base = n;
    int k = 1;
    while (used_names.count(n)) n = base + "_" + std::to_string(k++);
  }
  used_names.insert(n);
  return names[o] = n;
}

std::string GenCtx::str_name(const std::string& lab) {
  auto it = str_label.find(lab);
  if (it != str_label.end()) return it->second;
  std::string n = "__jc_s" + std::to_string(str_label.size());
  used_names.insert(n);
  return str_label[lab] = n;
}

const std::string& GenCtx::line_text(int file, int line) {
  static const std::string empty;
  if (file < 0 || file >= (int)files.size()) return empty;
  auto it = src_lines.find(file);
  if (it == src_lines.end()) {
    std::vector<std::string> v;
    std::ifstream f(files[file], std::ios::binary);
    std::string l;
    while (std::getline(f, l)) {
      if (!l.empty() && l.back() == '\r') l.pop_back();
      v.push_back(l);
    }
    it = src_lines.emplace(file, std::move(v)).first;
  }
  if (line < 1 || line > (int)it->second.size()) return empty;
  return it->second[line - 1];
}

// ---- Operands
static const char* regname(int r) {
  static const char* n[] = {"d0", "d1", "d2", "d3", "d4", "d5", "d6", "d7", "a0", "a1", "a2", "a3", "a4", "a5", "a6", "sp"};
  if (r < 0 || r > 15) return "?";
  return n[r];
}
static std::string num(long long v) {
  char b[32];
  if (v >= -9999 && v <= 9999) snprintf(b, sizeof b, "%lld", v);
  else if (v < 0) snprintf(b, sizeof b, "-$%llX", (unsigned long long)-v);
  else snprintf(b, sizeof b, "$%llX", (unsigned long long)v);
  return b;
}
static std::string symoff(const std::string& s, long long v) {
  if (s.empty()) return num(v);
  if (!v) return s;
  return s + (v > 0 ? "+" : "") + num(v);
}

struct Frame {
  int saved_bytes = 0;
  int frame = 0;
  std::vector<int> slot_off;
};

static std::string op_text(const Op& o, const MI& m, const Frame& fr) {
  switch (o.k) {
    case Op::NONE: return "";
    case Op::REG: return regname(o.r);
    case Op::IMM: {
      long long v = o.v;
      int s = m.sz == 'b' ? 1 : m.sz == 'w' ? 2 : 4;
      if (m.op == "moveq" || m.op == "addq" || m.op == "subq" || m.op[0] == 'l' || m.op[0] == 'a') s = 4;
      if (s == 1) v = (int8_t)v;
      else if (s == 2) v = (int16_t)v;
      else v = (int32_t)v;
      return "#" + num(v);
    }
    case Op::SYM_IMM: return "#" + symoff(o.sym, o.v);
    case Op::ABS: {
      if (o.sym.empty()) {
        long long v = (int32_t)o.v;
        if (v >= -32768 && v <= 32767) return "(" + num(v) + ").w";
        return num((uint32_t)v);
      }
      return symoff(o.sym, o.v);
    }
    case Op::IND:
      if (!o.v) return std::string("(") + regname(o.r) + ")";
      return num(o.v) + "(" + regname(o.r) + ")";
    case Op::IDX:
      return (o.v ? num(o.v) : std::string("0")) + "(" + regname(o.r) + "," + regname(o.x) + (o.xw ? ".w)" : ".l)");
    case Op::POSTINC: return std::string("(") + regname(o.r) + ")+";
    case Op::PREDEC: return std::string("-(") + regname(o.r) + ")";
    case Op::FRAME: {
      long long d = m.push + fr.saved_bytes + fr.slot_off.at(o.slot) + o.v;
      return d ? num(d) + "(sp)" : "(sp)";
    }
    case Op::ARG: {
      long long d = m.push + fr.saved_bytes + fr.frame + 4 + o.v;
      return num(d) + "(sp)";
    }
    case Op::LABEL: return o.sym;
    case Op::PCREL: return symoff(o.sym, o.v) + "(pc)";
  }
  return "?";
}

static std::string reglist(unsigned mask) {
  std::string s;
  auto add_range = [&](int a, int b) {
    if (!s.empty()) s += "/";
    s += regname(a);
    if (b > a) { s += "-"; s += regname(b); }
  };
  for (int base : {0, 8}) {
    int i = base;
    while (i < base + 8) {
      if (mask & (1u << i)) {
        int j = i;
        while (j + 1 < base + 8 && (mask & (1u << (j + 1)))) ++j;
        add_range(i, j);
        i = j + 1;
      } else {
        ++i;
      }
    }
  }
  return s;
}

// gas syntax (Motorola with %-registers, jXX) to rmac
static std::string gas_to_rmac(const std::string& line) {
  std::string s;
  for (size_t i = 0; i < line.size(); ++i) {
    if (line[i] == '%' && i + 1 < line.size() && isalpha((unsigned char)line[i + 1])) continue;
    s += line[i];
  }
  // keyword
  size_t a = s.find_first_not_of(" \t");
  if (a == std::string::npos) return s;
  size_t b = s.find_first_of(" \t", a);
  std::string mn = s.substr(a, b == std::string::npos ? std::string::npos : b - a);
  std::string base = mn, suf;
  size_t dot = mn.find('.');
  if (dot != std::string::npos) { base = mn.substr(0, dot); suf = mn.substr(dot); }
  static const char* jcc[] = {"jne", "jeq", "jcc", "jcs", "jls", "jhi", "jpl", "jmi", "jge", "jgt", "jle", "jlt", "jvc", "jvs", "jhs", "jlo"};
  std::string nb = base;
  for (auto j : jcc)
    if (base == j) nb = "b" + base.substr(1);
  if (base == "jra" || base == "jbra") nb = "bra";
  if (base == "jbsr") nb = "bsr";
  if (base == ".align") return s.substr(0, a) + ".even";
  if (nb != base) s = s.substr(0, a) + nb + suf + (b == std::string::npos ? "" : s.substr(b));
  // fp -> a6
  return s;
}

// ---- Peephole improvements (after register allocation)
static bool sets_flags_like_tst(const MI& m) {
  // instructions that set N/Z from the result and clear V/C (like tst)
  static const char* ops[] = {"move", "moveq", "and", "or", "eor", "not", "ext", "clr"};
  for (auto o : ops)
    if (m.op == o) return true;
  return false;
}

// Loop head "L: tst.s dN; bcc Lt" (back jump) after "move.s x,dN" in the fall-through (i = nexti; while (i >= 0)):
// the jump is repeated behind the move, the condition bits are already set (move sets N/Z, clears V/C like tst).
// One tst less per iteration, one tst and bcc more on exit (JAGC_TSTDUP; about 0.4 k on a large C game).
static void dup_tst_branch(MFunc& f) {
  static const bool on = getenv("JAGC_TSTDUP") != nullptr;
  if (!on) return;
  auto& c = f.code;
  std::map<std::string, size_t> lab;
  for (size_t i = 0; i < c.size(); ++i)
    if (c[i].op == "LABEL") lab[c[i].sym] = i;
  for (size_t i = 1; i + 1 < c.size(); ++i) {
    const MI& t = c[i];
    if (t.dead || t.op != "tst" || t.b.k != Op::REG || t.b.vol || is_areg(t.b.r)) continue;
    size_t n = i + 1;
    while (n < c.size() && (c[n].dead || c[n].op == "LINE")) ++n;
    if (n >= c.size() || !is_cond_branch(c[n].op) || c[n].op == "dbra" || c[n].sym.empty()) continue;
    auto it = lab.find(c[n].sym);
    if (it == lab.end() || it->second >= i) continue;   // back jump only (loop)
    size_t p = i - 1;
    int labs = 0;
    while (p > 0 && (c[p].dead || c[p].op == "LINE" || c[p].op == "LABEL")) { labs += c[p].op == "LABEL"; --p; }
    if (!labs) continue;
    const MI& q = c[p];
    if (q.dead || q.b.k != Op::REG || q.b.r != t.b.r || !sets_flags_like_tst(q) || q.op == "clr") continue;
    char qs = q.op == "moveq" ? 'l' : q.sz;
    if (qs != t.sz) continue;
    MI br = c[n];
    c.insert(c.begin() + p + 1, br);
    for (auto& [k, v] : lab) if (v > p) ++v;
    ++i;
  }
}

static void drop_unused_labels(MFunc& f) {
  auto& c = f.code;
  std::set<std::string> used;
  for (auto& m : c) {
    if (!m.sym.empty() && m.op != "LABEL") used.insert(m.sym);
    for (auto& o : m.ops) if (o.k == Op::LABEL) used.insert(o.sym);
  }
  used.insert(f.exit_label);
  std::vector<MI> keep;
  for (auto& m : c)
    if (!(m.op == "LABEL" && !used.count(m.sym))) keep.push_back(m);
  c.swap(keep);
}

// Remove unreachable code: search from the start over fall-through and jump targets (calls without return: jsr v = 2)
static void remove_unreachable(MFunc& f) {
  auto& c = f.code;
  std::map<std::string, size_t> lab;
  for (size_t i = 0; i < c.size(); ++i)
    if (c[i].op == "LABEL") lab[c[i].sym] = i;
  std::vector<char> seen(c.size(), 0);
  std::vector<size_t> work;
  auto go = [&](size_t i) { if (i < c.size() && !seen[i]) { seen[i] = 1; work.push_back(i); } };
  auto go_l = [&](const std::string& l) { auto it = lab.find(l); if (it != lab.end()) go(it->second); };
  go(0);
  while (!work.empty()) {
    size_t i = work.back();
    work.pop_back();
    const MI& m = c[i];
    if (m.op == "bra") { go_l(m.sym); continue; }
    if (m.op == "RET") continue;
    if (m.op == "SWTAB") { for (auto& o : m.ops) go_l(o.sym); continue; }
    if (m.op == "jsr" && m.v == 2) continue;
    if (is_branch(m.op)) go_l(m.sym);
    go(i + 1);
  }
  for (size_t i = 0; i < c.size(); ++i)
    if (!seen[i]) c[i].dead = true;
}

// Build post-increment: accesses (An), d(An) in ascending order followed by "addq #k,An" (or lea k(An),An) in the
// same straight-line piece become (An)+ if the sizes add up to exactly k; the addq goes away (8 cycles per step).
static int pi_inc(const MI& m, int r) {
  if (m.dead || m.b.k != Op::REG || m.b.r != r) return 0;
  if ((m.op == "addq" || m.op == "add") && m.a.k == Op::IMM && (m.sz == 'l' || m.sz == 'w')) return (int)m.a.v;
  if (m.op == "lea" && m.a.k == Op::IND && m.a.r == r) return (int)m.a.v;
  return 0;
}

static bool pi_mentions(const Op& o, int r) {
  return (o.k == Op::REG || o.k == Op::IND || o.k == Op::POSTINC || o.k == Op::PREDEC || o.k == Op::IDX) &&
         (o.r == r || (o.k == Op::IDX && o.x == r));
}

// Global array addresses in free address registers (JAGC_HGA): after allocation, take an address register that is
// unused in the whole body and call-safe (a2-a4, a6) and load it with the most frequent array address that is
// loaded by "lea Array,An" in a loop; each "lea Array,An" becomes "movea.l Ax,An" (Jaguar: lea abs.l about 28 cycles,
// movea about 7). Costs one more saved register per call, but never displaces a value (no spilling).
static void hoist_gaddr(MFunc& f) {
  static const bool on = getenv("JAGC_HGA") != nullptr;
  if (!on) return;
  auto& c = f.code;
  bool mentioned[NPHYS] = {};
  auto note = [&](const Op& o) {
    if (o.k == Op::REG || o.k == Op::IND || o.k == Op::POSTINC || o.k == Op::PREDEC || o.k == Op::IDX) {
      if (o.r >= 0 && o.r < NPHYS) mentioned[o.r] = true;
      if (o.k == Op::IDX && o.x >= 0 && o.x < NPHYS) mentioned[o.x] = true;
    }
  };
  std::map<std::string, size_t> lab;
  for (size_t i = 0; i < c.size(); ++i) {
    const MI& m = c[i];
    // Inline asm only if the text names no address register a2-a6/sp/fp itself (empty hold hints such as
    // __asm__("" : "+a"(h)) in game code); operands and clobbers are in ops/xuse/xdef
    static const std::regex areg("\\b([aA][2-6]|[sS][pP]|[fF][pP])\\b");
    if (m.op == "ASM" && std::regex_search(m.cmt, areg)) return;
    if (m.op == "LABEL") lab[m.sym] = i;
    note(m.a); note(m.b);
    for (auto& o : m.ops) note(o);
    for (int r : m.xuse) if (r >= 0 && r < NPHYS) mentioned[r] = true;
    for (int r : m.xdef) if (r >= 0 && r < NPHYS) mentioned[r] = true;
  }
  std::vector<int> fr;
  for (int r : {A0 + 2, A0 + 3, A0 + 4, (int)A6}) if (!mentioned[r]) fr.push_back(r);
  if (fr.empty()) return;
  std::vector<int> depth(c.size(), 0);
  for (size_t j = 0; j < c.size(); ++j) {
    if (!is_branch(c[j].op) || c[j].sym.empty()) continue;
    auto it = lab.find(c[j].sym);
    if (it == lab.end() || it->second >= j) continue;
    for (size_t k = it->second; k <= j; ++k) ++depth[k];
  }
  auto key = [](const MI& m) { return m.a.sym + "+" + std::to_string(m.a.v); };
  auto cand = [&](const MI& m) {
    return m.op == "lea" && m.a.k == Op::ABS && m.b.k == Op::REG && m.b.r >= A0 && m.b.r < SP;
  };
  std::map<std::string, int> w;
  for (size_t i = 0; i < c.size(); ++i)
    if (cand(c[i]) && depth[i] > 0) w[key(c[i])] += 1 << std::min(depth[i], 4);
  std::vector<std::pair<int, std::string>> v;
  for (auto& [k, n] : w) v.push_back({-n, k});
  std::sort(v.begin(), v.end());   // weight, then name: fixed order
  std::map<std::string, int> as;
  for (size_t q = 0; q < v.size() && q < fr.size(); ++q) as[v[q].second] = fr[q];
  if (as.empty()) return;
  std::vector<MI> pre;
  bool done_pre[NPHYS] = {};
  for (auto& m : c) {
    if (!cand(m)) continue;
    auto it = as.find(key(m));
    if (it == as.end()) continue;
    int ax = it->second;
    if (!done_pre[ax]) {
      MI l;
      l.op = "lea";
      l.sz = 'l';
      l.a = m.a;
      l.b = Op::reg(ax);
      pre.push_back(l);
      done_pre[ax] = true;
      f.saved |= 1u << ax;
    }
    m.op = "move";
    m.sz = 'l';
    m.a = Op::reg(ax);
  }
  c.insert(c.begin(), pre.begin(), pre.end());
}

static void form_postinc(MFunc& f) {
  if (getenv("JAGC_NOPOSTINC")) return;
  auto& c = f.code;
  std::vector<int> u, d;
  for (size_t i = 0; i < c.size(); ++i) {
    MI& m0 = c[i];
    if (m0.dead || m0.op == "LABEL" || m0.op == "LINE" || m0.op == "ASM" || m0.op == "jsr" || m0.op == "lea" ||
        m0.op == "pea" || is_branch(m0.op))
      continue;
    for (int side = 0; side < 2; ++side) {
      const Op& o = side ? m0.b : m0.a;
      if (o.k != Op::IND || o.v != 0 || !is_areg(o.r) || o.r == SP || o.r == A5) continue;
      int r = o.r;
      // collect the sequence of accesses up to the increment
      std::vector<std::pair<size_t, int>> acc;   // (instruction, side)
      int cur = 0;
      bool ok = false;
      size_t j = i;
      for (; j < c.size(); ++j) {
        MI& m = c[j];
        if (m.dead || m.op == "LINE") continue;
        if (j > i && (m.op == "LABEL" || is_branch(m.op) || m.op == "jsr" || m.op == "ASM" || m.op == "SWTAB")) break;
        if (j > i) {
          int k = pi_inc(m, r);
          if (k) { ok = k == cur; break; }
        }
        bool pa = pi_mentions(m.a, r), pb = pi_mentions(m.b, r);
        if (!pa && !pb) {
          mi_uses_defs(m, f, u, d);
          if (std::find(u.begin(), u.end(), r) != u.end() || std::find(d.begin(), d.end(), r) != d.end()) break;
          continue;
        }
        if (pa && pb) break;
        const Op& x = pa ? m.a : m.b;
        int s = m.sz == 'b' ? 1 : m.sz == 'w' ? 2 : m.sz == 'l' ? 4 : 0;
        if (x.k != Op::IND || x.v != cur || !s || m.op == "lea" || m.op == "pea" || m.op == "jsr") break;
        acc.push_back({j, pa ? 0 : 1});
        cur += s;
      }
      if (!ok || acc.empty() || acc[0].first != i) continue;
      for (auto& [k, sd] : acc) (sd ? c[k].b : c[k].a) = Op::postinc(r);
      c[j].dead = true;
    }
  }
  std::vector<MI> keep;
  for (auto& m : c) if (!m.dead) keep.push_back(m);
  c.swap(keep);
}

// Two shifts of the same register by fixed counts in a row become one (lsl #3 + lsl #2 = lsl #5,
// sum at most 8); the result and flags (X/C from the last bit shifted out) are the same.
static void merge_shifts(MFunc& f) {
  if (getenv("JAGC_NOSHM")) return;
  auto& c = f.code;
  for (size_t i = 0; i + 1 < c.size(); ++i) {
    MI& x = c[i];
    if (x.dead || !(x.op == "lsl" || x.op == "lsr" || x.op == "asr") || x.a.k != Op::IMM || x.b.k != Op::REG) continue;
    size_t j = i + 1;
    while (j < c.size() && (c[j].op == "LINE" || c[j].dead)) ++j;
    if (j >= c.size()) break;
    MI& y = c[j];
    if (y.op != x.op || y.sz != x.sz || y.a.k != Op::IMM || y.b.k != Op::REG || y.b.r != x.b.r) continue;
    long long n = x.a.v + y.a.v;
    if (x.a.v < 1 || y.a.v < 1 || n > 8) continue;
    y.a.v = n;
    x.dead = true;
  }
  std::vector<MI> keep;
  for (auto& m : c) if (!m.dead) keep.push_back(m);
  c.swap(keep);
}

// Replace a jump to a short block by a copy of it (gcc bb-reorder duplicates small blocks): "bra L" with
// at most 3 instructions from L up to RET, bra X or a conditional branch (then with a bra to the fall-through behind
// it). Seen in a large C game: loop test at continue, back jump from the middle (5,400 bra to the end), join after if/else.
// JAGC_NODUPTAIL: off.
static int mi_size(const MI& m);
static bool dup_tails(MFunc& f) {
  static const bool off = getenv("JAGC_NODUPTAIL") != nullptr;
  if (off) return false;
  static const int maxn = getenv("JAGC_DUPN") ? atoi(getenv("JAGC_DUPN")) : 3;
  static const int maxb = getenv("JAGC_DUPB") ? atoi(getenv("JAGC_DUPB")) : 1000;   // extra bytes per copy
  // JAGC_HOTFILE: only in the functions listed there (one per line, # comment; tools/hotlist.py makes it from a profile).
  // On a large C game, all functions add 15.7 KB of code; the 36 hot ones (90 % of the cycles) add only a fraction.
  static const std::set<std::string>* hot = [] {
    const char* p = getenv("JAGC_HOTFILE");
    if (!p || !*p) return (std::set<std::string>*)nullptr;
    auto* h = new std::set<std::string>;
    std::ifstream in(p);
    std::string l;
    while (std::getline(in, l)) {
      while (!l.empty() && isspace((unsigned char)l.back())) l.pop_back();
      if (!l.empty() && l[0] != '#') h->insert(l);
    }
    return h;
  }();
  if (hot && !hot->count(f.name)) return false;
  auto& c = f.code;
  bool changed = false;
  for (size_t i = 0; i < c.size(); ++i) {
    if (c[i].dead || c[i].op != "bra" || c[i].sym.empty()) continue;
    size_t j = SIZE_MAX;
    for (size_t q = 0; q < c.size(); ++q)
      if (c[q].op == "LABEL" && c[q].sym == c[i].sym) { j = q; break; }
    if (j == SIZE_MAX || c[j].push != c[i].push) continue;
    std::vector<MI> cp;
    int n = 0;
    bool ok = false;
    size_t q = j + 1;
    for (; q < c.size(); ++q) {
      const MI& m = c[q];
      if (m.dead || m.op == "LINE" || m.op == "LABEL") continue;
      if (m.op == "ASM" || m.op == "SWTAB" || m.op == "dbra" || m.op == "jsr" || m.push != c[i].push) break;
      if (m.a.vol || m.b.vol) break;   // do not duplicate volatile accesses (device reads)
      if (q == i) break;   // own jump (endless loop)
      if (m.op == "RET" || m.op == "bra") { cp.push_back(m); ok = m.op != "bra" || m.sym != c[i].sym; break; }
      if (is_cond_branch(m.op)) {
        cp.push_back(m);
        const int mpush = m.push;   // m becomes invalid when the label is inserted
        // fall-through behind the conditional branch: label there (use an existing one or set a new one)
        size_t r = q + 1;
        while (r < c.size() && (c[r].dead || c[r].op == "LINE")) ++r;
        std::string L;
        if (r < c.size() && c[r].op == "LABEL") L = c[r].sym;
        else {
          L = ".D" + std::to_string(f.nlab++);
          MI lab;
          lab.op = "LABEL";
          lab.sym = L;
          lab.push = mpush;
          c.insert(c.begin() + (long)(q + 1), lab);
          if (i > q) ++i;
        }
        MI b;
        b.op = "bra";
        b.sym = L;
        b.push = mpush;
        cp.push_back(b);
        ok = true;
        break;
      }
      if (++n > maxn) break;
      cp.push_back(m);
    }
    if (!ok) continue;
    int bytes = 0;
    for (auto& m : cp) bytes += mi_size(m);
    if (bytes - 2 > maxb) continue;   // limit code growth (memory up to PROG_END is tight in a large game)
    c.erase(c.begin() + (long)i);   // not only dead: remove_unreachable also follows dead bra
    c.insert(c.begin() + (long)i, cp.begin(), cp.end());
    i += cp.size() - 1;
    changed = true;
  }
  return changed;
}

void peephole(MFunc& f) {
  auto& c = f.code;
  for (int pass = 0; pass < 6; ++pass) {
    remove_unreachable(f);
    drop_unused_labels(f);   // separate unused labels, otherwise dead code behind bra is not cut off
    std::map<std::string, size_t> lab;
    for (size_t i = 0; i < c.size(); ++i)
      if (c[i].op == "LABEL") lab[c[i].sym] = i;
    // jump to jump
    for (auto& m : c) {
      if (!is_branch(m.op) || m.sym.empty() || m.op == "dbra") continue;
      for (int k = 0; k < 8; ++k) {
        auto it = lab.find(m.sym);
        if (it == lab.end()) break;
        size_t j = it->second + 1;
        while (j < c.size() && (c[j].op == "LABEL" || c[j].op == "LINE")) ++j;
        if (j < c.size() && c[j].op == "bra" && c[j].sym != m.sym) m.sym = c[j].sym;
        else break;
      }
    }
    // jump to the next label
    for (size_t i = 0; i < c.size(); ++i) {
      if (!is_branch(c[i].op) || c[i].op == "dbra" || c[i].sym.empty()) continue;
      size_t j = i + 1;
      bool hit = false;
      while (j < c.size() && (c[j].op == "LABEL" || c[j].op == "LINE")) {
        if (c[j].op == "LABEL" && c[j].sym == c[i].sym) hit = true;
        ++j;
      }
      if (hit) c[i].dead = true;
    }
    // bcc L1; bra L2; L1:  ->  b!cc L2
    for (size_t i = 0; i + 1 < c.size(); ++i) {
      if (c[i].dead || !is_cond_branch(c[i].op) || c[i].op == "dbra") continue;
      size_t j = i + 1;
      static const bool skipl = getenv("JAGC_NOBRLINE") == nullptr;   // also across source-line labels
      while (skipl && j + 1 < c.size() && (c[j].op == "LINE" || c[j].dead)) ++j;
      if (c[j].op != "bra" || c[j].dead) continue;
      size_t k = j + 1;
      bool hit = false;
      while (k < c.size() && (c[k].op == "LABEL" || c[k].op == "LINE")) {
        if (c[k].op == "LABEL" && c[k].sym == c[i].sym) hit = true;
        ++k;
      }
      if (!hit) continue;
      static const std::map<std::string, std::string> inv = {
          {"beq", "bne"}, {"bne", "beq"}, {"blt", "bge"}, {"bge", "blt"}, {"ble", "bgt"}, {"bgt", "ble"},
          {"bcs", "bcc"}, {"bcc", "bcs"}, {"bls", "bhi"}, {"bhi", "bls"}, {"bmi", "bpl"}, {"bpl", "bmi"}};
      auto it = inv.find(c[i].op);
      if (it == inv.end()) continue;
      c[i].op = it->second;
      c[i].sym = c[j].sym;
      c[j].dead = true;
    }
    // dead code behind bra/RET up to the next label
    for (size_t i = 0; i < c.size(); ++i) {
      if (c[i].dead || !(c[i].op == "bra" || c[i].op == "SWTAB" || c[i].op == "RET")) continue;
      for (size_t j = i + 1; j < c.size() && c[j].op != "LABEL"; ++j)
        if (c[j].op != "LINE") c[j].dead = true;
    }
    // redundant tst
    for (size_t i = 1; i < c.size(); ++i) {
      MI& t = c[i];
      // Also memory (subq.l #1,4(a4); tst.l 4(a4), where gcc computes in a register): the destination of the
      // preceding instruction, not volatile, without (An)+/-(An); the flags belong to the value just written
      static const bool tstmem = getenv("JAGC_NOTSTMEM") == nullptr;
      const bool mem = tstmem && t.b.is_mem() && t.b.k != Op::POSTINC && t.b.k != Op::PREDEC && t.b.k != Op::PCREL;
      if (t.dead || t.op != "tst" || (t.b.k != Op::REG && !mem) || t.b.vol) continue;
      size_t p = i - 1;
      while (p > 0 && (c[p].dead || c[p].op == "LINE")) --p;
      // Instructions with an address register as destination (adda, suba, addq/subq An, lea, movea) leave the flags alone:
      // look back across them (counting loop with pointer steps: subq #1,d6; subq #4,a1; subq #4,a0; tst d6)
      static const bool skipa = getenv("JAGC_NOTSTSKIPA") == nullptr;
      for (int hop = 0; skipa && !mem && hop < 4 && p > 0; ++hop) {
        const MI& x = c[p];
        const bool an = (x.op == "addq" || x.op == "subq" || x.op == "add" || x.op == "sub" || x.op == "lea" ||
                         x.op == "move") && x.b.k == Op::REG && is_areg(x.b.r) && x.a.k != Op::POSTINC &&
                        x.a.k != Op::PREDEC && !(x.a.k == Op::REG && x.a.r == t.b.r && x.op != "move");
        if (!an) break;
        --p;
        while (p > 0 && (c[p].dead || c[p].op == "LINE")) --p;
      }
      const MI& q = c[p];
      if (mem) {
        if (q.dead || !q.b.same(t.b) || q.b.vol || q.op == "cmp" || q.op == "tst" || q.op == "pea" || q.op == "lea")
          continue;
      } else if (q.dead || q.b.k != Op::REG || q.b.r != t.b.r || is_areg(q.b.r)) continue;
      char qs = q.op == "moveq" || q.op == "swap" || q.op == "muls" || q.op == "mulu" ? 'l' : q.sz;
      if (qs != t.sz) continue;
      // add/sub/neg/shifts set N/Z from the result, but V/C differently from tst: only for eq/ne/mi/pl
      bool nz_only = q.op == "add" || q.op == "addq" || q.op == "sub" || q.op == "subq" || q.op == "neg" ||
                     q.op == "lsl" || q.op == "lsr" || q.op == "asl" || q.op == "asr";
      bool like = sets_flags_like_tst(q) || q.op == "swap" || q.op == "muls" || q.op == "mulu";
      if (!like && !nz_only) continue;
      if (nz_only) {
        // after tst V = 0: bge = bpl, blt = bmi (then N/Z of the computation is enough)
        size_t n0 = i + 1;
        while (n0 < c.size() && (c[n0].dead || c[n0].op == "LINE")) ++n0;
        if (n0 < c.size()) {
          std::string& o0 = c[n0].op;
          if (o0 == "bge") o0 = "bpl";
          else if (o0 == "blt") o0 = "bmi";
          else if (o0 == "sge") o0 = "spl";
          else if (o0 == "slt") o0 = "smi";
        }
        size_t n = i + 1;
        while (n < c.size() && (c[n].dead || c[n].op == "LINE")) ++n;
        if (n >= c.size()) continue;
        const std::string& o = c[n].op;
        bool ok = o == "beq" || o == "bne" || o == "bmi" || o == "bpl" || o == "seq" || o == "sne" || o == "smi" ||
                  o == "spl";
        if (!ok) continue;
      }
      t.dead = true;
    }
    // movea.l Dn,An if An is unchanged since the last movea.l Dn,An in the same block and Dn is too (pointer
    // in d0, one moveal %d0,%a0 per field access). Labels, calls and inline asm forget everything; a conditional
    // branch changes no registers in the fall-through. JAGC_NOMOVEA turns it off.
    static const bool rmovea = getenv("JAGC_NOMOVEA") == nullptr;
    if (rmovea) {
      int eq[16];
      std::fill(eq, eq + 16, -1);
      std::vector<int> u, d;
      for (size_t i = 0; i < c.size(); ++i) {
        MI& m = c[i];
        if (m.dead || m.op == "LINE") continue;
        if (m.op == "LABEL" || m.op == "jsr" || m.op == "ASM" || m.op == "SWTAB" || m.op == "RET" || m.op == "bra") {
          std::fill(eq, eq + 16, -1);
          continue;
        }
        const bool mv = m.op == "move" && m.sz == 'l' && m.a.k == Op::REG && !is_areg(m.a.r) && m.a.r >= 0 &&
                        m.a.r < 8 && m.b.k == Op::REG && is_areg(m.b.r) && m.b.r != SP && m.b.r != A5;
        if (mv && eq[m.b.r] == m.a.r) { m.dead = true; continue; }
        mi_uses_defs(m, f, u, d);
        for (int r : d) {
          if (r < 0 || r >= 16) continue;
          eq[r] = -1;
          for (int k = 8; k < 16; ++k) if (eq[k] == r) eq[k] = -1;
        }
        if (mv) eq[m.b.r] = m.a.r;
      }
    }
    // movea.w X,An; movea.w An,An -> the second has no effect (An is already sign-extended; e.g.
    // moveaw %a0@(38),%a2; moveaw %a2,%a2)
    for (size_t i = 1; i < c.size(); ++i) {
      MI& t = c[i];
      if (t.dead || t.op != "move" || t.sz != 'w' || t.a.k != Op::REG || t.b.k != Op::REG || t.a.r != t.b.r ||
          !is_areg(t.b.r))
        continue;
      size_t p = i - 1;
      while (p > 0 && (c[p].dead || c[p].op == "LINE")) --p;
      const MI& q = c[p];
      if (!q.dead && q.op == "move" && q.sz == 'w' && q.b.k == Op::REG && q.b.r == t.b.r) t.dead = true;
    }
    // Compare without a reader: cmp/tst whose flags the next instruction sets anew (move to Dn/memory, moveq,
    // clr, tst, cmp). Arises when an && with a side that became false after substitution loses the jump (e.g. a
    // mul32 with fits16(a) && fits16(constant)). An address register loaded only for the compare goes with it.
    static const bool dcmp = getenv("JAGC_NODEADCMP") == nullptr;
    for (size_t i = 0; dcmp && i < c.size(); ++i) {
      MI& t = c[i];
      if (t.dead || (t.op != "cmp" && t.op != "tst")) continue;
      auto plain = [](const Op& o) {
        return !o.vol && o.k != Op::POSTINC && o.k != Op::PREDEC;
      };
      if (!plain(t.a) || !plain(t.b)) continue;
      size_t n = i + 1;
      while (n < c.size() && (c[n].dead || c[n].op == "LINE")) ++n;
      if (n >= c.size()) continue;
      const MI& x = c[n];
      bool resets = x.op == "moveq" || x.op == "clr" || x.op == "tst" || x.op == "cmp" ||
                    (x.op == "move" && !(x.b.k == Op::REG && is_areg(x.b.r)));
      if (!resets) continue;
      t.dead = true;
      for (const Op* o : {&t.a, &t.b}) {   // movea X,An only for this compare?
        if (o->k != Op::REG || !is_areg(o->r) || o->r == SP) continue;
        int an = o->r;
        size_t p = i;
        while (p > 0 && (c[p - 1].dead || c[p - 1].op == "LINE")) --p;
        if (p == 0) continue;
        MI& mv = c[p - 1];
        if (mv.op != "move" || mv.b.k != Op::REG || mv.b.r != an || !plain(mv.a)) continue;
        bool dead = false;
        std::vector<int> u, d;
        for (size_t k = i + 1; k < c.size(); ++k) {
          const MI& m = c[k];
          if (m.dead || m.op == "LINE") continue;
          if (m.op == "ASM") {   // inline asm without an address register in the text: An stays untouched
            static const std::regex areg_re("\\b(a[0-7]|sp)\\b");
            if (std::regex_search(m.cmt, areg_re)) break;
            continue;
          }
          if (m.op == "RET") { dead = an == 8 || an == 9; break; }   // a0/a1 are free at return
          if (m.op == "LABEL") continue;   // liveness on this path: a label does not change it
          if (m.op == "SWTAB" || is_branch(m.op)) break;
          mi_uses_defs(m, f, u, d);
          if (std::find(u.begin(), u.end(), an) != u.end()) break;
          if (m.op == "jsr") { dead = an == 8 || an == 9; break; }
          if (std::find(d.begin(), d.end(), an) != d.end()) { dead = true; break; }
        }
        if (!dead && (an == 8 || an == 9)) {   // end of function without a reader: return
          size_t k = i + 1;
          while (k < c.size() && (c[k].dead || c[k].op == "LINE" || c[k].op == "LABEL" ||
                                  (c[k].op == "ASM" && !std::regex_search(c[k].cmt, std::regex("\\b(a[0-7]|sp)\\b"))) ||
                                  [&] { std::vector<int> uu, dd; if (is_branch(c[k].op) || c[k].op == "jsr" || c[k].op == "SWTAB") return false;
                                        mi_uses_defs(c[k], f, uu, dd); return std::find(uu.begin(), uu.end(), an) == uu.end(); }()))
            ++k;
          dead = k >= c.size();
        }
        if (dead) mv.dead = true;
      }
    }
    // lea X,An; move.l An,-(sp) -> pea X if An is dead afterwards (like gcc; default, JAGC_NOPEA turns it off)
    static const bool peaon = getenv("JAGC_NOPEA") == nullptr;
    for (size_t i = 0; peaon && i + 1 < c.size(); ++i) {
      MI& l = c[i];
      if (l.dead || l.op != "lea" || l.b.k != Op::REG || !is_areg(l.b.r) || l.b.r == SP) continue;
      size_t j = i + 1;
      while (j < c.size() && (c[j].dead || c[j].op == "LINE")) ++j;
      if (j >= c.size()) continue;
      MI& mv = c[j];
      int an = l.b.r;
      if (mv.op != "move" || mv.sz != 'l' || mv.a.k != Op::REG || mv.a.r != an || mv.b.k != Op::PREDEC || mv.b.r != SP) continue;
      // An dead? forward in the block: read -> live; written -> dead; call: a0/a1 dead; otherwise assume live
      bool dead = false;
      std::vector<int> u, d;
      for (size_t k = j + 1; k < c.size(); ++k) {
        const MI& m = c[k];
        if (m.dead || m.op == "LINE") continue;
        if (m.op == "LABEL" || m.op == "RET" || m.op == "ASM" || m.op == "SWTAB" || is_branch(m.op)) break;
        mi_uses_defs(m, f, u, d);
        if (std::find(u.begin(), u.end(), an) != u.end()) break;
        if (m.op == "jsr") { dead = an == 8 || an == 9; break; }
        if (std::find(d.begin(), d.end(), an) != d.end()) { dead = true; break; }
      }
      if (!dead) continue;
      mv.op = "pea";
      mv.sz = 'l';
      mv.a = l.a;
      mv.b = Op();
      mv.push = l.push;   // frame references as for lea (before shifting)
      l.dead = true;
    }
    // move X,Dn; move Dn,Y -> move X,Y if Dn is dead afterwards (e.g. move.l 536(a2),d0; move.l d0,-(sp)
    // before calls; move.l 8(a6),d0; move.l d0,d3). Same size, Y not an address register (movea sets no flags),
    // Y does not name Dn, no shared address registers with (An)+/-(An). Flags afterwards are the same (both from the value).
    // JAGC_NOMVMV turns it off.
    static const bool mvmv = getenv("JAGC_NOMVMV") == nullptr;
    for (size_t i = 0; mvmv && i + 1 < c.size(); ++i) {
      MI& a = c[i];
      if (a.dead || a.op != "move" || a.b.k != Op::REG || is_areg(a.b.r) || a.b.r < 0 || a.b.r >= 8) continue;
      if (a.a.k == Op::NONE || (a.a.k == Op::REG && a.a.r == a.b.r)) continue;
      size_t j = i + 1;
      while (j < c.size() && (c[j].dead || c[j].op == "LINE")) ++j;
      if (j >= c.size()) continue;
      MI& b = c[j];
      const int dn = a.b.r;
      if (b.op != "move" || b.sz != a.sz || b.a.k != Op::REG || b.a.r != dn) continue;
      if (b.b.k == Op::NONE || (b.b.k == Op::REG && is_areg(b.b.r)) || b.b.k == Op::SYM_IMM) continue;
      if ((b.b.k == Op::REG && b.b.r == dn) || b.b.r == dn || b.b.x == dn) continue;
      const bool ainc = a.a.k == Op::POSTINC || a.a.k == Op::PREDEC, binc = b.b.k == Op::POSTINC || b.b.k == Op::PREDEC;
      auto areg_of = [](const Op& o, int* r) {
        int n = 0;
        if (o.k == Op::IND || o.k == Op::POSTINC || o.k == Op::PREDEC || o.k == Op::IDX) r[n++] = o.r;
        if (o.k == Op::IDX) r[n++] = o.x;
        if (o.k == Op::FRAME || o.k == Op::ARG) r[n++] = SP;
        return n;
      };
      int ra[2], rb[2];
      int na = areg_of(a.a, ra), nb = areg_of(b.b, rb);
      bool clash = false;
      if (ainc || binc)
        for (int x = 0; x < na; ++x)
          for (int y = 0; y < nb; ++y) clash |= ra[x] == rb[y];
      if (clash) continue;
      bool dead = false;
      std::vector<int> u, d;
      for (size_t k = j + 1; k < c.size(); ++k) {
        const MI& m = c[k];
        if (m.dead || m.op == "LINE") continue;
        if (m.op == "LABEL" || m.op == "ASM" || m.op == "SWTAB" || is_branch(m.op)) break;
        mi_uses_defs(m, f, u, d);
        if (std::find(u.begin(), u.end(), dn) != u.end()) break;
        if (m.op == "jsr") { dead = dn == D0 || dn == D1; break; }
        if (std::find(d.begin(), d.end(), dn) != d.end()) { dead = true; break; }
      }
      if (!dead) continue;
      b.a = a.a;
      b.push = a.push;
      b.a.vol = a.a.vol;
      a.dead = true;
    }
    // move #0,memory -> clr (not for volatile: clr reads first on the 68000); pea (0).w -> clr.l -(sp)
    for (auto& m : c) {
      if (m.dead) continue;
      if (m.op == "move" && m.a.k == Op::IMM && m.a.v == 0 && m.b.is_mem() && !m.b.vol) {
        m.op = "clr";
        m.a = Op();
      } else if (m.op == "pea" && m.a.k == Op::ABS && m.a.sym.empty() && m.a.v == 0) {
        m.op = "clr";
        m.sz = 'l';
        m.b = Op::predec(SP);
        m.a = Op();
      }
    }
    std::vector<MI> keep;
    for (auto& m : c) if (!m.dead) keep.push_back(m);
    c.swap(keep);
  }
  form_postinc(f);
  merge_shifts(f);
  dup_tst_branch(f);
  drop_unused_labels(f);
}

// ---- Branch widths: sizes are estimated upwards; branches that are too far become jmp (m.v = 1)
static int ext_size(const Op& o, char sz) {
  switch (o.k) {
    case Op::IMM: return sz == 'l' ? 4 : 2;
    case Op::SYM_IMM: return 4;
    case Op::ABS: return 4;
    case Op::IND: return o.v ? 2 : 0;
    case Op::IDX: case Op::FRAME: case Op::ARG: case Op::PCREL: return 2;
    default: return 0;
  }
}
static int mi_size(const MI& m) {
  if (m.op == "LABEL" || m.op == "LINE") return 0;
  if (m.op == "RET") return 12;
  if (m.op == "SWTAB") return m.v ? 8 + 6 * (int)m.ops.size() : 10 + 2 * (int)m.ops.size();
  if (m.op == "ASM") {
    int n = 1;
    for (char c : m.cmt) n += c == '\n';
    return 10 * n;
  }
  if (m.op == "dbra") return 4;
  if (m.op == "bra") return m.v ? 6 : 4;
  if (is_branch(m.op)) return m.v ? 8 : 4;
  if (m.op == "jsr") return 2 + (m.a.k == Op::ABS ? 4 : ext_size(m.a, 'l'));
  return 2 + ext_size(m.a, m.sz) + ext_size(m.b, m.sz);
}
// ---- Merging equal tails (cross-jumping like gcc): paths that end with the same instructions and run
// into the same label (bra T or fall-through into T) share one tail; the second jumps with bra into the first.
// After register allocation; instructions must be equal except for comments, also the stack depth.
static bool mi_eq(const MI& x, const MI& y) {
  if (x.op != y.op || x.sz != y.sz || x.push != y.push || x.sym != y.sym || x.v != y.v || x.cmt != y.cmt) return false;
  if (!x.a.same(y.a) || !x.b.same(y.b) || x.a.vol != y.a.vol || x.b.vol != y.b.vol) return false;
  if (x.xuse != y.xuse || x.xdef != y.xdef || x.ops.size() != y.ops.size()) return false;
  for (size_t i = 0; i < x.ops.size(); ++i)
    if (!x.ops[i].same(y.ops[i])) return false;
  return true;
}
static bool cj_stop(const MI& m) {
  return m.op == "LABEL" || m.op == "ASM" || m.op == "SWTAB" || m.op == "RET" || is_branch(m.op) || m.dead;
}
static bool crossjump(MFunc& f) {
  auto& c = f.code;
  bool any = false;
  for (int iter = 0; iter < 8; ++iter) {
    // sources per target: index of the bra; fall-through: index of the label (tail before it)
    std::map<std::string, std::vector<std::pair<size_t, bool>>> src;   // (index, is fall-through)
    for (size_t i = 0; i < c.size(); ++i) {
      if (c[i].op == "bra" && !c[i].sym.empty()) src[c[i].sym].push_back({i, false});
      if (c[i].op == "LABEL" && i > 0) {
        size_t p = i;
        while (p > 0 && c[p - 1].op == "LINE") --p;
        if (p == 0 || c[p - 1].op == "LABEL") continue;
        const MI& q = c[p - 1];
        if (q.op == "bra" || q.op == "RET" || q.op == "SWTAB") continue;
        src[c[i].sym].push_back({i, true});
      }
    }
    std::map<size_t, std::string> insert_at;   // new label before index
    bool changed = false;
    for (auto& kv : src) {
      auto& v = kv.second;
      if (v.size() < 2) continue;
      // keeper: the fall-through, otherwise the first jump
      size_t keep = 0;
      for (size_t k = 0; k < v.size(); ++k)
        if (v[k].second) { keep = k; break; }
      for (size_t k = 0; k < v.size(); ++k) {
        if (k == keep || v[k].second) continue;
        long a = (long)v[keep].first - 1, b = (long)v[k].first - 1;
        long sa = -1;
        std::vector<long> mb;
        int bytes = 0;
        while (a >= 0 && b >= 0) {
          while (a >= 0 && c[a].op == "LINE") --a;
          while (b >= 0 && c[b].op == "LINE") --b;
          if (a < 0 || b < 0 || a == b) break;
          if (cj_stop(c[a]) || cj_stop(c[b]) || !mi_eq(c[a], c[b])) break;
          sa = a;
          mb.push_back(b);
          bytes += mi_size(c[a]);
          --a;
          --b;
        }
        if (mb.empty() || bytes < 2) continue;
        // keeper tail: label before sa (one per place)
        auto it = insert_at.find((size_t)sa);
        std::string L;
        if (it != insert_at.end()) L = it->second;
        else {
          L = ".X" + std::to_string(f.nlab++);
          insert_at[(size_t)sa] = L;
        }
        for (long x : mb) c[x].dead = true;
        // also delete comment lines in the deleted piece
        for (long x = mb.back(); x < (long)v[k].first; ++x)
          if (c[x].op == "LINE") c[x].dead = true;
        c[v[k].first].sym = L;
        changed = true;
      }
    }
    if (!changed) break;
    any = true;
    std::vector<MI> out;
    out.reserve(c.size() + insert_at.size());
    for (size_t i = 0; i < c.size(); ++i) {
      auto it = insert_at.find(i);
      if (it != insert_at.end()) {
        MI l;
        l.op = "LABEL";
        l.sym = it->second;
        l.push = c[i].push;
        out.push_back(l);
      }
      if (!c[i].dead) out.push_back(c[i]);
    }
    c.swap(out);
  }
  return any;
}

static void relax_branches(MFunc& f) {
  auto& c = f.code;
  for (bool ch = true; ch;) {
    ch = false;
    std::vector<int> pos(c.size() + 1, 0);
    std::map<std::string, int> lab;
    int p = 0;
    for (size_t i = 0; i < c.size(); ++i) {
      pos[i] = p;
      if (c[i].op == "LABEL") lab[c[i].sym] = p;
      p += mi_size(c[i]);
    }
    if (p < 30000) return;
    for (size_t i = 0; i < c.size(); ++i) {
      MI& m = c[i];
      if (m.v) continue;
      if (m.op == "SWTAB") {
        int t = pos[i] + 10;
        for (auto& o : m.ops) {
          auto it = lab.find(o.sym);
          if (it != lab.end() && std::abs(it->second - t) > 30000) { m.v = 1; ch = true; break; }
        }
        continue;
      }
      if (!is_branch(m.op) || m.op == "dbra" || m.op == "RET" || m.sym.empty()) continue;
      auto it = lab.find(m.sym);
      if (it == lab.end()) continue;
      if (std::abs(it->second - (pos[i] + 2)) > 30000) { m.v = 1; ch = true; }
    }
  }
}
static const char* inv_branch(const std::string& op) {
  static const std::map<std::string, std::string> inv = {
      {"beq", "bne"}, {"bne", "beq"}, {"blt", "bge"}, {"bge", "blt"}, {"ble", "bgt"}, {"bgt", "ble"},
      {"bcs", "bcc"}, {"bcc", "bcs"}, {"bls", "bhi"}, {"bhi", "bls"}, {"bmi", "bpl"}, {"bpl", "bmi"},
      {"bvs", "bvc"}, {"bvc", "bvs"}};
  return inv.at(op).c_str();
}
// Names from an inline asm line (after gas -> rmac): identifiers that are not registers
static void asm_line_refs(const std::string& line, std::set<std::string>& out) {
  size_t a = line.find_first_not_of(" \t");
  if (a == std::string::npos) return;
  size_t b = line.find_first_of(" \t", a);
  if (b == std::string::npos) return;
  std::string ops = line.substr(b);
  size_t sc = ops.find(';');
  if (sc != std::string::npos) ops = ops.substr(0, sc);
  for (size_t i = 0; i < ops.size();) {
    if (isalpha((unsigned char)ops[i]) || ops[i] == '_') {
      size_t j = i;
      while (j < ops.size() && (isalnum((unsigned char)ops[j]) || ops[j] == '_' || ops[j] == '.')) ++j;
      std::string w = ops.substr(i, j - i);
      bool prev_dot = i > 0 && (ops[i - 1] == '.' || ops[i - 1] == '$' || isdigit((unsigned char)ops[i - 1]));
      std::string l = w;
      for (auto& ch : l) ch = (char)tolower((unsigned char)ch);
      size_t dot = l.find('.');
      std::string base = dot == std::string::npos ? l : l.substr(0, dot);
      if (!prev_dot && valid_rmac_name(base) && base != "w" && base != "l" && base != "b") out.insert(w.substr(0, dot == std::string::npos ? w.size() : dot));
      i = j;
    } else {
      ++i;
    }
  }
}

// ---- Emit a function
static std::string mnemonic(const MI& m) {
  std::string op = m.op;
  bool adst = m.b.k == Op::REG && is_areg(m.b.r);
  if (op == "move" && adst) op = "movea";
  if ((op == "add" || op == "sub" || op == "cmp") && adst) op += "a";
  if (op == "moveq" || op == "swap" || op == "lea" || op == "pea" || op == "jsr" || op == "jmp" || op == "dbra" ||
      op[0] == 's' && op.size() == 3 && op != "sub")
    return op;
  if (is_branch(op)) return op;
  if (op == "muls" || op == "mulu" || op == "divs" || op == "divu") return op + ".w";
  if (m.sz) return op + "." + m.sz;
  return op;
}

std::string emit_function(GenCtx& g, MFunc& f) {
  relax_branches(f);
  int jn = 0;
  Frame fr;
  int off = 0;
  for (auto& s : f.slots) {
    if (s.align >= 2 && (off & 1)) ++off;
    fr.slot_off.push_back(off);
    off += s.size;
  }
  off = (off + 1) & ~1;
  fr.frame = off;
  int nsaved = 0;
  for (int r = 0; r < 16; ++r) if (f.saved & (1u << r)) ++nsaved;
  fr.saved_bytes = nsaved * 4;
  std::ostringstream o;
  for (auto& c : f.comments) o << "; " << c << "\n";
  if (!f.is_static) o << "\t.globl\t" << f.name << "\n";
  o << "\t.even\n" << f.name << ":\n";
  if (fr.frame) {
    if (fr.frame <= 8) o << "\tsubq.l\t#" << fr.frame << ",sp\n";
    else o << "\tlea\t" << -fr.frame << "(sp),sp\n";
  }
  if (nsaved == 1) {
    for (int r = 0; r < 16; ++r) if (f.saved & (1u << r)) o << "\tmove.l\t" << regname(r) << ",-(sp)\n";
  } else if (nsaved > 1) {
    o << "\tmovem.l\t" << reglist(f.saved) << ",-(sp)\n";
  }
  // Fold the stack adjustment right before the return into the epilogue (experiment, switched on by JAGC_EPIF; only 6 places in a large C game):
  // with a frame "movem.l P(sp),..; lea P+saved+frame(sp),sp" instead of "lea P(sp),sp; movem.l (sp)+,..; lea frame(sp),sp"
  // (4 cycles fewer); without saved registers only the sum. Without a frame but with saved registers it does not pay.
  static const bool epif = getenv("JAGC_EPIF") != nullptr;
  std::set<const MI*> folded;
  std::map<const MI*, long long> pre;
  std::set<std::string> lref;   // labels that are jumped to (unused ones before the return may be skipped)
  if (epif && fr.frame)
    for (auto& m : f.code) {
      if (!m.sym.empty() && m.op != "LABEL") lref.insert(m.sym);
      for (auto& x : m.ops) if (!x.sym.empty()) lref.insert(x.sym);
      if (m.op == "ASM") lref.insert("*");   // asm can name labels: be careful
    }
  if (epif && fr.frame)
    for (size_t i = 0; i < f.code.size(); ++i) {
      if (f.code[i].op != "RET") continue;
      size_t p = i;
      while (p > 0 && (f.code[p - 1].op == "LINE" ||
                       (f.code[p - 1].op == "LABEL" && !lref.count(f.code[p - 1].sym) && !lref.count("*"))))
        --p;
      if (p == 0) continue;
      const MI& q = f.code[p - 1];
      long long n = 0;
      if (q.op == "addq" && q.sz == 'l' && q.a.k == Op::IMM && q.b.k == Op::REG && q.b.r == SP) n = q.a.v;
      else if (q.op == "lea" && q.a.k == Op::IND && q.a.r == SP && q.b.k == Op::REG && q.b.r == SP && q.a.sym.empty()) n = q.a.v;
      if (n <= 0) continue;
      folded.insert(&q);
      pre[&f.code[i]] = n;
    }
  auto epilogue = [&](long long P) {
    long long tot = fr.frame;
    if (nsaved == 1) {
      for (int r = 0; r < 16; ++r)
        if (f.saved & (1u << r)) {
          if (P) o << "\tmove.l\t" << P << "(sp)," << regname(r) << "\n";
          else o << "\tmove.l\t(sp)+," << regname(r) << "\n";
        }
    } else if (nsaved > 1) {
      if (P) o << "\tmovem.l\t" << P << "(sp)," << reglist(f.saved) << "\n";
      else o << "\tmovem.l\t(sp)+," << reglist(f.saved) << "\n";
    }
    if (P) tot += P + 4 * nsaved;
    if (tot) {
      if (tot <= 8) o << "\taddq.l\t#" << tot << ",sp\n";
      else o << "\tlea\t" << tot << "(sp),sp\n";
    }
    o << "\trts\n";
  };
  for (auto& m : f.code) {
    if (folded.count(&m)) continue;
    if (m.op == "LINE") {
      std::string t = m.cmt;
      size_t a = t.find_first_not_of(" \t");
      t = a == std::string::npos ? "" : t.substr(a);
      o << "; " << m.v << ": " << t << "\n";
      continue;
    }
    if (m.op == "LABEL") { o << m.sym << ":\n"; continue; }
    if (m.op == "RET") { auto it = pre.find(&m); epilogue(it == pre.end() ? 0 : it->second); continue; }
    if (m.op == "SWTAB" && m.v) {
      // wide table: jmp instructions of 6 bytes
      const char* r = regname(m.a.r);
      o << "\tmulu.w\t#6," << r << "\n";
      o << "\tjmp\t" << m.sym << "(pc," << r << ".l)\n";
      o << m.sym << ":\n";
      for (auto& l : m.ops) o << "\tjmp\t" << l.sym << "\n";
      continue;
    }
    if (m.op == "SWTAB") {
      const char* r = regname(m.a.r);
      o << "\tadd.w\t" << r << "," << r << "\n";
      o << "\tmove.w\t" << m.sym << "(pc," << r << ".w)," << r << "\n";
      o << "\tjmp\t" << m.sym << "(pc," << r << ".w)\n";
      o << m.sym << ":\n";
      for (auto& l : m.ops) o << "\tdc.w\t" << l.sym << "-" << m.sym << "\n";
      continue;
    }
    if (m.op == "ASM") {
      // insert operands, then gas -> rmac
      std::string t;
      const std::string& s = m.cmt;
      for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 1 < s.size()) {
          if (s[i + 1] == '%') { t += '%'; ++i; continue; }
          if (isdigit((unsigned char)s[i + 1])) {
            int k = s[i + 1] - '0';
            ++i;
            MI fake = m;
            fake.sz = 'l';
            t += k < (int)m.ops.size() ? op_text(m.ops[k], fake, fr) : "?";
            continue;
          }
        }
        t += s[i];
      }
      std::istringstream ls(t);
      std::string line;
      o << "\t; asm\n";
      while (std::getline(ls, line)) {
        size_t a = line.find_first_not_of(" \t");
        if (a == std::string::npos) continue;
        std::string t2 = gas_to_rmac(line.substr(a));
        asm_line_refs(t2, g.asm_refs);
        o << "\t" << t2 << "\n";
      }
      continue;
    }
    std::string mn = mnemonic(m);
    o << "\t" << mn;
    std::string a = op_text(m.a, m, fr), b = op_text(m.b, m, fr);
    if (is_branch(m.op)) {
      if (m.op == "dbra") o << "\t" << a << "," << m.sym << "\n";
      else if (m.v && m.op == "bra") o.seekp(-(long)mn.size(), std::ios::cur), o << "jmp\t" << m.sym << "\n";
      else if (m.v) {
        std::string skip = ".J" + std::to_string(jn++);
        o.seekp(-(long)mn.size(), std::ios::cur);
        o << inv_branch(m.op) << ".s\t" << skip << "\n\tjmp\t" << m.sym << "\n" << skip << ":\n";
      } else o << "\t" << m.sym << "\n";
      continue;
    }
    if (!a.empty() && !b.empty()) o << "\t" << a << "," << b;
    else if (!a.empty()) o << "\t" << a;
    else if (!b.empty()) o << "\t" << b;
    o << "\n";
  }
  return o.str();
}

// ---- Unit
static void collect_asm_labels(const std::string& text, std::set<std::string>& defined) {
  std::istringstream ls(text);
  std::string line;
  while (std::getline(ls, line)) {
    size_t c = line.find(':');
    if (c == std::string::npos || line.empty() || isspace((unsigned char)line[0])) continue;
    std::string l = line.substr(0, c);
    if (!l.empty() && l[0] != '.') defined.insert(l);
  }
}

static std::string bytes_line(const std::vector<uint8_t>& d, size_t a, size_t b) {
  std::string s = "\tdc.b\t";
  for (size_t i = a; i < b; ++i) {
    if (i > a) s += ",";
    s += std::to_string(d[i]);
  }
  return s + "\n";
}

static std::string data_body(GenCtx& g, const Obj* o) {
  std::ostringstream s;
  std::vector<Reloc> rel = o->relocs;
  std::sort(rel.begin(), rel.end(), [](const Reloc& a, const Reloc& b) { return a.offset < b.offset; });
  size_t pos = 0;
  const auto& d = o->data;
  for (auto& r : rel) {
    while (pos < (size_t)r.offset) {
      size_t e = std::min((size_t)r.offset, pos + 16);
      s << bytes_line(d, pos, e);
      pos = e;
    }
    std::string tgt = r.target ? g.name_of(r.target) : g.str_name(r.label);
    if (r.target) g.referenced.insert(r.target);
    if (pos & 1) s << "\t; ungerade Lage\n";
    s << "\tdc.l\t" << symoff(tgt, r.addend) << "\n";
    pos += 4;
  }
  while (pos < d.size()) {
    size_t e = std::min(d.size(), pos + 16);
    s << bytes_line(d, pos, e);
    pos = e;
  }
  return s.str();
}

// ---- Inlining (like gcc -O2: small static functions and those called once are put into the caller)
static Obj* direct_callee(Node* call) {
  Node* f = call->a;
  if (f && f->k == N_ADDR && f->a && f->a->k == N_VAR && f->a->obj && unqual(f->a->ty)->k == TY_FUNC) return f->a->obj;
  return nullptr;
}

static bool inl_scalar(TypeP t) {
  t = unqual(t);
  return (is_integer(t) || t->k == TY_PTR || t->k == TY_ENUM) && !t64(t);
}

// body without things tied to the function or frame (labels, asm, va_*, literals in memory)
static bool inl_body_ok(Node* n, int& cnt) {
  if (!n) return true;
  ++cnt;
  switch (n->k) {
    case N_ASM:
      if (n->asm_text.find(':') != std::string::npos) return false;   // own labels would be duplicated
      break;
    case N_GOTO: case N_LABEL: case N_VA_START: case N_VA_ARG: case N_VA_END: case N_VA_COPY:
    case N_RETADDR: case N_COMPOUND_LIT: case N_STMTEXPR: case N_COMPUTED_GOTO: case N_LABEL_ADDR: case N_INIT_LIST:
      return false;
    default: break;
  }
  if (n->k == N_DECL && n->obj && n->obj->init && !inl_body_ok(n->obj->init, cnt)) return false;
  for (Node* x : {n->a, n->b, n->c, n->d})
    if (!inl_body_ok(x, cnt)) return false;
  for (Node* x : n->list)
    if (!inl_body_ok(x, cnt)) return false;
  return true;
}

static void inl_count(Node* n, std::map<const Obj*, std::set<Node*>>& calls, std::set<const Obj*>& addr) {
  if (!n) return;
  if (n->k == N_CALL) {
    if (Obj* c = direct_callee(n)) {
      calls[c].insert(n);   // call sites one by one (subtrees can hang twice, e.g. with +=)
      for (Node* x : n->list) inl_count(x, calls, addr);
      return;
    }
  }
  if (n->obj && n->obj->is_func) addr.insert(n->obj);
  for (Node* x : {n->a, n->b, n->c, n->d}) inl_count(x, calls, addr);
  for (Node* x : n->list) inl_count(x, calls, addr);
  for (auto& ao : n->asm_out) inl_count(ao.e, calls, addr);
  for (auto& ai : n->asm_in) inl_count(ai.e, calls, addr);
  if ((n->k == N_DECL || n->k == N_COMPOUND_LIT) && n->obj && n->obj->init) inl_count(n->obj->init, calls, addr);
}

// Static frequency of call sites (like gcc without a profile): loop body times 10, then/else, ?: and the
// second part of &&/|| half each, switch body a quarter; sum per called function
static void call_w(Node* n, double w, std::map<const Obj*, double>& W) {
  if (!n) return;
  switch (n->k) {
    case N_WHILE: case N_DO:
      call_w(n->a, w * 10, W); call_w(n->b, w * 10, W);
      return;
    case N_FOR:
      call_w(n->d, w, W); call_w(n->a, w * 10, W); call_w(n->b, w * 10, W); call_w(n->c, w * 10, W);
      return;
    case N_IF: case N_COND:
      call_w(n->a, w, W); call_w(n->b, w * 0.5, W); call_w(n->c, w * 0.5, W);
      return;
    case N_LOGAND: case N_LOGOR:
      call_w(n->a, w, W); call_w(n->b, w * 0.5, W);
      return;
    case N_SWITCH:
      call_w(n->a, w, W); call_w(n->b, w * 0.25, W);
      return;
    case N_CALL:
      if (Obj* c = direct_callee(n)) W[c] += w;
      break;
    default: break;
  }
  for (Node* x : {n->a, n->b, n->c, n->d}) call_w(x, w, W);
  for (Node* x : n->list) call_w(x, w, W);
  if ((n->k == N_DECL || n->k == N_COMPOUND_LIT) && n->obj && n->obj->init) call_w(n->obj->init, w, W);
}

static void inl_edges(Node* n, std::set<const Obj*>& out) {
  if (!n) return;
  if (n->k == N_CALL)
    if (Obj* c = direct_callee(n)) out.insert(c);
  for (Node* x : {n->a, n->b, n->c, n->d}) inl_edges(x, out);
  for (Node* x : n->list) inl_edges(x, out);
  if (n->k == N_DECL && n->obj && n->obj->init) inl_edges(n->obj->init, out);
}

// ---- Partial inlining (like gcc ipa-split): if a candidate that is too big begins with "if (c) return e;", only
// this head is inlined, the rest moves to its own function name.part, which the head calls.
static bool split_ok(Node* n, bool head) {
  if (!n) return true;
  switch (n->k) {
    case N_LABEL: case N_GOTO: case N_SWITCH: case N_CASE: case N_DEFAULT: case N_DECL: case N_STMTEXPR:
    case N_COMPOUND_LIT: case N_COMPUTED_GOTO: case N_LABEL_ADDR: case N_VA_START: case N_VA_ARG: case N_VA_END:
    case N_VA_COPY: case N_RETADDR:
      return false;
    case N_ASSIGN: case N_OPASSIGN: case N_PREINC: case N_PREDEC: case N_POSTINC: case N_POSTDEC:
      if (head) return false;
      break;
    default:
      break;
  }
  if (head && n->k == N_ASM && !n->asm_out.empty()) return false;
  for (Node* x : {n->a, n->b, n->c, n->d})
    if (!split_ok(x, head)) return false;
  for (Node* x : n->list)
    if (!split_ok(x, head)) return false;
  for (auto& ao : n->asm_out)
    if (!split_ok(ao.e, head)) return false;
  for (auto& ai : n->asm_in)
    if (!split_ok(ai.e, head)) return false;
  return true;
}

static Node* split_clone(Unit& u, Node* n, const std::map<const Obj*, Obj*>& m) {
  if (!n) return nullptr;
  u.nodes.push_back(std::make_unique<Node>(*n));
  Node* c = u.nodes.back().get();
  auto it = m.find(n->obj);
  if (it != m.end()) c->obj = it->second;
  c->a = split_clone(u, n->a, m);
  c->b = split_clone(u, n->b, m);
  c->c = split_clone(u, n->c, m);
  c->d = split_clone(u, n->d, m);
  for (auto& x : c->list) x = split_clone(u, x, m);
  for (auto& ao : c->asm_out) ao.e = split_clone(u, ao.e, m);
  for (auto& ai : c->asm_in) ai.e = split_clone(u, ai.e, m);
  return c;
}

// Splits o if the shape fits; returns the new body (o->body stays unchanged) and creates part.
static Node* split_body(Unit& u, Obj* o, Obj*& part) {
  Node* b = o->body;
  if (!b || b->k != N_BLOCK || b->list.size() < 2 || !o->locals.empty()) return nullptr;
  Node* h = b->list[0];
  if (h->k != N_IF || h->c) return nullptr;
  Node* r = h->b;
  if (r && r->k == N_BLOCK && r->list.size() == 1) r = r->list[0];
  if (!r || r->k != N_RETURN || !split_ok(h->a, true) || !split_ok(r, true)) return nullptr;
  for (size_t i = 1; i < b->list.size(); ++i)
    if (!split_ok(b->list[i], false)) return nullptr;
  u.objs.push_back(std::make_unique<Obj>(*o));
  part = u.objs.back().get();
  part->name = o->name + ".part";
  part->asm_name.clear();
  part->is_inline = false;
  part->always_inline = false;
  part->noinline = true;
  part->is_static = true;
  part->params.clear();
  std::map<const Obj*, Obj*> m;
  for (Obj* p : o->params) {
    u.objs.push_back(std::make_unique<Obj>(*p));
    Obj* q = u.objs.back().get();
    m[p] = q;
    part->params.push_back(q);
  }
  u.nodes.push_back(std::make_unique<Node>(*b));
  Node* pb = u.nodes.back().get();
  pb->list.clear();
  for (size_t i = 1; i < b->list.size(); ++i) pb->list.push_back(split_clone(u, b->list[i], m));
  part->body = pb;
  // new body: { if (c) return e; return part(params); }
  u.types.push_back(std::make_unique<Type>());
  TypeP pt = u.types.back().get();
  pt->k = TY_PTR;
  pt->size = 4;
  pt->base = o->ty;
  auto mk = [&](NK k, Node* at) {
    u.nodes.push_back(std::make_unique<Node>());
    Node* n = u.nodes.back().get();
    n->k = k;
    n->file = at->file;
    n->line = at->line;
    return n;
  };
  Node* fv = mk(N_VAR, b);
  fv->obj = part;
  fv->ty = o->ty;
  Node* fa = mk(N_ADDR, b);
  fa->a = fv;
  fa->ty = pt;
  Node* call = mk(N_CALL, b);
  call->a = fa;
  TypeP rt = unqual(unqual(o->ty)->base);
  call->ty = rt;
  for (Obj* p : o->params) {
    Node* v = mk(N_VAR, b);
    v->obj = p;
    v->ty = p->ty;
    call->list.push_back(v);
  }
  Node* nb = mk(N_BLOCK, b);
  nb->ty = b->ty;
  nb->list.push_back(h);
  if (rt->k == TY_VOID) {
    Node* ex = mk(N_EXPR, b);
    ex->a = call;
    nb->list.push_back(ex);
    nb->list.push_back(mk(N_RETURN, b));
  } else {
    Node* ret = mk(N_RETURN, b);
    ret->a = call;
    nb->list.push_back(ret);
  }
  return nb;
}

static int body_bytes(GenCtx& g, Obj* o) {
  int bytes = 1 << 20;
  try {
    MFunc f;
    isel_function(g, o, f);
    std::string err;
    if (regalloc(f, err)) {
      peephole(f);
      bytes = 0;
      for (auto& m : f.code) bytes += mi_size(m);
      bytes -= 12 + 4 * (int)o->params.size();
    }
  } catch (GenError&) {
  }
  return bytes;
}

// Constant arguments (like gcc ipa-cp): if a parameter of a static function whose address is never taken gets
// the same integer constant at all call sites, it counts as that constant in the body (calling convention unchanged).
static long long ip_wrap(long long v, int s, bool sg) {
  if (s >= 8) return v;
  unsigned long long m = (1ull << (8 * s)) - 1, x = (unsigned long long)v & m;
  if (sg && (x >> (8 * s - 1)) & 1) x |= ~m;
  return (long long)x;
}
static bool ip_fold(Node* n, long long& v) {
  if (!n || !n->ty) return false;
  TypeP t = unqual(n->ty);
  if (!(is_integer(t) || t->k == TY_ENUM) || t64(t)) return false;
  if (n->k == N_NUM) { v = n->val; return true; }
  if (n->k == N_CAST && ip_fold(n->a, v)) { v = ip_wrap(v, tsize(t), tsigned(t)); return true; }
  if (n->k == N_NEG && ip_fold(n->a, v)) { v = ip_wrap(-v, tsize(t), tsigned(t)); return true; }
  return false;
}
static void plan_ipcp(GenCtx& g, Unit& u, const std::map<const Obj*, std::set<Node*>>& calls,
                      const std::set<const Obj*>& addr) {
  if (getenv("JAGC_NOIPCP")) return;
  // address taken also through data tables (relocs) and names in inline asm
  std::set<const Obj*> data_ref;
  for (Obj* o : u.globals)
    for (auto& r : o->relocs)
      if (r.target) data_ref.insert(r.target);
  std::string asm_all;
  for (auto& a : u.toplevel_asm) asm_all += a + (char)10;
  std::function<void(Node*)> walk = [&](Node* n) {
    if (!n) return;
    if (n->k == N_ASM) asm_all += n->asm_text + (char)10;
    for (Node* x : {n->a, n->b, n->c, n->d}) walk(x);
    for (Node* x : n->list) walk(x);
  };
  for (Obj* o : u.globals) {
    if (o->is_func && o->body) walk(o->body);
    if (o->init) walk(o->init);
  }
  for (Obj* o : u.globals) {
    if (!o->is_func || !o->is_def || !o->body || !o->is_static || addr.count(o) || data_ref.count(o) ||
        asm_all.find(o->name) != std::string::npos)
      continue;
    TypeP ft = unqual(o->ty);
    if (ft->variadic || ft->oldstyle) continue;
    auto it = calls.find(o);
    if (it == calls.end() || it->second.empty()) continue;
    for (size_t i = 0; i < o->params.size(); ++i) {
      Obj* p = o->params[i];
      TypeP pt = unqual(p->ty);
      if (p->addr_taken || pt->is_volatile || !(is_integer(pt) || pt->k == TY_ENUM) || t64(pt)) continue;
      bool ok = true, have = false;
      long long val = 0;
      for (Node* c : it->second) {
        long long v;
        if (c->list.size() != o->params.size() || !ip_fold(c->list[i], v)) { ok = false; break; }
        v = ip_wrap(v, tsize(pt), tsigned(pt));
        if (have && v != val) { ok = false; break; }
        val = v;
        have = true;
      }
      if (ok && have) g.ipcp[p] = val;
    }
  }
}

// ---- Mod/Ref (like gcc ipa-modref/ipa-reference): what can a function write at most? Directly written
// global objects (root of the write target), otherwise the type of the write; calls take over the target's set,
// unknown targets (extern, pointer, asm) make everything possible. Fixed point over the unit's call graph.
static const Obj* mr_root(Node* l) {
  while (l) {
    if (l->k == N_VAR) return l->obj;
    if (l->k == N_MEMBER) { l = l->a; continue; }
    if (l->k == N_DEREF && l->a && (l->a->k == N_ADD || l->a->k == N_SUB)) {
      Node* b = l->a->a;
      if (b && b->k == N_ADDR && b->a && unqual(b->a->ty)->k == TY_ARRAY) { l = b->a; continue; }
      if (l->a->k == N_ADD && l->a->b && l->a->b->k == N_ADDR && l->a->b->a && unqual(l->a->b->a->ty)->k == TY_ARRAY) {
        l = l->a->b->a;
        continue;
      }
      return nullptr;
    }
    if (l->k == N_DEREF && l->a && l->a->k == N_ADDR && l->a->a) { l = l->a->a; continue; }
    return nullptr;
  }
  return nullptr;
}
static void mr_walk(Node* n, GenCtx::ModRef& m, std::set<const Obj*>& callees) {
  if (!n || m.all) return;
  switch (n->k) {
    case N_ASM: case N_COMPUTED_GOTO: case N_VA_START: case N_VA_ARG: case N_VA_END: case N_VA_COPY:
      m.all = true;
      return;
    case N_CALL: {
      Obj* c = direct_callee(n);
      if (!c || !c->is_def || !c->body) { m.all = true; return; }
      callees.insert(c);
      break;
    }
    case N_ASSIGN: case N_OPASSIGN: case N_PREINC: case N_PREDEC: case N_POSTINC: case N_POSTDEC: {
      Node* l = n->a;
      const Obj* r = mr_root(l);
      if (r) {
        if (!r->is_local || r->is_static) m.objs.insert(r);
      } else if (l && l->ty) {
        if (is_record(unqual(l->ty))) { m.all = true; return; }
        m.tys[type_str(l->ty)] = l->ty;
      } else {
        m.all = true;
        return;
      }
      break;
    }
    default: break;
  }
  for (Node* x : {n->a, n->b, n->c, n->d}) mr_walk(x, m, callees);
  for (Node* x : n->list) mr_walk(x, m, callees);
  if ((n->k == N_DECL || n->k == N_COMPOUND_LIT) && n->obj && n->obj->init) mr_walk(n->obj->init, m, callees);
}
static void plan_modref(GenCtx& g, Unit& u) {
  if (getenv("JAGC_NOMODREF")) return;
  std::map<const Obj*, std::set<const Obj*>> cg;
  for (Obj* o : u.globals)
    if (o->is_func && o->is_def && o->body) {
      auto& m = g.modref[o];
      mr_walk(o->body, m, cg[o]);
      // struct return through a hidden result, struct parameters: be careful
      if (is_record(unqual(unqual(o->ty)->base)) || unqual(unqual(o->ty)->base)->k == TY_LDOUBLE) m.all = true;  // E159
    }
  bool ch = true;
  while (ch) {
    ch = false;
    for (auto& [f, cs] : cg) {
      auto& m = g.modref[f];
      if (m.all) continue;
      for (const Obj* c : cs) {
        auto it = g.modref.find(c);
        if (it == g.modref.end() || it->second.all) { m.all = true; ch = true; break; }
        for (const Obj* x : it->second.objs) if (m.objs.insert(x).second) ch = true;
        for (auto& [k, t] : it->second.tys) if (m.tys.emplace(k, t).second) ch = true;
      }
    }
  }
}

// Which functions are inlined? Small (node count roughly like gcc: inline 80, otherwise 30), called once
// (no address taken, up to 600) or always_inline; never recursive (cycles among the candidates drop out).
static void plan_inline(GenCtx& g, Unit& u) {
  std::map<const Obj*, std::set<Node*>> calls;
  std::set<const Obj*> addr;
  std::vector<Obj*> cands;
  std::vector<std::tuple<int, int, Obj*>> grow;   // (bytes, growth, function)
  for (Obj* o : u.globals)
    if (o->is_func && o->is_def && o->body) inl_count(o->body, calls, addr);
  plan_ipcp(g, u, calls, addr);
  for (Obj* o : u.globals) {
    // also global functions of the unit (the copy stays; like gcc, which sees a large game as one unit), JAGC_NOINLGLOB turns it off
    static const bool glob = getenv("JAGC_NOINLGLOB") == nullptr;
    if (!o->is_func || !o->is_def || !o->body || (!o->is_static && !glob) || o->noinline || !o->asm_reg.empty())
      continue;
    TypeP ft = unqual(o->ty);
    if (ft->variadic || ft->oldstyle) continue;
    TypeP rt = unqual(ft->base);
    if (rt->k != TY_VOID && !inl_scalar(rt)) continue;
    bool ok = true;
    for (Obj* p : o->params)
      if (p->addr_taken || p->ty->is_volatile || !inl_scalar(p->ty)) ok = false;
    for (Obj* l : o->locals)
      if (l->addr_taken || l->ty->is_volatile || l->is_static || !inl_scalar(l->ty)) ok = false;
    int cnt = 0;
    if (!ok || !inl_body_ok(o->body, cnt)) continue;
    cands.push_back(o);
  }
  // Estimate size like gcc after code generation: compile the candidate once without inlining (bytes without return
  // and parameter loading). Small means: not larger than the call (arguments, jsr, cleanup, result).
  for (Obj* o : cands) {
    int bytes = 1 << 20;
    try {
      MFunc f;
      isel_function(g, o, f);
      std::string err;
      if (regalloc(f, err)) {
        peephole(f);
        bytes = 0;
        for (auto& m : f.code) bytes += mi_size(m);
        bytes -= 12 + 4 * (int)o->params.size();
      }
    } catch (GenError&) {
    }
    int np = (int)o->params.size();
    // not declared inline: like gcc -O2 (max-inline-insns-auto) a small allowance, JAGC_INLAUTO=n bytes
    // (measured on a large C game: 32 -> 256 with globals and a budget of 4096: 310.1 k -> 304.9 k minimum cycles, end $AF4A0 of $B2000)
    static int inl_auto = getenv("JAGC_INLAUTO") ? atoi(getenv("JAGC_INLAUTO")) : 256;
    bool small = bytes <= 12 + 4 * np + (o->is_inline ? 108 : inl_auto);
    bool once = calls[o].size() == 1 && !addr.count(o) && o->is_static;
    if (const char* dbg = getenv("JAGC_INLDBG"))   // file to which the decisions are appended
      if (FILE* df = fopen(dbg, "a")) {
      fprintf(df, "inl %s %d B, %d calls%s%s\n", o->name.c_str(), bytes, (int)calls[o].size(), small ? " small" : "",
              once ? " once" : "");
      fclose(df);
      }
    int call = 12 + 4 * np;
    if (o->always_inline || once || bytes <= call) g.inl.insert(o);
    else if (small) grow.push_back({bytes, (bytes - call) * (int)calls[o].size(), o});
  }
  // Limit growth (like gcc inline-unit-growth): functions declared inline that are larger than their call,
  // by ascending size, until the estimated growth of the unit (body minus call, per call site) reaches the
  // budget. Default 2048 bytes per unit (room up to PROG_END; measured on a large C game with 512: 913 k cycles per game tick, end $B02A0; 2048: 886 k, $B10C0; unlimited: 881 k, $B1F20), JAGC_INLGROW=n changes it.
  int budget = 4096;   // (8192 exceeds PROG_END)
  if (const char* b = getenv("JAGC_INLGROW")) budget = atoi(b);
  // Order: by size (default) or with JAGC_INLHOT by growth per estimated call (307.1 k against 304.9 k
  // by size; the static estimate hits the hot call sites badly)
  static const bool bysize = getenv("JAGC_INLHOT") == nullptr;
  std::map<const Obj*, double> W;
  for (Obj* o : u.globals)
    if (o->is_func && o->is_def && o->body) call_w(o->body, 1.0, W);
  auto bad = [&](const auto& x) { return (std::get<1>(x) + 1.0) / (W[std::get<2>(x)] + 1e-3); };
  std::sort(grow.begin(), grow.end(), [&](const auto& x, const auto& y) {
    if (!bysize) {
      double bx = bad(x), by = bad(y);
      if (bx != by) return bx < by;
    }
    return std::get<0>(x) != std::get<0>(y) ? std::get<0>(x) < std::get<0>(y) : std::get<2>(x)->name < std::get<2>(y)->name;
  });
  for (auto& [bytes, gr, o] : grow) {
    bool take = gr <= budget;
    if (take) {
      budget -= gr;
      g.inl.insert(o);
    }
    if (const char* dbg = getenv("JAGC_INLDBG"))
      if (FILE* df = fopen(dbg, "a")) {
        fprintf(df, "budget %s %d B, growth %d: %s\n", o->name.c_str(), bytes, gr, take ? "yes" : "no");
        fclose(df);
      }
  }
  // Partial inlining of the remaining candidates with several call sites (own budget, JAGC_SPLITGROW, 0 = off)
  int sbudget = 2048;
  if (const char* b = getenv("JAGC_SPLITGROW")) sbudget = atoi(b);
  for (Obj* o : cands) {
    if (g.inl.count(o) || calls[o].size() < 2 || addr.count(o) || sbudget <= 0 || !o->is_static) continue;
    Obj* part = nullptr;
    Node* nb = split_body(u, o, part);
    if (!nb) continue;
    Node* old_body = o->body;
    o->body = nb;
    int bytes = body_bytes(g, o);
    int np = (int)o->params.size();
    int gr = (bytes - (12 + 4 * np)) * (int)calls[o].size();
    if (const char* dbg = getenv("JAGC_INLDBG"))
      if (FILE* df = fopen(dbg, "a")) {
        fprintf(df, "split %s %d B, %d calls, growth %d\n", o->name.c_str(), bytes, (int)calls[o].size(), gr);
        fclose(df);
      }
    if (bytes <= 12 + 4 * np + 40 && gr <= sbudget) {
      sbudget -= gr;
      u.globals.push_back(part);
      g.inl.insert(o);
    } else {
      o->body = old_body;
    }
  }
  // remove cycles
  std::map<const Obj*, std::set<const Obj*>> ed;
  for (const Obj* o : g.inl) inl_edges(o->body, ed[o]);
  bool ch = true;
  while (ch) {
    ch = false;
    for (const Obj* o : std::set<const Obj*>(g.inl)) {
      std::set<const Obj*> seen;
      std::vector<const Obj*> st(ed[o].begin(), ed[o].end());
      bool cyc = false;
      while (!st.empty() && !cyc) {
        const Obj* x = st.back();
        st.pop_back();
        if (x == o) cyc = true;
        if (!g.inl.count(x) || !seen.insert(x).second) continue;
        for (const Obj* y : ed[x]) st.push_back(y);
      }
      if (cyc) { g.inl.erase(o); ch = true; }
    }
  }
}

const Obj* GenCtx::inline_target(Node* call) const {
  Obj* c = direct_callee(call);
  if (!c || !inl.count(c)) return nullptr;
  if (call->list.size() != c->params.size()) return nullptr;
  for (size_t i = 0; i < call->list.size(); ++i)
    if (!call->list[i]->ty || tsize(call->list[i]->ty) != tsize(c->params[i]->ty) || !inl_scalar(call->list[i]->ty))
      return nullptr;
  return c;
}

static void walk_refs(Node* n, std::set<Obj*>& out, const GenCtx* g = nullptr) {
  if (!n) return;
  if (g && n->k == N_CALL)
    if (const Obj* c = g->inline_target(n)) {
      for (auto* x : n->list) walk_refs(x, out, g);
      walk_refs(c->body, out, g);
      return;
    }
  if (n->obj) out.insert(n->obj);
  walk_refs(n->a, out, g);
  walk_refs(n->b, out, g);
  walk_refs(n->c, out, g);
  walk_refs(n->d, out, g);
  for (auto* x : n->list) walk_refs(x, out, g);
  for (auto& ao : n->asm_out) walk_refs(ao.e, out, g);
  for (auto& ai : n->asm_in) walk_refs(ai.e, out, g);
  if ((n->k == N_DECL || n->k == N_COMPOUND_LIT) && n->obj && n->obj->init) walk_refs(n->obj->init, out, g);
}

GenResult gen_unit(Unit& u, const std::vector<std::string>& files, const std::string& src_name) {
  GenResult res;
  GenCtx g(u, files);
  std::ostringstream text, data, bss, rodata;
  // names of the global objects first (fixed names)
  for (Obj* o : u.globals)
    if (!o->is_static && !o->is_local && o->asm_reg.empty()) g.name_of(o);
  std::set<std::string> asm_defined;
  for (auto& a : u.toplevel_asm) collect_asm_labels(a, asm_defined);
  if (!getenv("JAGC_NOINLINE")) plan_inline(g, u);
  plan_modref(g, u);
  // reachability: from all non-static definitions
  std::vector<Obj*> work;
  std::set<Obj*> done;
  for (Obj* o : u.globals) {
    if (!o->is_def || !o->asm_reg.empty()) continue;
    bool inline_only = o->is_func && o->is_inline && !o->is_static;
    // JAGC_KEEP=a,b: always emit these functions (hand-written versions call static functions, which jagc otherwise
    // inlines everywhere and omits; the game build collects them from "; jagc-keep" in the hand-written versions)
    static const std::set<std::string> keep = [] {
      std::set<std::string> s;
      if (const char* k = getenv("JAGC_KEEP")) {
        std::string x;
        for (const char* c = k;; ++c) {
          if (*c == ',' || !*c) { if (!x.empty()) s.insert(x); x.clear(); if (!*c) break; }
          else x += *c;
        }
      }
      return s;
    }();
    if ((!o->is_static && !inline_only) || o->used || (o->is_func && keep.count(o->name))) work.push_back(o);
  }
  std::vector<Obj*> funcs, datas;
  while (!work.empty()) {
    Obj* o = work.back();
    work.pop_back();
    if (!done.insert(o).second) continue;
    std::set<Obj*> refs;
    if (o->is_func) {
      funcs.push_back(o);
      walk_refs(o->body, refs, &g);
    } else {
      datas.push_back(o);
      for (auto& r : o->relocs) if (r.target) refs.insert(r.target);
    }
    for (Obj* r : refs) {
      if (r->is_local && !r->is_static) continue;
      if (r->is_def && !done.count(r)) work.push_back(r);
    }
  }
  // functions in source order
  std::map<Obj*, size_t> order;
  for (size_t i = 0; i < u.globals.size(); ++i) order[u.globals[i]] = i;
  std::sort(funcs.begin(), funcs.end(), [&](Obj* a, Obj* b) { return order[a] < order[b]; });
  std::sort(datas.begin(), datas.end(), [&](Obj* a, Obj* b) { return order[a] < order[b]; });

  text << "; " << src_name << " -> 68000 (jagc, C5)\n";
  text << "; generated from C; calling convention as gcc m68k-elf (arguments on the stack, result in d0)\n\n";
  text << "\t.68000\n\t.text\n\n";
  // Measuring aid: JAGC_PAD=n padding bytes at the start of the code of each unit (shift the position of all functions to
  // average out position-dependent fetch costs in the minimum cycles)
  if (const char* pd = getenv("JAGC_PAD"))
    if (int n = atoi(pd) & ~1; n > 0) text << "\tdcb.b\t" << n << ",0\n\n";
  for (Obj* fn : funcs) {
    MFunc f;
    try {
      isel_function(g, fn, f);
      std::string err;
      if (!regalloc(f, err)) throw GenError(err);
      peephole(f);
      if (crossjump(f)) peephole(f);
      if (dup_tails(f)) peephole(f);
      hoist_gaddr(f);
      // end unreachable (no RET any more): callers treat the call as a terminator, like gcc
      if (std::none_of(f.code.begin(), f.code.end(), [](const MI& m) { return m.op == "RET"; })) g.noreturn.insert(fn);
      std::string loc = fn->file >= 0 && fn->file < (int)files.size() ? files[fn->file] : "";
      size_t sl = loc.find_last_of("/\\");
      if (sl != std::string::npos) loc = loc.substr(sl + 1);
      f.comments.push_back(std::string(80 - 2, '-'));
      f.comments.push_back(type_str(fn->ty).empty() ? fn->name : fn->name + ": " + type_str(fn->ty));
      f.comments.push_back(loc + ":" + std::to_string(fn->line));
      text << emit_function(g, f) << "\n";
    } catch (GenError& e) {
      res.errors.push_back(e.what());
    }
  }
  for (auto& a : u.toplevel_asm) {
    text << "; top-level asm (gas -> rmac)\n";
    std::istringstream ls(a);
    std::string line;
    while (std::getline(ls, line)) {
      size_t b = line.find_first_not_of(" \t");
      if (b == std::string::npos) continue;
      bool lab = !isspace((unsigned char)line[0]) && line.find(':') != std::string::npos;
      text << (lab ? "" : "\t") << gas_to_rmac(line.substr(b)) << "\n";
    }
    text << "\n";
  }
  // Data
  for (Obj* o : datas) {
    TypeP t = o->ty;
    while (unqual(t)->k == TY_ARRAY) t = unqual(t)->base;
    bool allzero = true;
    for (auto b : o->data) if (b) { allzero = false; break; }
    if (!o->relocs.empty()) allzero = false;
    int size = unqual(o->ty)->size;
    int al = std::max(o->align, o->ty->align);
    std::string n = g.name_of(o);
    std::ostringstream* sec = (!o->has_init || allzero) ? &bss : (t->is_const ? &rodata : &data);
    if (!o->is_static) *sec << "\t.globl\t" << n << "\n";
    // alignment like gcc (aligned(8): Tom and the blitter read phrases, e.g. hittype, ps)
    if (al >= 8) *sec << "\t.phrase\n";
    else if (al >= 4) *sec << "\t.long\n";
    else if (al >= 2) *sec << "\t.even\n";
    *sec << n << ":\t\t\t; " << type_str(o->ty) << "\n";
    if (sec == &bss) *sec << "\tds.b\t" << size << "\n";
    else *sec << data_body(g, o);
  }
  // Literals
  for (auto& s : u.strings) {
    auto it = g.str_label.find(s.first);
    if (it == g.str_label.end()) continue;
    std::vector<uint8_t> d(s.second.begin(), s.second.end());
    d.push_back(0);
    std::string vis;
    for (unsigned char c : s.second) vis += (c >= 32 && c < 127 && c != '"') ? (char)c : '.';
    rodata << it->second << ":\t\t\t; \"" << vis << "\"\n" << bytes_line(d, 0, d.size());
  }
  std::string ro = rodata.str();
  if (!ro.empty()) text << "; Konstanten (rodata)\n" << ro << "\n";
  std::string dd = data.str(), bb = bss.str();
  if (!dd.empty()) text << "\t.data\n" << dd << "\n";
  if (!bb.empty()) text << "\t.bss\n" << bb << "\n";
  // foreign names
  std::set<std::string> ext;
  for (const Obj* o : g.referenced)
    if (!o->is_def && o->asm_reg.empty()) ext.insert(g.name_of(o));
  for (auto& n : g.used_names)
    if (n.rfind("__", 0) == 0 && n.rfind("__jc_", 0) != 0) {
      bool def = asm_defined.count(n) > 0;
      for (Obj* f : funcs) if (g.name_of(f) == n) def = true;
      if (!def && (n.find("si3") != std::string::npos || n.find("di3") != std::string::npos)) ext.insert(n);
    }
  for (auto& n : g.asm_refs) {
    bool def = asm_defined.count(n) > 0;
    for (Obj* o : u.globals)
      if (o->is_def && g.names.count(o) && g.names[o] == n) def = true;
    if (!def && !g.str_label.count(n)) ext.insert(n);
  }
  for (auto& n : asm_defined) ext.erase(n);
  std::string head;
  for (auto& n : ext) head += "\t.extern\t" + n + "\n";
  res.undef.assign(ext.begin(), ext.end());
  res.text = head + text.str();
  res.ok = res.errors.empty();
  return res;
}

}  // namespace jagc
