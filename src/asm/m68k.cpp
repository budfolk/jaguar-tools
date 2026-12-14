// jagasm: 68000 instructions. Form choice follows probes against rmac 2.5.2 with ~oall:
// absolute addresses long, except with .w; bra without size = word; add/sub/and/or/cmp #x,Dn as <ea>,Dn with # source;
// #x to a memory destination as ADDI/SUBI/ANDI/ORI/CMPI/EORI; eor #x,Dn as EORI; destination An as ADDA/SUBA/CMPA/MOVEA;
// cmp (Ay)+,(Ax)+ as CMPM; (An,Xn) without displacement = 0(An,Xn.w).
#include <cstdint>
#include <cctype>

#include "asm_impl.h"

namespace jasm {

namespace {

struct EA {
  int mode = -1;  // 0..7
  int reg = 0;
  Expr e;         // displacement, address or immediate value
  bool has_e = false;
  int xreg = 0;   // index register 0..15
  bool xlong = false;
  char abs_size = 0;  // 'w' or 'l'
  int special = 0;    // 1 SR, 2 CCR, 3 USP, 4 register list
  uint16_t mask = 0;  // register list (bit 0 = d0 ... bit 15 = a7)
};

enum { SP_SR = 1, SP_CCR = 2, SP_USP = 3, SP_LIST = 4 };

int size_code(const std::string& s) {  // 0 b, 1 w, 2 l
  if (s == "b" || s == "s") return 0;
  if (s.empty() || s == "w") return 1;
  if (s == "l") return 2;
  return -1;
}

}  // namespace

bool Assembler::is_reg68(const std::string& s0, int& r) const {
  std::string s = lower(s0);
  if (s.size() == 2 && (s[0] == 'd' || s[0] == 'a') && s[1] >= '0' && s[1] <= '7') {
    r = (s[0] == 'a' ? 8 : 0) + (s[1] - '0');
    return true;
  }
  if (s == "sp") { r = 15; return true; }
  auto it = syms_.find(s0);
  if (it != syms_.end() && it->second->is_reg && it->second->reg >= 100) {
    r = it->second->reg - 100;
    return true;
  }
  return false;
}

// read a register name at the cursor (without consuming it if there is none)
static bool peek_reg68(Assembler& A, Cur& c, int& r, bool allow_pc, bool& is_pc) {
  Cur s = c;
  s.ws();
  const char* b = s.p;
  while (s.p < s.end && (isalnum((unsigned char)*s.p) || *s.p == '_')) ++s.p;
  std::string w(b, s.p);
  is_pc = false;
  if (w.empty()) return false;
  if (allow_pc && lower(w) == "pc") { is_pc = true; c = s; return true; }
  if (A.is_reg68(w, r)) { c = s; return true; }
  return false;
}

static bool parse_index(Assembler& A, Cur& c, EA& ea) {
  int r;
  bool pc;
  if (!peek_reg68(A, c, r, false, pc)) A.fail("index register expected");
  ea.xreg = r;
  ea.xlong = false;
  if (c.p < c.end && *c.p == '.') {
    char s = (char)tolower(c.p[1]);
    if (s == 'l') ea.xlong = true;
    else if (s != 'w') A.fail("index size must be .w or .l");
    c.p += 2;
  }
  return true;
}

static uint16_t parse_reglist(Assembler& A, Cur& c, int first) {
  uint16_t m = 0;
  int r = first;
  for (;;) {
    int last = r;
    bool pc;
    if (c.peek() == '-') {
      ++c.p;
      if (!peek_reg68(A, c, last, false, pc)) A.fail("register list: register expected");
    }
    if (last < r) std::swap(last, r);
    for (int i = r; i <= last; ++i) m |= (uint16_t)(1u << i);
    if (c.peek() != '/') break;
    ++c.p;
    if (!peek_reg68(A, c, r, false, pc)) A.fail("register list: register expected");
  }
  return m;
}

static EA parse_ea_raw(Assembler& A, Cur& c) {
  EA ea;
  c.ws();
  if (c.p >= c.end) A.fail("missing operand");
  if (*c.p == '#') {
    ++c.p;
    ea.mode = 7; ea.reg = 4;
    ea.e = A.parse_expr(c);
    ea.has_e = true;
    return ea;
  }
  int r;
  bool pc;
  // -(An)
  if (*c.p == '-' && c.p + 1 < c.end && c.p[1] == '(') {
    Cur s = c;
    s.p += 2;
    if (peek_reg68(A, s, r, false, pc) && r >= 8 && s.eat(')')) {
      c = s;
      ea.mode = 4; ea.reg = r - 8;
      return ea;
    }
  }
  // register, SR/CCR/USP, register list
  {
    Cur s = c;
    const char* b = s.p;
    while (s.p < s.end && (isalnum((unsigned char)*s.p) || *s.p == '_')) ++s.p;
    std::string w(b, s.p);
    std::string lw = lower(w);
    Cur after = s;
    char nx = after.peek();
    bool term = nx == 0 || nx == ',' || nx == '-' || nx == '/';
    if (term && (lw == "sr" || lw == "ccr" || lw == "usp")) {
      c = s;
      ea.special = lw == "sr" ? SP_SR : lw == "ccr" ? SP_CCR : SP_USP;
      return ea;
    }
    if (term && A.is_reg68(w, r)) {
      c = s;
      if (nx == '-' || nx == '/') {
        ea.special = SP_LIST;
        ea.mask = parse_reglist(A, c, r);
        return ea;
      }
      ea.mode = r >= 8 ? 1 : 0;
      ea.reg = r & 7;
      return ea;
    }
  }
  // ( ... )
  if (*c.p == '(') {
    Cur s = c;
    ++s.p;
    if (peek_reg68(A, s, r, true, pc)) {
      if (s.eat(')')) {
        if (pc) A.fail("(pc) without displacement");
        if (r < 8) A.fail("(Dn) is not an addressing mode");
        c = s;
        if (c.peek() == '+') { ++c.p; ea.mode = 3; ea.reg = r - 8; return ea; }
        ea.mode = 2; ea.reg = r - 8;
        return ea;
      }
      if (s.eat(',')) {
        parse_index(A, s, ea);
        if (!s.eat(')')) A.fail(") expected");
        c = s;
        Node z; ea.e.n.push_back(z); ea.e.root = 0; ea.has_e = true;
        if (pc) { ea.mode = 7; ea.reg = 3; }
        else { if (r < 8) A.fail("base must be An"); ea.mode = 6; ea.reg = r - 8; }
        return ea;
      }
    }
    // (d16,An) / (d8,An,Xn) / (d,pc[,Xn])
    s = c;
    ++s.p;
    bool ok = true;
    Expr d;
    try { d = A.parse_expr(s); } catch (AsmError&) { ok = false; }
    if (ok && s.eat(',')) {
      if (!peek_reg68(A, s, r, true, pc)) A.fail("base register expected");
      ea.e = d; ea.has_e = true;
      if (s.eat(',')) {
        parse_index(A, s, ea);
        if (!s.eat(')')) A.fail(") expected");
        c = s;
        if (pc) { ea.mode = 7; ea.reg = 3; }
        else { if (r < 8) A.fail("base must be An"); ea.mode = 6; ea.reg = r - 8; }
        return ea;
      }
      if (!s.eat(')')) A.fail(") expected");
      c = s;
      if (pc) { ea.mode = 7; ea.reg = 2; }
      else { if (r < 8) A.fail("base must be An"); ea.mode = 5; ea.reg = r - 8; }
      return ea;
    }
  }
  // expression, then (An) / (An,Xn) / (pc) / size
  ea.e = A.parse_expr(c);
  ea.has_e = true;
  if (c.p < c.end && *c.p == '(') {
    Cur s = c;
    ++s.p;
    if (!peek_reg68(A, s, r, true, pc)) A.fail("base register expected");
    if (s.eat(',')) {
      parse_index(A, s, ea);
      if (!s.eat(')')) A.fail(") expected");
      c = s;
      if (pc) { ea.mode = 7; ea.reg = 3; }
      else { if (r < 8) A.fail("base must be An"); ea.mode = 6; ea.reg = r - 8; }
      return ea;
    }
    if (!s.eat(')')) A.fail(") expected");
    c = s;
    if (pc) { ea.mode = 7; ea.reg = 2; }
    else { if (r < 8) A.fail("base must be An"); ea.mode = 5; ea.reg = r - 8; }
    return ea;
  }
  if (c.p + 1 < c.end && c.p[0] == '.' && (tolower(c.p[1]) == 'w' || tolower(c.p[1]) == 'l') &&
      (c.p + 2 >= c.end || !isalnum((unsigned char)c.p[2]))) {
    ea.abs_size = (char)tolower(c.p[1]);
    c.p += 2;
  }
  ea.mode = 7;
  ea.reg = ea.abs_size == 'w' ? 0 : 1;
  return ea;
}

static bool opt_on(const Assembler& A, int n) { return (A.o_.opt >> n) & 1u; }

// known, non-relocatable value at the time of the line (rmac decides forms in one pass)
static bool known_abs(Assembler& A, const Expr& e, int64_t& v) {
  if (e.empty()) return false;
  Value x = A.eval(e, false);
  if (!x.ok || x.s != S_ABS || x.ext) return false;
  v = x.v;
  return true;
}

// +oall forms on the operand:
// o0: absolute address without size, known and absolute, as a 32-bit value <= $7FFF or >= $FFFF8000 -> abs.w;
// o3: 0(An) -> (An) (not 0(An,Xn), not 0(pc)).
static EA parse_ea(Assembler& A, Cur& c) {
  EA ea = parse_ea_raw(A, c);
  int64_t v;
  if (ea.mode == 7 && ea.reg == 1 && ea.abs_size == 0 && opt_on(A, 0) && known_abs(A, ea.e, v)) {
    uint32_t u = (uint32_t)v;
    if (u <= 0x7FFFu || u >= 0xFFFF8000u) {
      ea.reg = 0;
      Expr k;
      Node z;
      z.v = (int16_t)u;
      k.n.push_back(z);
      k.root = 0;
      ea.e = k;
    }
  } else if (ea.mode == 5 && opt_on(A, 3) && known_abs(A, ea.e, v) && v == 0) {
    ea.mode = 2;
  }
  return ea;
}

// write the extension words of an operand
static void emit_ext(Assembler& A, EA& ea, int sz) {
  if (ea.mode < 5) return;
  if (ea.mode == 5) { A.emit_value(ea.e, F_WORD, 2); return; }
  if (ea.mode == 6) {
    uint32_t off = A.loc();
    A.emit16((uint32_t)((ea.xreg << 12) | (ea.xlong ? 0x800 : 0)));
    Value v = A.eval(ea.e, false);
    if (!v.ok || v.s == S_UNDEF) { A.add_fixup(F_BYTE, off + 1, ea.e, 0); return; }
    if (v.s != S_ABS) A.fail("index displacement must be absolute");
    if (v.v < -128 || v.v > 127) A.fail("index displacement out of range -128..127");
    A.sections_[A.cur_].data[off + 1] = (uint8_t)v.v;
    return;
  }
  switch (ea.reg) {
    case 0: A.emit_value(ea.e, F_WORD, 2); return;
    case 1: A.emit_value(ea.e, F_LONG, 4); return;
    case 2: A.emit_value(ea.e, F_PCW, 2, A.pc_value()); return;
    case 3: {
      int64_t pc = A.pc_value();
      uint32_t off = A.loc();
      A.emit16((uint32_t)((ea.xreg << 12) | (ea.xlong ? 0x800 : 0)));
      Value v = A.eval(ea.e, false);
      if (!v.ok || v.s == S_UNDEF) { A.add_fixup(F_PCB, off + 1, ea.e, pc); return; }
      A.apply_fix(F_PCB, A.cur_, off + 1, v, pc, A.pc_sect(), 0, false, A.where());
      return;
    }
    case 4:
      if (sz == 0) { A.emit8(0); A.emit_value(ea.e, F_BYTE, 1); }
      else if (sz == 1) A.emit_value(ea.e, F_WORD, 2);
      else A.emit_value(ea.e, F_LONG, 4);
      return;
  }
}

static int eabits(const EA& ea) { return (ea.mode << 3) | ea.reg; }

static int cc_code(const std::string& s) {
  static const char* n[] = {"t", "f", "hi", "ls", "cc", "cs", "ne", "eq", "vc", "vs", "pl", "mi", "ge", "lt", "gt", "le"};
  for (int i = 0; i < 16; ++i)
    if (s == n[i]) return i;
  if (s == "hs") return 4;
  if (s == "lo") return 5;
  if (s == "ra") return 0;
  return -1;
}

bool Assembler::m68k(const std::string& mn, const std::string& size, Cur& c) {
  auto& A = *this;
  auto need_end = [&]() { if (!c.at_end()) fail("unexpected text after operands"); };
  auto op2 = [&](EA& s, EA& d) {
    s = parse_ea(A, c);
    if (!c.eat(',')) fail("comma expected");
    d = parse_ea(A, c);
    need_end();
  };
  auto start = [&]() { align_stmt(2); };
  int sz = size_code(size);

  // ---- without operands
  static const std::map<std::string, uint16_t> noop = {
      {"nop", 0x4E71}, {"rts", 0x4E75}, {"rte", 0x4E73}, {"rtr", 0x4E77},
      {"reset", 0x4E70}, {"trapv", 0x4E76}, {"illegal", 0x4AFC}};
  if (auto it = noop.find(mn); it != noop.end()) { start(); need_end(); emit16(it->second); return true; }

  // ---- branches
  if (mn.size() >= 2 && mn[0] == 'b' && (cc_code(mn.substr(1)) >= 0 || mn == "bsr" || mn == "bra")) {
    int cc = mn == "bsr" ? 1 : mn == "bra" ? 0 : cc_code(mn.substr(1));
    if (!(mn == "bsr" || mn == "bra") && (cc == 0 || cc == 1) && mn != "bt" && mn != "bf") cc = -1;
    if (cc >= 0 && mn != "bchg" && mn != "bclr" && mn != "bset" && mn != "btst") {
      start();
      Expr e = parse_expr(c);
      need_end();
      int64_t base = pc_value() + 2;
      uint32_t brn = size.empty() ? A.br_n_++ : 0;
      if (size == "s" || size == "b" || (size.empty() && A.o_.relax && A.o_.short_br.count(brn))) {
        uint32_t off = loc();
        emit16(0x6000 | (cc << 8));
        Value v = eval(e, false);
        if (!v.ok || v.s == S_UNDEF) add_fixup(F_BBRA, off + 1, e, base);
        else apply_fix(F_BBRA, cur_, off + 1, v, base, pc_sect(), 0, false, where());
      } else if (size.empty() && opt_on(A, 2) && [&] {
                   // o2: known target backward in the same section, distance -128..-1 -> .s
                   Value v = eval(e, false);
                   if (!v.ok || v.ext || v.s != pc_sect()) return false;
                   int64_t disp = v.v - base;
                   return disp >= -128 && disp < 0;
                 }()) {
        Value v = eval(e, false);
        emit16(0x6000 | (cc << 8) | ((uint32_t)(v.v - base) & 0xFF));
      } else if (size.empty() || size == "w") {
        if (size.empty() && A.o_.relax) A.relax_br_.push_back({brn, pc_sect(), loc(), e, base});
        emit16(0x6000 | (cc << 8));
        emit_value(e, F_WBRA, 2, base);
      } else {
        fail("invalid branch size ." + size);
      }
      return true;
    }
  }
  if (mn.size() >= 3 && mn[0] == 'd' && mn[1] == 'b') {
    std::string cs = mn.substr(2);
    int cc = cs == "ra" ? 1 : cc_code(cs);
    if (cc >= 0) {
      start();
      EA d = parse_ea(A, c);
      if (d.mode != 0) fail("dbcc: Dn expected");
      if (!c.eat(',')) fail("comma expected");
      Expr e = parse_expr(c);
      need_end();
      emit16(0x50C8 | (cc << 8) | d.reg);
      emit_value(e, F_WBRA, 2, pc_value());
      return true;
    }
  }
  if (mn.size() >= 2 && mn[0] == 's' && mn != "sub" && mn != "subq" && mn != "subi" && mn != "suba" && mn != "subx" &&
      mn != "swap" && mn != "stop" && mn != "sbcd") {
    int cc = cc_code(mn.substr(1));
    if (cc >= 0) {
      start();
      EA d = parse_ea(A, c);
      need_end();
      emit16(0x50C0 | (cc << 8) | eabits(d));
      emit_ext(A, d, 0);
      return true;
    }
  }

  // ---- simple forms
  if (mn == "moveq") {
    start();
    EA s, d;
    op2(s, d);
    if (s.mode != 7 || s.reg != 4 || d.mode != 0) fail("moveq #x,Dn");
    uint32_t off = loc();
    emit16(0x7000 | (d.reg << 9));
    Value v = eval(s.e, false);
    if (!v.ok || v.s == S_UNDEF) add_fixup(F_MOVEQ, off, s.e, 0);
    else apply_fix(F_MOVEQ, cur_, off, v, 0, pc_sect(), 0, false, where());
    return true;
  }
  if (mn == "trap") {
    start();
    EA s = parse_ea(A, c);
    need_end();
    uint32_t off = loc();
    emit16(0x4E40);
    Value v = eval(s.e, true);
    apply_fix(F_TRAP4, cur_, off, v, 0, pc_sect(), 0, false, where());
    return true;
  }
  if (mn == "stop") {
    start();
    EA s = parse_ea(A, c);
    need_end();
    emit16(0x4E72);
    emit_value(s.e, F_WORD, 2);
    return true;
  }
  if (mn == "link") {
    start();
    EA a, d;
    op2(a, d);
    emit16(0x4E50 | a.reg);
    emit_value(d.e, F_WORD, 2);
    return true;
  }
  if (mn == "unlk" || mn == "swap" || mn == "ext") {
    start();
    EA a = parse_ea(A, c);
    need_end();
    if (mn == "unlk") emit16(0x4E58 | a.reg);
    else if (mn == "swap") emit16(0x4840 | a.reg);
    else emit16((sz == 2 ? 0x48C0 : 0x4880) | a.reg);
    return true;
  }
  if (mn == "lea" || mn == "pea" || mn == "jmp" || mn == "jsr" || mn == "nbcd" || mn == "tas") {
    start();
    EA s = parse_ea(A, c);
    if (mn == "lea") {
      if (!c.eat(',')) fail("comma expected");
      EA d = parse_ea(A, c);
      need_end();
      int64_t n;
      // o4: lea n(An),An with n 1..8 -> addq.w #n,An
      if (opt_on(A, 4) && s.mode == 5 && d.mode == 1 && s.reg == d.reg && known_abs(A, s.e, n) && n >= 1 && n <= 8) {
        emit16(0x5048 | ((n & 7) << 9) | d.reg);
        return true;
      }
      emit16(0x41C0 | (d.reg << 9) | eabits(s));
    } else {
      need_end();
      uint16_t b = mn == "pea" ? 0x4840 : mn == "jmp" ? 0x4EC0 : mn == "jsr" ? 0x4E80 : mn == "nbcd" ? 0x4800 : 0x4AC0;
      emit16(b | eabits(s));
    }
    emit_ext(A, s, 2);
    return true;
  }
  if (mn == "clr" || mn == "neg" || mn == "negx" || mn == "not" || mn == "tst") {
    start();
    EA d = parse_ea(A, c);
    need_end();
    if (mn == "clr" && sz == 2 && d.mode == 0 && opt_on(A, 7)) { emit16(0x7000 | (d.reg << 9)); return true; }  // o7
    // there is no clr on an address register; rmac writes suba.w/.l An,An
    if (mn == "clr" && d.mode == 1 && sz != 0) { emit16((sz == 2 ? 0x91C8 : 0x90C8) | (d.reg << 9) | d.reg); return true; }
    uint16_t b = mn == "clr" ? 0x4200 : mn == "neg" ? 0x4400 : mn == "negx" ? 0x4000 : mn == "not" ? 0x4600 : 0x4A00;
    emit16(b | (sz << 6) | eabits(d));
    emit_ext(A, d, sz);
    return true;
  }
  if (mn == "mulu" || mn == "muls" || mn == "divu" || mn == "divs" || mn == "chk") {
    start();
    EA s, d;
    op2(s, d);
    uint16_t b = mn == "mulu" ? 0xC0C0 : mn == "muls" ? 0xC1C0 : mn == "divu" ? 0x80C0 : mn == "divs" ? 0x81C0 : 0x4180;
    emit16(b | (d.reg << 9) | eabits(s));
    emit_ext(A, s, 1);
    return true;
  }
  if (mn == "exg") {
    start();
    EA a, b;
    op2(a, b);
    if (a.mode == 0 && b.mode == 0) emit16(0xC140 | (a.reg << 9) | b.reg);
    else if (a.mode == 1 && b.mode == 1) emit16(0xC148 | (a.reg << 9) | b.reg);
    else if (a.mode == 0) emit16(0xC188 | (a.reg << 9) | b.reg);
    else emit16(0xC188 | (b.reg << 9) | a.reg);
    return true;
  }

  // ---- move
  if (mn == "move" || mn == "movea") {
    start();
    EA s, d;
    op2(s, d);
    if (s.special == SP_SR) { emit16(0x40C0 | eabits(d)); emit_ext(A, d, 1); return true; }
    if (d.special == SP_CCR) { emit16(0x44C0 | eabits(s)); emit_ext(A, s, 1); return true; }
    if (d.special == SP_SR) { emit16(0x46C0 | eabits(s)); emit_ext(A, s, 1); return true; }
    if (d.special == SP_USP) { emit16(0x4E60 | s.reg); return true; }
    if (s.special == SP_USP) { emit16(0x4E68 | d.reg); return true; }
    if (s.special == SP_CCR) { emit16(0x42C0 | eabits(d)); emit_ext(A, d, 1); return true; }
    int64_t q;
    // o1: move.l #x,Dn with x as int32 in -128..127 -> moveq
    if (sz == 2 && s.mode == 7 && s.reg == 4 && d.mode == 0 && opt_on(A, 1) && known_abs(A, s.e, q) &&
        (int32_t)q >= -128 && (int32_t)q <= 127) {
      emit16(0x7000 | (d.reg << 9) | ((uint32_t)q & 0xFF));
      return true;
    }
    int sc = sz == 0 ? 1 : sz == 1 ? 3 : 2;
    emit16((sc << 12) | (d.reg << 9) | (d.mode << 6) | eabits(s));
    emit_ext(A, s, sz);
    emit_ext(A, d, sz);
    return true;
  }
  if (mn == "movem") {
    start();
    EA a, b;
    op2(a, b);
    bool to_mem = a.special == SP_LIST || a.mode == 0 || a.mode == 1;
    EA& lst = to_mem ? a : b;
    EA& m = to_mem ? b : a;
    uint16_t mask = lst.special == SP_LIST ? lst.mask : (uint16_t)(1u << ((lst.mode == 1 ? 8 : 0) + lst.reg));
    if (to_mem && m.mode == 4) {
      uint16_t r = 0;
      for (int i = 0; i < 16; ++i) if (mask & (1u << i)) r |= (uint16_t)(1u << (15 - i));
      mask = r;
    }
    emit16(0x4880 | (to_mem ? 0 : 0x400) | (sz == 2 ? 0x40 : 0) | eabits(m));
    emit16(mask);
    emit_ext(A, m, sz);
    return true;
  }
  if (mn == "movep") {
    start();
    EA a, b;
    op2(a, b);
    bool to_mem = a.mode == 0;
    EA& dr = to_mem ? a : b;
    EA& m = to_mem ? b : a;
    int opm = (to_mem ? 6 : 4) + (sz == 2 ? 1 : 0);
    emit16(0x0008 | (dr.reg << 9) | (opm << 6) | m.reg);
    if (m.mode == 2) emit16(0);
    else emit_value(m.e, F_WORD, 2);
    return true;
  }

  // ---- arithmetic and logic
  struct Ar { const char* n; uint16_t base; uint16_t imm; bool has_a; };
  static const Ar ar[] = {{"add", 0xD000, 0x0600, true}, {"sub", 0x9000, 0x0400, true}, {"and", 0xC000, 0x0200, false},
                          {"or", 0x8000, 0x0000, false}, {"cmp", 0xB000, 0x0C00, true}, {"eor", 0xB100, 0x0A00, false}};
  for (auto& a : ar) {
    std::string n = a.n;
    if (mn != n && mn != n + "i" && mn != n + "a") continue;
    start();
    EA s, d;
    op2(s, d);
    bool imm = s.mode == 7 && s.reg == 4;
    // An as destination -> ADDA/SUBA/CMPA
    if (d.mode == 1 || mn == n + "a") {
      if (!a.has_a) fail(n + " with An as destination");
      int64_t x;
      // o8/o9, add/adda or sub/suba #x,An, x known:
      //   add: x 2..8 -> addq.<sz>; otherwise x in -32768..32767 except 0, 1 -> lea x(An),An.
      //   sub: x 2..8 -> addq.<sz> #x (rmac bug: addition instead of subtraction, reproduced);
      //        x -8..-1 -> addq.w #-x; otherwise x in -32768..32767 except 0, 1 -> lea -x(An),An.
      //   x 0 and 1 stay ADDA/SUBA. cmpa stays.
      if (imm && d.mode == 1 && n != "cmp" && known_abs(A, s.e, x)) {
        bool sub = n == "sub";
        int qs = sz == 2 ? 2 : 1;
        if (opt_on(A, 8) && x >= 2 && x <= 8) { emit16(0x5000 | ((x & 7) << 9) | (qs << 6) | 8 | d.reg); return true; }
        if (opt_on(A, 8) && sub && x >= -8 && x <= -1) { emit16(0x5048 | ((-x & 7) << 9) | d.reg); return true; }
        if (opt_on(A, 9) && x >= -32768 && x <= 32767 && x != 0 && x != 1) {
          emit16(0x41E8 | (d.reg << 9) | d.reg);
          emit16((uint32_t)(sub ? -x : x) & 0xFFFF);
          return true;
        }
      }
      emit16(a.base | (d.reg << 9) | (sz == 2 ? 0x1C0 : 0xC0) | eabits(s));
      emit_ext(A, s, sz == 2 ? 2 : 1);
      return true;
    }
    // CCR/SR
    if (d.special == SP_CCR || d.special == SP_SR) {
      if (!imm || (n != "and" && n != "or" && n != "eor")) fail("invalid form for CCR/SR");
      if (d.special == SP_CCR && sz != 0 && !size.empty()) fail("inappropriate addressing mode");
      emit16(a.imm | (d.special == SP_CCR ? 0x3C : 0x7C));
      if (d.special == SP_CCR) { emit8(0); emit_value(s.e, F_BYTE, 1); }
      else emit_value(s.e, F_WORD, 2);
      return true;
    }
    // cmp (Ay)+,(Ax)+ -> CMPM
    if (n == "cmp" && s.mode == 3 && d.mode == 3) {
      emit16(0xB108 | (d.reg << 9) | (sz << 6) | s.reg);
      return true;
    }
    if (imm && (mn == n + "i" || d.mode != 0 || n == "eor")) {
      emit16(a.imm | (sz << 6) | eabits(d));
      emit_ext(A, s, sz);
      emit_ext(A, d, sz);
      return true;
    }
    if (d.mode == 0 && n != "eor") {
      emit16(a.base | (d.reg << 9) | (sz << 6) | eabits(s));
      emit_ext(A, s, sz);
      return true;
    }
    if (s.mode == 0) {
      if (n == "cmp") fail("cmp Dn,<ea> does not exist");
      emit16(a.base | (s.reg << 9) | (n == "eor" ? 0 : 0x100) | (sz << 6) | eabits(d));
      emit_ext(A, d, sz);
      return true;
    }
    fail("invalid operands for " + mn);
  }
  if (mn == "addq" || mn == "subq") {
    start();
    EA s, d;
    op2(s, d);
    uint32_t off = loc();
    emit16((mn == "addq" ? 0x5000 : 0x5100) | (sz << 6) | eabits(d));
    Value v = eval(s.e, false);
    if (!v.ok || v.s == S_UNDEF) add_fixup(F_QUICK3, off, s.e, 0);
    else apply_fix(F_QUICK3, cur_, off, v, 0, pc_sect(), 0, false, where());
    emit_ext(A, d, sz);
    return true;
  }
  if (mn == "addx" || mn == "subx" || mn == "abcd" || mn == "sbcd") {
    start();
    EA s, d;
    op2(s, d);
    uint16_t b = mn == "addx" ? 0xD100 : mn == "subx" ? 0x9100 : mn == "abcd" ? 0xC100 : 0x8100;
    int z = (mn == "abcd" || mn == "sbcd") ? 0 : sz;
    emit16(b | (d.reg << 9) | (z << 6) | (s.mode == 4 ? 8 : 0) | s.reg);
    return true;
  }
  if (mn == "cmpm") {
    start();
    EA s, d;
    op2(s, d);
    emit16(0xB108 | (d.reg << 9) | (sz << 6) | s.reg);
    return true;
  }

  // ---- shifts and rotates
  static const char* sh[] = {"as", "ls", "rox", "ro"};
  for (int t = 0; t < 4; ++t) {
    std::string b = sh[t];
    if (mn != b + "l" && mn != b + "r") continue;
    int dir = mn.back() == 'l' ? 1 : 0;
    start();
    EA a = parse_ea(A, c);
    if (!c.eat(',')) {
      need_end();
      if (a.mode == 0) {  // one register: by 1
        emit16(0xE000 | (1 << 9) | (dir << 8) | (sz << 6) | (t << 3) | a.reg);
        return true;
      }
      emit16(0xE0C0 | (t << 9) | (dir << 8) | eabits(a));
      emit_ext(A, a, 1);
      return true;
    }
    EA d = parse_ea(A, c);
    need_end();
    if (a.mode == 0) {
      emit16(0xE020 | (a.reg << 9) | (dir << 8) | (sz << 6) | (t << 3) | d.reg);
      return true;
    }
    Value v = eval(a.e, true);
    if (v.v < 1 || v.v > 8) fail("shift count must be 1..8");
    emit16(0xE000 | ((v.v & 7) << 9) | (dir << 8) | (sz << 6) | (t << 3) | d.reg);
    return true;
  }

  // ---- bit instructions
  static const char* bt[] = {"btst", "bchg", "bclr", "bset"};
  for (int t = 0; t < 4; ++t) {
    if (mn != bt[t]) continue;
    start();
    EA s, d;
    op2(s, d);
    if (s.mode == 0) {
      emit16(0x0100 | (s.reg << 9) | (t << 6) | eabits(d));
      emit_ext(A, d, 0);
    } else {
      emit16(0x0800 | (t << 6) | eabits(d));
      emit_value(s.e, F_WORD, 2);
      emit_ext(A, d, 0);
    }
    return true;
  }
  return false;
}

}  // namespace jasm
