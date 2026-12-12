// jagasm: expressions. Rules follow probes against rmac 2.5.2:
// values 64 bit unsigned; + - * << >> & | ^ in 64 bit (>> logical); / signed, truncated to 32 bit;
// % unsigned 64 bit; comparisons unsigned 64 bit, result 0/1; = is equality, <> and != inequality.
// Without -4 strictly left to right, with -4 C precedence.
#include "asm_impl.h"

#include <cstdint>
#include <cctype>

namespace jasm {

enum Op {
  OP_ADD = 1, OP_SUB, OP_MUL, OP_DIV, OP_MOD, OP_SHL, OP_SHR, OP_AND, OP_OR, OP_XOR,
  OP_LT, OP_GT, OP_LE, OP_GE, OP_EQ, OP_NE,
  OP_NEG, OP_NOT, OP_LNOT
};

static int prec_c(int op) {
  switch (op) {
    case OP_OR: return 1;
    case OP_XOR: return 2;
    case OP_AND: return 3;
    case OP_EQ: case OP_NE: return 4;
    case OP_LT: case OP_GT: case OP_LE: case OP_GE: return 5;
    case OP_SHL: case OP_SHR: return 6;
    case OP_ADD: case OP_SUB: return 7;
    case OP_MUL: case OP_DIV: case OP_MOD: return 8;
  }
  return 0;
}

static bool sym_start(char c) { return isalpha((unsigned char)c) || c == '_' || c == '.' || c == '?'; }
static bool sym_char(char c) { return isalnum((unsigned char)c) || c == '_' || c == '?' || c == '$' || c == '@'; }

bool Assembler::parse_symbol_name(Cur& c, std::string& out) {
  c.ws();
  if (c.p >= c.end || !sym_start(*c.p)) return false;
  const char* s = c.p;
  ++c.p;
  while (c.p < c.end && sym_char(*c.p)) ++c.p;
  out.assign(s, c.p);
  return true;
}

// read a binary operator (without consuming it if there is none)
static int peek_binop(Cur& c, int& len) {
  c.ws();
  if (c.p >= c.end) return 0;
  char a = *c.p, b = c.p + 1 < c.end ? c.p[1] : 0;
  len = 1;
  switch (a) {
    case '+': return OP_ADD;
    case '-': return OP_SUB;
    case '*': return OP_MUL;
    case '/': return OP_DIV;
    case '%': return OP_MOD;
    case '&': return OP_AND;
    case '|': return OP_OR;
    case '^': if (b == '^') return 0; return OP_XOR;
    case '<':
      if (b == '<') { len = 2; return OP_SHL; }
      if (b == '=') { len = 2; return OP_LE; }
      if (b == '>') { len = 2; return OP_NE; }
      return OP_LT;
    case '>':
      if (b == '>') { len = 2; return OP_SHR; }
      if (b == '=') { len = 2; return OP_GE; }
      return OP_GT;
    case '=':
      if (b == '=') return 0;  // rmac: == is not allowed in an expression
      return OP_EQ;
    case '!':
      if (b == '=') { len = 2; return OP_NE; }
      return 0;
  }
  return 0;
}

static int add_node(Expr& e, Node n) {
  e.n.push_back(n);
  return (int)e.n.size() - 1;
}

Expr Assembler::parse_expr(Cur& c) {
  Expr e;
  e.root = parse_bin(c, e, 1);
  return e;
}

int Assembler::parse_bin(Cur& c, Expr& e, int minprec) {
  int lhs = parse_unary(c, e);
  for (;;) {
    int len = 0;
    int op = peek_binop(c, len);
    if (!op) break;
    if (o_.c_prec) {
      int pr = prec_c(op);
      if (pr < minprec) break;
      c.p += len;
      int rhs = parse_bin(c, e, pr + 1);
      Node n; n.k = Node::BIN; n.op = op; n.a = lhs; n.b = rhs;
      lhs = add_node(e, n);
    } else {
      c.p += len;
      int rhs = parse_unary(c, e);
      Node n; n.k = Node::BIN; n.op = op; n.a = lhs; n.b = rhs;
      lhs = add_node(e, n);
    }
  }
  return lhs;
}

int Assembler::parse_unary(Cur& c, Expr& e) {
  c.ws();
  if (c.p >= c.end) fail("missing expression");
  char ch = *c.p;
  char nx = c.p + 1 < c.end ? c.p[1] : 0;
  Node n;
  if (ch == '-' || ch == '~' || ch == '!') {
    ++c.p;
    int a = parse_unary(c, e);
    n.k = Node::UN; n.op = ch == '-' ? OP_NEG : ch == '~' ? OP_NOT : OP_LNOT; n.a = a;
    return add_node(e, n);
  }
  if (ch == '+') { ++c.p; return parse_unary(c, e); }
  if (ch == '(' || ch == '[') {
    ++c.p;
    int r = parse_bin(c, e, 1);
    if (!c.eat(ch == '(' ? ')' : ']')) fail("missing closing bracket");
    return r;
  }
  if (isdigit((unsigned char)ch)) {
    uint64_t v = 0;
    while (c.p < c.end && isdigit((unsigned char)*c.p)) v = v * 10 + (*c.p++ - '0');
    n.v = (int64_t)v;
    return add_node(e, n);
  }
  if (ch == '$' && isxdigit((unsigned char)nx)) {
    ++c.p;
    uint64_t v = 0;
    while (c.p < c.end && isxdigit((unsigned char)*c.p)) {
      char d = *c.p++;
      v = v * 16 + (isdigit((unsigned char)d) ? d - '0' : (tolower(d) - 'a' + 10));
    }
    n.v = (int64_t)v;
    return add_node(e, n);
  }
  if (ch == '%' && (nx == '0' || nx == '1')) {
    ++c.p;
    uint64_t v = 0;
    while (c.p < c.end && (*c.p == '0' || *c.p == '1')) v = v * 2 + (*c.p++ - '0');
    n.v = (int64_t)v;
    return add_node(e, n);
  }
  if (ch == '@' && nx >= '0' && nx <= '7') {
    ++c.p;
    uint64_t v = 0;
    while (c.p < c.end && *c.p >= '0' && *c.p <= '7') v = v * 8 + (*c.p++ - '0');
    n.v = (int64_t)v;
    return add_node(e, n);
  }
  if (ch == '\'' || ch == '"') {
    char q = ch;
    ++c.p;
    uint64_t v = 0;
    while (c.p < c.end && *c.p != q) {
      char d = *c.p++;
      if (d == '\\' && c.p < c.end) {
        char x = *c.p++;
        d = x == 'n' ? '\n' : x == 'r' ? '\r' : x == 't' ? '\t' : x == '0' ? 0 : x;
      }
      v = (v << 8) | (uint8_t)d;
    }
    if (c.p >= c.end) fail("unterminated string");
    ++c.p;
    n.v = (int64_t)v;
    return add_node(e, n);
  }
  if (ch == '*' || (ch == '$' && !isxdigit((unsigned char)nx))) {
    ++c.p;
    n.k = Node::PC;
    if (ch == '*') { n.v = line_pc_; n.pcs = line_pcs_; }
    else { n.v = pc_value(); n.pcs = pc_sect(); }
    return add_node(e, n);
  }
  if (ch == '^' && nx == '^') {
    c.p += 2;
    std::string kw;
    if (!parse_symbol_name(c, kw)) fail("^^ without keyword");
    kw = lower(kw);
    if (kw == "defined" || kw == "referenced") {
      std::string name;
      if (!parse_symbol_name(c, name)) fail("^^" + kw + " without symbol");
      Symbol* s = lookup(name, false);
      bool r = kw == "defined" ? (s && s->defined && !s->is_reg && !s->is_cc) || (s && (s->is_reg || s->is_cc))
                               : (s && s->referenced);
      n.v = r ? 1 : 0;
      return add_node(e, n);
    }
    if (kw == "macdef") {
      std::string name;
      if (!parse_symbol_name(c, name)) fail("^^macdef without name");
      n.v = macros_.count(name) ? 1 : 0;
      return add_node(e, n);
    }
    if (kw == "streq") {
      std::string a = parse_string(c);
      if (!c.eat(',')) fail("^^streq: missing comma");
      std::string b = parse_string(c);
      n.v = a == b ? 1 : 0;
      return add_node(e, n);
    }
    if (kw == "abscount") {
      n.v = sections_[S_ABS].size;
      return add_node(e, n);
    }
    if (kw == "filesize") {
      std::string f = parse_string(c);
      std::string path = find_file(f);
      FILE* fp = fopen(path.c_str(), "rb");
      if (!fp) fail("^^filesize: file not found: " + f);
      fseek(fp, 0, SEEK_END);
      n.v = ftell(fp);
      fclose(fp);
      return add_node(e, n);
    }
    fail("unknown ^^" + kw);
  }
  std::string name;
  if (parse_symbol_name(c, name)) {
    n.k = Node::SYM;
    n.sym = lookup(name, true);
    return add_node(e, n);
  }
  fail(std::string("unexpected character in expression: '") + ch + "'");
}

Value Assembler::eval(const Expr& e, bool final_pass) {
  if (e.empty()) fail("empty expression");
  return eval_node(e, e.root, final_pass);
}

Value Assembler::eval_node(const Expr& e, int i, bool final_pass) {
  const Node& n = e.n[i];
  Value r;
  switch (n.k) {
    case Node::CONST: r.v = n.v; return r;
    case Node::PC: r.v = n.v; r.s = n.pcs; return r;
    case Node::SYM: {
      Symbol* s = n.sym;
      s->referenced = true;
      if (s->is_reg || s->is_cc) { r.v = s->reg; return r; }
      if (s->defined) { r.v = s->value; r.s = s->sect; return r; }
      if (s->external) { r.v = 0; r.s = S_UNDEF; r.ext = s; return r; }
      if (final_pass) fail("undefined symbol: " + s->name);
      r.ok = false;
      return r;
    }
    case Node::UN: {
      Value a = eval_node(e, n.a, final_pass);
      if (!a.ok) return a;
      if (a.s != S_ABS) fail("operator applied to relocatable value");
      uint64_t x = (uint64_t)a.v;
      if (n.op == OP_NEG) x = (uint64_t)0 - x;
      else if (n.op == OP_NOT) x = ~x;
      else x = x == 0;
      r.v = (int64_t)x;
      return r;
    }
    case Node::BIN: {
      Value a = eval_node(e, n.a, final_pass);
      Value b = eval_node(e, n.b, final_pass);
      if (!a.ok) return a;
      if (!b.ok) return b;
      uint64_t x = (uint64_t)a.v, y = (uint64_t)b.v;
      if (n.op == OP_ADD) {
        if (a.s != S_ABS && b.s != S_ABS) fail("sum of two relocatable values");
        r.v = (int64_t)(x + y);
        r.s = a.s != S_ABS ? a.s : b.s;
        r.ext = a.ext ? a.ext : b.ext;
        return r;
      }
      if (n.op == OP_SUB) {
        r.v = (int64_t)(x - y);
        if (b.s == S_ABS) { r.s = a.s; r.ext = a.ext; return r; }
        if (a.s == b.s && a.s != S_UNDEF) { r.s = S_ABS; return r; }
        if (a.s == S_UNDEF && b.s == S_UNDEF && a.ext == b.ext) { r.s = S_ABS; return r; }
        fail("difference of values from different sections");
      }
      // rmac 2.5.2 shifts a label by its offset in the section and keeps the section relocation (expr.c SHL/SHR: the
      // left value's attribute stays). The linker then adds the base unshifted, so the result is (offset<<n)+base
      // instead of address<<n. Same bytes as rmac, plus a warning.
      if ((n.op == OP_SHL || n.op == OP_SHR) && a.s != S_ABS && a.s != S_UNDEF && b.s == S_ABS) {
        warn_once(std::string("shift of relocatable value: like rmac, the linker adds the section base unshifted "
                              "(result is (offset") + (n.op == OP_SHL ? "<<" : ">>") + "n)+base, not address" +
                  (n.op == OP_SHL ? "<<" : ">>") + "n)");
        r.v = (int64_t)(n.op == OP_SHL ? (y >= 64 ? 0 : x << y) : (y >= 64 ? 0 : x >> y));
        r.s = a.s;
        r.ext = nullptr;
        return r;
      }
      const bool cmp = n.op == OP_LT || n.op == OP_GT || n.op == OP_LE || n.op == OP_GE || n.op == OP_EQ ||
                       n.op == OP_NE;
      // comparing two labels of the same section is absolute (rmac; a 3D game's ".assert sflcell=mfloor+32768")
      const bool same = cmp && a.s == b.s && a.s != S_UNDEF && a.ext == b.ext;
      if (!same && (a.s != S_ABS || b.s != S_ABS)) fail("operator requires absolute values");
      r.s = S_ABS;
      r.ext = nullptr;
      uint64_t z = 0;
      switch (n.op) {
        case OP_MUL: z = x * y; break;
        case OP_DIV: {
          int32_t p = (int32_t)x, q = (int32_t)y;
          if (q == 0) fail("division by zero");
          z = (uint64_t)(int64_t)(int32_t)((int64_t)p / q);
          break;
        }
        case OP_MOD: if (y == 0) fail("division by zero"); z = x % y; break;
        case OP_SHL: z = y >= 64 ? 0 : x << y; break;
        case OP_SHR: z = y >= 64 ? 0 : x >> y; break;
        case OP_AND: z = x & y; break;
        case OP_OR: z = x | y; break;
        case OP_XOR: z = x ^ y; break;
        case OP_LT: z = x < y; break;
        case OP_GT: z = x > y; break;
        case OP_LE: z = x <= y; break;
        case OP_GE: z = x >= y; break;
        case OP_EQ: z = x == y; break;
        case OP_NE: z = x != y; break;
      }
      r.v = (int64_t)z;
      return r;
    }
  }
  return r;
}

int64_t Assembler::abs_value(Cur& c) {
  Expr e = parse_expr(c);
  Value v = eval(e, false);
  if (!v.ok) fail("expression cannot be evaluated (forward reference)");
  if (v.s != S_ABS) fail("absolute value expected");
  return v.v;
}

}  // namespace jasm
