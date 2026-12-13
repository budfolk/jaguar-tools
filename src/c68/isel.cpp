// jagc: instruction selection. Typed tree -> MFunc (68000 instructions with virtual registers).
// Calling convention as gcc m68k-elf: arguments right to left on the
// stack, 4 bytes each (smaller ones right-aligned), 64 bit high word first; result in d0 (64 bit d0:d1), structs of
// 1, 2, 4, 8 bytes in d0/d1, larger ones and long double via a hidden pointer in a0; d0/d1/a0/a1 free, a5 fixed (global register variable).
#include <cstdint>
#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <optional>

#include "genctx.h"
#include "parse.h"

namespace jagc {

int tsize(TypeP t) {
  t = unqual(t);
  switch (t->k) {
    case TY_VOID: return 1;
    case TY_FUNC: return 1;
    default: return t->size;
  }
}
bool tsigned(TypeP t) {
  t = unqual(t);
  if (t->k == TY_PTR) return false;
  return is_integer(t) && !is_unsigned(t);
}
// E159: double (8 bytes) travels as a bit pattern through the 64-bit path (register pair, returned in d0:d1 like
// gcc); jagc does not compute with it (E155/E158), it is only copied, passed and returned.
bool t64(TypeP t) {
  t = unqual(t);
  return t->k == TY_LLONG || t->k == TY_ULLONG || t->k == TY_DOUBLE;
}
// E159: long double (12 bytes) is treated like a 12-byte struct: copied in memory, returned via the hidden
// pointer (gcc m68k-elf does the same).
bool is_blob(TypeP t) { return is_record(t) || unqual(t)->k == TY_LDOUBLE; }

namespace {

struct V {
  Op o;          // value (for 64 bit: low word)
  Op hi;         // 64 bit: high word
  bool tmp = false;  // o is a register of its own, freshly created (may be modified)
};

bool fits8(long long v) { return v >= -128 && v <= 127; }
bool fits16(long long v) { return v >= -32768 && v <= 32767; }
long long wrapv(long long v, int s, bool sg) {
  switch (s) {
    case 1: return sg ? (long long)(int8_t)v : (long long)(uint8_t)v;
    case 2: return sg ? (long long)(int16_t)v : (long long)(uint16_t)v;
    case 4: return sg ? (long long)(int32_t)v : (long long)(uint32_t)v;
    default: return v;
  }
}
int log2exact(unsigned long long v) {
  if (!v || (v & (v - 1))) return -1;
  int n = 0;
  while (v > 1) v >>= 1, ++n;
  return n;
}

struct ISel {
  GenCtx& g;
  Obj* fn;
  MFunc& F;
  int push = 0;
  std::map<const Obj*, int> vreg, vreg_hi, slot;
  std::map<const Obj*, long long> argoff;
  std::map<std::string, std::string> user_labels;
  std::map<const Node*, std::string> case_labels;
  std::vector<std::string> brk, cont;
  // inlining: return label and result register per inlined function (innermost last)
  // br: inlined inside a condition; return e then jumps like branch(e, jt, L), otherwise falls through behind exit
  struct InlCtx { std::string exit; int rv; int rs; bool br = false; bool jt = false; std::string L; };
  std::vector<InlCtx> inl;
  std::map<const Obj*, long long> cparam;
  std::map<long long, int> imm_cache;   // fixed addresses in an address register (per block)
  std::map<std::pair<std::string, long long>, int> sym_cache;   // lea sym,An for addressing (per block)
  // loop induction pointers (as gcc strength reduction): array[p] in the body of a for loop with p++/p--
  // through an address register that runs along with p. Key: the address node array + p in the body.
  std::map<const Node*, int> ivmap;
  // array + p (global array, p or (int)p): element size, otherwise 0
  long long iv_match(Node* n, const Obj* p) {
    if (!n || n->k != N_ADD || !n->ty || !is_ptr(n->ty)) return 0;
    auto is_arr = [](Node* x) {
      if ((x->k == N_ADDR || x->k == N_CAST) && x->a && unqual(x->a->ty)->k == TY_ARRAY) x = x->a;   // decay
      return x->k == N_VAR && x->obj && (!x->obj->is_local || x->obj->is_static) && x->obj->asm_reg.empty() &&
             unqual(x->ty)->k == TY_ARRAY;
    };
    auto is_p = [&](Node* x) {
      if (x->k == N_CAST && x->a && x->a->k == N_VAR && x->a->obj == p && is_integer(unqual(x->ty)) &&
          tsize(x->ty) >= tsize(x->a->ty))
        return true;
      return x->k == N_VAR && x->obj == p;
    };
    bool simple = (is_arr(n->a) && is_p(n->b)) || (is_arr(n->b) && is_p(n->a));
    if (!simple) {
      // general (as gcc): loop-invariant base (global array, pointer in a register variable) plus index
      // E + p with loop-invariant E (td[8 * q + k], s[k] with pointer s)
      if (getenv("JAGC_NOIVG") || !iv_body) return 0;
      Node* base = is_ptr(n->a->ty) ? n->a : n->b;
      Node* idx = base == n->a ? n->b : n->a;
      if (!is_ptr(base->ty) || is_ptr(idx->ty) || !iv_inv(base, p) || !iv_lin1(idx, p)) return 0;
    }
    long long es = esize(n->ty);
    return es > 0 && fits16(es) ? es : 0;
  }
  Node* iv_body = nullptr;
  Node* iv_stepn = nullptr;
  bool iv_inv(Node* x, const Obj* p) {
    if (!x) return false;
    long long c;
    switch (x->k) {
      case N_NUM: return true;
      case N_VAR: {
        const Obj* o = x->obj;
        if (!o || o == p) return false;
        if (cparam.count(o)) return true;
        if (unqual(x->ty)->k == TY_ARRAY) return (!o->is_local || o->is_static) && o->asm_reg.empty();
        return in_reg(o) && !vreg_hi.count(o) && !writes_var(iv_body, o) && !writes_var(iv_stepn, o);
      }
      case N_ADDR:
        return x->a && x->a->k == N_VAR && unqual(x->a->ty)->k == TY_ARRAY && iv_inv(x->a, p);
      case N_CAST:
        if (!is_integer(unqual(x->ty)) && !is_ptr(x->ty)) return false;
        return iv_inv(x->a, p);
      case N_ADD: case N_SUB: case N_MUL: case N_SHL:
        if (t64(x->ty)) return false;
        return iv_inv(x->a, p) && iv_inv(x->b, p);
      default:
        return cfold(x, c);
    }
  }
  // x = p + E (p with factor 1, E loop-invariant), widening conversions only
  bool iv_lin1(Node* x, const Obj* p) {
    if (!x || t64(x->ty) || !is_integer(unqual(x->ty))) return false;
    if (x->k == N_CAST)
      return x->a && is_integer(unqual(x->a->ty)) && tsize(x->ty) >= tsize(x->a->ty) && iv_lin1(x->a, p);
    if (x->k == N_VAR) return x->obj == p;
    if (x->k == N_ADD) return (iv_lin1(x->a, p) && iv_inv(x->b, p)) || (iv_inv(x->a, p) && iv_lin1(x->b, p));
    if (x->k == N_SUB) return iv_lin1(x->a, p) && iv_inv(x->b, p);
    return false;
  }
  static void node_sig(Node* n, std::string& o) {
    if (!n) { o += "-"; return; }
    o += std::to_string((int)n->k) + "(" + std::to_string(n->val) + ",";
    if (n->obj) o += std::to_string((uintptr_t)n->obj);
    // type as written, not as a pointer: every array decay creates a pointer type of its own
    o += "," + (n->ty ? type_str(n->ty) : std::string("?")) + "," +
         std::to_string((uintptr_t)n->mem);
    for (Node* x : {n->a, n->b, n->c, n->d}) node_sig(x, o);
    o += ")";
  }
  void iv_collect(Node* n, const Obj* p, std::vector<Node*>& out) {
    if (!n) return;
    if (iv_match(n, p)) { out.push_back(n); return; }
    for (Node* x : {n->a, n->b, n->c, n->d}) iv_collect(x, p, out);
    for (Node* x : n->list) iv_collect(x, p, out);
    if (n->k == N_DECL && n->obj && n->obj->init) iv_collect(n->obj->init, p, out);
  }
  // Loop-invariant global scalars (as gcc LICM): a global integer read by the loop condition
  // (k < se4_n) is loaded into a register once before the loop, if body and step contain no call, no asm, no
  // write to the variable, no address of it and no memory write of a possibly overlapping type.
  // Otherwise every iteration reloads it (cmp.l abs 22 cycles instead of 6).
  std::map<const Obj*, int> licm;
  bool lc_gvar(const Obj* o, TypeP t, bool ptr_ok = false) {
    return o && !o->asm_reg.size() && !in_reg(o) && !slot.count(o) && !argoff.count(o) && !t->is_volatile &&
           scalar_t(t) && (ptr_ok || !is_ptr(t)) && !t64(t) && unqual(t)->k != TY_BOOL && (!o->is_local || o->is_static) &&
           !o->is_func && unqual(t)->k != TY_ARRAY && !cparam.count(o);
  }
  bool lc_safe(Node* n, const Obj* o) {
    if (!n) return true;
    if (n->k == N_CALL && !getenv("JAGC_NOLCINL"))   // inlined call: check arguments and body
      if (const Obj* ci = g.inline_target(n); ci && ci != fn) {
        for (Node* x : n->list)
          if (!lc_safe(x, o)) return false;
        return lc_safe(ci->body, o);
      }
    if (n->k == N_CALL && !getenv("JAGC_NOLCMR"))   // call with a known mod/ref set that does not hit o
      if (Node* f = n->a; f && f->k == N_ADDR && f->a && f->a->k == N_VAR && f->a->obj &&
                          unqual(f->a->ty)->k == TY_FUNC && !callee_writes(f->a->obj, o)) {
        for (Node* x : n->list)
          if (!lc_safe(x, o)) return false;
        return true;
      }
    switch (n->k) {
      case N_CALL: case N_ASM: case N_COMPUTED_GOTO: case N_STMTEXPR: case N_VA_START: case N_VA_ARG:
      case N_VA_END: case N_VA_COPY: case N_LABEL:   // label: a goto from outside would skip the preload
        return false;
      case N_ADDR:
        if (n->a && n->a->k == N_VAR && n->a->obj == o) return false;
        break;
      case N_ASSIGN: case N_OPASSIGN: case N_PREINC: case N_PREDEC: case N_POSTINC: case N_POSTDEC: {
        Node* l = n->a;
        if (l && l->k == N_VAR) {
          if (l->obj == o) return false;
        } else if (!l || may_alias(l->ty, o->ty)) {
          return false;
        }
        break;
      }
      default: break;
    }
    for (Node* x : {n->a, n->b, n->c, n->d})
      if (!lc_safe(x, o)) return false;
    for (Node* x : n->list)
      if (!lc_safe(x, o)) return false;
    if (n->k == N_DECL && n->obj && n->obj->init && !lc_safe(n->obj->init, o)) return false;
    return true;
  }
  void lc_vars(Node* n, std::vector<Node*>& out) {
    if (!n) return;
    if (n->k == N_VAR && n->obj && n->ty && lc_gvar(n->obj, n->ty)) {
      for (Node* x : out)
        if (x->obj == n->obj) return;
      out.push_back(n);
      return;
    }
    for (Node* x : {n->a, n->b, n->c, n->d}) lc_vars(x, out);
    for (Node* x : n->list) lc_vars(x, out);
  }
  // body: global scalars and pointers read, with count (write targets N_VAR do not count, they go through lc_safe)
  void lc_body(Node* n, std::map<const Obj*, std::pair<int, Node*>>& cnt) {
    if (!n) return;
    if (n->k == N_VAR && n->obj && n->ty && lc_gvar(n->obj, n->ty, true)) {
      auto& e = cnt[n->obj];
      ++e.first;
      e.second = n;
      return;
    }
    for (Node* x : {n->a, n->b, n->c, n->d}) lc_body(x, cnt);
    for (Node* x : n->list) lc_body(x, cnt);
    if (n->k == N_DECL && n->obj && n->obj->init) lc_body(n->obj->init, cnt);
  }
  // Loop-invariant widening in the condition: (int)n with n short/char in a register that condition, body
  // and step do not write, widened once before the loop (k < n: otherwise move.w/ext.l per iteration)
  std::vector<std::vector<const Node*>> cx_stack;
  void cx_find(Node* n, Node* cond, Node* body, Node* step, std::vector<Node*>& out) {
    if (!n) return;
    if (n->k == N_CAST && n->ty && n->a && n->a->k == N_VAR && tsize(n->ty) == 4 && is_integer(unqual(n->ty)) &&
        n->a->obj && in_reg(n->a->obj) && !vreg_hi.count(n->a->obj) && !n->a->obj->addr_taken &&
        is_integer(unqual(n->a->ty)) && tsize(n->a->ty) <= 2 && !writes_var(cond, n->a->obj) &&
        !writes_var(body, n->a->obj) && !writes_var(step, n->a->obj)) {
      out.push_back(n);
      return;
    }
    for (Node* x : {n->a, n->b, n->c, n->d}) cx_find(x, cond, body, step, out);
    for (Node* x : n->list) cx_find(x, cond, body, step, out);
  }
  std::vector<const Obj*> lc_enter(Node* cond, Node* body, Node* step) {
    std::vector<const Obj*> added;
    cx_stack.emplace_back();
    static const bool nocx = getenv("JAGC_NOCX") != nullptr;   // default with AIDX/DNLOOP/IVPI
    if (!nocx && cond && !has_user_label(body)) {
      std::vector<Node*> cx;
      cx_find(cond, cond, body, step, cx);
      for (Node* c : cx) {
        if (ivmap.count(c)) continue;
        V v = expr(c);
        int r = nd();
        em("move", 'l', v.o, Op::reg(r));
        ivmap[c] = r;
        cx_stack.back().push_back(c);
      }
    }
    if (getenv("JAGC_NOLICM") || !cond) return added;
    std::vector<Node*> vs;
    lc_vars(cond, vs);
    for (Node* v : vs) {
      const Obj* o = v->obj;
      if (licm.count(o) || !lc_safe(body, o) || !lc_safe(step, o) || !lc_safe(cond, o)) continue;
      Op mo = var_mem(v->obj);
      if (mo.k != Op::ABS || mo.sym.empty()) continue;
      int sz = tsize(v->ty);
      int r = nd(sz);
      em("move", szc(sz), mo, Op::reg(r));
      licm[o] = r;
      added.push_back(o);
    }
    // plus those read in the body (at most JAGC_LICMB, default 3, by frequency, read at least twice)
    int maxb = 3;
    if (const char* m = getenv("JAGC_LICMB")) maxb = atoi(m);
    if (maxb > 0) {
      std::map<const Obj*, std::pair<int, Node*>> cnt;
      lc_body(body, cnt);
      lc_body(step, cnt);
      lc_body(cond, cnt);
      std::vector<std::pair<int, Node*>> cv;
      for (auto& [o, e] : cnt)
        if (e.first >= 2 && !licm.count(o)) cv.push_back(e);
      std::sort(cv.begin(), cv.end(), [](const auto& x, const auto& y) {
        return x.first != y.first ? x.first > y.first : x.second->obj->name < y.second->obj->name;
      });
      int nb = 0;
      for (auto& [c, v] : cv) {
        if (nb >= maxb) break;
        const Obj* o = v->obj;
        if (!lc_safe(body, o) || !lc_safe(step, o) || !lc_safe(cond, o)) continue;
        Op mo = var_mem(v->obj);
        if (mo.k != Op::ABS || mo.sym.empty()) continue;
        int r;
        if (is_ptr(v->ty)) {
          r = na();
          em("move", 'l', mo, Op::reg(r));
        } else {
          int sz = tsize(v->ty);
          r = nd(sz);
          em("move", szc(sz), mo, Op::reg(r));
        }
        licm[o] = r;
        added.push_back(o);
        ++nb;
      }
    }
    return added;
  }
  void lc_leave(const std::vector<const Obj*>& added) {
    for (auto o : added) licm.erase(o);
    for (const Node* c : cx_stack.back()) ivmap.erase(c);
    cx_stack.pop_back();
  }
  // Loop array bases (as gcc): global array with a variable index in the body of a loop; the array address is put
  // into an address register once before the loop with lea, in the body d8(An,Xn) instead of movea/adda.l #array per access.
  std::map<std::string, int> loop_base;   // "sym+off" -> address register
  void lb_count(Node* n, std::map<const Obj*, int>& cnt) {
    if (!n) return;
    if (n->k == N_ADD && n->ty && is_ptr(n->ty) && n->a && n->b && n->a->ty && n->b->ty && is_ptr(n->a->ty) &&
        !is_ptr(n->b->ty)) {
      Node* x = n->a;
      if ((x->k == N_ADDR || x->k == N_CAST) && x->a && unqual(x->a->ty)->k == TY_ARRAY) x = x->a;
      long long c;
      if (x->k == N_VAR && x->obj && (!x->obj->is_local || x->obj->is_static) && x->obj->asm_reg.empty() &&
          unqual(x->ty)->k == TY_ARRAY && !cfold(n->b, c))
        cnt[x->obj]++;
    }
    for (Node* x : {n->a, n->b, n->c, n->d}) lb_count(x, cnt);
    for (Node* x : n->list) lb_count(x, cnt);
    if (n->k == N_DECL && n->obj && n->obj->init) lb_count(n->obj->init, cnt);
  }
  std::vector<std::string> lb_enter(Node* body, Node* cond) {
    std::vector<std::string> added;
    static const char* off = getenv("JAGC_NOLB");
    if (off) return added;
    if (goto_into(body)) return added;   // a goto from outside into the body would skip the lea (bug fixed earlier)
    static int kmax = getenv("JAGC_LBN") ? atoi(getenv("JAGC_LBN")) : 2;
    static int kmin = getenv("JAGC_LBMIN") ? atoi(getenv("JAGC_LBMIN")) : 2;
    std::map<const Obj*, int> cnt;
    lb_count(body, cnt);
    lb_count(cond, cnt);
    std::vector<std::pair<int, const Obj*>> v;
    for (auto& [o, n] : cnt)
      if (n >= kmin) v.push_back({n, o});
    // fixed order (count, then name): never by pointer values, otherwise the code changes from run to run
    std::sort(v.begin(), v.end(), [&](auto& x, auto& y) {
      if (x.first != y.first) return x.first > y.first;
      return g.name_of(x.second) < g.name_of(y.second);
    });
    for (auto& [n, o] : v) {
      if ((int)added.size() >= kmax) break;
      std::string sym = g.name_of(o);
      std::string key = sym + "+0";
      if (loop_base.count(key)) continue;
      int r = na();
      em("lea", 'l', Op::abs(sym, 0), Op::reg(r));
      loop_base[key] = r;
      added.push_back(key);
    }
    return added;
  }
  void lb_leave(const std::vector<std::string>& added) {
    for (auto& k : added) loop_base.erase(k);
  }
  static bool has_kind(Node* n, NK k) {
    if (!n) return false;
    if (n->k == k) return true;
    for (Node* x : {n->a, n->b, n->c, n->d})
      if (has_kind(x, k)) return true;
    for (Node* x : n->list)
      if (has_kind(x, k)) return true;
    if (n->k == N_DECL && n->obj && n->obj->init && has_kind(n->obj->init, k)) return true;
    return false;
  }
  static bool has_user_label(Node* n) {
    if (!n) return false;
    if (n->k == N_LABEL || n->k == N_GOTO || n->k == N_COMPUTED_GOTO || n->k == N_ASM) return true;
    for (Node* x : {n->a, n->b, n->c, n->d})
      if (has_user_label(x)) return true;
    for (Node* x : n->list)
      if (has_user_label(x)) return true;
    return false;
  }
  // Induction pointer despite labels in the body (experiment, JAGC_IVLAB enables it): only disturbed by what could set
  // the pointer past the step: computed jumps, label addresses or a goto from outside the body to
  // a label inside it (a goto to a label at the end of the body, as a large C game does, is harmless)
  static void lab_collect(Node* n, std::set<std::string>& defs, std::set<std::string>& gotos, bool& bad) {
    if (!n) return;
    if (n->k == N_LABEL) defs.insert(n->name);
    if (n->k == N_GOTO) gotos.insert(n->name);
    if (n->k == N_COMPUTED_GOTO || n->k == N_LABEL_ADDR) bad = true;   // (asm does not jump in from outside)
    for (Node* x : {n->a, n->b, n->c, n->d}) lab_collect(x, defs, gotos, bad);
    for (Node* x : n->list) lab_collect(x, defs, gotos, bad);
  }
  static void goto_outside(Node* n, Node* body, std::set<std::string>& out) {
    if (!n || n == body) return;
    if (n->k == N_GOTO) out.insert(n->name);
    for (Node* x : {n->a, n->b, n->c, n->d}) goto_outside(x, body, out);
    for (Node* x : n->list) goto_outside(x, body, out);
  }
  // jump from outside into the body (would skip the preload before the loop) or asm/computed jumps
  bool goto_into(Node* body) {
    if (!has_user_label(body)) return false;
    std::set<std::string> defs, gotos, outg;
    bool bad = false;
    lab_collect(body, defs, gotos, bad);
    if (bad) return true;
    goto_outside(fn->body, body, outg);
    for (auto& l : defs) if (outg.count(l)) { if (getenv("JAGC_GIDBG")) fprintf(stderr, "goto_into %s: %s (body l%d)\n", fn->name.c_str(), l.c_str(), body->line); return true; }
    return false;
  }
  bool iv_label_block(Node* body) {
    static const bool on = getenv("JAGC_IVLAB") != nullptr;   // experiment (277.24 k against 277.28 k, neutral)
    if (!on) return has_user_label(body);
    return goto_into(body);
  }
  // Counter removal: is p dead after the loop? Every read of p outside the loop lies in another for loop
  // whose initialization sets p again without reading (for (p = 0; ...) one after another). Declaration and writes do
  // not count as reads.
  static bool contains(Node* n, Node* x) {
    if (!n) return false;
    if (n == x) return true;
    for (Node* y : {n->a, n->b, n->c, n->d}) if (contains(y, x)) return true;
    for (Node* y : n->list) if (contains(y, x)) return true;
    return false;
  }
  static int count_obj(Node* n, const Obj* o) {
    if (!n) return 0;
    int k = n->k == N_VAR && n->obj == o;
    for (Node* x : {n->a, n->b, n->c, n->d}) k += count_obj(x, o);
    for (Node* x : n->list) k += count_obj(x, o);
    if (n->k == N_DECL && n->obj && n->obj->init) k += count_obj(n->obj->init, o);
    return k;
  }
  static bool reinit_for(Node* n, const Obj* p) {
    if (!n || n->k != N_FOR || !n->d) return false;
    Node* d = n->d;
    if (d->k == N_EXPR) d = d->a;
    return d && d->k == N_ASSIGN && d->a && d->a->k == N_VAR && d->a->obj == p && !mentions(d->b, p);
  }
  static bool dead_outside(Node* n, Node* loop, const Obj* p) {
    if (!n || n == loop) return true;
    if (reinit_for(n, p) && !contains(n, loop)) return true;
    if (n->k == N_DECL && n->obj == p) return !n->obj->init || dead_outside(n->obj->init, loop, p);
    if (n->k == N_ASSIGN && n->a && n->a->k == N_VAR && n->a->obj == p) return dead_outside(n->b, loop, p);
    if (n->obj == p) return false;
    for (Node* x : {n->a, n->b, n->c, n->d}) if (!dead_outside(x, loop, p)) return false;
    for (Node* x : n->list) if (!dead_outside(x, loop, p)) return false;
    if (n->k == N_DECL && n->obj && n->obj->init && !dead_outside(n->obj->init, loop, p)) return false;
    return true;
  }
  // does the initialization of the for loop set p exactly once to a constant?
  bool iv_init_const(Node* d, const Obj* p, long long& c) {
    int n = 0;
    std::function<void(Node*)> walk = [&](Node* x) {
      if (!x) return;
      if (x->k == N_ASSIGN && x->a && x->a->k == N_VAR && x->a->obj == p) {
        ++n;
        if (!cfold(x->b, c)) n = 99;
      } else if (x->k != N_ASSIGN && writes_var(x, p) && x->k != N_DECL && x->k != N_BLOCK && x->k != N_EXPR) {
        n = 99;
      }
      for (Node* y : {x->a, x->b, x->c, x->d}) walk(y);
      for (Node* y : x->list) walk(y);
      if (x->k == N_DECL && x->obj && x->obj->init) walk(x->obj->init);
    };
    walk(d);
    if (n != 1) return false;
    c = wrapv(c, tsize(p->ty), tsigned(p->ty));
    return true;
  }
  // loop step: +1/-1 for p++, ++p, p--, --p, p += 1, p -= 1 (p a register variable), otherwise 0
  int iv_step(Node* st, const Obj*& p) {
    if (!st) return 0;
    Node* v = st->a;
    if (!v || v->k != N_VAR || !in_reg(v->obj) || vreg_hi.count(v->obj) || !is_integer(unqual(v->ty))) return 0;
    p = v->obj;
    if (st->k == N_POSTINC || st->k == N_PREINC) return 1;
    if (st->k == N_POSTDEC || st->k == N_PREDEC) return -1;
    long long c;
    if (st->k == N_OPASSIGN && st->b && cfold(st->b, c) && c == 1) {
      if (st->val == N_ADD) return 1;
      if (st->val == N_SUB) return -1;
    }
    return 0;
  }   // inlined parameters with a constant argument (never written)
  static bool writes_var(Node* n, const Obj* o) {
    if (!n) return false;
    if ((n->k == N_ASSIGN || n->k == N_OPASSIGN || n->k == N_PREINC || n->k == N_PREDEC || n->k == N_POSTINC ||
         n->k == N_POSTDEC || n->k == N_ADDR) && n->a && n->a->k == N_VAR && n->a->obj == o)
      return true;
    for (auto& ao : n->asm_out)
      if (ao.e && ao.e->k == N_VAR && ao.e->obj == o) return true;
    for (Node* x : {n->a, n->b, n->c, n->d})
      if (writes_var(x, o)) return true;
    for (Node* x : n->list)
      if (writes_var(x, o)) return true;
    if (n->k == N_DECL && n->obj && n->obj->init && writes_var(n->obj->init, o)) return true;
    return false;
  }
  // Single-assignment constants: locals/parameters written exactly once (at top level, with a constant)
  // count as that constant after this statement (as gcc via SSA). Key: the statement.
  std::map<Node*, std::pair<const Obj*, long long>> once_const;
  static int count_writes(Node* n, const Obj* o) {
    if (!n) return 0;
    int c = 0;
    if ((n->k == N_ASSIGN || n->k == N_OPASSIGN || n->k == N_PREINC || n->k == N_PREDEC || n->k == N_POSTINC ||
         n->k == N_POSTDEC || n->k == N_ADDR) && n->a && n->a->k == N_VAR && n->a->obj == o)
      c += n->k == N_ADDR ? 100 : 1;
    for (auto& ao : n->asm_out)
      if (ao.e && ao.e->k == N_VAR && ao.e->obj == o) c += 100;
    for (Node* x : {n->a, n->b, n->c, n->d}) c += count_writes(x, o);
    for (Node* x : n->list) c += count_writes(x, o);
    if (n->k == N_DECL && n->obj && n->obj->init) c += count_writes(n->obj->init, o);
    return c;
  }
  static bool mentions(Node* n, const Obj* o) {
    if (!n) return false;
    if (n->obj == o) return true;
    for (Node* x : {n->a, n->b, n->c, n->d}) if (mentions(x, o)) return true;
    for (Node* x : n->list) if (mentions(x, o)) return true;
    for (auto& ao : n->asm_out) if (mentions(ao.e, o)) return true;
    for (auto& ai : n->asm_in) if (mentions(ai.e, o)) return true;
    if (n->k == N_DECL && n->obj && n->obj->init && mentions(n->obj->init, o)) return true;
    return false;
  }
  // Pointer reference (as gcc via GVN): after the block statement "p = &A[i];", A[i] stands for *p in the following
  // statements of the same block (sprite fields next to s = &sprite[i]), until a statement writes p or
  // a variable of the index or contains a jump label/case (entry from outside). A[i] consists only of
  // addresses of global objects, numbers and locals whose address is not taken: no side effect, no foreign write.
  static bool same_expr(Node* a, Node* b) {
    if (a == b) return true;
    if (!a || !b || a->k != b->k) return false;
    switch (a->k) {
      case N_NUM: return a->val == b->val && type_str(a->ty) == type_str(b->ty);
      case N_VAR: return a->obj == b->obj;
      case N_CAST: return type_str(a->ty) == type_str(b->ty) && same_expr(a->a, b->a);
      case N_ADDR: return same_expr(a->a, b->a);
      case N_ADD: case N_SUB: case N_MUL: case N_SHL:
        return type_str(a->ty) == type_str(b->ty) && same_expr(a->a, b->a) && same_expr(a->b, b->b);
      default: return false;
    }
  }
  static bool pc_stable(Node* x, std::vector<const Obj*>& vars) {
    if (!x) return false;
    switch (x->k) {
      case N_NUM: return true;
      case N_VAR: {
        const Obj* o = x->obj;
        if (o && !o->is_local && !o->asm_reg.empty() && is_ptr(unqual(o->ty))) return true;  // fixed register pointer
        if (!o || !o->is_local || o->is_static || o->addr_taken || o->ty->is_volatile || unqual(o->ty)->is_volatile ||
            !scalar_t(unqual(o->ty)))
          return false;
        vars.push_back(o);
        return true;
      }
      case N_ADDR:
        if (x->a && x->a->k == N_VAR && x->a->obj && !x->a->obj->is_local && !x->a->obj->is_func) return true;
        return false;
      case N_CAST: return scalar_t(unqual(x->ty)) && pc_stable(x->a, vars);
      case N_ADD: case N_SUB: case N_MUL: case N_SHL: return pc_stable(x->a, vars) && pc_stable(x->b, vars);
      default: return false;
    }
  }
  static bool pc_entry(Node* n, bool in_sw) {      // jump target from outside the statement possible?
    if (!n) return false;
    if (n->k == N_LABEL || n->k == N_COMPUTED_GOTO || n->k == N_LABEL_ADDR) return true;
    if ((n->k == N_CASE || n->k == N_DEFAULT) && !in_sw) return true;
    bool sw = in_sw || n->k == N_SWITCH;
    for (Node* x : {n->a, n->b, n->c, n->d}) if (pc_entry(x, sw)) return true;
    for (Node* x : n->list) if (pc_entry(x, sw)) return true;
    if (n->k == N_DECL && n->obj && n->obj->init && pc_entry(n->obj->init, sw)) return true;
    return false;
  }
  static int pc_rewrite(Node* n, Node* key, Node* pv) {
    if (!n) return 0;
    int c = 0;
    if (n->k == N_DEREF && n->a != pv && same_expr(n->a, key) && unqual(n->ty) == unqual(unqual(pv->ty)->base)) {
      Node* v = new Node(*pv);
      n->a = v;
      c++;
    }
    for (Node* x : {n->a, n->b, n->c, n->d}) c += pc_rewrite(x, key, pv);
    for (Node* x : n->list) c += pc_rewrite(x, key, pv);
    for (auto& ao : n->asm_out) c += pc_rewrite(ao.e, key, pv);
    for (auto& ai : n->asm_in) c += pc_rewrite(ai.e, key, pv);
    if (n->k == N_DECL && n->obj && n->obj->init) c += pc_rewrite(n->obj->init, key, pv);
    return c;
  }
  int plan_ptr_cse(Node* n) {
    if (!n) return 0;
    int c = 0;
    if (n->k == N_BLOCK) {
      auto& L = n->list;
      for (size_t i = 0; i < L.size(); ++i) {
        Node* st = L[i];
        if (st->k == N_BLOCK && !st->list.empty()) {   // declaration list (the parser treats it as a block): last
          bool decls = true;                          // declaration, scope afterwards in the outer block
          for (Node* x : st->list) decls = decls && x->k == N_DECL;
          if (decls) st = st->list.back();
        }
        Node* as = nullptr;
        if (st->k == N_EXPR && st->a && st->a->k == N_ASSIGN) as = st->a;
        else if (st->k == N_DECL && st->obj && st->obj->init && st->obj->init->val != 1 &&
                 st->obj->init->list.size() == 1 && st->obj->init->list[0]->k == N_EXPR)   // (init: block of assignments)
          as = st->obj->init->list[0]->a;
        if (!as || as->k != N_ASSIGN || !as->a || as->a->k != N_VAR || !as->a->obj || !as->b) continue;
        const Obj* p = as->a->obj;
        TypeP pt = unqual(p->ty);
        if (!p->is_local || p->is_static || p->addr_taken || p->ty->is_volatile || pt->is_volatile || !is_ptr(pt))
          continue;
        Node* key = as->b;
        while (key->k == N_CAST && is_ptr(unqual(key->ty)) && type_str(unqual(key->ty)) == type_str(pt)) key = key->a;
        if (key->k == N_ADDR && key->a && key->a->k == N_DEREF) key = key->a->a;
        if (!key || key->k != N_ADD || !is_ptr(unqual(key->ty)) || unqual(unqual(key->ty)->base) != unqual(pt->base))
          continue;
        std::vector<const Obj*> vars;
        if (!pc_stable(key, vars) || vars.empty()) continue;
        if (std::find(vars.begin(), vars.end(), p) != vars.end()) continue;
        vars.push_back(p);
        for (size_t k = i + 1; k < L.size(); ++k) {
          bool stop = pc_entry(L[k], false);
          for (const Obj* v : vars) stop = stop || writes_var(L[k], v);
          if (stop) break;
          c += pc_rewrite(L[k], key, as->a);
        }
      }
    }
    for (Node* x : {n->a, n->b, n->c, n->d}) c += plan_ptr_cse(x);
    for (Node* x : n->list) c += plan_ptr_cse(x);
    return c;
  }
  void plan_once_const() {
    if (getenv("JAGC_NOONCE") || !fn->body || fn->body->k != N_BLOCK || has_kind(fn->body, N_COMPUTED_GOTO) ||
        has_kind(fn->body, N_LABEL_ADDR))
      return;
    auto& L = fn->body->list;
    for (size_t i = 0; i < L.size(); ++i) {
      Node* st = L[i];
      Node* key = st;                                // key: the statement in the body (the constant holds after it)
      if (st->k == N_BLOCK && !st->list.empty()) {   // declaration list: last declaration
        bool decls = true;
        for (Node* x : st->list) decls = decls && x->k == N_DECL;
        if (decls) st = st->list.back();
      }
      Node* as = nullptr;
      if (st->k == N_EXPR && st->a && st->a->k == N_ASSIGN) as = st->a;
      else if (st->k == N_DECL && st->obj && st->obj->init && st->obj->init->val != 1 &&
               st->obj->init->list.size() == 1 && st->obj->init->list[0]->k == N_EXPR)
        as = st->obj->init->list[0]->a;
      if (!as || as->k != N_ASSIGN || !as->a || as->a->k != N_VAR || !as->a->obj) continue;
      const Obj* x = as->a->obj;
      TypeP t = unqual(x->ty);
      long long c;
      if (!x->is_local || x->is_static || x->addr_taken || t->is_volatile || x->ty->is_volatile || !scalar_t(t) ||
          is_ptr(t) || t64(t) || t->k == TY_BOOL || !vreg.count(x) || !cfold(as->b, c))
        continue;
      if (count_writes(fn->body, x) != 1) continue;
      // a jump over the assignment (goto from it or before it to behind it) would invalidate the constant;
      // labels before it (backward jump) and asm without an exit to x do not disturb
      bool jump = false;
      for (size_t k = 0; k <= i && !jump; ++k) jump = has_kind(L[k], N_GOTO);
      if (jump) continue;
      bool before = false;
      for (size_t k = 0; k < i && !before; ++k) before = mentions(L[k], x);
      if (before) continue;
      once_const[key] = {x, wrapv(c, tsize(t), tsigned(t))};
    }
  }
  int ret_hidden = -1;
  int cur_file = -1, cur_line = -1;
  Node* cur_node = nullptr;

  ISel(GenCtx& gc, Obj* f, MFunc& mf) : g(gc), fn(f), F(mf) {}

  [[noreturn]] void fail(const std::string& m) {
    std::string where;
    if (cur_node && cur_node->file >= 0 && cur_node->file < (int)g.files.size())
      where = g.files[cur_node->file] + ":" + std::to_string(cur_node->line) + ": ";
    throw GenError(where + fn->name + ": " + m);
  }

  // ---- Output
  void em(const char* op, char sz, const Op& a = Op(), const Op& b = Op()) {
    MI m;
    m.op = op;
    m.sz = sz;
    m.a = a;
    m.b = b;
    m.push = push;
    push_mi(m);
  }
  // static frequency as gcc without profile: then/else half each, every switch case a share (JAGC_NOFQ: off)
  float cur_fq = 1;
  struct FqScope {
    float& r; float old;
    FqScope(float& x, float f) : r(x), old(x) { static const bool off = getenv("JAGC_NOFQ") != nullptr; if (!off) r = old * f; }
    ~FqScope() { r = old; }
  };
  void push_mi(MI& m) {
    m.fq = cur_fq;
    // deferred stack correction before jumps and labels (depth at labels always equal)
    if (pend && arg_depth == 0 && (m.op == "LABEL" || m.op == "ASM" || m.op == "SWTAB" || m.op == "RET" || is_branch(m.op))) {
      flush_pop();
      m.push = push;
    }
    if (!imm_cache.empty() && (m.op == "LABEL" || m.op == "ASM")) imm_cache.clear();   // fixed addresses: per block
    if (!sym_cache.empty() && (m.op == "LABEL" || m.op == "ASM")) sym_cache.clear();
    if (!idx_cache.empty() || !adr_cache.empty()) idx_invalidate(m);
    if (!ld_cache.empty()) ld_invalidate(m);
    if (!fld_cache.empty()) fld_invalidate(m);
    if (!xidx_cache.empty()) xidx_invalidate(m);
    if (!lea_cache.empty()) lea_invalidate(m);
    F.code.push_back(std::move(m));
  }
  // Reuse of loaded global pointers (movea.l g_t,An once per block): valid until label, call, asm,
  // a write to the variable itself or a memory write that can hit it under the aliasing rules of C
  // (gcc compiles with -O2 and thus strict aliasing: an int write does not hit a pointer).
  // store_ty: type of the value just written (assign); unknown (nullptr) = hits everything
  struct LdEnt { const Obj* o; int r; };
  std::map<std::string, LdEnt> ld_cache;
  TypeP store_ty = nullptr;
  Node* store_lv = nullptr;   // expression written (access path, JAGC_FLDAP)
  struct StoreTy {
    TypeP& r;
    Node*& lv;
    StoreTy(TypeP& x, TypeP t, Node*& l, Node* n) : r(x), lv(l) { if (!getenv("JAGC_NOSTY")) r = t; lv = n; }
    ~StoreTy() { r = nullptr; lv = nullptr; }
  };
  // Access path (as gcc, default, JAGC_NOFLDAP disables): two scalar struct fields do not meet if the struct types are different and
  // neither contains the other, or for the same type if the fields do not overlap. Unions, char fields,
  // bit-fields and everything without a field access: cautious (hits).
  static bool rec_contains(TypeP a, TypeP b, int depth = 0) {
    a = unqual(a);
    if (depth > 8) return true;
    for (auto& m : a->members) {
      TypeP mt = unqual(m.ty);
      while (mt->k == TY_ARRAY) mt = unqual(mt->base);
      if (mt == b || (!b->tag.empty() && mt->tag == b->tag && is_record(mt))) return true;
      if (is_record(mt) && rec_contains(mt, b, depth + 1)) return true;
    }
    return false;
  }
  static bool ap_may_alias(Node* s, Node* l) {
    if (!s || !l || s->k != N_MEMBER || l->k != N_MEMBER || !s->mem || !l->mem || !s->a || !l->a) return true;
    if (s->mem->bit_width >= 0 || l->mem->bit_width >= 0) return true;
    TypeP rs = unqual(s->a->ty), rl = unqual(l->a->ty);
    if (!rs || !rl || rs->k != TY_STRUCT || rl->k != TY_STRUCT) return true;
    int ss = tsize(s->ty), ls = tsize(l->ty);
    if (ss <= 1 || ls <= 1) return true;
    if (rs == rl) {
      int a0 = s->mem->offset, b0 = l->mem->offset;
      return a0 < b0 + ls && b0 < a0 + ss;
    }
    if (!rs->tag.empty() && rs->tag == rl->tag) return true;
    return rec_contains(rs, rl) || rec_contains(rl, rs);
  }
  static bool may_alias(TypeP st, TypeP gt) {
    if (!st) return true;
    st = unqual(st);
    gt = unqual(gt);
    if (is_blob(st) || is_blob(gt)) return true;
    if (tsize(st) == 1 || tsize(gt) == 1) return true;   // char accesses may hit anything
    bool sp = is_ptr(st), gp = is_ptr(gt);
    if (sp || gp) return sp && gp;
    return tsize(st) == tsize(gt);
  }
  // Can a call of c write the global object o? (mod/ref of the unit; unknown = yes)
  bool callee_writes(const Obj* c, const Obj* o) const {
    if (!c) return true;
    auto it = g.modref.find(c);
    if (it == g.modref.end() || it->second.all) return true;
    if (it->second.objs.count(o)) return true;
    for (auto& [k, t] : it->second.tys)
      if (may_alias(t, o->ty)) return true;
    return false;
  }
  static bool pure_helper(const std::string& n) {   // libgcc arithmetic helpers write no memory
    static const char* h[] = {"__mulsi3", "__divsi3", "__udivsi3", "__modsi3", "__umodsi3", "__muldi3", "__divdi3",
                              "__udivdi3", "__moddi3", "__umoddi3", "__ashldi3", "__ashrdi3", "__lshrdi3"};
    for (auto x : h) if (n == x) return true;
    return false;
  }
  // Object-based aliasing rule (experiment, JAGC_OBJAA enables it, 301.52 k against 301.32 k, no gain): a write whose access path
  // starts at a named object without a pointer (g.x, array[i], array[i].y, &x) hits no other named
  // object (array overflow is undefined in C; gcc assumes the same). Pointers, conversions: unknown (nullptr).
  const bool obj_aa = getenv("JAGC_OBJAA") != nullptr;
  static const Obj* lv_root(Node* n) {
    for (int d = 0; n && d < 32; ++d) {
      if (n->k == N_VAR) return n->obj;
      if (n->k == N_MEMBER) { n = n->a; continue; }
      if (n->k != N_DEREF || !n->a) return nullptr;
      Node* a = n->a;
      if (a->k == N_ADD || a->k == N_SUB) {
        if (!a->a || !a->b || is_ptr(a->b->ty)) return nullptr;
        a = a->a;
      }
      if (a->k != N_ADDR || !a->a) return nullptr;
      n = a->a;
    }
    return nullptr;
  }
  const Obj* jsr_callee = nullptr;   // direct target of the jsr just created (for the load cache)
  bool jsr_known = false;
  void ld_invalidate(const MI& m) {
    if (m.op == "jsr" && jsr_known && !getenv("JAGC_NOMRCACHE")) {
      if (jsr_callee)              // pure helper (jsr_callee empty): discard nothing
        for (auto it = ld_cache.begin(); it != ld_cache.end();) {
          if (callee_writes(jsr_callee, it->second.o)) it = ld_cache.erase(it);
          else ++it;
        }
      return;
    }
    if (m.op == "LABEL" || m.op == "ASM" || m.op == "jsr" || m.op == "SWTAB" || m.op == "RET") { ld_cache.clear(); return; }
    // result register overwritten?
    mi_uses_defs(m, F, iu_, id_);
    for (auto it = ld_cache.begin(); it != ld_cache.end();) {
      bool hit = false;
      for (int d : id_) if (d == it->second.r) hit = true;
      if (hit) it = ld_cache.erase(it);
      else ++it;
    }
    const Op& b = m.b;
    if (!b.is_mem() || read_only_op(m.op)) return;
    if (b.k == Op::FRAME || b.k == Op::ARG) return;
    if ((b.k == Op::PREDEC || b.k == Op::POSTINC || b.k == Op::IND) && b.r == SP) return;
    if (b.k == Op::ABS && !b.sym.empty()) { ld_cache.erase(b.sym); return; }
    const Obj* root = obj_aa && store_lv ? lv_root(store_lv) : nullptr;
    for (auto it = ld_cache.begin(); it != ld_cache.end();) {
      if ((!root || root == it->second.o) && may_alias(store_ty, it->second.o->ty)) it = ld_cache.erase(it);
      else ++it;
    }
  }
  // Field load cache: reads of d16(An) (pointer in a register, a field with an offset) are reused per block,
  // like cached_gscalar: the first read stays a memory operand (r = -1), from the second on a register. Dropped at
  // a label (with merging like the other state), call, asm, a write to the base or the register and
  // any memory write except to separate bytes of the same base (type aliasing rule only with JAGC_FLDTBAA).
  // First read into the register if the lookahead (fld_count) finds a second one. JAGC_NOFLD: off.
  struct FKey {
    int b; long long off; int sz;
    bool operator<(const FKey& k) const { return b != k.b ? b < k.b : off != k.off ? off < k.off : sz < k.sz; }
  };
  struct FEnt { TypeP ty; int r; Node* e = nullptr; };
  std::map<FKey, FEnt> fld_cache;
  const bool fld_tbaa = getenv("JAGC_FLDTBAA") != nullptr;
  const bool fld_ap = getenv("JAGC_NOFLDAP") == nullptr;   // access path, default
  void fld_invalidate(const MI& m) {
    if (m.op == "LABEL" || m.op == "ASM" || m.op == "jsr" || m.op == "SWTAB" || m.op == "RET") { fld_cache.clear(); return; }
    mi_uses_defs(m, F, iu_, id_);
    for (auto it = fld_cache.begin(); it != fld_cache.end();) {
      bool hit = false;
      for (int d : id_) if (d == it->first.b || d == it->second.r) hit = true;
      if (hit) it = fld_cache.erase(it);
      else ++it;
    }
    const Op& b = m.b;
    if (!b.is_mem() || read_only_op(m.op)) return;
    if (b.k == Op::PREDEC && b.r == SP) return;
    int ws = m.sz == 'b' ? 1 : m.sz == 'w' ? 2 : m.sz == 'l' ? 4 : 0;
    for (auto it = fld_cache.begin(); it != fld_cache.end();) {
      bool keep = false;
      if (ws && b.k == Op::IND && b.r == it->first.b)
        keep = b.v + ws <= it->first.off || it->first.off + it->first.sz <= b.v;
      else if (ws && fld_tbaa)
        keep = !may_alias(store_ty, it->second.ty);   // (strict aliasing rule; gcc still reloads in a similar test case)
      if (!keep && ws && fld_ap && store_lv && it->second.e) keep = !ap_may_alias(store_lv, it->second.e);
      if (!keep) it = fld_cache.erase(it);
      else ++it;
    }
  }
  static bool read_only_op(const std::string& op) {
    return op == "cmp" || op == "tst" || op == "btst" || op == "cmpm" || op == "pea" || op == "lea" || op == "chk";
  }
  // pointer value of a global variable in an address register, reused
  int cached_gptr(Node* p) {
    Obj* o = p->obj;
    if (auto lc = licm.find(o); lc != licm.end()) return lc->second;
    TypeP t = p->ty;
    if (!o || o->asm_reg.size() || in_reg(o) || slot.count(o) || argoff.count(o) || t->is_volatile || !is_ptr(t) ||
        unqual(t)->k == TY_ARRAY)
      return -1;
    Op mo = var_mem(o);
    if (mo.k != Op::ABS || mo.sym.empty()) return -1;
    auto it = ld_cache.find(mo.sym);
    if (it != ld_cache.end()) return it->second.r;
    int r = na();
    em("move", 'l', mo, Op::reg(r));
    ld_cache[mo.sym] = LdEnt{o, r};
    return r;
  }
  // load scalar global variables (char/short/int, not volatile) once per block, like the pointers
  int cached_gscalar(Obj* o, TypeP t) {
    if (!o || o->asm_reg.size() || in_reg(o) || slot.count(o) || argoff.count(o) || t->is_volatile ||
        !scalar_t(t) || is_ptr(t) || t64(t) || unqual(t)->k == TY_BOOL || getenv("JAGC_NOGSC"))
      return -1;
    Op mo = var_mem(o);
    if (mo.k != Op::ABS || mo.sym.empty() || mo.v) return -1;
    // first read in the block: memory operand, only note it (r = -1); from the second on into a register
    auto it = ld_cache.find(mo.sym);
    if (it != ld_cache.end() && it->second.r >= 0) return it->second.r;
    if (it == ld_cache.end()) {
      ld_cache[mo.sym] = LdEnt{o, -1};
      return -1;
    }
    int s = tsize(t);
    int r = nd(s);
    em("move", szc(s), mo, Op::reg(r));
    ld_cache[mo.sym] = LdEnt{o, r};
    return r;
  }
  // Reuse of scaled indices (array[i] several times in the same block): key variable (register),
  // element size, form; valid until the next write to the variable or the result, a label or asm
  struct IdxKey {
    const Obj* o;
    long long es;
    int form;
    bool operator<(const IdxKey& k) const {
      return o != k.o ? o < k.o : es != k.es ? es < k.es : form < k.form;
    }
  };
  std::map<IdxKey, int> idx_cache;
  // plus the address array+index*size for global arrays (hittype[i].x): key symbol and index
  std::map<std::pair<std::string, IdxKey>, int> adr_cache;
  std::vector<int> iu_, id_;
  void idx_invalidate(const MI& m) {
    if (m.op == "LABEL" || m.op == "ASM") { idx_cache.clear(); adr_cache.clear(); return; }
    mi_uses_defs(m, F, iu_, id_);
    for (auto it = idx_cache.begin(); it != idx_cache.end();) {
      int vr = vreg.count(it->first.o) ? vreg.at(it->first.o) : -1;
      bool hit = false;
      for (int d : id_) if (d == vr || d == it->second) hit = true;
      if (hit) it = idx_cache.erase(it);
      else ++it;
    }
    for (auto it = adr_cache.begin(); it != adr_cache.end();) {
      int vr = vreg.count(it->first.second.o) ? vreg.at(it->first.second.o) : -1;
      bool hit = false;
      for (int d : id_) if (d == vr || d == it->second) hit = true;
      if (hit) it = adr_cache.erase(it);
      else ++it;
    }
  }
  // key of an index expression (register variable directly or converted), otherwise false
  bool idx_key(Node* i, long long es, IdxKey& k) {
    if (i->k == N_VAR && in_reg(i->obj) && !vreg_hi.count(i->obj)) { k = IdxKey{i->obj, es, 0}; return true; }
    if (i->k == N_CAST && i->a->k == N_VAR && in_reg(i->a->obj) && !vreg_hi.count(i->a->obj) &&
        scalar_t(i->a->ty) && scalar_t(i->ty)) {
      k = IdxKey{i->a->obj, es, tsize(i->ty) * 16 + tsize(i->a->ty) * 2 + (tsigned(i->a->ty) ? 1 : 0)};
      return true;
    }
    return false;
  }
  std::string nl() { return ".L" + std::to_string(F.nlab++); }
  // Labels: at a forward label (jumps from before only, no backward jump) every reuse that holds on
  // all incoming paths is kept (fall-through and every jump already generated, state recorded at the jump).
  // Loop heads and goto labels (loop = true) clear everything. A backward jump to a forward label is an
  // internal error (checked in jump).
  struct XEnt { int r; bool w; std::vector<int> deps; bool mem; };
  // xidx (index by spelling, sector[s->sectnum]) passes forward labels like idx (a repeated
  // muls.w #40 behind if/else); JAGC_NOXIDXJ: clear at every label as before
  struct Snap {
    std::map<IdxKey, int> idx;
    std::map<std::pair<std::string, IdxKey>, int> adr;
    std::map<std::string, LdEnt> ld;
    std::map<FKey, FEnt> fld;
    std::map<std::string, XEnt> xidx;
  };
  std::map<std::string, Snap> jsnap;
  std::set<std::string> emitted_labels, loop_labels;
  template <class M>
  static void meet(M& a, const M& b) {
    for (auto it = a.begin(); it != a.end();) {
      auto j = b.find(it->first);
      if (j == b.end() || !same_ent(j->second, it->second)) it = a.erase(it);
      else ++it;
    }
  }
  static bool same_ent(int x, int y) { return x == y; }
  static bool same_ent(const LdEnt& x, const LdEnt& y) { return x.r == y.r && x.o == y.o; }
  static bool same_ent(const FEnt& x, const FEnt& y) { return x.r == y.r && x.ty == y.ty; }
  static bool same_ent(const XEnt& x, const XEnt& y) {
    return x.r == y.r && x.w == y.w && x.mem == y.mem && x.deps == y.deps;
  }
  Snap snap_now() {
    static const bool xj = getenv("JAGC_NOXIDXJ") == nullptr;
    return Snap{idx_cache, adr_cache, ld_cache, fld_cache, xj ? xidx_cache : std::map<std::string, XEnt>{}};
  }
  void note_jump(const std::string& l) {
    if (emitted_labels.count(l)) {
      if (!loop_labels.count(l)) fail("internal: backward branch to forward label " + l);
      return;
    }
    auto it = jsnap.find(l);
    if (it == jsnap.end()) jsnap[l] = snap_now();
    else {
      meet(it->second.idx, idx_cache);
      meet(it->second.adr, adr_cache);
      meet(it->second.ld, ld_cache);
      meet(it->second.fld, fld_cache);
      meet(it->second.xidx, xidx_cache);
    }
  }
  bool falls_through() const {
    for (size_t i = F.code.size(); i-- > 0;) {
      const MI& m = F.code[i];
      if (m.op == "LINE") continue;
      return !(m.op == "bra" || m.op == "RET" || m.op == "SWTAB");
    }
    return true;
  }
  void label(const std::string& l, bool loop = false) {
    Snap st;
    if (!loop) {
      bool ft = falls_through();
      auto it = jsnap.find(l);
      if (ft) {
        st = snap_now();
        if (it != jsnap.end()) { meet(st.idx, it->second.idx); meet(st.adr, it->second.adr); meet(st.ld, it->second.ld); meet(st.fld, it->second.fld); meet(st.xidx, it->second.xidx); }
      } else if (it != jsnap.end()) {
        st = it->second;
      }
    }
    MI m; m.op = "LABEL"; m.sym = l; m.push = push;
    push_mi(m);   // clears all reuse
    emitted_labels.insert(l);
    if (loop) loop_labels.insert(l);
    else {
      idx_cache = st.idx;
      adr_cache = st.adr;
      ld_cache = st.ld;
      fld_cache = st.fld;
      xidx_cache = st.xidx;
    }
  }
  void jump(const char* cc, const std::string& l) {
    MI m;
    m.op = std::string("b") + cc;
    m.sym = l;
    m.push = push;
    if (pend && arg_depth == 0) { flush_pop(); m.push = push; }
    note_jump(l);
    push_mi(m);
  }
  int nd(int w = 4) { return F.new_vreg(RC_D, w); }
  int na() { return F.new_vreg(RC_A, 4); }
  bool isA(int r) const { return is_phys(r) ? is_areg(r) : F.vi[r].rc == RC_A; }
  bool isAop(const Op& o) const { return o.k == Op::REG && isA(o.r); }
  bool isDop(const Op& o) const { return o.k == Op::REG && !isA(o.r); }

  void mov(int s, const Op& src, const Op& dst) {
    if (src.same(dst) && src.k == Op::REG) return;
    if (isAop(dst) && s == 1) fail("internal: byte in address register");
    if (isAop(src) && s == 1) {
      int t = nd();
      em("move", 'l', src, Op::reg(t));
      em("move", 'b', Op::reg(t), dst);
      return;
    }
    if (src.k == Op::IMM && dst.k == Op::REG && !isA(dst.r) && s == 4 && fits8(wrapv(src.v, 4, true))) {
      em("moveq", 'l', Op::imm(wrapv(src.v, 4, true)), dst);
      return;
    }
    if (src.k == Op::SYM_IMM && isAop(dst)) {
      em("lea", 'l', Op::abs(src.sym, src.v), dst);
      return;
    }
    // move.l #n,memory with small n != 0: moveq and move.l Dn (2 bytes shorter, 4 cycles faster)
    if (src.k == Op::IMM && s == 4 && dst.is_mem() && !dst.vol) {
      long long v = wrapv(src.v, 4, true);
      if (v && fits8(v)) {
        int t = nd();
        em("moveq", 'l', Op::imm(v), Op::reg(t));
        em("move", 'l', Op::reg(t), dst);
        return;
      }
    }
    em("move", szc(s), src, dst);
  }

  // value into a data register (a new one if own)
  int dreg(const V& v, int s, bool own = false) {
    if (v.o.k == Op::REG && !isA(v.o.r) && (!own || v.tmp)) return v.o.r;
    int r = nd(s);
    mov(s, v.o, Op::reg(r));
    return r;
  }
  // address register only for addressing (not modified): load a fixed address (e.g. sintable = (const int16_t *)
  // $100000) once per block
  int areg_addr(const V& v) {
    if (v.o.k == Op::IMM && !getenv("JAGC_NOIMMC")) {
      long long a = wrapv(v.o.v, 4, true);
      auto it = imm_cache.find(a);
      if (it != imm_cache.end()) return it->second;
      int r = na();
      em("move", fits16(a) ? 'w' : 'l', Op::imm(a), Op::reg(r));
      imm_cache[a] = r;
      return r;
    }
    return areg(v);
  }
  int areg(const V& v, bool own = false) {
    if (v.o.k == Op::REG && isA(v.o.r) && (!own || v.tmp)) return v.o.r;
    // symbol address used for reading only: lea once per block (JAGC_NOSYMC disables)
    bool sc = !own && v.o.k == Op::SYM_IMM && !getenv("JAGC_NOSYMC");
    if (sc)
      if (auto it = sym_cache.find({v.o.sym, v.o.v}); it != sym_cache.end()) return it->second;
    int r = na();
    if (sc) sym_cache[{v.o.sym, v.o.v}] = r;
    if (v.o.k == Op::SYM_IMM) em("lea", 'l', Op::abs(v.o.sym, v.o.v), Op::reg(r));
    else if (v.o.k == Op::IMM) em("move", fits16(wrapv(v.o.v, 4, true)) ? 'w' : 'l', Op::imm(wrapv(v.o.v, 4, true)), Op::reg(r));
    else em("move", 'l', v.o, Op::reg(r));
    return r;
  }
  // memory operand with an additional offset
  Op offset_op(const Op& o, long long d) {
    if (!d) return o;
    Op r = o;
    switch (o.k) {
      case Op::ABS: case Op::FRAME: case Op::ARG: case Op::PCREL: r.v += d; return r;
      case Op::IND:
        r.v += d;
        if (fits16(r.v)) return r;
        break;
      case Op::IDX:
        r.v += d;
        if (fits8(r.v)) return r;
        break;
      default: break;
    }
    // d8(An,Xn) with too large an offset (ps[p].field): the address once per block with lea (JAGC_NOLEAC)
    if (o.k == Op::IDX && !getenv("JAGC_NOLEAC")) {
      std::array<long long, 4> key{o.r, o.x, o.xw, o.v};
      if (auto it = lea_cache.find(key); it != lea_cache.end()) return Op::ind(it->second, d);
      int a = na();
      em("lea", 'l', o, Op::reg(a));
      lea_cache[key] = a;
      return Op::ind(a, d);
    }
    int a = na();
    em("lea", 'l', o, Op::reg(a));
    return Op::ind(a, d);
  }
  std::map<std::array<long long, 4>, int> lea_cache;   // (base, index, .w, offset) -> address register
  void lea_invalidate(const MI& m) {
    if (m.op == "LABEL" || m.op == "ASM") { lea_cache.clear(); return; }
    mi_uses_defs(m, F, iu_, id_);
    for (auto it = lea_cache.begin(); it != lea_cache.end();) {
      bool hit = false;
      for (int dd : id_)
        if (dd == it->first[0] || dd == it->first[1] || dd == it->second) hit = true;
      if (hit) it = lea_cache.erase(it);
      else ++it;
    }
  }
  // address of a memory operand as a value
  V address(const Op& m) {
    if (m.k == Op::ABS) return V{Op::symimm(m.sym, m.v)};
    if (m.k == Op::IND && m.v == 0) return V{Op::reg(m.r)};
    if (m.k == Op::POSTINC || m.k == Op::PREDEC) fail("internal: address of (An)+");
    int a = na();
    em("lea", 'l', m, Op::reg(a));
    return V{Op::reg(a), Op(), true};
  }

  // ---- Types
  long long esize(TypeP pt) {
    TypeP b = unqual(unqual(pt)->base);
    if (!b || b->k == TY_VOID || b->k == TY_FUNC) return 1;
    return b->size;
  }
  bool in_reg(const Obj* o) const { return vreg.count(o) > 0; }
  static bool scalar_t(TypeP t) {
    t = unqual(t);
    return is_integer(t) || t->k == TY_PTR || t->k == TY_ENUM;
  }

  // ---- Constant folding
  bool cfold(Node* e, long long& v) {
    switch (e->k) {
      case N_NUM: v = e->val; return true;
      case N_VAR: {
        auto c = cparam.find(e->obj);
        if (c == cparam.end()) return false;
        v = c->second;
        return true;
      }
      case N_CALL: {   // inlined function "return expression;" with constant arguments
        const Obj* ci = inl_callee(e);
        Node* r = ci ? ret_expr(ci) : nullptr;
        if (!r) return false;
        std::vector<long long> cv(e->list.size());
        for (size_t i = 0; i < e->list.size(); ++i) {
          TypeP pt = unqual(ci->params[i]->ty);
          if (is_ptr(pt) || !cfold(e->list[i], cv[i])) return false;
          cv[i] = wrapv(cv[i], tsize(pt), tsigned(pt));
        }
        std::vector<std::pair<const Obj*, std::optional<long long>>> sv;
        for (size_t i = 0; i < cv.size(); ++i) {
          auto o = cparam.find(ci->params[i]);
          sv.push_back({ci->params[i], o == cparam.end() ? std::nullopt : std::optional<long long>(o->second)});
          cparam[ci->params[i]] = cv[i];
        }
        bool ok = cfold(r, v);
        for (auto& x : sv) {
          if (x.second) cparam[x.first] = *x.second;
          else cparam.erase(x.first);
        }
        return ok;
      }
      case N_CAST: {
        long long x;
        if (!scalar_t(e->ty) || !cfold(e->a, x)) return false;
        if (!scalar_t(e->a->ty)) return false;
        if (unqual(e->ty)->k == TY_BOOL) { v = x != 0; return true; }
        v = wrapv(x, tsize(e->ty), tsigned(e->ty));
        return true;
      }
      case N_NEG: case N_BITNOT: case N_NOT: {
        long long x;
        if (!cfold(e->a, x)) return false;
        if (e->k == N_NOT) { v = !x; return true; }
        v = wrapv(e->k == N_NEG ? -x : ~x, tsize(e->ty), tsigned(e->ty));
        return true;
      }
      case N_ADD: case N_SUB: case N_MUL: case N_DIV: case N_MOD: case N_SHL: case N_SHR: case N_AND: case N_OR:
      case N_XOR: case N_EQ: case N_NE: case N_LT: case N_LE: case N_GT: case N_GE: {
        if (is_ptr(e->ty) || is_ptr(e->a->ty) || is_ptr(e->b->ty)) return false;
        long long a, b;
        if (!cfold(e->a, a) || !cfold(e->b, b)) return false;
        TypeP ot = e->a->ty;
        bool sg = tsigned(ot);
        int s = tsize(e->ty);
        unsigned long long ua = (unsigned long long)a, ub = (unsigned long long)b;
        if (!t64(ot)) {
          ua = (uint32_t)a;
          ub = (uint32_t)b;
        }
        switch (e->k) {
          case N_ADD: v = a + b; break;
          case N_SUB: v = a - b; break;
          case N_MUL: v = a * b; break;
          case N_DIV: if (!b) return false; v = sg ? a / b : (long long)(ua / ub); break;
          case N_MOD: if (!b) return false; v = sg ? a % b : (long long)(ua % ub); break;
          case N_SHL: v = (long long)(ua << (b & 63)); break;
          case N_SHR: v = sg ? a >> (b & 63) : (long long)(ua >> (b & 63)); break;
          case N_AND: v = a & b; break;
          case N_OR: v = a | b; break;
          case N_XOR: v = a ^ b; break;
          case N_EQ: v = a == b; return true;
          case N_NE: v = a != b; return true;
          case N_LT: v = sg ? a < b : ua < ub; return true;
          case N_LE: v = sg ? a <= b : ua <= ub; return true;
          case N_GT: v = sg ? a > b : ua > ub; return true;
          case N_GE: v = sg ? a >= b : ua >= ub; return true;
          default: return false;
        }
        v = wrapv(v, s, tsigned(e->ty));
        return true;
      }
      default: return false;
    }
  }

  // ---- Addresses
  Op var_mem(Obj* o) {
    if (cparam.count(o)) fail("internal: storage of constant parameter " + o->name);
    if (o->asm_reg.size()) fail("address of register variable '" + o->name + "' requested");
    if (in_reg(o)) fail("internal: register variable without storage " + o->name);
    auto s = slot.find(o);
    if (s != slot.end()) return Op::frame(s->second);
    auto a = argoff.find(o);
    if (a != argoff.end()) return Op::arg(a->second);
    g.referenced.insert(o);
    return Op::abs(g.name_of(o));
  }

  // memory at pointer p + d. acc: access size (for (An)+), stable: no self-modification
  Op mem_at(Node* p, long long d, int acc, bool stable) {
    cur_node = p;
    if (auto iv = ivmap.find(p); iv != ivmap.end() && fits16(d)) return Op::ind(iv->second, d);
    long long c;
    if (cfold(p, c)) {
      Op o;
      o.k = Op::ABS;
      o.v = wrapv(c + d, 4, false);
      return o;
    }
    switch (p->k) {
      case N_CAST:
        if (is_ptr(p->a->ty) || unqual(p->a->ty)->k == TY_ARRAY) return mem_at(p->a, d, 0, stable);
        // (T *)(integer + c): c as offset (*(int32_t *)(g_t[4] + 16) -> 16(An))
        if (Node* q = p->a; (q->k == N_ADD || q->k == N_SUB) && is_integer(unqual(q->ty)) && tsize(q->ty) == 4 &&
                            !getenv("JAGC_NOCASTDISP")) {
          long long c;
          Node* x = nullptr;
          if (cfold(q->b, c)) x = q->a;
          else if (q->k == N_ADD && cfold(q->a, c)) x = q->b;
          if (x && tsize(x->ty) == 4 && is_integer(unqual(x->ty))) {
            long long dd = d + (q->k == N_SUB ? -c : c);
            if (fits16(dd)) {
              int a = areg(expr(x));
              return Op::ind(a, dd);
            }
          }
        }
        break;
      case N_ADD: case N_SUB:
        if (is_ptr(p->a->ty) && !is_ptr(p->b->ty)) {
          long long es = esize(p->a->ty);
          if (cfold(p->b, c)) {
            c = wrapv(c, 4, true);
            return mem_at(p->a, d + (p->k == N_ADD ? c : -c) * es, 0, stable);
          }
          if (p->k == N_ADD && fits8(d)) {
            V base = expr(p->a);
            if (base.o.k == Op::SYM_IMM) {
              // array[i]: index times size into the address register, array address added; reused per block
              IdxKey key{};
              bool keyed = idx_key(p->b, es, key);
              std::pair<std::string, IdxKey> ak{base.o.sym + "+" + std::to_string(base.o.v), key};
              if (keyed) {
                auto it = adr_cache.find(ak);
                if (it != adr_cache.end()) return Op::ind(it->second, d);
              }
              if (auto lb = loop_base.find(base.o.sym + "+" + std::to_string(base.o.v)); lb != loop_base.end()) {
                bool w = false;
                int ix = scaled_index(p->b, es, true, &w);
                return Op::idx(lb->second, ix, d, w);
              }
              static const bool one = getenv("JAGC_LEA1") != nullptr;  // measured 315.6 k against 315.2 k, therefore only on request
              if (!getenv("JAGC_NOLEAIX") && (!keyed || (one && count_same_elem(p->a, key) <= 1))) {
                // without a state key (index from memory, e.g. sector[s->sectnum]); as gcc: array address with lea (once per block, sym_cache), access d8(An,Xn) instead of
                // movea.l ix,An + adda.l #array,An per element (20 cycles, 8 bytes)
                int bb = areg(base);
                bool w = false;
                int ix = scaled_index(p->b, es, true, &w);
                return Op::idx(bb, ix, d, w);
              }
              int ix = scaled_index(p->b, es, false);
              int a = na();
              em("move", 'l', Op::reg(ix), Op::reg(a));
              Op res = mem_index_abs(base.o, a, d);
              if (keyed) adr_cache[ak] = a;
              return res;
            }
            int b = areg_addr(base);
            bool w = false;
            int ix = scaled_index(p->b, es, true, &w);
            return Op::idx(b, ix, d, w);
          }
        }
        break;
      case N_ADDR:
        return offset_op(addr_of(p->a), d);
      case N_POSTINC: case N_PREDEC:
        if (!stable && d == 0 && p->a->k == N_VAR && in_reg(p->a->obj) && isA(vreg[p->a->obj]) &&
            esize(p->a->ty) == acc && acc > 0) {
          int r = vreg[p->a->obj];
          return p->k == N_POSTINC ? Op::postinc(r) : Op::predec(r);
        }
        break;
      default: break;
    }
    int a = p->k == N_VAR ? cached_gptr(p) : -1;
    if (a < 0) {
      V v = expr(p);
      if (v.o.k == Op::SYM_IMM) return Op::abs(v.o.sym, v.o.v + d);
      a = areg(v);
    }
    if (!fits16(d)) {
      int b = na();
      em("lea", 'l', Op::ind(a, 0), Op::reg(b));
      em("add", 'l', Op::imm(d), Op::reg(b));
      return Op::ind(b, 0);
    }
    return Op::ind(a, d);
  }
  Op mem_index_abs(const Op& sym, int a, long long d) {
    // a holds index*size: address = sym + a
    em("add", 'l', Op::symimm(sym.sym, sym.v), Op::reg(a));
    return Op::ind(a, d);
  }
  // index i * es into a register; w: may be a .w index (result in *w)
  // Index state by spelling for indices without a register variable (sector[s->sectnum] twice: one muls as gcc).
  // Valid per block until label, call, asm, a write to a register involved or to the result and, if the
  // expression reads memory, any memory write. JAGC_NOXIDX: off (measured 304.5 k against 306.4 k with gcse_mul).
  std::map<std::string, XEnt> xidx_cache;
  void xidx_deps(Node* n, std::vector<int>& d, bool& mem) {
    if (!n) return;
    if (n->k == N_VAR && n->obj) {
      if (in_reg(n->obj)) {
        d.push_back(vreg.at(n->obj));
        if (vreg_hi.count(n->obj)) d.push_back(vreg_hi.at(n->obj));
      } else if (!cparam.count(n->obj) && n->obj->asm_reg.empty()) mem = true;
    }
    if (n->k == N_DEREF || n->k == N_MEMBER) mem = true;
    for (Node* x : {n->a, n->b, n->c, n->d}) xidx_deps(x, d, mem);
  }
  void xidx_invalidate(const MI& m) {
    if (m.op == "LABEL" || m.op == "ASM" || m.op == "jsr" || m.op == "SWTAB" || m.op == "RET") { xidx_cache.clear(); return; }
    mi_uses_defs(m, F, iu_, id_);
    bool memw = m.b.is_mem() && !read_only_op(m.op) && !(m.b.k == Op::PREDEC && m.b.r == SP);
    for (auto it = xidx_cache.begin(); it != xidx_cache.end();) {
      bool hit = memw && it->second.mem;
      for (int d : id_) {
        if (d == it->second.r) hit = true;
        for (int x : it->second.deps) if (d == x) hit = true;
      }
      if (hit) it = xidx_cache.erase(it);
      else ++it;
    }
  }
  int scaled_index(Node* i, long long es, bool allow_w, bool* w = nullptr) {
    static const bool noxi = getenv("JAGC_NOXIDX") != nullptr;   // measured with gcse_mul
    long long c0;
    IdxKey k0{};
    if (noxi || cfold(i, c0) || idx_key(i, es, k0) || !rb_pure(i) || (i->k == N_VAR && in_reg(i->obj)))
      return scaled_index0(i, es, allow_w, w);
    std::string xk;
    node_sig(i, xk);
    xk += "|" + std::to_string(es) + (allow_w && w ? "w" : "l");
    if (auto it = xidx_cache.find(xk); it != xidx_cache.end()) {
      if (w) *w = it->second.w;
      return it->second.r;
    }
    bool ww = false;
    int r = scaled_index0(i, es, allow_w, w ? &ww : nullptr);
    if (w) *w = ww;
    XEnt e{r, ww, {}, false};
    xidx_deps(i, e.deps, e.mem);
    xidx_cache[xk] = e;
    return r;
  }
  int scaled_index0(Node* i, long long es, bool allow_w, bool* w = nullptr) {
    // (long)(short) x with es == 1: .w index without extension
    if (allow_w && w && es == 1 && i->k == N_CAST && tsize(i->a->ty) == 2 && tsigned(i->a->ty)) {
      V v = expr(i->a);
      *w = true;
      if (v.o.k == Op::REG) return v.o.r;
      return dreg(v, 2);
    }
    // ((int)(short) x >> k) * 2^m with m <= k: fits in 16 bits signed, so asr.w (and add.w) and a .w index
    // as gcc (expl_tab[pn >> 2], rs_mark[i >> 3]), instead of ext.l / asr.l / d8(An,Dn.l)
    static const bool noshw = getenv("JAGC_NOSHW") != nullptr;
    long long k_;
    int m_ = log2exact(es);
    Node* is_ = i;
    while (is_->k == N_CAST && is_->a && tsize(is_->ty) == 4 && is_integer(unqual(is_->ty)) &&
           tsize(is_->a->ty) == 4 && is_integer(unqual(is_->a->ty)))
      is_ = is_->a;
    if (!noshw && allow_w && w && m_ >= 0 && is_->k == N_SHR && tsize(is_->ty) == 4 && tsigned(is_->ty) &&
        cfold(is_->b, k_) && k_ >= 1 && k_ <= 15 && m_ <= k_ && is_->a->k == N_CAST && tsize(is_->a->ty) == 4 &&
        scalar_t(is_->a->a->ty) && !is_ptr(is_->a->a->ty) && tsize(is_->a->a->ty) == 2 && tsigned(is_->a->a->ty)) {
      V v = expr(is_->a->a);
      int r = nd(2);
      mov(2, v.o, Op::reg(r));
      shift_const(r, 2, (int)k_, "asr");
      for (int j = 0; j < m_; ++j) em("add", 'w', Op::reg(r), Op::reg(r));
      *w = true;
      return r;
    }
    // key for reuse: register variable directly or as an (int)(short/char) conversion
    IdxKey key{};
    bool keyed = idx_key(i, es, key);
    if (keyed && es != 1) {
      auto it = idx_cache.find(key);
      if (it != idx_cache.end()) return it->second;
    }
    int r;
    bool nsg;
    int ns = narrow_src(i, nsg);
    long long ec = wrapv(es, 4, true);
    // Default (JAGC_NOAIDX disables): (int)(short) x times 2 or 4 in the address register (as gcc movea.w + add.l): movea.w
    // sign-extends without ext.l, the copy into the address register for array + index is not needed
    static const bool aidx = getenv("JAGC_NOAIDX") == nullptr;   // default
    if (aidx && ns == 2 && nsg && (es == 2 || es == 4)) {
      V a = expr(i->a);
      r = na();
      em("move", 'w', a.o, Op::reg(r));
      for (long long k = 1; k < es; k <<= 1) em("add", 'l', Op::reg(r), Op::reg(r));
      if (keyed) idx_cache[key] = r;
      return r;
    }
    if (ns && (nsg || ns == 1) && short_mul_shift(ec)) {
      // Disabled by default (see short_mul_shift): index times 2^a +- 2^b by a shift sequence
      V a = expr(i->a);
      r = nd(4);
      mov(ns, a.o, Op::reg(r));
      if (ns == 1) {
        em("ext", 'w', Op(), Op::reg(r));
        if (!nsg) em("and", 'w', Op::imm(0xFF), Op::reg(r));
      }
      em("ext", 'l', Op(), Op::reg(r));
      mul_const(r, ec);
    } else if (ns && es != 1 && log2exact(ec < 0 ? -ec : ec) < 0 && ((nsg || ns == 1) ? fits16(ec) : (ec > 0 && ec <= 65535))) {
      // 16-bit index times constant: one muls.w/mulu.w (as gcc), instead of extending and __mulsi3
      V a = expr(i->a);
      r = nd(ns);
      mov(ns, a.o, Op::reg(r));
      if (ns == 1) {
        em("ext", 'w', Op(), Op::reg(r));
        if (!nsg) em("and", 'w', Op::imm(0xFF), Op::reg(r));
      }
      em(nsg || ns == 1 ? "muls" : "mulu", 'w', Op::imm(ec), Op::reg(r));
    } else {
      V v = expr(i);
      if (es == 1) {
        if (v.o.k == Op::REG) return v.o.r;
        return dreg(v, 4);
      }
      r = dreg(v, 4, true);
      mul_const(r, es);
    }
    if (keyed) idx_cache[key] = r;
    return r;
  }

  Op addr_of(Node* e, int acc = 0, bool stable = false) {
    cur_node = e;
    switch (e->k) {
      case N_VAR:
        if (unqual(e->ty)->k == TY_FUNC) { g.referenced.insert(e->obj); return Op::abs(g.name_of(e->obj)); }
        return var_mem(e->obj);
      case N_STR: return Op::abs(g.str_name(e->name));
      case N_DEREF: return mem_at(e->a, 0, acc, stable);
      case N_MEMBER: {
        Op b = addr_of(e->a, 0, true);
        return offset_op(b, e->mem->offset);
      }
      case N_COMPOUND_LIT: {
        Obj* o = e->obj;
        if (o->is_static || !o->is_local) { g.referenced.insert(o); return Op::abs(g.name_of(o)); }
        if (o->init) stmt(o->init, o);
        return var_mem(o);
      }
      case N_CALL: case N_ASSIGN: case N_COND: case N_STMTEXPR: case N_VA_ARG: {
        V v = expr(e);
        if (v.o.is_mem()) return v.o;
        if (v.o.k == Op::REG && is_blob(e->ty)) return Op::ind(v.o.r, 0);
        fail("cannot take the address of an expression");
      }
      case N_COMMA:
        expr(e->a, false);
        return addr_of(e->b, acc, stable);
      case N_CAST:
        return addr_of(e->a, acc, stable);
      default:
        fail("cannot take the address of node " + std::to_string(e->k));
    }
  }

  // location of an lvalue: register (register variable) or memory
  Op loc(Node* e, int acc = 0, bool stable = false) {
    if (e->k == N_VAR) {
      Obj* o = e->obj;
      if (o->asm_reg.size()) return Op::reg(phys_reg(o->asm_reg));
      if (in_reg(o)) return Op::reg(vreg[o]);
      auto c = cparam.find(o);
      if (c != cparam.end()) return Op::imm(c->second);
    }
    return addr_of(e, acc, stable);
  }
  int phys_reg(const std::string& n) {
    std::string s = n;
    if (!s.empty() && s[0] == '%') s = s.substr(1);
    if (s == "sp") return SP;
    if (s.size() == 2 && (s[0] == 'd' || s[0] == 'a') && s[1] >= '0' && s[1] <= '7')
      return (s[0] == 'a' ? 8 : 0) + (s[1] - '0');
    if (s == "fp") return A6;
    fail("unknown register '" + n + "'");
  }

  // ---- Conversions
  V widen(V v, int fs, int ts, bool sg) {
    if (v.o.k == Op::IMM) return V{Op::imm(wrapv(v.o.v, fs, sg))};
    if (sg) {
      int r;
      if (v.tmp && isDop(v.o)) r = v.o.r;
      else {
        r = nd(isAop(v.o) ? 4 : fs);
        if (isAop(v.o)) em("move", 'l', v.o, Op::reg(r));
        else em("move", szc(fs), v.o, Op::reg(r));
      }
      if (fs == 1) em("ext", 'w', Op(), Op::reg(r));
      if (ts == 4) em("ext", 'l', Op(), Op::reg(r));
      return V{Op::reg(r), Op(), true};
    }
    if (v.tmp && isDop(v.o)) {
      int r = v.o.r;
      em("and", szc(ts), Op::imm(fs == 1 ? 0xFF : 0xFFFF), Op::reg(r));
      return V{Op::reg(r), Op(), true};
    }
    int r = nd(ts);
    em("moveq", 'l', Op::imm(0), Op::reg(r));
    if (isAop(v.o)) {
      int t = nd();
      em("move", 'l', v.o, Op::reg(t));
      em("move", szc(fs), Op::reg(t), Op::reg(r));
    } else {
      em("move", szc(fs), v.o, Op::reg(r));
    }
    return V{Op::reg(r), Op(), true};
  }
  V narrow(V v, int fs, int ts) {
    switch (v.o.k) {
      case Op::IMM: return V{Op::imm(wrapv(v.o.v, ts, false))};
      case Op::REG:
        if (isA(v.o.r) && ts == 1) {
          int r = nd();
          em("move", 'l', v.o, Op::reg(r));
          return V{Op::reg(r), Op(), true};
        }
        return v;
      case Op::POSTINC: case Op::PREDEC: {
        int r = nd(fs);
        em("move", szc(fs), v.o, Op::reg(r));
        return V{Op::reg(r), Op(), true};
      }
      case Op::SYM_IMM: {
        int r = nd();
        em("move", 'l', v.o, Op::reg(r));
        return V{Op::reg(r), Op(), true};
      }
      default: {
        if (v.o.vol && v.o.is_mem()) {   // read volatile at full width (Tom register: a word read of B_CMD
          int r = nd(fs);                // never reports "done" on the console); narrow only in the register
          em("move", szc(fs), v.o, Op::reg(r));
          return V{Op::reg(r), Op(), true};
        }
        V n = v;
        n.o = offset_op(v.o, fs - ts);
        return n;
      }
    }
  }
  V to_bool(V v, TypeP from) {
    int s = tsize(from);
    if (t64(from)) {
      int t = nd();
      em("move", 'l', v.hi, Op::reg(t));
      em("or", 'l', v.o, Op::reg(t));
      int r = nd();
      em("sne", 'b', Op(), Op::reg(r));
      em("neg", 'b', Op(), Op::reg(r));
      return V{Op::reg(r), Op(), true};
    }
    if (v.o.k == Op::IMM) return V{Op::imm(v.o.v != 0)};
    test(v, s);
    int r = nd(1);
    em("sne", 'b', Op(), Op::reg(r));
    em("neg", 'b', Op(), Op::reg(r));
    return V{Op::reg(r), Op(), true};
  }
  V cast(V v, TypeP from, TypeP to) {
    TypeP tu = unqual(to), fu = unqual(from);
    if (tu->k == TY_VOID) return V{};
    if (tu->k == TY_BOOL && fu->k != TY_BOOL) return to_bool(v, from);
    if (is_blob(tu) || tu->k == TY_ARRAY) return v;
    if (fu->k == TY_ARRAY || fu->k == TY_FUNC) fail("internal: array without decay");
    bool f64 = t64(from), to64 = t64(to);
    if (f64 && to64) return v;
    int fs = tsize(from), ts = tsize(to);
    if (to64) {
      V w = fs < 4 ? widen(v, fs, 4, tsigned(from)) : v;
      int lo = dreg(w, 4, true), hi = nd();
      if (w.o.k == Op::IMM) {
        long long x = wrapv(w.o.v, 4, tsigned(from));
        mov(4, Op::imm(x >> 32 ? (x < 0 ? -1 : 0) : 0), Op::reg(hi));
        if (x < 0 && tsigned(from)) mov(4, Op::imm(-1), Op::reg(hi));
        return V{Op::reg(lo), Op::reg(hi), true};
      }
      if (tsigned(from)) {
        em("move", 'l', Op::reg(lo), Op::reg(hi));
        em("add", 'l', Op::reg(hi), Op::reg(hi));
        em("subx", 'l', Op::reg(hi), Op::reg(hi));
      } else {
        em("moveq", 'l', Op::imm(0), Op::reg(hi));
      }
      return V{Op::reg(lo), Op::reg(hi), true};
    }
    if (f64) {
      V n{v.o, Op(), v.tmp};
      return ts < 4 ? narrow(n, 4, ts) : n;
    }
    if (ts == fs) return v;
    if (ts < fs) return narrow(v, fs, ts);
    return widen(v, fs, ts, tsigned(from));
  }

  // ---- Tests and comparisons
  void test(const V& v, int s) {
    if (isAop(v.o)) { em("cmp", 'w', Op::imm(0), v.o); return; }
    if (v.o.k == Op::SYM_IMM || v.o.k == Op::IMM) {
      int r = dreg(v, s);
      em("tst", szc(s), Op(), Op::reg(r));
      return;
    }
    em("tst", szc(s), Op(), v.o);
  }
  static const char* cc_of(NK k, bool sg) {
    switch (k) {
      case N_EQ: return "eq";
      case N_NE: return "ne";
      case N_LT: return sg ? "lt" : "cs";
      case N_LE: return sg ? "le" : "ls";
      case N_GT: return sg ? "gt" : "hi";
      case N_GE: return sg ? "ge" : "cc";
      default: return "ra";
    }
  }
  static std::string cc_inv(const std::string& c) {
    static const std::map<std::string, std::string> m = {
        {"eq", "ne"}, {"ne", "eq"}, {"lt", "ge"}, {"ge", "lt"}, {"le", "gt"}, {"gt", "le"},
        {"cs", "cc"}, {"cc", "cs"}, {"ls", "hi"}, {"hi", "ls"}, {"mi", "pl"}, {"pl", "mi"}};
    return m.at(c);
  }
  static std::string cc_swap(const std::string& c) {  // a op b == b op' a
    static const std::map<std::string, std::string> m = {
        {"eq", "eq"}, {"ne", "ne"}, {"lt", "gt"}, {"gt", "lt"}, {"le", "ge"}, {"ge", "le"},
        {"cs", "hi"}, {"hi", "cs"}, {"ls", "cc"}, {"cc", "ls"}};
    return m.at(c);
  }
  // emit comparison; result: the condition under which a OP b is true
  // constant c lies in the value range of an s-byte type (sign sg)?
  static bool in_range(long long c, int s, bool sg) {
    long long lo = sg ? -(1ll << (s * 8 - 1)) : 0, hi = sg ? (1ll << (s * 8 - 1)) - 1 : (1ll << (s * 8)) - 1;
    return c >= lo && c <= hi;
  }
  std::string compare(Node* e) {
    TypeP ot = e->a->ty;
    int s = tsize(ot);
    bool sg = tsigned(ot);
    // narrow comparison: (int)(T)x against a constant in the range of T or against (int)(T)y: cmp.w/cmp.b as gcc,
    // instead of extending both sides to 32 bits (the sign of T decides the branch condition)
    Node *xa = e->a, *xb = e->b;
    if (s == 4 && !is_ptr(ot)) {
      bool sx = false, sy = false;
      long long c;
      int nx = narrow_src(xa, sx), ny = narrow_src(xb, sy);
      // (unsigned)(short)x < c would be wrong as a narrow signed compare: only ==/!=, same sign or T without
      bool eqne = e->k == N_EQ || e->k == N_NE;
      if (nx && !(eqne || !sx || sg)) nx = 0;
      if (ny && !(eqne || !sy || sg)) ny = 0;
      if (nx && cfold(xb, c) && in_range(wrapv(c, 4, sg), nx, sx)) {
        s = nx; sg = sx; xa = xa->a;
      } else if (ny && cfold(xa, c) && in_range(wrapv(c, 4, sg), ny, sy)) {
        s = ny; sg = sy; xb = xb->a;
      } else if (nx && ny && nx == ny && sx == sy) {
        s = nx; sg = sx; xa = xa->a; xb = xb->a;
      }
    }
    std::string cc = cc_of(e->k, sg);
    V a = expr(xa), b = expr(xb);
    if (a.o.k == Op::IMM && b.o.k != Op::IMM) { std::swap(a, b); cc = cc_swap(cc); }
    if (b.o.k == Op::IMM) {
      long long bv = wrapv(b.o.v, s, sg);
      // unsigned against 0: x > 0 is x != 0, x <= 0 is x == 0 (a test like if (p->hard_landing > 0)
      // gave move.b; cmp.b #0; bls instead of tst.b; beq)
      if (bv == 0 && !getenv("JAGC_NOUCMP0")) {
        if (cc == "hi") cc = "ne";
        else if (cc == "ls") cc = "eq";
      }
      if (bv == 0 && (cc == "eq" || cc == "ne" || cc == "lt" || cc == "ge" || cc == "gt" || cc == "le")) {
        if (a.o.k == Op::IMM) { int r = dreg(a, s); a = V{Op::reg(r)}; }
        test(a, s);
        return cc;
      }
      if (isAop(a.o)) {
        em("cmp", fits16(wrapv(bv, 4, true)) ? 'w' : 'l', Op::imm(wrapv(bv, 4, true)), a.o);
        return cc;
      }
      if (a.o.k == Op::IMM || a.o.k == Op::SYM_IMM) a = V{Op::reg(dreg(a, s))};
      if (s == 4 && isDop(a.o) && fits8(bv)) {
        // cmp.l #n,Dn with small n: moveq into a helper register, cmp.l Dm,Dn (4 instead of 6 bytes, as gcc)
        int t = nd();
        em("moveq", 'l', Op::imm(bv), Op::reg(t));
        em("cmp", 'l', Op::reg(t), a.o);
        return cc;
      }
      em("cmp", szc(s), Op::imm(bv), a.o);
      return cc;
    }
    if (b.o.k == Op::SYM_IMM) {
      if (a.o.k != Op::REG) a = V{Op::reg(dreg(a, s))};
      em("cmp", 'l', b.o, a.o);
      return cc;
    }
    if (a.o.k != Op::REG) {
      if (b.o.k == Op::REG && !(isA(b.o.r) && s == 1)) { std::swap(a, b); cc = cc_swap(cc); }
      else if (a.o.k == Op::POSTINC && b.o.k == Op::POSTINC && s != 1) {
        em("cmpm", szc(s), b.o, a.o);
        return cc;
      } else a = V{Op::reg(dreg(a, s))};
    }
    if (isA(a.o.r) && s == 1) a = V{Op::reg(dreg(a, s))};
    if (isAop(b.o) && s == 1) b = V{Op::reg(dreg(b, s))};
    em("cmp", szc(s), b.o, a.o);
    return cc;
  }
  // 64-bit comparison with a jump
  void branch64(Node* e, bool jt, const std::string& L) {
    bool sg = tsigned(e->a->ty);
    V a = expr(e->a), b = expr(e->b);
    int ahi = dreg(V{a.hi}, 4), alo = dreg(V{a.o}, 4);
    Op bhi = b.hi, blo = b.o;
    std::string skip = nl();
    NK k = e->k;
    if (!jt) {
      static const std::map<NK, NK> inv = {{N_EQ, N_NE}, {N_NE, N_EQ}, {N_LT, N_GE}, {N_GE, N_LT}, {N_LE, N_GT}, {N_GT, N_LE}};
      k = inv.at(k);
    }
    em("cmp", 'l', bhi, Op::reg(ahi));
    switch (k) {
      case N_EQ:
        jump("ne", skip);
        em("cmp", 'l', blo, Op::reg(alo));
        jump("eq", L);
        break;
      case N_NE:
        jump("ne", L);
        em("cmp", 'l', blo, Op::reg(alo));
        jump("ne", L);
        break;
      default: {
        // the high word decides with sign, otherwise the low word without
        std::string hs = cc_of(k, sg), ls = cc_of(k, false);
        std::string strict = cc_of(k == N_LE ? N_LT : k == N_GE ? N_GT : k, sg);
        jump(strict.c_str(), L);
        jump("ne", skip);
        em("cmp", 'l', blo, Op::reg(alo));
        jump(ls.c_str(), L);
        (void)hs;
      }
    }
    label(skip);
  }

  // jump to L if e == jt
  // Test a single bit (as gcc): x & 2^k -> btst #k (register or the byte in memory), (y >> s) & 1 -> btst Ds,Dy.
  // Saves and.l #m (16 cycles) with the load/shift. Not for volatile (btst reads only one byte).
  bool bit_branch(Node* e, bool jt, const std::string& L) {
    if (getenv("JAGC_NOBTST")) return false;
    if (e->k != N_AND || !is_integer(unqual(e->ty)) || t64(e->ty)) return false;
    long long m;
    Node* x;
    if (cfold(e->b, m)) x = e->a;
    else if (cfold(e->a, m)) x = e->b;
    else return false;
    int es = tsize(e->ty);
    unsigned long long um = (unsigned long long)m & (es >= 4 ? 0xFFFFFFFFull : (1ull << (8 * es)) - 1);
    int k = log2exact(um);
    if (k < 0 || k > 31) return false;
    // (y >> s) & 1 with variable s: btst Ds,Dy (bit number mod 32), y as a 32-bit value
    if (k == 0 && x->k == N_SHR && tsize(x->ty) == 4 && !t64(x->ty)) {
      long long sc;
      if (!cfold(x->b, sc)) {
        V y = expr(x->a);
        int ry = dreg(y, 4);
        V sv = expr(x->b);
        int rs = dreg(sv, 4);
        em("btst", 'l', Op::reg(rs), Op::reg(ry));
        jump(jt ? "ne" : "eq", L);
        return true;
      }
      if (sc >= 0 && sc < 32) { k = (int)sc; x = x->a; }
      else return false;
    }
    // leave out widening conversions as long as the bit lies in the narrower value
    while (x->k == N_CAST && is_integer(unqual(x->ty)) && x->a && is_integer(unqual(x->a->ty)) && !t64(x->a->ty) &&
           tsize(x->ty) >= tsize(x->a->ty) && k < 8 * tsize(x->a->ty))
      x = x->a;
    int xs = tsize(x->ty);
    if (xs < 1 || xs > 4 || k >= 8 * xs || x->ty->is_volatile) return false;
    V v = expr(x);
    if (v.o.vol) return false;   // (not too late for side effects: expr does not read volatile beforehand)
    if (v.o.is_mem() && v.o.k != Op::POSTINC && v.o.k != Op::PREDEC) {
      Op b = offset_op(v.o, xs - 1 - k / 8);
      em("btst", 'b', Op::imm(k % 8), b);
    } else if (v.o.k == Op::REG && !isA(v.o.r)) {
      em("btst", 'l', Op::imm(k), v.o);
    } else {
      int r = dreg(v, xs < 4 ? 4 : xs);
      if (v.o.k == Op::POSTINC || v.o.k == Op::PREDEC || isAop(v.o) || v.o.k == Op::IMM || v.o.k == Op::SYM_IMM) {}
      em("btst", 'l', Op::imm(k), Op::reg(r));
    }
    jump(jt ? "ne" : "eq", L);
    return true;
  }
  // a & b as a condition with two equally narrow operands ((int)uchar & (int)uchar): and.b/and.w in the narrow
  // width is enough (extended upper bits are only set if the top narrow bit is set).
  bool narrow_and_branch(Node* e, bool jt, const std::string& L) {
    if (getenv("JAGC_NONAND") || e->k != N_AND || t64(e->ty)) return false;
    auto strip = [](Node* x) {
      while (x->k == N_CAST && x->a && is_integer(unqual(x->ty)) && is_integer(unqual(x->a->ty)) && !t64(x->a->ty) &&
             tsize(x->a->ty) <= tsize(x->ty))
        x = x->a;
      return x;
    };
    Node* a = strip(e->a);
    Node* b = strip(e->b);
    long long c;
    if (cfold(a, c) || cfold(b, c)) return false;   // constant: bit_branch / mask
    int s = tsize(a->ty);
    if (s >= 4 || s != tsize(b->ty) || a->ty->is_volatile || b->ty->is_volatile) return false;
    V x = expr(a);
    int r = dreg(x, s, true);
    V y = expr(b);
    if (y.o.k == Op::REG && isA(y.o.r)) { int t = nd(s); mov(s, y.o, Op::reg(t)); y = V{Op::reg(t)}; }
    em("and", szc(s), y.o, Op::reg(r));
    jump(jt ? "ne" : "eq", L);
    return true;
  }
  // Range check as gcc: X >= a && X <= b (or X < a || X > b) with the same side-effect-free X as
  // move X,Dn / sub #a,Dn / cmp #(b-a),Dn / bls (bhi): read X once, one branch instead of two compares with
  // a memory access each and two branches. At the width of X (short field: .w); the bounds must fit there.
  static bool rb_pure(Node* n) {
    if (!n) return true;
    switch (n->k) {
      case N_CALL: case N_ASSIGN: case N_OPASSIGN: case N_PREINC: case N_PREDEC: case N_POSTINC: case N_POSTDEC:
      case N_COMMA: case N_STMTEXPR: case N_VA_ARG: case N_COND: case N_LOGAND: case N_LOGOR:
        return false;
      // Placeholder of the old value in "x op= y" (fake.k = N_NOP, value from pre_val): its spelling does not name
      // x. Counted as pure, the expression state found for "day *= i" the entry of "dax *= i" and
      // wrote dax * i to day (a wrong-code bug in a large C game).
      case N_NOP:
        return false;
      default: break;
    }
    if (n->ty && n->ty->is_volatile) return false;
    if (n->k == N_VAR && n->obj && n->obj->ty && n->obj->ty->is_volatile) return false;
    if (n->k == N_MEMBER && n->mem && n->mem->bit_width >= 0) return false;
    for (Node* x : {n->a, n->b, n->c, n->d})
      if (!rb_pure(x)) return false;
    return n->list.empty();
  }
  // Copy the loop condition before the loop (gcc "loop header copying"): instead of "bra test" at entry,
  // test the condition once, inverted (about 12 100 entry jumps in a large C game's play section, about 10 cycles each).
  // Only small conditions without side effects (at most 12 nodes). JAGC_NOLOOPCH: off.
  static int node_count(Node* n) {
    if (!n) return 0;
    int k = 1;
    for (Node* x : {n->a, n->b, n->c, n->d}) k += node_count(x);
    for (Node* x : n->list) k += node_count(x);
    return k;
  }
  static bool cond_pure(Node* n) {
    if (!n) return true;
    if (n->k == N_LOGAND || n->k == N_LOGOR || n->k == N_COND) {
      for (Node* x : {n->a, n->b, n->c, n->d}) if (!cond_pure(x)) return false;
      return n->list.empty() && !(n->ty && n->ty->is_volatile);
    }
    if (n->k == N_CALL || n->k == N_ASSIGN || n->k == N_OPASSIGN || n->k == N_PREINC || n->k == N_PREDEC ||
        n->k == N_POSTINC || n->k == N_POSTDEC || n->k == N_COMMA || n->k == N_STMTEXPR || n->k == N_VA_ARG)
      return false;
    if (n->ty && (n->ty->is_volatile || unqual(n->ty)->is_volatile)) return false;
    if (n->k == N_VAR && n->obj && n->obj->ty && (n->obj->ty->is_volatile || unqual(n->obj->ty)->is_volatile)) return false;
    for (Node* x : {n->a, n->b, n->c, n->d}) if (!cond_pure(x)) return false;
    return n->list.empty();
  }
  // Condition certainly true at entry (for (k = A; k < N; ...) with fixed A, N): then the old form with
  // an entry jump, because form_dbra (ra.cpp) recognizes counting loops only by it and then removes it (a copy
  // of 8 longwords, 5 instead of 2 instructions per iteration after loop header copying)
  bool entry_true(Node* s) {
    Node* c = s->a;
    if (!c || c->k < N_LT || c->k > N_GE) return false;
    Node* v = c->a;
    while (v && v->k == N_CAST) v = v->a;
    long long n, a;
    if (!v || v->k != N_VAR || !v->obj || !cfold(c->b, n) || !is_integer(unqual(v->obj->ty))) return false;
    bool got = false;
    if (s->d && s->d->k == N_DECL && s->d->obj == v->obj && s->d->obj->init) got = cfold(s->d->obj->init, a);
    for (Node* x : s->d ? s->d->list : std::vector<Node*>{})
      if (x && x->k == N_DECL && x->obj == v->obj && x->obj->init) got = cfold(x->obj->init, a);
    if (!got && s->d) got = iv_init_const(s->d, v->obj, a);
    if (!got) return false;
    switch (c->k) {
      case N_LT: return a < n;
      case N_LE: return a <= n;
      case N_GT: return a > n;
      case N_GE: return a >= n;
      default: return false;
    }
  }
  static bool loop_hdr_copy(Node* c) {
    static const bool off = getenv("JAGC_NOLOOPCH") != nullptr;
    return !off && c && cond_pure(c) && node_count(c) <= 12;
  }
  // comparison X op c in the form (X, k) with X on the left; false if neither side is a constant
  bool rb_side(Node* e, Node*& x, NK& k, long long& c) {
    if (e->k < N_LT || e->k > N_GE || t64(e->a->ty) || is_ptr(e->a->ty) || !is_integer(unqual(e->a->ty)))
      return false;
    k = e->k;
    if (cfold(e->b, c)) x = e->a;
    else if (cfold(e->a, c)) {
      x = e->b;
      k = k == N_LT ? N_GT : k == N_GT ? N_LT : k == N_LE ? N_GE : N_LE;
    } else return false;
    return true;
  }
  bool range_branch(Node* e, bool jt, const std::string& L) {
    static const bool off = getenv("JAGC_NORANGE") != nullptr;
    if (off || (e->k != N_LOGAND && e->k != N_LOGOR)) return false;
    Node *xa, *xb;
    NK ka, kb;
    long long ca, cb;
    if (!rb_side(e->a, xa, ka, ca) || !rb_side(e->b, xb, kb, cb)) return false;
    if (tsize(e->a->ty) != 4 || tsize(e->b->ty) != 4 || tsigned(e->a->ty) != tsigned(e->b->ty)) return false;
    bool csg = tsigned(e->a->ty);
    std::string sa, sb;
    node_sig(xa, sa);
    node_sig(xb, sb);
    if (sa != sb || !rb_pure(xa)) return false;
    ca = wrapv(ca, 4, csg);
    cb = wrapv(cb, 4, csg);
    // lower bound lo and upper bound hi of the range (for || the range in which no jump is taken)
    bool land = e->k == N_LOGAND;
    long long lo = 0, hi = 0;
    bool hlo = false, hhi = false;
    for (int i = 0; i < 2; ++i) {
      NK k = i ? kb : ka;
      long long c = i ? cb : ca;
      if (!land) k = k == N_LT ? N_GE : k == N_LE ? N_GT : k == N_GT ? N_LE : N_LT;   // opposite
      if (k == N_GE) { if (hlo) return false; lo = c; hlo = true; }
      else if (k == N_GT) { if (hlo) return false; lo = c + 1; hlo = true; }
      else if (k == N_LE) { if (hhi) return false; hi = c; hhi = true; }
      else { if (hhi) return false; hi = c - 1; hhi = true; }
    }
    if (!hlo || !hhi || lo > hi) return false;
    // width and value range of X
    int w = 4;
    bool xsg = csg;
    Node* x = xa;
    bool nsg = false;
    if (int nw = narrow_src(xa, nsg)) {
      if (!csg && nsg) return false;   // (unsigned)(short)x: range not contiguous
      w = nw; xsg = nsg; x = xa->a;
    }
    long long mn = xsg ? -(1ll << (w * 8 - 1)) : 0, mx = xsg ? (1ll << (w * 8 - 1)) - 1 : (1ll << (w * 8)) - 1;
    if (!csg && w == 4) { mn = 0; mx = 0xFFFFFFFFll; lo &= 0xFFFFFFFFll; hi &= 0xFFFFFFFFll; if (lo > hi) return false; }
    if (lo < mn || hi > mx) return false;
    cur_node = e;
    V v = expr(x);
    int t = nd(w);
    em("move", szc(w), v.o, Op::reg(t));
    if (lo != 0) em("sub", szc(w), Op::imm(wrapv(lo, w, true)), Op::reg(t));
    em("cmp", szc(w), Op::imm(wrapv(hi - lo, w, true)), Op::reg(t));
    bool in = land ? jt : !jt;   // jump if X lies in the range
    jump(in ? "ls" : "hi", L);
    return true;
  }
  void branch(Node* e, bool jt, const std::string& L) {
    cur_node = e;
    long long c;
    if (cfold(e, c)) {
      if ((c != 0) == jt) jump("ra", L);
      return;
    }
    if (e->k == N_CALL)
      if (const Obj* ci = inl_callee(e))
        if (Node* r = ret_expr(ci)) {
          InlFrame fr = inl_enter(e, ci);
          branch(r, jt, L);
          inl_leave(fr, e);
          return;
        } else if (unqual(unqual(ci->ty)->base)->k != TY_VOID) {
          InlFrame fr = inl_enter(e, ci);
          InlCtx c{nl(), -1, 0, true, jt, L};
          inl.push_back(c);
          stmt(ci->body);
          label(c.exit);
          inl.pop_back();
          inl_leave(fr, e);
          return;
        }
    if (bit_branch(e, jt, L)) return;
    if (narrow_and_branch(e, jt, L)) return;
    if (range_branch(e, jt, L)) return;
    switch (e->k) {
      case N_LOGAND:
        if (jt) {
          std::string skip = nl();
          branch(e->a, false, skip);
          branch(e->b, true, L);
          label(skip);
        } else {
          branch(e->a, false, L);
          branch(e->b, false, L);
        }
        return;
      case N_LOGOR:
        if (jt) {
          branch(e->a, true, L);
          branch(e->b, true, L);
        } else {
          std::string skip = nl();
          branch(e->a, true, skip);
          branch(e->b, false, L);
          label(skip);
        }
        return;
      case N_NOT: branch(e->a, !jt, L); return;
      case N_COMMA: expr(e->a, false); branch(e->b, jt, L); return;
      case N_EQ: case N_NE: case N_LT: case N_LE: case N_GT: case N_GE: {
        if (t64(e->a->ty)) { branch64(e, jt, L); return; }
        if (e->k == N_EQ || e->k == N_NE) {
          long long z;
          Node* o = cfold(e->b, z) && z == 0 ? e->a : cfold(e->a, z) && z == 0 ? e->b : nullptr;
          while (o && o->k == N_CAST && is_integer(unqual(o->ty)) && o->a && is_integer(unqual(o->a->ty)) &&
                 tsize(o->ty) >= tsize(o->a->ty))
            o = o->a;
          if (o && bit_branch(o, e->k == N_NE ? jt : !jt, L)) return;
          if (o && narrow_and_branch(o, e->k == N_NE ? jt : !jt, L)) return;
        }
        std::string cc = compare(e);
        jump((jt ? cc : cc_inv(cc)).c_str(), L);
        return;
      }
      case N_CAST:
        if (scalar_t(e->ty) && scalar_t(e->a->ty) && !t64(e->a->ty) && tsize(e->ty) >= tsize(e->a->ty)) {
          branch(e->a, jt, L);
          return;
        }
        break;
      default: break;
    }
    if (t64(e->ty)) {
      V v = expr(e);
      int t = nd();
      em("move", 'l', v.hi, Op::reg(t));
      em("or", 'l', v.o, Op::reg(t));
      jump(jt ? "ne" : "eq", L);
      return;
    }
    V v = expr(e);
    if (v.o.k == Op::SYM_IMM) { if (jt) jump("ra", L); return; }
    test(v, tsize(e->ty));
    jump(jt ? "ne" : "eq", L);
  }

  // ---- Arithmetic
  // r *= c (data register, 32 bit)
  void mul_const(int r, long long c) {
    c = wrapv(c, 4, true);
    if (c == 1) return;
    if (c == 0) { em("moveq", 'l', Op::imm(0), Op::reg(r)); return; }
    if (c == -1) { em("neg", 'l', Op(), Op::reg(r)); return; }
    bool neg = c < 0;
    unsigned long long u = neg ? -(unsigned long long)c : c;
    int k = log2exact(u);
    if (k >= 0) {
      shift_const(r, 4, k, "lsl");
      if (neg) em("neg", 'l', Op(), Op::reg(r));
      return;
    }
    // 2^a + 2^b and 2^a - 2^b
    for (int a = 1; a < 31; ++a)
      for (int b = 0; b < a; ++b) {
        unsigned long long pa = 1ull << a, pb = 1ull << b;
        if (pa + pb == u || pa - pb == u) {
          int t = nd();
          if (b) shift_const(r, 4, b, "lsl");
          em("move", 'l', Op::reg(r), Op::reg(t));
          shift_const(r, 4, a - b, "lsl");
          em(pa + pb == u ? "add" : "sub", 'l', Op::reg(t), Op::reg(r));
          if (neg) em("neg", 'l', Op(), Op::reg(r));
          return;
        }
      }
    // up to four set bits: shifts and adds (gcc does the same)
    if (__builtin_popcountll(u) <= 4) {
      int b0 = __builtin_ctzll(u);
      if (b0) shift_const(r, 4, b0, "lsl");
      int t = nd();
      em("move", 'l', Op::reg(r), Op::reg(t));
      int prev = b0;
      unsigned long long rest = u & ~(1ull << b0);
      while (rest) {
        int b = __builtin_ctzll(rest);
        rest &= rest - 1;
        shift_const(t, 4, b - prev, "lsl");
        em("add", 'l', Op::reg(t), Op::reg(r));
        prev = b;
      }
      if (neg) em("neg", 'l', Op(), Op::reg(r));
      return;
    }
    libcall2("__mulsi3", r, Op::imm(c), r);
  }
  // shift by a constant
  void shift_const(int r, int s, int n, const char* op) {
    int bits = s * 8;
    if (n <= 0) return;
    if (n >= bits) {
      if (!strcmp(op, "asr")) n = bits - 1;
      else { em("moveq", 'l', Op::imm(0), Op::reg(r)); return; }
    }
    if (s == 4 && n == 16) {
      if (!strcmp(op, "lsl")) { em("swap", 0, Op(), Op::reg(r)); em("clr", 'w', Op(), Op::reg(r)); return; }
      if (!strcmp(op, "lsr")) { em("clr", 'w', Op(), Op::reg(r)); em("swap", 0, Op(), Op::reg(r)); return; }
      em("swap", 0, Op(), Op::reg(r));
      em("ext", 'l', Op(), Op::reg(r));
      return;
    }
    if (s == 4 && n > 16 && n - 16 <= 8) {
      shift_const(r, 4, 16, op);
      em(op, 'l', Op::imm(n - 16), Op::reg(r));
      return;
    }
    if (n == 1 && !strcmp(op, "lsl")) { em("add", szc(s), Op::reg(r), Op::reg(r)); return; }   // 4/8 instead of 8/10 cycles
    if (n <= 8) { em(op, szc(s), Op::imm(n), Op::reg(r)); return; }
    if (n <= 16 && !strcmp(op, "lsl") && n == 9) {
      em(op, szc(s), Op::imm(8), Op::reg(r));
      em(op, szc(s), Op::imm(1), Op::reg(r));
      return;
    }
    int c = nd();
    em("moveq", 'l', Op::imm(n), Op::reg(c));
    em(op, szc(s), Op::reg(c), Op::reg(r));
  }
  // library call f(a, b) -> d0, result to dst (data register)
  void libcall2(const char* f, int a, const Op& b, int dst) {
    push_val(V{b}, 4, true);
    push_val(V{Op::reg(a)}, 4, true);
    call_sym(f, {});
    pop(8);
    em("move", 'l', Op::reg(D0), Op::reg(dst));
  }
  void push_val(const V& v, int s, bool sg) {
    if (v.o.k == Op::SYM_IMM) {
      em("pea", 'l', Op::abs(v.o.sym, v.o.v));
    } else if (v.o.k == Op::IMM) {
      long long x = wrapv(v.o.v, s, sg);
      x = wrapv(x, 4, true);
      if (fits16(x)) {
        Op m;
        m.k = Op::ABS;
        m.v = x;
        m.sym = "";
        em("pea", 'w', m);
      } else {
        em("move", 'l', Op::imm(x), Op::predec(SP));
      }
    } else if (s == 2 && sg && !(v.o.k == Op::REG && !isA(v.o.r) && v.tmp)) {
      // short argument: movea.w sign-extends by itself (as gcc), saves the ext.l
      int a = na();
      em("move", 'w', v.o, Op::reg(a));
      em("move", 'l', Op::reg(a), Op::predec(SP));
    } else if (s < 4) {
      V w = widen(v, s, 4, sg);
      em("move", 'l', w.o, Op::predec(SP));
    } else {
      em("move", 'l', v.o, Op::predec(SP));
    }
    push += 4;
  }
  // Clean up arguments after a call later (as gcc): several calls of a block share one
  // addq/lea; at the latest before a jump, label, asm, return or at 64 bytes
  // Inside the argument list of an outer call (arg_depth > 0) its arguments lie above the
  // deferred area: an inner call then cleans up only its own at once, and jumps/labels
  // do not clear the area (all paths there have the same depth)
  int pend = 0, arg_depth = 0;
  void pop(int n) {
    if (!n) return;
    if (arg_depth > 0) {
      push -= n;
      if (n <= 8) em("addq", 'l', Op::imm(n), Op::reg(SP));
      else em("lea", 'l', Op::ind(SP, n), Op::reg(SP));
      return;
    }
    pend += n;
    if (pend >= 64) flush_pop();
  }
  void flush_pop() {
    int n = pend;
    if (!n) return;
    pend = 0;
    push -= n;
    if (n <= 8) em("addq", 'l', Op::imm(n), Op::reg(SP));
    else em("lea", 'l', Op::ind(SP, n), Op::reg(SP));
  }
  void call_sym(const std::string& f, std::vector<int> uses, const Obj* callee = nullptr) {
    jsr_known = callee ? g.modref.count(callee) && !g.modref.at(callee).all : pure_helper(f);
    jsr_callee = callee;
    MI m;
    m.op = "jsr";
    m.a = Op::abs(f);
    m.push = push;
    m.xuse = uses;
    m.xdef = {D0, D1, A0, A1};
    push_mi(m);
    jsr_known = false;
    jsr_callee = nullptr;
    g.used_names.insert(f);
  }

  // Value of which only the low s bytes are needed (assignment to short/char): computes narrow as gcc,
  // instead of widening the operands to 32 bits. Upper bytes of the result are arbitrary.
  V low_part(V v, int ts, int s) {
    if ((v.o.k == Op::POSTINC || v.o.k == Op::PREDEC) && ts > s) v = V{Op::reg(dreg(v, ts)), Op(), true};
    if (v.o.is_mem() && v.o.vol && ts > s) v = V{Op::reg(dreg(v, ts)), Op(), true};   // volatile: full width
    if (v.o.is_mem() && ts > s) v.o = offset_op(v.o, ts - s);
    return v;
  }
  V expr_low(Node* e, int s) {
    long long c;
    TypeP t = e->ty;
    int ts = scalar_t(t) && !t64(t) ? tsize(t) : 0;
    if (cfold(e, c)) return V{Op::imm(wrapv(c, s, true))};
    if (e->k == N_CAST && ts >= s && !is_ptr(t) && unqual(t)->k != TY_BOOL) {
      // conversion between integers that does not change the low s bytes (also (short)(int expression))
      TypeP at = e->a->ty;
      if (scalar_t(at) && !t64(at) && !is_ptr(at) && tsize(at) >= s) return expr_low(e->a, s);
    }
    if (ts > s && !is_ptr(t)) {
      switch (e->k) {
        case N_ADD: case N_SUB: case N_AND: case N_OR: case N_XOR: {
          if (is_ptr(e->a->ty) || is_ptr(e->b->ty) || t64(e->a->ty) || t64(e->b->ty)) break;
          NK k = e->k;
          V a = expr_low(e->a, s), b = expr_low(e->b, s);
          bool comm = k != N_SUB;
          if (comm && ((a.o.k == Op::IMM) || (!a.tmp && b.tmp && isDop(b.o)))) std::swap(a, b);
          int r = dreg(a, s, true);
          if (b.o.k == Op::IMM) {
            long long x = wrapv(b.o.v, s, true);
            if (k == N_ADD || k == N_SUB) {
              if (x == 0) return V{Op::reg(r), Op(), true};
              bool add = k == N_ADD;
              if (x < 0 && x >= -8) { x = -x; add = !add; }
              if (x >= 1 && x <= 8) em(add ? "addq" : "subq", szc(s), Op::imm(x), Op::reg(r));
              else em(add ? "add" : "sub", szc(s), Op::imm(x), Op::reg(r));
              return V{Op::reg(r), Op(), true};
            }
            em(k == N_AND ? "and" : k == N_OR ? "or" : "eor", szc(s), Op::imm(x), Op::reg(r));
            return V{Op::reg(r), Op(), true};
          }
          Op src = b.o;
          if (k == N_XOR || src.k == Op::SYM_IMM || (isAop(src) && (k != N_ADD && k != N_SUB || s == 1)))
            src = Op::reg(dreg(b, s));
          em(k == N_ADD ? "add" : k == N_SUB ? "sub" : k == N_AND ? "and" : k == N_OR ? "or" : "eor", szc(s), src,
             Op::reg(r));
          return V{Op::reg(r), Op(), true};
        }
        case N_NEG: case N_BITNOT: {
          V a = expr_low(e->a, s);
          int r = dreg(a, s, true);
          em(e->k == N_NEG ? "neg" : "not", szc(s), Op(), Op::reg(r));
          return V{Op::reg(r), Op(), true};
        }
        case N_SHL: {
          long long n;
          if (!cfold(e->b, n) || n < 0 || n >= s * 8) break;
          V a = expr_low(e->a, s);
          int r = dreg(a, s, true);
          shift_const(r, s, (int)n, "lsl");
          return V{Op::reg(r), Op(), true};
        }
        case N_MUL: {
          if (s != 2) break;
          V a = expr_low(e->a, 2), b = expr_low(e->b, 2);
          if (a.o.k == Op::IMM) std::swap(a, b);
          int r = dreg(a, 2, true);
          Op src = b.o;
          if (isAop(src) || src.k == Op::SYM_IMM) src = Op::reg(dreg(b, 2));
          em("muls", 'w', src, Op::reg(r));
          return V{Op::reg(r), Op(), true};
        }
        default: break;
      }
    }
    V v = expr(e);
    return low_part(v, ts ? ts : 4, s);
  }

  // Expression state for pure binary expressions (if (a[k] & b[k]) { m = a[k] & b[k]; }: gcc computes
  // once). Same state as xidx (key by spelling, expires when a register involved or the result is written,
  // on memory writes if the expression reads memory, on call, asm and labels without
  // equal inflow). Only expressions that read memory or multiply/divide (cheap register arithmetic does not
  // pay for the longer life of the register). A hit is not a temporary (tmp = false): whoever wants to change it
  // copies it. JAGC_NOECSE: off.
  static bool ecse_worth(Node* n, int depth = 0) {
    if (!n || depth > 6) return false;
    if (n->k == N_DEREF || n->k == N_MEMBER || n->k == N_MUL || n->k == N_DIV || n->k == N_MOD) return true;
    if (n->k == N_VAR && n->obj && !n->obj->is_local) return true;
    for (Node* x : {n->a, n->b}) if (ecse_worth(x, depth + 1)) return true;
    return false;
  }
  // Spelling as node_sig, but variables by their present location: register, fixed value (cparam) or object.
  // Inlined functions (add3 inlined several times) have the same parameter objects per instance, but other registers.
  void ecse_sig(Node* n, std::string& o) {
    if (!n) { o += "-"; return; }
    o += std::to_string((int)n->k) + "(" + std::to_string(n->val) + ",";
    if (n->k == N_VAR && n->obj) {
      if (auto c = cparam.find(n->obj); c != cparam.end()) o += "C" + std::to_string(c->second);
      else if (in_reg(n->obj)) o += "R" + std::to_string(vreg.at(n->obj));
      else o += "O" + std::to_string((uintptr_t)n->obj);
    } else if (n->obj) o += std::to_string((uintptr_t)n->obj);
    o += "," + (n->ty ? type_str(n->ty) : std::string("?")) + "," + std::to_string((uintptr_t)n->mem);
    for (Node* x : {n->a, n->b, n->c, n->d}) ecse_sig(x, o);
    o += ")";
  }
  V binop_cse(Node* e) {
    static const bool off = getenv("JAGC_NOECSE") != nullptr;
    TypeP t = e->ty;
    if (off || !t || t64(t) || is_ptr(t) || !is_integer(unqual(t)) || tsize(t) > 4 || !rb_pure(e) ||
        !ecse_worth(e))
      return binop(e);
    std::string xk = "E|";
    ecse_sig(e, xk);
    if (auto it = xidx_cache.find(xk); it != xidx_cache.end()) return V{Op::reg(it->second.r), Op(), false};
    V v = binop(e);
    if (v.o.k != Op::REG || isA(v.o.r) || v.hi.k != Op::NONE) return v;
    XEnt en{v.o.r, false, {}, false};
    xidx_deps(e, en.deps, en.mem);
    xidx_cache[xk] = en;
    return v;
  }
  V binop(Node* e) {
    NK k = e->k;
    TypeP t = e->ty;
    int s = tsize(t);
    if (t64(t)) return binop64(e);
    // pointer arithmetic
    if ((k == N_ADD || k == N_SUB) && is_ptr(e->a->ty) && !is_ptr(e->b->ty)) return ptr_add(e);
    if (k == N_SUB && is_ptr(e->a->ty) && is_ptr(e->b->ty)) {
      V a = expr(e->a), b = expr(e->b);
      int r = dreg(a, 4, true);
      if (isAop(b.o) || b.o.is_mem() || b.o.k == Op::REG || b.o.k == Op::IMM || b.o.k == Op::SYM_IMM) em("sub", 'l', b.o, Op::reg(r));
      long long es = esize(e->a->ty);
      if (es > 1) {
        int k2 = log2exact(es);
        if (k2 >= 0) shift_const(r, 4, k2, "asr");
        else libcall2("__divsi3", r, Op::imm(es), r);
      }
      return V{Op::reg(r), Op(), true};
    }
    // x & m with 0 <= m <= $FFFF: only the low 16 bits of x count (as gcc: no ext.l, arithmetic in .w)
    if (k == N_AND && s == 4 && !is_ptr(t) && !getenv("JAGC_NOMASKLOW")) {
      long long m;
      Node* x = nullptr;
      if (cfold(e->b, m)) x = e->a;
      else if (cfold(e->a, m)) x = e->b;
      if (x && m >= 0 && m <= 0xFFFF && scalar_t(x->ty) && !t64(x->ty) && !is_ptr(x->ty)) {
        V v = expr_low(x, 2);
        int r = nd(4);
        static const bool old = getenv("JAGC_NOANDW") != nullptr;
        if (!old && m <= 127 && v.o.k == Op::REG && !isA(v.o.r)) {
          // as gcc: moveq #m,Dr / and.l Dv,Dr (12 cycles) instead of move.l + and.l #m (20)
          em("moveq", 'l', Op::imm(m), Op::reg(r));
          em("and", 'l', v.o, Op::reg(r));
          return V{Op::reg(r), Op(), true};
        }
        if (!old) {
          // upper half zero via moveq #0: and.w #m (8 cycles) instead of and.l #m (16); $FFFF disappears entirely
          em("moveq", 'l', Op::imm(0), Op::reg(r));
          mov(2, v.o, Op::reg(r));
          if (m != 0xFFFF) em("and", 'w', Op::imm(m), Op::reg(r));
          return V{Op::reg(r), Op(), true};
        }
        if (v.o.k == Op::REG) em("move", 'l', v.o, Op::reg(r));
        else {
          em("moveq", 'l', Op::imm(0), Op::reg(r));
          mov(2, v.o, Op::reg(r));
        }
        em("and", 'l', Op::imm(m), Op::reg(r));
        return V{Op::reg(r), Op(), true};
      }
    }
    // Rotation (as gcc): (x << c) | (x >> (32 - c)) with an unsigned 32-bit x (also ^ and +, the bits
    // do not overlap) becomes rol/ror/swap. Before, lsr.l through a count register: for c = 1, x >> 31 alone costs
    // 8 + 2 * 31 = 70 cycles, rol.l #1 only 10. Only for a non-volatile variable (read once instead of twice).
    if ((k == N_OR || k == N_XOR || k == N_ADD) && s == 4 && !tsigned(t) && !is_ptr(t) && !getenv("JAGC_NOROT")) {
      Node *l = e->a, *h = e->b;
      if (l->k == N_SHR) std::swap(l, h);
      long long c1, c2;
      if (l->k == N_SHL && h->k == N_SHR && cfold(l->b, c1) && cfold(h->b, c2) && c1 >= 1 && c1 <= 31 &&
          c1 + c2 == 32 && l->a->k == N_VAR && same_expr(l->a, h->a) && l->a->obj &&
          !l->a->obj->ty->is_volatile && !unqual(l->a->obj->ty)->is_volatile && tsize(l->a->ty) == 4 &&
          !tsigned(l->a->ty) && !is_ptr(l->a->ty) && tsize(l->ty) == 4 && tsize(h->ty) == 4 && !tsigned(h->ty)) {
        int r = dreg(expr(l->a), 4, true);
        int c = (int)c1;
        if (c == 16) em("swap", 0, Op(), Op::reg(r));
        else if (c <= 8) em("rol", 'l', Op::imm(c), Op::reg(r));
        else if (c >= 24) em("ror", 'l', Op::imm(32 - c), Op::reg(r));
        else {
          em("swap", 0, Op(), Op::reg(r));
          if (c > 16) em("rol", 'l', Op::imm(c - 16), Op::reg(r));
          else em("ror", 'l', Op::imm(16 - c), Op::reg(r));
        }
        return V{Op::reg(r), Op(), true};
      }
    }
    // E155: safety net behind the parser check: no integer instructions for floating point
    if ((e->ty && is_float(e->ty)) || (e->a && e->a->ty && is_float(e->a->ty)) || (e->b && e->b->ty && is_float(e->b->ty)))
      fail("internal: floating point operation reached code generation");
    switch (k) {
      case N_ADD: case N_SUB: case N_AND: case N_OR: case N_XOR: {
        V a = expr(e->a), b = expr(e->b);
        bool comm = k != N_SUB;
        if (comm && ((a.o.k == Op::IMM) || (!a.tmp && b.tmp && isDop(b.o)))) std::swap(a, b);
        int r = dreg(a, s, true);
        if (b.o.k == Op::IMM) {
          long long x = wrapv(b.o.v, s, true);
          if (k == N_ADD || k == N_SUB) {
            if (x == 0) return V{Op::reg(r), Op(), true};
            bool add = k == N_ADD;
            if (x < 0 && x >= -8) { x = -x; add = !add; }
            if (x >= 1 && x <= 8) { em(add ? "addq" : "subq", szc(s), Op::imm(x), Op::reg(r)); return V{Op::reg(r), Op(), true}; }
            em(add ? "add" : "sub", szc(s), Op::imm(x), Op::reg(r));
            return V{Op::reg(r), Op(), true};
          }
          em(k == N_AND ? "and" : k == N_OR ? "or" : "eor", szc(s), Op::imm(x), Op::reg(r));
          return V{Op::reg(r), Op(), true};
        }
        Op src = b.o;
        if (k == N_XOR || src.k == Op::SYM_IMM || (isAop(src) && (k != N_ADD && k != N_SUB || s == 1)))
          src = Op::reg(dreg(b, s));
        em(k == N_ADD ? "add" : k == N_SUB ? "sub" : k == N_AND ? "and" : k == N_OR ? "or" : "eor", szc(s), src, Op::reg(r));
        return V{Op::reg(r), Op(), true};
      }
      case N_MUL: return mul(e);
      case N_DIV: case N_MOD: return divmod(e);
      case N_SHL: case N_SHR: {
        const char* op = k == N_SHL ? "lsl" : tsigned(t) ? "asr" : "lsr";
        V a = expr(e->a);
        long long c;
        if (cfold(e->b, c)) {
          int r = dreg(a, s, true);
          shift_const(r, s, (int)(c & 63), op);
          return V{Op::reg(r), Op(), true};
        }
        V b = expr(e->b);
        int r = dreg(a, s, true);
        int n = dreg(b, 4);
        em(op, szc(s), Op::reg(n), Op::reg(r));
        return V{Op::reg(r), Op(), true};
      }
      default: fail("internal: binop");
    }
  }
  // value fits in 16 bits? (conversion from char/short)
  int narrow_src(Node* n, bool& sg) {
    if (n->k == N_CAST && scalar_t(n->a->ty) && !is_ptr(n->a->ty) && tsize(n->a->ty) <= 2) {
      sg = tsigned(n->a->ty);
      return tsize(n->a->ty);
    }
    return 0;
  }
  // Short signed source times c by ext.l and a shift sequence instead of muls.w? For c = 2^a +- 2^b (72, 12,
  // 40). Off by default: JAGC_MULSH=2 gave 313 282 instead of 297 332 minimum cycles and +12.5 KB in a large C game (more move, lsl and
  // register pressure), =3 (also 44) no longer fits below PROG_END. gcc shifts only where the source is a 32-bit int.
  static bool short_mul_shift(long long c) {
    static const int mulsh = getenv("JAGC_MULSH") ? atoi(getenv("JAGC_MULSH")) : 0;
    if (mulsh < 2 || c <= 0 || c > 32767 || log2exact(c) >= 0) return false;
    const unsigned long long u = c;
    for (int a = 1; a < 16; ++a)
      for (int b = 0; b < a; ++b)
        if ((1ull << a) + (1ull << b) == u || (1ull << a) - (1ull << b) == u) return true;
    return mulsh >= 3 && __builtin_popcountll(u) == 3;
  }
  V mul(Node* e) {
    int s = tsize(e->ty);
    long long c;
    Node *x = e->a, *y = e->b;
    if (cfold(x, c)) std::swap(x, y);
    if (cfold(y, c)) {
      bool sg;
      int ns = narrow_src(x, sg);
      c = wrapv(c, 4, true);
      // off by default (see short_mul_shift): shift sequence instead of muls.w
      if (ns && (sg || ns == 1) && short_mul_shift(c)) {
        {
          V a = expr(x->a);
          int r = dreg(a, ns, true);
          if (ns == 1) {
            em("ext", 'w', Op(), Op::reg(r));
            if (!sg) em("and", 'w', Op::imm(0xFF), Op::reg(r));
          }
          em("ext", 'l', Op(), Op::reg(r));
          mul_const(r, c);
          return V{Op::reg(r), Op(), true};
        }
      }
      if (ns && log2exact(c < 0 ? -c : c) < 0 && ((sg || ns == 1) ? fits16(c) : (c >= 0 && c <= 65535))) {
        V a = expr(x->a);
        int r = dreg(a, ns, true);
        if (ns == 1) {
          em("ext", 'w', Op(), Op::reg(r));
          if (!sg) em("and", 'w', Op::imm(0xFF), Op::reg(r));
        }
        em(sg || ns == 1 ? "muls" : "mulu", 'w', Op::imm(c), Op::reg(r));
        return V{Op::reg(r), Op(), true};
      }
      V a = expr(x);
      int r = dreg(a, s, true);
      if (s < 4) {
        // only the low word counts
        mul_const(r, c);
        return V{Op::reg(r), Op(), true};
      }
      mul_const(r, c);
      return V{Op::reg(r), Op(), true};
    }
    bool sx, sy;
    int nx = narrow_src(x, sx), ny = narrow_src(y, sy);
    if (nx && ny) {
      bool sgx = sx || nx == 1, sgy = sy || ny == 1;   // uchar also fits signed
      bool ux = !sx, uy = !sy;
      const char* op = nullptr;
      if (sgx && sgy) op = "muls";
      else if (ux && uy) op = "mulu";
      if (op) {
        V a = expr(x->a), b = expr(y->a);
        int r = dreg(a, nx, true);
        if (nx == 1) { em("ext", 'w', Op(), Op::reg(r)); if (!sx) em("and", 'w', Op::imm(0xFF), Op::reg(r)); }
        Op bo = b.o;
        if (ny == 1 || isAop(bo) || bo.k == Op::SYM_IMM) {
          int t = dreg(b, ny, ny == 1);
          if (ny == 1) { em("ext", 'w', Op(), Op::reg(t)); if (!sy) em("and", 'w', Op::imm(0xFF), Op::reg(t)); }
          bo = Op::reg(t);
        }
        em(op, 'w', bo, Op::reg(r));
        return V{Op::reg(r), Op(), true};
      }
    }
    V a = expr(x), b = expr(y);
    int r = dreg(a, 4, true);
    if (s < 4) {
      // 16-bit product suffices (only low bits count)
      Op bo = b.o;
      if (isAop(bo) || bo.k == Op::SYM_IMM) bo = Op::reg(dreg(b, s));
      if (s == 1) bo = Op::reg(dreg(b, 1));
      em("mulu", 'w', bo, Op::reg(r));
      return V{Op::reg(r), Op(), true};
    }
    libcall2("__mulsi3", r, b.o, r);
    return V{Op::reg(r), Op(), true};
  }
  V divmod(Node* e) {
    bool mod = e->k == N_MOD;
    TypeP t = e->ty;
    int s = tsize(t);
    bool sg = tsigned(t);
    long long c;
    if (cfold(e->b, c)) {
      c = wrapv(c, s, sg);
      int k = log2exact((unsigned long long)c);
      if (!sg && k >= 0 && c > 0) {
        V a = expr(e->a);
        int r = dreg(a, s, true);
        if (mod) em("and", szc(s), Op::imm(c - 1), Op::reg(r));
        else shift_const(r, s, k, "lsr");
        return V{Op::reg(r), Op(), true};
      }
      if (sg && k >= 1 && c > 0 && !mod) {
        V a = expr(e->a);
        int r = dreg(a, s, true);
        std::string L = nl();
        em("tst", szc(s), Op(), Op::reg(r));
        jump("ge", L);
        if (c - 1 <= 8) em("addq", szc(s), Op::imm(c - 1), Op::reg(r));
        else em("add", szc(s), Op::imm(c - 1), Op::reg(r));
        label(L);
        shift_const(r, s, k, "asr");
        return V{Op::reg(r), Op(), true};
      }
      if (sg && k >= 1 && c > 0 && mod) {
        V a = expr(e->a);
        int r = dreg(a, s, true);
        std::string L = nl(), E = nl();
        em("tst", szc(s), Op(), Op::reg(r));
        jump("ge", L);
        em("neg", szc(s), Op(), Op::reg(r));
        em("and", szc(s), Op::imm(c - 1), Op::reg(r));
        em("neg", szc(s), Op(), Op::reg(r));
        jump("ra", E);
        label(L);
        em("and", szc(s), Op::imm(c - 1), Op::reg(r));
        label(E);
        return V{Op::reg(r), Op(), true};
      }
      bool nsg;
      int ns = narrow_src(e->a, nsg);
      if (ns && c > 0 && ((!nsg && c <= 65535) || (nsg && c <= 32767))) {
        // 16-bit dividend: one divu/divs suffices (quotient fits)
        V a = expr(e->a->a);
        int r = nd(nsg ? ns : 4);
        if (nsg) {
          em("move", szc(ns), a.o, Op::reg(r));
          if (ns == 1) em("ext", 'w', Op(), Op::reg(r));
          em("ext", 'l', Op(), Op::reg(r));
        } else {
          em("moveq", 'l', Op::imm(0), Op::reg(r));
          em("move", szc(ns), a.o, Op::reg(r));
        }
        em(nsg ? "divs" : "divu", 'w', Op::imm(c), Op::reg(r));
        if (mod) {
          em("swap", 0, Op(), Op::reg(r));
          if (nsg) em("ext", 'l', Op(), Op::reg(r));
          else em("and", 'l', Op::imm(0xFFFF), Op::reg(r));
        } else {
          if (nsg) em("ext", 'l', Op(), Op::reg(r));
          else em("and", 'l', Op::imm(0xFFFF), Op::reg(r));
        }
        return V{Op::reg(r), Op(), true};
      }
    }
    V a = expr(e->a), b = expr(e->b);
    if (s < 4) fail("division with narrow type");
    int r = dreg(a, 4, true);
    const char* f = mod ? (sg ? "__modsi3" : "__umodsi3") : (sg ? "__divsi3" : "__udivsi3");
    libcall2(f, r, b.o, r);
    return V{Op::reg(r), Op(), true};
  }
  V ptr_add(Node* e) {
    bool sub = e->k == N_SUB;
    long long es = esize(e->a->ty);
    long long c;
    if (cfold(e->b, c)) {
      c = wrapv(c, 4, true) * es;
      if (sub) c = -c;
      V p = expr(e->a);
      if (!c) return p;
      if (p.o.k == Op::SYM_IMM) return V{Op::symimm(p.o.sym, p.o.v + c)};
      if (p.o.k == Op::IMM) return V{Op::imm(wrapv(p.o.v + c, 4, false))};
      int a = areg(p);
      if (p.tmp && isAop(p.o)) {
        if (c >= 1 && c <= 8) em("addq", 'l', Op::imm(c), Op::reg(a));
        else if (c <= -1 && c >= -8) em("subq", 'l', Op::imm(-c), Op::reg(a));
        else if (fits16(c)) em("lea", 'l', Op::ind(a, c), Op::reg(a));
        else em("add", 'l', Op::imm(c), Op::reg(a));
        return V{Op::reg(a), Op(), true};
      }
      int r = na();
      if (fits16(c)) em("lea", 'l', Op::ind(a, c), Op::reg(r));
      else { em("move", 'l', Op::reg(a), Op::reg(r)); em("add", 'l', Op::imm(c), Op::reg(r)); }
      return V{Op::reg(r), Op(), true};
    }
    V p = expr(e->a);
    if (sub) {
      V iv = expr(e->b);
      int ix = dreg(iv, 4, true);
      mul_const(ix, es);
      int r = areg(p, true);
      em("sub", 'l', Op::reg(ix), Op::reg(r));
      return V{Op::reg(r), Op(), true};
    }
    if (p.o.k == Op::SYM_IMM) {
      if (auto lb = loop_base.find(p.o.sym + "+" + std::to_string(p.o.v)); lb != loop_base.end()) {
        bool w = false;
        int ix = scaled_index(e->b, es, true, &w);
        int r = na();
        em("lea", 'l', Op::idx(lb->second, ix, 0, w), Op::reg(r));
        return V{Op::reg(r), Op(), true};
      }
      if (!getenv("JAGC_NOLEAIX")) {   // lea array,An (once per block) and lea 0(An,Xn),Ar instead of move + add.l #
        int bb = areg(p);
        bool w = false;
        int ix = scaled_index(e->b, es, true, &w);
        int r = na();
        em("lea", 'l', Op::idx(bb, ix, 0, w), Op::reg(r));
        return V{Op::reg(r), Op(), true};
      }
      int ix = scaled_index(e->b, es, false);
      int r = na();
      em("move", 'l', Op::reg(ix), Op::reg(r));
      em("add", 'l', p.o, Op::reg(r));
      return V{Op::reg(r), Op(), true};
    }
    int b = areg(p);
    bool w = false;
    int ix = scaled_index(e->b, es, true, &w);
    int r = na();
    em("lea", 'l', Op::idx(b, ix, 0, w), Op::reg(r));
    return V{Op::reg(r), Op(), true};
  }

  // ---- 64 bit (pairs of data registers)
  V load64(const V& v) {
    if (v.o.k == Op::REG && v.hi.k == Op::REG) return v;
    if (v.o.k == Op::IMM && v.hi.k == Op::IMM) return v;
    if (v.o.is_mem()) {
      if (v.o.k == Op::POSTINC || v.o.k == Op::PREDEC) fail("internal: 64 bit (An)+");
      int hi = nd(), lo = nd();
      em("move", 'l', v.o, Op::reg(hi));
      em("move", 'l', offset_op(v.o, 4), Op::reg(lo));
      return V{Op::reg(lo), Op::reg(hi), true};
    }
    fail("internal: load64");
  }
  V own64(const V& v) {
    V x = load64(v);
    if (x.tmp && x.o.k == Op::REG) return x;
    int hi = nd(), lo = nd();
    mov(4, x.hi, Op::reg(hi));
    mov(4, x.o, Op::reg(lo));
    return V{Op::reg(lo), Op::reg(hi), true};
  }
  V binop64(Node* e) {
    NK k = e->k;
    bool sg = tsigned(e->ty);
    if (k == N_SHL || k == N_SHR) {
      long long c;
      V a = own64(expr(e->a));
      int lo = a.o.r, hi = a.hi.r;
      if (cfold(e->b, c)) {
        int n = (int)(c & 63);
        if (!n) return a;
        if (k == N_SHL) {
          if (n >= 32) {
            em("move", 'l', Op::reg(lo), Op::reg(hi));
            shift_const(hi, 4, n - 32, "lsl");
            em("moveq", 'l', Op::imm(0), Op::reg(lo));
          } else {
            int t = nd();
            em("move", 'l', Op::reg(lo), Op::reg(t));
            shift_const(t, 4, 32 - n, "lsr");
            shift_const(hi, 4, n, "lsl");
            shift_const(lo, 4, n, "lsl");
            em("or", 'l', Op::reg(t), Op::reg(hi));
          }
        } else {
          const char* op = sg ? "asr" : "lsr";
          if (n >= 32) {
            em("move", 'l', Op::reg(hi), Op::reg(lo));
            shift_const(lo, 4, n - 32, op);
            if (sg) { em("add", 'l', Op::reg(hi), Op::reg(hi)); em("subx", 'l', Op::reg(hi), Op::reg(hi)); }
            else em("moveq", 'l', Op::imm(0), Op::reg(hi));
          } else {
            int t = nd();
            em("move", 'l', Op::reg(hi), Op::reg(t));
            shift_const(t, 4, 32 - n, "lsl");
            shift_const(lo, 4, n, "lsr");
            shift_const(hi, 4, n, op);
            em("or", 'l', Op::reg(t), Op::reg(lo));
          }
        }
        return a;
      }
      V b = expr(e->b);
      const char* f = k == N_SHL ? "__ashldi3" : sg ? "__ashrdi3" : "__lshrdi3";
      push_val(b, 4, true);
      push_val(V{Op::reg(lo)}, 4, true);
      push_val(V{Op::reg(hi)}, 4, true);
      call_sym(f, {});
      pop(12);
      int rh = nd(), rl = nd();
      em("move", 'l', Op::reg(D0), Op::reg(rh));
      em("move", 'l', Op::reg(D1), Op::reg(rl));
      return V{Op::reg(rl), Op::reg(rh), true};
    }
    if (k == N_MUL || k == N_DIV || k == N_MOD) {
      V a = load64(expr(e->a)), b = load64(expr(e->b));
      const char* f = k == N_MUL ? "__muldi3" : k == N_DIV ? (sg ? "__divdi3" : "__udivdi3") : (sg ? "__moddi3" : "__umoddi3");
      push_val(V{b.o}, 4, true);
      push_val(V{b.hi}, 4, true);
      push_val(V{a.o}, 4, true);
      push_val(V{a.hi}, 4, true);
      call_sym(f, {});
      pop(16);
      int rh = nd(), rl = nd();
      em("move", 'l', Op::reg(D0), Op::reg(rh));
      em("move", 'l', Op::reg(D1), Op::reg(rl));
      return V{Op::reg(rl), Op::reg(rh), true};
    }
    V a = own64(expr(e->a)), b = load64(expr(e->b));
    int lo = a.o.r, hi = a.hi.r;
    switch (k) {
      case N_ADD: case N_SUB: {
        int bl = dreg(V{b.o}, 4), bh = dreg(V{b.hi}, 4);
        em(k == N_ADD ? "add" : "sub", 'l', Op::reg(bl), Op::reg(lo));
        em(k == N_ADD ? "addx" : "subx", 'l', Op::reg(bh), Op::reg(hi));
        break;
      }
      case N_AND: case N_OR: case N_XOR: {
        const char* op = k == N_AND ? "and" : k == N_OR ? "or" : "eor";
        Op bl = b.o, bh = b.hi;
        if (k == N_XOR) { bl = Op::reg(dreg(V{b.o}, 4)); bh = Op::reg(dreg(V{b.hi}, 4)); }
        em(op, 'l', bl, Op::reg(lo));
        em(op, 'l', bh, Op::reg(hi));
        break;
      }
      default: fail("unsupported 64-bit operator");
    }
    return a;
  }

  // ---- Bit-fields
  struct BF { Op unit; int us; int shift; int width; bool sg; };
  BF bitfield(Node* e, bool stable) {
    Member* m = e->mem;
    Op b = addr_of(e->a, 0, true);
    BF f;
    f.unit = offset_op(b, m->offset);
    f.us = m->unit_size;
    f.width = m->bit_width;
    f.shift = m->unit_size * 8 - m->bit_offset - m->bit_width;
    f.sg = tsigned(m->ty);
    (void)stable;
    return f;
  }
  V bf_read(const BF& f) {
    int r = nd(f.sg ? f.us : 4);
    int ub = f.us * 8;
    if (f.sg) {
      em("move", szc(f.us), f.unit, Op::reg(r));
      // field all the way up, then back arithmetically
      int up = 32 - ub + (ub - f.shift - f.width);
      if (f.us < 4) {
        // low word/byte is not enough: bring to 32 bits (upper bits do not matter, they are shifted out)
      }
      shift_const(r, 4, up, "lsl");
      shift_const(r, 4, 32 - f.width, "asr");
    } else {
      if (f.us < 4) em("moveq", 'l', Op::imm(0), Op::reg(r));
      em("move", szc(f.us), f.unit, Op::reg(r));
      shift_const(r, 4, f.shift, "lsr");
      if (f.shift + f.width < ub || ub == 32) {
        unsigned long long mask = (f.width >= 32) ? 0xFFFFFFFFull : ((1ull << f.width) - 1);
        if (f.shift + f.width < 32) em("and", 'l', Op::imm((long long)mask), Op::reg(r));
      }
    }
    return V{Op::reg(r), Op(), true};
  }
  void bf_write(const BF& f, const V& v) {
    unsigned long long fm = (f.width >= 32) ? 0xFFFFFFFFull : ((1ull << f.width) - 1);
    unsigned long long mask = fm << f.shift;
    int s = f.us;
    int t = nd(s);
    em("move", szc(s), f.unit, Op::reg(t));
    em("and", szc(s), Op::imm(wrapv(~mask, s, false)), Op::reg(t));
    if (v.o.k == Op::IMM) {
      unsigned long long x = ((unsigned long long)v.o.v & fm) << f.shift;
      if (x) em("or", szc(s), Op::imm(wrapv((long long)x, s, false)), Op::reg(t));
    } else {
      int r = dreg(v, 4, true);
      if (f.width < 32) em("and", 'l', Op::imm((long long)fm), Op::reg(r));
      shift_const(r, 4, f.shift, "lsl");
      em("or", szc(s), Op::reg(r), Op::reg(t));
    }
    em("move", szc(s), Op::reg(t), f.unit);
  }

  // ---- Copy / zero memory
  void copy_mem(Op dst, Op src, int size, int align) {
    if (size <= 0) return;
    if (dst.k == Op::POSTINC || src.k == Op::POSTINC || dst.k == Op::PREDEC || src.k == Op::PREDEC) fail("internal: copy (An)+");
    if (align >= 2 && size <= 32) {
      int o = 0;
      while (size - o >= 4) { em("move", 'l', offset_op(src, o), offset_op(dst, o)); o += 4; }
      if (size - o >= 2) { em("move", 'w', offset_op(src, o), offset_op(dst, o)); o += 2; }
      if (size - o >= 1) { em("move", 'b', offset_op(src, o), offset_op(dst, o)); o += 1; }
      return;
    }
    int as = areg(address(src), true), ad = areg(address(dst), true);
    int unit = align >= 2 ? 4 : 1;
    int n = size / unit;
    int c = nd();
    mov(4, Op::imm(n - 1), Op::reg(c));
    std::string L = nl();
    label(L, true);
    em("move", szc(unit), Op::postinc(as), Op::postinc(ad));
    MI m;
    m.op = "dbra";
    m.a = Op::reg(c);
    m.sym = L;
    m.push = push;
    push_mi(m);
    int rest = size - n * unit;
    if (rest >= 2) { em("move", 'w', Op::postinc(as), Op::postinc(ad)); rest -= 2; }
    if (rest >= 1) em("move", 'b', Op::postinc(as), Op::postinc(ad));
  }
  void zero_mem(Op dst, int size, int align) {
    if (align >= 2 && size <= 32) {
      int o = 0;
      while (size - o >= 4) { em("clr", 'l', Op(), offset_op(dst, o)); o += 4; }
      if (size - o >= 2) { em("clr", 'w', Op(), offset_op(dst, o)); o += 2; }
      if (size - o >= 1) { em("clr", 'b', Op(), offset_op(dst, o)); o += 1; }
      return;
    }
    int ad = areg(address(dst), true);
    int unit = align >= 2 ? 4 : 1;
    int n = size / unit;
    int c = nd();
    mov(4, Op::imm(n - 1), Op::reg(c));
    std::string L = nl();
    label(L, true);
    em("clr", szc(unit), Op(), Op::postinc(ad));
    MI m;
    m.op = "dbra";
    m.a = Op::reg(c);
    m.sym = L;
    m.push = push;
    push_mi(m);
    int rest = size - n * unit;
    if (rest >= 2) { em("clr", 'w', Op(), Op::postinc(ad)); rest -= 2; }
    if (rest >= 1) em("clr", 'b', Op(), Op::postinc(ad));
  }

  // ---- Expressions
  V load_mem(const Op& m, TypeP t) {
    V v{m};
    v.o.vol = t->is_volatile;
    if (t64(t)) return load64(v);
    return v;
  }

  V expr(Node* e, bool want = true) {
    if (pre_node && e == pre_node) return pre_val;
    // Value not needed ("vg;", "(void)*p;", left of a comma, ?: as a statement): a volatile object is still
    // read (C11 6.7.3, hardware registers whose reading triggers something). Otherwise only the memory operand would remain
    // without an instruction (bug fixed earlier).
    if (!want && e->ty && (e->ty->is_volatile || unqual(e->ty)->is_volatile) && scalar_t(e->ty) &&
        (e->k == N_VAR || e->k == N_DEREF || e->k == N_MEMBER)) {
      int vsz = tsize(e->ty);
      if (vsz == 1 || vsz == 2 || vsz == 4) {
        V v = expr(e, true);
        if (v.o.k != Op::REG && v.o.k != Op::IMM && v.o.k != Op::NONE && v.o.k != Op::SYM_IMM)
          em("tst", szc(vsz), Op(), v.o);
        return V{};
      }
    }
    cur_node = e;
    if (auto iv = ivmap.find(e); iv != ivmap.end()) return V{Op::reg(iv->second)};
    long long c;
    if (e->ty && scalar_t(e->ty) && e->k != N_VAR && cfold(e, c)) {
      if (t64(e->ty)) {
        int lo = nd(), hi = nd();
        mov(4, Op::imm(wrapv(c, 4, true)), Op::reg(lo));
        mov(4, Op::imm(wrapv(c >> 32, 4, true)), Op::reg(hi));
        return V{Op::reg(lo), Op::reg(hi), true};
      }
      return V{Op::imm(wrapv(c, tsize(e->ty), tsigned(e->ty)))};
    }
    switch (e->k) {
      case N_NUM: return V{Op::imm(e->val)};
      case N_STR: return V{Op::abs(g.str_name(e->name))};
      case N_VAR: {
        Obj* o = e->obj;
        TypeP t = unqual(e->ty);
        if (t->k == TY_FUNC) { g.referenced.insert(o); return V{Op::symimm(g.name_of(o))}; }
        if (o->asm_reg.size()) return V{Op::reg(phys_reg(o->asm_reg))};
        if (auto c = cparam.find(o); c != cparam.end()) return V{Op::imm(c->second)};
        if (in_reg(o)) {
          if (t64(t)) return V{Op::reg(vreg[o]), Op::reg(vreg_hi[o])};
          return V{Op::reg(vreg[o])};
        }
        if (auto lc = licm.find(o); lc != licm.end()) return V{Op::reg(lc->second)};
        if (int r = cached_gscalar(o, e->ty); r >= 0) return V{Op::reg(r)};
        return load_mem(var_mem(o), e->ty);
      }
      case N_ADDR: {
        Node* a = e->a;
        if (a->k == N_VAR && unqual(a->ty)->k == TY_FUNC) { g.referenced.insert(a->obj); return V{Op::symimm(g.name_of(a->obj))}; }
        if (a->k == N_STR) return V{Op::symimm(g.str_name(a->name))};
        if (a->k == N_DEREF) return expr(a->a, want);
        return address(addr_of(a));
      }
      case N_DEREF: case N_MEMBER: {
        if (e->k == N_MEMBER && e->mem->bit_width >= 0) return bf_read(bitfield(e, false));
        TypeP t = unqual(e->ty);
        if (is_blob(t) || t->k == TY_ARRAY) return V{addr_of(e)};
        Op m = addr_of(e, tsize(t));
        if (!want && !e->ty->is_volatile) {
          if (m.k == Op::POSTINC || m.k == Op::PREDEC) em("tst", szc(tsize(t)), Op(), m);
          return V{};
        }
        static const bool nofld = getenv("JAGC_NOFLD") != nullptr;
        if (!nofld && m.k == Op::IND && m.r != SP && !e->ty->is_volatile && scalar_t(t) && !t64(t) && t->k != TY_BOOL) {
          int s = tsize(t);
          FKey k{m.r, m.v, s};
          auto it = fld_cache.find(k);
          if (it != fld_cache.end() && it->second.r >= 0) return V{Op::reg(it->second.r)};
          static const bool nola = getenv("JAGC_NOFLDLA") != nullptr;
          if (it == fld_cache.end() && (nola || fld_count(e) < 2)) {
            fld_cache[k] = FEnt{e->ty, -1, e};
            return load_mem(m, e->ty);
          }
          int r = is_ptr(t) ? na() : nd(s);
          em("move", szc(s), m, Op::reg(r));
          fld_cache[k] = FEnt{e->ty, r, e};
          return V{Op::reg(r)};
        }
        return load_mem(m, e->ty);
      }
      case N_CAST: {
        if (unqual(e->ty)->k == TY_VOID) { expr(e->a, false); return V{}; }
        // E158: safety net behind the parser: conversion from or to floating point only for the same type
        if ((is_float(e->ty) || is_float(e->a->ty)) && unqual(e->ty) != unqual(e->a->ty))
          fail("internal: floating point conversion reached code generation");
        V v = expr(e->a);
        return cast(v, e->a->ty, e->ty);
      }
      case N_ADD: case N_SUB: case N_MUL: case N_DIV: case N_MOD: case N_SHL: case N_SHR: case N_AND: case N_OR:
      case N_XOR:
        return want ? binop_cse(e) : binop(e);
      case N_NEG: case N_BITNOT: {
        if (is_float(e->ty)) fail("internal: floating point operation reached code generation");  // E158
        if (t64(e->ty)) {
          V a = own64(expr(e->a));
          if (e->k == N_NEG) { em("neg", 'l', Op(), a.o); em("negx", 'l', Op(), a.hi); }
          else { em("not", 'l', Op(), a.o); em("not", 'l', Op(), a.hi); }
          return a;
        }
        int s = tsize(e->ty);
        V a = expr(e->a);
        int r = dreg(a, s, true);
        em(e->k == N_NEG ? "neg" : "not", szc(s), Op(), Op::reg(r));
        return V{Op::reg(r), Op(), true};
      }
      case N_EQ: case N_NE: case N_LT: case N_LE: case N_GT: case N_GE: {
        if (t64(e->a->ty)) return cond_value(e);
        std::string cc = compare(e);
        int r = nd();
        em(("s" + cc).c_str(), 'b', Op(), Op::reg(r));
        em("neg", 'b', Op(), Op::reg(r));
        em("ext", 'w', Op(), Op::reg(r));
        em("ext", 'l', Op(), Op::reg(r));
        return V{Op::reg(r), Op(), true};
      }
      case N_NOT: case N_LOGAND: case N_LOGOR:
        return cond_value(e);
      case N_ASSIGN: return assign(e, want);
      case N_OPASSIGN: return opassign(e, want);
      case N_PREINC: case N_PREDEC: case N_POSTINC: case N_POSTDEC: return incdec(e, want);
      case N_CALL: return call(e, want);
      case N_COND: return cond_expr(e, want);
      case N_COMMA:
        expr(e->a, false);
        return expr(e->b, want);
      case N_STMTEXPR: {
        for (size_t i = 0; i + 1 < e->list.size(); ++i) stmt(e->list[i]);
        if (e->list.empty()) return V{};
        Node* last = e->list.back();
        if (last->k == N_EXPR && last->a) {
          cur_node = last;
          V v = expr(last->a, want);
          // decay as in the parser (array as result)
          return v;
        }
        stmt(last);
        return V{};
      }
      case N_VA_START: {
        Op ap = loc(e->a);
        int a = na();
        em("lea", 'l', Op::arg(F.argbytes), Op::reg(a));
        em("move", 'l', Op::reg(a), ap);
        return V{};
      }
      case N_VA_END: expr(e->a, false); return V{};
      case N_VA_COPY: {
        Op d = loc(e->a);
        V s = expr(e->b);
        mov(4, s.o, d);
        return V{};
      }
      case N_VA_ARG: {
        Op ap = loc(e->a, 0, true);
        int a = na();
        em("move", 'l', ap, Op::reg(a));
        int s = tsize(e->ty);
        int step = (s + 3) & ~3;
        if (ap.k == Op::REG) {
          if (step <= 8) em("addq", 'l', Op::imm(step), ap);
          else em("add", 'l', Op::imm(step), ap);
        } else {
          if (step <= 8) em("addq", 'l', Op::imm(step), ap);
          else em("add", 'l', Op::imm(step), ap);
        }
        Op m = Op::ind(a, s < 4 ? 4 - s : 0);
        if (is_blob(e->ty)) return V{m};
        return load_mem(m, e->ty);
      }
      case N_RETADDR: {
        if (e->val != 0) fail("__builtin_return_address(n>0)");
        return V{Op::arg(-4)};
      }
      case N_COMPOUND_LIT: {
        Op m = addr_of(e);
        if (is_blob(e->ty) || unqual(e->ty)->k == TY_ARRAY) return V{m};
        return load_mem(m, e->ty);
      }
      case N_NOP: return V{};
      case N_INIT_LIST: fail("initializer list used as expression");
      default: fail("unsupported expression " + std::to_string(e->k));
    }
  }

  V cond_value(Node* e) {
    std::string F0 = nl(), E = nl();
    int r = nd();
    branch(e, false, F0);
    em("moveq", 'l', Op::imm(1), Op::reg(r));
    jump("ra", E);
    label(F0);
    em("moveq", 'l', Op::imm(0), Op::reg(r));
    label(E);
    return V{Op::reg(r), Op(), true};
  }

  V cond_expr(Node* e, bool want) {
    TypeP t = unqual(e->ty);
    std::string Lf = nl(), Le = nl();
    if (t->k == TY_VOID || !want) {
      branch(e->a, false, Lf);
      expr(e->b, false);
      jump("ra", Le);
      label(Lf);
      expr(e->c, false);
      label(Le);
      return V{};
    }
    if (is_blob(t)) {
      int r = na();
      branch(e->a, false, Lf);
      { Op m = addr_of(e->b); V a = address(m); mov(4, a.o, Op::reg(r)); }
      jump("ra", Le);
      label(Lf);
      { Op m = addr_of(e->c); V a = address(m); mov(4, a.o, Op::reg(r)); }
      label(Le);
      return V{Op::ind(r, 0)};
    }
    if (t64(t)) {
      int lo = nd(), hi = nd();
      branch(e->a, false, Lf);
      { V v = load64(expr(e->b)); mov(4, v.o, Op::reg(lo)); mov(4, v.hi, Op::reg(hi)); }
      jump("ra", Le);
      label(Lf);
      { V v = load64(expr(e->c)); mov(4, v.o, Op::reg(lo)); mov(4, v.hi, Op::reg(hi)); }
      label(Le);
      return V{Op::reg(lo), Op::reg(hi), true};
    }
    int s = tsize(t);
    int r = is_ptr(t) ? na() : nd(s);
    branch(e->a, false, Lf);
    { V v = expr(e->b); mov(s, v.o, Op::reg(r)); }
    jump("ra", Le);
    label(Lf);
    { V v = expr(e->c); mov(s, v.o, Op::reg(r)); }
    label(Le);
    return V{Op::reg(r), Op(), true};
  }

  // prepare a value for storing into a location of size s
  Op store_src(const V& v, int s, const Op& dst) {
    if (v.o.k == Op::SYM_IMM) {
      if (isAop(dst)) return v.o;
      return v.o;  // move.l #sym,<ea> is allowed
    }
    if (isAop(v.o) && s == 1) return Op::reg(dreg(v, 1));
    return v.o;
  }

  V assign(Node* e, bool want) {
    Node* l = e->a;
    TypeP t = unqual(l->ty);
    if (is_blob(t)) {
      Op src = addr_of(e->b);
      Op dst = addr_of(l, 0, true);
      if (src.k == Op::POSTINC || src.k == Op::PREDEC) fail("internal: struct from (An)+");
      copy_mem(dst, src, t->size, t->align);
      return V{dst};
    }
    if (l->k == N_MEMBER && l->mem->bit_width >= 0) {
      BF f = bitfield(l, true);
      V v = expr(e->b);
      if (want && v.o.k != Op::IMM) {
        int r = dreg(v, 4);
        v = V{Op::reg(r)};
      }
      bf_write(f, v);
      if (!want) return V{};
      // result: the stored (truncated) value
      if (v.o.k == Op::IMM) {
        long long x = v.o.v & ((1ll << f.width) - 1);
        if (f.sg && (x >> (f.width - 1)) & 1) x -= 1ll << f.width;
        return V{Op::imm(x)};
      }
      return bf_read(f);
    }
    if (t64(t)) {
      V v = load64(expr(e->b));
      if (l->k == N_VAR && in_reg(l->obj)) {
        mov(4, v.o, Op::reg(vreg[l->obj]));
        mov(4, v.hi, Op::reg(vreg_hi[l->obj]));
        return V{Op::reg(vreg[l->obj]), Op::reg(vreg_hi[l->obj])};
      }
      Op d = addr_of(l, 0, true);
      mov(4, v.hi, d);
      mov(4, v.o, offset_op(d, 4));
      return v;
    }
    int s = tsize(t);
    Op d = loc(l, s);
    V v = s < 4 && !is_ptr(t) && scalar_t(t) && t->k != TY_BOOL ? expr_low(e->b, s) : expr(e->b);
    if (want && v.o.is_mem()) {
      int r = isAop(d) ? na() : nd(s);
      mov(s, v.o, Op::reg(r));
      v = V{Op::reg(r), Op(), true};
    }
    d.vol = l->ty->is_volatile;
    // Pass on: after g = register, the block reads g from a copy of the register (as gcc)
    bool fwd = l->k == N_VAR && d.k == Op::ABS && !d.sym.empty() && !d.v && !d.vol && v.o.k == Op::REG && !isAop(v.o) &&
               !is_ptr(t) && scalar_t(t) && !t64(t) && t->k != TY_BOOL && !getenv("JAGC_NOGSC");
    // pointers likewise (g_sp = &sprite[i]; then g_sp->x): copy into an address register, cached_gptr finds it
    bool fwdp = !fwd && l->k == N_VAR && d.k == Op::ABS && !d.sym.empty() && !d.v && !d.vol && v.o.k == Op::REG &&
                is_ptr(t) && unqual(t)->k != TY_ARRAY && s == 4 && !getenv("JAGC_NOGPF");
    int fr = -1;
    if (fwd) {
      fr = nd(s);
      mov(s, v.o, Op::reg(fr));
      v = V{Op::reg(fr)};
    } else if (fwdp) {
      fr = na();
      mov(4, v.o, Op::reg(fr));
      v = V{Op::reg(fr)};
      fwd = true;
    }
    store_ty = l->ty;
    store_lv = l;
    mov(s, store_src(v, s, d), d);
    store_ty = nullptr;
    store_lv = nullptr;
    if (fwd) ld_cache[d.sym] = LdEnt{l->obj, fr};
    if (!want) return V{};
    if (d.k == Op::REG) return V{d};
    return v;
  }

  V opassign(Node* e, bool want) {
    NK k = (NK)e->val;
    Node* l = e->a;
    TypeP lt = unqual(l->ty);
    TypeP ct = e->c->ty;
    int s = tsize(lt);
    bool bitf = l->k == N_MEMBER && l->mem->bit_width >= 0;
    bool ptr = is_ptr(lt);
    if (!bitf && !t64(lt) && !t64(ct) && scalar_t(lt)) {
      bool narrow_ok = (k == N_ADD || k == N_SUB || k == N_AND || k == N_OR || k == N_XOR) &&
                       (tsize(ct) >= s) && scalar_t(ct);
      long long cnt;
      bool shl_ok = k == N_SHL && cfold(e->b, cnt) && tsize(ct) >= s && cnt >= 1 && cnt <= 8;
      if (narrow_ok || shl_ok || (tsize(ct) == s && (k == N_SHR || k == N_SHL) && tsigned(ct) == tsigned(lt))) {
        Op d = loc(l, 0, true);
        V r;
        if (ptr) {
          long long es = esize(lt);
          long long c;
          if (cfold(e->b, c)) r = V{Op::imm(wrapv(c, 4, true) * es)};
          else {
            V iv = expr(e->b);
            int ix = dreg(iv, 4, es != 1);
            mul_const(ix, es);
            r = V{Op::reg(ix)};
          }
        } else {
          r = expr(e->b);
          if (tsize(ct) > s) r = narrow(r, tsize(ct), s);
        }
        // Write to l: aliasing rules by the type of l (as assign), the guard resets
        StoreTy stg(store_ty, l->ty, store_lv, l);
        const char* op = k == N_ADD ? "add" : k == N_SUB ? "sub" : k == N_AND ? "and" : k == N_OR ? "or"
                         : k == N_XOR ? "eor" : k == N_SHL ? "lsl" : tsigned(lt) ? "asr" : "lsr";
        bool shift = k == N_SHL || k == N_SHR;
        if (shift && d.k != Op::REG) {
          int t = nd(s);
          em("move", szc(s), d, Op::reg(t));
          if (r.o.k == Op::IMM) shift_const(t, s, (int)(r.o.v & 63), op);
          else em(op, szc(s), Op::reg(dreg(r, 4)), Op::reg(t));
          em("move", szc(s), Op::reg(t), d);
          return want ? V{Op::reg(t), Op(), true} : V{};
        }
        if (shift) {
          if (r.o.k == Op::IMM) shift_const(d.r, s, (int)(r.o.v & 63), op);
          else em(op, szc(s), Op::reg(dreg(r, 4)), d);
          return want ? V{d} : V{};
        }
        if (isAop(d) && k != N_ADD && k != N_SUB) {
          int t = nd();
          em("move", 'l', d, Op::reg(t));
          Op src = r.o;
          if (k == N_XOR && src.k != Op::IMM) src = Op::reg(dreg(r, 4));
          em(op, 'l', src, Op::reg(t));
          em("move", 'l', Op::reg(t), d);
          return want ? V{d} : V{};
        }
        Op src = r.o;
        if (src.k == Op::IMM) {
          long long x = wrapv(src.v, s, true);
          if ((k == N_ADD || k == N_SUB) && x != 0) {
            bool add = k == N_ADD;
            if (x < 0 && x >= -8) { x = -x; add = !add; }
            if (x >= 1 && x <= 8) em(add ? "addq" : "subq", szc(s), Op::imm(x), d);
            else em(op, szc(s), Op::imm(x), d);
          } else if (!((k == N_ADD || k == N_SUB || k == N_OR || k == N_XOR) && x == 0)) {
            em(op, szc(s), Op::imm(x), d);
          }
        } else {
          bool ok;
          if (src.k == Op::SYM_IMM) ok = true;
          else if (isDop(d)) ok = (k != N_XOR || isDop(src)) && !(isAop(src) && (s == 1 || (k != N_ADD && k != N_SUB)));
          else if (isAop(d)) ok = true;
          else ok = isDop(src);
          if (!ok) src = Op::reg(dreg(r, s));
          em(op, szc(s), src, d);
        }
        if (!want) return V{};
        if (d.k == Op::REG) return V{d};
        return load_mem(d, l->ty);
      }
    }
    // general: load, compute, store
    if (bitf) {
      BF f = bitfield(l, true);
      V cur = bf_read(f);
      Node tmp_l = *l;
      (void)tmp_l;
      V res = op_values(k, cur, lt, e->b, ct, e->c);
      V st = cast(res, ct, lt);
      int r = dreg(st, 4);
      bf_write(f, V{Op::reg(r)});
      return want ? bf_read(f) : V{};
    }
    Op d = loc(l, 0, true);
    if (t64(lt)) {
      V cur;
      if (d.k == Op::REG) cur = V{Op::reg(vreg[l->obj]), Op::reg(vreg_hi[l->obj])};
      else cur = load64(V{d});
      V res = op_values(k, cur, lt, e->b, ct, e->c);
      V st = cast(res, ct, lt);
      st = load64(st);
      if (d.k == Op::REG) {
        mov(4, st.o, Op::reg(vreg[l->obj]));
        mov(4, st.hi, Op::reg(vreg_hi[l->obj]));
      } else {
        mov(4, st.hi, d);
        mov(4, st.o, offset_op(d, 4));
      }
      return want ? st : V{};
    }
    V cur = d.k == Op::REG ? V{d} : V{d};
    V res = op_values(k, cur, lt, e->b, ct, e->c);
    V st = cast(res, ct, lt);
    if (st.o.is_mem()) st = V{Op::reg(dreg(st, s)), Op(), true};
    mov(s, store_src(st, s, d), d);
    return want ? (d.k == Op::REG ? V{d} : st) : V{};
  }
  // cur (type lt) op b (type ct already converted) in the operation type ct
  V op_values(NK k, V cur, TypeP lt, Node* b, TypeP ct, Node* calc) {
    // Computation through a substitute tree: the left operand is a precomputed value
    Node fake;
    fake.k = N_NOP;  // placeholder: expr delivers pre_val for it
    fake.ty = lt;
    Node* save_node = pre_node;
    V save_val = pre_val;
    pre_node = &fake;
    pre_val = cur;
    Node n = *calc;
    // calc->a is (a conversion of) l; replace it by the placeholder
    Node conv;
    if (calc->a->k == N_CAST) {
      conv = *calc->a;
      conv.a = &fake;
      n.a = &conv;
    } else {
      n.a = &fake;
    }
    n.b = b;
    n.k = k;
    n.ty = ct;
    V r = expr_pre(&n);
    pre_node = save_node;
    pre_val = save_val;
    return r;
  }
  Node* pre_node = nullptr;
  V pre_val;
  V expr_pre(Node* n) {
    // like expr, but pre_node delivers pre_val (past the cfold guard: a placeholder is not a number node value)
    return expr(n);
  }

  V incdec(Node* e, bool want) {
    bool inc = e->k == N_PREINC || e->k == N_POSTINC;
    bool post = e->k == N_POSTINC || e->k == N_POSTDEC;
    Node* l = e->a;
    TypeP t = unqual(l->ty);
    long long step = is_ptr(t) ? esize(t) : 1;
    int s = tsize(t);
    if (t->k == TY_BOOL || (l->k == N_MEMBER && l->mem->bit_width >= 0) || t64(t)) {
      // general via +=/-= 1
      Node one;
      one.k = N_NUM;
      one.val = 1;
      one.ty = t64(t) ? ty_llong() : ty_int();
      Node calc;
      calc.k = inc ? N_ADD : N_SUB;
      calc.ty = t64(t) ? t : ty_int();
      Node conv;
      conv.k = N_CAST;
      conv.a = l;
      conv.ty = calc.ty;
      calc.a = t64(t) ? l : &conv;
      calc.b = &one;
      Node op;
      op.k = N_OPASSIGN;
      op.val = calc.k;
      op.a = l;
      op.b = &one;
      op.c = &calc;
      op.ty = t;
      op.file = e->file;
      op.line = e->line;
      if (!post || !want) return opassign(&op, want);
      V old = expr(l);
      if (t64(t)) old = own64(old);
      else old = V{Op::reg(dreg(old, s, true)), Op(), true};
      opassign(&op, false);
      return old;
    }
    Op d = loc(l, 0, true);
    StoreTy stg(store_ty, l->ty, store_lv, l);
    V old;
    if (post && want) {
      int r = isAop(d) ? na() : nd(s);
      mov(s, d, Op::reg(r));
      old = V{Op::reg(r), Op(), true};
    }
    if (step >= 1 && step <= 8) em(inc ? "addq" : "subq", szc(s), Op::imm(step), d);
    else if (isAop(d) && fits16(step)) em("lea", 'l', Op::ind(d.r, inc ? step : -step), d);
    else em(inc ? "add" : "sub", szc(s), Op::imm(step), d);
    if (!want) return V{};
    if (post) return old;
    if (d.k == Op::REG) return V{d};
    return load_mem(d, l->ty);
  }

  // ---- Calls
  static bool struct_in_regs(TypeP t) {
    int s = unqual(t)->size;
    return s == 1 || s == 2 || s == 4 || s == 8;
  }
  int new_slot(int size, int align, const std::string& name = "") {
    Slot s;
    s.size = size;
    s.align = align;
    s.name = name;
    F.slots.push_back(s);
    return (int)F.slots.size() - 1;
  }

  // Inlined call: arguments (right to left as in the call) into new registers of the parameters (constant
  // arguments as constants if the body never writes the parameter), generate the body here; return writes the
  // result register and jumps to the end label. Body only "return expression;": the expression itself stands at the
  // call site (value, condition, constant), as gcc after inlining.
  struct InlFrame {
    std::vector<std::pair<const Obj*, int>> saved;
    std::vector<std::pair<const Obj*, std::optional<long long>>> csaved;
    std::map<IdxKey, int> idx;   // State of the caller: stays valid after the body (the body never writes its
    std::map<std::pair<std::string, IdxKey>, int> adr;   // register variables and the state registers)
  };
  Node* ret_expr(const Obj* ci) {
    if (!ci->locals.empty() || !ci->body || ci->body->k != N_BLOCK) return nullptr;
    Node* r = nullptr;
    for (Node* x : ci->body->list) {
      if (x->k == N_NOP) continue;
      if (r || x->k != N_RETURN || !x->a) return nullptr;
      r = x;
    }
    if (!r) return nullptr;
    TypeP rt = unqual(unqual(ci->ty)->base), et = unqual(r->a->ty);
    if (!scalar_t(et) || is_ptr(rt) != is_ptr(et)) return nullptr;
    if (!is_ptr(rt) && (tsize(rt) != tsize(et) || tsigned(rt) != tsigned(et))) return nullptr;
    return r->a;
  }
  InlFrame inl_enter(Node* e, const Obj* ci) {
    InlFrame fr;
    std::vector<int> av(e->list.size());
    std::vector<std::pair<const Obj*, long long>> consts;
    for (size_t i = e->list.size(); i-- > 0;) {
      Node* a = e->list[i];
      cur_node = a;
      TypeP pt = unqual(ci->params[i]->ty);
      int s = is_ptr(pt) ? 4 : tsize(pt);
      long long cv;
      if (!is_ptr(pt) && a->ty && scalar_t(a->ty) && cfold(a, cv) && !writes_var(ci->body, ci->params[i])) {
        consts.push_back({ci->params[i], wrapv(cv, s, tsigned(pt))});
        av[i] = -1;
        continue;
      }
      V v = expr(a);
      int r = is_ptr(pt) ? na() : nd(s);
      mov(s, v.o, Op::reg(r));
      av[i] = r;
    }
    auto save = [&](const Obj* o) {
      auto it = vreg.find(o);
      fr.saved.push_back({o, it == vreg.end() ? -1 : it->second});
    };
    for (size_t i = 0; i < ci->params.size(); ++i) {
      const Obj* p = ci->params[i];
      auto old = cparam.find(p);
      fr.csaved.push_back({p, old == cparam.end() ? std::nullopt : std::optional<long long>(old->second)});
      cparam.erase(p);
      save(p);
      if (av[i] >= 0) vreg[p] = av[i];
      else vreg.erase(p);
    }
    for (auto& c : consts) cparam[c.first] = c.second;
    for (const Obj* o : ci->locals) {
      if (!o->asm_reg.empty()) continue;   // fixed register, not a virtual one (otherwise asm copies from an empty one)
      save(o);
      vreg[o] = is_ptr(unqual(o->ty)) ? na() : nd(tsize(unqual(o->ty)));
    }
    if (!getenv("JAGC_NOINLKEEP")) { fr.idx = idx_cache; fr.adr = adr_cache; }
    idx_cache.clear();
    adr_cache.clear();
    return fr;
  }
  void inl_leave(InlFrame& fr, Node* e) {
    for (auto it = fr.saved.rbegin(); it != fr.saved.rend(); ++it) {
      if (it->second < 0) vreg.erase(it->first);
      else vreg[it->first] = it->second;
    }
    for (auto& c : fr.csaved) {
      if (c.second) cparam[c.first] = *c.second;
      else cparam.erase(c.first);
    }
    idx_cache = fr.idx;
    adr_cache = fr.adr;
    cur_line = -1;
    cur_node = e;
  }
  const Obj* inl_callee(Node* e) {
    const Obj* ci = g.inline_target(e);
    return ci && ci != fn ? ci : nullptr;
  }
  V inline_call(Node* e, const Obj* ci, bool want) {
    TypeP rt = unqual(unqual(ci->ty)->base);
    InlFrame fr = inl_enter(e, ci);
    if (Node* r = ret_expr(ci)) {
      V v = expr(r, want);
      inl_leave(fr, e);
      return want ? v : V{};
    }
    InlCtx c{nl(), -1, 0};
    if (rt->k != TY_VOID) {
      c.rs = is_ptr(rt) ? 4 : tsize(rt);
      c.rv = is_ptr(rt) ? na() : nd(c.rs);
    }
    inl.push_back(c);
    stmt(ci->body);
    label(c.exit);
    inl.pop_back();
    inl_leave(fr, e);
    if (c.rv < 0 || !want) return V{};
    return V{Op::reg(c.rv), Op(), true};
  }

  V call(Node* e, bool want) {
    if (const Obj* ci = inl_callee(e)) return inline_call(e, ci, want);
    Node* f = e->a;
    TypeP ft = unqual(f->ty);
    if (ft->k == TY_PTR) ft = unqual(ft->base);
    TypeP rt = unqual(ft->base);
    std::string direct;
    if (f->k == N_ADDR && f->a->k == N_VAR && unqual(f->a->ty)->k == TY_FUNC) {
      g.referenced.insert(f->a->obj);
      direct = g.name_of(f->a->obj);
    }
    // struct result in memory: space at the caller, pointer in a0
    int rslot = -1;
    bool hidden = false;
    if (is_blob(rt)) {
      rslot = new_slot(rt->size, 2, "ergebnis");
      hidden = !struct_in_regs(rt);
    }
    int pushed = 0;
    ++arg_depth;
    for (size_t i = e->list.size(); i-- > 0;) {
      Node* a = e->list[i];
      cur_node = a;
      TypeP at = unqual(a->ty);
      if (is_blob(at)) {
        int sz = (at->size + 3) & ~3;
        Op src = addr_of(a);
        em("lea", 'l', Op::ind(SP, -sz), Op::reg(SP));
        push += sz;
        pushed += sz;
        int off = at->size < 4 ? 4 - at->size : 0;
        Op dst = Op::ind(SP, off);
        copy_mem(dst, src, at->size, at->align);
        continue;
      }
      if (t64(at)) {
        V v = load64(expr(a));
        push_val(V{v.o}, 4, true);
        push_val(V{v.hi}, 4, true);
        pushed += 8;
        continue;
      }
      V v = expr(a);
      push_val(v, tsize(at), tsigned(at));
      pushed += 4;
    }
    std::vector<int> uses;
    if (hidden) {
      em("lea", 'l', Op::frame(rslot), Op::reg(A0));
      uses.push_back(A0);
    }
    if (!direct.empty()) {
      call_sym(direct, uses, f->a->obj);
      // call of a function that does not return (detected as gcc): unreachable afterwards (jsr with v = 2)
      if (g.noreturn.count(f->a->obj)) F.code.back().v = 2;
    } else {
      V fv = expr(f);
      int a = areg(fv);
      MI m;
      m.op = "jsr";
      m.a = Op::ind(a, 0);
      m.push = push;
      m.xuse = uses;
      m.xdef = {D0, D1, A0, A1};
      push_mi(m);
    }
    --arg_depth;
    pop(pushed);
    if (rt->k == TY_VOID) return V{};
    if (is_blob(rt)) {
      if (!hidden) {
        int s = rt->size;
        if (s == 8) {
          em("move", 'l', Op::reg(D0), Op::frame(rslot));
          em("move", 'l', Op::reg(D1), Op::frame(rslot, 4));
        } else {
          em("move", szc(s), Op::reg(D0), Op::frame(rslot));
        }
      }
      return V{Op::frame(rslot)};
    }
    if (t64(rt)) {
      int hi = nd(), lo = nd();
      em("move", 'l', Op::reg(D0), Op::reg(hi));
      em("move", 'l', Op::reg(D1), Op::reg(lo));
      return V{Op::reg(lo), Op::reg(hi), true};
    }
    if (!want) return V{};
    int s = tsize(rt);
    int r = is_ptr(rt) ? na() : nd(s);
    em("move", szc(s == 1 ? 1 : s), Op::reg(D0), Op::reg(r));
    if (is_ptr(rt)) {
      F.code.back().sz = 'l';
    }
    return V{Op::reg(r), Op(), true};
  }

  // ---- Inline assembler
  void asm_stmt(Node* n) {
    MI m;
    m.op = "ASM";
    m.cmt = n->asm_text;
    std::vector<std::pair<Op, Node*>> writeback;   // output temporary -> lvalue
    std::vector<std::pair<int, int>> phys_out;     // phys -> vreg after the instruction
    auto mem_regs = [&](const Op& o) {
      if (o.k == Op::IND || o.k == Op::IDX || o.k == Op::POSTINC || o.k == Op::PREDEC) {
        m.xuse.push_back(o.r);
        if (o.k == Op::IDX) m.xuse.push_back(o.x);
      }
    };
    auto has = [](const std::string& c, char ch) { return c.find(ch) != std::string::npos; };
    std::vector<Op> outs;
    for (auto& ao : n->asm_out) {
      const std::string& c = ao.constraint;
      Node* l = ao.e;
      bool rw = has(c, '+');
      if (has(c, 'm') && !has(c, 'd') && !has(c, 'a') && !has(c, 'r')) {
        Op d = addr_of(l, 0, true);
        mem_regs(d);
        outs.push_back(d);
        continue;
      }
      // register variable with a fixed register
      if (l->k == N_VAR && l->obj->asm_reg.size()) {
        int p = phys_reg(l->obj->asm_reg);
        if (in_reg(l->obj)) {
          if (rw) em("move", 'l', Op::reg(vreg[l->obj]), Op::reg(p));
          phys_out.push_back({p, vreg[l->obj]});
        }
        if (rw) m.xuse.push_back(p);
        m.xdef.push_back(p);
        outs.push_back(Op::reg(p));
        continue;
      }
      int s = tsize(l->ty);
      int r = has(c, 'a') ? na() : nd(s);
      if (rw) {
        V v = expr(l);
        mov(s, v.o, Op::reg(r));
        m.xuse.push_back(r);
      }
      m.xdef.push_back(r);
      outs.push_back(Op::reg(r));
      writeback.push_back({Op::reg(r), l});
    }
    std::vector<Op> ins;
    for (auto& ai : n->asm_in) {
      const std::string& c = ai.constraint;
      Node* x = ai.e;
      if (x->k == N_VAR && x->obj->asm_reg.size()) {
        int p = phys_reg(x->obj->asm_reg);
        if (in_reg(x->obj)) em("move", 'l', Op::reg(vreg[x->obj]), Op::reg(p));
        m.xuse.push_back(p);
        ins.push_back(Op::reg(p));
        continue;
      }
      if (c.size() && isdigit((unsigned char)c[0])) {
        // bound to output N
        int k = c[0] - '0';
        V v = expr(x);
        mov(tsize(x->ty), v.o, outs[k]);
        if (outs[k].k == Op::REG) m.xuse.push_back(outs[k].r);
        ins.push_back(outs[k]);
        continue;
      }
      long long cv;
      if ((has(c, 'i') || has(c, 'n')) && cfold(x, cv)) { ins.push_back(Op::imm(cv)); continue; }
      if (has(c, 'm') && !has(c, 'd') && !has(c, 'r') && !has(c, 'g')) {
        Op d = addr_of(x, 0, true);
        mem_regs(d);
        ins.push_back(d);
        continue;
      }
      V v = expr(x);
      int s = tsize(x->ty);
      if ((has(c, 'm') || has(c, 'g')) && v.o.is_mem() && v.o.k != Op::POSTINC && v.o.k != Op::PREDEC) {
        mem_regs(v.o);
        ins.push_back(v.o);
        continue;
      }
      if (has(c, 'a')) {
        int r = areg(v);
        m.xuse.push_back(r);
        ins.push_back(Op::reg(r));
        continue;
      }
      int r = dreg(v, s);
      m.xuse.push_back(r);
      ins.push_back(Op::reg(r));
    }
    for (auto& o : outs) m.ops.push_back(o);
    for (auto& o : ins) m.ops.push_back(o);
    for (auto& cl : n->asm_clobber) {
      if (cl == "cc" || cl == "memory") continue;
      m.xdef.push_back(phys_reg(cl));
    }
    m.push = push;
    push_mi(m);
    for (auto& pv : phys_out) em("move", 'l', Op::reg(pv.first), Op::reg(pv.second));
    for (auto& wb : writeback) {
      Node* l = wb.second;
      int s = tsize(l->ty);
      Op d = loc(l, 0, true);
      mov(s, wb.first, d);
    }
  }

  // ---- Statements
  void line_mark(Node* s) {
    if (s->line <= 0) return;
    if (s->file == cur_file && s->line == cur_line) return;
    cur_file = s->file;
    cur_line = s->line;
    MI m;
    m.op = "LINE";
    m.v = s->line;
    m.cmt = g.line_text(s->file, s->line);
    m.push = push;
    F.code.push_back(m);
  }

  void init_local(Obj* o) {
    if (!o->init) return;
    Node* blk = o->init;
    if (blk->val == 1) {
      if (in_reg(o)) mov(tsize(o->ty), Op::imm(0), Op::reg(vreg[o]));
      else zero_mem(var_mem(o), unqual(o->ty)->size, std::max(o->ty->align, o->align));
    }
    for (Node* s : blk->list) {
      // leave out zero values after zeroing
      if (blk->val == 1 && s->k == N_EXPR && s->a->k == N_ASSIGN) {
        long long c;
        if (cfold(s->a->b, c) && c == 0) continue;
      }
      stmt(s);
    }
  }

  // Precomputation of scaled indices (as gcc GCSE): before a statement of a block, for each register variable i and
  // element size es (not a power of two) count the accesses array[i] in this and the following statements, until i
  // is written or a barrier comes (loop, switch, label, asm, inlined call: idx_cache expires there anyway). At least two
  // accesses, one of them unconditional: i*es into a register now (idx_cache);
  // the value then holds in all branches afterwards, instead of multiplying anew in each branch. Only with JAGC_PRE=1
  // (a large C game: minimum cycles +0.3 to +4 k, the register pressure costs more than the saved muls).
  // Accesses array[i] with the same array base and the same index key in the rest of the current block (until the
  // index is written or a barrier): with only one, the address state (movea + adda.l #) does not pay.
  const std::vector<Node*>* cur_blk = nullptr;
  size_t cur_k = 0;
  void same_elem(Node* n, const std::string& sb, const IdxKey& key, int& c) {
    if (!n) return;
    if (n->k == N_ADD && n->a && n->b && n->a->ty && n->b->ty && is_ptr(n->a->ty) && !is_ptr(n->b->ty)) {
      IdxKey k2{};
      if (idx_key(n->b, esize(n->a->ty), k2) && !(k2 < key) && !(key < k2)) {
        std::string s2;
        node_sig(n->a, s2);
        if (s2 == sb) ++c;
      }
    }
    for (Node* x : {n->a, n->b, n->c, n->d}) same_elem(x, sb, key, c);
    for (Node* x : n->list) same_elem(x, sb, key, c);
    if (n->k == N_DECL && n->obj && n->obj->init) same_elem(n->obj->init, sb, key, c);
  }
  // Lookahead for the field load cache: how often the same field (same spelling) is read in this and the
  // following statements of the block, up to a statement with a write or call (at most 8)
  static bool fld_sto(Node* n) {
    if (!n) return false;
    switch (n->k) {
      case N_ASSIGN: case N_OPASSIGN: case N_PREINC: case N_PREDEC: case N_POSTINC: case N_POSTDEC: case N_CALL:
      case N_ASM: case N_STMTEXPR:
        return true;
      default: break;
    }
    for (Node* x : {n->a, n->b, n->c, n->d})
      if (fld_sto(x)) return true;
    for (Node* x : n->list)
      if (fld_sto(x)) return true;
    if (n->k == N_DECL && n->obj && n->obj->init && fld_sto(n->obj->init)) return true;
    return false;
  }
  // like fld_sto, but writes that e does not hit by the access path (another struct field, a register variable that
  // does not occur in e) do not stop the lookahead (JAGC_FLDAP)
  bool fld_sto_ap(Node* n, Node* e) {
    if (!n) return false;
    switch (n->k) {
      case N_ASSIGN: case N_OPASSIGN: case N_PREINC: case N_PREDEC: case N_POSTINC: case N_POSTDEC: {
        Node* l = n->a;
        bool harmless = l && ((l->k == N_VAR && l->obj && in_reg(l->obj) && !mentions(e, l->obj)) ||
                              (l->k == N_MEMBER && !ap_may_alias(l, e)));
        if (!harmless) return true;
        break;
      }
      case N_CALL: case N_ASM: case N_STMTEXPR:
        return true;
      default: break;
    }
    for (Node* x : {n->a, n->b, n->c, n->d})
      if (fld_sto_ap(x, e)) return true;
    for (Node* x : n->list)
      if (fld_sto_ap(x, e)) return true;
    if (n->k == N_DECL && n->obj && n->obj->init && fld_sto_ap(n->obj->init, e)) return true;
    return false;
  }
  void fld_cnt(Node* n, Node* e, const std::string& se, int& c) {
    if (!n || c >= 2) return;
    if (n->k == e->k && n->mem == e->mem && n->ty && tsize(n->ty) == tsize(e->ty)) {
      std::string s;
      node_sig(n, s);
      if (s == se) { ++c; return; }
    }
    for (Node* x : {n->a, n->b, n->c, n->d}) fld_cnt(x, e, se, c);
    for (Node* x : n->list) fld_cnt(x, e, se, c);
    if (n->k == N_DECL && n->obj && n->obj->init) fld_cnt(n->obj->init, e, se, c);
  }
  int fld_count(Node* e) {
    if (!cur_blk) return 1;
    std::string se;
    node_sig(e, se);
    int c = 0;
    for (size_t k = cur_k; k < cur_blk->size() && k < cur_k + 8; ++k) {
      Node* x = (*cur_blk)[k];
      if (k > cur_k && pre_barrier(x)) break;
      fld_cnt(x, e, se, c);
      if (c >= 2 || (k > cur_k && (fld_ap ? fld_sto_ap(x, e) : fld_sto(x)))) break;
    }
    return c;
  }
  int count_same_elem(Node* base, const IdxKey& key) {
    if (!cur_blk) return 2;
    std::string sb;
    node_sig(base, sb);
    int c = 0;
    for (size_t k = cur_k; k < cur_blk->size(); ++k) {
      Node* x = (*cur_blk)[k];
      if (k > cur_k && pre_barrier(x)) break;
      same_elem(x, sb, key, c);
      if (c >= 2 || writes_var(x, key.o)) break;
    }
    return c;
  }
  struct PreUse { Node* idx = nullptr; long long es = 0; int n = 0; bool uncond = false; };
  std::vector<IdxKey> pre_seq;
  bool pre_barrier(Node* n) {
    if (!n) return false;
    switch (n->k) {
      case N_WHILE: case N_DO: case N_FOR: case N_LABEL: case N_ASM: case N_STMTEXPR: case N_COMPUTED_GOTO:
        return true;
      default: break;
    }
    for (Node* x : {n->a, n->b, n->c, n->d})
      if (pre_barrier(x)) return true;
    for (Node* x : n->list)
      if (pre_barrier(x)) return true;
    if (n->k == N_DECL && n->obj && n->obj->init && pre_barrier(n->obj->init)) return true;
    return false;
  }
  void pre_count(Node* n, bool cond, std::map<IdxKey, PreUse>& m) {
    if (!n) return;
    switch (n->k) {
      case N_IF:
        pre_count(n->a, cond, m);
        pre_count(n->b, true, m);
        pre_count(n->c, true, m);
        return;
      case N_COND:
        pre_count(n->a, cond, m);
        pre_count(n->b, true, m);
        pre_count(n->c, true, m);
        return;
      case N_LOGAND: case N_LOGOR:
        pre_count(n->a, cond, m);
        pre_count(n->b, true, m);
        return;
      case N_SWITCH:   // jump table/comparisons pass the state on to every case label (note_jump)
        pre_count(n->a, cond, m);
        pre_count(n->b, true, m);
        return;
      case N_ADD:
        if (n->a && n->b && n->a->ty && n->b->ty && is_ptr(n->a->ty) && !is_ptr(n->b->ty)) {
          long long es = esize(n->a->ty);
          IdxKey key{};
          if (es > 1 && log2exact((unsigned long long)es) < 0 && idx_key(n->b, es, key)) {
            PreUse& u = m[key];
            if (!u.idx) { u.idx = n->b; u.es = es; pre_seq.push_back(key); }
            ++u.n;
            if (!cond) u.uncond = true;
          }
        }
        break;
      default: break;
    }
    for (Node* x : {n->a, n->b, n->c, n->d}) pre_count(x, cond, m);
    for (Node* x : n->list) pre_count(x, cond, m);
    if (n->k == N_DECL && n->obj && n->obj->init) pre_count(n->obj->init, cond, m);
  }
  void pre_index(const std::vector<Node*>& L, size_t k0) {
    static const bool off = getenv("JAGC_PRE") == nullptr;   // experiment (costs more than it saves)
    if (off) return;
    std::map<IdxKey, PreUse> tot;
    std::vector<IdxKey> order;   // first occurrence: fixed order, never by pointer values (otherwise the code differs per run)
    std::set<const Obj*> dead;
    for (size_t k = k0; k < L.size(); ++k) {
      Node* x = L[k];
      if (pre_barrier(x)) break;
      std::map<IdxKey, PreUse> m;
      pre_seq.clear();
      pre_count(x, false, m);
      for (const IdxKey& key : pre_seq) {
        const PreUse& u = m[key];
        if (dead.count(key.o)) continue;
        if (writes_var(x, key.o)) continue;   // written in the same statement: do not count
        PreUse& t = tot[key];
        if (!t.idx) { t.idx = u.idx; t.es = u.es; order.push_back(key); }
        t.n += u.n;
        t.uncond = t.uncond || u.uncond;
      }
      for (auto& [key, u] : tot)
        if (writes_var(x, key.o)) dead.insert(key.o);
      for (auto& [key, u] : m)
        if (writes_var(x, key.o)) dead.insert(key.o);
    }
    for (const IdxKey& key : order) {
      const PreUse& u = tot[key];
      static const bool pc = getenv("JAGC_PRECOND") != nullptr;   // experiment: also 3 conditional-only accesses
      if (((u.n >= 2 && u.uncond) || (pc && u.n >= 3)) && !idx_cache.count(key)) scaled_index(u.idx, u.es, false);
    }
  }
  void stmt(Node* s, Obj* init_of = nullptr) {
    if (!s) return;
    cur_node = s;
    if (init_of) {
      // initializer of a compound literal
      for (Node* x : s->list) stmt(x);
      return;
    }
    switch (s->k) {
      case N_BLOCK: {
        auto sv_blk = cur_blk;
        auto sv_k = cur_k;
        cur_blk = &s->list;
        for (size_t k = 0; k < s->list.size(); ++k) {
          cur_k = k;
          Node* x = s->list[k];
          if ((x->k == N_CASE || x->k == N_DEFAULT) && x->b && getenv("JAGC_PRE")) {
            // precompute after the case label (before it the value would expire at the label)
            label(case_labels.at(x));
            std::vector<Node*> rest{x->b};
            rest.insert(rest.end(), s->list.begin() + k + 1, s->list.end());
            pre_index(rest, 0);
            stmt(x->b);
          } else {
            pre_index(s->list, k);
            stmt(x);
          }
          if (!once_const.empty())
            if (auto oc = once_const.find(x); oc != once_const.end()) cparam[oc->second.first] = oc->second.second;
        }
        cur_blk = sv_blk;
        cur_k = sv_k;
        return;
      }
      case N_DECL:
        line_mark(s);
        init_local(s->obj);
        return;
      case N_EXPR:
        line_mark(s);
        if (s->a) expr(s->a, false);
        return;
      case N_NOP: return;
      case N_IF: {
        line_mark(s);
        std::string Le = nl(), Lx = nl();
        branch(s->a, false, Le);
        { FqScope fs(cur_fq, 0.5f); stmt(s->b); }
        if (s->c) {
          jump("ra", Lx);
          label(Le);
          { FqScope fs(cur_fq, 0.5f); stmt(s->c); }
          label(Lx);
        } else {
          label(Le);
        }
        return;
      }
      case N_WHILE: {
        line_mark(s);
        std::string Lt = nl(), Lc = nl(), Lb = nl();
        long long c;
        bool always = cfold(s->a, c) && c;
        auto lbs = lb_enter(s->b, s->a);
        auto lcs = lc_enter(s->a, s->b, nullptr);
        if (!always) {
          if (loop_hdr_copy(s->a)) branch(s->a, false, Lb);
          else jump("ra", Lc);
        }
        label(Lt, true);
        brk.push_back(Lb);
        cont.push_back(Lc);
        stmt(s->b);
        brk.pop_back();
        cont.pop_back();
        label(Lc);
        cur_line = -1;
        if (always) jump("ra", Lt);
        else branch(s->a, true, Lt);
        label(Lb);
        lc_leave(lcs);
        lb_leave(lbs);
        return;
      }
      case N_DO: {
        line_mark(s);
        std::string Lt = nl(), Lc = nl(), Lb = nl();
        auto lbs = lb_enter(s->b, s->a);
        auto lcs = lc_enter(s->a, s->b, nullptr);
        label(Lt, true);
        brk.push_back(Lb);
        cont.push_back(Lc);
        stmt(s->b);
        brk.pop_back();
        cont.pop_back();
        label(Lc);
        branch(s->a, true, Lt);
        label(Lb);
        lc_leave(lcs);
        lb_leave(lbs);
        return;
      }
      case N_FOR: {
        line_mark(s);
        Node* const s_orig = s;
        if (s->d) stmt(s->d);
        // for (...; --k >= e; ) (without step): --k once before the loop, condition k >= e, step --k. Same
        // behavior (also with continue), but induction pointers and dbra apply (as gcc)
        if (!getenv("JAGC_NODNLOOP") && !s->c && s->a && (s->a->k == N_GE || s->a->k == N_GT) && s->a->a &&
            s->a->a->k == N_PREDEC && s->a->a->a && s->a->a->a->k == N_VAR && s->a->a->a->obj &&
            is_integer(unqual(s->a->a->a->ty)) && !mentions(s->a->b, s->a->a->a->obj)) {
          Node* c2 = new Node(*s->a);
          c2->a = s->a->a->a;
          Node* s2 = new Node(*s);
          s2->a = c2;
          s2->c = s->a->a;
          s2->d = nullptr;
          expr(s2->c, false);
          s = s2;
        }
        // Induction pointers: for each array[p] in the body an address register that runs with p by the element size
        std::vector<std::pair<Node*, long long>> ivs;
        const Obj* ivp = nullptr;
        int dir = getenv("JAGC_NOIV") ? 0 : iv_step(s->c, ivp);
        iv_body = s->b;
        iv_stepn = s->c;
        if (getenv("JAGC_IVDBG")) {
          std::vector<Node*> u0;
          if (ivp) iv_collect(s->b, ivp, u0);
          fprintf(stderr, "for l%d: c=%d dir=%d p=%s writes=%d label=%d uses=%d\n", s->line, s->c ? (int)s->c->k : -1, dir,
                  ivp ? ivp->name.c_str() : "-", ivp ? (int)writes_var(s->b, ivp) : -1, (int)has_user_label(s->b), (int)u0.size());
        }
        if (dir && !writes_var(s->b, ivp) && !iv_label_block(s->b)) {
          std::vector<Node*> uses;
          iv_collect(s->b, ivp, uses);
          std::map<std::pair<std::string, long long>, int> made;   // same array, same size: one register
          for (Node* u : uses) {
            auto base = [](Node* x) {
              return (x->k == N_ADDR || x->k == N_CAST) && x->a && unqual(x->a->ty)->k == TY_ARRAY ? x->a : x;
            };
            (void)base;
            std::string sg;
            node_sig(u, sg);
            auto key = std::make_pair(sg, iv_match(u, ivp));
            auto it = made.find(key);
            if (it != made.end()) { ivmap[u] = it->second; continue; }
            static const size_t ivmax = getenv("JAGC_IVMAX") ? atoi(getenv("JAGC_IVMAX")) : 3;
            if (made.size() >= ivmax) continue;      // register pressure: at most three pointers per loop (JAGC_IVMAX)
            // constant start value (p = c in the initialization): array + c*size as a constant (lea)
            long long c0;
            bool kon = iv_init_const(s->d, ivp, c0);
            if (kon) cparam[ivp] = c0;
            V v = expr(u);
            if (kon) cparam.erase(ivp);
            int r = na();
            mov(4, v.o, Op::reg(r));
            made[key] = r;
            ivmap[u] = r;
            ivs.push_back({u, key.second});
          }
        }
        // Counter removal (default, JAGC_NOIVX disables): for (p = ..; p < E; p++), p in the body only in induction pointers, dead after the loop:
        // end pointer r0 + (E - p) * size before the loop, condition cmpa.l end,r0, p++ is dropped (as gcc:
        // cmpal end,ptr). E loop-invariant, 32 bit signed like p.
        int ivx_end = -1, ivx_r0 = -1;
        static const bool ivx_on = getenv("JAGC_NOIVX") == nullptr;   // default
        if (ivx_on && dir == 1 && !ivs.empty() && s->a && s->a->k == N_LT && s->a->a && s->a->a->k == N_VAR &&
            s->a->a->obj == ivp && s->a->b && tsize(ivp->ty) == 4 && is_integer(unqual(ivp->ty)) &&
            !is_unsigned(ivp->ty) && tsize(s->a->b->ty) == 4 && is_integer(unqual(s->a->b->ty)) &&
            !is_unsigned(s->a->b->ty) && iv_inv(s->a->b, ivp) && ivp->is_local && !ivp->is_static && fn->body &&
            !has_user_label(fn->body) && contains(fn->body, s_orig) && dead_outside(fn->body, s_orig, ivp)) {
          std::vector<Node*> uses;
          iv_collect(s->b, ivp, uses);
          int in_uses = 0;
          bool all = true;
          for (Node* u : uses) { in_uses += count_obj(u, ivp); all = all && ivmap.count(u); }
          if (all && in_uses == count_obj(s->b, ivp)) {
            ivx_r0 = ivmap.at(ivs[0].first);
            int t = nd();
            mov(4, expr(s->a->b).o, Op::reg(t));
            long long p0;
            if (!iv_init_const(s->d, ivp, p0)) em("sub", 'l', expr(s->a->a).o, Op::reg(t));
            else if (p0 >= 1 && p0 <= 8) em("subq", 'l', Op::imm(p0), Op::reg(t));
            else if (p0) em("sub", 'l', Op::imm(p0), Op::reg(t));
            mul_const(t, ivs[0].second);
            ivx_end = na();
            em("move", 'l', Op::reg(ivx_r0), Op::reg(ivx_end));
            em("add", 'l', Op::reg(t), Op::reg(ivx_end));
          }
        }
        std::string Lt = nl(), Lc = nl(), Lb = nl(), Lk = nl();
        long long c;
        bool always = !s->a || (cfold(s->a, c) && c);
        auto lbs = lb_enter(s->b, s->a);
        auto lcs = lc_enter(s->a, s->b, s->c);
        if (!always) {
          if (loop_hdr_copy(s->a) && (getenv("JAGC_NOENTRYT") || !entry_true(s))) branch(s->a, false, Lb);
          else jump("ra", Lk);
        }
        const size_t body0 = F.code.size();
        label(Lt, true);
        brk.push_back(Lb);
        cont.push_back(Lc);
        stmt(s->b);
        brk.pop_back();
        cont.pop_back();
        // Default (JAGC_NOIVPI disables): first access of an induction pointer as (An)+ if it lies before every jump in the body
        // and the pointer does not otherwise occur in the body (as gcc); the addq at the end is dropped. The
        // pointer belongs to this loop only, incrementing earlier is equivalent also with continue/break.
        std::set<int> iv_pi;
        static const bool ivpi = getenv("JAGC_NOIVPI") == nullptr;   // default
        if (ivpi && dir == 1) {
          auto& C = F.code;
          for (auto& iv : ivs) {
            int r = ivmap.at(iv.first);
            long long st = iv.second;
            if (st != 1 && st != 2 && st != 4) continue;
            auto ment = [&](const Op& o) {
              return (o.k == Op::REG || o.k == Op::IND || o.k == Op::POSTINC || o.k == Op::PREDEC || o.k == Op::IDX) &&
                     (o.r == r || (o.k == Op::IDX && o.x == r));
            };
            size_t first = SIZE_MAX;
            bool bad = false;
            for (size_t q = body0; q < C.size() && !bad; ++q) {
              const MI& m = C[q];
              if (m.op == "LINE" || (m.op == "LABEL" && q == body0)) continue;
              if (m.op == "ASM" || m.op == "SWTAB") { bad = true; break; }
              bool hit = ment(m.a) || ment(m.b);
              for (auto& o : m.ops) hit = hit || ment(o);
              if (first == SIZE_MAX) {
                if (m.op == "LABEL" || is_branch(m.op) || m.op == "jsr") { if (hit) bad = true; else { bad = true; } break; }
                if (!hit) continue;
                const Op& x = ment(m.a) ? m.a : m.b;
                int sz = m.sz == 'b' ? 1 : m.sz == 'w' ? 2 : m.sz == 'l' ? 4 : 0;
                if ((ment(m.a) && ment(m.b)) || x.k != Op::IND || x.v != 0 || sz != st || m.op == "lea" ||
                    m.op == "pea" || m.op == "jsr" || !m.ops.empty())
                  { bad = true; break; }
                first = q;
              } else if (hit) bad = true;
            }
            if (bad || first == SIZE_MAX) continue;
            MI& m = C[first];
            (m.a.k == Op::IND && m.a.r == r ? m.a : m.b) = Op::postinc(r);
            iv_pi.insert(r);
          }
        }
        label(Lc);
        if (s->c && ivx_end < 0) { cur_node = s; expr(s->c, false); }
        std::set<int> ivregs;
        for (auto& iv : ivs) ivregs.insert(ivmap.at(iv.first));
        for (auto& iv : ivs) {
          long long st = dir * iv.second;
          int r = ivmap.at(iv.first);
          if (iv_pi.count(r)) continue;
          if (st >= 1 && st <= 8) em("addq", 'l', Op::imm(st), Op::reg(r));
          else if (st <= -1 && st >= -8) em("subq", 'l', Op::imm(-st), Op::reg(r));
          else em("lea", 'l', Op::ind(r, st), Op::reg(r));
        }
        for (auto it = ivmap.begin(); it != ivmap.end();) it = ivregs.count(it->second) ? ivmap.erase(it) : std::next(it);
        label(Lk);
        if (always) jump("ra", Lt);
        else if (ivx_end >= 0) { em("cmp", 'l', Op::reg(ivx_end), Op::reg(ivx_r0)); jump("lt", Lt); }
        else branch(s->a, true, Lt);
        label(Lb);
        lc_leave(lcs);
        lb_leave(lbs);
        return;
      }
      case N_BREAK: jump("ra", brk.back()); return;
      case N_CONTINUE: jump("ra", cont.back()); return;
      case N_RETURN: {
        line_mark(s);
        if (!inl.empty()) {
          InlCtx c = inl.back();
          if (c.br) {
            if (s->a) branch(s->a, c.jt, c.L);
            jump("ra", c.exit);
            return;
          }
          if (s->a) {
            if (c.rv < 0) expr(s->a, false);
            else mov(c.rs, expr(s->a).o, Op::reg(c.rv));
          }
          jump("ra", c.exit);
          return;
        }
        if (s->a) ret_value(s->a);
        jump("ra", F.exit_label);
        return;
      }
      case N_GOTO: jump("ra", user_label(s->name)); return;
      case N_LABEL:
        label(user_label(s->name), true);
        stmt(s->b);
        return;
      case N_SWITCH: switch_stmt(s); return;
      case N_CASE: case N_DEFAULT:
        label(case_labels.at(s));
        stmt(s->b);
        return;
      case N_ASM:
        line_mark(s);
        asm_stmt(s);
        return;
      default: fail("unsupported statement " + std::to_string(s->k));
    }
  }
  std::string user_label(const std::string& n) {
    auto it = user_labels.find(n);
    if (it != user_labels.end()) return it->second;
    return user_labels[n] = nl();
  }

  void ret_value(Node* e) {
    TypeP rt = unqual(unqual(fn->ty)->base);
    if (rt->k == TY_VOID) { expr(e, false); return; }
    if (is_blob(rt)) {
      Op src = addr_of(e);
      if (struct_in_regs(rt)) {
        int s = rt->size;
        if (s == 8) {
          em("move", 'l', src, Op::reg(D0));
          em("move", 'l', offset_op(src, 4), Op::reg(D1));
        } else {
          em("move", szc(s), src, Op::reg(D0));
        }
      } else {
        copy_mem(Op::ind(ret_hidden, 0), src, rt->size, rt->align);
        em("move", 'l', Op::reg(ret_hidden), Op::reg(D0));
      }
      return;
    }
    if (t64(rt)) {
      V v = load64(expr(e));
      mov(4, v.hi, Op::reg(D0));
      mov(4, v.o, Op::reg(D1));
      return;
    }
    V v = expr(e);
    int s = tsize(rt);
    if (v.o.k == Op::SYM_IMM) { em("move", 'l', v.o, Op::reg(D0)); return; }
    mov(s, v.o, Op::reg(D0));
  }

  void switch_stmt(Node* s) {
    line_mark(s);
    std::string Lb = nl();
    std::string Ld = s->default_case ? nl() : Lb;
    if (s->default_case) case_labels[s->default_case] = Ld;
    struct C { long long lo, hi; std::string l; };
    std::vector<C> cs;
    for (Node* c : s->cases) {
      std::string l = nl();
      case_labels[c] = l;
      cs.push_back({c->val, c->val2, l});
    }
    TypeP t = s->a->ty;
    int sz = tsize(t);
    bool sg = tsigned(t);
    if (t64(t)) fail("switch on 64-bit value");
    // Target per case: case A: case B: ... share the target of the innermost; case X: default: is default
    for (size_t i = 0; i < cs.size(); ++i) {
      Node* c = s->cases[i];
      while (c->b && (c->b->k == N_CASE || c->b->k == N_DEFAULT)) c = c->b;
      if (c != s->cases[i]) cs[i].l = c->k == N_DEFAULT ? Ld : case_labels.at(c);
    }
    // narrow: switch ((int)(short)x) with all cases in the range of short: cmp.w as gcc; cases outside
    // the range can never match
    Node* se = s->a;
    bool nsg;
    int ns = narrow_src(se, nsg);
    if (ns && sz == 4) {
      std::vector<C> keep;
      for (auto& c : cs) {
        long long lo = std::max(c.lo, nsg ? -(1ll << (ns * 8 - 1)) : 0ll);
        long long hi = std::min(c.hi, nsg ? (1ll << (ns * 8 - 1)) - 1 : (1ll << (ns * 8)) - 1);
        if (lo <= hi) keep.push_back({lo, hi, c.l});
      }
      cs.swap(keep);
      se = se->a;
      sz = ns;
      sg = nsg;
    }
    // cases with target default are dropped
    cs.erase(std::remove_if(cs.begin(), cs.end(), [&](const C& c) { return c.l == Ld; }), cs.end());
    V v = expr(se);
    int r = dreg(v, sz);
    std::sort(cs.begin(), cs.end(), [&](const C& a, const C& b) { return sg ? a.lo < b.lo : (unsigned long long)wrapv(a.lo, sz, false) < (unsigned long long)wrapv(b.lo, sz, false); });
    // merge neighboring values with the same target into ranges
    {
      std::vector<C> m;
      for (auto& c : cs) {
        if (!m.empty() && m.back().l == c.l && m.back().hi + 1 == c.lo) m.back().hi = c.hi;
        else m.push_back(c);
      }
      cs.swap(m);
    }
    long long n = 0;
    std::set<std::string> targets;
    for (auto& c : cs) { n += c.hi - c.lo + 1; targets.insert(c.l); }
    if (!cs.empty()) {
      long long lo = cs.front().lo, hi = cs.back().hi;
      long long range = hi - lo + 1;
      // Density as gcc -O2 for speed (ratio 10; before 3 as -Os): cases 0..131 in a large C game
      static const long long swr = getenv("JAGC_SWRATIO") ? atoll(getenv("JAGC_SWRATIO")) : 10;
      // At least 5 case groups (merged ranges) as gcc for m68k (case_values_threshold without casesi
      // = 5): a switch with groups {1}, {4,5}, {10}, {12,13} that mostly misses becomes a tree, not a table
      static const long long swmin = getenv("JAGC_SWMIN") ? atoll(getenv("JAGC_SWMIN")) : 5;
      if ((long long)cs.size() >= swmin && n >= 4 && targets.size() >= 3 && range <= swr * n + 8 && range < 8192) {
        // jump table with word offsets; index in the low word (SWTAB uses r.w or mulu.w)
        int t2 = nd(4);
        int ws = sz;
        if (sz == 1) {
          mov(1, Op::reg(r), Op::reg(t2));
          if (sg) em("ext", 'w', Op(), Op::reg(t2));
          else em("and", 'w', Op::imm(0xFF), Op::reg(t2));
          ws = 2;
        } else {
          mov(sz, Op::reg(r), Op::reg(t2));
        }
        if (lo) {
          if (lo >= 1 && lo <= 8) em("subq", szc(ws), Op::imm(lo), Op::reg(t2));
          else if (lo <= -1 && lo >= -8) em("addq", szc(ws), Op::imm(-lo), Op::reg(t2));
          else em("sub", szc(ws), Op::imm(wrapv(lo, ws, true)), Op::reg(t2));
        }
        if (ws == 4 && !fits8(range - 1)) em("cmp", 'l', Op::imm(range - 1), Op::reg(t2));
        else if (ws == 4) { int t4 = nd(); em("moveq", 'l', Op::imm(range - 1), Op::reg(t4)); em("cmp", 'l', Op::reg(t4), Op::reg(t2)); }
        else em("cmp", 'w', Op::imm(range - 1), Op::reg(t2));
        jump("hi", Ld);
        std::string Lt = nl();
        MI m;
        m.op = "SWTAB";
        m.a = Op::reg(t2);
        m.sym = Lt;
        m.push = push;
        std::vector<std::string> tab(range, Ld);
        for (auto& c : cs)
          for (long long x = c.lo; x <= c.hi; ++x) tab[x - lo] = c.l;
        for (auto& l : tab) m.ops.push_back(Op::label(l));
        if (pend && arg_depth == 0) { flush_pop(); m.push = push; }
        for (auto& l : tab) note_jump(l);
        m.xuse = {t2};
        m.xdef = {t2};
        push_mi(m);
      } else {
        // comparison tree; one comparison per node: beq case, bgt right, otherwise left (as gcc)
        auto range_test = [&](const C& c) {
          int t3 = nd(sz);
          mov(sz, Op::reg(r), Op::reg(t3));
          long long lv = wrapv(c.lo, sz, true);
          if (lv >= 1 && lv <= 8) em("subq", szc(sz), Op::imm(lv), Op::reg(t3));
          else if (lv <= -1 && lv >= -8) em("addq", szc(sz), Op::imm(-lv), Op::reg(t3));
          else if (lv) em("sub", szc(sz), Op::imm(lv), Op::reg(t3));
          cmp_imm(t3, sz, c.hi - c.lo);
          jump("ls", c.l);
        };
        std::function<void(int, int)> tree = [&](int a, int b) {
          if (b - a <= 3) {
            // The last case of a leaf jumps to default with the inverted condition (as gcc "bhis default"):
            // the usually most frequent default path saves the untaken branch
            static const bool leafinv = getenv("JAGC_NOSWLEAF") == nullptr;
            for (int i = a; i < b; ++i) {
              const C& c = cs[i];
              const bool last = leafinv && i == b - 1;
              if (c.lo == c.hi) {
                cmp_imm(r, sz, c.lo);
                if (last) { jump("ne", Ld); jump("ra", c.l); return; }
                jump("eq", c.l);
              } else if (last) {
                int t3 = nd(sz);
                mov(sz, Op::reg(r), Op::reg(t3));
                long long lv = wrapv(c.lo, sz, true);
                if (lv >= 1 && lv <= 8) em("subq", szc(sz), Op::imm(lv), Op::reg(t3));
                else if (lv <= -1 && lv >= -8) em("addq", szc(sz), Op::imm(-lv), Op::reg(t3));
                else if (lv) em("sub", szc(sz), Op::imm(lv), Op::reg(t3));
                cmp_imm(t3, sz, c.hi - c.lo);
                jump("hi", Ld);
                jump("ra", c.l);
                return;
              } else {
                range_test(c);
              }
            }
            jump("ra", Ld);
            return;
          }
          int m = (a + b) / 2;
          const C& c = cs[m];
          std::string Lr = nl();
          if (c.lo == c.hi) {
            cmp_imm(r, sz, c.lo);
            jump("eq", c.l);
            jump(sg ? "gt" : "hi", Lr);
            tree(a, m);
            label(Lr);
            tree(m + 1, b);
          } else {
            cmp_imm(r, sz, c.lo);
            jump(sg ? "ge" : "cc", Lr);
            tree(a, m);
            label(Lr);
            tree(m, b);
          }
        };
        tree(0, (int)cs.size());
      }
    } else {
      jump("ra", Ld);
    }
    brk.push_back(Lb);
    {
      std::set<std::string> tg;
      for (auto& c : cs) tg.insert(c.l);
      tg.insert(Ld);
      FqScope fs(cur_fq, 1.0f / std::max<size_t>(2, tg.size()));
      stmt(s->b);
    }
    brk.pop_back();
    label(Lb);
  }
  void cmp_imm(int r, int sz, long long v) {
    v = wrapv(v, sz, true);
    if (v == 0) em("tst", szc(sz), Op(), Op::reg(r));
    else em("cmp", szc(sz), Op::imm(v), Op::reg(r));
  }

  // ---- Function
  void run() {
    TypeP ft = unqual(fn->ty);
    TypeP rt = unqual(ft->base);
    F.name = g.name_of(fn);
    F.is_static = fn->is_static;
    F.vi.resize(NPHYS);
    for (int i = 0; i < NPHYS; ++i) F.vi[i] = {is_areg(i) ? RC_A : RC_D, 4};
    F.exit_label = nl();
    if (fn->body) { cur_node = fn->body; cur_file = -1; }
    // result via a0 (gcc m68k-elf: M68K_STRUCT_VALUE_REGNUM = a0; up to E159 wrongly a1)
    if (is_blob(rt) && !struct_in_regs(rt)) {
      ret_hidden = na();
      em("move", 'l', Op::reg(A0), Op::reg(ret_hidden));
    }
    // parameters
    long long off = 0;
    for (Obj* p : fn->params) {
      TypeP pt = unqual(p->ty);
      int s = tsize(pt);
      int step = (s + 3) & ~3;
      bool reg_ok = !p->addr_taken && !pt->is_volatile && (scalar_t(pt)) && !p->ty->is_volatile;
      if (reg_ok && t64(pt)) {
        int hi = nd(), lo = nd();
        vreg[p] = lo;
        vreg_hi[p] = hi;
        em("move", 'l', Op::arg(off), Op::reg(hi));
        em("move", 'l', Op::arg(off + 4), Op::reg(lo));
      } else if (reg_ok) {
        int r = is_ptr(pt) ? na() : nd(s);
        vreg[p] = r;
        em("move", szc(s), Op::arg(off + (s < 4 ? 4 - s : 0)), Op::reg(r));
      } else {
        argoff[p] = off + (s < 4 ? 4 - s : 0);
      }
      off += step;
    }
    F.argbytes = (int)off;
    // parameter with the same constant at all call sites (ipa-cp), provided the body never writes it
    for (Obj* p : fn->params)
      if (auto ic = g.ipcp.find(p); ic != g.ipcp.end() && vreg.count(p) && !writes_var(fn->body, p)) cparam[p] = ic->second;
    // local variables
    for (Obj* o : fn->locals) {
      TypeP t = unqual(o->ty);
      if (!o->asm_reg.empty()) continue;   // register variable with a fixed register: lives only there (loc, asm operands)
      bool reg_ok = !o->addr_taken && scalar_t(t) && !o->ty->is_volatile && !o->is_static;
      if (reg_ok && t64(t)) {
        vreg[o] = nd();
        vreg_hi[o] = nd();
      } else if (reg_ok) {
        vreg[o] = is_ptr(t) ? na() : nd(tsize(t));
      } else if (!o->is_static) {
        int al = std::max(o->ty->align, o->align);
        slot[o] = new_slot(unqual(o->ty)->size, al < 2 ? 2 : al, o->name);
      }
    }
    if (!getenv("JAGC_NOPCSE")) {
      int n = plan_ptr_cse(fn->body);
      if (n && getenv("JAGC_PCSEDBG")) fprintf(stderr, "pcse %s %d\n", fn->name.c_str(), n);
    }
    plan_once_const();
    stmt(fn->body);
    label(F.exit_label);
    MI r;
    r.op = "RET";
    r.push = push;
    if (rt->k != TY_VOID) r.xuse.push_back(D0);
    if (t64(rt) || (is_blob(rt) && rt->size == 8)) r.xuse.push_back(D1);
    push_mi(r);
  }
};

}  // namespace

bool isel_function(GenCtx& g, Obj* fn, MFunc& f) {
  ISel s(g, fn, f);
  s.run();
  return true;
}

}  // namespace jagc
