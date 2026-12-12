// jagasm: listing (-l, readable like rmac -l, for jagrun --lst) and errata warnings after
// assembly. Own code. Both read only the processed lines (macros expanded, skipped conditionals
// without bytes) and do not change any output bytes.
#include <cstdint>
#include <cctype>
#include <cstdio>
#include <map>
#include <regex>
#include <set>

#include "asm/asm_impl.h"

namespace jasm {

namespace {

std::string strip_comment(const std::string& t) {
  char q = 0;
  for (size_t i = 0; i < t.size(); ++i) {
    char c = t[i];
    if (q) { if (c == q) q = 0; continue; }
    if (c == '"' || c == '\'') { q = c; continue; }
    if (c == ';' || (c == '/' && i + 1 < t.size() && t[i + 1] == '/')) return t.substr(0, i);  // '//' comment as in rmac
  }
  return t;
}

struct RIns {
  const ListRec* r;
  std::string op;                 // instruction word, lower case
  std::vector<std::string> ops;   // operands, lower case, without white space
  bool label = false;             // label on this line or on a line since the previous instruction
};

// instruction word and operands of a JRISC line; false if there is none (directive, data, macro call)
bool split_ins(const std::string& text, RIns& out, bool& label) {
  std::string t = strip_comment(text);
  size_t i = 0;
  auto ident = [&](size_t& k) {
    size_t s = k;
    while (k < t.size() && (isalnum((unsigned char)t[k]) || t[k] == '_' || t[k] == '.' || t[k] == '@' || t[k] == '?')) ++k;
    return t.substr(s, k - s);
  };
  while (i < t.size() && (t[i] == ' ' || t[i] == '\t')) ++i;
  size_t k = i;
  std::string w = ident(k);
  if (!w.empty() && k < t.size() && t[k] == ':') {
    label = true;
    ++k;
    if (k < t.size() && t[k] == ':') ++k;
    i = k;
    while (i < t.size() && (t[i] == ' ' || t[i] == '\t')) ++i;
    k = i;
    w = ident(k);
  }
  if (w.empty() || w[0] == '.') return false;
  for (char& c : w) c = (char)tolower((unsigned char)c);
  out.op = w;
  std::string rest = t.substr(k), cur;
  int depth = 0;
  for (char c : rest) {
    if (c == ' ' || c == '\t') continue;
    if (c == '(') ++depth;
    if (c == ')') --depth;
    if (c == ',' && depth == 0) { out.ops.push_back(cur); cur.clear(); continue; }
    cur += (char)tolower((unsigned char)c);
  }
  if (!cur.empty()) out.ops.push_back(cur);
  return true;
}

bool is_reg(const std::string& s) {
  if (s.size() < 2 || s[0] != 'r') return false;
  for (size_t i = 1; i < s.size(); ++i)
    if (!isdigit((unsigned char)s[i])) return false;
  return true;
}

// write the destination through the ALU, multiplier, divider or a load
const std::set<std::string> kAlu = {"add", "addc", "addq", "addqt", "sub", "subc", "subq", "subqt", "neg", "and", "or",
                                    "xor", "not", "bset", "bclr", "mult", "imult", "imultn", "resmac", "div", "abs", "sh",
                                    "shlq", "shrq", "sha", "sharq", "ror", "rorq", "sat8", "sat16", "sat16s", "sat24",
                                    "sat32s", "normi", "mmult", "addqmod", "subqmod", "mirror", "load", "loadb", "loadw"};
const std::set<std::string> kOver = {"move", "moveq", "movefa"};
const std::set<std::string> kLong = {"load", "loadb", "loadw", "div", "mult", "imult", "imultn", "resmac", "mmult"};
const std::set<std::string> kKnown = [] {
  std::set<std::string> s = kAlu;
  s.insert(kOver.begin(), kOver.end());
  for (const char* x : {"movei", "moveta", "store", "storeb", "storew", "storep", "loadp", "cmp", "cmpq", "btst", "jr",
                        "jump", "nop", "mtoi", "unpack", "pack"})
    s.insert(x);
  return s;
}();

bool uncond_jump(const RIns& in) {
  if (in.op != "jr" && in.op != "jump") return false;
  if (in.ops.size() < 2) return true;
  return in.ops[0] == "t";
}

}  // namespace

void Assembler::errata_scan() {
  // runs of contiguous JRISC lines (GPU or DSP)
  std::vector<RIns> ins;
  auto flush = [&]() {
    if (ins.empty()) return;
    auto at = [&](const RIns& x) { return files_[x.r->file] + " " + std::to_string(x.r->line); };
    auto who = [&](const RIns& x) { return std::string(x.r->cpu == CPU_DSP ? "Jerry" : "Tom"); };
    auto warn_at = [&](const RIns& x, const std::string& m) {
      msgs_.push_back(at(x) + ": warning: " + who(x) + ": " + m + " (--no-errata turns this off)");
      ++errata_count_;
    };
    // 1. TRM bug 13: write through ALU/load, directly followed by move/moveq/movefa to the same register
    {
      const RIns* prev = nullptr;
      std::string pd;
      bool slot = false, unc = false;
      for (const RIns& x : ins) {
        const std::string d = x.ops.empty() ? "" : x.ops.back();
        if (prev && kOver.count(x.op) && is_reg(d) && d == pd)
          warn_at(x, x.op + " writes " + d + " directly after " + prev->op + " wrote it (" + at(*prev) +
                         "): the write can come out with mixed bits or be lost; put an instruction between, e.g. cmpq #0," +
                         d + " (TRM-BUG 13, errata.md 9.3)" + (x.label ? ", label between: only on that path" : ""));
        slot = unc;
        pd = kAlu.count(x.op) && !slot ? d : "";
        prev = &x;
        unc = uncond_jump(x);
      }
    }
    // 2. late writers: destination of a div (16 instructions) or load (30) overwritten before it
    // was read
    {
      struct P { const RIns* by; int left; };
      std::map<std::string, P> pend;
      for (const RIns& x : ins) {
        if (x.label || !kKnown.count(x.op)) { pend.clear(); if (!kKnown.count(x.op)) continue; }
        const std::string d = x.ops.empty() ? "" : x.ops.back();
        if (kOver.count(x.op) && pend.count(d)) {
          const P p = pend[d];
          pend.erase(d);
          warn_at(x, x.op + " overwrites " + d + " before anything read the result of " + p.by->op + " (" + at(*p.by) +
                         "); the late result can win. Read it first (cmpq #0," + d +
                         "); nops are not enough (errata.md 9, late writers, book 2.11)" +
                         (p.by->op == "div" ? "" : "; harmless if the load is from local RAM"));
        }
        const bool mv = kOver.count(x.op) || x.op == "movei" || x.op == "load" || x.op == "loadb" || x.op == "loadw";
        const bool st = x.op == "store" || x.op == "storeb" || x.op == "storew" || x.op == "storep";
        for (size_t i = 0; i < x.ops.size(); ++i) {
          if (mv && !st && i + 1 == x.ops.size()) continue;
          static const std::regex re("r(\\d+)");
          for (std::sregex_iterator it(x.ops[i].begin(), x.ops[i].end(), re), e; it != e; ++it) pend.erase((*it).str());
        }
        for (auto it = pend.begin(); it != pend.end();)
          it = --it->second.left <= 0 ? pend.erase(it) : std::next(it);
        if (x.op == "jr" || x.op == "jump") { pend.clear(); continue; }
        if (is_reg(d)) {
          if (x.op == "div") pend[d] = {&x, 16};
          else if (x.op == "load" || x.op == "loadb" || x.op == "loadw") pend[d] = {&x, 30};
          else if (!st && x.op != "cmp" && x.op != "cmpq" && x.op != "btst") pend.erase(d);
        }
      }
    }
    // 3. TRM bug 2: indexed STORE whose data was written by the instruction right before it with a long operation
    // 4. TRM: movei, jump, jr, move pc in the delay slot of a jump
    for (size_t i = 1; i < ins.size(); ++i) {
      const RIns& a = ins[i - 1];
      const RIns& x = ins[i];
      if ((x.op == "store" || x.op == "storeb" || x.op == "storew") && x.ops.size() == 2 && !x.label &&
          (x.ops[1].rfind("(r14+", 0) == 0 || x.ops[1].rfind("(r15+", 0) == 0) && kLong.count(a.op) && !a.ops.empty() &&
          a.ops.back() == x.ops[0])
        warn_at(x, "indexed store of " + x.ops[0] + " directly after " + a.op + " wrote it (" + at(a) +
                       "): put or " + x.ops[0] + "," + x.ops[0] + " between (TRM-BUG 2, errata.md 9.4)" +
                       (a.op.rfind("load", 0) == 0 ? "; only if the load goes outside local RAM" : ""));
      if ((a.op == "jr" || a.op == "jump") && !x.label &&
          (x.op == "movei" || x.op == "jr" || x.op == "jump" || (x.op == "move" && !x.ops.empty() && x.ops[0] == "pc")))
        warn_at(x, x.op + " in the delay slot of " + a.op + " (" + at(a) + "): not allowed (TRM, errata.md 9.2)");
    }
    ins.clear();
  };
  bool label = false;
  for (const ListRec& r : list_) {
    const bool risc = r.cpu == CPU_GPU || r.cpu == CPU_DSP;
    if (!risc) { flush(); label = false; continue; }
    RIns x;
    bool lab = false;
    const bool code = r.t1 > r.t0;
    if (!split_ins(r.text, x, lab)) {
      label |= lab;
      if (code) { flush(); label = false; }  // data or directive with bytes
      continue;
    }
    if (!code) {  // macro call or line without bytes: flow unknown
      label |= lab;
      if (!kKnown.count(x.op)) { flush(); label = false; }
      continue;
    }
    if (!ins.empty() && ins.back().r->cpu != r.cpu) flush();
    x.r = &r;
    x.label = label || lab;
    label = false;
    ins.push_back(std::move(x));
  }
  flush();
}

// listing in the layout of rmac -l (line number, section offset, bytes, source from column 41): jagrun --lst maps
// the lines to memory through their bytes; bytes the linker still fills in appear as xx.
bool Assembler::write_listing(const std::string& path, const std::string& src) {
  FILE* f = fopen(path.c_str(), "w");
  if (!f) return false;
  std::set<std::pair<int, uint32_t>> unknown;
  for (int s = 0; s < 3; ++s)
    for (const Reloc& r : sections_[s].relocs)
      for (int k = 0; k < r.size; ++k) unknown.insert({s, r.addr + (uint32_t)k});
  fprintf(f, "%s (jagasm listing)\n\n", src.c_str());
  for (const ListRec& r : list_) {
    std::string text = r.text;
    // bytes of this line (a line can have none with .rept or macros, one statement can have several traces)
    std::vector<std::pair<uint32_t, std::string>> chunks;  // offset, hex
    for (size_t t = r.t0; t < r.t1; ++t) {
      const TraceRec& tr = trace_[t];
      const int s = (int)tr.sect;
      std::string hx;
      uint32_t at = tr.off;
      for (uint32_t i = 0; i < tr.len; ++i) {
        char b[4];
        if (unknown.count({s, tr.off + i})) snprintf(b, sizeof b, "xx");
        else snprintf(b, sizeof b, "%02X", sections_[s].data[tr.off + i]);
        hx += b;
        if (hx.size() == 20) { chunks.push_back({at, hx}); hx.clear(); at = tr.off + i + 1; }
      }
      if (!hx.empty()) chunks.push_back({at, hx});
    }
    if (chunks.empty()) {
      fprintf(f, "%5d%35s%s\n", r.line, "", text.c_str());
      continue;
    }
    fprintf(f, "%5d  %08X  %-20s   %s\n", r.line, chunks[0].first, chunks[0].second.c_str(), text.c_str());
    for (size_t k = 1; k < chunks.size(); ++k) fprintf(f, "       %08X  %s\n", chunks[k].first, chunks[k].second.c_str());
  }
  fclose(f);
  return true;
}

}  // namespace jasm
