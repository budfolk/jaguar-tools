// jagasm: JRISC (Tom/GPU, Jerry/DSP). Encoding follows the opcode table and probes
// against rmac 2.5.2: reg1 = bits 9..5, reg2 = bits 4..0; load/store: reg1 = address;
// (r14+n) with n in longwords in the field; shlq stores 32-n (TRM); MOVEI: word, then longword with the low word first;
// without -n rmac inserts a NOP before a MOVEI directly after JUMP/JR (warning "MOVEI following JUMP").
#include <cstdint>
#include <cctype>

#include "asm_impl.h"

namespace jasm {

bool Assembler::is_risc_reg(const std::string& s0, int& r) {
  std::string s = lower(s0);
  if (s.size() >= 2 && s.size() <= 3 && s[0] == 'r' && isdigit((unsigned char)s[1]) &&
      (s.size() == 2 || isdigit((unsigned char)s[2]))) {
    int v = std::stoi(s.substr(1));
    if (v <= 31) { r = v; return true; }
  }
  auto it = syms_.find(s0);
  if (it != syms_.end() && it->second->is_reg && it->second->reg < 100) {
    r = it->second->reg;
    it->second->referenced = true;
    return true;
  }
  return false;
}

namespace {

enum Form { RR, R1, RD, IQ, IQ0, IQS, IQN, NONE, MOVEI, LOAD, STORE, JUMP, JR, MOVE, PACK };

struct RInfo { const char* n; int op; Form f; int cpu; };  // cpu: 0 both, 1 GPU, 2 DSP

const RInfo kRisc[] = {
    {"add", 0, RR, 0}, {"addc", 1, RR, 0}, {"addq", 2, IQ, 0}, {"addqt", 3, IQ, 0},
    {"sub", 4, RR, 0}, {"subc", 5, RR, 0}, {"subq", 6, IQ, 0}, {"subqt", 7, IQ, 0},
    {"neg", 8, RD, 0}, {"and", 9, RR, 0}, {"or", 10, RR, 0}, {"xor", 11, RR, 0},
    {"not", 12, RD, 0}, {"btst", 13, IQ0, 0}, {"bset", 14, IQ0, 0}, {"bclr", 15, IQ0, 0},
    {"mult", 16, RR, 0}, {"imult", 17, RR, 0}, {"imultn", 18, RR, 0}, {"resmac", 19, RD, 0},
    {"imacn", 20, RR, 0}, {"div", 21, RR, 0}, {"abs", 22, RD, 0}, {"sh", 23, RR, 0},
    {"shlq", 24, IQN, 0}, {"shrq", 25, IQ, 0}, {"sha", 26, RR, 0}, {"sharq", 27, IQ, 0},
    {"ror", 28, RR, 0}, {"rorq", 29, IQ, 0}, {"cmp", 30, RR, 0}, {"cmpq", 31, IQS, 0},
    {"sat8", 32, RD, 1}, {"subqmod", 32, IQ, 2}, {"sat16", 33, RD, 1}, {"sat16s", 33, RD, 2},
    {"move", 34, MOVE, 0}, {"moveq", 35, IQ0, 0}, {"moveta", 36, RR, 0}, {"movefa", 37, RR, 0},
    {"movei", 38, MOVEI, 0}, {"loadb", 39, LOAD, 0}, {"loadw", 40, LOAD, 0}, {"load", 41, LOAD, 0},
    {"loadp", 42, LOAD, 1}, {"sat32s", 42, RD, 2}, {"storeb", 45, STORE, 0}, {"storew", 46, STORE, 0},
    {"store", 47, STORE, 0}, {"storep", 48, STORE, 1}, {"mirror", 48, RD, 2}, {"jump", 52, JUMP, 0},
    {"jr", 53, JR, 0}, {"mmult", 54, RR, 0}, {"mtoi", 55, RR, 0}, {"normi", 56, RR, 0},
    {"nop", 57, NONE, 0}, {"sat24", 62, RD, 1}, {"pack", 63, PACK, 1}, {"unpack", 63, PACK, 1},
    {"addqmod", 63, IQ, 2},
};

int cc_name(const std::string& s) {
  static const std::pair<const char*, int> t[] = {
      {"t", 0}, {"a", 0}, {"ne", 1}, {"nz", 1}, {"eq", 2}, {"z", 2}, {"cc", 4}, {"nc", 4}, {"hs", 4},
      {"hi", 5}, {"cs", 8}, {"c", 8}, {"lo", 8}, {"pl", 0x14}, {"nn", 0x14}, {"mi", 0x18}, {"n", 0x18},
      {"f", 0x1F}, {"never", 0x1F}};
  for (auto& p : t)
    if (s == p.first) return p.second;
  return -1;
}

}  // namespace

bool Assembler::risc(const std::string& mn, Cur& c) {
  const RInfo* in = nullptr;
  int want = cpu_ == CPU_GPU ? 1 : 2;
  for (auto& r : kRisc)
    if (mn == r.n && (r.cpu == 0 || r.cpu == want)) { in = &r; break; }
  if (!in) return false;
  risc_stmt_ = true;
  align_stmt(2);

  auto reg = [&]() {
    c.ws();
    const char* b = c.p;
    while (c.p < c.end && (isalnum((unsigned char)*c.p) || *c.p == '_' || *c.p == '.' || *c.p == '?')) ++c.p;
    std::string w(b, c.p);
    int r;
    if (!is_risc_reg(w, r)) fail("RISC register expected: " + w);
    return r;
  };
  auto comma = [&]() { if (!c.eat(',')) fail("comma expected"); };
  auto end = [&]() { if (!c.at_end()) fail("unexpected text after operands"); };
  auto word = [&](int r1, int r2) { emit16((uint32_t)((in->op << 10) | ((r1 & 31) << 5) | (r2 & 31))); };
  auto quick = [&](FixKind k) {
    if (!c.eat('#')) fail("#value expected");
    Expr e = parse_expr(c);
    comma();
    int rd = reg();
    end();
    uint32_t off = loc();
    word(0, rd);
    Value v = eval(e, false);
    if (!v.ok || v.s == S_UNDEF) add_fixup(k, off, e, 0);
    else apply_fix(k, cur_, off, v, 0, pc_sect(), 0, false, where());
  };

  switch (in->f) {
    case NONE: end(); word(0, 0); break;
    case RR: { int a = reg(); comma(); int b = reg(); end(); word(a, b); break; }
    case RD: { int a = reg(); end(); word(0, a); break; }
    case PACK: { int a = reg(); end(); word(mn == "unpack" ? 1 : 0, a); break; }
    case IQ: quick(F_RQ); break;
    case IQ0: quick(F_RQ0); break;
    case IQS: quick(F_RQS); break;
    case IQN: quick(F_RQN); break;
    case MOVE: {
      c.ws();
      if (c.end - c.p >= 2 && tolower(c.p[0]) == 'p' && tolower(c.p[1]) == 'c' &&
          (c.p + 2 >= c.end || !isalnum((unsigned char)c.p[2]))) {
        c.p += 2;
        comma();
        int d = reg();
        end();
        emit16((uint32_t)((51 << 10) | d));
        break;
      }
      int a = reg(); comma(); int b = reg(); end(); word(a, b);
      break;
    }
    case MOVEI: {
      if (!c.eat('#')) fail("expected movei #value,Rn");
      Expr e = parse_expr(c);
      comma();
      int d = reg();
      end();
      if (last_risc_op_ == 52 || last_risc_op_ == 53) {
        if (o_.legacy) {
          emit16(57u << 10);
          warn("MOVEI following JUMP, inserting NOP to fix your BROKEN CODE");
        } else {
          warn("MOVEI immediately follows JUMP");
        }
      }
      word(0, d);
      emit_value(e, F_MOVEI, 4);
      break;
    }
    case LOAD: case STORE: {
      int data = -1;
      if (in->f == STORE) { data = reg(); comma(); }
      if (!c.eat('(')) fail("( expected");
      int base = reg();
      int op = in->op;
      if (c.eat('+')) {
        // index register or longword offset
        Cur s = c;
        s.ws();
        const char* b = s.p;
        while (s.p < s.end && (isalnum((unsigned char)*s.p) || *s.p == '_')) ++s.p;
        int ri;
        std::string w(b, s.p);
        if (is_risc_reg(w, ri) && s.peek() == ')') {
          c = s;
          if (!c.eat(')')) fail(") expected");
          if (base != 14 && base != 15) fail("indexed form only with r14/r15");
          if (op != 41 && op != 47) fail("indexed form only for load/store");
          op = in->f == LOAD ? (base == 14 ? 58 : 59) : (base == 14 ? 60 : 61);
          if (in->f == LOAD) { comma(); data = reg(); }
          end();
          emit16((uint32_t)((op << 10) | (ri << 5) | data));
          break;
        }
        Expr e = parse_expr(c);
        if (!c.eat(')')) fail(") expected");
        if (in->f == LOAD) { comma(); data = reg(); }
        end();
        Value v = eval(e, false);
        if (v.ok && v.s == S_ABS && v.v == 0) {
          emit16((uint32_t)((op << 10) | (base << 5) | data));
          break;
        }
        if (base != 14 && base != 15) fail("offset form only with r14/r15");
        if (op != 41 && op != 47) fail("offset form only for load/store");
        op = in->f == LOAD ? (base == 14 ? 43 : 44) : (base == 14 ? 49 : 50);
        uint32_t off = loc();
        emit16((uint32_t)((op << 10) | data));
        if (!v.ok || v.s == S_UNDEF) add_fixup(F_R14, off, e, 0);
        else apply_fix(F_R14, cur_, off, v, 0, pc_sect(), 0, false, where());
        break;
      }
      if (!c.eat(')')) fail(") expected");
      if (in->f == LOAD) { comma(); data = reg(); }
      end();
      emit16((uint32_t)((op << 10) | (base << 5) | data));
      break;
    }
    case JUMP: case JR: {
      // [cc,] target
      int cc = 0;
      Cur s = c;
      s.ws();
      const char* b = s.p;
      while (s.p < s.end && (isalnum((unsigned char)*s.p) || *s.p == '_')) ++s.p;
      std::string w(b, s.p);
      bool have_cc = false;
      if (s.peek() == ',') {
        int k = cc_name(lower(w));
        Symbol* sy = w.empty() ? nullptr : lookup(w, false);
        if (sy && sy->is_cc) { cc = sy->reg; have_cc = true; }
        else if (k >= 0) { cc = k; have_cc = true; }
        if (have_cc) { c = s; comma(); }
      }
      if (!have_cc) {
        // expression as a condition?
        Cur t = c;
        bool expr_cc = false;
        try {
          Expr e = parse_expr(t);
          if (t.peek() == ',') {
            Value v = eval(e, false);
            if (v.ok && v.s == S_ABS) { cc = (int)v.v; expr_cc = true; c = t; comma(); }
          }
        } catch (AsmError&) {}
        (void)expr_cc;
      }
      if (in->f == JUMP) {
        if (!c.eat('(')) fail("jump: (Rn) expected");
        int r = reg();
        if (!c.eat(')')) fail(") expected");
        end();
        word(r, cc);
      } else {
        Expr e = parse_expr(c);
        end();
        uint32_t off = loc();
        int64_t base = pc_value() + 2;
        word(0, cc);
        Value v = eval(e, false);
        if (!v.ok || v.s == S_UNDEF) add_fixup(F_JR, off, e, base);
        else apply_fix(F_JR, cur_, off, v, base, pc_sect(), 0, false, where());
      }
      break;
    }
  }
  last_risc_op_ = in->op;
  return true;
}

}  // namespace jasm
