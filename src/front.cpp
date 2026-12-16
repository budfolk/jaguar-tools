#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <map>
#include "front.h"
#include <cctype>
#include <set>
#include <sstream>

namespace jc {

const char* space_name(Space s) {
    switch (s) {
        case Space::Local: return "local";
        case Space::Dram: return "dram";
        case Space::Io: return "io";
    }
    return "?";
}

std::string Type::str() const {
    switch (k) {
        case Void: return "void";
        case U32: return "u32";
        case I32: return "i32";
        case Bool: return "bool";
        case Ptr: return std::string("*") + space_name(space) + " " + (!rec.empty() ? rec : elem == I32 ? "i32" : "u32");
    }
    return "?";
}

// Keys in pad(n). Bits 0..15: the four rows of the matrix with four columns each, 16..19 A, B, C, Option,
// 20 pause. Also for the C header (JC_PAD_*).
const std::vector<std::pair<std::string, int64_t>>& pad_constants() {
    static const std::vector<std::pair<std::string, int64_t>> t = {
        {"PAD_UP", 0x1}, {"PAD_DOWN", 0x2}, {"PAD_LEFT", 0x4}, {"PAD_RIGHT", 0x8}, {"PAD_STAR", 0x10}, {"PAD_7", 0x20},
        {"PAD_4", 0x40}, {"PAD_1", 0x80}, {"PAD_0", 0x100}, {"PAD_8", 0x200}, {"PAD_5", 0x400}, {"PAD_2", 0x800},
        {"PAD_HASH", 0x1000}, {"PAD_9", 0x2000}, {"PAD_6", 0x4000}, {"PAD_3", 0x8000}, {"PAD_A", 0x10000},
        {"PAD_B", 0x20000}, {"PAD_C", 0x40000}, {"PAD_OPTION", 0x80000}, {"PAD_PAUSE", 0x100000}};
    return t;
}

namespace {
std::string sound_decl(const Sound& s);

struct Tok {
    enum K { Id, Num, Punct, End } k = End;
    std::string s;
    int64_t v = 0;
    int line = 0;
};

// string literals "..." become names jc_str_N; the text goes to *strs (allowed only in the program text)
std::vector<Tok> lex(const std::string& src, std::vector<std::string>* strs = nullptr) {
    std::vector<Tok> out;
    int line = 1;
    size_t i = 0;
    auto err = [&](const std::string& m) { throw CompileError(line, m); };
    static const char* puncts[] = {"<<=", ">>=", "->", "..", ".", "==", "!=", "<=", ">=", "<<", ">>", "&&", "||", "+=", "-=",
                                   "&=", "|=", "^=", "*=", "/=", "%=", "+", "-", "*", "/", "%", "&", "|", "^", "~", "!",
                                   "<", ">", "=", "(", ")", "{", "}", "[", "]", ",", ";", ":"};
    while (i < src.size()) {
        const char c = src[i];
        if (c == '\n') {
            ++line;
            ++i;
            continue;
        }
        if (std::isspace(static_cast<unsigned char>(c))) {
            ++i;
            continue;
        }
        if (c == '/' && i + 1 < src.size() && src[i + 1] == '/') {
            while (i < src.size() && src[i] != '\n') ++i;
            continue;
        }
        Tok t;
        t.line = line;
        if (c == '"') {
            if (!strs) err("string literal not allowed here");
            std::string s;
            size_t j = i + 1;
            for (;; ++j) {
                if (j >= src.size() || src[j] == '\n') err("string literal without closing '\"'");
                char ch = src[j];
                if (ch == '"') break;
                if (ch == '\\') {
                    ++j;
                    if (j >= src.size() || (src[j] != '"' && src[j] != '\\')) err("in a string only \\\" and \\\\ are escapes");
                    ch = src[j];
                }
                if (static_cast<unsigned char>(ch) < 32 || static_cast<unsigned char>(ch) > 126)
                    err("string literal: only ASCII 32..126 (the font of text)");
                s += ch;
            }
            t.k = Tok::Id;
            t.s = "jc_str_" + std::to_string(strs->size());
            strs->push_back(s);
            i = j + 1;
        } else if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
            size_t j = i;
            while (j < src.size() && (std::isalnum(static_cast<unsigned char>(src[j])) || src[j] == '_')) ++j;
            t.k = Tok::Id;
            t.s = src.substr(i, j - i);
            i = j;
        } else if (std::isdigit(static_cast<unsigned char>(c)) || (c == '$' && i + 1 < src.size() &&
                                                                   std::isxdigit(static_cast<unsigned char>(src[i + 1])))) {
            int base = 10;
            size_t j = i;
            if (c == '$') {
                base = 16;
                ++j;
            } else if (c == '0' && i + 1 < src.size() && (src[i + 1] == 'x' || src[i + 1] == 'X')) {
                base = 16;
                j += 2;
            } else if (c == '0' && i + 1 < src.size() && (src[i + 1] == 'b' || src[i + 1] == 'B')) {
                base = 2;
                j += 2;
            }
            uint64_t v = 0;
            size_t d0 = j;
            while (j < src.size() && (std::isxdigit(static_cast<unsigned char>(src[j])) || src[j] == '_')) {
                if (src[j] != '_') {
                    const char h = char(std::tolower(static_cast<unsigned char>(src[j])));
                    const int dv = h <= '9' ? h - '0' : h - 'a' + 10;
                    if (dv >= base) err("digit does not match the base");
                    v = v * uint64_t(base) + uint64_t(dv);
                    if (v > 0xFFFFFFFFull) err("number larger than 32 bits");
                }
                ++j;
            }
            if (j == d0) err("number without digits");
            t.k = Tok::Num;
            t.v = int64_t(v);
            i = j;
        } else {
            bool ok = false;
            for (const char* p : puncts) {
                const size_t n = std::char_traits<char>::length(p);
                if (src.compare(i, n, p) == 0) {
                    t.k = Tok::Punct;
                    t.s = p;
                    i += n;
                    ok = true;
                    break;
                }
            }
            if (!ok) err(std::string("unknown character '") + c + "'");
        }
        out.push_back(std::move(t));
    }
    Tok e;
    e.line = line;
    out.push_back(e);
    return out;
}

class Parser {
public:
    explicit Parser(std::vector<Tok> t, const HotMap& hot = {}) : t_(std::move(t)), hot_(hot) {}
    void source_lines(int n) { nlines_ = n; }

    void unit(Unit& u) {
        while (peek().k != Tok::End) {
            if (is("gpu") || is("dsp")) {
                u.funcs.push_back(func());
                if (frame_new_) {
                    const Func& f = u.funcs.back();
                    if (f.name != "main" || f.cpu != Cpu::Gpu || f.irq >= 0)
                        throw CompileError(f.line, "frame { } belongs in gpu fn main (the game loop of the program)");
                    frame_new_ = false;
                }
            } else if (is("data")) {
                u.data.push_back(data());
                if (!u.data.back().rec.empty()) data_rec_[u.data.back().name] = u.data.back().rec;
                if (u.data.back().scalar) scalar_data_.insert(u.data.back().name);
                // hot fields: the local table and the two partial structures
                for (Data& x : extra_data_) u.data.push_back(std::move(x));
                extra_data_.clear();
            } else if (is("test")) {
                u.tests.push_back(test());
            } else if (is("screen")) {
                screen(u);
            } else if (is("sound")) {
                sound(u);
            } else if (is("layer") || is("tilemap")) {
                layer(u);
            } else if (is("camera")) {
                camera(u);
            } else if (is("struct")) {
                u.recs.push_back(rec());
            } else if (is("const")) {
                konst();
            } else {
                err("expected gpu fn, dsp fn, data, struct, const, screen, layer, tilemap, camera, sound or test");
            }
        }
        for (const auto& [n, _] : hot_)
            if (n.rfind("wide:", 0) != 0 && n.rfind("frame:", 0) != 0 && n.rfind("job:", 0) != 0 && !split_.count(n)) throw CompileError(0, "--hot " + n + ": no DRAM table of structs with that name");
        for (const auto& [n, sp] : split_) {
            u.recs.push_back(recs_.at(sp.hot));
            u.recs.push_back(recs_.at(sp.cold));
        }
        u.uses_pad = uses_pad_;
        if (frame_fields_) {
            u.frame_begin_line = nlines_ + 1;
            u.frame_wait_line = nlines_ + 2;
            u.frame_fields = frame_fields_;
            u.frame_meter = frame_meter_;
        }
        u.field_use = field_use_;
    }

private:
    const Tok& peek(int o = 0) const { return t_[std::min(p_ + size_t(o), t_.size() - 1)]; }
    bool is(const char* s, int o = 0) const {
        const Tok& t = peek(o);
        return (t.k == Tok::Id || t.k == Tok::Punct) && t.s == s;
    }
    [[noreturn]] void err(const std::string& m) const { throw CompileError(peek().line, m); }
    Tok next() { return t_[p_ < t_.size() - 1 ? p_++ : p_]; }
    void expect(const char* s) {
        // a missing ';' at the end of a line belongs to the line before, not to the first word of the next
        if (!is(s) && std::string(s) == ";" && p_ > 0 && t_[p_ - 1].line < peek().line)
            throw CompileError(t_[p_ - 1].line, "expected ';' at the end of the line");
        if (!is(s)) err(std::string("expected '") + s + "'" + (peek().s.empty() ? "" : ", found '" + peek().s + "'"));
        ++p_;
    }
    bool accept(const char* s) {
        if (!is(s)) return false;
        ++p_;
        return true;
    }
    std::string ident() {
        if (peek().k != Tok::Id) err("name expected");
        return next().s;
    }

    Space space() {
        if (accept("local")) return Space::Local;
        if (accept("dram")) return Space::Dram;
        if (accept("io")) return Space::Io;
        err("memory space expected (local, dram, io)");
    }

    Type::K elem_type() {
        if (accept("u32")) return Type::U32;
        if (accept("i32")) return Type::I32;
        if (is("u16") || is("i16") || is("u8") || is("i8"))
            err("only u32/i32 in memory: word and byte accesses to local RAM overwrite the whole longword "
                "; DRAM accesses come with stage S2");
        err("type expected (u32, i32" + std::string(peek().s.empty() ? ")" : "), found '" + peek().s + "'"));
    }

    // struct NAME { field: u32, field: i32, ... }
    Rec rec() {
        Rec r;
        r.line = peek().line;
        expect("struct");
        r.name = ident();
        if (recs_.count(r.name)) err("struct " + r.name + " defined twice");
        expect("{");
        int used = 0;   // bits used in the longword being filled
        while (!is("}")) {
            const std::string f = ident();
            for (auto& x : r.fields)
                if (x.first == f) err("field " + f + " defined twice");
            expect(":");
            // field type: u32, i32 or packed u8, i8, u16, i16, uN, iN
            Field fl;
            fl.first = f;
            // field as a structure (pos: V) or array (h: u32[4], parts: V[3]); whole longwords
            const bool sub = peek().k == Tok::Id && recs_.count(peek().s);
            const bool arr = !sub && (is("u32") || is("i32")) && peek(1).k == Tok::Punct && peek(1).s == "[";
            if (sub || arr) {
                if (sub) fl.sub = next().s;
                else fl.second = next().s == "i32" ? Type::I32 : Type::U32;
                if (sub) fl.second = Type::U32;
                if (accept("[")) {
                    fl.count = int(cexpr());
                    expect("]");
                    if (fl.count < 1) err("count must be at least 1");
                }
                fl.words = (sub ? recs_.at(fl.sub).size() : 1) * std::max(fl.count, 1);
                if (used) ++r.words;
                used = 0;
                fl.word = r.words;
                r.words += fl.words;
                r.fields.push_back(fl);
                r.nested = true;
                if (!accept(",") && !accept(";")) break;
                continue;
            }
            const std::string tn = peek().k == Tok::Id ? peek().s : "";
            int bits = 0;
            if (tn.size() >= 2 && (tn[0] == 'u' || tn[0] == 'i')) {
                bits = 0;
                for (size_t q = 1; q < tn.size(); ++q) {
                    if (!std::isdigit(static_cast<unsigned char>(tn[q])) || bits > 99) {
                        bits = -1;
                        break;
                    }
                    bits = bits * 10 + (tn[q] - '0');
                }
            }
            if (bits < 1 || bits > 32 || (tn[0] == 'i' && bits < 2)) err("field type expected: u32, i32, u8, i8, u16, i16 or uN / iN with N bits (1 to 31)");
            ++p_;
            fl.second = tn[0] == 'i' ? Type::I32 : Type::U32;
            // advisor: "wide:STRUCT" in the HotMap makes the named fields longwords of their own
            if (const auto w = hot_.find("wide:" + r.name); w != hot_.end())
                for (const std::string& x : w->second)
                    if (x == f) bits = 32;
            fl.bits = bits;
            if (bits == 32 || used + bits > 32) {
                if (used) ++r.words;
                used = 0;
            }
            fl.word = r.words;
            if (bits == 32) {
                ++r.words;
            } else {
                fl.shift = 32 - used - bits;
                used += bits;
            }
            r.fields.push_back(fl);
            if (!accept(",") && !accept(";")) break;
        }
        if (used) ++r.words;
        expect("}");
        accept(";");
        if (r.fields.empty()) err("struct without fields");
        recs_[r.name] = r;
        return r;
    }
    // const NAME = number or constant expression of numbers, constants, sizeof and + - * << >> & |
    void konst() {
        expect("const");
        const std::string n = ident();
        if (consts_.count(n)) err("const " + n + " defined twice");
        expect("=");
        consts_[n] = cexpr();
        expect(";");
    }
    int64_t cprim() {
        if (accept("-")) return -cprim();
        if (accept("(")) {
            const int64_t v = cexpr();
            expect(")");
            return v;
        }
        if (peek().k == Tok::Num) return next().v;
        if (accept("sizeof")) {
            expect("(");
            const std::string n = ident();
            expect(")");
            auto it = recs_.find(n);
            if (it == recs_.end()) err("sizeof: unknown struct " + n);
            return int64_t(it->second.size()) * 4;
        }
        const std::string n = ident();
        auto it = consts_.find(n);
        if (it == consts_.end()) err("constant expected, " + n + " is not a const");
        return it->second;
    }
    // precedence as in expressions: * before + - before << >> before & before |
    int64_t cmul() {
        int64_t v = cprim();
        while (accept("*")) v *= cprim();
        return v;
    }
    int64_t cadd() {
        int64_t v = cmul();
        for (;;) {
            if (accept("+")) v += cmul();
            else if (accept("-")) v -= cmul();
            else return v;
        }
    }
    int64_t cshift() {
        int64_t v = cadd();
        for (;;) {
            if (accept("<<")) v <<= cadd();
            else if (accept(">>")) v >>= cadd();
            else return v;
        }
    }
    int64_t cexpr() {
        int64_t v = cshift();
        while (accept("&")) v &= cshift();
        while (accept("|")) {
            int64_t w = cshift();
            while (accept("&")) w &= cshift();
            v |= w;
        }
        return v;
    }

    Type type() {
        Type t;
        if (accept("*")) {
            t.k = Type::Ptr;
            t.space = space();
            if (peek().k == Tok::Id && recs_.count(peek().s)) t.rec = next().s;
            else t.elem = elem_type();
            return t;
        }
        if (accept("bool")) {
            t.k = Type::Bool;
            return t;
        }
        t.k = elem_type();
        return t;
    }

    Func func() {
        Func f;
        f.line = peek().line;
        f.cpu = next().s == "gpu" ? Cpu::Gpu : Cpu::Dsp;
        if (accept("call")) f.call = true;
        else if (accept("overlay")) {
            f.call = f.overlay = true;
        }
        if (accept("irq")) {
            if (f.call) err("call/overlay fn cannot be an interrupt handler");
            const int l = peek().line;
            const std::string src = ident();
            f.irq = irq_number(f.cpu, src);
            if (f.irq < 0)
                throw CompileError(l, "unknown interrupt source " + src +
                                          (f.cpu == Cpu::Gpu ? " (Tom: cpu, dsp, pit, op, blitter)"
                                                             : " (Jerry: cpu, i2s, timer1, timer2, ext0, ext1)"));
            if (peek().k == Tok::Num) f.period = uint32_t(next().v);
        }
        expect("fn");
        var_rec_.clear();
        locals_.clear();
        lstruct_.clear();
        lbits_.clear();
        f.name = ident();
        expect("(");
        if (!is(")")) {
            do {
                Param pa;
                pa.name = ident();
                expect(":");
                if (peek().k == Tok::Id && recs_.count(peek().s)) {   // structure as a value, fields individually
                    const std::string rec = next().s;
                    decl_lstruct(pa.name, rec);
                    std::vector<Flat> fs;
                    flat(rec, pa.name, fs);
                    for (const Flat& x : fs) f.params.push_back(Param{x.path, Type{x.k}});
                    continue;
                }
                pa.ty = type();
                locals_.insert(pa.name);
                if (!pa.ty.rec.empty()) var_rec_[pa.name] = pa.ty.rec;
                f.params.push_back(pa);
            } while (accept(","));
        }
        expect(")");
        cur_ret_rec_.clear();
        if (accept("->")) {
            if (accept("(")) {   // several results
                f.ret = type();
                while (accept(",")) f.rets.push_back(type());
                expect(")");
            } else if (peek().k == Tok::Id && recs_.count(peek().s)) {   // structure as a result: fields as results
                cur_ret_rec_ = next().s;
                std::vector<Flat> fs;
                flat(cur_ret_rec_, "", fs);
                f.ret = Type{fs[0].k};
                for (size_t k = 1; k < fs.size(); ++k) f.rets.push_back(Type{fs[k].k});
                fn_ret_rec_[f.name] = cur_ret_rec_;
            } else {
                f.ret = type();
            }
        }
        if (!f.rets.empty() && f.call) err("several results only for embedded functions (not call/overlay fn)");
        f.body = block();
        f.end_line = t_[p_ - 1].line;
        if (!std::getenv("JC_NOKEEP")) drop_copyback(f.body, f.body);
        if (!std::getenv("JC_NOALIAS")) alias_lets(f);
        return f;
    }

    // var p = t[i]; ... t[i] = p;  Fields that p never changes need not be written back: in between nothing stores
    // (only variables), nothing calls (except pure built-ins) and no name of the index changes.
    static std::string ekey(const Expr* e) {
        if (!e) return "~";
        std::string k = std::to_string(int(e->k)) + "|" + e->name + "|" + e->op + "|" + std::to_string(e->num) + "|" +
                        std::to_string(int(e->as)) + "|" + std::to_string(e->bf_bits) + "(" + ekey(e->a.get()) + "," +
                        ekey(e->b.get());
        for (const auto& x : e->args) k += ";" + ekey(x.get());
        return k + ")";
    }
    static void enames(const Expr* e, std::set<std::string>& n) {
        if (!e) return;
        if (e->k == Expr::Var) n.insert(e->name);
        enames(e->a.get(), n);
        enames(e->b.get(), n);
        for (const auto& x : e->args) enames(x.get(), n);
    }
    static bool calls_impure(const Expr* e) {
        if (!e) return false;
        static const std::set<std::string> pure = {"mac", "mul16", "imul16", "normi", "fxmul", "abs", "__more"};
        if (e->k == Expr::Call && !pure.count(e->name)) return true;
        if (calls_impure(e->a.get()) || calls_impure(e->b.get())) return true;
        for (const auto& x : e->args)
            if (calls_impure(x.get())) return true;
        return false;
    }
    // Does the statement disturb the field in memory or a name of the index? Allowed: assignments to variables except
    // the index names, writing back fields of the same local structure (prefix) to the same table tab (same
    // position: another field does not hit the field, the same field of another element gets the old value)
    static bool disturbs(const Stmt& s, const std::set<std::string>& idx, const std::string& prefix, const std::string& tab) {
        if ((s.k == Stmt::Var || s.k == Stmt::For) && idx.count(s.name)) return true;
        if (s.k == Stmt::Assign && s.lhs) {
            if (s.lhs->k == Expr::Var) {
                if (idx.count(s.lhs->name)) return true;
            } else if (!(s.e && s.e->k == Expr::Var && s.e->name.rfind(prefix, 0) == 0 && s.lhs->k == Expr::Index &&
                         s.lhs->a && s.lhs->a->k == Expr::Var && s.lhs->a->name == tab)) {
                return true;
            }
        }
        for (const Expr* x : {s.e.get(), s.lhs.get(), s.from.get(), s.to.get()})
            if (calls_impure(x)) return true;
        for (const auto& b : s.body)
            if (disturbs(*b, idx, prefix, tab)) return true;
        for (const auto& b : s.els)
            if (disturbs(*b, idx, prefix, tab)) return true;
        return false;
    }
    static void assigned_vars(const std::vector<StmtP>& body, std::set<std::string>& out) {
        for (const auto& s : body) {
            if (s->k == Stmt::Assign && s->lhs && s->lhs->k == Expr::Var) out.insert(s->lhs->name);
            if (s->k == Stmt::For) out.insert(s->name);
            assigned_vars(s->body, out);
            assigned_vars(s->els, out);
        }
    }
    void drop_copyback(std::vector<StmtP>& body, const std::vector<StmtP>& fbody) {
        for (auto& s : body) {
            drop_copyback(s->body, fbody);
            drop_copyback(s->els, fbody);
        }
        std::set<std::string> written;
        bool have = false;
        for (size_t j = 0; j < body.size(); ++j) {
            const Stmt& st = *body[j];
            if (st.k != Stmt::Assign || st.op != "=" || !st.e || st.e->k != Expr::Var || !st.lhs || st.lhs->k != Expr::Index)
                continue;
            const std::string& n = st.e->name;
            const size_t dot = n.find_first_of(".[");
            if (dot == std::string::npos || !lstruct_.count(n.substr(0, dot))) continue;
            size_t kd = j;
            for (size_t k = 0; k < j; ++k)
                if (body[k]->k == Stmt::Var && body[k]->name == n) kd = k;
            if (kd == j || !body[kd]->e) continue;
            if (!have) {
                assigned_vars(fbody, written);
                have = true;
            }
            if (written.count(n) || ekey(body[kd]->e.get()) != ekey(st.lhs.get())) continue;
            std::set<std::string> idx;
            enames(st.lhs.get(), idx);
            bool ok = true;
            const std::string prefix = n.substr(0, dot) + ".";
            const std::string tab = st.lhs->a && st.lhs->a->k == Expr::Var ? st.lhs->a->name : "";
            for (size_t k = kd + 1; k < j && ok; ++k)
                if (tab.empty() || disturbs(*body[k], idx, prefix, tab)) ok = false;
            if (ok) body[j]->k = Stmt::Break, body[j]->name = "__dropped";
        }
        for (size_t j = body.size(); j-- > 0;)
            if (body[j]->k == Stmt::Break && body[j]->name == "__dropped") body.erase(body.begin() + std::ptrdiff_t(j));
    }

    // let p = &t[i] (structure) with unchangeable p, t and i: every p.field becomes t[i].field. Then running
    // pointers and base registers of the loop over i act as for t[i].field, and p costs no register of its own.
    // Condition: p, t (if local) and all names in i are declared exactly once, never assigned, never taken with
    // &; i contains only numbers, names and arithmetic (no load, no call).
    struct NameUse {
        std::map<std::string, int> decl;
        std::set<std::string> written;
    };
    static void name_use(const Expr* e, NameUse& u) {
        if (!e) return;
        if (e->k == Expr::AddrOf) u.written.insert(e->name);
        name_use(e->a.get(), u);
        name_use(e->b.get(), u);
        for (const auto& x : e->args) name_use(x.get(), u);
    }
    static void name_use(const std::vector<StmtP>& body, NameUse& u) {
        for (const auto& s : body) {
            if (s->k == Stmt::Var || s->k == Stmt::For) ++u.decl[s->name];
            if (s->k == Stmt::Assign && s->lhs && s->lhs->k == Expr::Var) u.written.insert(s->lhs->name);
            for (const Expr* x : {s->e.get(), s->lhs.get(), s->from.get(), s->to.get()}) name_use(x, u);
            name_use(s->body, u);
            name_use(s->els, u);
        }
    }
    bool pure_idx(const Expr* e, const std::function<bool(const std::string&)>& stable) const {
        if (!e) return true;
        if (e->k == Expr::Num) return true;
        if (e->k == Expr::Var) return stable(e->name);
        if (e->k != Expr::Binary && e->k != Expr::Unary) return false;
        return pure_idx(e->a.get(), stable) && pure_idx(e->b.get(), stable);
    }
    static int count_var(const Expr* e, const std::string& n) {
        if (!e) return 0;
        int c = (e->k == Expr::Var || e->k == Expr::AddrOf) && e->name == n;
        c += count_var(e->a.get(), n) + count_var(e->b.get(), n);
        for (const auto& x : e->args) c += count_var(x.get(), n);
        return c;
    }
    static int count_var(const std::vector<StmtP>& body, const std::string& n) {
        int c = 0;
        for (const auto& s : body) {
            for (const Expr* x : {s->e.get(), s->lhs.get(), s->from.get(), s->to.get()}) c += count_var(x, n);
            c += count_var(s->body, n) + count_var(s->els, n);
        }
        return c;
    }
    void subst(Expr* e, const std::string& p, const std::string& t, const Expr& idx) {
        if (!e) return;
        if (e->k == Expr::Index && e->a && e->a->k == Expr::Var && e->a->name == p) {
            e->a->name = t;
            if (idx.k == Expr::Num && e->b->k == Expr::Num) e->b->num += idx.num;
            else if (!(idx.k == Expr::Num && idx.num == 0)) e->b = bin("+", clone(idx), std::move(e->b), e->line);
        }
        subst(e->a.get(), p, t, idx);
        subst(e->b.get(), p, t, idx);
        for (auto& x : e->args) subst(x.get(), p, t, idx);
    }
    void subst(std::vector<StmtP>& body, const std::string& p, const std::string& t, const Expr& idx) {
        for (auto& s : body) {
            for (Expr* x : {s->e.get(), s->lhs.get(), s->from.get(), s->to.get()}) subst(x, p, t, idx);
            subst(s->body, p, t, idx);
            subst(s->els, p, t, idx);
        }
    }
    void alias_lets(Func& f) {
        NameUse u;
        for (const Param& pa : f.params) ++u.decl[pa.name];
        name_use(f.body, u);
        auto local = [&](const std::string& n) { return u.decl.count(n) > 0; };
        auto stable = [&](const std::string& n) {
            return !u.written.count(n) && (!local(n) || u.decl.at(n) == 1);
        };
        std::function<void(std::vector<StmtP>&)> walk = [&](std::vector<StmtP>& body) {
            for (size_t k = 0; k < body.size(); ++k) {
                Stmt& s = *body[k];
                walk(s.body);
                walk(s.els);
                if (s.k != Stmt::Var || s.has_type || !s.e || s.e->ptr_rec.empty() || !stable(s.name)) continue;
                const Expr& e = *s.e;
                const Expr* tv = nullptr;
                ExprP idx;
                if (e.k == Expr::Var) {
                    tv = &e;
                    idx = cnum(0, e.line);
                } else if (e.k == Expr::Binary && e.op == "+" && e.a->k == Expr::Var) {
                    tv = e.a.get();
                    if (e.b->k == Expr::Num && e.b->num % 4 == 0) idx = cnum(e.b->num / 4, e.line);
                    else if (e.b->k == Expr::Binary && e.b->op == "<<" && e.b->b->k == Expr::Num && e.b->b->num == 2)
                        idx = clone(*e.b->a);
                }
                if (!tv || !idx || !stable(tv->name) || !pure_idx(idx.get(), stable)) continue;
                const std::string t = tv->name;
                // only from the declaration on: the following statements of the same block (p lives only there)
                for (size_t j = k + 1; j < body.size(); ++j) {
                    std::vector<StmtP> one;
                    one.push_back(std::move(body[j]));
                    subst(one, s.name, t, *idx);
                    body[j] = std::move(one[0]);
                }
                int left = 0;
                for (size_t j = k + 1; j < body.size(); ++j) {
                    std::vector<StmtP> one;
                    one.push_back(std::move(body[j]));
                    left += count_var(one, s.name);
                    body[j] = std::move(one[0]);
                }
                if (!left) {
                    body.erase(body.begin() + std::ptrdiff_t(k));
                    --k;
                }
            }
        };
        walk(f.body);
    }

    // screen NAME: B x H rgb16|cry16 [double];  The buffer goes to the start of the DRAM data ($100000,
    // page boundary), so that blitter and OP hit whole pages.
    // sound NAME: RATE voices N [block B];  Data and I2S handler come as jc text right behind the
    // declaration, play()/mix() as a library (parse)
    void sound(Unit& u) {
        Sound s;
        s.line = peek().line;
        expect("sound");
        if (!u.sounds.empty()) err("only one sound per program");
        s.name = ident();
        expect(":");
        if (peek().k != Tok::Num) err("sample rate expected");
        s.rate = int(next().v);
        expect("voices");
        if (peek().k != Tok::Num) err("voices: count expected");
        s.voices = int(next().v);
        if (accept("music")) {
            if (peek().k != Tok::Num) err("music: number of music voices expected");
            s.music = int(next().v);
            if (s.music < 1 || s.music > 16 || s.music > s.voices) err("sound: music 1 to 16 voices, at most `voices`");
        }
        if (accept("block")) {
            if (peek().k != Tok::Num) err("block: count expected");
            s.block = int(next().v);
        }
        expect(";");
        if (s.voices < 1 || s.voices > 32) err("sound: 1 to 32 voices");
        if (s.block < 8 || s.block > 256 || (s.block & (s.block - 1))) err("sound: block 8 to 256, a power of two");
        if (s.rate < 4000 || s.rate > 48000) err("sound: sample rate 4000 to 48000 Hz");
        u.sounds.push_back(s);
        std::vector<Tok> ts = lex(sound_decl(s));
        if (!ts.empty()) ts.pop_back();  // end marker
        for (Tok& t : ts) t.line = s.line;
        t_.insert(t_.begin() + long(p_), ts.begin(), ts.end());
    }

    // `layer NAME: W x H [depth D] [trans];` and `tilemap NAME: tiles TW x TH [depth D] [trans];` after the screen.
    // Every layer takes four slots in NAME_spr before the sprites (pieces when it wraps in x and y).
    // `camera NAME: focal F [near N] [faces M] [vertices V] [objects K] [textures W] [ahead];` after the screen (16 bits per pixel)
    void camera(Unit& u) {
        Camera c;
        c.line = peek().line;
        expect("camera");
        if (u.screens.empty()) err("a camera needs a screen (declared before it)");
        if (!u.cameras.empty()) err("only one camera per program");
        c.name = ident();
        expect(":");
        expect("focal");
        if (peek().k != Tok::Num) err("focal length in pixels expected");
        c.focal = int(next().v);
        for (;;) {
            auto num = [&](const char* what) {
                if (peek().k != Tok::Num) err(std::string(what) + ": a number expected");
                return int(next().v);
            };
            if (accept("near")) c.near = num("near");
            else if (accept("faces")) c.faces = num("faces");
            else if (accept("vertices")) c.verts = num("vertices");
            else if (accept("objects")) c.objects = num("objects");
            else if (accept("textures")) c.tex = num("textures");
            else if (accept("ahead")) c.ahead = true;
            else break;
        }
        expect(";");
        if (c.focal < 16 || c.focal > 1024) err("focal: 16 to 1024 pixels");
        if (c.near < 1 || c.near > 4096) err("near: 1 to 4096 units");
        if (c.faces < 1 || c.faces > 4096) err("faces: 1 to 4096 polygons per picture");
        if (c.verts < 3 || c.verts > 16384) err("vertices: 3 to 16384 corners per picture");
        if (c.objects < 1 || c.objects > 1024) err("objects: 1 to 1024 per picture");
        if (c.tex != 0 && c.tex != 32 && c.tex != 64 && c.tex != 128 && c.tex != 256)
            err("textures: a width of 32, 64, 128 or 256 pixels (jagobj.py --tex)");
        u.cameras.push_back(c);
    }

    void layer(Unit& u) {
        Layer l;
        l.line = peek().line;
        l.tiles = accept("tilemap");
        if (!l.tiles) expect("layer");
        if (u.screens.empty()) err("a layer needs a screen (declared before it)");
        Screen& sc = u.screens[0];
        l.name = ident();
        expect(":");
        if (l.tiles) expect("tiles");
        if (peek().k != Tok::Num) err(l.tiles ? "tile width expected" : "width expected");
        l.w = int(next().v);
        expect("x");
        if (peek().k != Tok::Num) err(l.tiles ? "tile height expected" : "height expected");
        l.h = int(next().v);
        for (;;) {
            if (accept("depth")) {
                if (peek().k != Tok::Num) err("depth: 16, 8, 4, 2 or 1 bits expected");
                l.bits = int(next().v);
                if (l.bits != 16 && l.bits != 8 && l.bits != 4 && l.bits != 2 && l.bits != 1) err("depth: 16, 8, 4, 2 or 1 bits");
            } else if (accept("trans")) {
                l.trans = true;
            } else {
                break;
            }
        }
        expect(";");
        const int ppp = l.ppp();
        if (l.w < ppp || l.w % ppp) err((l.tiles ? "tilemap: tile width" : "layer: width") + std::string(" must be a multiple of ") +
                                        std::to_string(ppp) + " pixels at " + std::to_string(l.bits) + " bits (one phrase)");
        if (l.h < 1) err("height must be at least 1");
        if (l.tiles) {
            // ring: one tile more than the screen in each direction (at most ceil(W / TW) + 1 are visible)
            const int nx = (sc.w + l.w - 1) / l.w + 1, ny = (sc.h + l.h - 1) / l.h + 1;
            l.bw = nx * l.w;
            l.bh = ny * l.h;
            if (l.w > 256 || l.h > 256) err("tilemap: tiles up to 256 x 256 pixels");
        } else {
            l.bw = l.w;
            l.bh = l.h;
        }
        // DWIDTH has 10 bits (phrases per image line)
        if (l.bw / ppp > 1023) err("layer: at most 1023 phrases per line (" + std::to_string(1023 * ppp) + " pixels at " +
                                   std::to_string(l.bits) + " bits)");
        if (l.bh > 65535) err("layer: height up to 65535 lines");
        for (const Layer& o : u.layers)
            if (o.name == l.name) err("layer " + l.name + " declared twice");
        l.index = int(u.layers.size());
        sc.layers += 1;
        const int lim = sc.scaled ? 30 : 62;
        if (sc.slots() > lim)
            err("screen: sprites + 4 per layer must not exceed " + std::to_string(lim) + " (both object lists share 2 KB)");
        // grow NAME_spr (or create it when the screen has no sprites)
        const std::string spn = sc.name + "_spr";
        bool found = false;
        for (Data& d : u.data)
            if (d.name == spn) d.count = int(sc.slot() / 4) * sc.slots(), found = true;
        if (!found) {
            Data sp;
            sp.name = spn;
            sp.elem.k = Type::U32;
            sp.space = Space::Dram;
            sp.count = int(sc.slot() / 4) * sc.slots();
            sp.line = sc.line;
            u.data.push_back(std::move(sp));
        }
        if (l.tiles) {
            Data b;
            b.name = l.name + "_buf";
            b.elem.k = Type::U32;
            b.space = Space::Dram;
            b.count = l.bw * l.bh * l.bits / 32;
            b.line = l.line;
            u.data.push_back(std::move(b));
            Data s;
            s.name = l.name + "_st";
            s.elem.k = Type::U32;
            s.space = Space::Dram;
            s.count = 4;
            s.line = l.line;
            u.data.push_back(std::move(s));
        }
        u.layers.push_back(l);
    }

    void screen(Unit& u) {
        Screen sc;
        sc.line = peek().line;
        expect("screen");
        if (!u.screens.empty()) err("only one screen per program");
        sc.name = ident();
        expect(":");
        if (peek().k != Tok::Num) err("width expected");
        sc.w = int(next().v);
        expect("x");
        if (peek().k != Tok::Num) err("height expected");
        sc.h = int(next().v);
        if (accept("rgb16")) sc.rgb = true;
        else if (accept("cry16")) sc.rgb = false;
        else err("color mode expected: rgb16 or cry16");
        sc.dbl = accept("double");
        if (accept("sprites")) {
            // Both lists must lie in one 2 KB block (the VBL switches only one word of the head): 2 x 16 x (N + 2) <= 2048
            if (peek().k != Tok::Num) err("sprites: count expected");
            sc.sprites = int(next().v);
            for (;;) {
                if (accept("scaled")) sc.scaled = true;
                else if (accept("sorted")) sc.sorted = true;
                else break;
            }
            if (sc.sprites < 1 || sc.sprites > (sc.scaled ? 30 : 62)) err(sc.scaled ? "sprites: 1 to 30 with scaled" : "sprites: 1 to 62");
        }
        expect(";");
        // Width: whole phrases (4 pixels), at most 384 (line buffer 360
        // longwords = 720 pixels; at 4 cycles per pixel about 400 fit into a line of 1690 cycles).
        if (sc.w < 8 || sc.w > 384 || sc.w % 4) err("screen: width 8 to 384, multiple of 4");
        // Height: NTSC has 524 half lines per field, with blanking 240 lines remain.
        if (sc.h < 1 || sc.h > 240) err("screen: height 1 to 240 lines");
        Data fb;
        fb.name = sc.name;
        fb.elem.k = Type::U32;
        fb.space = Space::Dram;
        fb.count = int(sc.buf_longs() * (sc.dbl ? 2u : 1u));
        fb.line = sc.line;
        Data ctl;
        ctl.name = sc.name + "_ctl";
        ctl.elem.k = Type::U32;
        ctl.space = Space::Dram;
        // [4], [5]: joypad 1 and 2; measurement version: [6] sum of the cycles, [7] number of iterations
        ctl.count = hot_.count("frame:meter") ? 8 : 6;
        ctl.line = sc.line;
        if (sc.sprites) {
            Data sp;   // per sprite two phrases of template (without LINK and VDB, which the VBL sets)
            sp.name = sc.name + "_spr";
            sp.elem.k = Type::U32;
            sp.space = Space::Dram;
            sp.count = int(sc.slot() / 4) * sc.sprites;   // scaled: 8 longwords per sprite
            sp.line = sc.line;
            u.data.insert(u.data.begin(), std::move(sp));
        }
        u.data.insert(u.data.begin(), std::move(ctl));
        u.data.insert(u.data.begin(), std::move(fb));
        screen_name_ = sc.name;
        screen_dbl_ = sc.dbl;
        u.screens.push_back(sc);
    }

    Data data() {
        Data d;
        d.line = peek().line;
        expect("data");
        d.name = ident();
        expect(":");
        d.ext = accept("extern");
        d.space = space();
        if (d.space == Space::Io) err("data: io is not memory (local or dram)");
        if (peek().k == Tok::Id && recs_.count(peek().s)) {   // structure or array of structures
            d.rec = next().s;
            d.elem.k = Type::U32;
            int n = 1;
            if (accept("[")) {
                n = int(cexpr());
                expect("]");
                if (n < 1) err("count must be at least 1");
            }
            d.count = n * recs_.at(d.rec).size();
        } else if (is("u16") || is("i16") || is("u8") || is("i8")) {
            // array of narrow values in DRAM, read with loadw/loadb, written with storew/storeb
            const std::string t = next().s;
            d.elem.k = t[0] == 'i' ? Type::I32 : Type::U32;
            d.ew = t[1] == '8' ? 1 : 2;
            if (d.space != Space::Dram)
                err("data " + d.name + ": " + t + " arrays only in dram (word and byte stores into local RAM overwrite the "
                    "whole longword); in local RAM use a struct with packed fields");
            int n = 1;
            if (accept("[")) {
                n = int(cexpr());
                expect("]");
            } else {
                d.scalar = true;   // a narrow value, read and written as x[0]
            }
            if (n < 1) err("count must be at least 1");
            d.count = (n * d.ew + 3) / 4;
            d.n_el = n;
            if (d.ext && is("=")) err("extern data has no initial values (they live in the program that defines it)");
            if (accept("=")) {
                expect("{");
                std::vector<int64_t> v;
                if (!is("}")) {
                    do {
                        v.push_back(cexpr());
                    } while (accept(","));
                }
                expect("}");
                if (int(v.size()) > n) err("more initial values than elements");
                const int bits = d.ew * 8;
                const int64_t lim = int64_t(1) << bits;
                d.init.assign(size_t(d.count), 0);
                for (size_t k = 0; k < v.size(); ++k) {
                    if (v[k] >= lim || v[k] < (t[0] == 'i' ? -(lim / 2) : 0))
                        err("initial value " + std::to_string(v[k]) + " does not fit " + t);
                    const int sh = int(4 / d.ew - 1 - k % size_t(4 / d.ew)) * bits;   // first element in the high bits
                    d.init[k * size_t(d.ew) / 4] = int64_t(uint32_t(d.init[k * size_t(d.ew) / 4]) | (uint32_t(v[k] & (lim - 1)) << sh));
                }
            }
            expect(";");
            narrow_data_.insert(d.name);
            return d;
        } else {
            d.elem.k = elem_type();
            if (accept("[")) {
                d.count = int(cexpr());
                expect("]");
            } else {
                d.count = 1;   // single value
                d.scalar = true;
            }
        }
        if (d.ext && is("=")) err("extern data has no initial values (they live in the program that defines it)");
        if (d.scalar && accept("=")) {
            d.init.push_back(cexpr());
        } else if (accept("=")) {
            expect("{");
            if (!is("}")) {
                do {
                    d.init.push_back(cexpr());
                } while (accept(","));
            }
            expect("}");
            if (!d.rec.empty() && recs_.at(d.rec).packed() && recs_.at(d.rec).nested)
                err("initial values for a packed struct with struct or array fields: not supported, set them in code");
            if (!d.rec.empty() && recs_.at(d.rec).packed()) {
                // packed structure: one value per field, assembled into longwords here
                const Rec& r = recs_.at(d.rec);
                const size_t nf = r.fields.size();
                if (d.init.size() > size_t(d.count / r.size()) * nf) err("more initial values than fields");
                std::vector<int64_t> w((d.init.size() + nf - 1) / nf * size_t(r.size()), 0);
                for (size_t i = 0; i < d.init.size(); ++i) {
                    const Field& fl = r.fields[i % nf];
                    const size_t at = i / nf * size_t(r.size()) + size_t(fl.word);
                    if (fl.bits == 32) {
                        w[at] = d.init[i];
                        continue;
                    }
                    const int64_t lim = int64_t(1) << fl.bits;
                    if (d.init[i] >= lim || d.init[i] < (fl.second == Type::I32 ? -(lim / 2) : 0))
                        err("initial value " + std::to_string(d.init[i]) + " does not fit field " + fl.first + " (" +
                            std::to_string(fl.bits) + " bits)");
                    w[at] = int64_t(uint32_t(w[at]) | (uint32_t(d.init[i] & (lim - 1)) << fl.shift));
                }
                d.init = w;
            }
            if (int(d.init.size()) > d.count) err("more initial values than elements");
        }
        expect(";");
        if (hot_.count(d.name)) split_data(d);
        return d;
    }

    // Hot fields: d (dram, structure R, n elements) becomes the table of the other fields; the hot fields go
    // to local RAM as d.name__hot. Initial values distributed by column.
    void split_data(Data& d) {
        if (d.rec.empty() || d.space != Space::Dram) throw CompileError(d.line, "--hot " + d.name + ": not a DRAM table of structs");
        if (recs_.at(d.rec).nested) throw CompileError(d.line, "--hot " + d.name + ": struct with struct or array fields");
        const Rec full = recs_.at(d.rec);
        Rec hot, cold;
        hot.name = d.name + ".hot";
        cold.name = d.name + ".cold";
        hot.line = cold.line = d.line;
        std::vector<int> where(full.fields.size(), 0);   // per field: > 0 hot, place + 1 in hot.fields; < 0 cold
        for (const std::string& f : hot_.at(d.name)) {
            bool ok = false;
            for (const auto& fl : full.fields) ok = ok || fl.first == f;
            if (!ok) throw CompileError(d.line, "--hot " + d.name + ": struct " + full.name + " has no field " + f);
        }
        for (size_t k = 0; k < full.fields.size(); ++k) {
            bool h = false;
            for (const std::string& f : hot_.at(d.name)) h = h || f == full.fields[k].first;
            Rec& r = h ? hot : cold;
            r.fields.push_back(full.fields[k]);
            where[k] = h ? int(r.fields.size()) : -int(r.fields.size());
        }
        // repack the fields in each half: order stays, packed fields move together
        for (Rec* r : {&hot, &cold}) {
            int used = 0;
            r->words = 0;
            for (Field& fl : r->fields) {
                if (fl.bits == 32 || used + fl.bits > 32) {
                    if (used) ++r->words;
                    used = 0;
                }
                fl.word = r->words;
                fl.shift = 0;
                if (fl.bits == 32) {
                    ++r->words;
                } else {
                    fl.shift = 32 - used - fl.bits;
                    used += fl.bits;
                }
            }
            if (used) ++r->words;
        }
        if (hot.fields.empty() || cold.fields.empty())
            throw CompileError(d.line, "--hot " + d.name + ": needs at least one hot and one remaining field (all fields: --local)");
        const int n = d.count / full.size();
        Data h;
        h.name = d.name + "__hot";
        h.elem = d.elem;
        h.space = Space::Local;
        h.rec = hot.name;
        h.count = n * hot.size();
        h.line = d.line;
        std::vector<int64_t> ci;
        if (!d.init.empty()) {
            h.init.assign(size_t(h.count), 0);
            ci.assign(size_t(n * cold.size()), 0);
            for (int e = 0; e < n; ++e)
                for (size_t k = 0; k < full.fields.size(); ++k) {
                    const Field& src = full.fields[k];
                    const uint32_t m = src.bits == 32 ? 0xFFFFFFFFu : (uint32_t(1) << src.bits) - 1;
                    const uint32_t raw = (uint32_t(d.init[size_t(e * full.size() + src.word)]) >> src.shift) & m;
                    const bool hf = where[k] > 0;
                    const Field& dst = (hf ? hot : cold).fields[size_t(std::abs(where[k]) - 1)];
                    int64_t& cell = hf ? h.init[size_t(e * hot.size() + dst.word)] : ci[size_t(e * cold.size() + dst.word)];
                    if (src.bits == 32) cell = d.init[size_t(e * full.size() + src.word)];   // longword: value as written
                    else cell = int64_t(uint32_t(cell) | (raw << dst.shift));
                }
        }
        d.init = ci;
        d.count = n * cold.size();
        d.rec = cold.name;
        recs_[hot.name] = hot;
        recs_[cold.name] = cold;
        split_[d.name] = {hot.name, cold.name, full.name};
        extra_data_.push_back(std::move(h));
    }

    Test test() {
        Test t;
        t.line = peek().line;
        expect("test");
        t.func = ident();
        expect("(");
        if (!is(")")) {
            do t.args.push_back(expr());
            while (accept(","));
        }
        expect(")");
        if (accept("==")) {
            const bool neg = accept("-");
            if (peek().k != Tok::Num) err("number expected");
            t.expect = next().v;
            if (neg) t.expect = -t.expect;
            t.has_expect = true;
        }
        if (is("passes")) {   // fewer iterations for long calls (own empty loop with the same count)
            next();
            if (peek().k != Tok::Num) err("number expected after passes");
            t.passes = int(next().v);
            if (t.passes < 1 || t.passes > 256) err("passes: 1 to 256");
        }
        expect(";");
        return t;
    }

    // structurally equal expressions (for "the same longword")
    static bool same(const Expr& x, const Expr& y, bool word = false) {  // word: the field type at the root does not count
        if (x.k != y.k || x.num != y.num || x.name != y.name || x.op != y.op || (!word && x.as != y.as) || x.rec != y.rec ||
            bool(x.a) != bool(y.a) || bool(x.b) != bool(y.b) || x.args.size() != y.args.size())
            return false;
        if (x.a && !same(*x.a, *y.a)) return false;
        if (x.b && !same(*x.b, *y.b)) return false;
        for (size_t i = 0; i < x.args.size(); ++i)
            if (!same(*x.args[i], *y.args[i])) return false;
        return true;
    }
    static bool reads_mem(const Expr& x) {
        if (x.k == Expr::Index || x.k == Expr::Deref || x.k == Expr::Call) return true;
        if (x.a && reads_mem(*x.a)) return true;
        if (x.b && reads_mem(*x.b)) return true;
        for (const auto& g : x.args)
            if (reads_mem(*g)) return true;
        return false;
    }
    // The value may read only registers and fields of the same longword that are not yet written in the group
    static bool merge_safe(const Expr& v, const Expr& w, uint32_t written) {
        if (v.bf_bits && v.bf_word && same(*v.bf_word, w, true))
            return ((uint32_t((uint64_t(1) << v.bf_bits) - 1) << v.bf_shift) & written) == 0;
        if (v.k == Expr::Index || v.k == Expr::Deref || v.k == Expr::Call) return false;
        if (v.a && !merge_safe(*v.a, w, written)) return false;
        if (v.b && !merge_safe(*v.b, w, written)) return false;
        return true;
    }
    // Two assignments to packed fields of the same longword in a row become one read and one write
    static bool merge_bf(Stmt& p, Stmt& s) {
        if (!p.bf_mask || !s.bf_mask || !same(*p.lhs, *s.lhs, true)) return false;
        const Expr& w = *p.lhs;
        if ((w.a && reads_mem(*w.a)) || (w.b && reads_mem(*w.b))) return false;
        if (!merge_safe(*s.e->b, w, p.bf_mask)) return false;
        p.e->a->b->num &= int64_t(0xFFFFFFFFu & ~s.bf_mask);
        if (p.bf_mask & s.bf_mask) {  // the same field twice: the later value wins
            auto keep = std::make_unique<Expr>();
            keep->k = Expr::Num;
            keep->num = int64_t(0xFFFFFFFFu & ~s.bf_mask);
            keep->line = s.line;
            auto cut = std::make_unique<Expr>();
            cut->k = Expr::Binary;
            cut->op = "&";
            cut->line = s.line;
            cut->a = std::move(p.e->b);
            cut->b = std::move(keep);
            p.e->b = std::move(cut);
        }
        auto o = std::make_unique<Expr>();
        o->k = Expr::Binary;
        o->op = "|";
        o->line = s.line;
        o->a = std::move(p.e->b);
        o->b = std::move(s.e->b);
        p.e->b = std::move(o);
        p.bf_mask |= s.bf_mask;
        return true;
    }

    std::vector<StmtP> block() {
        expect("{");
        std::vector<StmtP> out;
        while (!is("}")) {
            if (peek().k == Tok::End) err("missing '}'");
            std::vector<StmtP> got;
            got.push_back(stmt());
            for (auto& x : pend_) got.push_back(std::move(x));   // whole structures become several statements
            pend_.clear();
            for (auto& x : got) {
                no_whole(*x);
                if (!out.empty() && merge_bf(*out.back(), *x)) continue;
                out.push_back(std::move(x));
            }
        }
        expect("}");
        return out;
    }

    // `frame [N] { BODY }` is the game loop: one iteration per N fields. Rewritten to
    //   while 1 == 1 { var __frame: u32 = S_ctl[1]; BODY  while S_ctl[1] - __frame < N { } }
    // (the VBL counts S_ctl[1]). The two helper statements carry line numbers of their own behind the source text: the
    // simulator recognizes the start and end of a frame by them (frame budget).
    void frame_macro() {
        const int ln = peek().line;
        next();
        int n = 1;
        if (peek().k == Tok::Num) n = int(next().v);
        if (n < 1 || n > 8) err("frame: 1 to 8 fields per pass");
        if (!is("{")) err("frame: { expected");
        if (frame_fields_) err("only one frame { } per program");
        if (screen_name_.empty()) err("frame needs a screen (declared before it): the vertical blank counts the fields");
        size_t j = p_;
        for (int depth = 0; j < t_.size(); ++j) {
            if (t_[j].k == Tok::Punct && t_[j].s == "{") ++depth;
            if (t_[j].k == Tok::Punct && t_[j].s == "}" && --depth == 0) break;
        }
        if (j >= t_.size()) err("frame: } missing");
        const std::string C = screen_name_ + "_ctl[1]";
        std::vector<Tok> head = lex("while 1 == 1 {"), var = lex("var __frame: u32 = " + C + ";"),
                         tail = lex("while " + C + " - __frame < " + std::to_string(n) + " { }" +
                                    // two buffers: additionally wait until the VBL shows the wanted buffer ([2] == [0])
                                    (screen_dbl_ ? " while " + screen_name_ + "_ctl[2] != (" + screen_name_ + "_ctl[0] & 1) { }" : ""));
        if (hot_.count("frame:meter")) {
            // Measurement version: HC << 16 | VC ($F00004 as a longword) at the start and before the wait; cycles = half lines
            // x 845 + HC (NTSC clock), across the end of the field + 442780. Computing and storing lie
            // behind the second stamp, so outside the measured stretch.
            const std::string K = screen_name_ + "_ctl";
            var = lex("var __frame: u32 = " + C + "; let __hv: *io u32 = $F00004; let __t0: u32 = *__hv;");
            tail = lex("let __t1: u32 = *__hv; var __d: i32 = mul16(__t1 & $7FF, 845) + ((__t1 >> 16) & $3FF)"
                       " - mul16(__t0 & $7FF, 845) - ((__t0 >> 16) & $3FF); if __d < 0 { __d += 442780; } " +
                       K + "[6] += __d; " + K + "[7] += 1; while " + C + " - __frame < " + std::to_string(n) + " { }" +
                       (screen_dbl_ ? " while " + K + "[2] != (" + K + "[0] & 1) { }" : ""));
            frame_meter_ = true;
        }
        head.pop_back(), var.pop_back(), tail.pop_back();  // end markers
        for (Tok& t : head) t.line = ln;
        for (Tok& t : var) t.line = nlines_ + 1;
        for (Tok& t : tail) t.line = nlines_ + 2;
        head.insert(head.end(), var.begin(), var.end());
        t_.insert(t_.begin() + std::ptrdiff_t(j), tail.begin(), tail.end());
        t_.erase(t_.begin() + std::ptrdiff_t(p_));
        t_.insert(t_.begin() + std::ptrdiff_t(p_), head.begin(), head.end());
        frame_fields_ = n;
        frame_new_ = true;
    }

    StmtP stmt() {
        if (is("frame") && (peek(1).k == Tok::Num || (peek(1).k == Tok::Punct && peek(1).s == "{"))) frame_macro();
        auto s = std::make_unique<Stmt>();
        s->line = peek().line;
        if (accept("var") || accept("let")) {
            s->k = Stmt::Var;
            const int l = s->line;
            if (accept("(")) {   // let (a, b) = f(x);
                std::vector<std::string> ns;
                do ns.push_back(ident());
                while (accept(","));
                expect(")");
                expect("=");
                ExprP c = expr();
                expect(";");
                if (c->k != Expr::Call) throw CompileError(l, "let (a, b) = needs a call of a function with several results");
                std::vector<StmtP> v;
                for (size_t k = 0; k < ns.size(); ++k) {
                    var_rec_.erase(ns[k]);
                    locals_.insert(ns[k]);
                    v.push_back(mk_var(ns[k], Type{}, false, k ? more_call(int(k), l) : std::move(c), l));
                }
                return emit_list(std::move(v));
            }
            s->name = ident();
            var_rec_.erase(s->name);
            locals_.insert(s->name);
            std::string srec;
            if (accept(":")) {
                if (peek().k == Tok::Id && recs_.count(peek().s)) {
                    srec = next().s;
                } else {
                    s->ty = type();
                    s->has_type = true;
                    if (!s->ty.rec.empty()) var_rec_[s->name] = s->ty.rec;
                }
            }
            if (!srec.empty() && accept(";")) {   // var v: V;  all fields 0
                decl_lstruct(s->name, srec);
                std::vector<Flat> fs;
                flat(srec, s->name, fs);
                std::vector<StmtP> v;
                for (const Flat& x : fs) v.push_back(mk_var(x.path, Type{x.k}, true, cnum(0, l), l));
                return emit_list(std::move(v));
            }
            expect("=");
            const size_t p0 = p_;
            whole_ = true;
            s->e = expr();
            whole_ = false;
            const size_t p1 = p_;
            const std::string wr = whole_rec(*s->e);
            if (srec.empty() && !s->has_type && !wr.empty()) srec = wr;   // let v = t[i] / let v = w / let v = f(x)
            if (!srec.empty()) {
                if (s->e->k != Expr::Call && wr != srec) throw CompileError(l, "struct " + srec + " expected on the right");
                if (s->e->k == Expr::Call && !wr.empty() && wr != srec)
                    throw CompileError(l, s->e->name + " returns struct " + wr + ", not " + srec);
                expect(";");
                const std::string name = s->name;
                std::vector<ExprP> vals = whole_fields(std::move(s->e), p0, p1, srec, l);
                decl_lstruct(name, srec);
                std::vector<Flat> fs;
                flat(srec, name, fs);
                std::vector<StmtP> v;
                for (size_t k = 0; k < fs.size(); ++k)
                    v.push_back(mk_var(fs[k].path, Type{fs[k].k}, true, wrap(std::move(vals[k]), fs[k].path, l), l));
                return emit_list(std::move(v));
            }
            // let p = &t[i] carries the structure of the element (p.field, p[k].field)
            if (!s->has_type && !s->e->ptr_rec.empty()) var_rec_[s->name] = s->e->ptr_rec;
            expect(";");
        } else if (accept("if")) {
            s->k = Stmt::If;
            s->e = expr();
            s->body = block();
            if (accept("else")) {
                if (is("if")) s->els.push_back(stmt());
                else s->els = block();
            }
        } else if (accept("while")) {
            s->k = Stmt::While;
            ++loop_depth_;
            s->e = expr();
            s->body = block();
            --loop_depth_;
        } else if (accept("for")) {
            s->k = Stmt::For;
            s->name = ident();
            locals_.insert(s->name);
            expect("in");
            s->from = expr();
            expect("..");
            s->to = expr();
            ++loop_depth_;
            s->body = block();
            --loop_depth_;
        } else if (accept("return")) {
            s->k = Stmt::Return;
            const int l = s->line;
            if (!is(";")) {
                bool tuple = false;
                if (is("(")) {   // return (a, b);
                    const size_t save = p_;
                    next();
                    ExprP first = expr();
                    if (accept(",")) {
                        tuple = true;
                        auto t = std::make_unique<Expr>();
                        t->k = Expr::Call;
                        t->name = "__tuple";
                        t->line = l;
                        t->args.push_back(std::move(first));
                        do t->args.push_back(expr());
                        while (accept(","));
                        expect(")");
                        s->e = std::move(t);
                    } else {
                        p_ = save;
                    }
                }
                if (!tuple) {
                    const size_t p0 = p_;
                    whole_ = true;
                    s->e = expr();
                    whole_ = false;
                    const std::string wr = whole_rec(*s->e);
                    if (!wr.empty() && !cur_ret_rec_.empty()) {   // return v; / return t[i]; / return g(x);
                        if (wr != cur_ret_rec_) throw CompileError(l, "struct " + cur_ret_rec_ + " expected after return");
                        auto t = std::make_unique<Expr>();
                        t->k = Expr::Call;
                        t->name = "__tuple";
                        t->line = l;
                        t->args = whole_fields(std::move(s->e), p0, p_, wr, l);
                        s->e = std::move(t);
                    }
                }
            }
            expect(";");
        } else if (accept("break")) {
            s->k = Stmt::Break;
            expect(";");
        } else if (accept("continue")) {
            s->k = Stmt::Continue;
            expect(";");
        } else {
            const size_t lp0 = p_;
            whole_ = true;
            ExprP e = expr();
            whole_ = false;
            const size_t lp1 = p_;
            const std::string lr = whole_rec(*e);
            if (!lr.empty() && e->k != Expr::Call && is("=")) {   // assign a whole structure
                const int l = s->line;
                next();
                const size_t p0 = p_;
                whole_ = true;
                ExprP r = expr();
                whole_ = false;
                const size_t p1 = p_;
                expect(";");
                const std::string rr = whole_rec(*r);
                if (rr != lr && !(r->k == Expr::Call && rr.empty())) throw CompileError(l, "struct " + lr + " expected on the right");
                if (e->lrec.empty() && r->lrec.empty() && r->k != Expr::Call)
                    throw CompileError(l, "copying a whole struct between tables: copy the fields (or through a local struct)");
                std::vector<ExprP> vals = whole_fields(std::move(r), p0, p1, lr, l);
                std::vector<Flat> fs;
                flat(lr, "", fs);
                std::vector<StmtP> v;
                for (size_t k = 0; k < fs.size(); ++k) {
                    auto a = std::make_unique<Stmt>();
                    a->k = Stmt::Assign;
                    a->line = l;
                    a->op = "=";
                    if (!e->lrec.empty()) {
                        a->lhs = var_x(e->name + fs[k].path, l);
                        a->e = wrap(std::move(vals[k]), e->name + fs[k].path, l);
                    } else {
                        a->lhs = sub_parse(lp0, lp1, fs[k].path, l);
                        a->e = std::move(vals[k]);
                        finish_assign(*a);
                    }
                    v.push_back(std::move(a));
                }
                return emit_list(std::move(v));
            }
            static const char* ops[] = {"=", "+=", "-=", "&=", "|=", "^=", "<<=", ">>=", "*=", "/=", "%="};
            for (const char* o : ops) {
                if (is(o)) {
                    ++p_;
                    s->k = Stmt::Assign;
                    s->op = o;
                    s->lhs = std::move(e);
                    s->e = expr();
                    expect(";");
                    // narrow field of a local structure: bring the value to the field width
                    if (s->lhs->k == Expr::Var && lbits_.count(s->lhs->name)) {
                        if (s->op != "=") s->e = bin(s->op.substr(0, s->op.size() - 1).c_str(), clone(*s->lhs), std::move(s->e), s->line);
                        s->op = "=";
                        s->e = wrap(std::move(s->e), s->lhs->name, s->line);
                    }
                    finish_assign(*s);
                    return s;
                }
            }
            s->k = Stmt::ExprS;
            s->e = std::move(e);
            expect(";");
        }
        return s;
    }

    void finish_assign(Stmt& st) {
        Stmt* s = &st;
        {
            {
                    if (s->lhs->bf_bits) {
                        // Writing a packed field: longword = (longword & ~mask) | ((value & m) << position)
                        const int bits = s->lhs->bf_bits, sh = s->lhs->bf_shift, l = s->line;
                        const int64_t m = (int64_t(1) << bits) - 1;
                        auto numx = [&](int64_t v) {
                            auto n = std::make_unique<Expr>();
                            n->k = Expr::Num;
                            n->num = v;
                            n->line = l;
                            return n;
                        };
                        ExprP w = clone(*s->lhs->bf_word);
                        w->as = Type::U32;
                        ExprP w2 = clone(*w);
                        ExprP v = std::move(s->e);
                        if (s->op != "=") v = bin(s->op.substr(0, s->op.size() - 1).c_str(), std::move(s->lhs), std::move(v), l);
                        v = bin("&", std::move(v), numx(m), l);
                        if (sh) v = bin("<<", std::move(v), numx(sh), l);
                        s->e = bin("|", bin("&", std::move(w2), numx(int64_t(0xFFFFFFFFu & ~uint32_t(m << sh))), l), std::move(v), l);
                        s->lhs = std::move(w);
                        s->op = "=";
                        s->bf_mask = uint32_t(m << sh);
                    }
            }
        }
    }

    // ------------------------------------------------------------------ local structures, several results
    // A local structure variable v: V lives as separate variables per field ("v.x", "v.pos.y", "v.h[2]"), so in
    // registers; narrow fields (u8, bit fields) are brought to their width on writing. Whole copies (let v =
    // t[i], t[i] = v, v = w, return v, f(v)) are split into field statements here. A structure as a result means
    // several results: the first as before, the others are read by __more(k) right after the call.
    struct Flat {
        std::string path;
        Type::K k;
        int bits;
    };
    void flat(const std::string& rec, const std::string& pre, std::vector<Flat>& out) {
        for (const Field& f : recs_.at(rec).fields) {
            const std::string p = pre + "." + f.first;
            for (int k = 0; k < std::max(f.count, 1); ++k) {
                const std::string q = f.count ? p + "[" + std::to_string(k) + "]" : p;
                if (!f.sub.empty()) flat(f.sub, q, out);
                else out.push_back({q, f.second, f.bits});
            }
        }
    }
    void decl_lstruct(const std::string& name, const std::string& rec) {
        lstruct_[name] = rec;
        locals_.insert(name);
        var_rec_.erase(name);
        std::vector<Flat> fs;
        flat(rec, name, fs);
        for (const Flat& x : fs) {
            locals_.insert(x.path);
            if (x.bits < 32) lbits_[x.path] = {x.bits, x.k == Type::I32};
            else lbits_.erase(x.path);
        }
    }
    std::string whole_rec(const Expr& e) const {
        if (!e.lrec.empty()) return e.lrec;
        if (e.k == Expr::Index && !e.rec.empty() && !e.arr_n) return e.rec;
        if (e.k == Expr::Call) {
            auto it = fn_ret_rec_.find(e.name);
            if (it != fn_ret_rec_.end()) return it->second;
        }
        return "";
    }
    ExprP var_x(const std::string& n, int l) {
        auto v = std::make_unique<Expr>();
        v->k = Expr::Var;
        v->name = n;
        v->line = l;
        return v;
    }
    ExprP more_call(int k, int l) {
        auto c = std::make_unique<Expr>();
        c->k = Expr::Call;
        c->name = "__more";
        c->line = l;
        c->args.push_back(cnum(k, l));
        return c;
    }
    ExprP wrap(ExprP v, const std::string& n, int l) {
        auto it = lbits_.find(n);
        if (it == lbits_.end()) return v;
        const int b = it->second.first;
        if (!it->second.second) return bin("&", std::move(v), cnum((int64_t(1) << b) - 1, l), l);
        // signed: ((v & m) ^ s) - s with s = 2^(b-1), regardless of whether v is unsigned
        const int64_t sb = int64_t(1) << (b - 1);
        return bin("-", bin("^", bin("&", std::move(v), cnum((int64_t(1) << b) - 1, l), l), cnum(sb, l), l), cnum(sb, l), l);
    }
    StmtP mk_var(const std::string& n, Type ty, bool typed, ExprP e, int l) {
        auto s = std::make_unique<Stmt>();
        s->k = Stmt::Var;
        s->line = l;
        s->name = n;
        s->ty = ty;
        s->has_type = typed;
        s->e = std::move(e);
        return s;
    }
    StmtP emit_list(std::vector<StmtP> v) {
        StmtP first = std::move(v[0]);
        for (size_t k = 1; k < v.size(); ++k) pend_.push_back(std::move(v[k]));
        return first;
    }
    // read an expression from the tokens [p0, p1) anew with an appended path (".pos.x", ".h[2]")
    ExprP sub_parse(size_t p0, size_t p1, const std::string& path, int l) {
        std::vector<Tok> ts(t_.begin() + std::ptrdiff_t(p0), t_.begin() + std::ptrdiff_t(p1));
        for (size_t i = 0; i < path.size();) {
            Tok t;
            t.line = l;
            if (path[i] == '.' || path[i] == '[' || path[i] == ']') {
                t.k = Tok::Punct;
                t.s = std::string(1, path[i++]);
            } else if (std::isdigit(uint8_t(path[i]))) {
                t.k = Tok::Num;
                size_t j = i;
                while (j < path.size() && std::isdigit(uint8_t(path[j]))) ++j;
                t.s = path.substr(i, j - i);
                t.v = std::stoll(t.s);
                i = j;
            } else {
                t.k = Tok::Id;
                size_t j = i;
                while (j < path.size() && path[j] != '.' && path[j] != '[') ++j;
                t.s = path.substr(i, j - i);
                i = j;
            }
            ts.push_back(t);
        }
        Tok end;
        end.line = l;
        ts.push_back(end);
        std::swap(ts, t_);
        const size_t sp = p_;
        p_ = 0;
        ExprP e = expr();
        const bool all = peek().k == Tok::End;
        std::swap(ts, t_);
        p_ = sp;
        if (!all) throw CompileError(l, "cannot split this struct copy into fields");
        return e;
    }
    std::vector<ExprP> whole_fields(ExprP e, size_t p0, size_t p1, const std::string& rec, int l) {
        std::vector<Flat> fs;
        flat(rec, "", fs);
        std::vector<ExprP> out;
        if (e->k == Expr::Call) {
            out.push_back(std::move(e));
            for (size_t k = 1; k < fs.size(); ++k) out.push_back(more_call(int(k), l));
            return out;
        }
        for (const Flat& x : fs) out.push_back(e->lrec.empty() ? sub_parse(p0, p1, x.path, l) : var_x(e->name + x.path, l));
        return out;
    }
    // local structure variable: read the path down to the single field (array fields with a fixed count)
    ExprP lstruct_access(ExprP e) {
        std::string rec = lstruct_.at(e->name), path = e->name;
        const Field* arr = nullptr;
        for (;;) {
            if (arr) {
                if (!accept("[")) throw CompileError(e->line, path + ": an array field needs an index");
                int64_t i = 0;
                try {
                    i = cexpr();
                } catch (const CompileError&) {
                    throw CompileError(e->line, path + "[k]: arrays in a local struct need a constant index (they live in registers)");
                }
                expect("]");
                if (i < 0 || i >= arr->count) throw CompileError(e->line, path + "[" + std::to_string(i) + "]: outside the array");
                path += "[" + std::to_string(i) + "]";
                rec = arr->sub;
                arr = nullptr;
                if (rec.empty()) break;
                continue;
            }
            if (rec.empty() || !is(".")) break;
            next();
            const std::string f = ident();
            const Field* fl = nullptr;
            for (const Field& x : recs_.at(rec).fields)
                if (x.first == f) fl = &x;
            if (!fl) throw CompileError(e->line, "struct " + rec + " has no field " + f);
            path += "." + f;
            if (fl->count) {
                arr = fl;
                continue;
            }
            rec = fl->sub;
        }
        e->k = Expr::Var;
        e->name = path;
        if (!rec.empty()) e->lrec = rec;
        return e;
    }
    // whole structure at a place that needs a value
    static void no_whole(const Expr* e) {
        if (!e) return;
        if (!e->lrec.empty()) throw CompileError(e->line, e->name + ": a local struct needs a field here (" + e->name + ".field)");
        if (e->k == Expr::Index && (!e->rec.empty() || e->arr_n))
            throw CompileError(e->line, "a struct element needs a field: NAME[i].field");
        no_whole(e->a.get());
        no_whole(e->b.get());
        for (const auto& x : e->args) no_whole(x.get());
    }
    static void no_whole(const Stmt& s) {
        for (const Expr* x : {s.e.get(), s.lhs.get(), s.from.get(), s.to.get()}) no_whole(x);
        for (const auto& b : s.body) no_whole(*b);
        for (const auto& b : s.els) no_whole(*b);
    }

    static ExprP clone(const Expr& x) {
        auto e = std::make_unique<Expr>();
        e->k = x.k;
        e->line = x.line;
        e->num = x.num;
        e->name = x.name;
        e->op = x.op;
        e->as = x.as;
        e->rec = x.rec;
        if (x.a) e->a = clone(*x.a);
        if (x.b) e->b = clone(*x.b);
        for (const auto& g : x.args) e->args.push_back(clone(*g));
        return e;
    }
    ExprP bin(const char* op, ExprP a, ExprP b, int line) {
        auto e = std::make_unique<Expr>();
        e->k = Expr::Binary;
        e->op = op;
        e->a = std::move(a);
        e->b = std::move(b);
        e->line = line;
        return e;
    }

    // precedence as in C (without comma and conditional expression).
    ExprP expr() { return lor(); }
    ExprP lor() {
        ExprP a = land();
        while (is("||")) {
            const int l = next().line;
            a = bin("||", std::move(a), land(), l);
        }
        return a;
    }
    ExprP land() {
        ExprP a = cmp();
        while (is("&&")) {
            const int l = next().line;
            a = bin("&&", std::move(a), cmp(), l);
        }
        return a;
    }
    ExprP cmp() {
        ExprP a = bor();
        static const char* ops[] = {"==", "!=", "<=", ">=", "<", ">"};
        for (;;) {
            bool hit = false;
            for (const char* o : ops) {
                if (is(o)) {
                    const int l = next().line;
                    a = bin(o, std::move(a), bor(), l);
                    hit = true;
                    break;
                }
            }
            if (!hit) return a;
        }
    }
    ExprP bor() {
        ExprP a = bxor();
        while (is("|")) {
            const int l = next().line;
            a = bin("|", std::move(a), bxor(), l);
        }
        return a;
    }
    ExprP bxor() {
        ExprP a = band();
        while (is("^")) {
            const int l = next().line;
            a = bin("^", std::move(a), band(), l);
        }
        return a;
    }
    ExprP band() {
        ExprP a = shift();
        while (is("&")) {
            const int l = next().line;
            a = bin("&", std::move(a), shift(), l);
        }
        return a;
    }
    ExprP shift() {
        ExprP a = add();
        while (is("<<") || is(">>")) {
            Tok t = next();
            a = bin(t.s == "<<" ? "<<" : ">>", std::move(a), add(), t.line);
        }
        return a;
    }
    ExprP add() {
        ExprP a = mul();
        while (is("+") || is("-")) {
            Tok t = next();
            a = bin(t.s == "+" ? "+" : "-", std::move(a), mul(), t.line);
        }
        return a;
    }
    ExprP mul() {
        ExprP a = unary();
        while (is("*") || is("/") || is("%")) {
            Tok t = next();
            a = bin(t.s == "*" ? "*" : t.s == "/" ? "/" : "%", std::move(a), unary(), t.line);
        }
        return a;
    }
    ExprP unary() {
        if (is("-") || is("~") || is("!") || is("*") || is("&")) {
            Tok t = next();
            auto e = std::make_unique<Expr>();
            e->line = t.line;
            if (t.s == "*") {
                e->k = Expr::Deref;
                e->a = unary();
            } else if (t.s == "&") {
                if (peek().k == Tok::Id && peek(1).k == Tok::Punct && (peek(1).s == "[" || peek(1).s == "."))
                    return addr_of(t.line);
                e->k = Expr::AddrOf;
                e->name = ident();
            } else {
                e->k = Expr::Unary;
                e->op = t.s;
                e->a = unary();
            }
            return e;
        }
        return postfix();
    }
    ExprP postfix() {
        ExprP a = primary();
        // structure behind a name: data object or pointer with a declared type
        auto rec_of = [&](const Expr& x) -> std::string {
            if (!x.ptr_rec.empty()) return x.ptr_rec;   // (&t[i]).field
            if (x.k != Expr::Var) return "";
            auto v = var_rec_.find(x.name);
            if (v != var_rec_.end()) return v->second;
            auto d = data_rec_.find(x.name);
            return d != data_rec_.end() ? d->second : "";
        };
        auto num = [&](int64_t v, int l) {
            auto n = std::make_unique<Expr>();
            n->k = Expr::Num;
            n->num = v;
            n->line = l;
            return n;
        };
        while (is("[") || is(".")) {
            const bool dot = next().s == ".";
            const int l = t_[p_ - 1].line;
            if (dot) {
                // NAME.field -> NAME[offset], NAME[i].field -> NAME[i * size + offset]
                const std::string f = ident();
                std::string rn = a->rec;
                const bool elem = !rn.empty();
                if (!elem) rn = rec_of(*a);
                if (rn.empty()) throw CompileError(l, "." + f + ": no struct on the left (data of a struct type, a pointer declared as *space STRUCT, or such a name with [i])");
                // named structure data (not through a pointer): count and, for hot fields, split
                Expr* base = elem ? a->a.get() : a.get();
                const bool named = base && base->k == Expr::Var && !var_rec_.count(base->name) && data_rec_.count(base->name);
                const Rec full = recs_.at(named && split_.count(base->name) ? split_.at(base->name).full : rn);
                int foff = -1;
                for (size_t k = 0; k < full.fields.size(); ++k)
                    if (full.fields[k].first == f) foff = int(k);
                if (foff < 0) throw CompileError(l, "struct " + full.name + " has no field " + f);
                if (named && !(elem && a->words)) {
                    auto& fu = field_use_[base->name];
                    fu.resize(full.fields.size());
                    ++(loop_depth_ > 0 ? fu[size_t(foff)].loop : fu[size_t(foff)].flat);
                }
                std::string use = rn;
                if (named && split_.count(base->name)) {
                    const Split& sp = split_.at(base->name);
                    bool h = false;
                    for (const auto& fl : recs_.at(sp.hot).fields) h = h || fl.first == f;
                    use = h ? sp.hot : sp.cold;
                    if (h) base->name += "__hot";
                }
                const Rec& r = recs_.at(use);
                int off = -1;
                const Field* fld = nullptr;
                for (const Field& x : r.fields)
                    if (x.first == f) fld = &x;
                off = fld->word;
                if (elem) {
                    a->rec.clear();
                    // NAME[i]: i counts elements, only here is it multiplied by the size of the structure used;
                    // inside a structure b already counts longwords
                    const int mul = a->words ? 1 : r.size();
                    if (a->b->k == Expr::Num) a->b->num = a->b->num * mul + off;
                    else {
                        if (mul != 1) a->b = bin("*", std::move(a->b), num(mul, l), l);
                        if (off) a->b = bin("+", std::move(a->b), num(off, l), l);
                    }
                } else {
                    auto e = std::make_unique<Expr>();
                    e->k = Expr::Index;
                    e->line = l;
                    e->a = std::move(a);
                    e->b = num(off, l);
                    a = std::move(e);
                }
                a->words = false;
                if (!fld->sub.empty() || fld->count) {   // structure or array field, .f or [k] follows
                    a->words = true;
                    if (fld->count) {
                        a->arr_n = fld->count;
                        a->arr_rec = fld->sub;
                        a->arr_as = fld->second;
                    } else {
                        a->rec = fld->sub;
                    }
                    continue;
                }
                if (fld->bits == 32) {
                    a->as = fld->second;
                    continue;
                }
                // packed field: load the longword, shift, mask; for signed up and back down
                a->as = fld->second;
                Expr* word = a.get();
                if (fld->second == Type::I32) {
                    const int left = 32 - fld->shift - fld->bits;
                    if (left) a = bin("<<", std::move(a), num(left, l), l);
                    a = bin(">>", std::move(a), num(32 - fld->bits, l), l);
                } else {
                    if (fld->shift) a = bin(">>", std::move(a), num(fld->shift, l), l);
                    if (fld->shift + fld->bits != 32) a = bin("&", std::move(a), num((int64_t(1) << fld->bits) - 1, l), l);
                }
                a->bf_bits = fld->bits;
                a->bf_shift = fld->shift;
                a->bf_word = word;
                continue;
            }
            if (a->arr_n) {   // array field o[i].h[k]
                ExprP k = expr();
                expect("]");
                const int esz = a->arr_rec.empty() ? 1 : recs_.at(a->arr_rec).size();
                if (esz != 1) {
                    if (k->k == Expr::Num) k->num *= esz;
                    else k = bin("*", std::move(k), num(esz, l), l);
                }
                if (a->b->k == Expr::Num && k->k == Expr::Num) a->b->num += k->num;
                else a->b = bin("+", std::move(a->b), std::move(k), l);
                if (a->arr_rec.empty()) a->as = a->arr_as;
                else a->rec = a->arr_rec;
                a->arr_n = 0;
                a->arr_rec.clear();
                continue;
            }
            if (!a->rec.empty()) throw CompileError(l, "a struct element needs a field: NAME[i].field");
            const std::string rn = rec_of(*a);
            auto e = std::make_unique<Expr>();
            e->k = Expr::Index;
            e->line = l;
            e->a = std::move(a);
            e->b = expr();
            expect("]");
            if (!rn.empty()) e->rec = rn;   // the size is added at the field
            a = std::move(e);
        }
        if (!a->rec.empty() && !addr_ && !whole_) throw CompileError(a->line, "a struct element needs a field: NAME[i].field");
        if (a->arr_n && !addr_) throw CompileError(a->line, "an array field needs an index: NAME[i].field[k]");
        if (a->k == Expr::Var && split_.count(a->name) && !var_rec_.count(a->name))
            throw CompileError(a->line, a->name + " is split into hot and remaining fields (--hot): use " + a->name +
                                            "[i].field, it cannot be passed as a pointer");
        return a;
    }
    ExprP primary() {
        auto e = std::make_unique<Expr>();
        e->line = peek().line;
        if (peek().k == Tok::Num) {
            e->k = Expr::Num;
            e->num = next().v;
            return e;
        }
        if (accept("(")) {
            ExprP in = expr();
            expect(")");
            return in;
        }
        if (accept("true")) {
            e->k = Expr::Num;
            e->num = 1;
            return e;
        }
        if (accept("false")) {
            e->k = Expr::Num;
            e->num = 0;
            return e;
        }
        if (is("sizeof")) {
            e->k = Expr::Num;
            e->num = cprim();
            return e;
        }
        e->name = ident();
        if (!is("(") && lstruct_.count(e->name)) return lstruct_access(std::move(e));
        if (!is("(") && !var_rec_.count(e->name)) {
            auto c = consts_.find(e->name);
            if (c != consts_.end()) {
                e->k = Expr::Num;
                e->num = c->second;
                e->name.clear();
                return e;
            }
        }
        if (accept("(")) {
            e->k = Expr::Call;
            if (e->name == "pad") uses_pad_ = true;
            if (!is(")")) {
                do {
                    ExprP a = expr();
                    if (!a->lrec.empty()) {   // local structure as a value: its fields as arguments
                        std::vector<Flat> fs;
                        flat(a->lrec, a->name, fs);
                        for (const Flat& x : fs) e->args.push_back(var_x(x.path, a->line));
                    } else {
                        e->args.push_back(std::move(a));
                    }
                } while (accept(","));
            }
            expect(")");
            return e;
        }
        e->k = Expr::Var;
        if (narrow_data_.count(e->name) && !locals_.count(e->name) && !is("[") && !scalar_data_.count(e->name))
            err(e->name + " is an array of narrow values: only " + e->name + "[i] (no address, no pointer)");
        // single value (data n: local u32) reads and writes n[0]
        if (scalar_data_.count(e->name) && !locals_.count(e->name)) {
            auto x = std::make_unique<Expr>();
            x->k = Expr::Index;
            x->line = e->line;
            x->a = std::move(e);
            x->b = std::make_unique<Expr>();
            x->b->k = Expr::Num;
            x->b->line = x->line;
            return x;
        }
        return e;
    }
    // &NAME[i], &NAME[i].field, &NAME.field, &p[i] (p pointer): address in bytes, base + 4 * longword index.
    // On a whole structure element it carries the structure (ptr_rec). Packed fields have no address of their own.
    ExprP addr_of(int line) {
        if (split_.count(peek().s) && !var_rec_.count(peek().s))
            throw CompileError(line, "&" + peek().s + ": split into hot and remaining fields (--hot), no address");
        if (narrow_data_.count(peek().s) && !locals_.count(peek().s))
            throw CompileError(line, "&" + peek().s + ": array of narrow values, no address");
        addr_ = true;
        ExprP x = postfix();
        addr_ = false;
        if (x->bf_bits) throw CompileError(line, "& on a packed field (u8, u16, bit field): it has no address of its own");
        if (x->k != Expr::Index) throw CompileError(line, "& needs NAME, NAME[i], NAME[i].field or NAME.field");
        const std::string rec = x->arr_n ? x->arr_rec : x->rec;   // &o[i].h: first element of the array
        ExprP idx = std::move(x->b);
        if (!rec.empty() && !x->words) {
            const int sz = recs_.at(rec).size();
            if (idx->k == Expr::Num) idx->num *= sz;
            else if (sz != 1) idx = bin("*", std::move(idx), cnum(sz, line), line);
        }
        ExprP a;
        if (idx->k == Expr::Num) {
            a = idx->num ? bin("+", std::move(x->a), cnum(idx->num * 4, line), line) : std::move(x->a);
        } else {
            a = bin("+", std::move(x->a), bin("<<", std::move(idx), cnum(2, line), line), line);
        }
        a->ptr_rec = rec;
        return a;
    }
    static ExprP cnum(int64_t v, int l) {
        auto n = std::make_unique<Expr>();
        n->k = Expr::Num;
        n->num = v;
        n->line = l;
        return n;
    }

    std::vector<Tok> t_;
    size_t p_ = 0;
    std::map<std::string, Rec> recs_;
    std::map<std::string, int64_t> consts_{pad_constants().begin(), pad_constants().end()};
    bool uses_pad_ = false;
    int nlines_ = 0, frame_fields_ = 0;
    bool frame_new_ = false, frame_meter_ = false;
    std::string screen_name_;
    bool screen_dbl_ = false;
    std::map<std::string, std::string> data_rec_, var_rec_;  // name -> structure
    std::set<std::string> narrow_data_;   // data NAME: dram u16[N] and relatives
    std::set<std::string> scalar_data_, locals_;   // single values; names of the running function
    bool whole_ = false;                            // whole structure allowed as source or destination
    std::map<std::string, std::string> lstruct_, fn_ret_rec_;
    std::string cur_ret_rec_;
    std::map<std::string, std::pair<int, bool>> lbits_;
    std::vector<StmtP> pend_;
    bool addr_ = false;                             // postfix for & (structure element without a field allowed)
    // hot fields
    struct Split {
        std::string hot, cold, full;
    };
    HotMap hot_;
    std::map<std::string, Split> split_;
    std::vector<Data> extra_data_;
    std::map<std::string, std::vector<Unit::FieldUse>> field_use_;
    int loop_depth_ = 0;
};

}  // namespace

int irq_number(Cpu cpu, const std::string& n) {
    static const char* g[] = {"cpu", "dsp", "pit", "op", "blitter"};
    static const char* d[] = {"cpu", "i2s", "timer1", "timer2", "ext0", "ext1"};
    if (cpu == Cpu::Gpu) {
        for (int k = 0; k < 5; ++k)
            if (n == g[k]) return k;
    } else {
        for (int k = 0; k < 6; ++k)
            if (n == d[k]) return k;
    }
    return -1;
}

namespace {
// Template of a sprite, two phrases BITMAP as four longwords in NAME_spr:
// [0] DATA << 11 (= address << 8), [1] HEIGHT << 14 | y << 4 (YPOS in half lines, VDB and LINK are set by the VBL),
// [2] IWIDTH >> 4 | TRANS, [3] IWIDTH << 28 | DWIDTH << 18 | PITCH 1 | depth 16 bit | XPOS. At the top and bottom the
// image is clipped (DATA and HEIGHT), entirely outside: HEIGHT 0.
// Sound. `sound NAME: RATE voices N [block B];` creates a mixer on Jerry in jc: the I2S interrupt
// outputs one value per sample from a double buffer in Jerry's RAM (38 to 45 cycles per interrupt),
// mix() fills the free half as soon as the interrupt switches to the other. Voices mix from DRAM, one sample
// (i16 in the low word, signed) per longword, next sample, volume via imul16;
// end and loop are checked once per block (saves 11 cycles per voice and sample). Tom (or Jerry) starts
// voices with play(): commands in NAME_cmd (DRAM) with a sequence number, Jerry takes them at the start of a block and
// writes only NAME_blocks[0] to DRAM per block (number of mixed blocks, for Tom).
std::string sound_decl(const Sound& s) {
    const std::string N = s.name, V = std::to_string(s.voices), B = std::to_string(s.block),
                      B2 = std::to_string(2 * s.block), LB = std::to_string(s.log_block()),
                      R = std::to_string(s.rate);
    std::string t;
    t += "data " + N + "_cmd: dram u32[" + std::to_string(8 * s.voices) + "];\n";
    t += "data " + N + "_vs: local u32[" + std::to_string(8 * s.voices) + "];\n";
    t += "data " + N + "_ring: local u32[" + B2 + "];\n";
    t += "data " + N + "_acc: local i32[" + B + "];\n";
    t += "data " + N + "_st: local u32[4] = { 0, 1, 0, 0 };\n";
    t += "data " + N + "_blocks: dram u32[1];\n";
    if (s.music) {  // music: commands from Tom (song, sequence number, tempo 8.8, volume 8.8, loop), state on Jerry
        t += "data " + N + "_mcmd: dram u32[8] = { 0, 0, 256, 256, 1, 0, 0, 0 };\n";
        t += "data " + N + "_ms: local u32[" + std::to_string(8 + s.music) + "];\n";
        t += "data " + N + "_mus: dram u32[1];\n";
    }
    // output: both channels equal (mono), then on in the ring
    t += "dsp irq i2s " + R + " fn " + N + "_out() {\n"
         "    let o: *io u32 = $F1A148;\n"
         "    let r = " + N + "_st[0];\n"
         "    let v = " + N + "_ring[r];\n"
         "    o[0] = v;\n"
         "    o[1] = v;\n"
         "    " + N + "_st[0] = (r + 1) & " + std::to_string(2 * s.block - 1) + ";\n"
         "}\n";
    return t;
}

// Music on Jerry. A song (tools/jagmusic.py) is a dram u32 table: [0] start of the events (in longwords), [1] number
// of instruments, from [2] four longwords per instrument (offset of its 8-bit samples from the start of the song in
// bytes, length << 16, loop start << 16, flags as in play: bit 0 loop, bit 1 eight bit), then the events, then the
// samples. An event is a longword, the top byte its kind, the voice in bits 0..3:
//   0 WAIT n ticks   1 NOTE (instrument << 16 | volume << 8 | voice), then the step 16.16
//   2 VOL (volume << 8 | voice)   3 OFF voice   4 TEMPO (samples per tick x 256)   5 END (loop target or $FFFFFF)
//   6 PITCH voice, then the step   7 NOTE from a sample: like 1, then step and offset << 16
// Jerry works through the ticks at the start of a block (mix): a note starts at most one block (B samples) after its
// exact time, the tempo stays exact on average (remainder in NAME_ms[4]).
std::string music_lib(const Sound& s) {
    const std::string N = s.name, M = std::to_string(s.music), LB = std::to_string(s.log_block());
    std::string t;
    t += "gpu fn music_play(song: *dram u32) {\n    let a: u32 = song;\n    " + N + "_mcmd[0] = a;\n    " + N +
         "_mus[0] = 1;\n    " + N + "_mcmd[1] += 1;\n}\n";
    t += "gpu fn music_stop() {\n    " + N + "_mcmd[0] = 0;\n    " + N + "_mus[0] = 0;\n    " + N + "_mcmd[1] += 1;\n}\n";
    t += "gpu fn music_tempo(t: u32) {\n    " + N + "_mcmd[2] = t;\n}\n";
    t += "gpu fn music_volume(v: u32) {\n    " + N + "_mcmd[3] = v;\n}\n";
    t += "gpu fn music_loop(on: u32) {\n    " + N + "_mcmd[4] = on;\n}\n";
    t += "gpu fn music_playing() -> u32 {\n    return " + N + "_mus[0];\n}\n";
    // all music voices silent (length 0)
    t += "dsp fn " + N + "_hush() {\n"
         "    for v in 0.." + M + " { " + N + "_vs[(v << 3) + 3] = 0; }\n"
         "}\n";
    t += "dsp fn " + N + "_tick() {\n"
         "    if " + N + "_ms[3] != 0 {\n"
         "        " + N + "_ms[3] -= 1;\n"
         "    } else {\n"
         "        let sb = " + N + "_ms[1];\n"
         "        let sp: *dram u32 = sb;\n"
         "        var i: u32 = " + N + "_ms[2];\n"
         "        var go: u32 = 1;\n"
         "        while go != 0 {\n"
         "            let w = sp[i];\n"
         "            let tag = w >> 24;\n"
         "            let ch = w & 15;\n"
         "            let c = ch << 3;\n"
         "            if tag == 0 {\n"
         "                " + N + "_ms[3] = (w & $FFFFFF) - 1;\n"
         "                i += 1;\n"
         "                go = 0;\n"
         "            }\n"
         "            if tag == 1 || tag == 7 {\n"
         "                let ins = 2 + (((w >> 16) & 255) << 2);\n"
         "                let vol = (w >> 8) & 255;\n"
         "                " + N + "_ms[8 + ch] = vol;\n"
         "                " + N + "_vs[c] = sb + sp[ins];\n"
         "                " + N + "_vs[c + 2] = sp[i + 1];\n"
         "                " + N + "_vs[c + 3] = sp[ins + 1];\n"
         "                " + N + "_vs[c + 5] = sp[ins + 2];\n"
         "                " + N + "_vs[c + 6] = sp[ins + 3];\n"
         "                " + N + "_vs[c + 4] = mul16(vol, " + N + "_ms[6]) >> 8;\n"
         "                if tag == 7 {\n"
         "                    " + N + "_vs[c + 1] = sp[i + 2];\n"
         "                    i += 3;\n"
         "                } else {\n"
         "                    " + N + "_vs[c + 1] = 0;\n"
         "                    i += 2;\n"
         "                }\n"
         "            }\n"
         "            if tag == 2 {\n"
         "                let vol = (w >> 8) & 255;\n"
         "                " + N + "_ms[8 + ch] = vol;\n"
         "                " + N + "_vs[c + 4] = mul16(vol, " + N + "_ms[6]) >> 8;\n"
         "                i += 1;\n"
         "            }\n"
         "            if tag == 3 {\n"
         "                " + N + "_vs[c + 3] = 0;\n"
         "                i += 1;\n"
         "            }\n"
         "            if tag == 4 {\n"
         "                " + N + "_ms[5] = w & $FFFFFF;\n"
         "                i += 1;\n"
         "            }\n"
         "            if tag == 6 {\n"
         "                " + N + "_vs[c + 2] = sp[i + 1];\n"
         "                i += 2;\n"
         "            }\n"
         "            if tag == 5 {\n"
         "                let l = w & $FFFFFF;\n"
         "                if l != $FFFFFF && " + N + "_mcmd[4] != 0 {\n"
         "                    i = l;\n"
         "                } else {\n"
         "                    " + N + "_ms[1] = 0;\n"
         "                    " + N + "_hush();\n"
         "                    " + N + "_mus[0] = 0;\n"
         "                    go = 0;\n"
         "                }\n"
         "            }\n"
         "            if tag > 7 {\n"
         "                i += 1;\n"
         "            }\n"
         "        }\n"
         "        " + N + "_ms[2] = i;\n"
         "    }\n"
         "}\n";
    t += "dsp fn " + N + "_seq() {\n"
         "    let q = " + N + "_mcmd[1];\n"
         "    if q != " + N + "_ms[0] {\n"
         "        " + N + "_ms[0] = q;\n"
         "        let song = " + N + "_mcmd[0];\n"
         "        " + N + "_ms[1] = song;\n"
         "        " + N + "_hush();\n"
         "        if song != 0 {\n"
         "            let sp: *dram u32 = song;\n"
         "            " + N + "_ms[2] = sp[0];\n"
         "            " + N + "_ms[3] = 0;\n"
         "            " + N + "_ms[4] = 0;\n"
         "            " + N + "_ms[6] = " + N + "_mcmd[3];\n"
         "            " + N + "_tick();\n"
         "        }\n"
         "    }\n"
         "    if " + N + "_ms[1] != 0 {\n"
         "        let mv = " + N + "_mcmd[3];\n"
         "        if mv != " + N + "_ms[6] {\n"
         "            " + N + "_ms[6] = mv;\n"
         "            for v in 0.." + M + " { " + N + "_vs[(v << 3) + 4] = mul16(" + N + "_ms[8 + v], mv) >> 8; }\n"
         "        }\n"
         "        " + N + "_ms[4] += " + N + "_mcmd[2] << " + LB + ";\n"
         "        while " + N + "_ms[1] != 0 && " + N + "_ms[4] >= " + N + "_ms[5] {\n"
         "            " + N + "_ms[4] -= " + N + "_ms[5];\n"
         "            " + N + "_tick();\n"
         "        }\n"
         "    }\n"
         "}\n";
    return t;
}

std::string sound_lib(const Sound& s) {
    const std::string N = s.name, V = std::to_string(s.voices), B = std::to_string(s.block),
                      LB = std::to_string(s.log_block());
    std::string t;
    // command to a voice: fields first, sequence number last. [6]: bit 0 loop, bit 1 eight bit
    auto play = [&](const std::string& cpu, const std::string& name, const std::string& ptr, int flags, bool loop) {
        std::string f = cpu + " fn " + name + "(v: u32, smp: " + ptr + ", len: u32, step: u32, vol: u32" +
                        (loop ? ", from: u32" : "") + ") {\n"
                        "    let c = v << 3;\n"
                        "    let a: u32 = smp;\n";
        const char* val[7] = {"a", "0", "step", "len << 16", "vol", loop ? "from << 16" : "0", nullptr};
        const std::string fl = std::to_string(flags);
        for (int i = 0; i < 7; ++i)
            f += "    " + N + "_cmd[c" + (i ? " + " + std::to_string(i) : std::string()) + "] = " + (i == 6 ? fl : val[i]) + ";\n";
        f += "    " + N + "_cmd[c + 7] += 1;\n}\n";
        return f;
    };
    for (const char* cpu : {"gpu", "dsp"}) {
        const std::string sfx = std::string(cpu) == "gpu" ? "" : "_j";
        t += play(cpu, "play" + sfx, "*dram i32", 0, false);
        t += play(cpu, "play_loop" + sfx, "*dram i32", 1, true);
        t += play(cpu, "play8" + sfx, "*dram u32", 2, false);
        t += play(cpu, "play8_loop" + sfx, "*dram u32", 3, true);
        t += std::string(cpu) + " fn voice_off" + sfx + "(v: u32) {\n"
             "    let c = v << 3;\n"
             "    " + N + "_cmd[c + 3] = 0;\n"
             "    " + N + "_cmd[c + 6] = 0;\n"
             "    " + N + "_cmd[c + 7] += 1;\n"
             "}\n";
    }
    if (s.music) t += music_lib(s);
    // mixer: only if the interrupt has switched the half
    t += "dsp fn mix() {\n"
         "    let h = " + N + "_st[0] >> " + LB + ";\n"
         "    if " + N + "_st[1] == h {\n" + (s.music ? "        " + N + "_seq();\n" : "") +
         "        let o = (h ^ 1) << " + LB + ";\n"
         "        for k in 0.." + B + " { " + N + "_acc[k] = 0; }\n"
         "        for v in 0.." + V + " {\n"
         "            let c = v << 3;\n"
         "            let q = " + N + "_cmd[c + 7];\n"
         "            if q != " + N + "_vs[c + 7] {\n"
         "                for f in 0..7 { " + N + "_vs[c + f] = " + N + "_cmd[c + f]; }\n"
         "                " + N + "_vs[c + 7] = q;\n"
         "            }\n"
         "            var pos: u32 = " + N + "_vs[c + 1];\n"
         "            let e = " + N + "_vs[c + 3];\n"
         "            if pos < e {\n"
         "                let base: *dram i32 = " + N + "_vs[c];\n"
         "                let st = " + N + "_vs[c + 2];\n"
         "                let vol: i32 = " + N + "_vs[c + 4];\n"
         "                let base8: *dram u32 = " + N + "_vs[c];\n"
         "                let fl = " + N + "_vs[c + 6];\n"
         "                var k: u32 = 0;\n"
         "                while k < " + B + " {\n"
         "                    var n: u32 = (e - pos + st - 1) / st;\n"
         "                    if n > " + B + " - k { n = " + B + " - k; }\n"
         "                    let z = k + n;\n"
         "                    if (fl & 2) == 0 {\n"
         "                        while k < z {\n"
         "                            " + N + "_acc[k] += imul16(base[pos >> 16], vol) >> 8;\n"
         "                            pos += st;\n"
         "                            k += 1;\n"
         "                        }\n"
         "                    } else {\n"
         "                        while k < z {\n"
         "                            let w: u32 = base8[pos >> 18];\n"
         "                            let b = (w >> (24 - ((pos >> 13) & 24))) & 255;\n"
         "                            " + N + "_acc[k] += imul16((b - 128) << 8, vol) >> 8;\n"
         "                            pos += st;\n"
         "                            k += 1;\n"
         "                        }\n"
         "                    }\n"
         "                    if pos >= e {\n"
         "                        if (fl & 1) == 0 { k = " + B + "; }\n"
         "                        else { pos = pos - e + " + N + "_vs[c + 5]; }\n"
         "                    }\n"
         "                }\n"
         "                " + N + "_vs[c + 1] = pos;\n"
         "            }\n"
         "        }\n"
         "        for k in 0.." + B + " { " + N + "_ring[o + k] = sat16s(" + N + "_acc[k]) & $FFFF; }\n"
         "        " + N + "_st[1] = h ^ 1;\n"
         "        " + N + "_st[2] += 1;\n"
         "        " + N + "_blocks[0] = " + N + "_st[2];\n"
         "    }\n"
         "}\n";
    return t;
}

// Jobs from Tom to Jerry. `start f(args);` in Tom code waits until the last job for f is done,
// puts the arguments in f_box (DRAM), counts the job number up and triggers Jerry's CPU interrupt with
// D_CTRL = DSPGO | DSPINT0 (Tom D_CTRL -> Jerry 58 to 72 cycles). The handler only sets a flag in Jerry's
// RAM; jobs() in Jerry's main loop sees the flag, fetches the arguments, calls f and writes result and number
// back. `finish f()` waits for the number and returns the result. As long as no flag is set, Jerry reads no DRAM.
struct JobSig {
    std::string name, ret;                       // ret: result type or empty
    std::vector<std::string> pnames, ptypes;
    int line = 0;
    bool auto_ = false;  // `fn` without a processor, the compiler chooses
    bool tom = false;    // runs on Tom (start computes at once, finish reads the result)
};

std::string tok_text(const std::vector<Tok>& ts, size_t a, size_t b) {
    std::string s;
    for (size_t i = a; i < b; ++i) {
        if (!s.empty()) s += ' ';
        s += ts[i].k == Tok::Num ? std::to_string(ts[i].v) : ts[i].s;
    }
    return s;
}

// sections `//@TAG` up to `//@end`, also nested, kept only if TAG is in `on` (polygons: gouraud, tex, shade, flat;
// text: num; camera: tex, plain, snd): only what the program calls goes into the engine (Tom's RAM)
std::string lib_cut(const std::string& src, const std::set<std::string>& on) {
    std::istringstream in(src);
    std::string l, out;
    std::vector<bool> keep{true};
    while (std::getline(in, l)) {
        const size_t b = l.find_first_not_of(" \t");
        const std::string s = b == std::string::npos ? "" : l.substr(b);
        if (s.rfind("//@", 0) == 0) {
            const std::string tag = s.substr(3);
            if (tag == "end") {
                if (keep.size() > 1) keep.pop_back();
            } else {
                keep.push_back(keep.back() && on.count(tag) != 0);
            }
            out += "\n";
            continue;
        }
        out += (keep.back() ? l : std::string()) + "\n";
    }
    return out;
}

// 3D basics in jc, lib/jc/camera.jc, placeholders @..@ from the camera declaration
const char* camera_lib() {
    return
#include "jc_camera.inc"
        ;
}

// find `camera NAME: focal F [near N] [faces M] [vertices V] [objects K] [textures W] [ahead];` and `screen NAME: W x H` in the
// token stream and return lib/jc/camera.jc with the values as tokens (empty without a camera or on nonsense: the parser
// reports it)
std::vector<Tok> camera_tokens(const std::vector<Tok>& ts) {
    auto id = [&](size_t i, const char* s) { return i < ts.size() && ts[i].k == Tok::Id && ts[i].s == s; };
    auto num = [&](size_t i) { return i < ts.size() && ts[i].k == Tok::Num; };
    int sw = 0, sh = 0, focal = 0, near = 16, faces = 512, verts = 1024, objects = 64, tex = 0, line = 0;
    std::string name;
    bool ahead = false; // two lists, Jerry computes while Tom draws
    bool snd = false;   // with `sound` Jerry works in portions and mixes in between
    for (size_t i = 0; i + 6 < ts.size(); ++i) {
        snd |= id(i, "sound") && ts[i + 1].k == Tok::Id && ts[i + 2].s == ":" && num(i + 3);
        if (id(i, "screen") && ts[i + 1].k == Tok::Id && ts[i + 2].s == ":" && num(i + 3) && id(i + 4, "x") && num(i + 5)) {
            sw = int(ts[i + 3].v);
            sh = int(ts[i + 5].v);
        }
        if (id(i, "camera") && ts[i + 1].k == Tok::Id && ts[i + 2].s == ":" && id(i + 3, "focal") && num(i + 4)) {
            name = ts[i + 1].s;
            line = ts[i].line;
            focal = int(ts[i + 4].v);
            for (size_t j = i + 5; j + 1 < ts.size() && ts[j].k == Tok::Id; j += 2) {
                if (ts[j].s == "ahead") {
                    ahead = true;
                    --j;   // no number
                    continue;
                }
                if (!num(j + 1)) break;
                const int v = int(ts[j + 1].v);
                if (ts[j].s == "near") near = v;
                else if (ts[j].s == "faces") faces = v;
                else if (ts[j].s == "vertices") verts = v;
                else if (ts[j].s == "objects") objects = v;
                else if (ts[j].s == "textures") tex = v;
                else break;
            }
        }
    }
    if (name.empty() || sw < 2 || sh < 2 || focal < 16 || focal > 1024 || near < 1 || near > 4096 || faces < 1 ||
        faces > 4096 || verts < 3 || verts > 16384 || objects < 1 || objects > 1024 ||
        (tex != 0 && tex != 32 && tex != 64 && tex != 128 && tex != 256))
        return {};
    std::string s = camera_lib();
    s = lib_cut(s.substr(0, s.find("//@@lib")), {tex ? "tex" : "plain", snd ? "snd" : "quiet", ahead ? "ahead" : "now"});
    std::string sn;
    for (int k = 0; k < 256; ++k) {
        if (k) sn += k % 16 ? ", " : ",\n    ";
        sn += std::to_string(int(std::lround(16384.0 * std::sin(6.283185307179586 * k / 256.0))));
    }
    const int64_t gx = (int64_t(sw) << 16) / focal, gy = (int64_t(sh) << 16) / focal;
    const int fl = (tex ? 40 : 24) * faces;
    const std::vector<std::pair<std::string, std::string>> sub = {
        {"@N@", name}, {"@SIN@", sn}, {"@VC@", std::to_string(8 * verts)}, {"@FL@", std::to_string(fl)},
        {"@LISTS@", std::to_string(2 * (fl + faces))}, {"@LISTB@", std::to_string(4 * (fl + faces))}, {"@FLB@", std::to_string(4 * fl)},
        {"@FACES@", std::to_string(faces)}, {"@VERTS@", std::to_string(verts)}, {"@OB@", std::to_string(24 * objects)},
        {"@OBJECTS@", std::to_string(objects)}, {"@REC@", tex ? "160" : "96"}, {"@NEAR12@", std::to_string(int64_t(near) << 12)},
        {"@GX@", std::to_string(gx)}, {"@GY@", std::to_string(gy)}, {"@RZ@", std::to_string(int64_t(focal) << 16)},
        {"@CX@", std::to_string(int64_t(sw / 2) << 16)}, {"@CY@", std::to_string(int64_t(sh / 2) << 16)},
        {"@W@", std::to_string(sw)}, {"@H@", std::to_string(sh)},
        // with textures: a corner in the list is x, y, u, v; in camera space X, Y, Z, u, v
        {"@TW@", std::to_string(tex)}, {"@WB@", tex ? "16" : "8"}, {"@CL@", tex ? "5" : "3"},
        {"@CB@", tex ? "20" : "12"}, {"@UO@", tex ? "80" : "48"}, {"@PL@", tex ? "46" : "28"},
        {"@MIX@", snd ? "mix();" : ""}, {"@CV@", "16"}, {"@CF@", "8"},
        {"@CS@", "256"}};
    for (const auto& [a, b] : sub)
        for (size_t i = s.find(a); i != std::string::npos; i = s.find(a, i + b.size())) s.replace(i, a.size(), b);
    std::vector<Tok> out = lex(s);
    out.pop_back();  // end mark
    for (Tok& t : out) t.line = line;
    return out;
}

std::vector<JobSig> job_prepass(std::vector<Tok>& ts, const HotMap& hot) {
    std::vector<std::string> names;
    std::vector<int> first;
    for (size_t i = 0; i + 2 < ts.size(); ++i) {
        if (ts[i].k == Tok::Id && (ts[i].s == "start" || ts[i].s == "finish") && ts[i + 1].k == Tok::Id &&
            ts[i + 2].k == Tok::Punct && ts[i + 2].s == "(") {
            const std::string n = ts[i + 1].s;
            if (std::find(names.begin(), names.end(), n) == names.end()) {
                names.push_back(n);
                first.push_back(ts[i].line);
            }
            ts[i + 1].s = n + (ts[i].s == "start" ? "__start" : "__finish");
            ts.erase(ts.begin() + long(i));
        }
    }
    std::vector<JobSig> out;
    for (size_t k = 0; k < names.size(); ++k) {
        JobSig j;
        j.name = names[k];
        // declaration: `dsp fn f` (fixed on Jerry) or `fn f` without a processor (the compiler chooses)
        size_t i = 0;
        while (i + 2 < ts.size() && !(ts[i].k == Tok::Id && ts[i].s == "fn" && ts[i + 1].s == j.name && ts[i + 2].s == "(")) ++i;
        const std::string before = i > 0 && i + 2 < ts.size() ? ts[i - 1].s : "";
        if (i + 2 >= ts.size() || before == "gpu" || before == "call" || before == "irq")
            throw CompileError(first[k], "start/finish " + j.name + ": needs dsp fn " + j.name + " or fn " + j.name +
                                             " without a processor (start and finish run a function for Tom, on Jerry or Tom)");
        j.auto_ = before != "dsp";
        j.tom = hot.count("job:tom:" + j.name) > 0;
        j.line = ts[i].line;
        if (j.auto_) {
            Tok c = ts[i];
            c.s = j.tom ? "gpu" : "dsp";
            ts.insert(ts.begin() + long(i), c);
            ++i;
        } else if (j.tom) {
            ts[i - 1].s = "gpu";
        }
        --i;  // on the processor, as before for `dsp fn f`
        i += 3;
        if (ts[i].s != "(") throw CompileError(j.line, "( expected");
        ++i;
        while (ts[i].k != Tok::End && ts[i].s != ")") {
            if (ts[i].k != Tok::Id || ts[i + 1].s != ":") throw CompileError(j.line, "parameter expected");
            j.pnames.push_back(ts[i].s);
            const size_t a = i + 2;
            i = a;
            while (ts[i].k != Tok::End && ts[i].s != "," && ts[i].s != ")") ++i;
            const std::string ty = tok_text(ts, a, i);
            if (ty.find("local") != std::string::npos)
                throw CompileError(j.line, j.name + ": Tom cannot pass a pointer into Jerry's local RAM (" + j.pnames.back() + ")");
            j.ptypes.push_back(ty);
            if (ts[i].s == ",") ++i;
        }
        ++i;
        if (ts[i].s == "->") {
            const size_t a = ++i;
            while (ts[i].k != Tok::End && ts[i].s != "{") ++i;
            j.ret = tok_text(ts, a, i);
        }
        if (j.pnames.size() > 16) throw CompileError(j.line, j.name + ": at most 16 arguments for start");
        out.push_back(j);
    }
    return out;
}

bool any_jerry(const std::vector<JobSig>& js) {
    for (const JobSig& j : js)
        if (!j.tom) return true;
    return false;
}

std::string job_decl(const std::vector<JobSig>& js) {
    std::string t = any_jerry(js) ? "data jc_jobs_flag: local u32[1];\n"
                                    "dsp irq cpu fn jc_jobs_irq() { jc_jobs_flag[0] = 1; }\n"
                                  : "";
    for (const JobSig& j : js)
        t += j.tom ? "data " + j.name + "_tres: local u32[1];\n"
                   : "data " + j.name + "_box: dram u32[" + std::to_string(j.pnames.size() + 3) + "];\n";
    return t;
}

std::string job_lib(const std::vector<JobSig>& js) {
    std::string t;
    for (const JobSig& j : js) {
        if (!j.tom) continue;
        // computed on Tom, at once at start; the result waits in Tom's RAM
        t += "gpu fn " + j.name + "__start(";
        std::string args;
        for (size_t k = 0; k < j.pnames.size(); ++k) {
            t += (k ? ", " : "") + j.pnames[k] + ": " + j.ptypes[k];
            args += (k ? ", " : "") + j.pnames[k];
        }
        t += ") {\n";
        t += j.ret.empty() ? "    " + j.name + "(" + args + ");\n    " + j.name + "_tres[0] = 0;\n"
                           : "    let jc_r: u32 = " + j.name + "(" + args + ");\n    " + j.name + "_tres[0] = jc_r;\n";
        t += "}\n";
        t += "gpu fn " + j.name + "__finish() -> u32 { return " + j.name + "_tres[0]; }\n";
    }
    if (!any_jerry(js)) return t;
    for (const JobSig& j : js) {
        if (j.tom) continue;
        const std::string B = j.name + "_box", N = std::to_string(j.pnames.size()),
                          N1 = std::to_string(j.pnames.size() + 1), N2 = std::to_string(j.pnames.size() + 2);
        t += "gpu fn " + j.name + "__start(";
        for (size_t k = 0; k < j.pnames.size(); ++k) t += (k ? ", " : "") + j.pnames[k] + ": " + j.ptypes[k];
        t += ") {\n    while " + B + "[" + N1 + "] != " + B + "[" + N + "] { }\n";
        for (size_t k = 0; k < j.pnames.size(); ++k) {
            t += "    let jc_a" + std::to_string(k) + ": u32 = " + j.pnames[k] + ";\n";
            t += "    " + B + "[" + std::to_string(k) + "] = jc_a" + std::to_string(k) + ";\n";
        }
        t += "    " + B + "[" + N + "] += 1;\n"
             "    let jc_d: *io u32 = $F1A114;\n"
             "    jc_d[0] = 5;\n"
             "}\n";
        t += "gpu fn " + j.name + "__finish() -> u32 {\n"
             "    while " + B + "[" + N1 + "] != " + B + "[" + N + "] { }\n"
             "    return " + B + "[" + N2 + "];\n"
             "}\n";
    }
    t += "dsp fn jobs() {\n"
         "    if jc_jobs_flag[0] != 0 {\n"
         "        jc_jobs_flag[0] = 0;\n";
    for (const JobSig& j : js) {
        if (j.tom) continue;
        const std::string B = j.name + "_box", N = std::to_string(j.pnames.size()),
                          N1 = std::to_string(j.pnames.size() + 1), N2 = std::to_string(j.pnames.size() + 2);
        t += "        let " + j.name + "_q = " + B + "[" + N + "];\n"
             "        if " + j.name + "_q != " + B + "[" + N1 + "] {\n";
        std::string args;
        for (size_t k = 0; k < j.pnames.size(); ++k) {
            const std::string a = j.name + "_a" + std::to_string(k);
            t += "            let " + a + ": " + j.ptypes[k] + " = " + B + "[" + std::to_string(k) + "];\n";
            args += (k ? ", " : "") + a;
        }
        if (j.ret.empty())
            t += "            " + j.name + "(" + args + ");\n"
                 "            " + B + "[" + N2 + "] = 0;\n";
        else
            t += "            let " + j.name + "_r: u32 = " + j.name + "(" + args + ");\n"
                 "            " + B + "[" + N2 + "] = " + j.name + "_r;\n";
        t += "            " + B + "[" + N1 + "] = " + j.name + "_q;\n"
             "        }\n";
    }
    t += "    }\n}\n";
    return t;
}

// Layers. layer_put puts an image W x H that wraps in x and y as up to four OP objects into the slots s..s+3: top left
// from (x mod W, y mod H), to its right from column 0, below from line 0. DATA must lie on a phrase: the left piece
// starts at the phrase before x and stands x mod (pixels per phrase) left of the screen (negative XPOS, the OP cuts
// it; XPOS is 12 bits with sign). A piece of height 0 is off.
std::string layer_lib(const Screen& sc, const std::vector<Layer>& ls) {
    const std::string S = sc.name + "_spr", W = std::to_string(sc.w), H = std::to_string(sc.h);
    const std::string SH = sc.scaled ? "5" : "4";
    std::string t;
    t += "gpu fn layer_piece(s: u32, a: u32, iw: u32, w3: u32, fl: u32, x: i32, y: i32, h: i32) {\n"
         "    var q: *dram u32 = " + S + ";\n"
         "    q += s << " + SH + ";\n"
         "    if h <= 0 {\n"
         "        q[1] = 0;\n"
         "    } else {\n"
         "        q[0] = a << 8;\n"
         "        q[2] = (iw >> 4) | fl;\n"
         "        q[3] = (iw << 28) | w3 | (x & $FFF);\n"
         "        q[1] = (h << 14) | (y << 4);\n"
         "    }\n"
         "}\n";
    t += "gpu fn layer_put(s: u32, img: u32, w: i32, h: i32, dc: u32, fl: u32, x: i32, y: i32) {\n"
         "    var xx: i32 = x;\n"
         "    var yy: i32 = y;\n"
         "    while xx < 0 { xx += w; }\n"
         "    while yy < 0 { yy += h; }\n"
         "    let ux: u32 = xx;\n"
         "    let uy: u32 = yy;\n"
         "    let uw: u32 = w;\n"
         "    let uh: u32 = h;\n"
         "    let x0: i32 = ux % uw;\n"
         "    let y0: i32 = uy % uh;\n"
         "    let lp = 6 - dc;\n"
         "    let ph = x0 & ((1 << lp) - 1);\n"
         "    var w1: i32 = w - x0;\n"
         "    if w1 > " + W + " { w1 = " + W + "; }\n"
         "    let w2 = " + W + " - w1;\n"
         "    var h1: i32 = h - y0;\n"
         "    if h1 > " + H + " { h1 = " + H + "; }\n"
         "    let h2 = " + H + " - h1;\n"
         "    let iw1 = (w1 + ph + (1 << lp) - 1) >> lp;\n"
         "    let iw2 = (w2 + (1 << lp) - 1) >> lp;\n"
         "    let w3 = ((w >> lp) << 18) | $8000 | (dc << 12);\n"
         "    let rowb = (w << dc) >> 3;\n"
         "    let top = img + mul16(y0, rowb);\n"
         "    let left = ((x0 - ph) << dc) >> 3;\n"
         "    var hr: i32 = h1;\n"
         "    var hb: i32 = h2;\n"
         "    if w2 <= 0 { hr = 0; hb = 0; }\n"
         "    layer_piece(s, top + left, iw1, w3, fl, 0 - ph, 0, h1);\n"
         "    layer_piece(s + 1, top, iw2, w3, fl, w1, 0, hr);\n"
         "    layer_piece(s + 2, img + left, iw1, w3, fl, 0 - ph, h1, h2);\n"
         "    layer_piece(s + 3, img, iw2, w3, fl, w1, h1, hb);\n"
         "}\n";
    t += "gpu fn layer_hide(s: u32) {\n"
         "    var q: *dram u32 = " + S + ";\n"
         "    q += s << " + SH + ";\n"
         "    for k in 0..4 { q[(k << " + std::to_string(sc.scaled ? 3 : 2) + ") + 1] = 0; }\n"
         "}\n";
    for (const Layer& l : ls) {
        const std::string N = l.name, s = std::to_string(4 * l.index), dc = std::to_string(l.dc()),
                          fl = l.trans ? "$8000" : "0", BW = std::to_string(l.bw), BH = std::to_string(l.bh);
        if (!l.tiles) {
            t += "gpu fn " + N + "_show(img: *dram u32, x: i32, y: i32) {\n"
                 "    let a: u32 = img;\n"
                 "    layer_put(" + s + ", a, " + BW + ", " + BH + ", " + dc + ", " + fl + ", x, y);\n"
                 "}\n";
        } else {
            // ring buffer of NX x NY tiles; world tile (tx, ty) lies at (tx mod NX, ty mod NY). NAME_st: [0] valid,
            // [1] tx, [2] ty of the top left tile in the buffer. The map: two tile numbers per longword, the first high.
            const int nx = l.bw / l.w, ny = l.bh / l.h;
            const std::string NX = std::to_string(nx), NY = std::to_string(ny), TW = std::to_string(l.w),
                              TH = std::to_string(l.h), TB = std::to_string(l.w * l.h * l.bits / 8),
                              TL = std::to_string(l.w * l.bits / 32), TRB = std::to_string(l.w * l.bits / 8),
                              BRB = std::to_string(l.bw * l.bits / 8), RB = std::to_string(l.h * l.bw * l.bits / 8);
            t += "gpu fn " + N + "_tile(map: *dram u32, mw: u32, mh: u32, tiles: u32, tx: u32, ty: u32) {\n"
                 "    let mx = tx % mw;\n"
                 "    let my = ty % mh;\n"
                 "    let k = mul16(my, mw) + mx;\n"
                 "    let n = (map[k >> 1] >> (16 - ((k & 1) << 4))) & $FFFF;\n"
                 "    var src: *dram u32 = tiles + mul16(n, " + TB + ");\n"
                 "    var dst: *dram u32 = " + N + "_buf;\n"
                 "    dst += mul16(ty % " + NY + ", " + RB + ") + mul16(tx % " + NX + ", " + TRB + ");\n"
                 "    for r in 0.." + TH + " {\n"
                 "        blit_copy(dst, src, " + TL + ");\n"
                 "        dst += " + BRB + ";\n"
                 "        src += " + TRB + ";\n"
                 "    }\n"
                 "}\n";
            // a row (hor 1) or column (hor 0) of tiles from (tx, ty) on
            t += "gpu fn " + N + "_strip(map: *dram u32, mw: u32, mh: u32, tl: u32, tx: u32, ty: u32, hor: u32) {\n"
                 "    var x = tx;\n"
                 "    var y = ty;\n"
                 "    var n: u32 = " + NY + ";\n"
                 "    if hor != 0 { n = " + NX + "; }\n"
                 "    for k in 0..n {\n"
                 "        " + N + "_tile(map, mw, mh, tl, x, y);\n"
                 "        if hor != 0 { x += 1; } else { y += 1; }\n"
                 "    }\n"
                 "}\n";
            t += "gpu fn " + N + "_show(map: *dram u32, mw: u32, mh: u32, tiles: *dram u32, x: i32, y: i32) {\n"
                 "    var xx: i32 = x;\n"
                 "    var yy: i32 = y;\n"
                 "    if xx < 0 { xx = 0; }\n"
                 "    if yy < 0 { yy = 0; }\n"
                 "    let ux: u32 = xx;\n"
                 "    let uy: u32 = yy;\n"
                 "    let tx = ux / " + TW + ";\n"
                 "    let ty = uy / " + TH + ";\n"
                 "    let tl: u32 = tiles;\n"
                 "    let st: *dram u32 = " + N + "_st;\n"
                 "    var cx = st[1];\n"
                 "    var cy = st[2];\n"
                 "    if st[0] == 0 || tx >= cx + " + NX + " || cx >= tx + " + NX + " || ty >= cy + " + NY + " || cy >= ty + " + NY + " {\n"
                 "        for j in 0.." + NY + " { " + N + "_strip(map, mw, mh, tl, tx, ty + j, 1); }\n"
                 "        cx = tx;\n"
                 "        cy = ty;\n"
                 "        st[0] = 1;\n"
                 "    }\n"
                 "    while cx < tx {\n"
                 "        " + N + "_strip(map, mw, mh, tl, cx + " + NX + ", cy, 0);\n"
                 "        cx += 1;\n"
                 "    }\n"
                 "    while cx > tx {\n"
                 "        cx -= 1;\n"
                 "        " + N + "_strip(map, mw, mh, tl, cx, cy, 0);\n"
                 "    }\n"
                 "    while cy < ty {\n"
                 "        " + N + "_strip(map, mw, mh, tl, cx, cy + " + NY + ", 1);\n"
                 "        cy += 1;\n"
                 "    }\n"
                 "    while cy > ty {\n"
                 "        cy -= 1;\n"
                 "        " + N + "_strip(map, mw, mh, tl, cx, cy, 1);\n"
                 "    }\n"
                 "    st[1] = cx;\n"
                 "    st[2] = cy;\n"
                 "    let b: u32 = " + N + "_buf;\n"
                 "    blit_wait();\n"
                 "    layer_put(" + s + ", b, " + BW + ", " + BH + ", " + dc + ", " + fl + ", xx, yy);\n"
                 "}\n";
            t += "gpu fn " + N + "_reset() {\n    " + N + "_st[0] = 0;\n}\n";
        }
        t += "gpu fn " + N + "_off() {\n    layer_hide(" + s + ");\n}\n";
    }
    return t;
}

std::string sprite_lib(const Screen& sc) {
    const std::string S = sc.name + "_spr", W = std::to_string(sc.w), H = std::to_string(sc.h);
    const std::string SH = sc.scaled ? "5" : "4";
    // sprites behind the layer pieces; without layers the same text as before (measured programs stay the same)
    const std::string QI = sc.layers ? "(i + " + std::to_string(4 * sc.layers) + ")" : "i";
    const std::string KEY = sc.sorted ? "    " + sc.name + "_key[i] = y + h;\n" : "";
    // show or hide the frame buffer (NAME_ctl[3] bit 0, the VBL then sets HEIGHT 0)
    std::string t = "gpu fn screen_buffer(on: u32) {\n    " + sc.name + "_ctl[3] = (on & 1) ^ 1;\n}\n";
    if (!sc.sprites) {
        t += "gpu fn palette(colours: *dram u32, first: u32, n: u32) {\n"
             "    var c: *local u32 = $F00400 + ((first >> 1) << 2);\n"
             "    for k in 0..(n >> 1) {\n"
             "        c[k] = (colours[k << 1] << 16) | (colours[(k << 1) + 1] & $FFFF);\n"
             "    }\n"
             "}\n";
        return t;
    }
    // sprite() as before (16 bits) while the screen is not `scaled`: measured programs stay the same
    if (!sc.scaled)
        t += "gpu fn sprite(i: u32, img: *dram u32, w: i32, h: i32, x: i32, y: i32) {\n"
             "    var hh: i32 = h; var yy: i32 = y; var p: *dram u32 = img;\n"
             "    let pw = (w + 3) >> 2;\n"
             "    if yy < 0 { p += mul16(0 - yy, pw << 3); hh += yy; yy = 0; }\n"
             "    if yy + hh > " + H + " { hh = " + H + " - yy; }\n"
             "    if x <= 0 - w { hh = 0; }\n"
             "    if x >= " + W + " { hh = 0; }\n"
             "    if hh < 0 { hh = 0; }\n"
             "    let a: u32 = p;\n"
             "    var q: *dram u32 = " + S + ";\n"
             "    q += " + QI + " << 4;\n" + KEY +
             "    q[0] = a << 8;\n"
             "    q[2] = (pw >> 4) | $8000;\n"
             "    q[3] = (pw << 28) | (pw << 18) | $C000 | (x & $FFF);\n"
             "    q[1] = (hh << 14) | (yy << 4);\n"
             "}\n";
    else
        t += "gpu fn sprite(i: u32, img: *dram u32, w: i32, h: i32, x: i32, y: i32) {\n"
             "    sprite_put(i, img, w, h, x, y, 4, 0);\n"
             "}\n";
    // 1, 2, 4, 8 bits through the CLUT (DEPTH 0..3, INDEX = first entry / 2)
    t += "gpu fn sprite_clut(i: u32, img: *dram u32, w: i32, h: i32, x: i32, y: i32, depth: u32, base: u32) {\n"
         "    sprite_put(i, img, w, h, x, y, (depth >> 1) - (depth >> 3), base);\n"
         "}\n"
         "gpu fn sprite_put(i: u32, img: *dram u32, w: i32, h: i32, x: i32, y: i32, dc: u32, base: u32) {\n"
         "    var hh: i32 = h; var yy: i32 = y; var p: *dram u32 = img;\n"
         "    let pw = ((w << dc) + 63) >> 6;\n"
         "    var q: *dram u32 = " + S + ";\n"
         "    q += " + QI + " << " + SH + ";\n" + KEY +
         "    var ty: u32 = 0;\n";
    if (sc.scaled)
        // scaled bitmap (TYPE 1): per display line REMAINDER - 1.0, while negative + VSCALE and one source line on;
        // the line in which HEIGHT reaches 0 is still drawn (measured on hardware). Hence HEIGHT = h - 1 and
        // REMAINDER = max(VSCALE, 1.0): source line 0 shows in the first line. Cut at the top: the state after D
        // lines in closed form (k steps, k * VSCALE >= 32 D - REMAINDER).
        t += "    let sc = q[6];\n"
             "    if sc != 0 {\n"
             "        let sx: i32 = sc & 255;\n"
             "        let sy: i32 = sc >> 8;\n"
             "        var rem: i32 = 32;\n"
             "        if sy > 32 { rem = sy; }\n"
             "        hh = h - 1;\n"
             "        if yy < 0 {\n"
             "            let need: i32 = ((0 - yy) << 5) - rem;\n"
             "            var k: i32 = 0;\n"
             "            if need > 0 { k = (need + sy - 1) / sy; }\n"
             "            rem = mul16(k, sy) - need;\n"
             "            p += mul16(k, pw << 3);\n"
             "            hh -= k;\n"
             "            if hh < 0 { hh = 0 - 1; }\n"
             "            yy = 0;\n"
             "        }\n"
             "        if yy >= " + H + " { hh = 0 - 1; }\n"
             "        if x >= " + W + " { hh = 0 - 1; }\n"
             "        if x + (mul16(w, sx) >> 5) <= 0 { hh = 0 - 1; }\n"
             "        q[5] = (rem << 16) | (sy << 8) | sx;\n"
             "        ty = 1;\n"
             "    } else {\n";
    t += "    if yy < 0 { p += mul16(0 - yy, pw << 3); hh += yy; yy = 0; }\n"
         "    if yy + hh > " + H + " { hh = " + H + " - yy; }\n"
         "    if x <= 0 - w { hh = 0; }\n"
         "    if x >= " + W + " { hh = 0; }\n";
    if (sc.scaled) t += "    }\n";
    t += "    if hh < 0 { hh = 0; ty = 0; }\n"
         "    let a: u32 = p;\n"
         "    q[0] = a << 8;\n"
         "    q[2] = (pw >> 4) | $8000 | ((base >> 1) << 6);\n"
         "    q[3] = (pw << 28) | (pw << 18) | $8000 | (dc << 12) | (x & $FFF);\n"
         "    q[1] = (hh << 14) | (yy << 4) | ty;\n"
         "}\n"
         "gpu fn sprite_off(i: u32) {\n"
         "    var q: *dram u32 = " + S + ";\n"
         "    q += " + QI + " << " + SH + ";\n"
         "    q[1] = 0;\n"
         "}\n";
    if (sc.scaled)
        t += "gpu fn sprite_scale(i: u32, sx: u32, sy: u32) {\n"
             "    var q: *dram u32 = " + S + ";\n"
             "    q += " + QI + " << 5;\n"
             "    q[6] = ((sy & 255) << 8) | (sx & 255);\n"
             "}\n";
    if (sc.sorted) {
        // sorting by y. NAME_ord: [0] the valid half, then two tables with the byte offset of the template for each
        // slot of the list. sprite_sort writes the free half (layers first, fixed, then the sprites by their feet y + h,
        // ascending and stable: lower = more in front) and only then switches.
        const int L = 4 * sc.layers, N = sc.sprites, T = sc.slots();
        const std::string SL = std::to_string(sc.scaled ? 5 : 4);
        t += "gpu fn sprite_sort() {\n"
             "    let o: *dram u32 = " + sc.name + "_ord;\n"
             "    let half = o[0] ^ 1;\n"
             "    var b: u32 = 1;\n"
             "    if half != 0 { b = " + std::to_string(1 + T) + "; }\n"
             "    for i in 0.." + std::to_string(N) + " {\n"
             "        let kk: i32 = " + sc.name + "_key[i];\n"
             "        var j: u32 = i;\n"
             "        var go: u32 = 1;\n"
             "        while go != 0 {\n"
             "            go = 0;\n"
             "            if j > 0 {\n"
             "                if " + sc.name + "_kv[j - 1] > kk {\n"
             "                    " + sc.name + "_kv[j] = " + sc.name + "_kv[j - 1];\n"
             "                    " + sc.name + "_ix[j] = " + sc.name + "_ix[j - 1];\n"
             "                    j -= 1;\n"
             "                    go = 1;\n"
             "                }\n"
             "            }\n"
             "        }\n"
             "        " + sc.name + "_kv[j] = kk;\n"
             "        " + sc.name + "_ix[j] = i;\n"
             "    }\n"
             "    for k in 0.." + std::to_string(N) + " { o[b + " + std::to_string(L) + " + k] = (" + sc.name + "_ix[k] + " +
             std::to_string(L) + ") << " + SL + "; }\n"
             "    o[0] = half;\n"
             "}\n";
    }
    // CLUT (Tom $F00400, 256 entries of 16 bits); a longword writes two entries, the first in the high half
    t += "gpu fn palette(colours: *dram u32, first: u32, n: u32) {\n"
         "    var c: *local u32 = $F00400 + ((first >> 1) << 2);\n"
         "    for k in 0..(n >> 1) {\n"
         "        c[k] = (colours[k << 1] << 16) | (colours[(k << 1) + 1] & $FFFF);\n"
         "    }\n"
         "}\n";
    return t;
}
}  // namespace

// tri/quad (flat, Gouraud, texture) written in jc, lib/jc/poly.jc, built into jagcc (CMakeLists)
const char* poly_lib() {
    return
#include "jc_poly.inc"
        ;
}

// text, num, hex written in jc, lib/jc/text.jc with the font lib/jc/text_font.jc
const char* text_lib() {
    return
#include "jc_text.inc"
        ;
}
// eeprom_read, eeprom_write, eeprom_busy written in jc, lib/jc/eeprom.jc; build.cpp writes the 68000 side
const char* eeprom_lib() {
    return
#include "jc_eeprom.inc"
        ;
}
const char* text_font_lib() {
    return
#include "jc_text_font.inc"
        ;
}

// the program text without comments and without the contents of string literals ("text(" in a string calls
// nothing)
std::string code_only(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '/' && i + 1 < text.size() && text[i + 1] == '/') {
            while (i < text.size() && text[i] != '\n') ++i;
            out += '\n';
        } else if (text[i] == '"') {
            out += '"';
            for (++i; i < text.size() && text[i] != '"' && text[i] != '\n'; ++i)
                if (text[i] == '\\') ++i;
            out += '"';
        } else {
            out += text[i];
        }
    }
    return out;
}

// a call NAME( in the text (the whole identifier, not part of a longer one); pass the text through code_only first
bool calls_name(const std::string& text, const std::string& name) {
    for (size_t i = text.find(name); i != std::string::npos; i = text.find(name, i + 1)) {
        auto idc = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; };
        if (i > 0 && idc(text[i - 1])) continue;
        size_t j = i + name.size();
        if (j < text.size() && idc(text[j])) continue;
        while (j < text.size() && (text[j] == ' ' || text[j] == '\t')) ++j;
        if (j < text.size() && text[j] == '(') return true;
    }
    return false;
}

Unit parse(const std::string& file, const std::string& text, const HotMap& hot) {
    Unit u;
    u.file = file;
    std::istringstream in(text);
    std::string l;
    while (std::getline(in, l)) {
        if (!l.empty() && l.back() == '\r') l.pop_back();
        u.lines.push_back(l);
    }
    std::vector<std::string> strs;
    std::vector<Tok> toks = lex(text, &strs);
    if (!strs.empty()) {
        // every string literal as data in DRAM, four characters per longword (the first in the high byte), 0 at the end
        std::string d;
        for (size_t k = 0; k < strs.size(); ++k) {
            const std::string& s = strs[k];
            const size_t n = s.size() / 4 + 1;
            d += "data jc_str_" + std::to_string(k) + ": dram u32[" + std::to_string(n) + "] = {";
            for (size_t w = 0; w < n; ++w) {
                uint32_t v = 0;
                for (size_t b = 0; b < 4; ++b) {
                    const size_t c = w * 4 + b;
                    v |= uint32_t(c < s.size() ? static_cast<unsigned char>(s[c]) : 0) << (24 - 8 * b);
                }
                d += (w ? ", " : " ") + std::to_string(v);
            }
            d += " };\n";
        }
        std::vector<Tok> dt = lex(d);
        dt.pop_back();
        const int last = toks.back().line;
        for (Tok& tk : dt) tk.line = last;
        toks.insert(toks.end() - 1, dt.begin(), dt.end());
    }
    {
        // the 3D basics contain jobs for Jerry (start/finish); their text must be in the token stream before
        // job_prepass. The parser checks the declaration later (camera()); here only the numbers for the placeholders.
        std::vector<Tok> ct = camera_tokens(toks);
        if (!ct.empty()) toks.insert(toks.end() - 1, ct.begin(), ct.end());
    }
    const std::vector<JobSig> jobs = job_prepass(toks, hot);   // start f(...) / finish f()
    if (!jobs.empty()) {
        std::vector<Tok> d = lex(job_decl(jobs));
        d.pop_back();  // end marker
        for (Tok& t : d) t.line = jobs[0].line;
        toks.insert(toks.end() - 1, d.begin(), d.end());
    }
    Parser p(std::move(toks), hot);
    p.source_lines(int(u.lines.size()));
    p.unit(u);
    if (u.frame_fields) {
        u.lines.push_back("frame: start of a pass (reads the field counter)");
        u.lines.push_back("frame: wait for the next field");
    }
    if (!u.screens.empty() && u.screens[0].slots()) {
        // sprite() and sprite_off() in jc itself, tailored to the dimensions of the screen
        const Screen& sc = u.screens[0];
        std::string extra;   // tables for sorting (start value: the slots in order)
        if (sc.sorted) {
            const int T = sc.slots();
            extra += "data " + sc.name + "_ord: dram u32[" + std::to_string(1 + 2 * T) + "] = { 0";
            for (int h = 0; h < 2; ++h)
                for (int k = 0; k < T; ++k) extra += ", " + std::to_string(k * int(sc.slot()));
            extra += " };\n";
            extra += "data " + sc.name + "_key: dram i32[" + std::to_string(sc.sprites) + "];\n";
            extra += "data " + sc.name + "_kv: local i32[" + std::to_string(sc.sprites) + "];\n";
            extra += "data " + sc.name + "_ix: local u32[" + std::to_string(sc.sprites) + "];\n";
        }
        std::vector<Tok> ts = lex(extra + sprite_lib(sc) + (u.layers.empty() ? std::string() : layer_lib(sc, u.layers)));
        for (Tok& t : ts) t.line = 0;  // counts towards the calling line (report, frame budget)
        Unit lib;
        Parser q(std::move(ts), HotMap{});
        q.unit(lib);
        for (const Func& f : lib.funcs)
            for (const Func& g : u.funcs)
                if (g.name == f.name) throw CompileError(g.line, g.name + " is defined by the screen with sprites");
        // sprite_put is a real call (inlined it takes about 400 bytes per call), only when needed
        const std::string code = code_only(text);
        const bool put = sc.scaled || calls_name(code, "sprite_clut");
        if (!sc.scaled && calls_name(code, "sprite_scale"))
            throw CompileError(0, "sprite_scale needs a screen with `sprites N scaled`");
        // large layer functions as real calls, only when the program needs them
        std::set<std::string> calls;
        if (calls_name(code, "sprite_sort")) calls.insert("sprite_sort");
        for (const Layer& l : u.layers)
            if (calls_name(code, l.name + "_show")) {
                calls.insert("layer_put");
                calls.insert("layer_piece");
                if (l.tiles) calls.insert(l.name + "_show"), calls.insert(l.name + "_strip");
            }
        for (Data& d : lib.data) u.data.push_back(std::move(d));
        for (Func& f : lib.funcs) {
            if (f.name == "sprite_put" || calls.count(f.name)) {
                if (f.name == "sprite_put" && !put) continue;
                f.call = true;
                f.line = f.end_line = 1;
                u.funcs.push_back(std::move(f));
            } else {
                u.lib.push_back(std::move(f));
            }
        }
    }
    if (!u.sounds.empty()) {
        // play()/play_loop()/voice_off() (Tom, with _j for Jerry) and mix() as a library; without its own
        // dsp_main Jerry mixes without end
        const Sound& s = u.sounds[0];
        std::vector<Tok> ts = lex(sound_lib(s));
        for (Tok& t : ts) t.line = 0;
        Unit lib;
        Parser q(std::move(ts), HotMap{});
        q.unit(lib);
        for (const Func& f : lib.funcs)
            for (const Func& g : u.funcs)
                if (g.name == f.name) throw CompileError(g.line, g.name + " is defined by the sound " + s.name);
        for (Func& f : lib.funcs) {
            // the camera calls mix() too: only once in Jerry's RAM, the same for the music step (two calls in NAME_seq)
            if (!u.cameras.empty() && (f.name == "mix" || f.name == s.name + "_tick")) {
                f.call = true;
                f.line = f.end_line = 1;
                u.funcs.push_back(std::move(f));
            } else {
                u.lib.push_back(std::move(f));
            }
        }
    }
    if (!jobs.empty()) {
        // NAME__start/NAME__finish for Tom, jobs() for Jerry
        std::vector<Tok> ts = lex(job_lib(jobs));
        for (Tok& t : ts) t.line = 0;
        Unit lib;
        Parser q(std::move(ts), HotMap{});
        q.unit(lib);
        for (const Func& f : lib.funcs)
            for (const Func& g : u.funcs)
                if (g.name == f.name) throw CompileError(g.line, g.name + " is defined by start/finish");
        for (Func& f : lib.funcs) u.lib.push_back(std::move(f));
        for (const JobSig& j : jobs) {
            if (!j.tom) u.jobs.push_back(j.name);
            if (j.auto_) u.job_auto.push_back(j.name);
            u.job_all.push_back(j.name);
        }
    }
    {
        // built-in libraries written in jc (polygons, text, EEPROM): only when the program calls them and does not
        // define them itself. tri/quad/text/num/hex are inlined (width and depth stay numbers for the blitter spans);
        // the shared engine is made of real calls, so that fxdiv (DIVCTRL) never meets `/` and `%` of the calling
        // function.
        const std::string code = code_only(text);
        auto called = [&](const char* n) {
            for (const Func& g : u.funcs)
                if (g.name == n) return false;
            return calls_name(code, n);
        };
        auto add_lib = [&](const std::string& src, const std::string& what) {
            std::vector<Tok> ts = lex(src);
            for (Tok& tk : ts) tk.line = 0;
            Unit lib;
            Parser q(std::move(ts), HotMap{});
            q.unit(lib);
            const std::string msg = " is a name of the built-in " + what;
            for (const Func& f : lib.funcs)
                for (const Func& g : u.funcs)
                    if (g.name == f.name) throw CompileError(g.line, g.name + msg);
            for (const Rec& r : lib.recs)
                for (const Rec& s : u.recs)
                    if (s.name == r.name) throw CompileError(0, r.name + msg);
            for (Rec& r : lib.recs) u.recs.push_back(std::move(r));
            for (const Data& d : lib.data)
                for (const Data& e : u.data)
                    if (e.name == d.name) throw CompileError(e.line, e.name + msg);
            for (Data& d : lib.data) u.data.push_back(std::move(d));
            for (Func& f : lib.funcs) {
                if (f.call) {
                    f.line = f.end_line = 1;
                    u.funcs.push_back(std::move(f));
                } else {
                    u.lib.push_back(std::move(f));
                }
            }
        };
        bool want = false, flat = false, gouraud = false, tex = false;
        if (!u.cameras.empty()) {
            // 3D basics (inserted before parsing, camera_tokens); Tom draws with quad (flat)
            // look, model, floor, light: embedded, only where called (the part after //@@lib with the same placeholders)
            std::string s = camera_lib();
            s = s.substr(s.find("//@@lib"));
            s = lib_cut(s.substr(s.find('\n') + 1), {u.cameras[0].tex ? "tex" : "plain", u.cameras[0].ahead ? "ahead" : "now"});
            {
                const int fl = (u.cameras[0].tex ? 40 : 24) * u.cameras[0].faces;
                const std::string lb = std::to_string(4 * (fl + u.cameras[0].faces));
                for (size_t i = s.find("@LISTB@"); i != std::string::npos; i = s.find("@LISTB@", i)) s.replace(i, 7, lb);
            }
            for (size_t i = s.find("@N@"); i != std::string::npos; i = s.find("@N@", i)) s.replace(i, 3, u.cameras[0].name);
            for (size_t i = s.find("@OBJECTS@"); i != std::string::npos; i = s.find("@OBJECTS@", i))
                s.replace(i, 9, std::to_string(u.cameras[0].objects));
            add_lib(s, "3D camera (" + u.cameras[0].name + "_look, _model, _floor, _light, _textures)");
            if (!u.cameras[0].tex && calls_name(code, u.cameras[0].name + "_textures"))
                throw CompileError(u.cameras[0].line, u.cameras[0].name + "_textures needs the texture width in the "
                                   "declaration: `camera " + u.cameras[0].name + ": ... textures 64;`");
            want = flat = true;
            tex = u.cameras[0].tex != 0;
        }
        for (const char* n : {"tri", "quad", "tri_gouraud", "quad_gouraud", "tri_tex", "quad_tex"}) {
            const bool c = called(n);
            want |= c;
            gouraud |= c && std::string(n).find("gouraud") != std::string::npos;
            tex |= c && std::string(n).find("tex") != std::string::npos;
            flat |= c && std::string(n).find('_') == std::string::npos;
        }
        if (want) {
            std::set<std::string> on;
            if (gouraud) on.insert("gouraud");
            if (tex) on.insert("tex");
            if (gouraud || tex) on.insert("shade");
            else on.insert("flat");
            if (flat && (gouraud || tex)) on.insert("mixed");   // plain lines without the divisions
            add_lib(lib_cut(poly_lib(), on), "polygons (tri, quad)");
        }
        const bool numbers = called("num") || called("hex");
        if (called("text") || numbers) {
            std::set<std::string> on;
            if (numbers) on.insert("num");
            add_lib(lib_cut(std::string(text_font_lib()) + text_lib(), on), "text (text, num, hex)");
        }
        if (called("eeprom_read") || called("eeprom_write") || called("eeprom_busy")) {
            add_lib(eeprom_lib(), "EEPROM access (eeprom_read, eeprom_write, eeprom_busy)");
            u.uses_eeprom = true;
        }
    }
    {
        // shared overlay loader as soon as there is an overlay (saves about 90 bytes of Tom's RAM per call site)
        // Jerry copies himself, two long words per round (the images are padded to phrases)
        bool ovl[2] = {false, false};
        for (const Func& f : u.funcs)
            if (f.overlay) ovl[f.cpu == Cpu::Dsp] = true;
        for (int k = 0; k < 2; ++k) {
            if (!ovl[k]) continue;
            std::vector<Tok> lt = lex(k == 0 ? "gpu call fn jc_ovl_load(d: u32, s: u32, c: u32) { __ovl_copy(d, s, c); }\n"
                                             : "dsp call fn jc_ovl_load_j(d: u32, s: u32, c: u32) {\n"
                                               "    var q: *local u32 = d;\n    var p: *dram u32 = s;\n    var n: u32 = c;\n"
                                               "    while n != 0 {\n        let a = p[0];\n        let b = p[1];\n        p += 8;\n"
                                               "        q[0] = a;\n        q[1] = b;\n        q += 8;\n        n -= 2;\n    }\n}\n");
            for (Tok& tk : lt) tk.line = 0;
            Unit l;
            Parser q(std::move(lt), HotMap{});
            q.unit(l);
            for (Func& f : l.funcs) {
                f.line = f.end_line = 1;
                u.funcs.push_back(std::move(f));
            }
        }
    }
    if (!u.sounds.empty() || !u.jobs.empty()) {
        // without its own dsp_main Jerry works without end: mixing and jobs
        bool has = false;
        for (const Func& f : u.funcs) has |= f.cpu == Cpu::Dsp && (f.name == "dsp_main" || f.name == "main");
        if (!has) {
            std::string body = std::string(u.sounds.empty() ? "" : "mix(); ") + (u.jobs.empty() ? "" : "jobs(); ");
            std::vector<Tok> mt = lex("dsp fn dsp_main() -> u32 { while 1 == 1 { " + body + "} return 0; }");
            for (Tok& t : mt) t.line = u.sounds.empty() ? jobs[0].line : u.sounds[0].line;
            Unit m;
            Parser r(std::move(mt), HotMap{});
            r.unit(m);
            for (Func& f : m.funcs) u.funcs.push_back(std::move(f));
            u.dsp_forever = true;
        }
    }
    // test text for reports
    for (Test& t : u.tests)
        if (t.line >= 1 && size_t(t.line) <= u.lines.size()) t.text = u.lines[size_t(t.line - 1)];
    return u;
}

namespace {

// `import "path";` alone on a line (a comment behind it is allowed); returns the path or empty
std::string import_path(const std::string& l) {
    size_t i = l.find_first_not_of(" \t");
    if (i == std::string::npos || l.compare(i, 6, "import") != 0) return "";
    i = l.find_first_not_of(" \t", i + 6);
    if (i == std::string::npos || l[i] != '"' || i == l.find("import") + 6) return "";
    const size_t e = l.find('"', i + 1);
    if (e == std::string::npos) return "";
    size_t r = l.find_first_not_of(" \t", e + 1);
    if (r == std::string::npos || l[r] != ';') return "";
    r = l.find_first_not_of(" \t\r", r + 1);
    if (r != std::string::npos && l.compare(r, 2, "//") != 0) return "";
    return l.substr(i + 1, e - i - 1);
}

std::string norm_path(const std::string& base, const std::string& rel) {
    std::string p = rel;
    const bool abs = !p.empty() && (p[0] == '/' || p[0] == '\\' ||(p.size() > 1 && p[1] == ':'));
    if (!abs) {
        const size_t s = base.find_last_of("/\\");
        if (s != std::string::npos) p = base.substr(0, s + 1) + p;
    }
    for (char& c : p)
        if (c == '\\') c = '/';
    // shorten "a/./b" and "a/x/../b" so that the same file reached by two ways comes only once
    std::vector<std::string> parts;
    std::string cur;
    auto push = [&]() {
        if (cur == "..") {
            if (!parts.empty() && parts.back() != ".." && !parts.back().empty() && parts.back().back() != ':') parts.pop_back();
            else parts.push_back(cur);
        } else if (cur != "." && !(cur.empty() && !parts.empty())) {
            parts.push_back(cur);
        }
        cur.clear();
    };
    for (char c : p) {
        if (c == '/') push();
        else cur += c;
    }
    push();
    std::string out;
    for (size_t k = 0; k < parts.size(); ++k) out += (k ? "/" : "") + parts[k];
    return out;
}

void add_source(Source& out, const std::string& file, const std::string& text, ReadFn read, int depth) {
    const int fi = int(out.files.size());
    out.files.push_back(file);
    std::istringstream in(text);
    std::string l;
    int n = 0;
    while (std::getline(in, l)) {
        ++n;
        if (!l.empty() && l.back() == '\r') l.pop_back();
        const std::string imp = import_path(l);
        // Tests of included files are dropped already in the text (one line per test), so that the advisor and the report, which
        // read the text anew, do not see them either
        if (fi > 0) {
            const size_t b = l.find_first_not_of(" 	");
            if (b != std::string::npos && l.compare(b, 4, "test") == 0 && (b + 4 == l.size() || l[b + 4] == ' ' || l[b + 4] == '	')) l.clear();
        }
        if (imp.empty()) {
            out.text += l + "\n";
            out.origin.push_back({fi, n});
            continue;
        }
        const std::string path = norm_path(file, imp);
        bool seen = false;
        for (const std::string& f : out.files) seen = seen || f == path;
        if (!seen) {
            std::string t;
            if (depth > 32 || !read || !read(path, t)) {
                throw CompileError(file + ":" + std::to_string(n),
                                   depth > 32 ? "import nested too deep" : "cannot read import \"" + imp + "\" (" + path + ")");
            }
            add_source(out, path, t, read, depth + 1);
        }
        // the import line itself stays as an empty line (keeps the line mapping of the including file simple)
        out.text += "\n";
        out.origin.push_back({fi, n});
    }
}

}  // namespace

Source load_source(const std::string& file, const std::string& text, ReadFn read) {
    Source s;
    std::string f = file;
    for (char& c : f)
        if (c == '\\') c = '/';
    add_source(s, norm_path("", f), text, read, 0);
    s.files[0] = file;
    return s;
}

std::string Unit::where(int line) const {
    if (files.size() < 2 || line < 1 || size_t(line) > origin.size()) return std::to_string(line);
    const auto& o = origin[size_t(line - 1)];
    return files[size_t(o.first)] + ":" + std::to_string(o.second);
}

Unit parse(const std::string& file, const Source& src, const HotMap& hot) {
    Unit u;
    try {
        u = parse(file, src.text, hot);
    } catch (const CompileError& e) {
        if (src.files.size() > 1 && e.at.empty() && e.line >= 1 && size_t(e.line) <= src.origin.size()) {
            const auto& o = src.origin[size_t(e.line - 1)];
            throw CompileError(src.files[size_t(o.first)] + ":" + std::to_string(o.second), e.what());
        }
        throw;
    }
    u.files = src.files;
    u.origin = src.origin;
    std::vector<Test> keep;
    for (Test& t : u.tests)
        if (t.line >= 1 && size_t(t.line) <= u.origin.size() && u.origin[size_t(t.line - 1)].first == 0) keep.push_back(std::move(t));
    u.tests = std::move(keep);
    return u;
}

}  // namespace jc
