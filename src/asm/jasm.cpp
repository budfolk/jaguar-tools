// jagasm: core (sources, lines, symbols, directives, macros, conditionals, sections, fix-ups).
// Behaviour follows probes against rmac 2.5.2 from the outside; no rmac code.
#include <cstdint>
#include <functional>

#include "asm_impl.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>
#include <sstream>

namespace jasm {

std::string lower(std::string s) {
  for (auto& ch : s) ch = (char)tolower((unsigned char)ch);
  return s;
}

std::string hex(uint64_t v, int w) {
  char b[32];
  snprintf(b, sizeof b, "%0*llX", w, (unsigned long long)v);
  return b;
}

Assembler::Assembler(const Options& o) : o_(o) {}

std::string Assembler::where() const {
  if (!cur_line_) return "";
  return files_[cur_line_->file] + " " + std::to_string(cur_line_->line);
}

void Assembler::fail(const std::string& m) { throw AsmError{m}; }

void Assembler::warn(const std::string& m) { msgs_.push_back(where() + ": warning: " + m); }
void Assembler::warn_once(const std::string& m) {
  std::string s = where() + ": warning: " + m;
  if (std::find(msgs_.begin(), msgs_.end(), s) == msgs_.end()) msgs_.push_back(s);
}
// rmac does not know "==" in an expression: ".if X==0" evaluates only X and is silently false for X = 0.
void Assembler::warn_eqeq(const Cur& c) {
  for (const char* q = c.p; q + 1 < c.end && *q != ';'; ++q)
    if (q[0] == '=' && q[1] == '=') {
      warn("'==' in a condition is not a comparison (rmac evaluates only the left side); use '='");
      return;
    }
}

// ------------------------------------------------------------------ symbols

std::string Assembler::sym_key(const std::string& name) const {
  if (!name.empty() && name[0] == '.') return scope_ + "\x01" + name;
  return name;
}

Symbol* Assembler::lookup(const std::string& name, bool create) {
  std::string k = sym_key(name);
  auto it = syms_.find(k);
  if (it != syms_.end()) return it->second.get();
  if (!create) return nullptr;
  auto s = std::make_unique<Symbol>();
  s->name = name;
  Symbol* p = s.get();
  syms_[k] = std::move(s);
  sym_list_.push_back(p);
  return p;
}

void Assembler::define(Symbol* s, int64_t v, Sect sect, bool settable) {
  if (s->defined && !(s->settable && settable)) {
    if (s->value == v && s->sect == sect && !settable) return;  // same repetition
    fail("symbol defined more than once: " + s->name);
  }
  if (!s->defined) s->def_order = def_counter_++;
  s->defined = true;
  s->value = v;
  s->sect = sect;
  s->settable = settable;
}

void Assembler::define_label(const std::string& name, bool global) {
  if (name[0] != '.') scope_ = name;
  Symbol* s = lookup(name);
  define(s, pc_value(), pc_sect());
  if (global) s->global = true;
}

// ------------------------------------------------------------------ output

int64_t Assembler::pc_value() const {
  if (org_active_) return org_base_ + (int64_t)(loc() - org_start_);
  return loc();
}

Sect Assembler::pc_sect() const {
  if (org_active_ || cur_ == S_ABS) return S_ABS;
  return cur_;
}

void Assembler::emit8(uint32_t v) {
  if (cur_ == S_BSS || cur_ == S_ABS) fail("data in BSS/ABS section");
  sec().data.push_back((uint8_t)v);
}
void Assembler::emit16(uint32_t v) { emit8(v >> 8); emit8(v); }
void Assembler::emit32(uint32_t v) { emit16(v >> 16); emit16(v); }
void Assembler::emit_bytes(const uint8_t* b, size_t n) {
  if (cur_ == S_BSS || cur_ == S_ABS) fail("data in BSS/ABS section");
  sec().data.insert(sec().data.end(), b, b + n);
}
void Assembler::put16(Sect s, uint32_t off, uint32_t v) {
  auto& d = sections_[s].data;
  d[off] = (uint8_t)(v >> 8);
  d[off + 1] = (uint8_t)v;
}
void Assembler::put_oplink(Sect s, uint32_t off, uint64_t addr) {  // E156
  const auto& d = sections_[s].data;
  uint64_t ph = 0;
  for (int i = 0; i < 8; ++i) ph = ph << 8 | d[off + i];
  ph = (ph & ~(0x7FFFFull << 24)) | ((addr >> 3) & 0x7FFFF) << 24;
  put32(s, off, (uint32_t)(ph >> 32));
  put32(s, off + 4, (uint32_t)ph);
}

void Assembler::put32(Sect s, uint32_t off, uint32_t v) {
  put16(s, off, v >> 16);
  put16(s, off + 2, v);
}

void Assembler::pad_to(uint32_t align) {
  int64_t pc = pc_value();
  uint32_t n = (uint32_t)((align - (uint64_t)pc % align) % align);
  if (cur_ == S_BSS || cur_ == S_ABS) { sec().size += n; return; }
  for (uint32_t i = 0; i < n; ++i) emit8(0);
}

// ------------------------------------------------------------------ fix-ups

void Assembler::add_reloc(Sect s, uint32_t off, const Value& v, int size, bool movei) {
  if (v.s == S_ABS) return;
  Reloc r;
  r.addr = off;
  r.ext = v.s == S_UNDEF ? v.ext : nullptr;
  r.target = v.s;
  r.size = size;
  r.movei = movei;
  sections_[s].relocs.push_back(r);
}

static std::string range_msg(const char* what, int64_t v) { return std::string(what) + " out of range: " + std::to_string(v); }

bool Assembler::apply_fix(FixKind k, Sect s, uint32_t off, const Value& v, int64_t pcref, Sect pcs, int extra,
                          bool final_pass, const std::string& wh) {
  (void)final_pass;
  (void)wh;
  auto& d = sections_[s].data;
  int64_t x = v.v;
  switch (k) {
    case F_BYTE:
      if (v.s != S_ABS) fail("relocatable value in a byte");
      if (x < -256 || x > 255) fail(range_msg("byte", x));  // rmac limits
      d[off] = (uint8_t)x;
      return true;
    case F_WORD:
      if (v.s != S_ABS) {
        add_reloc(s, off, v, 2, false);
      } else if (x < -65536 || x > 65535) {  // rmac limits
        fail(range_msg("word", x));
      }
      put16(s, off, (uint32_t)x);
      return true;
    case F_LONG:
      add_reloc(s, off, v, 4, false);
      put32(s, off, (uint32_t)x);
      return true;
    case F_LONGI:
    case F_MOVEI:
      add_reloc(s, off, v, 4, true);
      put16(s, off, (uint32_t)x);
      put16(s, off + 2, (uint32_t)(x >> 16));
      return true;
    case F_BBRA: case F_WBRA: case F_PCW: case F_PCB: {
      int64_t disp = x - pcref;
      // d(pc) and d(pc,Xn) with an absolute value in a relocatable section: the value is the distance itself
      if ((k == F_PCW || k == F_PCB) && v.s == S_ABS && pcs != S_ABS && !v.ext) disp = x;
      else if (v.s != pcs) fail("branch target in another section");
      if (k == F_BBRA) {
        if (disp < -128 || disp > 127) fail(range_msg("short branch", disp));
        if (disp == 0) {
          // a short jump to the next instruction becomes a NOP, also bsr.s and bcc.s (rmac quirk: rmac does this
          // even without +o6, -fb and -fr, matches rmac output)
          d[off - 1] = 0x4E; d[off] = 0x71;
          return true;
        }
        d[off] = (uint8_t)disp;
      } else if (k == F_PCB) {
        if (disp < -128 || disp > 127) fail(range_msg("PC index displacement", disp));
        d[off] = (uint8_t)disp;
      } else {
        if (disp < -32768 || disp > 32767) fail(range_msg("branch displacement", disp));
        put16(s, off, (uint32_t)disp);
      }
      return true;
    }
    case F_JR: {
      if (v.s != pcs) fail("JR target in another section");
      int64_t disp = (x - pcref) / 2;
      if (disp < -16 || disp > 15) fail("PC relative overflow in JR: " + std::to_string(disp));
      uint32_t w = ((uint32_t)d[off] << 8) | d[off + 1];
      w = (w & ~0x03E0u) | (((uint32_t)disp & 31) << 5);
      put16(s, off, w);
      return true;
    }
    case F_RQ: case F_RQ0: case F_RQS: case F_RQN: case F_R14: {
      if (v.s != S_ABS) fail("JRISC quick value must be absolute");
      int64_t f;
      if (k == F_RQ) {  // 1..32, 32 -> 0
        if (x < 1 || x > 32) fail(range_msg("quick value 1..32", x));
        f = x & 31;
      } else if (k == F_RQ0) {
        if (x < 0 || x > 31) fail(range_msg("quick value 0..31", x));
        f = x;
      } else if (k == F_RQN) {  // shlq: 32-n (TRM), n 1..32
        if (x < 1 || x > 32) fail(range_msg("shlq 1..32", x));
        f = (32 - x) & 31;
      } else if (k == F_RQS) {
        if (x < -16 || x > 15) fail(range_msg("quick value -16..15", x));
        f = x & 31;
      } else {  // (r14+n): n 1..32
        if (x < 1 || x > 32) fail(range_msg("(r14/15+n) 1..32", x));
        f = x & 31;
      }
      uint32_t w = ((uint32_t)d[off] << 8) | d[off + 1];
      w = (w & ~0x03E0u) | ((uint32_t)f << 5);
      put16(s, off, w);
      return true;
    }
    case F_QUICK3: {
      if (v.s != S_ABS) fail("addq/subq: absolute value expected");
      if (x < 1 || x > 8) fail(range_msg("addq/subq", x));
      uint32_t w = ((uint32_t)d[off] << 8) | d[off + 1];
      w = (w & ~0x0E00u) | ((uint32_t)(x & 7) << 9);
      put16(s, off, w);
      return true;
    }
    case F_MOVEQ:
      if (v.s != S_ABS) fail("moveq: absolute value expected");
      if (x < -128 || x > 255) fail(range_msg("moveq", x));
      d[off + 1] = (uint8_t)x;
      return true;
    case F_TRAP4:
      if (x < 0 || x > 15) fail(range_msg("trap", x));
      d[off + 1] = (uint8_t)((d[off + 1] & 0xF0) | x);
      return true;
    case F_OPBITMAP_DATA: {
      uint32_t hi = ((uint32_t)d[off] << 24) | ((uint32_t)d[off + 1] << 16) | ((uint32_t)d[off + 2] << 8) | d[off + 3];
      hi |= (uint32_t)(((uint64_t)x >> 3) << 11);
      if (v.s != S_ABS) {
        add_reloc(s, off, v, 4, false);
        sections_[s].relocs.back().opdata = true;
      }
      put32(s, off, hi);
      return true;
    }
    case F_OPLINK: {
      // E156: link field of an object (bits 24..42 of the first phrase = address >> 3), like rmac FU_OBJLINK; for
      // branch/jump with a forward reference and the link of the bitmap before a scbitmap
      if (v.s != S_ABS) fail("objproc: link address must be absolute (use .org in the object list)");
      if (x & 7) fail("objproc: link address not on a phrase boundary");
      put_oplink(s, off, (uint64_t)x);
      return true;
    }
  }
  (void)extra;
  return true;
}

void Assembler::add_fixup(FixKind k, uint32_t off, const Expr& e, int64_t pcref, int extra) {
  Fixup f;
  f.kind = k;
  f.sect = cur_;
  f.off = off;
  f.pc = pcref;
  f.pcs = pc_sect();
  f.e = e;
  f.where = where();
  f.extra = extra;
  fixups_.push_back(std::move(f));
}

// store a value at the current position with size_bytes bytes (the space is written here)
void Assembler::emit_value(const Expr& e, FixKind k, int size_bytes, int64_t pcref) {
  uint32_t off = loc();
  for (int i = 0; i < size_bytes; ++i) emit8(0);
  Value v = eval(e, false);
  if (!v.ok || v.s == S_UNDEF) {  // external references like forward references at the end
    add_fixup(k, off, e, pcref);
    return;
  }
  apply_fix(k, cur_, off, v, pcref, pc_sect(), 0, false, where());
}

void Assembler::finish_fixups() {
  for (auto& f : fixups_) {
    try {
      Value v = eval(f.e, true);
      apply_fix(f.kind, f.sect, f.off, v, f.pc, f.pcs, f.extra, true, f.where);
    } catch (AsmError& e) {
      msgs_.push_back(f.where + ": error: " + e.msg);
      ++errors_;
    }
  }
}

// ------------------------------------------------------------------ sources

std::string Assembler::find_file(const std::string& name) {
  auto exists = [](const std::string& p) {
    FILE* f = fopen(p.c_str(), "rb");
    if (f) fclose(f);
    return f != nullptr;
  };
  if (exists(name)) return name;
  for (auto& ip : o_.include_paths) {
    std::string p = ip;
    if (!p.empty() && p.back() != '/' && p.back() != '\\') p += '/';
    p += name;
    if (exists(p)) return p;
  }
  return name;
}

void Assembler::push_file(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) fail("file not found: " + path);
  std::stringstream ss;
  ss << in.rdbuf();
  std::string all = ss.str();
  files_.push_back(path);
  int fi = (int)files_.size() - 1;
  Source s;
  s.kind = 0;
  s.cond_base = conds_.size();
  size_t i = 0;
  int ln = 0;
  while (i < all.size()) {
    size_t j = all.find('\n', i);
    if (j == std::string::npos) j = all.size();
    std::string t = all.substr(i, j - i);
    if (!t.empty() && t.back() == '\r') t.pop_back();
    s.lines.push_back({t, fi, ++ln});
    i = j + 1;
  }
  stack_.push_back(std::move(s));
}

void Assembler::include_file(const std::string& name) { push_file(find_file(name)); }

bool Assembler::next_line(SrcLine& out) {
  while (!stack_.empty()) {
    Source& s = stack_.back();
    if (s.pos < s.lines.size()) {
      out = s.lines[s.pos++];
      return true;
    }
    stack_.pop_back();
  }
  return false;
}

// collect lines up to the matching end word (for .macro/.rept)
void Assembler::collect_block(const char* open, const char* close, std::vector<SrcLine>& out) {
  int depth = 1;
  SrcLine L;
  while (next_line(L)) {
    // determine the first word (after an optional label)
    const char* p = L.text.c_str();
    const char* e = p + L.text.size();
    Cur c{p, e};
    if (p < e && !isspace((unsigned char)*p)) {
      std::string lab;
      // only a colon makes a label; ".endm" in column 1 (seen in other game sources) is the end word
      if (parse_symbol_name(c, lab) && c.p < c.end && *c.p == ':') {
        ++c.p;
        if (c.p < c.end && *c.p == ':') ++c.p;
      } else {
        c.p = p;
      }
    }
    c.ws();
    const char* w = c.p;
    while (c.p < c.end && (isalnum((unsigned char)*c.p) || *c.p == '.' || *c.p == '_')) ++c.p;
    std::string word = lower(std::string(w, c.p));
    if (!word.empty() && word[0] == '.') word = word.substr(1);
    if (word == open) ++depth;
    if (word == close || (std::string(close) == "endm" && word == "endmacro")) {
      if (--depth == 0) return;
    }
    out.push_back(L);
  }
  fail(std::string("missing .") + close);
}

std::string Assembler::parse_string(Cur& c) {
  c.ws();
  if (c.p >= c.end || (*c.p != '"' && *c.p != '\'')) fail("string expected");
  char q = *c.p++;
  std::string r;
  while (c.p < c.end && *c.p != q) {
    char d = *c.p++;
    if (d == '\\' && c.p < c.end) {
      char x = *c.p++;
      d = x == 'n' ? '\n' : x == 'r' ? '\r' : x == 't' ? '\t' : x == '0' ? 0 : x;
    }
    r += d;
  }
  if (c.p >= c.end) fail("unterminated string");
  ++c.p;
  return r;
}

bool Assembler::cond_active() const { return conds_.empty() || conds_.back().active; }

// ------------------------------------------------------------------ macros

void Assembler::invoke_macro(Macro& m, const std::string& size, Cur& c) {
  // split arguments at commas (outside of quotation marks)
  std::vector<std::string> args;
  c.ws();
  if (c.p < c.end) {
    std::string cur;
    char q = 0;
    int depth = 0;
    for (const char* p = c.p; p < c.end; ++p) {
      char ch = *p;
      if (q) { cur += ch; if (ch == q) q = 0; continue; }
      if (ch == '"' || ch == '\'') { q = ch; cur += ch; continue; }
      if (ch == '<') { ++depth; if (depth == 1) continue; }
      if (ch == '>' && depth > 0) { --depth; if (depth == 0) continue; }
      if (ch == ',' && depth == 0) { args.push_back(cur); cur.clear(); continue; }
      cur += ch;
    }
    args.push_back(cur);
    for (auto& a : args) {
      size_t b = a.find_first_not_of(" \t"), e = a.find_last_not_of(" \t");
      a = b == std::string::npos ? std::string() : a.substr(b, e - b + 1);
    }
  }
  int uniq = macro_counter_++;
  std::string uniq_s = "M" + std::to_string(uniq);
  auto arg_of = [&](size_t i) -> std::string { return i < args.size() ? args[i] : std::string(); };
  Source s;
  s.kind = 1;
  s.cond_base = conds_.size();
  for (auto& L : m.body) {
    std::string out;
    const std::string& t = L.text;
    for (size_t i = 0; i < t.size(); ++i) {
      char ch = t[i];
      if (ch != '\\' || i + 1 >= t.size()) { out += ch; continue; }
      char n = t[i + 1];
      if (n >= '1' && n <= '9') { out += arg_of(n - '1'); ++i; continue; }
      if (n == '0') { out += arg_of(9); ++i; continue; }
      if (n == '~') { out += uniq_s; ++i; continue; }
      if (n == '#') { out += std::to_string(args.size()); ++i; continue; }
      if (n == '!') { if (!size.empty()) out += "." + size; ++i; continue; }
      if (n == '\\') { out += '\\'; ++i; continue; }
      if (n == '?' || n == '{' || isalpha((unsigned char)n) || n == '_') {
        bool q = n == '?';
        size_t j = i + 1 + (q ? 1 : 0);
        bool brace = j < t.size() && t[j] == '{';
        if (brace) ++j;
        size_t k = j;
        while (k < t.size() && (isalnum((unsigned char)t[k]) || t[k] == '_')) ++k;
        std::string nm = t.substr(j, k - j);
        if (brace && k < t.size() && t[k] == '}') ++k;
        int idx = -1;
        for (size_t pi = 0; pi < m.params.size(); ++pi)
          if (m.params[pi] == nm) idx = (int)pi;
        if (idx < 0 && !nm.empty() && isdigit((unsigned char)nm[0])) idx = std::stoi(nm) - 1;
        if (idx >= 0) {
          if (q) out += arg_of(idx).empty() ? "0" : "1";
          else out += arg_of(idx);
          i = k - 1;
          continue;
        }
      }
      out += ch;
    }
    s.lines.push_back({out, L.file, L.line});
  }
  stack_.push_back(std::move(s));
}

// ------------------------------------------------------------------ lines

static bool is_ident_char(char c) { return isalnum((unsigned char)c) || c == '_' || c == '.' || c == '?' || c == '$' || c == '@'; }

static size_t comment_pos(const std::string& t) {
  char q = 0;
  for (size_t i = 0; i < t.size(); ++i) {
    char c = t[i];
    if (q) { if (c == q) q = 0; continue; }
    if (c == '"') { q = c; continue; }
    if (c == '\'') {
      // character constant only if the quotation mark closes
      size_t j = t.find('\'', i + 1);
      if (j != std::string::npos) { i = j; }
      continue;
    }
    if (c == ';') return i;
    // '//' starts a comment as in rmac 2.5.2 (at the line start and at the start of every token)
    if (c == '/' && i + 1 < t.size() && t[i + 1] == '/') return i;
  }
  return t.size();
}

void Assembler::process_line(const SrcLine& L) {
  cur_line_ = &L;
  std::string t = L.text.substr(0, comment_pos(L.text));
  if (!t.empty() && t[0] == '*') return;
  while (!t.empty() && (t.back() == ' ' || t.back() == '\t')) t.pop_back();
  Cur c{t.c_str(), t.c_str() + t.size()};

  // label at the start of the line
  std::string label;
  bool label_global = false;
  const char* save = c.p;
  if (c.p < c.end && !isspace((unsigned char)*c.p)) {
    std::string nm;
    if (parse_symbol_name(c, nm)) {
      if (c.p < c.end && *c.p == ':') {
        ++c.p;
        if (c.p < c.end && *c.p == ':') { ++c.p; label_global = true; }
        label = nm;
      } else {
        c.p = save;  // assignment or instruction in column 1
      }
    }
  } else {
    // indented label "  name:"
    c.ws();
    const char* s2 = c.p;
    std::string nm;
    if (parse_symbol_name(c, nm) && c.p < c.end && *c.p == ':' && !(c.p + 1 < c.end && c.p[1] == '=')) {
      ++c.p;
      if (c.p < c.end && *c.p == ':') { ++c.p; label_global = true; }
      label = nm;
    } else {
      c.p = s2;
    }
  }

  // read a word
  c.ws();
  const char* w0 = c.p;
  while (c.p < c.end && is_ident_char(*c.p)) ++c.p;
  std::string word(w0, c.p);

  // follow conditionals also in the skipped state
  {
    std::string lw = lower(word);
    if (!lw.empty() && lw[0] == '.') lw = lw.substr(1);
    if (lw == "if" || lw == "else" || lw == "endif" || lw == "endc" || lw == "elseif") {
      if (lw == "if") {
        if (!cond_active()) { conds_.push_back({false, true, false}); return; }
        warn_eqeq(c);
        bool v = abs_value(c) != 0;
        conds_.push_back({v, v, true});
        return;
      }
      if (conds_.empty()) fail("." + lw + " without .if");
      Cond& k = conds_.back();
      if (lw == "else") {
        k.active = k.parent && !k.taken;
        k.taken = true;
      } else if (lw == "elseif") {
        if (k.parent && !k.taken) {
          warn_eqeq(c);
          bool v = abs_value(c) != 0;
          k.active = v;
          if (v) k.taken = true;
        } else {
          k.active = false;
        }
      } else {
        conds_.pop_back();
      }
      return;
    }
  }
  if (!cond_active()) return;

  line_pc_ = pc_value();
  line_pcs_ = pc_sect();

  // assignments: name equ/=/==/set/.equr/.ccdef value
  // column 1: all assignment words; indented only =, == and equ without a dot (otherwise "bsr .set" is a jump)
  bool col0 = w0 == t.c_str();
  if (label.empty() && !word.empty()) {
    Cur c2 = c;
    c2.ws();
    const char* k0 = c2.p;
    std::string kw;
    if (c2.p < c2.end && (*c2.p == '=')) {
      ++c2.p;
      bool g = false;
      if (c2.p < c2.end && *c2.p == '=') { ++c2.p; g = true; }
      kw = g ? "==" : "=";
    } else {
      while (c2.p < c2.end && is_ident_char(*c2.p)) ++c2.p;
      kw = lower(std::string(k0, c2.p));
      if (!kw.empty() && kw[0] == '.') kw = kw.substr(1);
    }
    bool dotted = c2.p > k0 && *k0 == '.';
    if (!col0 && (dotted || (kw != "equ" && kw != "=" && kw != "=="))) kw.clear();
    if (kw == "equ" || kw == "=" || kw == "==" || kw == "set" || kw == "equr" || kw == "regequ" || kw == "ccdef" ||
        kw == "equrundef" || kw == "regundef" || kw == "ccundef") {
      Symbol* s = lookup(word);
      if (kw == "equr" || kw == "regequ") {
        c2.ws();
        std::string rn;
        parse_symbol_name(c2, rn);
        int r;
        if (!is_risc_reg(rn, r)) {
          if (!is_reg68(rn, r)) fail(".equr: register expected: " + rn);
          r += 100;
        }
        s->is_reg = true;
        s->reg = r;
        s->defined = true;
        return;
      }
      if (kw == "ccdef") {
        int64_t v = abs_value(c2);
        s->is_cc = true;
        s->reg = (int)v;
        s->defined = true;
        return;
      }
      if (kw == "equrundef" || kw == "regundef" || kw == "ccundef") {
        s->is_reg = s->is_cc = false;
        s->defined = false;
        return;
      }
      Expr e = parse_expr(c2);
      Value v = eval(e, false);
      if (!v.ok) fail("equate with forward reference: " + word);
      if (v.s == S_UNDEF) fail("equate to external symbol: " + word);
      define(s, v.v, v.s, kw == "set");
      if (kw == "==") s->global = true;
      return;
    }
  }

  if (word.empty()) {
    if (!label.empty()) define_label(label, label_global);
    if (!c.at_end()) fail("unexpected text");
    return;
  }

  // separate name and size
  std::string name = word, size;
  {
    size_t start = name[0] == '.' ? 1 : 0;
    size_t dot = name.find('.', start);
    if (dot != std::string::npos) {
      size = lower(name.substr(dot + 1));
      name = name.substr(0, dot);
    }
  }
  std::string lname = lower(name);
  std::string dname = lname[0] == '.' ? lname.substr(1) : lname;

  uint32_t before_off = loc();
  Sect before_sect = cur_;

  // label: defined after the automatic alignment of the instruction
  pending_label_ = label;
  pending_global_ = label_global;

  risc_stmt_ = false;
  // without a dot, in GPU/DSP mode the RISC instruction abs takes precedence over the directive .abs
  bool risc_abs = (cpu_ == CPU_GPU || cpu_ == CPU_DSP) && lname == "abs";
  bool handled = !risc_abs && directive(dname, size, c);
  if (!handled) {
    auto mit = macros_.find(name);
    if (mit == macros_.end()) mit = macros_.find(lname);
    if (mit != macros_.end()) {
      flush_label();
      invoke_macro(mit->second, size, c);
      handled = true;
    }
  }
  if (!handled && lname[0] != '.') {
    if (cpu_ == CPU_68K) handled = m68k(lname, size, c);
    else if (cpu_ == CPU_OP) handled = objproc(lname, c);
    else handled = risc(lname, c);
  }
  if (!handled) fail("unknown instruction or directive: " + word);
  if (!risc_stmt_) last_risc_op_ = -1;
  flush_label();
  if (cur_ == before_sect && loc() > before_off && cur_ != S_BSS && cur_ != S_ABS)
    trace_.push_back({L.file, L.line, cur_, before_off, loc() - before_off});
}

void Assembler::flush_label() {
  if (pending_label_.empty()) return;
  std::string l = pending_label_;
  pending_label_.clear();
  define_label(l, pending_global_);
}

void Assembler::align_stmt(uint32_t a) {
  // automatic alignment of an instruction/datum at the section offset (also with .org)
  uint32_t l = loc();
  uint32_t n = (a - l % a) % a;
  if (cur_ == S_BSS || cur_ == S_ABS) sec().size += n;
  else for (uint32_t i = 0; i < n; ++i) emit8(0);
  flush_label();
}

// ------------------------------------------------------------------ data

void Assembler::do_data(const std::string& size, Cur& c) {
  std::string sz = size.empty() ? "w" : size;
  int n = sz == "b" ? 1 : sz == "w" ? 2 : (sz == "l" || sz == "i") ? 4 : sz == "q" ? 8 : 0;
  if (!n) fail("dc: unknown size ." + sz);
  if (n > 1) align_stmt(2);
  else flush_label();
  for (;;) {
    c.ws();
    if (c.p < c.end && (*c.p == '"' || (*c.p == '\'' && n == 1))) {
      // string: bytes; with .w/.l one element per character? rmac: a string fills bytes
      Cur save = c;
      std::string s = parse_string(c);
      c.ws();
      if (n == 1 || c.p >= c.end || *c.p == ',') {
        if (n == 1) {
          emit_bytes((const uint8_t*)s.data(), s.size());
        } else {
          for (char ch : s) {
            if (n == 2) emit16((uint8_t)ch);
            else emit32((uint8_t)ch);
          }
        }
        if (!c.eat(',')) break;
        continue;
      }
      c = save;
    }
    Expr e = parse_expr(c);
    if (n == 1) emit_value(e, F_BYTE, 1);
    else if (n == 2) emit_value(e, F_WORD, 2);
    else if (sz == "i") emit_value(e, F_LONGI, 4);
    else if (n == 4) emit_value(e, F_LONG, 4);
    else {
      Value v = eval(e, false);
      if (!v.ok || v.s != S_ABS) fail("dc.q: absolute values only");
      emit32((uint32_t)((uint64_t)v.v >> 32));
      emit32((uint32_t)v.v);
    }
    if (!c.eat(',')) break;
  }
  if (!c.at_end()) fail("dc: unexpected text");
}

void Assembler::do_ds(const std::string& size, Cur& c) {
  std::string sz = size.empty() ? "w" : size;
  int n = sz == "b" ? 1 : sz == "w" ? 2 : sz == "l" ? 4 : sz == "q" ? 8 : 0;
  if (!n) fail("ds: unknown size");
  if (n > 1) align_stmt(2);
  else flush_label();
  int64_t cnt = abs_value(c);
  uint64_t bytes = (uint64_t)cnt * n;
  if (cur_ == S_BSS || cur_ == S_ABS) sec().size += (uint32_t)bytes;
  else for (uint64_t i = 0; i < bytes; ++i) emit8(0);
}

void Assembler::do_dcb(const std::string& size, Cur& c) {
  std::string sz = size.empty() ? "w" : size;
  int n = sz == "b" ? 1 : sz == "w" ? 2 : sz == "l" ? 4 : 0;
  if (!n) fail("dcb: unknown size");
  if (n > 1) align_stmt(2);
  else flush_label();
  int64_t cnt = abs_value(c);
  int64_t val = 0;
  Expr e;
  bool have = false;
  if (c.eat(',')) { e = parse_expr(c); have = true; }
  for (int64_t i = 0; i < cnt; ++i) {
    if (!have) { for (int k = 0; k < n; ++k) emit8(0); continue; }
    emit_value(e, n == 1 ? F_BYTE : n == 2 ? F_WORD : F_LONG, n);
  }
  (void)val;
}

// ------------------------------------------------------------------ directives

bool Assembler::directive(const std::string& d, const std::string& size, Cur& c) {
  auto end_org = [&]() { org_active_ = false; };
  if (d == "dc") { do_data(size, c); return true; }
  if (d == "ds") { do_ds(size, c); return true; }
  if (d == "dcb") { do_dcb(size, c); return true; }
  if (d == "68000") { flush_label(); end_org(); cpu_ = CPU_68K; cur_ = S_TEXT; return true; }
  if (d == "gpu" || d == "dsp") {
    flush_label();
    if (cur_ != S_TEXT && cur_ != S_DATA) fail(".gpu/.dsp only allowed in TEXT or DATA");
    cpu_ = d == "gpu" ? CPU_GPU : CPU_DSP;
    return true;
  }
  if (d == "objproc") { flush_label(); cpu_ = CPU_OP; return true; }
  if (d == "text" || d == "data" || d == "bss") {
    flush_label();
    end_org();
    cur_ = d == "text" ? S_TEXT : d == "data" ? S_DATA : S_BSS;
    return true;
  }
  if (d == "abs") {
    flush_label();
    end_org();
    cur_ = S_ABS;
    sections_[S_ABS].size = c.at_end() ? 0 : (uint32_t)abs_value(c);
    flush_label();
    return true;
  }
  if (d == "org") {
    flush_label();
    int64_t v = abs_value(c);
    org_active_ = true;
    org_base_ = v;
    org_start_ = loc();
    if (first_org_off_ < 0 && cur_ == S_TEXT) first_org_off_ = loc();
    return true;
  }
  if (d == "even") { flush_label(); pad_to(2); return true; }
  if (d == "long" && size.empty()) { flush_label(); pad_to(4); return true; }
  if (d == "phrase") { flush_label(); pad_to(8); return true; }
  if (d == "dphrase") { flush_label(); pad_to(16); return true; }
  if (d == "qphrase") { flush_label(); pad_to(32); return true; }
  if (d == "align") {
    flush_label();
    int64_t a = abs_value(c);
    if (a <= 0) fail(".align: value > 0 expected");
    pad_to((uint32_t)a);
    return true;
  }
  if (d == "include") {
    flush_label();
    std::string f = parse_string(c);
    include_file(f);
    return true;
  }
  if (d == "incbin") {
    flush_label();
    std::string f = parse_string(c);
    int64_t sz = -1, off = 0;
    if (c.eat(',')) { sz = abs_value(c); if (c.eat(',')) off = abs_value(c); }
    std::string path = find_file(f);
    std::ifstream in(path, std::ios::binary);
    if (!in) fail(".incbin: file not found: " + f);
    std::vector<uint8_t> buf((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (off > (int64_t)buf.size()) fail(".incbin: offset beyond end of file");
    size_t n = sz < 0 ? buf.size() - (size_t)off : (size_t)sz;
    if (off + n > buf.size()) fail(".incbin: size extends beyond end of file");
    emit_bytes(buf.data() + off, n);
    return true;
  }
  if (d == "globl" || d == "extern" || d == "xdef" || d == "xref" || d == "global") {
    flush_label();
    do {
      std::string nm;
      if (!parse_symbol_name(c, nm)) fail("symbol name expected");
      Symbol* s = lookup(nm);
      s->global = true;
      if (!s->defined) s->external = true;
      if (s->ref_order < 0) s->ref_order = ref_counter_++;
    } while (c.eat(','));
    return true;
  }
  if (d == "macro") {
    std::string nm;
    if (!parse_symbol_name(c, nm)) fail(".macro without name");
    Macro m;
    m.name = nm;
    while (c.eat(',') || (!c.at_end())) {
      std::string p;
      c.ws();
      if (c.p < c.end && *c.p == '\\') ++c.p;
      if (!parse_symbol_name(c, p)) break;
      m.params.push_back(p);
    }
    collect_block("macro", "endm", m.body);
    macros_[nm] = std::move(m);
    return true;
  }
  if (d == "endm" || d == "endmacro") fail(".endm without .macro");
  if (d == "exitm") {
    // leave the current macro level
    while (!stack_.empty() && stack_.back().kind != 1) stack_.pop_back();
    if (stack_.empty()) fail(".exitm outside of a macro");
    conds_.resize(stack_.back().cond_base);
    stack_.pop_back();
    return true;
  }
  if (d == "rept") {
    int64_t n = abs_value(c);
    std::vector<SrcLine> body;
    collect_block("rept", "endr", body);
    Source s;
    s.kind = 2;
    s.cond_base = conds_.size();
    for (int64_t i = 0; i < n; ++i) s.lines.insert(s.lines.end(), body.begin(), body.end());
    stack_.push_back(std::move(s));
    return true;
  }
  if (d == "endr") fail(".endr without .rept");
  if (d == "iif") {
    int64_t v = abs_value(c);
    if (!c.eat(',')) fail(".iif: missing comma");
    if (v) {
      std::string rest(c.p, c.end);
      SrcLine L2{"\t" + rest, cur_line_->file, cur_line_->line};
      const SrcLine* keep = cur_line_;
      process_line(L2);
      cur_line_ = keep;
    }
    return true;
  }
  if (d == "assert") {
    do {
      Expr e = parse_expr(c);
      Value v = eval(e, false);
      if (!v.ok) asserts_.push_back({e, where()});
      else if (v.v == 0) fail("assert failure");  // an error as in rmac (the build aborts), not a warning
    } while (c.eat(','));
    return true;
  }
  if (d == "print") {
    do_print(c);
    return true;
  }
  if (d == "error" || d == "fail") fail(".error " + std::string(c.p, c.end));
  if (d == "warn") { warn(std::string(c.p, c.end)); return true; }
  if (d == "end") { done_ = true; return true; }
  if (d == "list" || d == "nlist" || d == "nolist" || d == "title" || d == "subttl" || d == "eject" || d == "page" ||
      d == "opt" || d == "noclear" || d == "nojpad" || d == "jpad" || d == "comment") {
    flush_label();
    return true;
  }
  if (d == "undefmac") {
    std::string nm;
    while (parse_symbol_name(c, nm)) { macros_.erase(nm); if (!c.eat(',')) break; }
    return true;
  }
  return false;
}

// ------------------------------------------------------------------ run

Result Assembler::run(const std::string& path) {
  Result res;
  try {
    for (auto& d : o_.defines) {
      Symbol* s = lookup(d.first);
      int64_t v = 0;
      if (!d.second.empty()) {
        std::string t = d.second;
        Cur c{t.c_str(), t.c_str() + t.size()};
        v = abs_value(c);
      }
      define(s, v, S_ABS);
      s->def_order = (1 << 30) + s->def_order;  // rmac: -d symbols come after those of the source
    }
    push_file(path);
  } catch (AsmError& e) {
    msgs_.push_back("error: " + e.msg);
    res.messages = msgs_;
    return res;
  }
  SrcLine L;
  while (!done_ && next_line(L)) {
    const size_t t0 = trace_.size();
    try {
      process_line(L);
      list_.push_back({L.file, L.line, L.text, (uint8_t)cpu_, t0, trace_.size()});
    } catch (AsmError& e) {
      list_.push_back({L.file, L.line, L.text, (uint8_t)cpu_, t0, trace_.size()});
      msgs_.push_back(files_[L.file] + " " + std::to_string(L.line) + ": error: " + e.msg);
      pending_label_.clear();
      if (++errors_ > 50) break;
    }
  }
  if (!conds_.empty() && errors_ == 0) { msgs_.push_back("error: .if without .endif"); ++errors_; }
  finish_fixups();
  for (auto& a : asserts_) {
    try {
      Value v = eval(a.first, true);
      if (v.v == 0) {
        msgs_.push_back(a.second + ": error: assert failure");
        ++errors_;
      }
    } catch (AsmError& e) {
      msgs_.push_back(a.second + ": error: " + e.msg);
      ++errors_;
    }
  }
  if (o_.relax && !errors_) {
    // Forward jump with distance d (long): short it becomes 2 bytes smaller, distance d-2 must be in 1..127. Further
    // shortenings only make distances smaller, so the caller repeats until no candidates are left.
    for (auto& b : relax_br_) {
      Value v;
      try { v = eval(b.e, false); } catch (AsmError&) { continue; }
      if (!v.ok || v.ext || v.s != b.sect) continue;
      int64_t d = v.v - b.base;
      if (d >= 3 && d <= 129) res.relax_more.push_back(b.n);
    }
  }
  if (!o_.trace_path.empty()) {
    FILE* f = fopen(o_.trace_path.c_str(), "w");
    if (f) {
      static const char* sn[] = {"abs", "text", "data", "bss"};
      for (auto& t : trace_) {
        fprintf(f, "%s:%d %s %08X ", files_[t.file].c_str(), t.line, sn[t.sect], t.off);
        for (uint32_t i = 0; i < t.len && i < 16; ++i) fprintf(f, "%02X", sections_[t.sect].data[t.off + i]);
        if (t.len > 16) fprintf(f, "...(%u)", t.len);
        fprintf(f, "\n");
      }
      fclose(f);
    }
  }
  if (!errors_ && o_.errata) errata_scan();
  if (!errors_ && o_.collect_lines) {
    for (const ListRec& r : list_) {
      LineRec x;
      x.file = files_[r.file];
      x.line = r.line;
      x.text = r.text;
      x.cpu = r.cpu;
      x.ntrace = (int)(r.t1 - r.t0);
      if (r.t1 > r.t0) {
        x.sect = trace_[r.t0].sect;
        x.off = trace_[r.t0].off;
        for (size_t t = r.t0; t < r.t1; ++t)
          for (uint32_t i = 0; i < trace_[t].len; ++i) x.bytes.push_back(sections_[trace_[t].sect].data[trace_[t].off + i]);
      }
      res.lines.push_back(std::move(x));
    }
  }
  if (!o_.list_path.empty() && !write_listing(o_.list_path, path))
    msgs_.push_back("warning: cannot write listing " + o_.list_path);
  res.prints = prints_;
  res.errata = errata_count_;
  res.messages = msgs_;
  if (errors_) return res;
  try {
    if (o_.format == 'r') {
      // -fr: raw bytes from the first .org (rmac: exactly one .org)
      auto& t = sections_[S_TEXT].data;
      size_t from = first_org_off_ < 0 ? 0 : (size_t)first_org_off_;
      for (auto& sec : {S_TEXT, S_DATA})
        if (!sections_[sec].relocs.empty()) fail("-fr: relocatable values in raw image");
      res.object.assign(t.begin() + from, t.end());
    } else {
      res.object = write_aout();
    }
  } catch (AsmError& e) {
    res.messages.push_back("error: " + e.msg);
    return res;
  }
  res.ok = true;
  return res;
}

// .print like rmac 2.5: entries separated by commas, strings unchanged, expressions
// in upper-case hexadecimal without leading zeros; switches per entry: /d or /u decimal, /x hexadecimal, /w word
// (default: value & $FFFF), /l longword (/l/d signed). Output goes to standard output.
void Assembler::do_print(Cur& c) {
  std::string out;
  for (;;) {
    c.ws();
    if (c.p >= c.end) break;
    if (*c.p == '"' || *c.p == '\'') {
      out += parse_string(c);
    } else {
      bool dec = false, lng = false;
      while (c.peek() == '/') {
        ++c.p;
        const char f = (char)tolower((unsigned char)(c.p < c.end ? *c.p : 0));
        if (f == 'd' || f == 'u') dec = true;
        else if (f == 'l') lng = true;
        else if (f == 'w' || f == 'x') {}
        else fail("unknown print format flag");
        ++c.p;
        if (f == 'x') dec = false;
      }
      Expr e = parse_expr(c);
      Value v = eval(e, false);
      if (!v.ok) {
        // rmac prints unknown and undefined values as 0 and enters the first still
        // undefined symbol of the expression (from the left) into the symbol table: type 0, value 0
        v.v = 0;
        Symbol* first = nullptr;
        std::function<void(int)> walk = [&](int i) {
          if (i < 0 || first) return;
          const Node& nd = e.n[i];
          if (nd.k == Node::SYM && nd.sym && !nd.sym->defined && !nd.sym->external) { first = nd.sym; return; }
          walk(nd.a);
          walk(nd.b);
        };
        walk(e.root);
        if (first && !first->print_undef && first->def_order < 0) {
          first->print_undef = true;
          first->def_order = def_counter_++;
        }
      }
      char b[32];
      const uint64_t m = lng ? (uint32_t)v.v : (uint16_t)v.v;
      if (dec && lng) snprintf(b, sizeof b, "%d", (int32_t)(uint32_t)v.v);
      else if (dec) snprintf(b, sizeof b, "%llu", (unsigned long long)m);
      else snprintf(b, sizeof b, "%llX", (unsigned long long)m);
      out += b;
    }
    c.ws();
    if (c.p < c.end && *c.p == ',') { ++c.p; continue; }
    if (c.p < c.end) fail(".print: comma expected");
    break;
  }
  prints_.push_back(out);
}

Result assemble(const std::string& path, const Options& o) {
  Assembler a(o);
  return a.run(path);
}

}  // namespace jasm
