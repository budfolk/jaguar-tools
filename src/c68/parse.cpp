// jagc: parser and type checking, see parse.h. Own code following ISO C11 (6.5 expressions, 6.7 declarations, 6.8
// statements) with the GCC forms used by real projects: __attribute__, ({ }), case a ... b, __asm__ with operands,
// __builtin_offsetof/va_*/return_address/expect, _Static_assert, designated initializers.
// Layout as GCC m68k-elf -m68000: alignment at most 2, enum without negative values = unsigned int.
#include "parse.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <stdexcept>

namespace jagc {

// ---- Basic types
namespace {
Type g_void{TY_VOID, 1, 1}, g_bool{TY_BOOL, 1, 1}, g_char{TY_CHAR, 1, 1}, g_schar{TY_SCHAR, 1, 1},
    g_uchar{TY_UCHAR, 1, 1}, g_short{TY_SHORT, 2, 2}, g_ushort{TY_USHORT, 2, 2}, g_int{TY_INT, 4, 2},
    g_uint{TY_UINT, 4, 2}, g_long{TY_LONG, 4, 2}, g_ulong{TY_ULONG, 4, 2}, g_llong{TY_LLONG, 8, 2},
    g_ullong{TY_ULLONG, 8, 2}, g_float{TY_FLOAT, 4, 2}, g_double{TY_DOUBLE, 8, 2}, g_ldouble{TY_LDOUBLE, 12, 2},
    g_valist{TY_VALIST, 4, 2};
}  // namespace
TypeP ty_void() { return &g_void; }
TypeP ty_bool() { return &g_bool; }
TypeP ty_char() { return &g_char; }
TypeP ty_schar() { return &g_schar; }
TypeP ty_uchar() { return &g_uchar; }
TypeP ty_short() { return &g_short; }
TypeP ty_ushort() { return &g_ushort; }
TypeP ty_int() { return &g_int; }
TypeP ty_uint() { return &g_uint; }
TypeP ty_long() { return &g_long; }
TypeP ty_ulong() { return &g_ulong; }
TypeP ty_llong() { return &g_llong; }
TypeP ty_ullong() { return &g_ullong; }

TypeP unqual(TypeP t) { return t && t->origin ? t->origin : t; }
bool is_integer(TypeP t) {
  t = unqual(t);
  return t->k >= TY_BOOL && t->k <= TY_ULLONG ? true : t->k == TY_ENUM;
}
bool is_unsigned(TypeP t) {
  t = unqual(t);
  switch (t->k) {
    case TY_BOOL: case TY_UCHAR: case TY_USHORT: case TY_UINT: case TY_ULONG: case TY_ULLONG: case TY_PTR: return true;
    default: return false;
  }
}
bool is_float(TypeP t) { t = unqual(t); return t->k == TY_FLOAT || t->k == TY_DOUBLE || t->k == TY_LDOUBLE; }
bool is_arith(TypeP t) { return is_integer(t) || is_float(t); }
bool is_ptr(TypeP t) { t = unqual(t); return t->k == TY_PTR; }
bool is_scalar(TypeP t) { return is_arith(t) || is_ptr(t); }
bool is_record(TypeP t) { t = unqual(t); return t->k == TY_STRUCT || t->k == TY_UNION; }

std::string type_str(TypeP t) {
  if (!t) return "?";
  std::string q = std::string(t->is_const ? "const " : "") + (t->is_volatile ? "volatile " : "");
  t = unqual(t);
  static const char* n[] = {"void", "_Bool", "char", "signed char", "unsigned char", "short", "unsigned short", "int",
                            "unsigned int", "long", "unsigned long", "long long", "unsigned long long", "float",
                            "double", "long double", "enum", "*", "[]", "()", "struct", "union", "va_list"};
  switch (t->k) {
    case TY_PTR: return q + type_str(t->base) + "*";
    case TY_ARRAY: return q + type_str(t->base) + "[" + std::to_string(t->len) + "]";
    case TY_FUNC: return q + type_str(t->base) + "()";
    case TY_STRUCT: case TY_UNION: return q + n[t->k] + " " + t->tag;
    default: return q + n[t->k];
  }
}

namespace {

struct ParseError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

struct Attr {
  int align = 0;
  bool noinline = false, always_inline = false, used = false, packed = false, may_alias = false;
  std::string opt;
};

struct DeclSpec {
  TypeP ty = nullptr;
  bool is_typedef = false, is_static = false, is_extern = false, is_inline = false, is_register = false;
  Attr attr;
};

struct ScopeEnt {
  Obj* obj = nullptr;
  TypeP tdef = nullptr;
  bool is_enum = false;
  long long enum_val = 0;
};

struct Scope {
  std::map<std::string, ScopeEnt> vars;
  std::map<std::string, TypeP> tags;
};

// Result of constant evaluation (address constants for initializers)
struct CVal {
  long long v = 0;
  Obj* obj = nullptr;       // + address of an object
  std::string label;        // + address of a label (string literal)
  bool ok = true;
};

class Parser {
 public:
  Parser(const std::vector<Token>& t, const std::vector<std::string>& files, Unit& u) : T(t), F(files), U(u) {
    scopes.emplace_back();
  }
  void unit();
  std::vector<std::string> errs, warns;

 private:
  const std::vector<Token>& T;
  const std::vector<std::string>& F;
  Unit& U;
  size_t p = 0;
  std::vector<Scope> scopes;
  Obj* fn = nullptr;                     // current function
  std::vector<Node*> switches;           // open switches
  std::map<std::string, int> static_counter;
  int str_counter = 0;
  std::string pragma_opt;

  // ---- Tokens
  const Token& tok(size_t k = 0) const {
    static Token eof;
    return p + k < T.size() ? T[p + k] : eof;
  }
  bool is(const char* s, size_t k = 0) const { return tok(k).s == s && tok(k).k != T_STRING && tok(k).k != T_CHAR; }
  bool eat(const char* s) { if (is(s)) { ++p; return true; } return false; }
  void need(const char* s) { if (!eat(s)) fail(std::string("expected '") + s + "', found '" + tok().s + "'"); }
  [[noreturn]] void fail(const std::string& m) {
    const Token& t = tok();
    std::string f = t.file >= 0 && t.file < (int)F.size() ? F[t.file] : "?";
    throw ParseError(f + ":" + std::to_string(t.line) + ": " + m);
  }
  // E155: jagc has no floating point arithmetic (no FPU, no soft-float library). Declaring and copying works
  // (bit patterns); any arithmetic, conversion or condition with float/double/long double is an error instead of
  // silent integer code (audit: float a + b produced add.l).
  int unevaluated_ = 0;  // E158: nothing is computed inside sizeof/_Alignof, floating point is allowed there
  void no_float(TypeP t, const char* what) {
    if (t && is_float(t) && !unevaluated_)
      fail(std::string("floating point is not supported (") + what + "): jagc has no float arithmetic for the 68000 "
           "(no FPU, no soft-float library); rewrite it in fixed point, for example 16.16 in an int, which is also much "
           "faster on the Jaguar; only if that is not possible, compile this file with an m68k-elf gcc: "
           "tools/cbuild.py ... --gcc GCC --with-gcc FILE.c (docs/program-build.md)");
  }
  Node* cond_of(Node* e) {
    e = decay(e);
    no_float(e->ty, "as a condition");
    return e;
  }
  void warn(const std::string& m) {
    const Token& t = tok();
    std::string f = t.file >= 0 && t.file < (int)F.size() ? F[t.file] : "?";
    warns.push_back(f + ":" + std::to_string(t.line) + ": " + m);
  }
  std::string ident() {
    if (tok().k != T_IDENT) fail("expected identifier, found '" + tok().s + "'");
    return T[p++].s;
  }

  // ---- Storage
  TypeP new_type(const Type& proto) {
    U.types.push_back(std::make_unique<Type>(proto));
    return U.types.back().get();
  }
  Node* nn(NK k, const Token* at = nullptr) {
    U.nodes.push_back(std::make_unique<Node>());
    Node* n = U.nodes.back().get();
    n->k = k;
    const Token& t = at ? *at : tok();
    n->file = t.file;
    n->line = t.line;
    return n;
  }
  Obj* new_obj(const std::string& name, TypeP ty) {
    U.objs.push_back(std::make_unique<Obj>());
    Obj* o = U.objs.back().get();
    o->name = name;
    o->asm_name = name;
    o->ty = ty;
    o->file = tok().file;
    o->line = tok().line;
    return o;
  }

  // ---- Type construction
  TypeP ptr_to(TypeP b) {
    Type t;
    t.k = TY_PTR; t.size = 4; t.align = 2; t.base = b;
    return new_type(t);
  }
  TypeP array_of(TypeP b, long long n) {
    Type t;
    t.k = TY_ARRAY; t.base = b; t.len = n;
    t.size = n < 0 ? 0 : (int)(b->size * n);
    t.align = b->align;
    return new_type(t);
  }
  TypeP qualified(TypeP b, bool c, bool v) {
    if (!c && !v) return b;
    if (b->is_const == c && b->is_volatile == v) return b;
    Type t = *b;
    t.is_const = c || b->is_const;
    t.is_volatile = v || b->is_volatile;
    t.origin = unqual(b);
    return new_type(t);
  }
  TypeP with_align(TypeP b, int al) {
    Type t = *b;
    t.align = al;
    if (b->k != TY_STRUCT && b->k != TY_UNION) t.origin = unqual(b);
    if (t.size % al) t.size += al - t.size % al;
    return new_type(t);
  }

  // ---- Scopes
  ScopeEnt* find_var(const std::string& n) {
    for (size_t i = scopes.size(); i-- > 0;) {
      auto it = scopes[i].vars.find(n);
      if (it != scopes[i].vars.end()) return &it->second;
    }
    return nullptr;
  }
  TypeP find_tag(const std::string& n) {
    for (size_t i = scopes.size(); i-- > 0;) {
      auto it = scopes[i].tags.find(n);
      if (it != scopes[i].tags.end()) return it->second;
    }
    return nullptr;
  }
  bool is_typename(size_t k = 0) {
    const Token& t = tok(k);
    if (t.k != T_IDENT) return false;
    static const std::set<std::string> kw = {
        "void", "_Bool", "char", "short", "int", "long", "float", "double", "signed", "unsigned", "struct", "union",
        "enum", "typedef", "static", "extern", "auto", "register", "const", "volatile", "inline", "restrict",
        "__restrict", "__restrict__", "__inline", "__inline__", "__signed__", "__signed", "__const", "__const__",
        "__volatile__", "__volatile", "__attribute__", "__attribute", "__extension__", "_Noreturn", "_Alignas",
        "__builtin_va_list", "_Thread_local", "__typeof__", "typeof", "__typeof"};
    if (kw.count(t.s)) return true;
    ScopeEnt* e = find_var(t.s);
    return e && e->tdef;
  }

  // ---- Attributes
  void attributes(Attr& a) {
    for (;;) {
      if (is("__extension__")) { ++p; continue; }
      if (!(is("__attribute__") || is("__attribute"))) return;
      ++p;
      need("(");
      need("(");
      while (!is(")")) {
        std::string n = ident();
        while (n.size() > 4 && n.compare(0, 2, "__") == 0 && n.compare(n.size() - 2, 2, "__") == 0)
          n = n.substr(2, n.size() - 4);
        if (eat("(")) {
          if (n == "aligned") {
            CVal v = const_eval(assign_expr());
            a.align = (int)v.v;
          } else if (n == "optimize") {
            while (!is(")")) { if (tok().k == T_STRING) a.opt += tok().s; ++p; }
          } else {
            int depth = 1;
            while (depth > 0) {
              if (is("(")) ++depth;
              else if (is(")")) --depth;
              if (depth > 0) ++p;
            }
          }
          need(")");
        } else {
          if (n == "aligned") a.align = 8;  // largest alignment without a value (GCC m68k: 2)
          else if (n == "noinline") a.noinline = true;
          else if (n == "always_inline") a.always_inline = true;
          else if (n == "used") a.used = true;
          else if (n == "packed") a.packed = true;
          else if (n == "may_alias") a.may_alias = true;
        }
        if (!eat(",")) break;
      }
      need(")");
      need(")");
    }
  }

  // ---- Declaration specifiers
  // __asm__("name") after a declarator: register name (register ... __asm__("a5")) or assembler name
  std::string asm_name() {
    if (!(is("__asm__") || is("asm") || is("__asm"))) return "";
    ++p;
    need("(");
    std::string s;
    while (tok().k == T_STRING) { s += unescape(tok().s, 1, tok().s.size() - 1); ++p; }
    need(")");
    return s;
  }
  DeclSpec declspec(bool allow_storage = true) {
    DeclSpec d;
    enum { VOID = 1, BOOL = 1 << 2, CHAR = 1 << 4, SHORT = 1 << 6, INT = 1 << 8, LONG = 1 << 10, FLOAT = 1 << 12,
           DOUBLE = 1 << 14, OTHER = 1 << 16, SIGNED = 1 << 17, UNSIGNED = 1 << 18 };
    int cnt = 0;
    bool c = false, v = false;
    TypeP ty = nullptr;
    for (;;) {
      if (is("__attribute__") || is("__attribute") || is("__extension__")) { attributes(d.attr); continue; }
      const std::string s = tok().s;
      if (tok().k != T_IDENT) break;
      if (s == "typedef") { d.is_typedef = true; ++p; continue; }
      if (s == "static") { d.is_static = true; ++p; continue; }
      if (s == "extern") { d.is_extern = true; ++p; continue; }
      if (s == "auto" || s == "_Thread_local") { ++p; continue; }
      if (s == "register") { d.is_register = true; ++p; continue; }
      if (s == "inline" || s == "__inline" || s == "__inline__") { d.is_inline = true; ++p; continue; }
      if (s == "_Noreturn") { ++p; continue; }
      if (s == "const" || s == "__const" || s == "__const__") { c = true; ++p; continue; }
      if (s == "volatile" || s == "__volatile__" || s == "__volatile") { v = true; ++p; continue; }
      if (s == "restrict" || s == "__restrict" || s == "__restrict__") { ++p; continue; }
      if (s == "_Alignas") {
        ++p; need("(");
        if (is_typename()) d.attr.align = typename_()->align;
        else d.attr.align = (int)const_eval(cond_expr()).v;
        need(")");
        continue;
      }
      if (s == "struct" || s == "union") {
        if (cnt) fail("conflicting type specifiers");
        ++p;
        ty = record_spec(s == "union");
        cnt += OTHER;
        continue;
      }
      if (s == "enum") {
        if (cnt) fail("conflicting type specifiers");
        ++p;
        ty = enum_spec();
        cnt += OTHER;
        continue;
      }
      if (s == "__builtin_va_list") { ty = &g_valist; cnt += OTHER; ++p; continue; }
      if (s == "typeof" || s == "__typeof__" || s == "__typeof") {
        ++p; need("(");
        if (is_typename()) ty = typename_();
        else { Node* e = expr(); ty = e->ty; }
        need(")");
        cnt += OTHER;
        continue;
      }
      if (cnt == 0 || ((cnt & OTHER) == 0 && !(s == "void" || s == "_Bool" || s == "char" || s == "short" ||
                                                 s == "int" || s == "long" || s == "float" || s == "double" ||
                                                 s == "signed" || s == "__signed__" || s == "__signed" ||
                                                 s == "unsigned"))) {
        if (cnt == 0) {
          ScopeEnt* e = find_var(s);
          if (e && e->tdef) { ty = e->tdef; cnt += OTHER; ++p; continue; }
        }
      }
      if (s == "void") cnt += VOID;
      else if (s == "_Bool") cnt += BOOL;
      else if (s == "char") cnt += CHAR;
      else if (s == "short") cnt += SHORT;
      else if (s == "int") cnt += INT;
      else if (s == "long") cnt += LONG;
      else if (s == "float") cnt += FLOAT;
      else if (s == "double") cnt += DOUBLE;
      else if (s == "signed" || s == "__signed__" || s == "__signed") cnt |= SIGNED;
      else if (s == "unsigned") cnt |= UNSIGNED;
      else break;
      ++p;
    }
    (void)allow_storage;
    if (!(cnt & OTHER)) {
      switch (cnt) {
        case VOID: ty = &g_void; break;
        case BOOL: ty = &g_bool; break;
        case CHAR: ty = &g_char; break;
        case SIGNED + CHAR: ty = &g_schar; break;
        case UNSIGNED + CHAR: ty = &g_uchar; break;
        case SHORT: case SHORT + INT: case SIGNED + SHORT: case SIGNED + SHORT + INT: ty = &g_short; break;
        case UNSIGNED + SHORT: case UNSIGNED + SHORT + INT: ty = &g_ushort; break;
        case 0: case INT: case SIGNED: case SIGNED + INT: ty = &g_int; break;
        case UNSIGNED: case UNSIGNED + INT: ty = &g_uint; break;
        case LONG: case LONG + INT: case SIGNED + LONG: case SIGNED + LONG + INT: ty = &g_long; break;
        case UNSIGNED + LONG: case UNSIGNED + LONG + INT: ty = &g_ulong; break;
        case LONG + LONG: case LONG + LONG + INT: case SIGNED + LONG + LONG: case SIGNED + LONG + LONG + INT:
          ty = &g_llong; break;
        case UNSIGNED + LONG + LONG: case UNSIGNED + LONG + LONG + INT: ty = &g_ullong; break;
        case FLOAT: ty = &g_float; break;
        case DOUBLE: ty = &g_double; break;
        case LONG + DOUBLE: ty = &g_ldouble; break;
        default: fail("invalid type specifier");
      }
    }
    ty = qualified(ty, c, v);
    d.ty = ty;
    return d;
  }

  // struct/union
  TypeP record_spec(bool is_union) {
    Attr a;
    attributes(a);
    std::string tag;
    if (tok().k == T_IDENT) tag = ident();
    if (!tag.empty() && !is("{")) {
      TypeP t = find_tag(tag);
      if (t) return t;
      Type n;
      n.k = is_union ? TY_UNION : TY_STRUCT;
      n.tag = tag;
      n.complete = false;
      n.size = 0;
      t = new_type(n);
      scopes.back().tags[tag] = t;
      return t;
    }
    need("{");
    TypeP t = nullptr;
    if (!tag.empty()) {
      auto it = scopes.back().tags.find(tag);
      if (it != scopes.back().tags.end() && !it->second->complete) t = it->second;
    }
    if (!t) {
      Type n;
      n.k = is_union ? TY_UNION : TY_STRUCT;
      n.tag = tag;
      t = new_type(n);
      if (!tag.empty()) scopes.back().tags[tag] = t;
    }
    std::vector<Member> mem;
    while (!eat("}")) {
      if (is("_Static_assert")) { static_assert_(); continue; }
      DeclSpec ds = declspec();
      bool first = true;
      if (is(";")) {  // anonymous struct/union
        ++p;
        Member m;
        m.ty = ds.ty;
        mem.push_back(m);
        continue;
      }
      while (first || eat(",")) {
        first = false;
        Member m;
        if (is(":")) { ++p; m.bit_width = (int)const_eval(cond_expr()).v; m.ty = ds.ty; mem.push_back(m); continue; }
        std::string name;
        TypeP mt = declarator(ds.ty, name);
        Attr ma = ds.attr;
        attributes(ma);
        if (eat(":")) m.bit_width = (int)const_eval(cond_expr()).v;
        attributes(ma);
        if (ma.align && mt->align < ma.align) mt = with_align(mt, ma.align);
        m.name = name;
        m.ty = mt;
        mem.push_back(m);
      }
      need(";");
    }
    Attr a2;
    attributes(a2);
    a.align = std::max(a.align, a2.align);
    a.packed = a.packed || a2.packed;
    // layout
    int off = 0, al = 1;
    int bitpos = 0;   // for bit-fields: bits used from off*8
    int size = 0;
    for (auto& m : mem) {
      int mal = a.packed ? 1 : m.ty->align;
      if (m.bit_width >= 0) {
        // GCC m68k (PCC_BITFIELD_TYPE_MATTERS): a field must not cross the boundary of its type
        int us = m.ty->size;
        int cur = is_union ? 0 : off * 8 + bitpos;
        if (m.bit_width == 0) {
          cur = (cur + us * 8 - 1) / (us * 8) * (us * 8);
          off = cur / 8; bitpos = cur % 8;
          continue;
        }
        int unit_start = cur / (us * 8) * (us * 8);
        if (cur + m.bit_width > unit_start + us * 8) unit_start = (cur + us * 8 - 1) / (us * 8) * (us * 8);
        int start = std::max(cur, unit_start);
        m.offset = unit_start / 8;
        m.unit_size = us;
        m.bit_offset = start - unit_start;
        int end = start + m.bit_width;
        if (is_union) size = std::max(size, (end + 7) / 8);
        else { off = end / 8; bitpos = end % 8; }
        al = std::max(al, mal);
        continue;
      }
      if (bitpos) { off += 1; bitpos = 0; }
      if (is_union) {
        m.offset = 0;
        size = std::max(size, m.ty->size);
      } else {
        if (off % mal) off += mal - off % mal;
        m.offset = off;
        if (m.ty->k == TY_ARRAY && m.ty->len < 0) { /* flexible array member */ }
        off += m.ty->size;
      }
      al = std::max(al, mal);
    }
    if (bitpos) { off += 1; bitpos = 0; }
    if (!is_union) size = off;
    if (a.align) al = std::max(al, a.align);
    if (size % al) size += al - size % al;
    t->members = mem;
    t->size = size;
    t->align = al;
    t->complete = true;
    t->packed = a.packed;
    return t;
  }

  TypeP enum_spec() {
    Attr a;
    attributes(a);
    std::string tag;
    if (tok().k == T_IDENT) tag = ident();
    if (!tag.empty() && !is("{")) {
      TypeP t = find_tag(tag);
      if (t) return t;
      Type n = g_uint;
      n.tag = tag;
      t = new_type(n);
      scopes.back().tags[tag] = t;
      return t;
    }
    need("{");
    long long v = 0;
    bool neg = false;
    std::vector<std::string> names;
    while (!eat("}")) {
      std::string n = ident();
      attributes(a);
      if (eat("=")) v = const_eval(cond_expr()).v;
      ScopeEnt e;
      e.is_enum = true;
      e.enum_val = v;
      scopes.back().vars[n] = e;
      if (v < 0) neg = true;
      ++v;
      if (!eat(",")) { need("}"); break; }
    }
    attributes(a);
    // GCC: unsigned int without negative values, otherwise int
    Type n = neg ? g_int : g_uint;
    n.tag = tag;
    n.origin = neg ? &g_int : &g_uint;
    TypeP t = new_type(n);
    if (!tag.empty()) scopes.back().tags[tag] = t;
    return t;
  }

  // ---- Declarators
  TypeP pointers(TypeP t) {
    while (eat("*")) {
      t = ptr_to(t);
      bool c = false, v = false;
      for (;;) {
        if (is("const") || is("__const") || is("__const__")) { c = true; ++p; }
        else if (is("volatile") || is("__volatile__") || is("__volatile")) { v = true; ++p; }
        else if (is("restrict") || is("__restrict") || is("__restrict__")) ++p;
        else if (is("__attribute__")) { Attr a; attributes(a); }
        else break;
      }
      t = qualified(t, c, v);
    }
    return t;
  }

  TypeP type_suffix(TypeP t) {
    if (eat("(")) return func_params(t);
    if (eat("[")) {
      while (is("static") || is("const") || is("restrict")) ++p;
      if (eat("]")) {
        t = type_suffix(t);
        return array_of(t, -1);
      }
      long long n = const_eval(cond_expr()).v;
      need("]");
      t = type_suffix(t);
      return array_of(t, n);
    }
    return t;
  }

  TypeP func_params(TypeP ret) {
    Type ft;
    ft.k = TY_FUNC;
    ft.base = ret;
    ft.size = 1;
    ft.align = 2;
    if (is("void") && is(")", 1)) { p += 2; return new_type(ft); }
    if (eat(")")) { ft.oldstyle = true; return new_type(ft); }
    // K&R name list
    if (tok().k == T_IDENT && !is_typename() && (is(",", 1) || is(")", 1))) {
      ft.oldstyle = true;
      while (!eat(")")) { ft.params.push_back({ident(), &g_int}); eat(","); }
      return new_type(ft);
    }
    while (!eat(")")) {
      if (eat("...")) { ft.variadic = true; need(")"); break; }
      DeclSpec ds = declspec();
      std::string name;
      TypeP pt = declarator(ds.ty, name, true);
      Attr a;
      attributes(a);
      if (unqual(pt)->k == TY_ARRAY) pt = qualified(ptr_to(pt->base), pt->is_const, pt->is_volatile);
      else if (unqual(pt)->k == TY_FUNC) pt = ptr_to(pt);
      ft.params.push_back({name, pt});
      if (!eat(",")) { need(")"); break; }
    }
    return new_type(ft);
  }

  // declarator with a name (abstract = name optional)
  TypeP declarator(TypeP t, std::string& name, bool abstract = false) {
    Attr a;
    attributes(a);
    t = pointers(t);
    attributes(a);
    if (is("(") && !(abstract && (is_typename(1) || is(")", 1)))) {
      // nested declarator: apply the suffixes after the parenthesis first
      ++p;
      size_t start = p;
      int depth = 1;
      while (depth) { if (is("(")) ++depth; else if (is(")")) --depth; ++p; }
      TypeP outer = type_suffix(t);
      size_t end = p;
      p = start;
      TypeP r = declarator(outer, name, abstract);
      need(")");
      p = end;
      return r;
    }
    if (tok().k == T_IDENT && !(abstract && is_typename())) {
      std::string s = tok().s;
      if (s != "__attribute__" && s != "__asm__" && s != "asm" && s != "__asm") name = ident();
    } else if (!abstract) {
      fail("expected identifier in declarator, found '" + tok().s + "'");
    }
    attributes(a);
    return type_suffix(t);
  }

  TypeP typename_() {
    DeclSpec ds = declspec(false);
    std::string n;
    return declarator(ds.ty, n, true);
  }

  // ---- Expressions: types and conversions
  static bool is_lvalue_kind(NK k) { return k == N_VAR || k == N_DEREF || k == N_MEMBER || k == N_COMPOUND_LIT || k == N_STR; }

  // E158: every type conversion (implicit via cast(), explicit in cast_expr) checks for floating point here; only
  // the same type (qualifiers ignored) and (void) stay allowed.
  void check_conv(TypeP from, TypeP to) {
    if (!from || !to) return;
    TypeP a = unqual(from), b = unqual(to);
    if (a != b && b->k != TY_VOID && (is_float(a) || is_float(b))) no_float(is_float(a) ? a : b, "conversion");
  }
  Node* cast(Node* e, TypeP t) {
    if (!e->ty) return e;
    TypeP a = unqual(e->ty), b = unqual(t);
    if (a == b && e->ty->is_const == t->is_const) return e;
    check_conv(a, b);
    Node* n = nn(N_CAST);
    n->file = e->file; n->line = e->line;
    n->a = e;
    n->ty = t;
    return n;
  }
  // decay of array/function to pointer
  Node* decay(Node* e) {
    TypeP t = unqual(e->ty);
    if (t->k == TY_ARRAY) {
      Node* n = nn(N_ADDR);
      n->file = e->file; n->line = e->line;
      n->a = e;
      n->ty = ptr_to(t->base);
      return n;
    }
    if (t->k == TY_FUNC) {
      Node* n = nn(N_ADDR);
      n->file = e->file; n->line = e->line;
      n->a = e;
      n->ty = ptr_to(e->ty);
      return n;
    }
    return e;
  }
  TypeP promote(TypeP t) {
    t = unqual(t);
    switch (t->k) {
      case TY_BOOL: case TY_CHAR: case TY_SCHAR: case TY_UCHAR: case TY_SHORT: case TY_USHORT: return &g_int;
      case TY_FLOAT: return &g_double;
      default: return t;
    }
  }
  int rank(TypeP t) {
    switch (unqual(t)->k) {
      case TY_INT: case TY_UINT: return 1;
      case TY_LONG: case TY_ULONG: return 2;
      case TY_LLONG: case TY_ULLONG: return 3;
      default: return 0;
    }
  }
  TypeP common(TypeP a, TypeP b) {
    no_float(a, "arithmetic or comparison");
    no_float(b, "arithmetic or comparison");
    if (unqual(a)->k == TY_LDOUBLE || unqual(b)->k == TY_LDOUBLE) return &g_ldouble;
    if (unqual(a)->k == TY_DOUBLE || unqual(b)->k == TY_DOUBLE) return &g_double;
    if (unqual(a)->k == TY_FLOAT || unqual(b)->k == TY_FLOAT) return &g_float;
    a = promote(a);
    b = promote(b);
    if (unqual(a)->k == TY_FLOAT) a = &g_float;
    if (unqual(b)->k == TY_FLOAT) b = &g_float;
    if (unqual(a) == unqual(b)) return unqual(a);
    bool ua = is_unsigned(a), ub = is_unsigned(b);
    int ra = rank(a), rb = rank(b);
    if (ua == ub) return ra >= rb ? unqual(a) : unqual(b);
    TypeP us = ua ? a : b, sg = ua ? b : a;
    int ru = ua ? ra : rb, rs = ua ? rb : ra;
    if (ru >= rs) return unqual(us);
    if (sg->size > us->size) return unqual(sg);
    // same size: unsigned version of the signed type
    switch (unqual(sg)->k) {
      case TY_LONG: return &g_ulong;
      case TY_LLONG: return &g_ullong;
      default: return &g_uint;
    }
  }
  void arith_conv(Node*& a, Node*& b) {
    TypeP t = common(a->ty, b->ty);
    a = cast(a, t);
    b = cast(b, t);
  }

  Node* num(long long v, TypeP t, const Token* at = nullptr) {
    Node* n = nn(N_NUM, at);
    n->val = v;
    n->ty = t;
    return n;
  }

  Node* binary(NK k, Node* a, Node* b, const Token& at) {
    a = decay(a);
    b = decay(b);
    Node* n = nn(k, &at);
    switch (k) {
      case N_ADD: case N_SUB: {
        bool pa = is_ptr(a->ty), pb = is_ptr(b->ty);
        if (pa && pb && k == N_SUB) {
          n->a = a; n->b = b; n->ty = &g_long;
          return n;
        }
        if (pa || pb) {
          if (pb) std::swap(a, b);
          b = cast(b, &g_long);
          n->a = a; n->b = b; n->ty = a->ty;
          return n;
        }
        arith_conv(a, b);
        n->a = a; n->b = b; n->ty = a->ty;
        return n;
      }
      case N_MUL: case N_DIV: case N_MOD: case N_AND: case N_OR: case N_XOR:
        arith_conv(a, b);
        n->a = a; n->b = b; n->ty = a->ty;
        return n;
      case N_SHL: case N_SHR:
        a = cast(a, promote(a->ty));
        b = cast(b, promote(b->ty));
        n->a = a; n->b = b; n->ty = a->ty;
        return n;
      case N_EQ: case N_NE: case N_LT: case N_LE: case N_GT: case N_GE:
        if (is_ptr(a->ty) || is_ptr(b->ty)) {
          if (!is_ptr(a->ty)) a = cast(a, b->ty);
          if (!is_ptr(b->ty)) b = cast(b, a->ty);
        } else {
          arith_conv(a, b);
        }
        n->a = a; n->b = b; n->ty = &g_int;
        return n;
      case N_LOGAND: case N_LOGOR:
        no_float(a->ty, "as a condition");
        no_float(b->ty, "as a condition");
        n->a = a; n->b = b; n->ty = &g_int;
        return n;
      default:
        fail("internal: binary");
    }
  }

  // ---- Constant evaluation
  long long wrap(long long v, TypeP t) {
    t = unqual(t);
    switch (t->k) {
      case TY_BOOL: return v != 0;
      case TY_CHAR: case TY_SCHAR: return (int8_t)v;
      case TY_UCHAR: return (uint8_t)v;
      case TY_SHORT: return (int16_t)v;
      case TY_USHORT: return (uint16_t)v;
      case TY_INT: case TY_LONG: return (int32_t)v;
      case TY_UINT: case TY_ULONG: case TY_PTR: return (uint32_t)v;
      default: return v;
    }
  }
 public:
  CVal const_eval(Node* e) {
    CVal r = ceval(e);
    if (!r.ok) {
      std::string f = e->file >= 0 && e->file < (int)F.size() ? F[e->file] : "?";
      throw ParseError(f + ":" + std::to_string(e->line) + ": expected constant expression");
    }
    return r;
  }
 private:
  CVal ceval(Node* e) {
    CVal r;
    auto bad = [&]() { CVal x; x.ok = false; return x; };
    switch (e->k) {
      case N_NUM: r.v = e->val; return r;
      case N_CAST: {
        CVal a = ceval(e->a);
        if (!a.ok) return a;
        if (a.obj || !a.label.empty()) {
          if (unqual(e->ty)->size < 4) return bad();
          return a;
        }
        if (unqual(e->a->ty)->k == TY_FLOAT || unqual(e->a->ty)->k == TY_DOUBLE) return bad();
        a.v = wrap(a.v, e->ty);
        return a;
      }
      case N_ADDR: return addr_eval(e->a);
      case N_VAR:
        if (unqual(e->ty)->k == TY_ARRAY || unqual(e->ty)->k == TY_FUNC) return addr_eval(e);
        return bad();
      case N_STR: return addr_eval(e);
      case N_ADD: case N_SUB: {
        CVal a = ceval(e->a), b = ceval(e->b);
        if (!a.ok || !b.ok) return bad();
        if (is_ptr(e->a->ty) && !is_ptr(e->b->ty)) {
          long long sz = elem_size(e->a->ty);
          a.v += (e->k == N_ADD ? 1 : -1) * b.v * sz;
          if (b.obj || !b.label.empty()) return bad();
          return a;
        }
        if (e->k == N_SUB && is_ptr(e->a->ty) && is_ptr(e->b->ty)) {
          if (a.obj != b.obj || a.label != b.label) return bad();
          r.v = (a.v - b.v) / elem_size(e->a->ty);
          return r;
        }
        if (b.obj || !b.label.empty()) {
          if (e->k == N_SUB || a.obj || !a.label.empty()) return bad();
          b.v = wrap(a.v + b.v, e->ty);
          return b;
        }
        a.v = wrap(e->k == N_ADD ? a.v + b.v : a.v - b.v, e->ty);
        if (a.obj || !a.label.empty()) a.v = e->k == N_ADD ? a.v : a.v;
        return a;
      }
      case N_COND: {
        CVal c = ceval(e->a);
        if (!c.ok || c.obj || !c.label.empty()) return bad();
        return c.v ? ceval(e->b) : ceval(e->c);
      }
      case N_COMMA: return ceval(e->b);
      default: break;
    }
    // pure number operations
    auto un = [&](NK k) -> bool { return k == N_NEG || k == N_NOT || k == N_BITNOT; };
    if (un(e->k)) {
      CVal a = ceval(e->a);
      if (!a.ok || a.obj || !a.label.empty()) {
        if (e->k == N_NOT && a.ok) { r.v = 0; return r; }
        return bad();
      }
      if (e->k == N_NEG) r.v = wrap(-a.v, e->ty);
      else if (e->k == N_NOT) r.v = !a.v;
      else r.v = wrap(~a.v, e->ty);
      return r;
    }
    if (e->a && e->b) {
      CVal a = ceval(e->a), b = ceval(e->b);
      if (!a.ok || !b.ok || a.obj || b.obj || !a.label.empty() || !b.label.empty()) return bad();
      bool u = is_unsigned(e->a->ty);
      unsigned long long ua = (unsigned long long)a.v, ub = (unsigned long long)b.v;
      if (unqual(e->a->ty)->size == 4) { ua &= 0xFFFFFFFFull; ub &= 0xFFFFFFFFull; }
      switch (e->k) {
        case N_MUL: r.v = wrap(a.v * b.v, e->ty); return r;
        case N_DIV: if (!b.v) return bad(); r.v = wrap(u ? (long long)(ua / ub) : a.v / b.v, e->ty); return r;
        case N_MOD: if (!b.v) return bad(); r.v = wrap(u ? (long long)(ua % ub) : a.v % b.v, e->ty); return r;
        case N_AND: r.v = wrap(a.v & b.v, e->ty); return r;
        case N_OR: r.v = wrap(a.v | b.v, e->ty); return r;
        case N_XOR: r.v = wrap(a.v ^ b.v, e->ty); return r;
        case N_SHL: r.v = wrap((long long)((unsigned long long)a.v << b.v), e->ty); return r;
        case N_SHR: r.v = wrap(u ? (long long)(ua >> b.v) : a.v >> b.v, e->ty); return r;
        case N_EQ: r.v = a.v == b.v; return r;
        case N_NE: r.v = a.v != b.v; return r;
        case N_LT: r.v = u ? ua < ub : a.v < b.v; return r;
        case N_LE: r.v = u ? ua <= ub : a.v <= b.v; return r;
        case N_GT: r.v = u ? ua > ub : a.v > b.v; return r;
        case N_GE: r.v = u ? ua >= ub : a.v >= b.v; return r;
        case N_LOGAND: r.v = a.v && b.v; return r;
        case N_LOGOR: r.v = a.v || b.v; return r;
        default: break;
      }
    }
    return bad();
  }
  long long elem_size(TypeP pt) {
    TypeP b = unqual(pt)->base;
    if (!b || unqual(b)->k == TY_VOID || unqual(b)->k == TY_FUNC) return 1;
    return b->size;
  }
  CVal addr_eval(Node* e) {
    CVal r;
    switch (e->k) {
      case N_VAR:
        if (e->obj->is_local && !e->obj->is_static) { r.ok = false; return r; }
        r.obj = e->obj;
        return r;
      case N_STR: r.label = e->name; return r;
      case N_DEREF: return ceval(e->a);
      case N_MEMBER: {
        CVal b = addr_eval(e->a);
        b.v += e->mem->offset;
        return b;
      }
      case N_COMPOUND_LIT: r.ok = false; return r;
      default: r.ok = false; return r;
    }
  }

  // ---- Expression grammar
  Node* expr() {
    Node* e = assign_expr();
    while (is(",")) {
      Token at = tok();
      ++p;
      Node* n = nn(N_COMMA, &at);
      n->a = e;
      n->b = decay(assign_expr());
      n->ty = n->b->ty;
      e = n;
    }
    return e;
  }

  Node* assign_to(Node* l, Node* r, const Token& at) {
    if (!is_lvalue_kind(l->k)) fail("assignment to non-lvalue");
    Node* n = nn(N_ASSIGN, &at);
    n->a = l;
    r = decay(r);
    if (!is_record(l->ty)) r = cast(r, unqual(l->ty));
    n->b = r;
    n->ty = unqual(l->ty);
    return n;
  }

  Node* assign_expr() {
    Node* l = cond_expr();
    static const std::pair<const char*, NK> ops[] = {{"+=", N_ADD}, {"-=", N_SUB}, {"*=", N_MUL}, {"/=", N_DIV},
                                                     {"%=", N_MOD}, {"<<=", N_SHL}, {">>=", N_SHR}, {"&=", N_AND},
                                                     {"|=", N_OR}, {"^=", N_XOR}};
    if (is("=")) {
      Token at = tok();
      ++p;
      return assign_to(l, assign_expr(), at);
    }
    for (auto& o : ops) {
      if (is(o.first)) {
        Token at = tok();
        ++p;
        Node* r = assign_expr();
        if (!is_lvalue_kind(l->k)) fail("assignment to non-lvalue");
        // determine the type of the operation as for l op r
        Node* tmp = binary(o.second, l, r, at);
        Node* n = nn(N_OPASSIGN, &at);
        n->val = o.second;
        n->a = l;
        n->b = tmp->b;      // converted right operand
        n->c = tmp;          // operation (a op b) with the operation type; code generation uses n->c->ty
        n->ty = unqual(l->ty);
        return n;
      }
    }
    return l;
  }

  Node* cond_expr() {
    Node* c = binop_expr(0);
    if (!is("?")) return c;
    Token at = tok();
    ++p;
    Node* n = nn(N_COND, &at);
    n->a = cond_of(c);
    Node* t = is(":") ? n->a : decay(expr());   // GNU a ?: b
    need(":");
    Node* f = decay(cond_expr());
    TypeP tt = unqual(t->ty), ft = unqual(f->ty);
    if (is_float(tt) && tt == ft) n->ty = tt;  // E159: same floating point type: ?: only selects a bit pattern
    else if (is_arith(tt) && is_arith(ft)) { arith_conv(t, f); n->ty = t->ty; }
    else if (tt->k == TY_VOID || ft->k == TY_VOID) n->ty = &g_void;
    else if (is_ptr(tt) && is_ptr(ft)) {
      n->ty = tt;
      if (unqual(tt->base)->k == TY_VOID) n->ty = ft;
    }
    else if (is_ptr(tt)) { f = cast(f, tt); n->ty = tt; }
    else if (is_ptr(ft)) { t = cast(t, ft); n->ty = ft; }
    else n->ty = tt;
    n->b = t;
    n->c = f;
    return n;
  }

  int prec(const std::string& o, NK& k) {
    static const std::map<std::string, std::pair<int, NK>> m = {
        {"||", {1, N_LOGOR}}, {"&&", {2, N_LOGAND}}, {"|", {3, N_OR}}, {"^", {4, N_XOR}}, {"&", {5, N_AND}},
        {"==", {6, N_EQ}}, {"!=", {6, N_NE}}, {"<", {7, N_LT}}, {"<=", {7, N_LE}}, {">", {7, N_GT}},
        {">=", {7, N_GE}}, {"<<", {8, N_SHL}}, {">>", {8, N_SHR}}, {"+", {9, N_ADD}}, {"-", {9, N_SUB}},
        {"*", {10, N_MUL}}, {"/", {10, N_DIV}}, {"%", {10, N_MOD}}};
    if (tok().k != T_PUNCT) return -1;
    auto it = m.find(o);
    if (it == m.end()) return -1;
    k = it->second.second;
    return it->second.first;
  }

  Node* binop_expr(int minp) {
    Node* l = cast_expr();
    for (;;) {
      NK k;
      int pr = prec(tok().s, k);
      if (pr < 0 || pr <= minp - 1 || pr < minp) return l;
      Token at = tok();
      ++p;
      Node* r = binop_expr(pr + 1);
      l = binary(k, l, r, at);
    }
  }

  Node* cast_expr() {
    if (is("(") && is_typename(1)) {
      Token at = tok();
      size_t save = p;
      ++p;
      TypeP t = typename_();
      need(")");
      if (is("{")) {  // compound literal
        p = save;
        return postfix_expr();
      }
      Node* e = decay(cast_expr());
      check_conv(e->ty, t);  // E158: (int)f, (float)i bypassed cast()
      Node* n = nn(N_CAST, &at);
      n->a = e;
      n->ty = t;
      return n;
    }
    return unary_expr();
  }

  Node* unary_expr() {
    Token at = tok();
    if (eat("+")) {
      Node* e = decay(cast_expr());
      no_float(e->ty, "unary + or -");  // E158: -d on a double produced neg.l
      return cast(e, promote(e->ty));
    }
    if (eat("-")) {
      Node* e = decay(cast_expr());
      no_float(e->ty, "unary + or -");
      e = cast(e, promote(e->ty));
      Node* n = nn(N_NEG, &at); n->a = e; n->ty = e->ty;
      return n;
    }
    if (eat("!")) { Node* n = nn(N_NOT, &at); n->a = cond_of(cast_expr()); n->ty = &g_int; return n; }
    if (eat("~")) {
      Node* e = decay(cast_expr());
      no_float(e->ty, "~");
      e = cast(e, promote(e->ty));
      Node* n = nn(N_BITNOT, &at); n->a = e; n->ty = e->ty;
      return n;
    }
    if (eat("&")) {
      Node* e = cast_expr();
      if (e->k == N_VAR) e->obj->addr_taken = true;
      Node* n = nn(N_ADDR, &at);
      n->a = e;
      n->ty = ptr_to(e->ty);
      return n;
    }
    if (eat("&&")) {  // GNU: address of a label
      Node* n = nn(N_LABEL_ADDR, &at);
      n->name = ident();
      n->ty = ptr_to(&g_void);
      return n;
    }
    if (eat("*")) {
      Node* e = decay(cast_expr());
      if (!is_ptr(e->ty)) fail("* applied to non-pointer");
      Node* n = nn(N_DEREF, &at);
      n->a = e;
      n->ty = unqual(e->ty)->base;
      if (unqual(n->ty)->k == TY_FUNC) return e;
      return n;
    }
    if (eat("++") || eat("--")) {
      bool inc = at.s == "++";
      Node* e = unary_expr();
      no_float(e->ty, "++ or --");
      Node* n = nn(inc ? N_PREINC : N_PREDEC, &at);
      n->a = e;
      n->ty = unqual(e->ty);
      return n;
    }
    if (is("sizeof") || is("_Alignof") || is("__alignof__") || is("__alignof")) {
      bool al = !is("sizeof");
      ++p;
      TypeP t;
      if (is("(") && is_typename(1)) {
        ++p;
        t = typename_();
        need(")");
        if (is("{")) { /* sizeof (T){...} */ fail("sizeof applied to compound literal"); }
      } else {
        ++unevaluated_;
        t = unary_expr()->ty;
        --unevaluated_;
      }
      long long v = al ? t->align : t->size;
      if (!al && unqual(t)->k == TY_VOID) v = 1;
      return num(v, &g_ulong, &at);
    }
    if (is("__extension__")) { ++p; return cast_expr(); }
    return postfix_expr();
  }

  Member* find_member(TypeP t, const std::string& name, int& extra_off) {
    for (auto& m : unqual(t)->members) {
      if (m.name == name) return &m;
      if (m.name.empty() && is_record(m.ty)) {
        int sub = 0;
        Member* r = find_member(m.ty, name, sub);
        if (r) { extra_off += m.offset + sub; return r; }
      }
    }
    return nullptr;
  }

  Node* member_access(Node* base, const std::string& name, const Token& at) {
    TypeP st = unqual(base->ty);
    if (!is_record(st)) fail("member access on non-struct");
    int extra = 0;
    Member* m = find_member(st, name, extra);
    if (!m) fail("no member named '" + name + "' in '" + type_str(st) + "'");
    if (extra) {
      // anonymous sub-struct: access through a pointer with an offset
      Node* addr = nn(N_ADDR, &at);
      addr->a = base;
      addr->ty = ptr_to(&g_char);
      Node* off = binary(N_ADD, addr, num(extra, &g_long, &at), at);
      Node* pc = cast(off, ptr_to(base->ty));
      pc = nn(N_CAST, &at);
      pc->a = off;
      pc->ty = ptr_to(&g_char);
      // separate struct for the member: simple way through a pointer to the member type with an offset
      Node* moff = binary(N_ADD, pc, num(m->offset, &g_long, &at), at);
      Node* mp = nn(N_CAST, &at);
      mp->a = moff;
      mp->ty = ptr_to(m->ty);
      Node* d = nn(N_DEREF, &at);
      d->a = mp;
      d->ty = m->ty;
      return d;
    }
    Node* n = nn(N_MEMBER, &at);
    n->a = base;
    n->mem = m;
    TypeP mt = m->ty;
    if (base->ty->is_const || base->ty->is_volatile) mt = qualified(mt, base->ty->is_const, base->ty->is_volatile);
    n->ty = mt;
    return n;
  }

  Node* postfix_expr() {
    Node* e;
    if (is("(") && is_typename(1)) {
      Token at = tok();
      ++p;
      TypeP t = typename_();
      need(")");
      e = compound_literal(t, at);
    } else {
      e = primary_expr();
    }
    for (;;) {
      Token at = tok();
      if (eat("[")) {
        Node* i = expr();
        need("]");
        Node* add = binary(N_ADD, e, i, at);
        Node* d = nn(N_DEREF, &at);
        d->a = add;
        d->ty = unqual(add->ty)->base;
        e = d;
        continue;
      }
      if (eat("(")) { e = call(e, at); continue; }
      if (eat(".")) { e = member_access(e, ident(), at); continue; }
      if (eat("->")) {
        Node* b = decay(e);
        if (!is_ptr(b->ty)) fail("-> applied to non-pointer");
        Node* d = nn(N_DEREF, &at);
        d->a = b;
        d->ty = unqual(b->ty)->base;
        e = member_access(d, ident(), at);
        continue;
      }
      if (eat("++") || eat("--")) {
        no_float(e->ty, "++ or --");
        Node* n = nn(at.s == "++" ? N_POSTINC : N_POSTDEC, &at);
        n->a = e;
        n->ty = unqual(e->ty);
        e = n;
        continue;
      }
      return e;
    }
  }

  Node* compound_literal(TypeP t, const Token& at) {
    Obj* o = new_obj(".cl" + std::to_string(str_counter++), t);
    if (!fn) {
      o->is_static = true;
      o->asm_name = o->name.substr(1);
      static_init(o);
      U.globals.push_back(o);
    } else {
      o->is_local = true;
      local_init(o);
      fn->locals.push_back(o);
      if (unqual(o->ty)->k == TY_ARRAY && o->ty->len < 0) fail("compound literal without length");
    }
    Node* n = nn(N_COMPOUND_LIT, &at);
    n->obj = o;
    n->ty = o->ty;
    return n;
  }

  Node* call(Node* f, const Token& at) {
    // function or pointer to function
    Node* fe = decay(f);
    TypeP ft = unqual(fe->ty);
    if (ft->k == TY_PTR && unqual(ft->base)->k == TY_FUNC) ft = unqual(ft->base);
    else fail("called object is not a function");
    Node* n = nn(N_CALL, &at);
    n->a = fe;
    n->ty = unqual(ft->base);
    size_t i = 0;
    while (!eat(")")) {
      Node* a = decay(assign_expr());
      if (i < ft->params.size() && !ft->oldstyle) a = cast(a, unqual(ft->params[i].ty));
      else if (is_arith(a->ty)) a = cast(a, promote(a->ty));
      n->list.push_back(a);
      ++i;
      if (!eat(",")) { need(")"); break; }
    }
    return n;
  }

  std::string unescape(const std::string& s, size_t b, size_t e) {
    std::string r;
    for (size_t i = b; i < e; ++i) {
      char c = s[i];
      if (c != '\\') { r += c; continue; }
      char d = s[++i];
      switch (d) {
        case 'n': r += '\n'; break;
        case 't': r += '\t'; break;
        case 'r': r += '\r'; break;
        case 'a': r += '\a'; break;
        case 'b': r += '\b'; break;
        case 'f': r += '\f'; break;
        case 'v': r += '\v'; break;
        case 'e': r += 27; break;
        case 'x': {
          int v = 0;
          while (i + 1 < e && isxdigit((unsigned char)s[i + 1])) { ++i; v = v * 16 + (isdigit((unsigned char)s[i]) ? s[i] - '0' : (tolower(s[i]) - 'a' + 10)); }
          r += (char)v;
          break;
        }
        default:
          if (d >= '0' && d <= '7') {
            int v = d - '0';
            for (int k = 0; k < 2 && i + 1 < e && s[i + 1] >= '0' && s[i + 1] <= '7'; ++k) v = v * 8 + (s[++i] - '0');
            r += (char)v;
          } else {
            r += d;
          }
      }
    }
    return r;
  }

  Node* number(const Token& t) {
    std::string s = t.s;
    bool u = false;
    int l = 0;
    while (!s.empty() && strchr("uUlL", s.back())) {
      if (s.back() == 'u' || s.back() == 'U') u = true; else ++l;
      s.pop_back();
    }
    if (s.find('.') != std::string::npos || ((s.find('e') != std::string::npos || s.find('E') != std::string::npos) && !(s.size() > 1 && (s[1] == 'x' || s[1] == 'X'))))
      fail("floating point is not supported: " + t.s);
    int base = 10;
    size_t k = 0;
    if (s.size() > 1 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { base = 16; k = 2; }
    else if (s.size() > 1 && s[0] == '0' && (s[1] == 'b' || s[1] == 'B')) { base = 2; k = 2; }
    else if (s.size() > 1 && s[0] == '0') { base = 8; k = 1; }
    unsigned long long v = std::stoull(s.substr(k).empty() ? "0" : s.substr(k), nullptr, base);
    TypeP ty;
    // C11 6.4.4.1: first fitting type
    if (base == 10) {
      if (!u && l == 0) ty = v <= 0x7FFFFFFF ? &g_int : v <= 0x7FFFFFFFFFFFFFFFull ? &g_llong : &g_ullong;
      else if (!u && l == 1) ty = v <= 0x7FFFFFFF ? &g_long : &g_llong;
      else if (u && l <= 1) ty = v <= 0xFFFFFFFF ? (l ? &g_ulong : &g_uint) : &g_ullong;
      else ty = u ? &g_ullong : &g_llong;
    } else {
      if (l == 0 && !u) ty = v <= 0x7FFFFFFF ? &g_int : v <= 0xFFFFFFFF ? &g_uint : v <= 0x7FFFFFFFFFFFFFFFull ? &g_llong : &g_ullong;
      else if (l == 1 && !u) ty = v <= 0x7FFFFFFF ? &g_long : v <= 0xFFFFFFFF ? &g_ulong : &g_llong;
      else if (u && l <= 1) ty = v <= 0xFFFFFFFF ? (l ? &g_ulong : &g_uint) : &g_ullong;
      else ty = u ? &g_ullong : (v <= 0x7FFFFFFFFFFFFFFFull ? &g_llong : &g_ullong);
    }
    return num((long long)v, ty, &t);
  }

  Node* string_lit() {
    Token at = tok();
    std::string v;
    while (tok().k == T_STRING) {
      const std::string& s = tok().s;
      size_t q = s.find('"');
      if (q != 0) fail("wide character literal not supported");
      v += unescape(s, q + 1, s.size() - 1);
      ++p;
    }
    Node* n = nn(N_STR, &at);
    n->name = ".LC" + std::to_string(U.strings.size());
    U.strings.push_back({n->name, v});
    n->val = (long long)v.size() + 1;
    n->ty = array_of(&g_char, n->val);
    n->list.clear();
    return n;
  }

  Node* builtin(const std::string& n, const Token& at) {
    if (n == "__builtin_offsetof") {
      need("(");
      TypeP t = typename_();
      need(",");
      long long off = 0;
      TypeP cur = t;
      for (;;) {
        std::string m = ident();
        int extra = 0;
        Member* mm = find_member(cur, m, extra);
        if (!mm) fail("offsetof: no member named '" + m + "'");
        off += mm->offset + extra;
        cur = mm->ty;
        while (eat("[")) {
          long long i = const_eval(expr()).v;
          need("]");
          cur = unqual(cur)->base;
          off += i * cur->size;
        }
        if (!eat(".")) break;
      }
      need(")");
      return num(off, &g_ulong, &at);
    }
    if (n == "__builtin_va_start" || n == "__builtin_va_end" || n == "__builtin_va_copy") {
      need("(");
      Node* x = nn(n == "__builtin_va_start" ? N_VA_START : n == "__builtin_va_end" ? N_VA_END : N_VA_COPY, &at);
      x->a = assign_expr();
      if (eat(",")) x->b = assign_expr();
      need(")");
      x->ty = &g_void;
      return x;
    }
    if (n == "__builtin_va_arg") {
      need("(");
      Node* x = nn(N_VA_ARG, &at);
      x->a = assign_expr();
      need(",");
      x->ty = typename_();
      need(")");
      return x;
    }
    if (n == "__builtin_return_address") {
      need("(");
      Node* x = nn(N_RETADDR, &at);
      x->val = const_eval(assign_expr()).v;
      need(")");
      x->ty = ptr_to(&g_void);
      return x;
    }
    if (n == "__builtin_expect") {
      need("(");
      Node* x = assign_expr();
      need(",");
      assign_expr();
      need(")");
      return x;
    }
    if (n == "__builtin_constant_p") {
      need("(");
      Node* x = assign_expr();
      need(")");
      return num(ceval(x).ok && !ceval(x).obj && ceval(x).label.empty() ? 1 : 0, &g_int, &at);
    }
    if (n == "__builtin_unreachable" || n == "__builtin_trap") {
      need("(");
      need(")");
      Node* x = nn(N_NOP, &at);
      x->ty = &g_void;
      return x;
    }
    return nullptr;
  }

  Node* primary_expr() {
    Token at = tok();
    if (is("(") && is("{", 1)) {  // GNU statement expression
      p += 2;
      Node* n = nn(N_STMTEXPR, &at);
      scopes.emplace_back();
      Node* last = nullptr;
      while (!eat("}")) {
        Node* s = block_item();
        if (s) n->list.push_back(s), last = s;
      }
      scopes.pop_back();
      need(")");
      n->ty = &g_void;
      if (last && last->k == N_EXPR && last->a) n->ty = decay(last->a)->ty;
      return n;
    }
    if (eat("(")) {
      Node* e = expr();
      need(")");
      return e;
    }
    if (at.k == T_NUMBER) { ++p; return number(at); }
    if (at.k == T_CHAR) {
      ++p;
      std::string s = at.s;
      size_t q = s.find('\'');
      std::string v = unescape(s, q + 1, s.size() - 1);
      long long x = 0;
      if (v.size() == 1) x = (signed char)v[0];  // char with sign
      else for (char c : v) x = (x << 8) | (uint8_t)c;
      return num(v.size() == 1 ? x : (int32_t)x, &g_int, &at);
    }
    if (at.k == T_STRING) return string_lit();
    if (at.k == T_IDENT) {
      if (at.s.rfind("__builtin_", 0) == 0) {
        ++p;
        Node* b = builtin(at.s, at);
        if (b) return b;
        --p;
      }
      if (at.s == "__func__" || at.s == "__FUNCTION__") {
        ++p;
        Node* n = nn(N_STR, &at);
        std::string v = fn ? fn->name : "";
        n->name = ".LC" + std::to_string(U.strings.size());
        U.strings.push_back({n->name, v});
        n->val = (long long)v.size() + 1;
        n->ty = array_of(&g_char, n->val);
        return n;
      }
      ++p;
      ScopeEnt* e = find_var(at.s);
      if (e && e->is_enum) return num(e->enum_val, &g_int, &at);
      if (e && e->obj) {
        Node* n = nn(N_VAR, &at);
        n->obj = e->obj;
        n->ty = e->obj->ty;
        return n;
      }
      if (is("(")) {  // implicit declaration int f()
        warn("implicit declaration of function '" + at.s + "'");
        Type ft;
        ft.k = TY_FUNC;
        ft.base = &g_int;
        ft.oldstyle = true;
        ft.size = 1;
        Obj* o = new_obj(at.s, new_type(ft));
        o->is_func = true;
        o->is_extern = true;
        scopes.front().vars[at.s].obj = o;
        U.globals.push_back(o);
        Node* n = nn(N_VAR, &at);
        n->obj = o;
        n->ty = o->ty;
        return n;
      }
      --p;
      fail("undeclared identifier '" + at.s + "'");
    }
    fail("expected expression, found '" + at.s + "'");
  }

  // ---- Initializers
  // read the initializer tree: list or expression
  struct Init {
    Node* expr = nullptr;
    std::vector<std::pair<std::vector<std::pair<int, std::string>>, Init*>> items;  // designator, sub-initializer
    bool is_list = false;
  };
  std::vector<std::unique_ptr<Init>> inits_;
  Init* read_init() {
    inits_.push_back(std::make_unique<Init>());
    Init* in = inits_.back().get();
    if (eat("{")) {
      in->is_list = true;
      while (!eat("}")) {
        std::vector<std::pair<int, std::string>> des;  // (index, "") or (-1, name)
        for (;;) {
          if (eat("[")) {
            long long a = const_eval(cond_expr()).v;
            long long b = a;
            if (eat("...")) b = const_eval(cond_expr()).v;
            need("]");
            for (long long i = a; i <= b; ++i) {}  // range: lower bound
            des.push_back({(int)a, b != a ? std::to_string(b) : std::string()});
            des.back().second = b != a ? "#" + std::to_string(b) : "";
            continue;
          }
          if (is(".") && tok(1).k == T_IDENT) { ++p; des.push_back({-1, ident()}); continue; }
          if (tok().k == T_IDENT && is(":", 1)) { des.push_back({-1, ident()}); ++p; continue; }  // GNU name:
          break;
        }
        if (!des.empty() && !(des.back().first == -1 && false)) eat("=");
        in->items.push_back({des, read_init()});
        if (!eat(",")) { need("}"); break; }
      }
      return in;
    }
    in->expr = assign_expr();
    return in;
  }

  // target of an assignment: list of flat entries (offset, type, expression, bit-field)
  struct Flat { long long off; TypeP ty; Node* e; Member* bf; };

  // map an initializer onto type t from offset off; it/end run over the entries of a list
  using Items = std::vector<std::pair<std::vector<std::pair<int, std::string>>, Init*>>;
  void flatten(TypeP t, long long off, Init* in, std::vector<Flat>& out, TypeP* fixlen = nullptr) {
    t = unqual(t);
    if (!in->is_list) {
      Node* e = in->expr;
      // char array from a string literal
      if (t->k == TY_ARRAY && is_char(t->base) && e->k == N_STR) {
        str_into(t, off, e, out, fixlen);
        return;
      }
      if (is_record(t) && is_record(e->ty) && unqual(e->ty) == t) { out.push_back({off, t, e, nullptr}); return; }
      if (t->k == TY_ARRAY || is_record(t)) {
        // braces omitted: read from a single list
        Items one{{{}, in}};
        size_t i = 0;
        fill(t, off, one, i, out, fixlen);
        return;
      }
      out.push_back({off, t, cast(decay(e), t), nullptr});
      return;
    }
    if (t->k != TY_ARRAY && !is_record(t)) {
      // scalar variable with { x }
      if (in->items.empty()) { out.push_back({off, t, num(0, t), nullptr}); return; }
      flatten(t, off, in->items[0].second, out);
      return;
    }
    size_t i = 0;
    fill(t, off, in->items, i, out, fixlen, true);
  }
  bool is_char(TypeP t) { TK k = unqual(t)->k; return k == TY_CHAR || k == TY_SCHAR || k == TY_UCHAR; }
  void str_into(TypeP t, long long off, Node* e, std::vector<Flat>& out, TypeP* fixlen) {
    const std::string& s = U.strings[std::stoi(e->name.substr(3))].second;
    long long n = t->len < 0 ? (long long)s.size() + 1 : t->len;
    if (t->len < 0 && fixlen) *fixlen = array_of(t->base, n);
    for (long long i = 0; i < n; ++i) {
      int c = i < (long long)s.size() ? (uint8_t)s[i] : 0;
      out.push_back({off + i, t->base, num(c, t->base), nullptr});
    }
  }
  // fill entries from items[i] into aggregate t (braced: the whole list belongs to t)
  void fill(TypeP t, long long off, Items& items, size_t& i, std::vector<Flat>& out, TypeP* fixlen,
            bool braced = false) {
    t = unqual(t);
    if (t->k == TY_ARRAY) {
      TypeP et = t->base;
      long long idx = 0, maxi = 0;
      while (i < items.size()) {
        auto& [des, sub] = items[i];
        if (!des.empty()) {
          if (!braced) return;
          if (des[0].first < 0) fail("field designator in array initializer");
          idx = des[0].first;
        }
        if (t->len >= 0 && idx >= t->len) { if (braced) fail("too many initializers"); return; }
        long long last = idx;
        if (!des.empty() && !des[0].second.empty() && des[0].second[0] == '#') last = std::stoll(des[0].second.substr(1));
        if (des.size() > 1) {
          // nested designator: [i].x = ...
          for (long long k = idx; k <= last; ++k) designated(et, off + k * et->size, des, 1, sub, out);
          ++i;
        } else if (!des.empty() || sub->is_list || (!is_record(et) && unqual(et)->k != TY_ARRAY) ||
                   (unqual(et)->k == TY_ARRAY && is_char(unqual(et)->base) && sub->expr && sub->expr->k == N_STR) ||
                   (is_record(et) && sub->expr && is_record(sub->expr->ty))) {
          for (long long k = idx; k <= last; ++k) flatten(et, off + k * et->size, sub, out);
          ++i;
        } else {
          fill(et, off + idx * et->size, items, i, out, nullptr);
        }
        idx = last + 1;
        maxi = std::max(maxi, idx);
        if (!braced && t->len >= 0 && idx >= t->len) return;
      }
      if (t->len < 0 && fixlen) *fixlen = array_of(et, maxi);
      return;
    }
    // struct/union
    auto& mem = t->members;
    size_t mi = 0;
    bool first = true;
    while (i < items.size()) {
      auto& [des, sub] = items[i];
      if (!des.empty()) {
        if (!braced) return;
        if (des[0].first >= 0) fail("array designator in struct initializer");
        mi = 0;
        while (mi < mem.size() && mem[mi].name != des[0].second) ++mi;
        if (mi == mem.size()) {
          // inside an anonymous sub-struct?
          bool found = false;
          for (size_t k = 0; k < mem.size(); ++k)
            if (mem[k].name.empty() && is_record(mem[k].ty)) {
              int ex = 0;
              if (find_member(mem[k].ty, des[0].second, ex)) {
                Items one{{des, sub}};
                size_t j = 0;
                fill(mem[k].ty, off + mem[k].offset, one, j, out, nullptr, true);
                found = true;
                mi = k;
                break;
              }
            }
          if (!found) fail("no member named '" + des[0].second + "'");
          ++i;
          ++mi;
          if (t->k == TY_UNION) return;
          continue;
        }
        if (des.size() > 1) {
          designated(mem[mi].ty, off + mem[mi].offset, des, 1, sub, out);
          ++i;
          ++mi;
          if (t->k == TY_UNION && !braced) return;
          continue;
        }
      }
      if (mi >= mem.size()) { if (braced) fail("too many initializers for '" + type_str(t) + "'"); return; }
      if (t->k == TY_UNION && !first && des.empty()) { if (braced) fail("too many initializers for union"); return; }
      Member& m = mem[mi];
      if (m.bit_width >= 0 && m.name.empty()) { ++mi; continue; }
      TypeP mt = m.ty;
      if (m.bit_width >= 0) {
        out.push_back({off + m.offset, mt, cast(decay(sub->is_list ? sub->items[0].second->expr : sub->expr), unqual(mt)), &m});
        ++i;
      } else if (sub->is_list || (!is_record(mt) && unqual(mt)->k != TY_ARRAY) ||
                 (unqual(mt)->k == TY_ARRAY && is_char(unqual(mt)->base) && sub->expr && sub->expr->k == N_STR) ||
                 (is_record(mt) && sub->expr && is_record(sub->expr->ty))) {
        flatten(mt, off + m.offset, sub, out);
        ++i;
      } else {
        fill(mt, off + m.offset, items, i, out, nullptr);
      }
      ++mi;
      first = false;
      if (t->k == TY_UNION) { if (!braced) return; }
      if (!braced && mi >= mem.size()) return;
    }
  }
  void designated(TypeP t, long long off, std::vector<std::pair<int, std::string>>& des, size_t k, Init* sub,
                  std::vector<Flat>& out) {
    t = unqual(t);
    if (k == des.size()) { flatten(t, off, sub, out); return; }
    if (des[k].first >= 0) {
      TypeP et = t->base;
      designated(et, off + des[k].first * et->size, des, k + 1, sub, out);
    } else {
      int ex = 0;
      Member* m = find_member(t, des[k].second, ex);
      if (!m) fail("no member named '" + des[k].second + "'");
      designated(m->ty, off + ex + m->offset, des, k + 1, sub, out);
    }
  }

  void put(std::vector<uint8_t>& d, long long off, int size, unsigned long long v) {
    for (int i = 0; i < size; ++i) d[off + i] = (uint8_t)(v >> (8 * (size - 1 - i)));
  }

  // static initializer -> bytes and references
  void static_init(Obj* o) {
    Init* in = read_init();
    std::vector<Flat> fl;
    TypeP fix = nullptr;
    flatten(o->ty, 0, in, fl, &fix);
    if (fix) o->ty = fix;
    if (o->ty->size == 0 && unqual(o->ty)->k == TY_ARRAY) {}
    o->data.assign(o->ty->size, 0);
    o->has_init = true;
    for (auto& f : fl) {
      if (is_record(f.ty)) {
        // struct copied from another object (copying a constant struct) is not supported
        fail("struct value as static initializer");
      }
      CVal v = const_eval(f.e);
      int sz = unqual(f.ty)->size;
      if (f.bf) {
        int us = f.bf->unit_size;
        unsigned long long cur = 0;
        for (int i = 0; i < us; ++i) cur = cur << 8 | o->data[f.off + i];
        int shift = us * 8 - f.bf->bit_offset - f.bf->bit_width;
        unsigned long long mask = ((1ull << f.bf->bit_width) - 1) << shift;
        cur = (cur & ~mask) | (((unsigned long long)v.v << shift) & mask);
        put(o->data, f.off, us, cur);
        continue;
      }
      if (f.off + sz > (long long)o->data.size()) fail("initializer outside the object");
      if (v.obj || !v.label.empty()) {
        if (sz != 4) fail("address in field smaller than a pointer");
        o->relocs.push_back({(int)f.off, v.obj, v.label, v.v});
        put(o->data, f.off, 4, 0);
      } else {
        put(o->data, f.off, sz, (unsigned long long)v.v);
      }
    }
  }

  // local initializer -> assignments (code generation zeroes aggregates first)
  void local_init(Obj* o) {
    Init* in = read_init();
    std::vector<Flat> fl;
    TypeP fix = nullptr;
    flatten(o->ty, 0, in, fl, &fix);
    if (fix) o->ty = fix;
    Node* blk = nn(N_BLOCK);
    blk->val = (unqual(o->ty)->k == TY_ARRAY || is_record(o->ty)) ? 1 : 0;  // 1 = zero first
    for (auto& f : fl) {
      // target: *(T*)((char*)&o + off)
      Node* v = nn(N_VAR);
      v->obj = o;
      v->ty = o->ty;
      Node* lv;
      if (f.off == 0 && unqual(f.ty) == unqual(o->ty)) lv = v;
      else {
        Node* a = nn(N_ADDR);
        a->a = v;
        a->ty = ptr_to(&g_char);
        Node* add = nn(N_ADD);
        add->a = a;
        add->b = num(f.off, &g_long);
        add->ty = a->ty;
        Node* c = nn(N_CAST);
        c->a = add;
        c->ty = ptr_to(f.ty);
        lv = nn(N_DEREF);
        lv->a = c;
        lv->ty = f.ty;
        if (f.bf) {
          // bit-field: access through the member node of the enclosing struct is not available here
          Node* m = nn(N_MEMBER);
          m->mem = f.bf;
          // base: struct at (off - bf->offset)
          Node* add2 = nn(N_ADD);
          add2->a = a;
          add2->b = num(f.off - f.bf->offset, &g_long);
          add2->ty = a->ty;
          Node* c2 = nn(N_CAST);
          c2->a = add2;
          c2->ty = ptr_to(&g_char);
          Node* d2 = nn(N_DEREF);
          d2->a = c2;
          d2->ty = &g_char;
          m->a = d2;
          m->ty = f.ty;
          lv = m;
        }
      }
      Node* as = nn(N_ASSIGN);
      as->a = lv;
      as->b = f.e;
      as->ty = f.ty;
      Node* st = nn(N_EXPR);
      st->a = as;
      blk->list.push_back(st);
    }
    o->init = blk;
  }

  // ---- Statements
  Node* stmt() {
    Token at = tok();
    if (is("{")) return compound();
    if (eat(";")) { Node* n = nn(N_NOP, &at); return n; }
    if (eat("if")) {
      Node* n = nn(N_IF, &at);
      need("(");
      n->a = cond_of(expr());
      need(")");
      n->b = stmt();
      if (eat("else")) n->c = stmt();
      return n;
    }
    if (eat("while")) {
      Node* n = nn(N_WHILE, &at);
      need("(");
      n->a = cond_of(expr());
      need(")");
      n->b = stmt();
      return n;
    }
    if (eat("do")) {
      Node* n = nn(N_DO, &at);
      n->b = stmt();
      need("while");
      need("(");
      n->a = cond_of(expr());
      need(")");
      need(";");
      return n;
    }
    if (eat("for")) {
      Node* n = nn(N_FOR, &at);
      need("(");
      scopes.emplace_back();
      if (is_typename()) n->d = declaration_stmt();
      else if (!eat(";")) { Node* e = nn(N_EXPR); e->a = expr(); n->d = e; need(";"); }
      if (!is(";")) n->a = cond_of(expr());
      need(";");
      if (!is(")")) n->c = expr();
      need(")");
      n->b = stmt();
      scopes.pop_back();
      return n;
    }
    if (eat("switch")) {
      Node* n = nn(N_SWITCH, &at);
      need("(");
      Node* c = decay(expr());
      n->a = cast(c, promote(c->ty));
      need(")");
      switches.push_back(n);
      n->b = stmt();
      switches.pop_back();
      return n;
    }
    if (eat("case")) {
      if (switches.empty()) fail("case label not within a switch statement");
      Node* n = nn(N_CASE, &at);
      Node* sw = switches.back();
      n->val = wrap(const_eval(cond_expr()).v, sw->a->ty);
      n->val2 = n->val;
      if (eat("...")) n->val2 = wrap(const_eval(cond_expr()).v, sw->a->ty);
      need(":");
      sw->cases.push_back(n);
      n->b = is("}") ? nn(N_NOP) : stmt();
      return n;
    }
    if (eat("default")) {
      if (switches.empty()) fail("default label not within a switch statement");
      need(":");
      Node* n = nn(N_DEFAULT, &at);
      switches.back()->default_case = n;
      n->b = is("}") ? nn(N_NOP) : stmt();
      return n;
    }
    if (eat("return")) {
      Node* n = nn(N_RETURN, &at);
      if (!eat(";")) {
        Node* e = decay(expr());
        TypeP rt = unqual(unqual(fn->ty)->base);
        if (rt->k != TY_VOID && !is_record(rt)) e = cast(e, rt);
        n->a = e;
        need(";");
      }
      return n;
    }
    if (eat("break")) { need(";"); return nn(N_BREAK, &at); }
    if (eat("continue")) { need(";"); return nn(N_CONTINUE, &at); }
    if (eat("goto")) {
      if (eat("*")) { Node* n = nn(N_COMPUTED_GOTO, &at); n->a = decay(expr()); need(";"); return n; }
      Node* n = nn(N_GOTO, &at);
      n->name = ident();
      need(";");
      return n;
    }
    if (tok().k == T_IDENT && is(":", 1) && !is_typename()) {
      Node* n = nn(N_LABEL, &at);
      n->name = ident();
      ++p;
      Attr a;
      attributes(a);
      n->b = is("}") ? nn(N_NOP) : stmt();
      return n;
    }
    if (is("__asm__") || is("asm") || is("__asm")) return asm_stmt();
    Node* n = nn(N_EXPR, &at);
    n->a = expr();
    need(";");
    return n;
  }

  Node* asm_stmt() {
    Token at = tok();
    ++p;
    Node* n = nn(N_ASM, &at);
    while (is("volatile") || is("__volatile__") || is("__volatile") || is("goto") || is("inline")) {
      if (!is("goto") && !is("inline")) n->asm_volatile = true;
      ++p;
    }
    need("(");
    auto strs = [&]() {
      std::string s;
      while (tok().k == T_STRING) { s += unescape(tok().s, 1, tok().s.size() - 1); ++p; }
      return s;
    };
    n->asm_text = strs();
    auto operands = [&](std::vector<AsmOperand>& v) {
      while (tok().k == T_STRING || is("[")) {
        if (eat("[")) { ident(); need("]"); }
        std::string c = strs();
        need("(");
        Node* e = expr();
        need(")");
        v.push_back({c, e});
        if (!eat(",")) break;
      }
    };
    if (eat(":")) {
      operands(n->asm_out);
      if (eat(":")) {
        operands(n->asm_in);
        if (eat(":")) {
          while (tok().k == T_STRING) { n->asm_clobber.push_back(strs()); if (!eat(",")) break; }
        }
      }
    }
    need(")");
    need(";");
    if (n->asm_out.empty()) n->asm_volatile = true;
    return n;
  }

  void static_assert_() {
    ++p;
    need("(");
    CVal v = const_eval(cond_expr());
    if (eat(",")) while (tok().k == T_STRING) ++p;
    need(")");
    need(";");
    if (!v.v) fail("_Static_assert failed");
  }

  Node* compound() {
    Token at = tok();
    need("{");
    Node* n = nn(N_BLOCK, &at);
    scopes.emplace_back();
    while (!eat("}")) {
      Node* s = block_item();
      if (s) n->list.push_back(s);
    }
    scopes.pop_back();
    return n;
  }

  Node* block_item() {
    if (is("_Static_assert")) { static_assert_(); return nullptr; }
    if (is_typename() && !is(":", 1)) {
      // expression starts with a type name? (e.g. a call through a typedef name is not possible) -> declaration
      return declaration_stmt();
    }
    return stmt();
  }

  // local declaration -> N_DECL list
  Node* declaration_stmt() {
    Token at = tok();
    DeclSpec ds = declspec();
    Node* blk = nn(N_BLOCK, &at);
    blk->val = 2;  // declaration block (no scope of its own)
    if (eat(";")) return blk;
    bool first = true;
    while (first || eat(",")) {
      first = false;
      std::string name;
      TypeP t = declarator(ds.ty, name);
      Attr a = ds.attr;
      attributes(a);
      std::string areg = asm_name();
      attributes(a);
      if (ds.is_typedef) {
        scopes.back().vars[name].tdef = a.align ? with_align(t, a.align) : t;
        continue;
      }
      if (unqual(t)->k == TY_FUNC || ds.is_extern) {
        Obj* o = declare_global(name, t, ds, a);
        scopes.back().vars[name].obj = o;
        continue;
      }
      Obj* o = new_obj(name, t);
      o->align = a.align;
      if (ds.is_static) {
        o->is_static = true;
        o->is_local = true;
        int k = static_counter[name]++;
        o->asm_name = name + "." + std::to_string(k);
        o->is_def = true;
        scopes.back().vars[name].obj = o;
        if (eat("=")) static_init(o);
        else o->data.clear();
        U.globals.push_back(o);
        continue;
      }
      o->is_local = true;
      o->asm_reg = areg;
      scopes.back().vars[name].obj = o;
      fn->locals.push_back(o);
      if (eat("=")) local_init(o);
      Node* d = nn(N_DECL, &at);
      d->obj = o;
      blk->list.push_back(d);
    }
    need(";");
    return blk;
  }

  Obj* declare_global(const std::string& name, TypeP t, const DeclSpec& ds, const Attr& a) {
    ScopeEnt& e = scopes.front().vars[name];
    Obj* o = e.obj;
    if (!o) {
      o = new_obj(name, t);
      e.obj = o;
      U.globals.push_back(o);
    } else {
      // take over the more complete type
      TypeP ot = unqual(o->ty);
      if (ot->k == TY_ARRAY && ot->len < 0 && unqual(t)->k == TY_ARRAY && t->len >= 0) o->ty = t;
      if (ot->k == TY_FUNC && ot->oldstyle && unqual(t)->k == TY_FUNC && !unqual(t)->oldstyle) o->ty = t;
    }
    if (scopes.size() > 1 && &scopes.back() != &scopes.front()) scopes.back().vars[name].obj = o;
    o->is_func = unqual(o->ty)->k == TY_FUNC;
    if (ds.is_static) o->is_static = true;
    if (ds.is_extern && !o->is_def && !o->has_init) o->is_extern = true;
    if (ds.is_inline) o->is_inline = true;
    if (a.noinline) o->noinline = true;
    if (a.always_inline) o->always_inline = true;
    if (a.used) o->used = true;
    if (a.align) o->align = std::max(o->align, a.align);
    if (!a.opt.empty()) o->opt = a.opt;
    return o;
  }

  // ---- Top level
  void external_decl() {
    if (eat(";")) return;
    if (is("_Static_assert")) { static_assert_(); return; }
    if (is("__asm__") || is("asm")) {  // top-level asm: text for the output (gas syntax)
      ++p; need("(");
      std::string s;
      while (tok().k == T_STRING) { s += unescape(tok().s, 1, tok().s.size() - 1); ++p; }
      need(")"); need(";");
      U.toplevel_asm.push_back(s);
      return;
    }
    DeclSpec ds = declspec();
    if (eat(";")) return;
    bool first = true;
    while (first || eat(",")) {
      first = false;
      std::string name;
      TypeP t = declarator(ds.ty, name);
      Attr a = ds.attr;
      attributes(a);
      std::string areg = asm_name();
      attributes(a);
      if (ds.is_typedef) {
        scopes.back().vars[name].tdef = a.align ? with_align(t, a.align) : t;
        continue;
      }
      Obj* o = declare_global(name, t, ds, a);
      if (!areg.empty() && ds.is_register) { o->asm_reg = areg; o->is_extern = false; o->is_def = false; continue; }
      if (unqual(t)->k == TY_FUNC && is("{")) {
        function_def(o, t);
        return;
      }
      if (unqual(t)->k == TY_FUNC) continue;
      if (eat("=")) {
        o->is_extern = false;
        o->is_def = true;
        static_init(o);
      } else if (!ds.is_extern) {
        o->is_extern = false;
        o->is_tentative = true;
      }
    }
    need(";");
  }

  void function_def(Obj* o, TypeP t) {
    o->ty = t;
    o->is_def = true;
    o->is_extern = false;
    o->is_func = true;
    if (!pragma_opt.empty() && o->opt.empty()) o->opt = pragma_opt;
    fn = o;
    scopes.emplace_back();
    TypeP ft = unqual(t);
    int i = 0;
    for (auto& pr : ft->params) {
      Obj* po = new_obj(pr.name, pr.ty);
      po->is_local = true;
      po->is_param = true;
      po->param_index = i++;
      o->params.push_back(po);
      if (!pr.name.empty()) scopes.back().vars[pr.name].obj = po;
    }
    o->body = compound();
    scopes.pop_back();
    fn = nullptr;
  }

 public:
  void run() {
    while (p < T.size()) external_decl();
    // tentative definitions without initializer: BSS
    for (Obj* o : U.globals)
      if (o->is_tentative && !o->has_init) {
        o->is_def = true;
        if (unqual(o->ty)->k == TY_ARRAY && o->ty->len < 0) o->ty = array_of(o->ty->base, 1);
      }
  }
};

void Parser::unit() { run(); }

}  // namespace

ParseResult parse_unit(const std::vector<Token>& toks, const std::vector<std::string>& files, Unit& u) {
  ParseResult r;
  Parser ps(toks, files, u);
  try {
    ps.unit();
    r.ok = true;
  } catch (ParseError& e) {
    r.errors.push_back(e.what());
  }
  r.warnings = ps.warns;
  return r;
}

}  // namespace jagc
