// Code generation: syntax tree -> MIR with virtual registers. Picks the cheapest instruction forms (addq/subq/moveq,
// shifts instead of multiplies, bset/bclr), keeps constants in registers in loops and shapes
// loops so that the backward jump goes through a register (jump 3 instead of jr 4 clocks).
#include <cstdint>
#include <cstdlib>
#include <algorithm>
#include <bit>
#include <functional>
#include <map>
#include <set>
#include "mfunc.h"

namespace jc {

Block& MFunc::blk(int id) {
    for (Block& b : blocks)
        if (b.id == id) return b;
    throw CompileError(0, "internal error: block missing");
}

int MFunc::index_of(int id) const {
    for (size_t i = 0; i < blocks.size(); ++i)
        if (blocks[i].id == id) return int(i);
    return -1;
}

namespace {

struct Val {
    bool is_const = false;
    int64_t c = 0;
    int reg = -1;
    bool temp = false;  // belongs to the consumer, may be overwritten
    Type ty;
    bool lit = false;   // number without its own type
    int idx = -1;       // address = reg (r14/r15) + 4 idx, for load/store only
    bool own = false;   // address certainly in Jerry's own registers or RAM (a field behind a known pointer)
};

struct VarInfo {
    int reg;
    Type ty;
    bool konst = false;  // embedded parameter with a constant argument, never written in the body
    int64_t c = 0;
    std::string prov;    // pointer always points into this named data (let s = &src[i]; s += 12 stays inside)
};

struct LoopCtx {
    int brk, cont;
    bool cont_used = false;
};

// Does the body write the name (assignment, declaration, loop variable, address taken)?
bool writes_name(const Expr* e, const std::string& n) {
    if (!e) return false;
    if (e->k == Expr::AddrOf && e->name == n) return true;
    if (writes_name(e->a.get(), n) || writes_name(e->b.get(), n)) return true;
    for (const auto& x : e->args)
        if (writes_name(x.get(), n)) return true;
    return false;
}

bool writes_name(const std::vector<StmtP>& body, const std::string& n) {
    for (const auto& s : body) {
        if ((s->k == Stmt::Var || s->k == Stmt::For) && s->name == n) return true;
        if (s->k == Stmt::Assign && s->lhs && s->lhs->k == Expr::Var && s->lhs->name == n) return true;
        if (writes_name(s->e.get(), n) || writes_name(s->lhs.get(), n) || writes_name(s->from.get(), n) ||
            writes_name(s->to.get(), n) || writes_name(s->body, n) || writes_name(s->els, n))
            return true;
    }
    return false;
}

// Origin of a pointer expression: named data (Var or &NAME), "=" + variable for arithmetic with one variable
// (p + 12), empty if unknown
std::string ptr_root(const Expr* e, const std::map<std::string, const Data*>& data) {
    if (!e) return "";
    if (e->k == Expr::AddrOf) return data.count(e->name) ? e->name : "";
    if (e->k == Expr::Var) return data.count(e->name) ? e->name : "=" + e->name;
    if (e->k == Expr::Binary && (e->op == "+" || e->op == "-")) {
        std::string r = ptr_root(e->a.get(), data);
        if (r.empty() && e->op == "+") r = ptr_root(e->b.get(), data);
        return r;
    }
    return "";
}
// Does the origin d of the name n stay the same in the whole body? Every declaration of n points into d, every assignment
// continues from n itself (p += 12, p = p + 12) or points into d; no address of n, no loop variable n.
bool prov_stable(const std::vector<StmtP>& body, const std::string& n, const std::string& d,
                 const std::map<std::string, const Data*>& data) {
    for (const auto& s : body) {
        if (s->k == Stmt::For && s->name == n) return false;
        if (s->k == Stmt::Var && s->name == n && ptr_root(s->e.get(), data) != d) return false;
        if (s->k == Stmt::Assign && s->lhs && s->lhs->k == Expr::Var && s->lhs->name == n) {
            const std::string r = ptr_root(s->e.get(), data);
            if (s->op.empty() ? (r != d && r != "=" + n) : !(s->op == "+" || s->op == "-") || (!r.empty() && r[0] != '='))
                return false;
            if (!s->op.empty() && !r.empty() && r != "=" + n) return false;   // p += q: q unknown
        }
        for (const Expr* x : {s->e.get(), s->lhs.get(), s->from.get(), s->to.get()})
            if (x && writes_name(x, n)) return false;
        if (!prov_stable(s->body, n, d, data) || !prov_stable(s->els, n, d, data)) return false;
    }
    return true;
}

// count X[c] with a fixed number c (0..32) per name
void count_const_index(const Expr* e, std::map<std::string, int>& n) {
    if (!e) return;
    if (e->k == Expr::Index && e->a && e->a->k == Expr::Var && e->b && e->b->k == Expr::Num && e->b->num >= 0 &&
        e->b->num <= 32)
        ++n[e->a->name];
    count_const_index(e->a.get(), n);
    count_const_index(e->b.get(), n);
    for (const auto& x : e->args) count_const_index(x.get(), n);
}
void count_const_index(const std::vector<StmtP>& body, std::map<std::string, int>& n) {
    for (const auto& s : body) {
        count_const_index(s->e.get(), n);
        count_const_index(s->lhs.get(), n);
        count_const_index(s->from.get(), n);
        count_const_index(s->to.get(), n);
        count_const_index(s->body, n);
        count_const_index(s->els, n);
    }
}

// Index linear in i: k * i + c with numbers k, c (i, i + c, c + i, i - c, k * i, i * k, i << s, nested).
struct Lin {
    int64_t k = 0, c = 0;
    bool ok = false;
};
Lin lin_index(const Expr* e, const std::string& i) {
    Lin r;
    if (!e) return r;
    if (e->k == Expr::Var && e->name == i) return {1, 0, true};
    if (e->k != Expr::Binary || !e->a || !e->b) return r;
    const Expr *A = e->a.get(), *B = e->b.get();
    if (e->op == "+" || e->op == "-") {
        if (B->k == Expr::Num) {
            Lin l = lin_index(A, i);
            if (l.ok) l.c += e->op == "+" ? B->num : -B->num;
            return l;
        }
        if (e->op == "+" && A->k == Expr::Num) {
            Lin l = lin_index(B, i);
            if (l.ok) l.c += A->num;
            return l;
        }
        return r;
    }
    if (e->op == "*") {
        const Expr* n = A->k == Expr::Num ? A : (B->k == Expr::Num ? B : nullptr);
        if (!n) return r;
        Lin l = lin_index(n == A ? B : A, i);
        if (l.ok) {
            l.k *= n->num;
            l.c *= n->num;
        }
        return l;
    }
    if (e->op == "<<" && B->k == Expr::Num && B->num >= 0 && B->num < 8) {
        Lin l = lin_index(A, i);
        if (l.ok) {
            l.k <<= B->num;
            l.c <<= B->num;
        }
        return l;
    }
    return r;
}

struct IndKey {
    std::string x;
    int64_t k, c;
    bool operator==(const IndKey& o) const { return x == o.x && k == o.k && c == o.c; }
};

// Collect accesses X[k i + c] with the loop variable i; other counts all other uses of i.
// k at most 8 (step 4 k fits in addq).
// Arrays of narrow values (data t: dram u16[N]) get no running longword pointer
const std::set<std::string>* g_narrow = nullptr;
void collect_index(const Expr* e, const std::string& i, std::vector<IndKey>& xs, int& other) {
    if (!e) return;
    if (e->k == Expr::Index && e->a && e->a->k == Expr::Var && e->a->name != i && !(g_narrow && g_narrow->count(e->a->name))) {
        const Lin l = lin_index(e->b.get(), i);
        if (l.ok && l.k >= 1 && l.k <= 8 && l.c > -1000 && l.c < 1000) {
            const IndKey key{e->a->name, l.k, l.c};
            if (std::find(xs.begin(), xs.end(), key) == xs.end()) xs.push_back(key);
            return;
        }
    }
    if ((e->k == Expr::Var || e->k == Expr::AddrOf) && e->name == i) ++other;
    collect_index(e->a.get(), i, xs, other);
    collect_index(e->b.get(), i, xs, other);
    for (const auto& x : e->args) collect_index(x.get(), i, xs, other);
}

void collect_index(const std::vector<StmtP>& body, const std::string& i, std::vector<IndKey>& xs, int& other) {
    for (const auto& s : body) {
        collect_index(s->e.get(), i, xs, other);
        collect_index(s->lhs.get(), i, xs, other);
        collect_index(s->from.get(), i, xs, other);
        collect_index(s->to.get(), i, xs, other);
        collect_index(s->body, i, xs, other);
        collect_index(s->els, i, xs, other);
    }
}

// Does n occur in the body in any way other than X[k i + c] with the loop variable i (then n needs its base register)?
bool uses_other(const Expr* e, const std::string& n, const std::string& i) {
    if (!e) return false;
    if (e->k == Expr::Index && e->a && e->a->k == Expr::Var && e->a->name == n && lin_index(e->b.get(), i).ok)
        return uses_other(e->b.get(), n, i);
    if ((e->k == Expr::Var || e->k == Expr::AddrOf) && e->name == n) return true;
    if (uses_other(e->a.get(), n, i) || uses_other(e->b.get(), n, i)) return true;
    for (const auto& x : e->args)
        if (uses_other(x.get(), n, i)) return true;
    return false;
}
bool uses_other(const std::vector<StmtP>& body, const std::string& n, const std::string& i) {
    for (const auto& s : body) {
        if ((s->k == Stmt::Var || s->k == Stmt::For) && s->name == n) return true;
        for (const Expr* x : {s->e.get(), s->lhs.get(), s->from.get(), s->to.get()})
            if (uses_other(x, n, i)) return true;
        if (uses_other(s->body, n, i) || uses_other(s->els, n, i)) return true;
    }
    return false;
}

// Body without jumps out of the loop and without inner loops; n counts the statements (for unrolling).
bool simple_body(const std::vector<StmtP>& body, int& n) {
    for (const auto& s : body) {
        ++n;
        if (s->k == Stmt::Break || s->k == Stmt::Continue || s->k == Stmt::Return || s->k == Stmt::While ||
            s->k == Stmt::For)
            return false;
        if (!simple_body(s->body, n) || !simple_body(s->els, n)) return false;
    }
    return true;
}

bool uses_name(const Expr* e, const std::string& n) {
    if (!e) return false;
    if ((e->k == Expr::Var || e->k == Expr::AddrOf) && e->name == n) return true;
    if (uses_name(e->a.get(), n) || uses_name(e->b.get(), n)) return true;
    for (const auto& x : e->args)
        if (uses_name(x.get(), n)) return true;
    return false;
}

bool uses_name(const std::vector<StmtP>& body, const std::string& n) {
    for (const auto& s : body) {
        if (s->k == Stmt::Var && s->name == n) return true;  // shadow: conservatively count as used
        if (uses_name(s->e.get(), n) || uses_name(s->lhs.get(), n) || uses_name(s->from.get(), n) ||
            uses_name(s->to.get(), n))
            return true;
        if (uses_name(s->body, n) || uses_name(s->els, n)) return true;
    }
    return false;
}

// carrier between the trial run and the real run
using CseDef = std::pair<const void*, int>;
struct Cse {
    bool probe = true;
    std::set<CseDef> useful;
};

class Gen {
public:
    Gen(const Unit& u, const Func& f, const CompileOpts& o, Cse* cse = nullptr) : u_(u), f_(f), o_(o), cse_(cse) {}
    Cse* cse_ = nullptr;

    MFunc run() {
        mf_.name = f_.name;
        mf_.cpu = f_.cpu;
        mf_.ret = f_.ret;
        mf_.line = f_.line;
        mf_.end_line = f_.end_line;
        mf_.nparams = int(f_.params.size());
        if (f_.params.size() > 8) throw CompileError(f_.line, "at most 8 arguments (r0..r7)");
        for (const Data& d : u_.data) {
            data_[d.name] = &d;
            if (d.ew < 4) narrow_.insert(d.name);
        }
        g_narrow = &narrow_;
        const int pro = new_block();
        start(pro);
        line_ = f_.line;
        scopes_.emplace_back();
        for (size_t i = 0; i < f_.params.size(); ++i) {
            const Param& p = f_.params[i];
            if (p.ty.k == Type::Bool) throw CompileError(f_.line, "bool as argument: use u32");
            const int v = newv();
            emit(mk(Op::MOVE, int(i), v));
            scopes_.back()[p.name] = {v, p.ty};
        }
        if (o_.index) choose_bases();
        const int body = new_block();
        cur().term = Block::Term::Fall;
        cur().next = body;
        start(body);
        stmts(f_.body);
        if (open_) {
            if (f_.ret.k != Type::Void) throw CompileError(f_.end_line, "function ends without return");
            cur().term = Block::Term::Ret;
            open_ = false;
        }
        // whoever calls itself saves its return address (the call overwrites r30)
        if (!mf_.calls.empty()) {
            const int vr = newv();
            Ins sv = mk(Op::MOVE, kRet, vr);
            sv.line = f_.line;
            sv.note = "save return address";
            auto& pi = all_[size_t(pro)].ins;
            pi.insert(pi.begin(), sv);
            for (Block& b : all_)
                if (b.term == Block::Term::Ret) {
                    Ins rs = mk(Op::MOVE, vr, kRet);
                    rs.line = f_.end_line;
                    rs.note = "restore return address";
                    b.ins.push_back(rs);
                }
        }
        // Held constants and loop addresses go into the prologue (once per call instead of per iteration).
        Block& p0 = all_[size_t(pro)];
        for (const auto& [v, r] : hoisted_) {
            Ins i = mk(Op::MOVEI, -1, r, int32_t(uint32_t(v)));
            i.line = f_.line;
            i.note = "constant held";
            p0.ins.push_back(i);
            mf_.vdef[r] = Op::MOVEI;
        }
        for (const auto& [sym, r] : hoisted_sym_) {
            Ins i = mk(Op::MOVEI, -1, r);
            i.sym = sym;
            i.line = f_.line;
            i.note = "address held";
            p0.ins.push_back(i);
        }
        for (const auto& [blk, r] : loopaddr_) {
            Ins i = mk(Op::MOVEI, -1, r);
            i.target = blk;
            i.line = f_.line;
            i.note = "loop address (jump 3 instead of jr 4)";
            p0.ins.push_back(i);
        }
        // fxdiv: DIVCTRL = 1 (16.16) in the prologue, reset to 0 before every return. The measurement code sets it
        // the same way before the loop.
        if (fx_div_) {
            auto setdc = [&](Block& b, int val) {
                const int ra = newv(), rv = newv();
                Ins a = mk(Op::MOVEI, -1, ra, int32_t(remain_addr()));
                a.note = "DIVCTRL";
                Ins v = mk(Op::MOVEQ, -1, rv, val);
                Ins st = mk(Op::STORE, ra, rv);
                st.remain = true;  // Scheduler: after everything before it (also the quotient), before any DIV after it
                st.note = val ? "DIVCTRL = 1: DIV computes 16.16 (fxdiv)" : "DIVCTRL = 0: DIV back to integer";
                for (Ins* i : {&a, &v, &st}) {
                    i->line = val ? f_.line : f_.end_line;
                    b.ins.push_back(*i);
                }
                mf_.vdef[ra] = Op::MOVEI;
                mf_.vdef[rv] = Op::MOVEQ;
            };
            setdc(all_[size_t(pro)], 1);
            for (Block& b : all_)
                if (b.term == Block::Term::Ret) setdc(b, 0);
            mf_.notes.push_back("fxdiv: DIVCTRL = 1 for the whole function, 0 before the return");
        }
        for (int id : order_) mf_.blocks.push_back(std::move(all_[size_t(id)]));
        mf_.nvregs = nv_;
        return std::move(mf_);
    }

private:
    // ------------------------------------------------------------------------------------------- Blocks, instructions
    int new_block() {
        Block b;
        b.id = int(all_.size());
        all_.push_back(std::move(b));
        return int(all_.size()) - 1;
    }
    void start(int id) {
        memo_clear();
        order_.push_back(id);
        cur_ = id;
        open_ = true;
        all_[size_t(id)].depth = depth_;
        all_[size_t(id)].line = line_;
    }
    Block& cur() { return all_[size_t(cur_)]; }
    int newv() { return nv_++; }
    void emit(Ins i) {
        if (!i.line) i.line = line_;
        if (i.in().writes_rd && i.rd >= kVirt) {
            last_op_[i.rd] = i.op;
            if (i.op == Op::DIV) mf_.div_regs.insert(i.rd);
            auto it = mf_.vdef.find(i.rd);
            if (it == mf_.vdef.end()) mf_.vdef[i.rd] = i.op;
            else it->second = Op::Count;  // written several times
            // known constants per vreg (MOVEI, copy of it); any other write forgets them
            if (i.op == Op::MOVEI) kconst_[i.rd] = uint32_t(i.imm);
            else if (i.op == Op::MOVE && kconst_.count(i.rs)) kconst_[i.rd] = kconst_[i.rs];
            else kconst_.erase(i.rd);
        }
        cur().ins.push_back(std::move(i));
    }
    void term_jump(int target) {
        if (!open_) return;
        cur().term = Block::Term::Jump;
        cur().taken = target;
        open_ = false;
    }
    void term_fall(int target) {
        if (!open_) return;
        cur().term = Block::Term::Fall;
        cur().next = target;
        open_ = false;
    }
    void term_cond(int c, int t, int f, int flagdef) {
        Block& b = cur();
        b.term = Block::Term::Cond;
        b.cc = c;
        b.taken = t;
        b.next = f;
        b.flagdef = flagdef;
        if (flagdef >= 0) b.ins[size_t(flagdef)].flags_used = true;
        open_ = false;
    }
    [[noreturn]] void err(const std::string& m) const { throw CompileError(line_, m); }

    // ------------------------------------------------------------------------------------------- Values
    Val konst(int64_t c) {
        Val v;
        v.is_const = true;
        v.c = int64_t(uint32_t(c));
        v.lit = true;
        v.ty.k = Type::U32;
        return v;
    }
    int fresh_const(uint32_t c) {
        const int r = newv();
        if (c <= 31) emit(mk(Op::MOVEQ, -1, r, int32_t(c)));
        else if (o_.hoist && depth_ > 0) emit(mk(Op::MOVE, hoist(c), r));  // 1 clock instead of 3
        else emit(mk(Op::MOVEI, -1, r, int32_t(c)));
        return r;
    }
    int hoist(uint32_t c) {
        auto it = hoisted_.find(c);
        if (it != hoisted_.end()) return it->second;
        const int r = newv();
        hoisted_[c] = r;
        kconst_[r] = c;
        return r;
    }
    // Readable register for a value (constants held in loops).
    int reg(const Val& v) {
        if (!v.is_const) return v.reg;
        const uint32_t c = uint32_t(v.c);
        if (c > 31 && o_.hoist && depth_ > 0) return hoist(c);
        return fresh_const(c);
    }
    // Overwritable register with the value.
    int own(const Val& v) {
        if (v.is_const) return fresh_const(uint32_t(v.c));
        if (v.temp) return v.reg;
        const int r = newv();
        emit(mk(Op::MOVE, v.reg, r));
        return r;
    }
    Val tempv(int r, Type ty) {
        Val v;
        v.reg = r;
        v.temp = true;
        v.ty = ty;
        return v;
    }
    Type combine(const Val& a, const Val& b, const char* op) {
        if (a.ty.k == Type::Ptr && b.ty.k == Type::Ptr) {
            if (std::string(op) == "-") return Type{Type::I32};
            err("two pointers can only be subtracted");
        }
        if (a.ty.k == Type::Ptr) return a.ty;
        if (b.ty.k == Type::Ptr) {
            if (std::string(op) != "+") err("pointer only right of + or left of -");
            return b.ty;
        }
        if (a.lit) return b.ty;
        if (b.lit) return a.ty;
        if (a.ty.k == Type::I32 && b.ty.k == Type::I32) return a.ty;
        return Type{Type::U32};
    }

    VarInfo* find_var(const std::string& n) {
        for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
            auto f = it->find(n);
            if (f != it->end()) return &f->second;
        }
        return nullptr;
    }

    Val data_addr(const Data& d) {
        const Type pt{Type::Ptr, d.space, d.elem.k};
        if (o_.hoist && depth_ > 0) {
            // Load the address once in the prologue in loops (movei 3 clocks)
            auto it = hoisted_sym_.find(d.name);
            int r;
            if (it != hoisted_sym_.end()) r = it->second;
            else r = hoisted_sym_[d.name] = newv();
            Val v;
            v.reg = r;
            v.ty = pt;
            return v;
        }
        const int r = newv();
        Ins i = mk(Op::MOVEI, -1, r);
        i.sym = d.name;
        emit(i);
        return tempv(r, pt);
    }

    // ------------------------------------------------------------------- common subexpressions
    // Within a block an expression that was already computed (element address, loaded longword, computation) is not
    // computed again. Two runs: the trial run remembers everything and notes which value was needed later;
    // the real run holds only those (a held value otherwise costs a move at the first consumer).
    // Location of an element of a named table: table, index stem and fixed offset (for "cannot be the same")
    struct Place {
        std::string tab, stem;
        int64_t c = 0;
    };
    struct KeyInfo {
        std::string s;
        std::set<std::string> names;
        bool mem = false;
        Place at;
    };
    struct Memo {
        Val v;
        std::set<std::string> names;
        bool mem = false;
        CseDef def;
        Place at;
    };
    Place place(const Expr& e) {
        Place p;
        if (e.k != Expr::Index || !e.a || e.a->k != Expr::Var) return p;
        if (const VarInfo* vi = find_var(e.a->name)) {
            // Pointer with a fixed origin: table known, the index stem is the pointer itself (p.x and p.y
            // differ, s.x against d.y are different tables)
            if (vi->prov.empty()) return p;
            p.tab = vi->prov;
            p.stem = "*" + e.a->name;
            if (e.b->k == Expr::Num) p.c = e.b->num;
            else p.stem += "?";   // p[i]: offset unknown, the same table hits everything
            return p;
        }
        if (!data_.count(e.a->name)) return p;
        p.tab = e.a->name;
        const Expr* i = e.b.get();
        if (i->k == Expr::Num) {
            p.c = i->num;
        } else if (i->k == Expr::Binary && i->op == "+" && i->b->k == Expr::Num) {
            p.c = i->b->num;
            KeyInfo k;
            key_(*i->a, k, false);
            p.stem = k.s;
        } else {
            KeyInfo k;
            key_(*i, k, false);
            p.stem = k.s;
        }
        return p;
    }
    // After a STORE: discard all loads, except from another named table or from the same table with
    // the same index stem and a different fixed offset (g[i].x stays after g[i].y = ...). Pointers may hit anything.
    void memo_kill_store(const Expr& lhs) {
        const Place w = place(lhs);
        for (auto it = cse_memo_.begin(); it != cse_memo_.end();) {
            const Memo& m = it->second;
            const bool keep = !m.mem || (!w.tab.empty() && !m.at.tab.empty() &&
                                         (m.at.tab != w.tab || (m.at.stem == w.stem && m.at.c != w.c)));
            it = keep ? std::next(it) : cse_memo_.erase(it);
        }
    }
    std::map<std::string, Memo> cse_memo_;
    int memo_gen_ = 0, impure_ = 0;
    Space last_load_space_ = Space::Local;
    std::set<int> cse_regs_;  // held registers: never overwritten again
    static void key_(const Expr& e, KeyInfo& k, bool top) {
        k.s += char('a' + int(e.k));
        if (!top && e.as != Type::Void) k.s += '@' + std::to_string(int(e.as));
        if (e.k == Expr::Num) k.s += std::to_string(e.num);
        if (!e.name.empty()) k.s += e.name, k.names.insert(e.name);
        k.s += e.op;
        if (!top && (e.k == Expr::Index || e.k == Expr::Deref)) k.mem = true;
        if (e.k == Expr::Call) k.mem = true;
        k.s += '(';
        if (e.a) key_(*e.a, k, false);
        k.s += ',';
        if (e.b) key_(*e.b, k, false);
        for (const auto& g : e.args) k.s += ';', key_(*g, k, false);
        k.s += ')';
    }
    KeyInfo key(const Expr& e, char kind) {  // 'A' address of p[i], 'L' loaded p[i], 'E' otherwise
        KeyInfo k;
        k.s = kind == 'E' ? "E" : "L";  // address and load share the text, the prefix separates them
        if (kind == 'A') k.s = "A";
        key_(e, k, kind != 'E');
        if (kind == 'L' || e.k == Expr::Deref) k.mem = true;
        if (kind == 'L') k.at = place(e);
        return k;
    }
    void memo_clear() {
        cse_memo_.clear();
        ++memo_gen_;
    }
    void memo_kill(const std::string& name) {
        for (auto it = cse_memo_.begin(); it != cse_memo_.end();) it = it->second.names.count(name) ? cse_memo_.erase(it) : std::next(it);
    }
    void memo_kill_mem() {
        for (auto it = cse_memo_.begin(); it != cse_memo_.end();) it = it->second.mem ? cse_memo_.erase(it) : std::next(it);
    }
    bool memo_hit(const KeyInfo& k, Val& v) {
        auto it = cse_memo_.find(k.s);
        if (it == cse_memo_.end()) return false;
        if (cse_ && cse_->probe) cse_->useful.insert(it->second.def);
        v = it->second.v;
        return true;
    }
    void memo_put(const KeyInfo& k, const Val& v, CseDef def) {
        if (!cse_ || !(cse_->probe || cse_->useful.count(def))) return;
        cse_memo_[k.s] = Memo{v, k.names, k.mem, def, k.at};
    }
    // After computing: hold the value if it is a fresh register and nothing intervened
    void memo_keep(const KeyInfo& k, Val& v, CseDef def, int gen, int imp) {
        if (!cse_ || gen != memo_gen_ || imp != impure_ || v.is_const || !v.temp || v.idx > 0) return;
        if (!(cse_->probe || cse_->useful.count(def))) return;
        v.temp = false;
        cse_regs_.insert(v.reg);
        memo_put(k, v, def);
    }

    // ------------------------------------------------------------------------------------------- Expressions
    Val expr(const Expr& e) {
        const int save = line_;
        if (e.line) line_ = e.line;
        Val v;
        if (e.k == Expr::Index && !hold_ld_.empty() && e.a->k == Expr::Var && e.b->k == Expr::Num) {
            if (auto it = hold_ld_.find({e.a->name, e.b->num}); it != hold_ld_.end() && is_table(e.a->name)) {
                v = it->second;
                if (e.as != Type::Void) v.ty = Type{e.as};
                line_ = save;
                return v;
            }
        }
        if (cse_ && (e.k == Expr::Binary || e.k == Expr::Unary || e.k == Expr::Index || e.k == Expr::Deref)) {
            const KeyInfo k = key(e, e.k == Expr::Index ? 'L' : 'E');
            if (memo_hit(k, v)) {
                if (e.k == Expr::Index && e.as != Type::Void) v.ty = Type{e.as};
            } else {
                const int gen = memo_gen_, imp = impure_;
                v = expr_(e);
                // A load from local RAM costs as much as a move: do not hold (a local-RAM test 93.82 against 100.01)
                if (e.k != Expr::Index || last_load_space_ != Space::Local || hold_local()) memo_keep(k, v, CseDef{&e, 0}, gen, imp);
            }
        } else {
            v = expr_(e);
        }
        line_ = save;
        return v;
    }

    Val expr_(const Expr& e) {
        if (e.bf_bits) {
            Val nv;
            if (narrow_read(e, nv)) return nv;
        }
        switch (e.k) {
            case Expr::Num: return konst(e.num);
            case Expr::Var: {
                if (VarInfo* vi = find_var(e.name)) {
                    if (vi->konst) {
                        Val k = konst(vi->c);
                        k.ty = vi->ty;
                        k.lit = false;
                        return k;
                    }
                    Val v;
                    v.reg = vi->reg;
                    v.ty = vi->ty;
                    return v;
                }
                auto d = data_.find(e.name);
                if (d != data_.end()) return data_addr(*d->second);
                err("unknown name " + e.name);
            }
            case Expr::AddrOf: {
                auto d = data_.find(e.name);
                if (d == data_.end()) err("& only on data arrays");
                return data_addr(*d->second);
            }
            case Expr::Unary: {
                Val a = expr(*e.a);
                if (e.op == "!") err("! only in conditions");
                if (a.is_const) return konst(e.op == "-" ? -a.c : ~a.c);
                const int r = own(a);
                emit(mk(e.op == "-" ? Op::NEG : Op::NOT, -1, r));
                return tempv(r, a.ty);
            }
            case Expr::Deref: {
                Val p = expr(*e.a);
                return load(p);
            }
            case Expr::Index: {
                if (const int w = ew_of(e); w < 4) return narrow_elem_load(e, w);
                return load(index_val(e));
            }
            case Expr::Call: return call(e);
            case Expr::Binary: {
                const std::string& op = e.op;
                if (op == "==" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=" || op == "&&" ||
                    op == "||")
                    err("comparisons and && || only in conditions (if, while)");
                Val a = expr(*e.a);
                Val b = expr(*e.b);
                return binop(op, a, b);
            }
        }
        err("expression not supported");
    }

    // Up to two read-only pointer arguments or data fields in local RAM with at least two fixed indexes
    // get r14/r15 as base for the whole function: load (r14+n) instead of computing the address. Whether it pays
    // off (value 4 instead of 2 clocks after the load, indexed STORE 3 clocks) is decided by the variant choice.
    std::map<int, int> base_var_;               // vreg of the variable -> r14/r15
    std::map<std::string, int> base_data_;      // data name -> r14/r15
    void choose_bases() {
        std::map<std::string, int> n;
        count_const_index(f_.body, n);
        std::vector<std::pair<int, std::string>> cand;
        for (const auto& [name, k] : n) {
            if (k < 2) continue;
            if (ew_of(name) < 4) continue;
            if (VarInfo* vi = find_var(name)) {
                if (vi->ty.k != Type::Ptr || vi->ty.space != Space::Local || writes_name(f_.body, name)) continue;
            } else {
                auto d = data_.find(name);
                if (d == data_.end() || d->second->space != Space::Local) continue;
            }
            cand.emplace_back(k, name);
        }
        std::sort(cand.begin(), cand.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        int phys = 14;
        for (const auto& [k, name] : cand) {
            if (phys > 15) break;
            if (VarInfo* vi = find_var(name)) {
                emit(mk(Op::MOVE, vi->reg, phys));
                base_var_[vi->reg] = phys;
            } else {
                Ins i = mk(Op::MOVEI, -1, phys);
                i.sym = name;
                emit(i);
                base_data_[name] = phys;
            }
            mf_.notes.push_back(name + " via r" + std::to_string(phys) + " (" + std::to_string(k) +
                                " fixed indices)");
            ++phys;
        }
    }
    // Loop-invariant loads X[c] (fixed number) from local tables are fetched before the loop. Collected per
    // table; a table drops out if the body uses it otherwise (store, address, variable index), the
    // whole body if it contains a call (own function) or a store through a pointer.
    struct HoistScan {
        std::map<std::string, std::set<int64_t>> ld;
        std::set<std::string> bad;
        bool block = false;
    };
    bool hold_local() const { return o_.hold_local; }
    bool is_table(const std::string& n) { return !find_var(n) && data_.count(n); }
    // element width of an array (4 for everything except data t: dram u16/u8[N])
    std::set<std::string> narrow_;
    int ew_of(const std::string& n) { return narrow_.count(n) && !find_var(n) ? data_.at(n)->ew : 4; }
    int ew_of(const Expr& e) {
        return e.k == Expr::Index && e.a && e.a->k == Expr::Var ? ew_of(e.a->name) : 4;
    }
    Val narrow_elem_addr(const Expr& e, int w) {
        Val p = expr(*e.a);
        Val i = expr(*e.b);
        if (i.is_const) return binop("+", p, konst(i.c * w));
        if (w == 1) return binop("+", p, i);
        Val t = tempv(own(i), Type{Type::U32});
        emit(mk(Op::SHLQ, -1, t.reg, 1));
        return binop("+", p, t);
    }
    Val narrow_elem_load(const Expr& e, int w) {
        const Data& d = *data_.at(e.a->name);
        Val v = load(narrow_elem_addr(e, w), w);
        if (d.elem.k == Type::I32) {   // loadw/loadb add zeros: sign by hand
            const int r = own(v);
            emit(mk(Op::SHLQ, -1, r, 32 - 8 * w));
            emit(mk(Op::SHARQ, -1, r, 32 - 8 * w));
            v = tempv(r, Type{Type::I32});
        }
        v.ty = Type{d.elem.k};
        return v;
    }
    void hoist_scan(const Expr* e, HoistScan& h) {
        if (!e) return;
        if (e->k == Expr::Index && ew_of(*e) < 4) {   // never before the loop
            h.bad.insert(e->a->name);
            hoist_scan(e->b.get(), h);
            return;
        }
        if (e->k == Expr::Index && e->a && e->a->k == Expr::Var && is_table(e->a->name)) {
            if (e->b->k == Expr::Num) {
                h.ld[e->a->name].insert(e->b->num);
                return;
            }
            h.bad.insert(e->a->name);
            hoist_scan(e->b.get(), h);
            return;
        }
        if ((e->k == Expr::Var || e->k == Expr::AddrOf) && is_table(e->name)) h.bad.insert(e->name);
        if (e->k == Expr::Call) {
            for (const Func& g : u_.funcs)
                if (g.name == e->name) h.block = true;
            for (const Func& g : u_.lib)
                if (g.name == e->name) h.block = true;
        }
        hoist_scan(e->a.get(), h);
        hoist_scan(e->b.get(), h);
        for (const auto& x : e->args) hoist_scan(x.get(), h);
    }
    void hoist_scan(const std::vector<StmtP>& body, HoistScan& h) {
        for (const auto& s : body) {
            if ((s->k == Stmt::Var || s->k == Stmt::For) && data_.count(s->name)) h.bad.insert(s->name);
            if (s->k == Stmt::Assign && s->lhs) {
                const Expr& l = *s->lhs;
                if (l.k == Expr::Index && l.a && l.a->k == Expr::Var && is_table(l.a->name)) {
                    h.bad.insert(l.a->name);
                    hoist_scan(l.b.get(), h);
                } else if (l.k != Expr::Var) {
                    h.block = true;   // a store through a pointer may hit any table
                }
                if (l.k != Expr::Index) hoist_scan(&l, h);
            } else {
                hoist_scan(s->lhs.get(), h);
            }
            for (const Expr* x : {s->e.get(), s->from.get(), s->to.get()}) hoist_scan(x, h);
            hoist_scan(s->body, h);
            hoist_scan(s->els, h);
        }
    }
    std::map<std::pair<std::string, int64_t>, Val> hold_ld_;
    // Returns the tables that were fully prefetched (they need no base register in the loop)
    std::set<std::string> hoist_loads(const Stmt& s) {
        std::set<std::string> full;
        if (o_.no_hoistld || !o_.hoist) return full;
        HoistScan h;
        hoist_scan(s.body, h);
        if (h.block) return full;
        size_t n = 0;
        for (const auto& [x, cs] : h.ld) {
            if (h.bad.count(x) || data_.at(x)->space != Space::Local) continue;
            size_t fresh = 0;
            for (int64_t c : cs) fresh += !hold_ld_.count({x, c});
            if (n + fresh > 16) continue;
            n += fresh;
            full.insert(x);
            for (int64_t c : cs) {
                if (hold_ld_.count({x, c})) continue;
                Expr ve;
                ve.k = Expr::Var;
                ve.name = x;
                ve.line = s.line;
                Expr ie;
                ie.k = Expr::Index;
                ie.line = s.line;
                ie.a = std::make_unique<Expr>(std::move(ve));
                ie.b = std::make_unique<Expr>();
                ie.b->k = Expr::Num;
                ie.b->num = c;
                Val v = load(index_val(ie));
                const int r = own(v);
                Val hv;
                hv.reg = r;
                hv.ty = v.ty;
                hold_ld_[{x, c}] = hv;
            }
        }
        if (!full.empty()) mf_.notes.push_back("loop line " + std::to_string(s.line) + ": " + std::to_string(n) +
                                               " fixed loads from local tables before the loop");
        return full;
    }
    int base_of(const std::string& name) {
        if (VarInfo* vi = find_var(name)) {
            auto it = base_var_.find(vi->reg);
            return it == base_var_.end() ? -1 : it->second;
        }
        auto it = base_data_.find(name);
        return it == base_data_.end() ? -1 : it->second;
    }

    // X[i]: running pointer if the loop over i has set one up, otherwise X + 4 i.
    // Structure field: the field type applies instead of the element type of the field
    Val index_val(const Expr& e) {
        Val v = index_val0(e);
        if (e.as != Type::Void) v.ty.elem = e.as;
        return v;
    }
    Val index_val0(const Expr& e) {
        if (e.a->k == Expr::Var && e.b->k == Expr::Num && e.b->num >= 0 && e.b->num <= 32) {
            const int b = base_of(e.a->name);
            if (b >= 0) {
                Val v;
                if (VarInfo* vi = find_var(e.a->name)) v.ty = vi->ty;
                else {
                    const Data& d = *data_.at(e.a->name);
                    v.ty = Type{Type::Ptr, d.space, d.elem.k};
                }
                v.reg = b;
                v.is_const = false;
                v.temp = false;
                v.idx = int(e.b->num);
                return v;
            }
        }
        if (e.a->k == Expr::Var)
            for (auto it = induced_.rbegin(); it != induced_.rend(); ++it) {
                if (it->x != e.a->name) continue;
                const Lin l = lin_index(e.b.get(), it->i);
                if (l.ok && l.k == it->k && l.c == it->c) {
                    Val v;
                    v.reg = it->reg;
                    v.ty = it->ty;
                    v.idx = it->idx;
                    return v;
                }
            }
        const KeyInfo k = key(e, 'A');
        Val v;
        if (cse_ && memo_hit(k, v)) return v;
        const int gen = memo_gen_, imp = impure_;
        Val p = expr(*e.a);
        Val i = expr(*e.b);
        v = index_addr(p, i);
        memo_keep(k, v, CseDef{&e, 1}, gen, imp);
        return v;
    }

    Val index_addr(const Val& p, const Val& i) {
        if (p.ty.k != Type::Ptr) err("[] needs a pointer");
        if (i.is_const) {
            Val v = binop("+", p, konst(i.c * 4));
            v.own = jerry_own(p, i.c * 4);
            return v;
        }
        Val t = tempv(own(i), Type{Type::U32});
        emit(mk(Op::SHLQ, -1, t.reg, 2));
        return binop("+", p, t);
    }

    Val load(const Val& p, int width = 4) {
        if (p.ty.k != Type::Ptr) err("* needs a pointer");
        if (p.ty.space == Space::Io) ++impure_;  // Hardware register: every read counts
        last_load_space_ = p.ty.space;
        jerry_ram_pause(p);
        const int r = newv();
        Ins i = mk(Op::LOAD, reg(p), r);
        i.space = uint8_t(p.ty.space);
        i.width = uint8_t(width);
        if (p.idx > 0) i.idx = int8_t(p.idx);
        emit(i);
        return tempv(r, Type{p.ty.elem});
    }

    // does the address certainly lie in Jerry's own range ($F1A000 to $F1CFFF)? Only for constants and for pointers
    // written exactly once (otherwise kconst_ holds only for one of the ways after a branch)
    bool jerry_own(const Val& p, int64_t off = 0) const {
        if (p.own) return true;
        uint32_t a;
        if (f_.cpu != Cpu::Dsp || !known_addr(p, a)) return false;
        if (!p.is_const) {
            auto d = mf_.vdef.find(p.reg);
            if (d != mf_.vdef.end() && d->second == Op::Count) return false;
        }
        const int64_t t = int64_t(a) + off;
        return t >= 0xF1A000 && t < 0xF1D000;
    }


    // If Tom reads Jerry's local RAM in a tight loop while Jerry is working (measured on hardware),
    // the 68000 gets no bus anymore (pause 0 and 2: no instruction, 4: about 4 %, 8: about 40 %, 16: about 80 % of its
    // polls of pause 32). If the loop waits for something from the 68000, the Jaguar stands still. jagcc puts the pause before
    // every load by Tom from $F1B000..$F1CFFF in a loop if the address is known; with an unknown address
    // (pointer from data) it cannot see this: note in language.md.
    static constexpr int kJerryPause = 16;
    // address of a pointer if it is known at compile time
    bool known_addr(const Val& p, uint32_t& a) const {
        if (p.is_const) a = uint32_t(p.c);
        else if (auto it = kconst_.find(p.reg); it != kconst_.end()) a = it->second;
        else return false;
        if (p.idx > 0) a += 4u * uint32_t(p.idx);
        return true;
    }
    void jerry_ram_pause(const Val& p) {
        if (f_.cpu != Cpu::Gpu || depth_ == 0 || p.ty.space != Space::Io) return;
        uint32_t a;
        if (!known_addr(p, a) || a < 0xF1B000 || a >= 0xF1D000) return;
        const int cnt = newv();
        Ins m = mk(Op::MOVEQ, -1, cnt, kJerryPause);
        m.note = "pause before Tom reads Jerry's RAM in a loop (a tight loop stops the whole Jaguar)";
        emit(m);
        const int w = new_block(), next = new_block();
        term_fall(w);
        start(w);
        emit(mk(Op::SUBQ, -1, cnt, 1));
        term_cond(cc::NE, w, next, int(cur().ins.size()) - 1);
        start(next);
        mf_.guards.push_back("line " + std::to_string(line_) + ": pause of " + std::to_string(kJerryPause) +
                             " before Tom reads Jerry's RAM in a loop");
    }

    // ------------------------------------------------------------------ narrow fields in DRAM tables
    // u8/u16 fields that lie aligned to their width in the longword are read with loadb/loadw and written with storeb/storew
    // directly, instead of loading the longword, masking and writing back. In DRAM they cost as much as a longword
    // access; into local RAM storeb/storew write the whole longword: there the old rule stays.
    int narrow_space(const Expr& w) {
        if (o_.no_narrow || w.k != Expr::Index || !w.a || w.a->k != Expr::Var) return -1;
        if (VarInfo* vi = find_var(w.a->name)) return vi->ty.k == Type::Ptr ? int(vi->ty.space) : -1;
        auto it = data_.find(w.a->name);
        return it == data_.end() ? -1 : int(it->second->space);
    }
    Val narrow_addr(const Expr& w, int boff) {
        Val a = index_val(w);
        if (a.idx > 0) {
            const int k = a.idx;
            a.idx = -1;
            a.temp = false;
            return binop("+", a, konst(4 * k + boff));
        }
        a.idx = -1;
        if (!boff) return a;
        a.temp = false;
        return binop("+", a, konst(boff));
    }
    // Reading: only unsigned (signed stays load + shift, the same number of instructions) and only if
    // the longword is not already held (then shifting is cheaper than a new load)
    bool narrow_read(const Expr& e, Val& out) {
        if (!e.bf_word || (e.bf_bits != 8 && e.bf_bits != 16) || e.bf_shift % e.bf_bits) return false;
        bool found = false;   // the longword still hangs under the root (later rebuilds replace nodes)
        for (const Expr* x = &e; x && !found; x = x->a.get()) found = x == e.bf_word;
        if (!found || e.bf_word->as != Type::U32) return false;
        if (narrow_space(*e.bf_word) != int(Space::Dram)) return false;
        if (cse_memo_.count(key(*e.bf_word, 'L').s)) return false;
        const Val p = narrow_addr(*e.bf_word, (32 - e.bf_shift - e.bf_bits) / 8);
        out = load(p, e.bf_bits / 8);
        out.ty = Type{Type::U32};
        return true;
    }
    // Writing: form from finish_assign (front.cpp): w = (w & K) | ((v & m) << position); storew/storeb take v itself
    bool narrow_write(const Stmt& s) {
        if (!s.bf_mask || s.op != "=" || !s.lhs || s.lhs->k != Expr::Index) return false;
        const uint32_t m = s.bf_mask;
        int sh = 0;
        while (sh < 32 && !((m >> sh) & 1)) ++sh;
        const int bits = sh < 32 ? __builtin_popcount(m) : 0;
        if ((bits != 8 && bits != 16) || sh % bits || (m >> sh) != (1u << bits) - 1) return false;
        if (narrow_space(*s.lhs) != int(Space::Dram)) return false;
        const Expr* v = s.e.get();
        if (!v || v->k != Expr::Binary || v->op != "|" || !v->b) return false;
        v = v->b.get();
        if (sh) {
            if (v->k != Expr::Binary || v->op != "<<" || !v->b || v->b->k != Expr::Num || v->b->num != sh) return false;
            v = v->a.get();
        }
        if (v->k != Expr::Binary || v->op != "&" || !v->b || v->b->k != Expr::Num) return false;
        v = v->a.get();
        Val val = expr(*v);
        const Val p = narrow_addr(*s.lhs, (32 - sh - bits) / 8);
        store(p, val, bits / 8);
        memo_kill_store(*s.lhs);
        return true;
    }

    void store(const Val& p, const Val& v, int width = 4) {
        if (p.ty.k != Type::Ptr) err("assignment through a non-pointer");
        Ins i = mk(Op::STORE, reg(p), reg(v));
        i.space = uint8_t(p.ty.space);
        i.width = uint8_t(width);
        if (p.idx > 0) i.idx = int8_t(p.idx);
        // storew to DRAM is always right (measured on the console) and needs no load behind it
        if (f_.cpu == Cpu::Dsp && p.ty.space == Space::Dram && width == 2) {
            emit(i);
            return;
        }
        // In loops a long word therefore becomes two storew: no read back (28 cycles and more), and the scheduler may
        // move calculations in between
        if (f_.cpu == Cpu::Dsp && p.ty.space == Space::Dram && width == 4 && p.idx <= 0 && depth_ > 0) {
            const int va = reg(v), h = newv(), lo = newv();
            emit(mk(Op::MOVE, va, h));
            emit(mk(Op::SHRQ, -1, h, 16));
            emit(mk(Op::MOVE, i.rs, lo));
            emit(mk(Op::ADDQ, -1, lo, 2));
            Ins a = i, b = i;
            a.width = b.width = 2;
            a.rd = h;
            b.rs = lo;
            a.note = "DRAM long from Jerry as two words";
            emit(a);
            emit(b);
            return;
        }
        if (f_.cpu == Cpu::Dsp && p.ty.space != Space::Local) {
            // Jerry's long word STORE to the outside: without a following load the low word gets the value of the high one
            // (93 % wrong with 6 nops after it, 0.1 % with 4 instructions). To DRAM: read the same address back (measured
            // on the console: a load from his own RAM does not protect at every distance between stores, read back 0
            // errors at 16 distances). Registers behind *io do not always allow a read back: there a load from DRAM
            // address 0 (into Tom's RAM 0 errors at 12 distances). Jerry's own registers ($F1A000 to $F1CFFF, sound
            // output) do not use the bus: there the load from his own RAM is enough.
            const bool back = p.ty.space == Space::Dram;
            const bool own = !back && jerry_own(p);
            const uint32_t from = own ? 0xF1B000 : 0;
            const int la = back ? i.rs : o_.hoist ? hoist(from) : fresh_const(from);
            i.glue = true;
            i.note = "external Jerry STORE, load follows";
            emit(i);
            Ins g = mk(Op::LOAD, la, newv());
            if (!own) g.space = uint8_t(Space::Dram);
            if (back) {
                g.width = i.width;
                g.idx = i.idx;
            }
            g.guard = true;
            g.note = back ? "read back, protects the preceding STORE" : "protects the preceding STORE";
            emit(g);
            mf_.guards.push_back("line " + std::to_string(line_) + ": " +
                                 (back ? "read back" : own ? "load from local RAM" : "load from DRAM") + " right after Jerry's STORE to " +
                                 std::string(space_name(p.ty.space)) + " (it waits until the STORE has left the bus)");
            return;
        }
        emit(i);
    }

    Val call(const Expr& e) {
        // built-in pure computations (MAC chain, multiplication, division) never store: held values stay
        static const std::set<std::string> pure = {"mac", "mul16", "imul16", "normi", "fxmul", "__more"};
        if (pure.count(e.name) && !o_.no_purecall) {
            bool user = false;
            for (const Func& g : u_.funcs) user |= g.name == e.name;
            if (!user) return call_(e);
        }
        // a call may store, embedded functions have their own names: hold nothing
        ++impure_;
        memo_clear();
        Val v = call_(e);
        ++impure_;
        memo_clear();
        return v;
    }
    Val call_(const Expr& e) {
        const std::string& n = e.name;
        // pad(n) reads the state of joypad n (0 or 1), which the VBL stores once per field in NAME_ctl[4 + n]:
        // a DRAM load, no access to Jerry's registers from the game code
        if (n == "pad") {
            if (e.args.size() != 1) err("pad(n): one argument, 0 or 1");
            const Val k = expr(*e.args[0]);
            if (!k.is_const || k.c < 0 || k.c > 1) err("pad(n): n must be the constant 0 or 1");
            if (u_.screens.empty()) err("pad() needs a screen: the pads are read once per field in the vertical blank");
            Expr ix;
            ix.k = Expr::Index;
            ix.line = e.line;
            ix.a = std::make_unique<Expr>();
            ix.a->k = Expr::Var;
            ix.a->name = u_.screens[0].name + "_ctl";
            ix.b = std::make_unique<Expr>();
            ix.b->k = Expr::Num;
            ix.b->num = 4 + k.c;
            return load(index_val(ix));
        }
        auto arg = [&](size_t k) {
            if (e.args.size() <= k) err(n + ": too few arguments");
            return expr(*e.args[k]);
        };
        auto want = [&](size_t k) {
            if (e.args.size() != k) err(n + ": " + std::to_string(k) + " arguments expected");
        };
        const bool gpu = f_.cpu == Cpu::Gpu;
        struct U {
            const char* name;
            Op op;
            bool gpu, dsp;
            Type::K res;
        };
        static const U unary[] = {
            {"sat8", Op::SAT8, true, false, Type::U32},     {"sat16", Op::SAT16, true, false, Type::U32},
            {"sat24", Op::SAT24, true, false, Type::U32},   {"sat16s", Op::SAT16S, false, true, Type::I32},
            {"sat32s", Op::SAT32S, false, true, Type::I32}, {"mirror", Op::MIRROR, false, true, Type::U32},
            {"abs", Op::ABS, true, true, Type::U32},
        };
        for (const U& u : unary) {
            if (n != u.name) continue;
            want(1);
            if ((gpu && !u.gpu) || (!gpu && !u.dsp))
                err(n + std::string(" exists only on ") + (u.gpu ? "Tom (gpu fn)" : "Jerry (dsp fn)") + "");
            Val a = arg(0);
            const int r = own(a);
            emit(mk(u.op, -1, r));
            return tempv(r, Type{u.res});
        }
        if (n == "normi") {
            want(1);
            Val a = arg(0);
            const int r = newv();
            emit(mk(Op::NORMI, reg(a), r));
            return tempv(r, Type{Type::I32});
        }
        if (n == "mul16" || n == "imul16") {
            want(2);
            Val a = arg(0), b = arg(1);
            if (a.is_const && b.is_const) {
                if (n == "mul16") return konst(int64_t(uint32_t(a.c & 0xFFFF) * uint32_t(b.c & 0xFFFF)));
                return konst(int64_t(int32_t(int16_t(a.c)) * int32_t(int16_t(b.c))));
            }
            if (a.is_const) std::swap(a, b);
            const int r = own(a);
            emit(mk(n == "mul16" ? Op::MULT : Op::IMULT, reg(b), r));
            return tempv(r, Type{n == "mul16" ? Type::U32 : Type::I32});
        }
        if (n == "fxmul") {
            // 16.16 x 16.16 -> 16.16 signed, full precision: abs of both factors, four mult (16 x 16
            // unsigned), sign without a jump; 37.5 clocks per product on hardware
            // (3.25 x -1.5 = -4.875). The result rounds toward zero (magnitude truncated), overflow wraps.
            want(2);
            Val a = arg(0), b = arg(1);
            if (a.is_const && b.is_const) {
                const uint32_t x = uint32_t(a.c), y = uint32_t(b.c);
                const uint64_t ax = int32_t(x) < 0 ? uint64_t(0x100000000ull - x) & 0xFFFFFFFFull : x;
                const uint64_t ay = int32_t(y) < 0 ? uint64_t(0x100000000ull - y) & 0xFFFFFFFFull : y;
                uint32_t m = uint32_t((ax * ay) >> 16);
                if (int32_t(x ^ y) < 0) m = uint32_t(-int64_t(m));
                return konst(int64_t(int32_t(m)));
            }
            const int sg = newv();
            emit(mk(Op::MOVE, reg(a), sg));
            emit(mk(Op::XOR, reg(b), sg));
            const int x = own(a), y = own(b);
            emit(mk(Op::ABS, -1, x));
            emit(mk(Op::ABS, -1, y));
            const int r = newv(), xh = newv(), yh = newv(), t1 = newv(), t2 = newv();
            emit(mk(Op::MOVE, x, r));
            emit(mk(Op::MULT, y, r));  // xl * yl
            emit(mk(Op::MOVE, x, xh));
            emit(mk(Op::SHRQ, -1, xh, 16));
            emit(mk(Op::MOVE, y, yh));
            emit(mk(Op::SHRQ, -1, yh, 16));
            emit(mk(Op::MOVE, xh, t1));
            emit(mk(Op::MULT, y, t1));  // xh * yl
            emit(mk(Op::MOVE, yh, t2));
            emit(mk(Op::MULT, x, t2));  // yh * xl
            emit(mk(Op::MULT, yh, xh));  // xh * yh
            emit(mk(Op::SHRQ, -1, r, 16));
            emit(mk(Op::ADD, t1, r));
            emit(mk(Op::ADD, t2, r));
            emit(mk(Op::SHLQ, -1, xh, 16));
            emit(mk(Op::ADD, xh, r));
            emit(mk(Op::SHARQ, -1, sg, 31));
            emit(mk(Op::XOR, sg, r));
            emit(mk(Op::SUB, sg, r));
            return tempv(r, Type{Type::I32});
        }
        if (n == "fxdiv") {
            // 16.16 / 16.16 -> 16.16 signed: DIV in 16.16 mode (DIVCTRL bit 0, a true 48/32 division,
            // 19.88 clocks as without the mode), abs and sign as for `/` (32 clocks). The function's prologue
            // sets DIVCTRL, every return resets it; `/` and `%` must then not be in
            // the same function.
            want(2);
            Val a = arg(0), b = arg(1);
            if (a.is_const && b.is_const && b.c != 0) {
                const uint32_t x = uint32_t(a.c), y = uint32_t(b.c);
                const uint64_t ax = int32_t(x) < 0 ? (0x100000000ull - x) & 0xFFFFFFFFull : x;
                const uint64_t ay = int32_t(y) < 0 ? (0x100000000ull - y) & 0xFFFFFFFFull : y;
                uint32_t q = uint32_t((ax << 16) / ay);
                if (int32_t(x ^ y) < 0) q = uint32_t(-int64_t(q));
                return konst(int64_t(int32_t(q)));
            }
            const int sg = newv();
            emit(mk(Op::MOVE, reg(a), sg));
            emit(mk(Op::XOR, reg(b), sg));
            const int q = own(a), d = own(b);
            emit(mk(Op::ABS, -1, q));
            emit(mk(Op::ABS, -1, d));
            fx_now_ = true;
            emit_div(d, q);
            fx_now_ = false;
            emit(mk(Op::SHARQ, -1, sg, 31));
            emit(mk(Op::XOR, sg, q));
            emit(mk(Op::SUB, sg, q));
            return tempv(q, Type{Type::I32});
        }
        if (n == "blit_copy" || n == "blit_fill" || n == "blit_wait") return blit(n, e);
        if (n == "__ovl_copy") {
            // body of jc_ovl_load: copy the overlay image into the overlay area (destination through the write mirror,
            // count word ready as one line) and wait until it is there
            if (e.args.size() != 3) err("__ovl_copy(dest, src, count)");
            const int rd = reg(arg(0)), rs = reg(arg(1)), rc = reg(arg(2));
            blit_regs(false, rd, rs, rc, -1);
            blit_wait_code();
            Val v;
            v.is_const = true;
            v.ty.k = Type::Void;
            return v;
        }
        if (n == "blit_span" || n == "blit_gouraud" || n == "blit_zspan" || n == "blit_tex" || n == "blit_sprite")
            return blit_g7(n, e);
        if (n == "mac") {
            // MAC chain: sum of signed 16 x 16 products, imultn, imacn ..., resmac.
            // 21.5 instead of 43.5 clocks per row of a 3x3 matrix. The chain stays whole (TRM).
            if (e.args.empty() || e.args.size() % 2) err("mac(a0, b0, a1, b1, ...): pairs of factors");
            std::vector<int> rr;
            for (size_t k = 0; k < e.args.size(); ++k) rr.push_back(reg(arg(k)));
            for (size_t k = 0; k < rr.size(); k += 2) {
                Ins m = mk(k ? Op::IMACN : Op::IMULTN, rr[k + 1], rr[k]);
                m.glue = true;
                m.note = k ? "" : "MAC chain";
                emit(m);
            }
            const int r = newv();
            emit(mk(Op::RESMAC, -1, r));
            return tempv(r, Type{Type::I32});
        }
        if (n == "remain") err("there is no remain: a % b computes the remainder via REMAIN");
        if (n == "__tuple") err("(a, b) only after return");
        if (n == "__more") {   // k-th further result of the call before
            const size_t k = size_t(e.args[0]->num);
            if (k < 1 || k > last_more_.size()) err("the call has fewer results than names on the left");
            Val v = last_more_[k - 1];
            last_more_[k - 1].temp = false;
            return v;
        }
        for (const Func& g : u_.funcs)
            if (g.name == n) return g.call ? real_call(g, e) : inline_call(g, e);
        for (const Func& g : u_.lib)
            if (g.name == n) return inline_call(g, e);
        err("unknown function " + n);
    }

    // ------------------------------------------------------------------------------------------ Blitter
    // Tom drives the blitter: one line, 32-bit pixels, phrase mode.
    // blit_copy(dst, src, n): copy n longwords (n even, addresses 8-byte aligned), starts and returns.
    // blit_fill(dst, n, value): fill n longwords in DRAM with value. blit_wait(): wait until the blitter is idle.
    // Before every start the built-in waits itself (writing registers during a blit destroys it).
    static constexpr uint32_t kBBase = 0xF02200, kBCmd = 0xF02238, kBFlags = 0x4828;  // PITCH1|PIXEL32|WID512|XADDPHR
    void blit_wait_code() {
        const int ra = o_.hoist && depth_ > 0 ? hoist(kBCmd) : fresh_const(kBCmd);
        const int w = new_block(), next = new_block();
        term_fall(w);
        start(w);
        const int t = newv();
        Ins l = mk(Op::LOAD, ra, t);
        l.note = "blitter done? (B_CMD bit 0)";
        emit(l);
        emit(mk(Op::BTST, -1, t, 0));
        term_cond(cc::EQ, w, next, int(cur().ins.size()) - 1);
        start(next);
    }
    Val blit(const std::string& n, const Expr& e) {
        if (f_.cpu != Cpu::Gpu)
            err(n + ": blitter from Jerry not yet (JERRY-BUG 3: guard load per STORE, polling slows the copy"
                    "); Tom drives the blitter");
        Val none;
        none.is_const = true;
        none.ty.k = Type::Void;
        if (n == "blit_wait") {
            if (!e.args.empty()) err("blit_wait() takes no arguments");
            blit_wait_code();
            return none;
        }
        if (e.args.size() != 3) err(n + ": 3 arguments expected");
        const bool fill = n == "blit_fill";
        Val d = expr(*e.args[0]);
        Val a1 = expr(*e.args[1]);
        Val a2 = expr(*e.args[2]);
        if (d.ty.k != Type::Ptr) err(n + ": destination is not a pointer");
        if (!fill && a1.ty.k != Type::Ptr) err(n + ": source is not a pointer");
        const Val& cnt = fill ? a1 : a2;
        if (cnt.is_const && ((cnt.c & 1) || cnt.c == 0 || cnt.c > 0xFFFF))
            err(n + ": count must be even and 2..65534 (phrase mode, 2 longwords per phrase)");
        if (fill && d.ty.space != Space::Dram && d.ty.space != Space::Local)
            err("blit_fill: destination in DRAM or in Tom's RAM");
        // Destination in Tom's own RAM: through the write mirror +$8000 (copy 2.56 instead of 3.59 clocks per longword;
        // fill 1.02 instead of 2.05)
        // a CLUT + $8000 destination is no write path (the blit runs, the CLUT keeps its old contents); write the CLUT
        // itself ($F00400..$F007FF) directly, not through the write mirror
        const uint32_t dc = d.is_const ? uint32_t(d.c) & 0xFFFFFF : 0;
        if (d.is_const && dc >= 0xF08400 && dc < 0xF08800)
            err(n + ": destination CLUT + $8000: the blit runs but the CLUT keeps its old contents (measured on the "
                "Jaguar); write the CLUT at $F00400");
        const bool clut = d.is_const && dc >= 0xF00400 && dc < 0xF00800;
        Val dst = d;
        if (d.ty.space == Space::Local && !clut) {
            const bool tomram = d.is_const && dc >= 0xF03000 && dc < 0xF04000;
            if (tomram || !d.is_const) {
                if (tomram) {
                    dst = binop("+", d, konst(0x8000));
                } else {
                    // mirror only for Tom's RAM ($F03000..$F03FFF, bit 13 set): + (bit 13 << 2). CLUT and line buffer
                    // (bit 13 clear) directly, otherwise a CLUT blit would be lost on the silicon
                    const int r = own(d);
                    const int b = newv();
                    emit(mk(Op::MOVE, r, b));
                    emit(mk(Op::SHRQ, -1, b, 13));
                    emit(mk(Op::SHLQ, -1, b, 31));
                    emit(mk(Op::SHRQ, -1, b, 16));
                    emit(mk(Op::OR, b, r));
                    dst = tempv(r, d.ty);
                }
                dst.ty = d.ty;
            }
        }
        const int rdst = reg(dst), rsrc = fill ? -1 : reg(a1);
        // B_COUNT = $10000 | n (one line)
        int rcnt;
        if (cnt.is_const) rcnt = reg(konst(0x10000 | uint32_t(cnt.c)));
        else {
            rcnt = own(cnt);
            emit(mk(Op::BSET, -1, rcnt, 16));
        }
        const int rv = fill ? reg(a2) : -1;
        blit_regs(fill, rdst, rsrc, rcnt, rv);
        mf_.notes.push_back(std::string(fill ? "blit_fill" : "blit_copy") + " line " + std::to_string(line_) +
                            ": runs in the background; put work that does not need the destination between start and blit_wait "
                            "(cycles per longword.2: Tom's RAM via mirror 2.56, DRAM 5.61, Jerry's RAM 13.8)");
        return none;
    }
    // Write the blitter registers and start (waits first until it is idle); rdst already with the mirror for Tom's RAM
    void blit_regs(bool fill, int rdst, int rsrc, int rcnt, int rv) {
        const int zero = fresh_const(0);
        const int rflags = reg(konst(kBFlags));
        const int rcmd = reg(konst(fill ? 0x00010000u : 0x01800801u));  // PATDSEL / SRCEN|DSTA2|LFU_REPLACE
        blit_wait_code();
        const int p = fresh_const(kBBase);
        auto st = [&](int val, const char* what) {
            Ins i = mk(Op::STORE, p, val);
            i.note = what;
            emit(i);
        };
        auto step = [&](int k) { emit(mk(k > 0 ? Op::ADDQ : Op::SUBQ, -1, p, k > 0 ? k : -k)); };
        st(fill ? rdst : rsrc, "A1_BASE");
        step(4);
        st(rflags, "A1_FLAGS");
        step(4);
        st(zero, "A1_CLIP");
        step(4);
        st(zero, "A1_PIXEL");
        step(12);
        st(zero, "A1_FPIXEL");
        if (fill) {
            const int q = fresh_const(0xF02268);
            Ins i = mk(Op::STORE, q, rv);
            i.note = "B_PATD";
            emit(i);
            emit(mk(Op::ADDQ, -1, q, 4));
            emit(mk(Op::STORE, q, rv));
            step(32);
            step(4);
        } else {
            step(12);
            st(rdst, "A2_BASE");
            step(4);
            st(rflags, "A2_FLAGS");
            step(4);
            st(zero, "A2_MASK");
            step(4);
            st(zero, "A2_PIXEL");
            step(12);
        }
        st(rcnt, "B_COUNT");
        step(-4);
        st(rcmd, "B_CMD: go");
    }
    // ------------------------------------------------------------------------------------- Spans
    // One line on an image in DRAM (width in pixels, depth 8/16/32), Tom drives, registers as in the lab's blit
    // generator: fill, Gouraud, Gouraud with Z buffer, texture, copy (sprite) with and without color key.
    static uint32_t width_flag(int w) {  // WIDTH field: w = ((4 | m) << e) >> 2
        for (int e = 0; e < 16; ++e)
            for (int m = 0; m < 4; ++m)
                if ((((4 | m) << e) >> 2) == w) return uint32_t(m) << 9 | uint32_t(e) << 11;
        return 0xFFFFFFFFu;
    }
    int const_arg(const Expr& e, const std::string& fn, const char* what) {
        const Val v = expr(e);
        if (!v.is_const) err(fn + ": " + what + " must be a constant");
        return int(v.c);
    }
    uint32_t img_flags(const std::string& fn, int w, int bits) {
        if (bits != 8 && bits != 16 && bits != 32)
            err(fn + ": depth 8, 16 or 32 (below 8 bits phrase mode hangs the blitter)");
        const uint32_t wf = width_flag(w);
        if (wf == 0xFFFFFFFFu) err(fn + ": width " + std::to_string(w) + " has no WIDTH field (2, 4, ... 256, 320, 384 ...)");
        if (w % (64 / bits)) err(fn + ": width is not a multiple of a phrase");
        return uint32_t(bits == 8 ? 3 : bits == 16 ? 4 : 5) << 3 | wf;
    }
    Val img_ptr(const Expr& e, const std::string& fn, bool dram_only) {
        Val v = expr(e);
        if (v.ty.k != Type::Ptr) err(fn + ": image is not a pointer");
        if (dram_only && v.ty.space != Space::Dram) err(fn + ": destination must be in DRAM (only measured there)");
        return v;
    }
    Val pos(const Val& x, const Val& y) {  // (y << 16) | (x & $FFFF)
        return binop("|", binop("<<", y, konst(16)), binop("&", x, konst(0xFFFF)));
    }
    // E153: binop continues computing in the register of an intermediate value. An intermediate value that is used
    // more than once must be kept, otherwise its first use overwrites it (blit_span with the color from a variable:
    // shlq #16 destroyed the low half, or r6,r6, every second pixel was missing).
    static Val keep(Val v) {
        v.temp = false;
        return v;
    }
    Val replicate(const Val& c, int bits) {  // Color across the whole phrase (B_PATD)
        if (bits == 32) return c;
        Val v = keep(binop("&", c, konst(bits == 16 ? 0xFFFF : 0xFF)));
        if (bits == 8) v = keep(binop("|", v, binop("<<", v, konst(8))));
        return binop("|", v, binop("<<", v, konst(16)));
    }
    // Lane values: lane 0 is the left pixel of the phrase of x: base = a - (x & 3) * d
    Val lane_base(const Val& a, const Val& d, const Val& x) {
        const Val off = keep(binop("&", x, konst(3)));
        const Val m1 = binop("-", konst(0), binop("&", off, konst(1)));
        const Val m2 = binop("-", konst(0), binop("&", binop(">>", off, konst(1)), konst(1)));
        return binop("-", binop("-", a, binop("&", d, m1)), binop("&", binop("<<", d, konst(1)), m2));
    }
    Val blit_g7(const std::string& n, const Expr& e) {
        if (f_.cpu != Cpu::Gpu) err(n + ": blitter only from Tom (JERRY-BUG 3)");
        Val none;
        none.is_const = true;
        none.ty.k = Type::Void;
        auto need = [&](size_t k, const char* sig) {
            if (e.args.size() != k) err(n + sig);
        };
        auto a = [&](size_t k) { return keep(expr(*e.args[k])); };  // E153: some arguments are used more than once
        // Registers: destination pointer fields per kind; st(address, value)
        std::vector<std::pair<uint32_t, Val>> regs;
        // Capture the values at once: binop continues computing in temporary registers (the next lane would overwrite the previous)
        auto put = [&](uint32_t ad, const Val& v) {
            if (v.is_const) return regs.emplace_back(ad, v), void();
            Val c = v;
            c.reg = newv();
            c.temp = false;
            emit(mk(Op::MOVE, v.reg, c.reg));
            regs.emplace_back(ad, c);
        };
        constexpr uint32_t A1_BASE = 0xF02200, A1_FLAGS = 0xF02204, A1_CLIP = 0xF02208, A1_PIXEL = 0xF0220C,
                           A1_FPIXEL = 0xF02218, A1_INC = 0xF0221C, A1_FINC = 0xF02220, A2_BASE = 0xF02224,
                           A2_FLAGS = 0xF02228, A2_MASK = 0xF0222C, A2_PIXEL = 0xF02230, B_COUNT = 0xF0223C,
                           B_PATD = 0xF02268, B_IINC = 0xF02270, B_ZINC = 0xF02274, B_I3 = 0xF0227C, B_Z3 = 0xF0228C;
        uint32_t cmd = 0;
        Val cnt;
        const char* what = "";
        if (n == "blit_span") {
            need(7, "(image, width, depth, x, y, n, color): 7 arguments");
            const Val b = img_ptr(*e.args[0], n, true);
            const int w = const_arg(*e.args[1], n, "width"), bits = const_arg(*e.args[2], n, "depth");
            const uint32_t fl = img_flags(n, w, bits);  // XADDPHR
            const Val x = a(3), y = a(4);
            cnt = a(5);
            const Val c = replicate(a(6), bits);
            // 16 bit through A1 as measured, 8 and 32 bit through A2
            const bool a2 = bits != 16;
            put(a2 ? A2_BASE : A1_BASE, b);
            put(a2 ? A2_FLAGS : A1_FLAGS, konst(fl));
            put(a2 ? A2_MASK : A1_CLIP, konst(0));
            put(a2 ? A2_PIXEL : A1_PIXEL, pos(x, y));
            put(B_PATD, c);
            put(B_PATD + 4, c);
            cmd = a2 ? 0x00010800u : 0x00010000u;  // PATDSEL (|DSTA2)
            what = "fill";
        } else if (n == "blit_gouraud" || n == "blit_zspan") {
            const bool z = n == "blit_zspan";
            need(z ? 10 : 8, z ? "(image, width, x, y, n, color, i, di, z, dz): 10 arguments"
                               : "(image, width, x, y, n, color, i, di): 8 arguments");
            const Val b = img_ptr(*e.args[0], n, true);
            const int w = const_arg(*e.args[1], n, "width");
            uint32_t fl = img_flags(n, w, 16);
            if (z) fl |= 1u | 1u << 6;  // PITCH2|ZOFFS1: pixel and Z phrases alternating
            const Val x = a(2), y = a(3);
            cnt = a(4);
            const Val c = replicate(a(5), 16);
            const Val i = a(6), di = a(7);
            put(A1_BASE, b);
            put(A1_FLAGS, konst(fl));
            put(A1_CLIP, konst(0));
            put(A1_PIXEL, pos(x, y));
            put(B_PATD, c);
            put(B_PATD + 4, c);
            // Intensity 16.16, lanes and B_IINC to 24 bit (above that a color gradient); every span new
            // (the lanes otherwise keep counting)
            const Val ib = lane_base(i, di, x);
            Val l = keep(ib);
            for (int k = 0; k < 4; ++k) {
                put(B_I3 + 4u * uint32_t(3 - k), binop("&", l, konst(0xFFFFFF)));
                if (k < 3) l = keep(binop("+", l, di));
            }
            put(B_IINC, binop("&", binop("<<", di, konst(2)), konst(0xFFFFFF)));
            if (z) {
                const Val zv = a(8), dz = a(9);
                Val zl = keep(lane_base(zv, dz, x));
                for (int k = 0; k < 4; ++k) {
                    put(B_Z3 + 4u * uint32_t(3 - k), zl);
                    if (k < 3) zl = keep(binop("+", zl, dz));
                }
                put(B_ZINC, binop("<<", dz, konst(2)));
                cmd = 0x00113038u;  // PATDSEL|GOURD|GOURZ|DSTEN|DSTENZ|DSTWRZ|ZMODEGT (DSTEN is required)
                what = "Gouraud with Z";
            } else {
                cmd = 0x00011000u;  // PATDSEL|GOURD
                what = "Gouraud";
            }
        } else if (n == "blit_tex") {
            need(12, "(image, width, depth, x, y, n, texture, twidth, u, v, du, dv): 12 arguments");
            const Val b = img_ptr(*e.args[0], n, true);
            const int w = const_arg(*e.args[1], n, "width"), bits = const_arg(*e.args[2], n, "depth");
            const uint32_t fl = img_flags(n, w, bits);
            const Val x = a(3), y = a(4);
            cnt = a(5);
            const Val t = img_ptr(*e.args[6], n, false);
            const int tw = const_arg(*e.args[7], n, "texture width");
            const uint32_t tfl = img_flags(n, tw, bits);
            const Val u = a(8), v = a(9), du = a(10), dv = a(11);
            put(A2_BASE, b);
            put(A2_FLAGS, konst(fl | 1u << 16));  // XADDPIX
            put(A2_MASK, konst(0));
            put(A2_PIXEL, pos(x, y));
            put(A1_BASE, t);
            put(A1_FLAGS, konst(tfl | 3u << 16));  // XADDINC
            put(A1_CLIP, konst(0));
            // u, v, du, dv 16.16: whole parts to A1_PIXEL/A1_INC (y on top), fractions to A1_FPIXEL/A1_FINC
            // mask the x part to 16 bits: a negative du (i32, sharq) would otherwise set every bit of the y part through
            // the OR (texture walked backwards: wrong rows, reads outside the texture)
            auto whole = [&](const Val& uu, const Val& vv) {
                return binop("|", binop("&", vv, konst(0xFFFF0000u)), binop("&", binop(">>", uu, konst(16)), konst(0xFFFF)));
            };
            auto frac = [&](const Val& uu, const Val& vv) {
                return binop("|", binop("<<", vv, konst(16)), binop("&", uu, konst(0xFFFF)));
            };
            put(A1_PIXEL, whole(u, v));
            put(A1_FPIXEL, frac(u, v));
            put(A1_INC, whole(du, dv));
            put(A1_FINC, frac(du, dv));
            cmd = 0x01800801u;  // SRCEN|DSTA2|LFU_REPLACE, pixel mode
            what = "texture";
        } else {  // blit_sprite
            if (e.args.size() != 10 && e.args.size() != 11)
                err(n + "(image, width, depth, x, y, source, swidth, sx, sy, n [, key]): 10 or 11 arguments");
            const Val b = img_ptr(*e.args[0], n, true);
            const int w = const_arg(*e.args[1], n, "width"), bits = const_arg(*e.args[2], n, "depth");
            if (bits == 32 && e.args.size() == 11) err(n + ": color key (DCOMPEN) only with 8 and 16 bits");
            const uint32_t fl = img_flags(n, w, bits);
            const Val x = a(3), y = a(4);
            const Val q = img_ptr(*e.args[5], n, true);
            const int qw = const_arg(*e.args[6], n, "source width");
            const uint32_t qfl = img_flags(n, qw, bits);
            const Val qx = a(7), qy = a(8);
            cnt = a(9);
            put(A2_BASE, b);
            put(A2_FLAGS, konst(fl));
            put(A2_MASK, konst(0));
            put(A2_PIXEL, pos(x, y));
            put(A1_BASE, q);
            put(A1_FLAGS, konst(qfl));
            put(A1_CLIP, konst(0));
            put(A1_PIXEL, pos(qx, qy));
            put(A1_FPIXEL, konst(0));
            cmd = 0x01800801u;  // SRCEN|DSTA2|LFU_REPLACE, phrase mode
            what = "copy";
            if (e.args.size() == 11) {
                const Val k = replicate(a(10), bits);
                put(B_PATD, k);
                put(B_PATD + 4, k);
                // DCOMPEN: pixels equal to the key stay; DSTEN, otherwise phrase mode writes B_DSTD there
                // (the emulator shows it the same way)
                cmd |= 0x08000008u;
                what = "copy with color key";
            }
        }
        if (cnt.is_const && (cnt.c <= 0 || cnt.c > 0xFFFF)) err(n + ": count 1..65535");
        put(B_COUNT, cnt.is_const ? konst(0x10000 | uint32_t(cnt.c)) : binop("|", cnt, konst(0x10000)));
        // Values first into registers, then wait (writing registers during a blit destroys it), then write
        std::vector<std::pair<uint32_t, int>> rr;
        for (const auto& [ad, v] : regs) rr.emplace_back(ad, reg(v));
        const int rcmd = reg(konst(cmd));
        blit_wait_code();
        const int p = newv();
        uint32_t cur = 0;
        auto st = [&](uint32_t ad, int val) {
            if (!cur || ad < cur || ad - cur > 32 || (ad > cur && ad - cur > 32)) {
                emit(mk(Op::MOVEI, -1, p, int32_t(ad)));
            } else if (ad > cur)
                emit(mk(Op::ADDQ, -1, p, int32_t(ad - cur)));
            cur = ad;
            emit(mk(Op::STORE, p, val));
        };
        std::sort(rr.begin(), rr.end());
        for (const auto& [ad, r] : rr) st(ad, r);
        Ins go = mk(Op::MOVEI, -1, p, int32_t(0xF02238));
        emit(go);
        Ins sc = mk(Op::STORE, p, rcmd);
        sc.note = "B_CMD: go";
        emit(sc);
        mf_.notes.push_back(n + " line " + std::to_string(line_) + ": " + what +
                            ", runs in the background (measured cycles per pixel: fill 16 bits 0.52, Gouraud 0.52, "
                            "with Z 2.29, texture DRAM 11.2, copy 16 bits 2.81)");
        return none;
    }

    int sym_const(const std::string& s, const char* note) {
        const int r = newv();
        Ins i = mk(Op::MOVEI, -1, r);
        i.sym = s;
        i.note = note;
        emit(i);
        return r;
    }
    // Overlays: if g is not already in the overlay area, the blitter copies its image from DRAM there
    // (through the write mirror +$8000, 2.56 clocks per longword) and Tom waits until it is idle.
    void overlay_load(const Func& g) {
        // Jerry must not drive the blitter (JERRY-BUG 3) and copies his image himself (jc_ovl_load_j)
        const bool tom = f_.cpu == Cpu::Gpu;
        const std::string loader = tom ? "jc_ovl_load" : "jc_ovl_load_j";
        const int ra = sym_const(tom ? "jc_ovl_cur" : "jc_ovl_cur_j", "loaded overlay");
        const int t = newv();
        emit(mk(Op::LOAD, ra, t));
        const int k = sym_const("jc_ovlid_" + g.name, "overlay number");
        emit(mk(Op::CMP, t, k));
        const int ld = new_block(), skip = new_block();
        term_cond(cc::EQ, skip, ld, int(cur().ins.size()) - 1);
        start(ld);
        const int rdst = tom ? sym_const("jc_ovl_areaw", "overlay area via the write mirror")
                             : sym_const("jc_ovl_area_j", "overlay area");
        const int rsrc = sym_const("jc_ovl_" + g.name, "image in DRAM");
        const int rcnt = tom ? sym_const("jc_ovlc_" + g.name, "one line, longwords") : sym_const("jc_ovln_" + g.name, "longwords");
        // one shared loader (a real call, once in Tom's RAM) instead of the blitter instructions at every call site
        emit(mk(Op::MOVE, rdst, 0));
        emit(mk(Op::MOVE, rsrc, 1));
        emit(mk(Op::MOVE, rcnt, 2));
        Ins c = mk(Op::CALL, -1, -1, int32_t(call_clobber(loader)));
        c.sym = loader;
        c.idx = 3;
        c.note = "load the overlay";
        emit(c);
        mf_.calls.push_back(loader);
        Ins s = mk(Op::STORE, ra, k);
        s.note = "overlay loaded";
        emit(s);
        term_fall(skip);
        start(skip);
    }

    // Call of a jc function: embedded. JRISC has no stack, a real call
    // would have to save registers and r30 (jump 3 clocks there, 3 back); embedded it costs nothing, and
    // the scheduler sees across the boundary. Own name space: the body sees only its parameters, data and locals.
    // Real call. Arguments to r0.., return address in r30, result in r0. The callee overwrites
    // the registers of its mask (call_clobber, known after its translation, before that all r0..r19); values that live across
    // the call get other registers or are spilled. Cost: movei 3 + move pc + jump + addqt there,
    // jump + slot back, plus saving r30 in the caller.
    Val real_call(const Func& g, const Expr& e) {
        if (g.cpu != f_.cpu) err(g.name + " runs on " + (g.cpu == Cpu::Gpu ? "Tom" : "Jerry") +
                                 ": calls across processors only work via memory and interrupts");
        if (&g == &f_) err("recursive call of " + g.name + ": no stack on JRISC");
        if (e.args.size() != g.params.size())
            err(g.name + ": " + std::to_string(g.params.size()) + " arguments expected");
        std::vector<int> ar;
        for (const auto& a : e.args) {
            const Val v = expr(*a);
            ar.push_back(reg(v));
        }
        if (g.overlay) {
            if (f_.overlay) err(g.name + ": an overlay cannot call an overlay (both live in the same area)");
            overlay_load(g);
        }
        for (size_t i = 0; i < ar.size(); ++i) emit(mk(Op::MOVE, ar[i], int(i)));
        Ins c = mk(Op::CALL, -1, -1, int32_t(call_clobber(g.name)));
        c.sym = g.name;
        c.idx = int8_t(ar.size());
        c.note = "call";
        emit(c);
        mf_.calls.push_back(g.name);
        Val r;
        r.ty = g.ret;
        if (g.ret.k == Type::Void) {
            r.is_const = true;
            return r;
        }
        const int v = newv();
        emit(mk(Op::MOVE, 0, v));
        return tempv(v, g.ret);
    }

    Val inline_call(const Func& g, const Expr& e) {
        if (g.cpu != f_.cpu) err(g.name + " runs on " + (g.cpu == Cpu::Gpu ? "Tom" : "Jerry") +
                                 ": calls across processors only work via memory and interrupts");
        for (const Inl& x : inl_)
            if (x.g == &g) err("recursive call of " + g.name + ": no stack on JRISC");
        if (&g == &f_) err("recursive call of " + g.name + ": no stack on JRISC");
        if (inl_.size() >= 8) err("inlining deeper than 8 levels");
        if (e.args.size() != g.params.size())
            err(g.name + ": " + std::to_string(g.params.size()) + " arguments expected");
        std::vector<Val> av;
        for (const auto& a : e.args) av.push_back(expr(*a));
        auto saved_scopes = std::move(scopes_);
        auto saved_ind = std::move(induced_);
        auto saved_loops = std::move(loops_);
        scopes_.clear();
        induced_.clear();
        loops_.clear();
        scopes_.emplace_back();
        for (size_t i = 0; i < g.params.size(); ++i) {
            const Param& p = g.params[i];
            if (p.ty.k == Type::Ptr && av[i].ty.k != Type::Ptr && !av[i].is_const)
                err(g.name + ": argument " + std::to_string(i + 1) + " is not a pointer");
            if (av[i].is_const && !writes_name(g.body, p.name)) {
                VarInfo vi{-1, p.ty, true, av[i].c};  // Insert a constant: fold comparisons and computations
                scopes_.back()[p.name] = vi;
                continue;
            }
            if (!av[i].is_const && (av[i].temp || !writes_name(g.body, p.name))) {
                // Use the value directly: the intermediate value is ours, or the body does not change the parameter (the
                // caller's variable is invisible in the body and therefore stays the same)
                scopes_.back()[p.name] = VarInfo{av[i].reg, p.ty};
                continue;
            }
            VarInfo vi{newv(), p.ty};
            assign_var(vi, av[i]);
            scopes_.back()[p.name] = vi;
        }
        Inl in;
        in.g = &g;
        in.res = VarInfo{g.ret.k == Type::Void ? -1 : newv(), g.ret};
        for (const Type& t : g.rets) in.more.push_back(VarInfo{newv(), t});
        in.cont = new_block();
        inl_.push_back(in);
        const int saveline = line_;
        if (g.line) line_ = g.line;  // Line 0: a compiler function (Unit::lib), counts toward the calling line
        stmts(g.body);
        if (open_) {
            if (g.ret.k != Type::Void) err(g.name + " ends without return");
            term_jump(in.cont);
        }
        inl_.pop_back();
        scopes_ = std::move(saved_scopes);
        induced_ = std::move(saved_ind);
        loops_ = std::move(saved_loops);
        start(in.cont);
        line_ = saveline;
        mf_.inlined.push_back(g.name);
        Val r;
        r.ty = g.ret;
        if (g.ret.k == Type::Void) {
            r.is_const = true;  // no value; if used as an expression, combine reports the type error
            return r;
        }
        r.reg = in.res.reg;
        r.temp = true;
        last_more_.clear();
        for (const VarInfo& m : in.more) {
            Val x;
            x.reg = m.reg;
            x.ty = m.ty;
            x.temp = true;
            last_more_.push_back(x);
        }
        return r;
    }

    Val binop(const std::string& op, const Val& a, const Val& b) {
        const Type ty = combine(a, b, op.c_str());
        if (a.is_const && b.is_const) return fold(op, a, b, ty);
        const bool comm = op == "+" || op == "&" || op == "|" || op == "^" || op == "*";
        Val x = a, y = b;
        if (comm && (x.is_const || (!x.temp && y.temp && !y.is_const))) std::swap(x, y);
        if (x.is_const) {
            // Constant on the left with a non-commutative operator: fetch into a register.
            const int r = fresh_const(uint32_t(x.c));
            into(op, r, y, ty);
            return tempv(r, ty);
        }
        // constant without effect
        if (y.is_const) {
            const uint32_t c = uint32_t(y.c);
            if ((c == 0 && (op == "+" || op == "-" || op == "|" || op == "^" || op == "<<" || op == ">>")) ||
                (c == 1 && (op == "*" || op == "/")) || (c == 0xFFFFFFFFu && op == "&")) {
                Val r = x;
                r.ty = ty;
                return r;
            }
        }
        // a / b and a % b unsigned share one div (quotient and REMAIN of the same division) if
        // no other div ran in between and neither a, b nor the quotient was written (two divs
        // cost 18 clocks more and REMAIN belongs only to the last)
        const bool memo_ok = ty.k != Type::I32 && (op == "/" || op == "%") && !y.is_const && !x.temp && !y.temp;
        if (memo_ok && memo_valid(x.reg, y.reg)) {
            const int q = memo_.q;
            const int r = newv();
            if (op == "/") {
                emit(mk(Op::MOVE, q, r));
            } else {
                remain_of(q, reg(y), r);
            }
            memo_.q = -1;  // one pair per div
            return tempv(r, ty);
        }
        const int r = own(x);
        into(op, r, y, ty);
        if (memo_ok && last_q_ >= 0) {
            memo_ = {x.reg, y.reg, last_q_, cur_, cur().ins.size(), divs_};
        }
        last_q_ = -1;
        return tempv(r, ty);
    }

    struct DivMemo {
        int xr = -1, yr = -1, q = -1, block = -1;
        size_t idx = 0;
        int divs = 0;
    } memo_;
    int last_q_ = -1;  // quotient of the last "/" or "%" (for memo_)
    int divs_ = 0;     // emitted div
    bool memo_valid(int xr, int yr) {
        if (memo_.q < 0 || memo_.xr != xr || memo_.yr != yr || memo_.block != cur_ || memo_.divs != divs_) return false;
        const auto& v = cur().ins;
        for (size_t k = memo_.idx; k < v.size(); ++k)
            if (v[k].writes(xr) || v[k].writes(yr) || v[k].writes(memo_.q)) return false;
        return true;
    }
    // Remainder from REMAIN after the div with quotient q and divisor yr
    void remain_of(int q, int yr, int dst) {
        // First read the quotient (done), then load REMAIN
        Ins w = mk(Op::CMPQ, -1, q, 0);
        w.note = "quotient ready, then REMAIN";
        emit(w);
        const int ra = o_.hoist && depth_ > 0 ? hoist(remain_addr()) : fresh_const(remain_addr());
        Ins l = mk(Op::LOAD, ra, dst);
        l.note = "REMAIN";
        l.remain = true;
        l.space = 2;
        // REMAIN is remainder minus divisor if the divider ends with quotient bit 0 (non-restoring;
        // on hardware a test gave $FFFFFFF6 instead of 70). Correction without a jump from the quotient while REMAIN loads:
        // t = (~q << 31 >> 31 arithmetic) & divisor, then rest += t. Emitted after the REMAIN load: the load is
        // a barrier for everything before it, the computation should run next to the next DIV.
        emit(l);
        const int t = newv();
        emit(mk(Op::MOVE, q, t));
        emit(mk(Op::NOT, -1, t));
        emit(mk(Op::SHLQ, -1, t, 31));
        emit(mk(Op::SHARQ, -1, t, 31));
        emit(mk(Op::AND, yr, t));
        Ins fx = mk(Op::ADD, t, dst);
        fx.note = "quotient even: REMAIN + divisor";
        emit(fx);
    }

    Val fold(const std::string& op, const Val& a, const Val& b, const Type& ty) {
        const uint32_t x = uint32_t(a.c), y = uint32_t(b.c);
        const bool s = ty.k == Type::I32;
        uint32_t r = 0;
        if (op == "+") r = x + y;
        else if (op == "-") r = x - y;
        else if (op == "&") r = x & y;
        else if (op == "|") r = x | y;
        else if (op == "^") r = x ^ y;
        else if (op == "*") r = x * y;
        else if (op == "<<") r = y >= 32 ? 0 : x << y;
        else if (op == ">>") r = s ? uint32_t(int32_t(x) >> std::min(y, 31u)) : (y >= 32 ? 0 : x >> y);
        else if (op == "/") {
            if (!y) err("division by 0");
            r = x / y;
        } else if (op == "%") {
            if (!y) err("division by 0");
            r = x % y;
        } else err("operator " + op);
        Val v = konst(r);
        v.lit = a.lit && b.lit;
        v.ty = ty;
        return v;
    }

    // dst op= y (dst overwritable).
    void into(const std::string& op, int dst, const Val& y, const Type& ty) {
        const bool s = ty.k == Type::I32;
        if (y.is_const) {
            const uint32_t c = uint32_t(y.c);
            const int32_t sc = int32_t(c);
            if (op == "+" || op == "-") {
                const int32_t v = op == "+" ? sc : -sc;
                if (v == 0) return;
                if (v >= 1 && v <= 32) return emit(mk(Op::ADDQ, -1, dst, v));
                if (v <= -1 && v >= -32) return emit(mk(Op::SUBQ, -1, dst, -v));
                return emit(mk(op == "+" ? Op::ADD : Op::SUB, reg(y), dst));
            }
            if (op == "|" && std::has_single_bit(c)) return emit(mk(Op::BSET, -1, dst, std::countr_zero(c)));
            if (op == "&" && std::has_single_bit(~c)) return emit(mk(Op::BCLR, -1, dst, std::countr_zero(~c)));
            if (op == "<<" || op == ">>") {
                if (c == 0) return;
                if (c >= 32) {
                    if (op == ">>" && s) return emit(mk(Op::SHARQ, -1, dst, 31));
                    return emit(mk(Op::MOVEQ, -1, dst, 0));
                }
                return emit(mk(op == "<<" ? Op::SHLQ : (s ? Op::SHARQ : Op::SHRQ), -1, dst, int32_t(c)));
            }
            if (op == "*") return mul_const(dst, c);
            if (op == "/" || op == "%") {
                if (c == 0) err("division by 0");
                if (std::has_single_bit(c)) {
                    if (s && op == "/") {
                        // Round toward zero as in C: x + (x < 0 ? c - 1 : 0), then sharq (4 instructions instead of 32 clocks)
                        const int k = std::countr_zero(c);
                        if (k == 0) return;
                        const int t = newv();
                        emit(mk(Op::MOVE, dst, t));
                        emit(mk(Op::SHARQ, -1, t, 31));
                        emit(mk(Op::SHRQ, -1, t, 32 - k));
                        emit(mk(Op::ADD, t, dst));
                        return emit(mk(Op::SHARQ, -1, dst, k));
                    }
                    if (s) err("signed %: not supported (remainder via REMAIN only unsigned)");
                    if (op == "/") return c == 1 ? void() : emit(mk(Op::SHRQ, -1, dst, std::countr_zero(c)));
                    return emit(mk(Op::AND, reg(konst(c - 1)), dst));
                }
            }
        }
        if (op == "+") return emit(mk(Op::ADD, reg(y), dst));
        if (op == "-") return emit(mk(Op::SUB, reg(y), dst));
        if (op == "&") return emit(mk(Op::AND, reg(y), dst));
        if (op == "|") return emit(mk(Op::OR, reg(y), dst));
        if (op == "^") return emit(mk(Op::XOR, reg(y), dst));
        if (op == "<<") {
            // sh: a positive count shifts right, a negative one left
            const int t = own(y);
            emit(mk(Op::NEG, -1, t));
            return emit(mk(Op::SH, t, dst));
        }
        if (op == ">>") return emit(mk(s ? Op::SHA : Op::SH, reg(y), dst));
        if (op == "*")
            err("no 32 x 32 multiplication on JRISC (35 to 38 cycles): mul16/imul16 for 16-bit "
                "factors, or multiply by a constant");
        if (op == "/" && s) {
            // Signed (32 clocks): sign of the result, abs of both operands, div,
            // sign back without a jump.
            const int sg = newv();
            emit(mk(Op::MOVE, dst, sg));
            emit(mk(Op::XOR, reg(y), sg));
            emit(mk(Op::ABS, -1, dst));
            const int d = own(y);
            emit(mk(Op::ABS, -1, d));
            emit_div(d, dst);
            emit(mk(Op::SHARQ, -1, sg, 31));
            emit(mk(Op::XOR, sg, dst));
            return emit(mk(Op::SUB, sg, dst));
        }
        if (op == "%") {
            if (s) err("signed %: not supported (remainder via REMAIN only unsigned)");
            // The remainder is in REMAIN after the DIV (1 for 1000000/7). First read the quotient (done),
            // then load REMAIN: when REMAIN becomes valid is not measured.
            const int q = newv();
            emit(mk(Op::MOVE, dst, q));
            emit_div(reg(y), q);
            last_q_ = q;
            return remain_of(q, reg(y), dst);
        }
        if (op == "/") {
            emit_div(reg(y), dst);
            last_q_ = dst;
            return;
        }
        err("operator " + op);
    }

    uint32_t remain_addr() const { return f_.cpu == Cpu::Gpu ? 0xF0211Cu : 0xF1A11Cu; }  // G_REMAIN / D_REMAIN

    bool fx_now_ = false, fx_div_ = false, plain_div_ = false;  // DIVCTRL mode of the function
    void emit_div(int rs, int dst) {
        (fx_now_ ? fx_div_ : plain_div_) = true;
        if (fx_div_ && plain_div_) err("fxdiv and / or % in one function: DIVCTRL applies to every DIV");
        {
            // A DIV whose operand is the quotient of a DIV needs a read access to the quotient first
            // (TRM bug 25). cmpq only reads, or rN,rN would write (TRM bug 13).
            for (int q : {rs, dst}) {
                auto it = last_op_.find(q);
                if (it != last_op_.end() && it->second == Op::DIV) {
                    Ins g = mk(Op::CMPQ, -1, q, 0);
                    g.guard = true;
                    g.note = "TRM-BUG 25: read the quotient before the next DIV";
                    emit(g);
                    mf_.guards.push_back("line " + std::to_string(line_) + ": cmpq before DIV (TRM-BUG 25, 1 cycle)");
                }
            }
            emit(mk(Op::DIV, rs, dst));
            ++divs_;
        }
    }

    void mul_const(int dst, uint32_t c) {
        if (c == 0) return emit(mk(Op::MOVEQ, -1, dst, 0));
        if (c == 1) return;
        if (int32_t(c) < 0 && std::popcount(uint32_t(-int32_t(c))) <= 3) {
            mul_const(dst, uint32_t(-int32_t(c)));
            return emit(mk(Op::NEG, -1, dst));
        }
        if (std::has_single_bit(c)) return emit(mk(Op::SHLQ, -1, dst, std::countr_zero(c)));
        const int x = newv();
        emit(mk(Op::MOVE, dst, x));
        const uint32_t low = c & -c;
        if (std::popcount(c) <= 3) {
            // Horner over the set bits from the top: dst = x; for each further bit: dst <<= distance; dst += x.
            std::vector<int> bits;
            for (int k = 31; k >= 0; --k)
                if (c >> k & 1) bits.push_back(k);
            for (size_t k = 1; k < bits.size(); ++k) {
                emit(mk(Op::SHLQ, -1, dst, bits[k - 1] - bits[k]));
                emit(mk(Op::ADD, x, dst));
            }
            if (bits.back()) emit(mk(Op::SHLQ, -1, dst, bits.back()));
            return;
        }
        if (std::has_single_bit(c + low)) {
            // c = 2^a - 2^b
            const int a = std::countr_zero(c + low), b = std::countr_zero(low);
            emit(mk(Op::SHLQ, -1, dst, a - b));
            emit(mk(Op::SUB, x, dst));
            if (b) emit(mk(Op::SHLQ, -1, dst, b));
            return;
        }
        err("multiplication by " + std::to_string(c) + ": more than three shift-add steps; use mul16/imul16 "
            "when both factors have 16 bits");
    }

    // ------------------------------------------------------------------------------------------- Conditions
    void cond(const Expr& e, int t, int f) {
        const int save = line_;
        if (e.line) line_ = e.line;
        cond_(e, t, f);
        line_ = save;
    }

    void cond_(const Expr& e, int t, int f) {
        if (e.k == Expr::Binary && (e.op == "&&" || e.op == "||")) {
            const int m = new_block();
            if (e.op == "&&") cond(*e.a, m, f);
            else cond(*e.a, t, m);
            start(m);
            cond(*e.b, t, f);
            return;
        }
        if (e.k == Expr::Unary && e.op == "!") return cond(*e.a, f, t);
        if (e.k == Expr::Binary && (e.op == "==" || e.op == "!=" || e.op == "<" || e.op == "<=" || e.op == ">" ||
                                    e.op == ">=")) {
            Val a = expr(*e.a), b = expr(*e.b);
            return compare(a, e.op, b, t, f);
        }
        Val v = expr(e);
        compare(v, "!=", konst(0), t, f);
    }

    void const_branch(bool c, int t, int f) {
        if (c) term_jump(t);
        else term_jump(f);
    }

    void compare(Val a, std::string op, Val b, int t, int f) {
        Type ty = combine(a, b, "+");
        if (a.ty.k == Type::Ptr || b.ty.k == Type::Ptr) ty = Type{Type::U32};
        if (a.is_const && b.is_const) {
            const uint32_t x = uint32_t(a.c), y = uint32_t(b.c);
            const bool s = ty.k == Type::I32;
            const int64_t X = s ? int64_t(int32_t(x)) : int64_t(x), Y = s ? int64_t(int32_t(y)) : int64_t(y);
            bool r = op == "==" ? X == Y : op == "!=" ? X != Y : op == "<" ? X < Y : op == "<=" ? X <= Y : op == ">" ? X > Y
                                                                                                                    : X >= Y;
            return const_branch(r, t, f);
        }
        if (a.is_const) {
            std::swap(a, b);
            if (op == "<") op = ">";
            else if (op == ">") op = "<";
            else if (op == "<=") op = ">=";
            else if (op == ">=") op = "<=";
        }
        Block& bl = cur();
        if (op == "==" || op == "!=") {
            const int c = op == "==" ? cc::EQ : cc::NE;
            if (b.is_const && int32_t(b.c) == 0 && flags_of(a.reg)) return term_cond(c, t, f, int(bl.ins.size()) - 1);
            if (b.is_const && int32_t(b.c) >= -16 && int32_t(b.c) <= 15) emit(mk(Op::CMPQ, -1, reg(a), int32_t(b.c)));
            else emit(mk(Op::CMP, reg(b), reg(a)));
            return term_cond(c, t, f, int(cur().ins.size()) - 1);
        }
        if (ty.k == Type::I32) {
            // Signed: against 0 through N (MI/PL); otherwise flip both sign bits and compare unsigned,
            // because JRISC has no overflow flag.
            if (b.is_const && int32_t(b.c) == 0 && (op == "<" || op == ">=")) {
                const int c = op == "<" ? cc::MI : cc::PL;
                if (flags_of(a.reg)) return term_cond(c, t, f, int(bl.ins.size()) - 1);
                emit(mk(Op::CMPQ, -1, reg(a), 0));
                return term_cond(c, t, f, int(cur().ins.size()) - 1);
            }
            mf_.notes.push_back("line " + std::to_string(line_) + ": signed comparison " + op +
                                " costs two xor and a constant (no overflow flag); with u32 "
                                "or against 0 (< 0, >= 0) it is 2 to 4 cycles cheaper");
            const int k = reg(konst(0x80000000));
            const int ra = own(a);
            emit(mk(Op::XOR, k, ra));
            Val nb;
            if (b.is_const) nb = konst(uint32_t(b.c) ^ 0x80000000u);
            else {
                const int rb = own(b);
                emit(mk(Op::XOR, k, rb));
                nb = tempv(rb, Type{Type::U32});
            }
            a = tempv(ra, Type{Type::U32});
            b = nb;
        }
        // Unsigned: cmp rs,rd computes rd - rs, C = borrow (rd < rs).
        if (b.is_const) {
            const uint32_t c = uint32_t(b.c);
            if (op == "<" && c == 0) return const_branch(false, t, f);
            if (op == ">=" && c == 0) return const_branch(true, t, f);
            if (op == ">" && c == 0xFFFFFFFFu) return const_branch(false, t, f);
            if (op == "<=" && c == 0xFFFFFFFFu) return const_branch(true, t, f);
            uint32_t q = c;
            if (op == ">") { op = ">="; q = c + 1; }
            else if (op == "<=") { op = "<"; q = c + 1; }
            if (q <= 15) {
                emit(mk(Op::CMPQ, -1, reg(a), int32_t(q)));
                return term_cond(op == "<" ? cc::CS : cc::CC, t, f, int(cur().ins.size()) - 1);
            }
            b = konst(q);
        }
        if (op == "<" || op == ">=") {
            emit(mk(Op::CMP, reg(b), reg(a)));
            return term_cond(op == "<" ? cc::CS : cc::CC, t, f, int(cur().ins.size()) - 1);
        }
        emit(mk(Op::CMP, reg(a), reg(b)));  // b - a
        return term_cond(op == ">" ? cc::CS : cc::CC, t, f, int(cur().ins.size()) - 1);
    }

    // If the last instruction in the block sets the flags from exactly this register (e.g. subq #1,n), no cmpq is needed.
    bool flags_of(int r) {
        const Block& b = cur();
        if (b.ins.empty() || r < 0) return false;
        const Ins& l = b.ins.back();
        return l.in().flags_out && l.in().writes_rd && l.rd == r && l.op != Op::BTST;
    }

    // ------------------------------------------------------------------------------------------- Statements
    void stmts(const std::vector<StmtP>& v) {
        scopes_.emplace_back();
        memo_clear();  // Loop bodies are also generated twice in a row (unrolled), the counters in between
        for (const auto& s : v) {
            if (!open_) start(new_block());  // unreachable code: own block, removed later
            stmt(*s);
        }
        memo_clear();
        scopes_.pop_back();
    }

    void assign_var(VarInfo& vi, const Val& v) {
        if (v.is_const) {
            const uint32_t c = uint32_t(v.c);
            if (c <= 31) emit(mk(Op::MOVEQ, -1, vi.reg, int32_t(c)));
            else if (o_.hoist && depth_ > 0) emit(mk(Op::MOVE, hoist(c), vi.reg));
            else emit(mk(Op::MOVEI, -1, vi.reg, int32_t(c)));
            return;
        }
        if (v.reg != vi.reg) emit(mk(Op::MOVE, v.reg, vi.reg));
    }

    void stmt(const Stmt& s) {
        if (s.line) line_ = s.line;
        switch (s.k) {
            case Stmt::Var: {
                Val v = expr(*s.e);
                Type ty = s.has_type ? s.ty : v.ty;
                if (ty.k == Type::Bool) err("bool variables come later; use u32");
                VarInfo vi{newv(), ty};
                if (!v.is_const && v.temp) vi.reg = v.reg;  // take the result directly
                else assign_var(vi, v);
                if (ty.k == Type::Ptr && !o_.no_prov) {   // origin for "cannot be the same"
                    const std::string r = ptr_root(s.e.get(), data_);
                    const auto& body = inl_.empty() ? f_.body : inl_.back().g->body;
                    if (!r.empty() && r[0] != '=' && prov_stable(body, s.name, r, data_)) vi.prov = r;
                }
                scopes_.back()[s.name] = vi;
                memo_kill(s.name);
                return;
            }
            case Stmt::Assign: return assign(s);
            case Stmt::If: {
                const int tb = new_block(), jb = new_block();
                const int eb = s.els.empty() ? jb : new_block();
                cond(*s.e, tb, eb);
                start(tb);
                stmts(s.body);
                if (!s.els.empty()) {
                    term_jump(jb);
                    start(eb);
                    stmts(s.els);
                }
                term_fall(jb);
                start(jb);
                return;
            }
            case Stmt::While: return while_(s);
            case Stmt::For: return for_(s);
            case Stmt::Return: {
                if (!inl_.empty()) {  // embedded function: assign the result, continue behind the call
                    // Copy, not a reference: a call in the result expression creates another embedding and may
                    // move inl_
                    Inl in = inl_.back();
                    if (s.e && s.e->k == Expr::Call && s.e->name == "__tuple") {   // several results
                        if (s.e->args.size() != 1 + in.more.size())
                            err(in.g->name + ": " + std::to_string(1 + in.more.size()) + " results expected");
                        assign_var(in.res, expr(*s.e->args[0]));
                        for (size_t k = 0; k < in.more.size(); ++k) assign_var(in.more[k], expr(*s.e->args[k + 1]));
                    } else if (s.e) {
                        if (in.g->ret.k == Type::Void) err("return with a value in a function without result");
                        if (!in.more.empty()) err(in.g->name + ": " + std::to_string(1 + in.more.size()) + " results expected");
                        assign_var(in.res, expr(*s.e));
                    } else if (in.g->ret.k != Type::Void) {
                        err("return without a value");
                    }
                    term_jump(in.cont);
                    return;
                }
                if (s.e) {
                    if (f_.ret.k == Type::Void) err("return with a value in a function without result");
                    // a function that is not embedded returns only the first result (r0)
                    const Expr& re = (s.e->k == Expr::Call && s.e->name == "__tuple") ? *s.e->args[0] : *s.e;
                    Val v = expr(re);
                    if (v.is_const) {
                        const uint32_t c = uint32_t(v.c);
                        emit(c <= 31 ? mk(Op::MOVEQ, -1, 0, int32_t(c)) : mk(Op::MOVEI, -1, 0, int32_t(c)));
                    } else {
                        emit(mk(Op::MOVE, v.reg, 0));
                    }
                } else if (f_.ret.k != Type::Void) {
                    err("return without a value");
                }
                cur().term = Block::Term::Ret;
                open_ = false;
                return;
            }
            case Stmt::Break:
                if (loops_.empty()) err("break outside a loop");
                return term_jump(loops_.back().brk);
            case Stmt::Continue:
                if (loops_.empty()) err("continue outside a loop");
                loops_.back().cont_used = true;
                return term_jump(loops_.back().cont);
            case Stmt::ExprS:
                if (s.e && s.e->k == Expr::Call &&
                    (s.e->name == "blit_copy" || s.e->name == "blit_fill" || s.e->name == "blit_wait" ||
                     s.e->name == "__ovl_copy" ||
                     s.e->name == "blit_span" || s.e->name == "blit_gouraud" || s.e->name == "blit_zspan" ||
                   s.e->name == "blit_tex" || s.e->name == "blit_sprite")) {
                    expr(*s.e);
                    return;
                }
                if (s.e && s.e->k == Expr::Call)
                    for (const Func& g : u_.lib)
                        if (g.name == s.e->name) {
                            expr(*s.e);
                            return;
                        }
                if (s.e && s.e->k == Expr::Call)
                    for (const Func& g : u_.funcs)
                        if (g.name == s.e->name) {
                            expr(*s.e);  // Call of a jc function for its effect
                            return;
                        }
                err("expression without effect");
        }
    }

    void assign(const Stmt& s) {
        const Expr& l = *s.lhs;
        std::string op = s.op.substr(0, s.op.size() - 1);  // "+=" -> "+", "=" -> ""
        if (l.k == Expr::Var) {
            VarInfo* vi = find_var(l.name);
            if (!vi) err("unknown variable " + l.name);
            if (op.empty()) {
                // x = x op y: direkt im Register von x rechnen
                const Expr& r = *s.e;
                if (r.k == Expr::Binary && r.a && r.a->k == Expr::Var && r.a->name == l.name && !uses_name(r.b.get(), l.name) &&
                    std::string("+-&|^<<>>*/%").find(r.op) != std::string::npos && r.op != "&&" && r.op != "||") {
                    Val y = expr(*r.b);
                    Val x;
                    x.reg = vi->reg;
                    x.ty = vi->ty;
                    into(r.op, vi->reg, y, combine(x, y, r.op.c_str()));
                    memo_kill(l.name);
                    return;
                }
                Val v = expr(r);
                assign_var(*vi, v);
                memo_kill(l.name);
                return;
            }
            Val y = expr(*s.e);
            Val x;
            x.reg = vi->reg;
            x.ty = vi->ty;
            into(op, vi->reg, y, combine(x, y, op.c_str()));
            memo_kill(l.name);
            return;
        }
        if (narrow_write(s)) return;
        if (const int w = ew_of(l); w < 4) {   // t[i] = v in an array of narrow values
            Val v = expr(*s.e);
            if (!op.empty()) v = binop(op, narrow_elem_load(l, w), v);
            store(narrow_elem_addr(l, w), v, w);
            memo_kill_store(l);
            return;
        }
        Val addr;
        if (l.k == Expr::Deref) addr = expr(*l.a);
        else if (l.k == Expr::Index) addr = index_val(l);
        else err("assignment only to variables, *p or p[i]");
        if (!addr.is_const && addr.temp) addr.temp = false;  // the address stays the same for load and store
        Val v = expr(*s.e);
        if (!op.empty()) {
            Val old = load(addr);
            v = binop(op, old, v);
        }
        store(addr, v);
        memo_kill_store(l);
        // the value just stored is ready for the next read of the same element
        if (cse_ && l.k == Expr::Index && addr.ty.space == Space::Dram && (v.is_const || v.temp || cse_regs_.count(v.reg))) {
            Val fv = v;
            fv.temp = false;
            fv.lit = false;
            fv.ty = Type{addr.ty.elem};
            memo_put(key(l, 'L'), fv, CseDef{&s, 2});
        }
    }

    int loop_reg(int body) {
        if (!o_.jump_reg) return -1;
        if (o_.hoist) {
            const int r = newv();
            loopaddr_[body] = r;
            return r;
        }
        const int r = newv();
        Ins i = mk(Op::MOVEI, -1, r);
        i.target = body;
        i.note = "loop address";
        emit(i);
        return r;
    }

    void finish_latch(int jreg) {
        Block& b = cur();
        if (b.term == Block::Term::Cond && jreg >= 0) {
            b.jreg = jreg;
            b.loop_latch = true;
        } else if (b.term == Block::Term::Cond) {
            b.loop_latch = true;
        }
    }

    void while_(const Stmt& s) {
        const int body = new_block(), exit = new_block(), latch = new_block();
        const int jreg = loop_reg(body);
        cond(*s.e, body, exit);
        loops_.push_back({exit, latch});
        ++depth_;
        start(body);
        stmts(s.body);
        --depth_;
        const bool cu = loops_.back().cont_used;
        loops_.pop_back();
        ++depth_;
        if (open_) {
            if (s.line) line_ = s.line;
            cond(*s.e, body, exit);
            finish_latch(jreg);
        }
        if (cu) {
            start(latch);
            if (s.line) line_ = s.line;
            cond(*s.e, body, exit);
            finish_latch(jreg);
        }
        --depth_;
        start(exit);
    }

    void for_(const Stmt& s) {
        Val a = expr(*s.from), b = expr(*s.to);
        Type ty = combine(a, b, "+");
        if (ty.k == Type::Ptr) err("for over a pointer: use while");
        const int body = new_block(), exit = new_block(), latch = new_block();
        // Pointer induction: X[i] with unchanged X and unchanged i becomes a pointer that grows by 4 per iteration:
        // load (pX) instead of move, shlq, add, load (3 instructions fewer).
        std::vector<IndKey> xs;
        int other = 0;
        collect_index(s.body, s.name, xs, other);
        const size_t ind0 = induced_.size();
        struct HoistKeep {
            std::map<std::pair<std::string, int64_t>, Val>& m;
            std::map<std::pair<std::string, int64_t>, Val> old;
            ~HoistKeep() { m = std::move(old); }
        } hoist_keep{hold_ld_, hold_ld_};
        const std::set<std::string> pre = hoist_loads(s);
        // Several fields of the same element in local RAM (src[i].x, .y, .z = src[3 i], src[3 i + 1], ...)
        // share a pointer in r14/r15 and are reached with load/store (r14+n) (indexed access
        // costs as much as (Rn)); only with base registers (o_.index, without calls) and while r14/r15 are free
        std::map<std::pair<std::string, int64_t>, std::vector<int64_t>> grp;
        for (const IndKey& x : xs) grp[{x.x, x.k}].push_back(x.c);
        std::map<std::pair<std::string, int64_t>, std::pair<int, int64_t>> shared;   // -> (r14/r15, smallest c)
        std::vector<std::pair<std::string, int>> restore;
        auto restore_bases = [&] {
            for (const auto& [n, r] : restore) {
                Ins i = mk(Op::MOVEI, -1, r);
                i.sym = n;
                i.note = "base register again after the loop";
                emit(i);
            }
        };
        size_t nreg = xs.size();
        if (o_.induce && o_.index && !o_.no_shared && !writes_name(s.body, s.name)) {
            std::set<int> busy;
            // Base of a table that does not occur in the body: the loop takes over the register, afterwards movei again
            for (const auto& [n, r] : base_data_)
                if (!pre.count(n) && uses_other(s.body, n, s.name)) busy.insert(r);
            for (const auto& [v, r] : base_var_) busy.insert(r);
            for (const Induced& d : induced_)
                if (d.reg == 14 || d.reg == 15) busy.insert(d.reg);
            for (const auto& [g, cs] : grp) {
                if (cs.size() < 2 || writes_name(s.body, g.first)) continue;
                const int64_t lo = *std::min_element(cs.begin(), cs.end()), hi = *std::max_element(cs.begin(), cs.end());
                if (hi - lo > 32) continue;
                const VarInfo* vi = find_var(g.first);
                const auto d = data_.find(g.first);
                const Space sp = vi ? vi->ty.space : (d != data_.end() ? d->second->space : Space::Dram);
                if (sp != Space::Local || (vi && vi->ty.k != Type::Ptr) || (!vi && d == data_.end())) continue;
                const int phys = !busy.count(15) ? 15 : !busy.count(14) ? 14 : -1;
                if (phys < 0) break;
                busy.insert(phys);
                shared[g] = {phys, lo};
                for (const auto& [n, r] : base_data_)
                    if (r == phys) restore.emplace_back(n, r);
                nreg -= cs.size() - 1;
            }
        }
        if (o_.induce && !xs.empty() && !writes_name(s.body, s.name) && nreg <= 6) {
            std::set<std::pair<std::string, int64_t>> made;
            for (const IndKey& x : xs) {
                if (auto sh = shared.find({x.x, x.k}); sh != shared.end()) {
                    const auto [phys, lo] = sh->second;
                    if (!made.count(sh->first)) {
                        made.insert(sh->first);
                        Expr ve;
                        ve.k = Expr::Var;
                        ve.name = x.x;
                        ve.line = s.line;
                        Val px = expr(ve);
                        Val ia = a;
                        ia.ty = ty;
                        Val pa = index_addr(px, binop("+", binop("*", ia, konst(x.k)), konst(lo)));
                        emit(mk(Op::MOVE, reg(pa), phys));
                        mf_.notes.push_back(x.x + "[" + std::to_string(x.k) + " " + s.name + " + c] via r" +
                                            std::to_string(phys) + " (shared loop pointer)");
                    }
                    Expr ve;
                    ve.k = Expr::Var;
                    ve.name = x.x;
                    Val px = expr(ve);
                    induced_.push_back({x.x, s.name, phys, px.ty, x.k, x.c, int(x.c - lo)});
                    continue;
                }
                if (writes_name(s.body, x.x)) {
                    ++other;
                    continue;
                }
                Expr ve;
                ve.k = Expr::Var;
                ve.name = x.x;
                ve.line = s.line;
                Val px = expr(ve);
                if (px.ty.k != Type::Ptr) {
                    ++other;
                    continue;
                }
                // Start: X + 4 (k a + c)
                Val ia = a;
                ia.ty = ty;
                Val off = binop("+", binop("*", ia, konst(x.k)), konst(x.c));
                Val pa = index_addr(px, off);
                const int r = (!pa.is_const && pa.temp) ? pa.reg : own(pa);
                induced_.push_back({x.x, s.name, r, px.ty, x.k, x.c});
            }
        } else {
            other += int(xs.size());
        }
        auto step_ptrs = [this, ind0] {
            std::set<int> done;
            for (size_t k = ind0; k < induced_.size(); ++k)
                if (done.insert(induced_[k].reg).second)
                    emit(mk(Op::ADDQ, -1, induced_[k].reg, int32_t(4 * induced_[k].k)));
        };
        const bool counter = !uses_name(s.body, s.name) || (induced_.size() > ind0 && other == 0);
        std::function<void()> latch_code;
        int jreg = -1;
        bool unrolled = false;
        if (counter) {
            // Counting loop downward: subq #1 sets Z, no cmp needed.
            int cnt;
            // Unroll twice: an odd count once up front, then the counter halved. The scheduler interleaves
            // the two copies; loop end (subq, jump 3 clocks) only every second iteration.
            int nstm = 0;
            const bool unr = o_.unroll && simple_body(s.body, nstm) && nstm <= 12;
            auto copy = [&] {
                stmts(s.body);
                step_ptrs();
            };
            if (a.is_const && b.is_const) {
                const bool sg = ty.k == Type::I32;
                const int64_t A = sg ? int64_t(int32_t(a.c)) : a.c, B = sg ? int64_t(int32_t(b.c)) : b.c;
                if (B <= A) {  // body never runs
                    induced_.resize(ind0);
                    restore_bases();
                    return;
                }
                const int64_t T = B - A;
                unrolled = unr && T >= 2;
                if (unrolled && (T & 1)) copy();
                cnt = fresh_const(uint32_t(unrolled ? T / 2 : T));
                jreg = loop_reg(body);
                term_fall(body);
            } else {
                Val n = binop("-", b, a);
                cnt = own(n);
                jreg = loop_reg(body);
                Val ca = a, cb = b;
                ca.ty = ty;
                cb.ty = ty;
                // do not overwrite: in `for i in 0..n` n - 0 is the same register as the counter, and the
                // signed compare (i32) would otherwise flip the sign bit in the counter itself (2^31 passes)
                ca.temp = false;
                cb.temp = false;
                unrolled = unr;
                if (unrolled) {
                    const int pre = new_block(), peel = new_block(), half = new_block();
                    compare(ca, "<", cb, pre, exit);
                    start(pre);
                    emit(mk(Op::BTST, -1, cnt, 0));
                    term_cond(cc::EQ, half, peel, int(cur().ins.size()) - 1);
                    start(peel);
                    copy();
                    term_fall(half);
                    start(half);
                    emit(mk(Op::SHRQ, -1, cnt, 1));
                    term_cond(cc::NE, body, exit, int(cur().ins.size()) - 1);
                } else {
                    compare(ca, "<", cb, body, exit);
                }
            }
            latch_code = [this, cnt, step_ptrs] {
                step_ptrs();
                emit(mk(Op::SUBQ, -1, cnt, 1));
            };
            loops_.push_back({exit, latch});
            ++depth_;
            start(body);
            stmts(s.body);
            if (unrolled) {
                step_ptrs();
                stmts(s.body);
            }
            --depth_;
            const bool cu = loops_.back().cont_used;
            loops_.pop_back();
            ++depth_;
            auto close = [&] {
                line_ = s.line;
                latch_code();
                term_cond(cc::NE, body, exit, int(cur().ins.size()) - 1);
                finish_latch(jreg);
            };
            if (open_) close();
            if (cu) {
                start(latch);
                close();
            }
            --depth_;
            induced_.resize(ind0);
            start(exit);
            restore_bases();
            return;
        }
        // With a loop variable: i = a; while i < b.
        VarInfo vi{newv(), ty};
        assign_var(vi, a);
        Val end = b;
        if (!b.is_const && !b.temp) {
            Val t = tempv(own(b), ty);
            end = t;
        }
        end.ty = ty;
        // the bound lives through all passes; the signed compare (i32) must not flip it
        end.temp = false;
        jreg = loop_reg(body);
        Val iv;
        iv.reg = vi.reg;
        iv.ty = ty;
        compare(iv, "<", end, body, exit);
        loops_.push_back({exit, latch});
        scopes_.emplace_back();
        scopes_.back()[s.name] = vi;
        ++depth_;
        start(body);
        stmts(s.body);
        --depth_;
        const bool cu = loops_.back().cont_used;
        loops_.pop_back();
        ++depth_;
        auto close = [&] {
            line_ = s.line;
            step_ptrs();
            emit(mk(Op::ADDQ, -1, vi.reg, 1));
            compare(iv, "<", end, body, exit);
            finish_latch(jreg);
        };
        if (open_) close();
        if (cu) {
            start(latch);
            close();
        }
        --depth_;
        scopes_.pop_back();
        induced_.resize(ind0);
        start(exit);
        restore_bases();
    }

    const Unit& u_;
    const Func& f_;
    const CompileOpts& o_;
    MFunc mf_;
    std::vector<Block> all_;
    std::vector<int> order_;
    int cur_ = 0;
    bool open_ = true;
    int nv_ = kVirt;
    int line_ = 0;
    int depth_ = 0;
    struct Induced {
        std::string x, i;
        int reg;
        Type ty;
        int64_t k = 1, c = 0;  // pointer to X[k i + c], step 4 k
        int idx = 0;           // shared pointer in r14/r15, access (r14+idx) to X[k i + c]
    };
    std::vector<Induced> induced_;
    struct Inl {
        const Func* g = nullptr;
        VarInfo res{-1, {}};
        std::vector<VarInfo> more;   // further results
        int cont = -1;
    };
    std::vector<Val> last_more_;    // further results of the last embedded call (__more)
    std::vector<Inl> inl_;  // open embeddings (innermost last)  // running pointers of the open for loops
    std::vector<std::map<std::string, VarInfo>> scopes_;
    std::vector<LoopCtx> loops_;
    std::map<std::string, const Data*> data_;
    std::map<uint32_t, int> hoisted_;
    std::map<int, uint32_t> kconst_;   // vreg -> known constant
    std::map<int, int> loopaddr_;
    std::map<std::string, int> hoisted_sym_;
    std::map<int, Op> last_op_;  // last producing instruction per vreg (TRM bug 25)
};

}  // namespace

MFunc codegen(const Unit& u, const Func& f, const CompileOpts& o) {
    if (!o.cse || std::getenv("JC_NOCSE")) return Gen(u, f, o).run();  // JC_NOCSE: debugging aid for comparison
    Cse cse;
    Gen(u, f, o, &cse).run();
    cse.probe = false;
    return Gen(u, f, o, &cse).run();
}

}  // namespace jc
