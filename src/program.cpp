#include <cstdint>
#include <cstdlib>
#include "program.h"
#include <algorithm>
#include <cstdio>
#include <functional>
#include <map>
#include <set>
#include <sstream>

namespace jc {

void Program::label(const std::string& n, bool global) {
    Line l;
    l.k = Line::K::Label;
    l.text = n;
    l.global = global;
    lines.push_back(l);
}
void Program::ins(const Ins& i, const std::string& func, int block) {
    Line l;
    l.k = Line::K::Ins;
    l.ins = i;
    l.func = func;
    l.block = block;
    lines.push_back(l);
}
void Program::op(Op o, int rs, int rd, int32_t imm) { ins(mk(o, rs, rd, imm)); }
void Program::longw(uint32_t v) {
    Line l;
    l.k = Line::K::Long;
    l.value = v;
    lines.push_back(l);
}
void Program::comment(const std::string& c) {
    Line l;
    l.k = Line::K::Comment;
    l.text = c;
    lines.push_back(l);
}
void Program::raw(const std::string& r) {
    Line l;
    l.k = Line::K::Raw;
    l.text = r;
    lines.push_back(l);
}
void Program::align4() {
    Line l;
    l.k = Line::K::Align;
    lines.push_back(l);
}
void Program::align8() {
    Line l;
    l.k = Line::K::Align;
    l.value = 8;
    lines.push_back(l);
}

void Program::assign() {
    labels.clear();
    auto place = [&](uint32_t a, int ovl) {
        for (Line& l : lines) {
            if (l.ovl != ovl) continue;
            if (l.k == Line::K::Align) a = l.value == 8 ? (a + 7) & ~7u : (a + 3) & ~3u;
            l.addr = a;
            switch (l.k) {
                case Line::K::Label: labels[l.text] = a; break;
                case Line::K::Ins: a += 2u * uint32_t(l.ins.in().words); break;
                case Line::K::Long: a += 4; break;
                default: break;
            }
        }
        return a;
    };
    end = place(org, 0);
    for (const ExtData& d : ext) labels[d.name] = d.addr;
    if (ovls.empty()) return;
    // all overlays start at the same area behind the fixed code; length rounded to phrases (blitter)
    ovl_area = (end + 7) & ~7u;
    uint32_t img = ovl_img_base, maxb = 0;
    for (Overlay& o : ovls) {
        o.bytes = (place(ovl_area, o.id) - ovl_area + 7) & ~7u;
        o.img = img;
        img += o.bytes;
        maxb = std::max(maxb, o.bytes);
        labels["jc_ovl_" + o.func] = o.img;
        labels["jc_ovlc_" + o.func] = 0x10000u | (o.bytes / 4);
        labels["jc_ovln_" + o.func] = o.bytes / 4;
        labels["jc_ovlid_" + o.func] = uint32_t(o.id);
    }
    if (img > kDramDataEnd) throw CompileError(0, "overlay images no longer fit into the DRAM data area");
    labels[std::string("jc_ovl_area") + ovl_sfx()] = ovl_area;
    if (cpu == Cpu::Gpu) labels["jc_ovl_areaw"] = ovl_area + 0x8000;  // write mirror
    end = ovl_area + maxb;
}

static std::string hex(uint32_t v) {
    char b[16];
    std::snprintf(b, sizeof b, "$%X", v);
    return b;
}

std::string ins_text(const Ins& i) {
    const OpInfo& f = i.in();
    auto r = [](int x) { return "r" + std::to_string(x); };
    std::string s = std::string(f.name) + (i.width == 2 ? "w" : i.width == 1 ? "b" : "") + "\t";
    switch (f.form) {
        case Form::RR: s += r(i.rs) + "," + r(i.rd); break;
        case Form::QR: s += "#" + std::to_string(i.imm) + "," + r(i.rd); break;
        case Form::R: s += r(i.rd); break;
        case Form::MOVEI:
            s += "#" + (i.sym.empty() ? hex(uint32_t(i.imm)) : i.sym) + "," + r(i.rd);
            break;
        case Form::PC: s += "pc," + r(i.rd); break;
        case Form::LOAD:
            s += "(" + r(i.rs) + (i.idx ? "+" + std::to_string(i.idx) : std::string()) + ")," + r(i.rd);
            break;
        case Form::STORE:
            s += r(i.rd) + ",(" + r(i.rs) + (i.idx ? "+" + std::to_string(i.idx) : std::string()) + ")";
            break;
        case Form::JUMP: s += std::string(cc_name(i.cc)) + ",(" + r(i.rs) + ")"; break;
        case Form::JR: s += std::string(cc_name(i.cc)) + "," + i.sym; break;
        case Form::NONE: s = f.name; break;
    }
    return s;
}

std::string Program::text(const Unit* u) const {
    std::ostringstream o;
    std::string fn;
    int ln = -1;
    for (const ExtData& d : ext)
        o << d.name << "\t.equ\t" << hex(d.addr) << "\t; DRAM, " << 4 * d.v.size() << " bytes\n";
    if (!ovls.empty()) {
        o << "jc_ovl_area" << ovl_sfx() << "\t.equ\t" << hex(ovl_area) << "\t; overlay area\n";
        if (cpu == Cpu::Gpu)
            o << "jc_ovl_areaw\t.equ\t" << hex(ovl_area + 0x8000) << "\t; the same via the write mirror\n";
        for (const Overlay& v : ovls)
            o << "jc_ovl_" << v.func << "\t.equ\t" << hex(v.img) << "\t; image in DRAM, " << v.bytes << " bytes\n"
              << "jc_ovlc_" << v.func << "\t.equ\t" << hex(0x10000u | (v.bytes / 4)) << "\n"
              << "jc_ovln_" << v.func << "\t.equ\t" << v.bytes / 4 << "\n"
              << "jc_ovlid_" << v.func << "\t.equ\t" << v.id << "\n";
    }
    (void)fn;
    (void)ln;
    o << body(u, 0);
    return o.str();
}

std::string Program::ovl_text(const Unit* u, int id) const {
    std::string t = body(u, id);
    for (const Overlay& v : ovls)  // pad to the phrase (the image is blitted in phrases)
        if (v.id == id) {
            uint32_t n = 0;
            for (const Line& l : lines)
                if (l.ovl == id) n += l.k == Line::K::Ins ? 2u * uint32_t(l.ins.in().words) : l.k == Line::K::Long ? 4u : 0u;
            for (; n < v.bytes; n += 2) t += "\tnop\n";
        }
    return t;
}

std::string Program::body(const Unit* u, int ovl) const {
    std::ostringstream o;
    std::string fn;
    int ln = -1;
    for (const Line& l : lines) {
        if (l.ovl != ovl) continue;
        switch (l.k) {
            case Line::K::Label: o << l.text << (l.global ? "::" : ":") << "\n"; break;
            case Line::K::Comment: o << "; " << l.text << "\n"; break;
            case Line::K::Raw: o << l.text << "\n"; break;
            case Line::K::Align: o << (l.value == 8 ? "\t.phrase\n" : "\t.long\n"); break;
            case Line::K::Long: o << "\tdc.l\t" << hex(l.value) << "\n"; break;
            case Line::K::Ins: {
                std::string t = "\t" + ins_text(l.ins);
                std::string c;
                if (!l.func.empty() && l.ins.line && (l.func != fn || l.ins.line != ln) && u &&
                    size_t(l.ins.line) <= u->lines.size()) {
                    std::string src = u->lines[size_t(l.ins.line - 1)];
                    src.erase(0, src.find_first_not_of(" \t"));
                    c = std::to_string(l.ins.line) + ": " + src;
                    fn = l.func;
                    ln = l.ins.line;
                }
                if (!l.ins.note.empty()) c += (c.empty() ? "" : "  ") + std::string("[") + l.ins.note + "]";
                if (!c.empty()) {
                    while (t.size() < 28) t += ' ';
                    t += "; " + c;
                }
                o << t << "\n";
                break;
            }
        }
    }
    return o.str();
}

// --------------------------------------------------------------------------------------------- error guards

namespace {
bool risky_first(const Ins& i) {
    const WClass c = i.in().wclass;
    return i.in().writes_rd && (c == WClass::Alu || c == WClass::Load || c == WClass::Div);
}
bool risky_second(const Ins& i) {
    return ((i.op == Op::MOVE && i.rs != i.rd) || i.op == Op::MOVEQ || i.op == Op::MOVEPC || i.op == Op::MOVEFA);
}

// Late writers. A load over the bus writes its destination late and last: a MOVEI/MOVEQ in between is lost,
// even across a jump (measured: on Tom up to 12 instructions after it, safe from 14, with a reading 68000 from 16; on Jerry
// up to 20, safe from 28, with the 68000 from 32, in between in two 16-bit halves). The same holds for the quotient.
// The scoreboard stalls only readers, so: read the destination first, then overwrite it. A DIV directly
// after loading REMAIN does no harm (measured: the deviation is explained by parity alone).
enum class Late : uint8_t { None, Bus, Guard, Remain, Div };
Late late_kind(const Ins& i) {
    if (i.op == Op::DIV) return Late::Div;
    if (i.op != Op::LOAD && i.op != Op::LOADW) return Late::None;
    if (i.remain) return Late::Remain;
    if (i.guard) return Late::Guard;  // waits behind Jerry's STORE to the outside
    return i.space != 0 ? Late::Bus : Late::None;
}
int late_window(Late k, Cpu c) {
    // Quotient after at most 18 cycles. Still search up to the next read, write or return:
    // a quotient that is never read (unused result) would otherwise be overwritten only in the next call, and
    // a DIV to this register counted as TRM bug 25 (the check in the simulator knows no time)
    if (k == Late::Div) return std::getenv("JAGC_DIVWIN20") ? 20 : 1 << 20;
    return c == Cpu::Dsp ? 32 : 16;  // with a reading 68000
}

struct Hit {
    size_t b = 0, p = 0;
    bool ret = false;
};

bool scan_late(const MFunc& f, const std::map<int, size_t>& idx, size_t b, size_t p, int left, int r, Late kind,
               std::map<size_t, int>& best, Hit& hit) {
    const Block& B = f.blocks[b];
    for (size_t q = p; q < B.seq.size(); ++q) {
        if (left-- <= 0) return false;
        const Ins& x = B.seq[q];
        if (x.reads(r)) return false;  // waits for the late write
        if (x.in().writes_rd && x.rd == r) {
            const Late xk = late_kind(x);
            if (xk == kind && kind != Late::Div) return false;  // load of the same kind: the bus keeps the order
            hit = {b, q, false};
            return true;
        }
    }
    if (B.term == Block::Term::Ret) {  // the caller sets its registers anew right away
        hit = {b, B.seq.size(), true};
        return true;
    }
    std::vector<int> succ;
    if (B.term == Block::Term::Fall || B.term == Block::Term::Cond) succ.push_back(B.next);
    if (B.term == Block::Term::Jump || B.term == Block::Term::Cond) succ.push_back(B.taken);
    for (int s : succ) {
        const size_t sb = idx.at(s);
        auto it = best.find(sb);
        if (it != best.end() && it->second >= left) continue;
        best[sb] = left;
        if (scan_late(f, idx, sb, 0, left, r, kind, best, hit)) return true;
    }
    return false;
}

void late_writes(MFunc& f) {
    std::map<int, size_t> idx;
    for (size_t i = 0; i < f.blocks.size(); ++i) idx[f.blocks[i].id] = i;
    // Jerry's protective load writes a register that the function does not use otherwise: then it does no harm
    std::set<int> used;
    for (const Block& b : f.blocks)
        for (const Ins& i : b.seq) {
            if (i.rs >= 0) used.insert(i.rs);
            if (i.rd >= 0) used.insert(i.rd);
        }
    for (int r = f.alloc_max; r >= 0; --r)
        if (!used.count(r) && !((f.keep >> r) & 1)) {
            for (Block& b : f.blocks)
                for (Ins& i : b.seq)
                    if (late_kind(i) == Late::Guard) i.rd = r;
            break;
        }
    for (int round = 0; round < 200; ++round) {
        bool fixed = false;
        for (size_t bi = 0; bi < f.blocks.size() && !fixed; ++bi) {
            for (size_t k = 0; k < f.blocks[bi].seq.size() && !fixed; ++k) {
                const Ins L = f.blocks[bi].seq[k];
                const Late kind = late_kind(L);
                if (kind == Late::None) continue;
                const int r = L.rd;
                std::map<size_t, int> best;
                Hit h;
                if (!scan_late(f, idx, bi, k + 1, late_window(kind, f.cpu), r, kind, best, h)) continue;
                Block& B = f.blocks[h.b];
                size_t jk = B.seq.size();
                for (size_t q = 0; q < B.seq.size(); ++q)
                    if (B.seq[q].is_branch()) jk = q;
                size_t p = h.p;
                if (jk < B.seq.size() && p > jk) {
                    if (h.b == bi && k > jk) {
                        // late load in the slot of the jump: move it before the jump, leave the slot empty
                        B.seq[k] = mk(Op::NOP, -1, -1);
                        B.seq.insert(B.seq.begin() + long(jk), L);
                        ++jk;
                    }
                    p = jk;  // before the jump, not between jump and slot
                }
                const size_t lb = h.b == bi ? (k < p ? k + 1 : 0) : 0;
                bool use_move = false;
                if (jk < B.seq.size() && p <= jk && B.term == Block::Term::Cond)
                    for (size_t j = 0; j < p; ++j)
                        if (B.seq[j].flags_used) {  // flags live until the jump: read before it or go without flags
                            if (j >= lb) p = j;
                            else use_move = true;
                            break;
                        }
                Ins g = use_move ? mk(Op::MOVE, r, r) : mk(Op::CMPQ, -1, r, 0);
                g.guard = true;
                g.line = L.line;
                const char* what = kind == Late::Div ? "quotient" : kind == Late::Remain ? "REMAIN load" : "late load";
                g.note = "late writer: wait for " + std::string(what) + "";
                B.seq.insert(B.seq.begin() + long(p), g);
                if (use_move && p > 0 && risky_first(B.seq[p - 1]) && B.seq[p - 1].rd == r) {
                    Ins n = mk(Op::NOP, -1, -1);
                    n.guard = true;
                    n.line = L.line;
                    B.seq.insert(B.seq.begin() + long(p), n);
                }
                f.guards.push_back("line " + std::to_string(L.line) + ": read r" + std::to_string(r) + " before " +
                                   (h.ret ? std::string("the return") : std::string("a later instruction")) +
                                   " overwrites it (" + what + ")");
                fixed = true;
            }
        }
        if (!fixed) return;
    }
    throw CompileError(f.line, "internal error: late writers cannot be resolved");
}
}  // namespace

int late_violations(const MFunc& f) {
    std::map<int, size_t> idx;
    for (size_t i = 0; i < f.blocks.size(); ++i) idx[f.blocks[i].id] = i;
    int n = 0;
    for (size_t bi = 0; bi < f.blocks.size(); ++bi)
        for (size_t k = 0; k < f.blocks[bi].seq.size(); ++k) {
            const Late kind = late_kind(f.blocks[bi].seq[k]);
            if (kind == Late::None) continue;
            std::map<size_t, int> best;
            Hit h;
            if (scan_late(f, idx, bi, k + 1, late_window(kind, f.cpu), f.blocks[bi].seq[k].rd, kind, best, h)) ++n;
        }
    return n;
}

void guard(MFunc& f) {
    // TRM bug 13: arithmetic/load/divider result in rN, directly followed by MOVE/MOVEQ to rN
    // writes wrongly. Allocation avoids this between different values; what remains is the dead value of a
    // variable that is set anew right after. Workaround: a NOP in between (1 cycle).
    std::map<int, size_t> idx;
    for (size_t i = 0; i < f.blocks.size(); ++i) idx[f.blocks[i].id] = i;
    auto note = [&](int line, const std::string& what) {
        f.guards.push_back("line " + std::to_string(line) + ": " + what);
    };
    for (size_t i = 0; i < f.blocks.size(); ++i) {
        Block& b = f.blocks[i];
        for (size_t k = 0; k + 1 < b.seq.size(); ++k) {
            const Ins& a = b.seq[k];
            const Ins& c = b.seq[k + 1];
            if (risky_first(a) && risky_second(c) && c.rd == a.rd && !c.reads(c.rd) && !a.is_branch()) {
                Ins n = mk(Op::NOP, -1, -1);
                n.guard = true;
                n.line = c.line;
                n.note = "TRM-BUG 13: two writes to r" + std::to_string(a.rd);
                note(c.line, "NOP between two writes to r" + std::to_string(a.rd) + " (TRM-BUG 13, 1 cycle)");
                b.seq.insert(b.seq.begin() + long(k + 1), n);
            }
        }
    }
    for (size_t i = 0; i < f.blocks.size(); ++i) {
        Block& b = f.blocks[i];
        if (b.seq.empty()) continue;
        const Ins last = b.seq.back();
        std::vector<int> succ;
        if (b.term == Block::Term::Fall || b.term == Block::Term::Cond) succ.push_back(b.next);
        if (b.term == Block::Term::Jump || b.term == Block::Term::Cond) succ.push_back(b.taken);
        for (int s : succ) {
            Block& t = f.blocks[idx.at(s)];
            if (t.seq.empty()) continue;
            const Ins& c = t.seq.front();
            if (risky_first(last) && risky_second(c) && c.rd == last.rd && !c.reads(c.rd)) {
                Ins n = mk(Op::NOP, -1, -1);
                n.guard = true;
                n.line = c.line;
                n.note = "TRM-BUG 13: slot writes r" + std::to_string(last.rd);
                note(c.line, "NOP at the branch target: slot and first instruction write r" + std::to_string(last.rd) +
                                 " (TRM-BUG 13, 1 cycle)");
                t.seq.insert(t.seq.begin(), n);
            }
        }
    }
    // Return with a running quotient in r0: the caller rewrites r0 right after (movei, move) and the late
    // quotient wins (TRM bug 13). Workaround: read r0 once before the target
    // (cmpq #0,r0 waits for the divider). If the DIV is in the slot, it moves before the jump.
    if (f.ret.k != Type::Void)
        for (Block& b : f.blocks) {
            if (b.term != Block::Term::Ret || b.seq.size() < 2) continue;
            size_t jk = b.seq.size();
            for (size_t k = 0; k < b.seq.size(); ++k)
                if (b.seq[k].is_branch()) jk = k;
            if (jk + 1 >= b.seq.size()) continue;
            int d = -1;
            for (size_t k = b.seq.size(); k-- > 0;) {
                const Ins& w = b.seq[k];
                if (w.in().writes_rd && w.rd == 0) {
                    if (w.op == Op::DIV) d = int(k);
                    break;
                }
                if (k != jk && w.reads(0)) break;
            }
            if (d < 0) continue;
            Ins g = mk(Op::CMPQ, -1, 0, 0);
            g.guard = true;
            g.line = b.seq[size_t(d)].line;
            g.note = "wait for the quotient before the return";
            if (size_t(d) == jk + 1) {
                Ins dv = b.seq[size_t(d)];
                b.seq[size_t(d)] = g;
                b.seq.insert(b.seq.begin() + long(jk), dv);
            } else if (b.seq[jk + 1].op == Op::NOP) {
                b.seq[jk + 1] = g;
            } else {
                b.seq.insert(b.seq.begin() + long(jk), g);
            }
            note(g.line, "cmpq #0,r0 before the return: quotient ready before the caller sets r0 again");
        }
    late_writes(f);
    // TRM bug 25: check (the workaround is set by code generation, codegen.cpp at "/")
    for (Block& b : f.blocks) {
        for (size_t k = 0; k < b.seq.size(); ++k) {
            const Ins& d = b.seq[k];
            if (d.op != Op::DIV) continue;
            for (int q : {d.rs, d.rd}) {
                for (size_t j = k; j-- > 0;) {
                    const Ins& w = b.seq[j];
                    if (w.reads(q) && j != k) break;
                    if (w.in().writes_rd && w.rd == q) {
                        if (w.op == Op::DIV)
                            throw CompileError(d.line, "internal error: DIV reads the quotient without a read access (TRM-BUG 25)");
                        break;
                    }
                }
            }
        }
    }
    // slot rules
    for (Block& b : f.blocks)
        for (size_t k = 0; k + 1 < b.seq.size(); ++k)
            if (b.seq[k].is_branch()) {
                const Ins& s = b.seq[k + 1];
                if (s.op == Op::MOVEI || s.op == Op::MOVEPC || s.is_branch())
                    throw CompileError(s.line, "internal error: forbidden instruction in the delay slot");
            }
}

// --------------------------------------------------------------------------------------------- compile a function

namespace {
std::vector<Line> to_lines(const MFunc& f) {
    std::vector<Line> out;
    Line fl;
    fl.k = Line::K::Label;
    fl.text = f.name;
    fl.global = true;
    out.push_back(fl);
    for (const Block& b : f.blocks) {
        Line bl;
        bl.k = Line::K::Label;
        bl.text = f.label(b.id);
        out.push_back(bl);
        for (const Ins& i0 : b.seq) {
            Ins i = i0;
            if (i.op == Op::CALL) {  // movei #g,r29; move pc,r30; jump T,(r29); addqt #6,r30
                Ins a = mk(Op::MOVEI, -1, kCallReg);
                a.sym = i.sym;
                a.note = "call " + i.sym + "";
                Ins pc = mk(Op::MOVEPC, -1, kRet);
                Ins j = mk(Op::JUMP, kCallReg, -1);
                j.cc = cc::T;
                Ins s = mk(Op::ADDQT, -1, kRet, 6);
                for (Ins* x : {&a, &pc, &j, &s}) {
                    x->line = i.line;
                    Line l;
                    l.k = Line::K::Ins;
                    l.ins = *x;
                    l.func = f.name;
                    l.block = b.id;
                    out.push_back(l);
                }
                continue;
            }
            if (i.op == Op::MOVEI && i.target >= 0) i.sym = f.label(i.target);
            Line l;
            l.k = Line::K::Ins;
            l.ins = i;
            l.func = f.name;
            l.block = b.id;
            out.push_back(l);
        }
    }
    if (f.spill_local > 0) {
        // storage in local RAM directly behind the function
        Line al;
        al.k = Line::K::Align;
        out.push_back(al);
        for (int s = 0; s < f.spill_local; ++s) {
            Line sl;
            sl.k = Line::K::Label;
            sl.text = f.name + "_sp" + std::to_string(s);
            out.push_back(sl);
            Line lv;
            lv.k = Line::K::Long;
            out.push_back(lv);
        }
    }
    return out;
}
}  // namespace

// registers a function overwrites (for callers); unknown: all
namespace {
std::map<std::string, int>& bank_base_map() {
    static std::map<std::string, int> m;
    return m;
}

std::map<std::string, uint32_t>& clobber_map() {
    static std::map<std::string, uint32_t> m;
    return m;
}
uint32_t clobber_of(const MFunc& f) {
    uint32_t m = (1u << kCallReg) | (1u << kRet);
    for (const Block& b : f.blocks)
        for (const Ins& i : b.seq) {
            if (i.op == Op::CALL) m |= uint32_t(i.imm);
            else if (i.in().writes_rd && i.rd >= 0 && i.rd < 32) m |= 1u << i.rd;
        }
    return m;
}
}  // namespace

uint32_t call_clobber(const std::string& name) {
    auto it = clobber_map().find(name);
    return it == clobber_map().end() ? kClobberAll : it->second;
}

void settle_calls(const Unit& u, std::vector<Compiled>& fs) {
    std::map<std::string, size_t> at;
    for (size_t k = 0; k < fs.size(); ++k) at[fs[k].src->name] = k;
    // cycles over real calls: no stack, so an error
    std::map<std::string, int> state;
    std::function<void(const std::string&)> dfs = [&](const std::string& n) {
        state[n] = 1;
        for (const std::string& g : fs[at.at(n)].mf.calls) {
            if (state[g] == 1) throw CompileError(fs[at.at(g)].src->line, "recursive call via " + n + " -> " + g + ": no stack on JRISC");
            if (!state[g]) dfs(g);
        }
        state[n] = 2;
    };
    for (const Compiled& c : fs)
        if (!state[c.src->name]) dfs(c.src->name);
    // an overlay that loads another one through a resident function would return into foreign code
    std::map<std::string, std::string> loads;   // function -> overlay it calls (also indirectly)
    std::function<std::string(const std::string&)> overlay_below = [&](const std::string& n) -> std::string {
        if (auto it = loads.find(n); it != loads.end()) return it->second;
        std::string r;
        for (const std::string& g : fs[at.at(n)].mf.calls) {
            r = fs[at.at(g)].src->overlay ? g : overlay_below(g);
            if (!r.empty()) break;
        }
        return loads[n] = r;
    };
    for (const Compiled& c : fs)
        if (c.src->overlay)
            if (const std::string o = overlay_below(c.src->name); !o.empty())
                throw CompileError(c.src->line, c.src->name + ": an overlay cannot call " + o +
                                                    " through another function: both live in the same area. Call it "
                                                    "from main or a call fn");
    for (const Compiled& c : fs) bank_base_map().erase(c.src->name);
    for (int round = 0; round < 12; ++round) {
        for (const Compiled& c : fs) clobber_map()[c.src->name] = clobber_of(c.mf);
        // Space in the other bank: a caller starts behind all spaces of its callees (leaves at the bottom: their body
        // runs at least as often as the call site; with k = 3/3 one order gives 4435.88 against 4722.92 the other way round)
        std::map<std::string, int> want;
        for (bool ch = true; ch;) {
            ch = false;
            for (const Compiled& c : fs) {
                if (!c.mf.bank_spill) continue;
                for (const std::string& g : c.mf.calls) {
                    const auto gi = std::find_if(fs.begin(), fs.end(), [&](const Compiled& x) { return x.src->name == g; });
                    const int top = want[g] + (gi != fs.end() && gi->mf.bank_spill ? gi->mf.spill_slots : 0);
                    if (want[c.src->name] < top) {
                        want[c.src->name] = top;
                        ch = true;
                    }
                }
            }
        }
        bool again = false;
        for (Compiled& c : fs) {
            bool stale = want[c.src->name] != c.mf.bank_base;
            bank_base_map()[c.src->name] = want[c.src->name];
            for (const Block& b : c.mf.blocks)
                for (const Ins& i : b.seq)
                    if (i.op == Op::CALL && uint32_t(i.imm) != call_clobber(i.sym)) stale = true;
            if (!stale) continue;
            Compiled n = compile_func(u, *c.src, c.opts);
            c.mf = std::move(n.mf);
            c.lines = std::move(n.lines);
            again = true;
        }
        if (!again) break;
    }
    for (const Compiled& c : fs) clobber_map()[c.src->name] = clobber_of(c.mf);
    for (const Compiled& c : fs)
        for (const Block& b : c.mf.blocks)
            for (const Ins& i : b.seq)
                if (i.op == Op::CALL && (uint32_t(i.imm) & call_clobber(i.sym)) != call_clobber(i.sym))
                    throw CompileError(c.src->line, c.src->name + ": register mask for " + i.sym + " does not converge");
}

Compiled compile_func(const Unit& u, const Func& f, const CompileOpts& base) {
    Compiled c;
    c.src = &f;
    c.opts = base;
    for (int attempt = 0; attempt < 20; ++attempt) {
        MFunc mf = codegen(u, f, c.opts);
        // Moving out to the other bank only without an interrupt handler on this core (otherwise the main code runs in
        // bank 1 and the handlers in bank 0)
        for (const Func& g : u.funcs)
            if (g.cpu == f.cpu && g.irq >= 0) mf.bank_spill = false;
        if (const char* e = std::getenv("JC_SPILL"); e && std::string(e) == "ram") mf.bank_spill = false;  // check helper
        if (c.opts.no_bank) mf.bank_spill = false;
        if (c.opts.regs) {   // more registers only without real calls (they use r29/r30) and without a measurement frame
            if (!mf.calls.empty()) throw CompileError(f.line, "--regs: " + f.name + " calls functions (r29/r30)");
            mf.alloc_max = c.opts.regs - 1;
        }
        mf.keep = c.opts.keep;
        if (mf.alloc_max >= 30) mf.keep |= 1u << 30;   // r30 = return address (--regs 31/32: r29 and r31 as well)   // --keep: registers of the surrounding program (e.g. r26 frame buffer)
        mf.bank_const = c.opts.bank_const;
        // Caller and callees share the other bank in separate areas (settle_calls fixes the
        // starts); base registers r14/r15 do not survive a call
        if (auto it = bank_base_map().find(f.name); it != bank_base_map().end()) mf.bank_base = it->second;
        if (!mf.calls.empty() && c.opts.index) {
            c.opts.index = false;
            ++c.retries;
            continue;
        }
        layout_blocks(mf, c.opts);
        schedule(mf, c.opts);
        std::string why;
        if (!regalloc(mf, why)) {
            // try fewer held values before giving up.
            if (c.opts.cse) {  // held subexpressions live longer
                c.opts.cse = false;
                ++c.retries;
                continue;
            }
            if (c.opts.hoist) {
                c.opts.hoist = false;
                ++c.retries;
                continue;
            }
            if (c.opts.jump_reg) {
                c.opts.jump_reg = false;
                ++c.retries;
                continue;
            }
            if (c.opts.induce) {  // every running pointer lives across the whole loop
                c.opts.induce = false;
                ++c.retries;
                continue;
            }
            if (c.opts.schedule) {  // the scheduler hoists loads and lengthens lifetimes
                c.opts.schedule = false;
                ++c.retries;
                continue;
            }
            throw CompileError(f.line, f.name + ": " + why);
        }
        guard(mf);
        std::vector<Line> lines = to_lines(mf);
        Program p;
        p.lines = lines;
        p.assign();
        std::vector<int> far;
        for (const Line& l : p.lines) {
            if (l.k != Line::K::Ins || l.ins.op != Op::JR) continue;
            const int64_t off = (int64_t(p.labels.at(l.ins.sym)) - int64_t(l.addr + 2)) / 2;
            if (off < -16 || off > 15) far.push_back(l.block);  // 16 words back, 15 forward
        }
        if (!far.empty()) {
            for (int b : far)
                if (std::find(c.opts.far.begin(), c.opts.far.end(), b) == c.opts.far.end()) c.opts.far.push_back(b);
            ++c.retries;
            continue;
        }
        c.mf = std::move(mf);
        c.lines = std::move(lines);
        return c;
    }
    throw CompileError(f.line, f.name + ": layout does not reach a fixed form");
}

void append(Program& p, const Compiled& c) {
    for (const Line& l : c.lines) p.lines.push_back(l);
}

uint32_t dram_end(const Program& p) {
    uint32_t a = kDramData;
    for (const ExtData& d : p.ext) a = std::max(a, (d.addr + 4u * uint32_t(d.v.size()) + 7u) & ~7u);
    return a;
}

void append_overlays(Program& p, const std::vector<Compiled>& fs, Cpu cpu, uint32_t after) {
    bool any = false;
    for (const Compiled& c : fs) any |= c.src->cpu == cpu && c.src->overlay;
    if (!any) return;
    p.comment("overlays: loaded overlay, 0 = none");
    p.align4();
    p.label(std::string("jc_ovl_cur") + p.ovl_sfx());
    p.longw(0);
    p.ovl_img_base = (after + 7) & ~7u;
    for (const Compiled& c : fs) {
        if (c.src->cpu != cpu || !c.src->overlay) continue;
        Overlay o;
        o.func = c.src->name;
        o.id = int(p.ovls.size()) + 1;
        p.ovls.push_back(o);
        p.comment("overlay " + std::to_string(o.id) + ": jc function " + c.src->name);
        for (Line l : c.lines) {
            l.ovl = o.id;
            p.lines.push_back(l);
        }
    }
}

void append_data(Program& p, const Unit& u, Cpu cpu) {
    (void)cpu;
    uint32_t a = kDramData;
    for (const Data& d : u.data) {
        if (d.space != Space::Dram || d.ext) continue;   // extern: the address comes from the assembler program
        ExtData e;
        e.name = d.name;
        e.addr = a;
        for (int k = 0; k < d.count; ++k) e.v.push_back(k < int(d.init.size()) ? uint32_t(d.init[size_t(k)]) : 0);
        a = (a + 4u * uint32_t(d.count) + 7u) & ~7u;  // phrase boundary
        if (a > kDramDataEnd) throw CompileError(d.line, "DRAM data too large (free $100000-$17FFFF)");
        p.ext.push_back(std::move(e));
    }
    bool any = false;
    for (const Data& d : u.data) any |= d.space == Space::Local && !d.ext;
    if (!any) return;
    p.comment("data (local RAM, longwords only)");
    p.align4();
    for (const Data& d : u.data) {
        if (d.space != Space::Local || d.ext) continue;
        p.align8();  // phrase boundary: destination and source of the blitter
        p.label(d.name, true);
        for (int k = 0; k < d.count; ++k) p.longw(k < int(d.init.size()) ? uint32_t(d.init[size_t(k)]) : 0);
    }
}

}  // namespace jc

namespace jc {

uint32_t code_bytes(const Compiled& c) {
    uint32_t n = 0;
    for (const Line& l : c.lines) {
        if (l.k == Line::K::Ins) n += 2u * uint32_t(l.ins.in().words);
        else if (l.k == Line::K::Long) n += 4;
    }
    return n;
}

bool fit_budget(std::vector<Compiled>& fs, Cpu cpu, uint32_t budget, std::string& report) {
    auto total = [&] {
        uint32_t t = 0;
        for (const Compiled& c : fs)
            if (c.src->cpu == cpu) t += code_bytes(c);
        return t;
    };
    char b[200];
    for (int round = 0; round < 1000 && total() > budget; ++round) {
        // swap with the fewest extra cycles per saved byte
        int bf = -1, ba = -1;
        double best = 0;
        for (size_t k = 0; k < fs.size(); ++k) {
            const Compiled& c = fs[k];
            if (c.src->cpu != cpu) continue;
            const uint32_t now = code_bytes(c);
            double cyc = -1;
            for (const auto& a : c.alts)
                if (a.name == c.variant) cyc = a.cycles;
            for (size_t j = 0; j < c.alts.size(); ++j) {
                const auto& a = c.alts[j];
                if (a.bytes >= now) continue;
                const double extra = cyc < 0 ? 0 : std::max(0.0, a.cycles - cyc);
                const double per = extra / double(now - a.bytes);
                if (bf < 0 || per < best) {
                    bf = int(k);
                    ba = int(j);
                    best = per;
                }
            }
        }
        if (bf < 0) {
            std::snprintf(b, sizeof b, "size budget of %u bytes not reachable: the smallest variants take %u bytes\n",
                          unsigned(budget), unsigned(total()));
            report += b;
            return false;
        }
        Compiled& c = fs[size_t(bf)];
        const auto a = c.alts[size_t(ba)];
        std::snprintf(b, sizeof b, "%s: %s -> %s, %u -> %u bytes, %+.2f cycles per call of the test lines\n",
                      c.src->name.c_str(), c.variant.c_str(), a.name.c_str(), unsigned(code_bytes(c)),
                      unsigned(a.bytes), best * double(code_bytes(c) - a.bytes));
        report += b;
        c.lines = a.lines;
        c.mf = a.mf;
        c.opts = a.opts;
        c.variant = a.name;
        c.why = "size budget";
    }
    return total() <= budget;
}

}  // namespace jc
