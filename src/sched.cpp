// Block layout and instruction scheduling. The scheduler orders each basic block so that the timing model (timing.h) gives
// the fewest clocks, and fills the delay slot with an instruction of the block ("always fill the delay slot").
#include <cstdint>
#include <algorithm>
#include <functional>
#include <map>
#include <set>
#include "mfunc.h"
#include "timing.h"

namespace jc {

namespace {

void refresh_flagdef(Block& b) {
    b.flagdef = -1;
    for (size_t i = 0; i < b.ins.size(); ++i)
        if (b.ins[i].flags_used) b.flagdef = int(i);
}

// Shift folding: shlq #a,r ... shlq #b,r (nothing touching r in between, flags of the first unused) -> shlq #(a+b),r.
// 1 clock per shift (constant shift: 1.00). Likewise shrq and sharq, total at most 32.
void fold_shifts(MFunc& f) {
    for (Block& b : f.blocks) {
        bool changed = false;
        for (size_t i = 0; i < b.ins.size(); ++i) {
            Ins& a = b.ins[i];
            if ((a.op != Op::SHLQ && a.op != Op::SHRQ && a.op != Op::SHARQ) || a.flags_used || a.guard) continue;
            for (size_t j = i + 1; j < b.ins.size(); ++j) {
                Ins& c = b.ins[j];
                if (!c.reads(a.rd) && !c.writes(a.rd)) continue;
                if (c.op == a.op && c.rd == a.rd && !c.guard && a.imm + c.imm <= 32) {
                    c.imm += a.imm;
                    b.ins.erase(b.ins.begin() + std::ptrdiff_t(i));
                    --i;
                    changed = true;
                }
                break;
            }
        }
        if (changed) refresh_flagdef(b);
    }
}

// Remove instructions without effect: the destination is a virtual register that is never read.
void dead_code(MFunc& f) {
    fold_shifts(f);
    for (bool changed = true; changed;) {
        changed = false;
        std::map<int, int> reads;
        for (const Block& b : f.blocks) {
            for (const Ins& i : b.ins) {
                int rr[3];
                const int n = i.nreads(rr);
                for (int k = 0; k < n; ++k) ++reads[rr[k]];
            }
            if (b.jreg >= 0) ++reads[b.jreg];
        }
        for (Block& b : f.blocks) {
            const size_t before = b.ins.size();
            b.ins.erase(std::remove_if(b.ins.begin(), b.ins.end(),
                                       [&](const Ins& i) {
                                           return i.in().writes_rd && i.rd >= kVirt && !reads.count(i.rd) &&
                                                  !i.flags_used && i.op != Op::STORE && !i.guard &&
                                                  !(i.space == 2 && (i.op == Op::LOAD || i.op == Op::LOADW));
                                       }),
                        b.ins.end());
            if (b.ins.size() != before) {
                changed = true;
                refresh_flagdef(b);
            }
        }
    }
}

void retarget(MFunc& f, int from, int to) {
    for (Block& b : f.blocks) {
        if (b.taken == from) b.taken = to;
        if (b.next == from) b.next = to;
        for (Ins& i : b.ins)
            if (i.target == from) i.target = to;
    }
}

}  // namespace

void layout_blocks(MFunc& f, const CompileOpts& o) {
    // 1. Skip empty forwarding blocks.
    for (bool changed = true; changed;) {
        changed = false;
        for (size_t i = 1; i < f.blocks.size(); ++i) {
            Block& b = f.blocks[i];
            if (!b.ins.empty()) continue;
            int to = -1;
            if (b.term == Block::Term::Fall) to = b.next;
            else if (b.term == Block::Term::Jump) to = b.taken;
            if (to < 0 || to == b.id) continue;
            const int id = b.id;
            retarget(f, id, to);
            f.blocks.erase(f.blocks.begin() + long(i));
            changed = true;
            break;
        }
    }
    // 2. Remove unreachable blocks.
    std::set<int> seen;
    std::vector<int> work{f.blocks.front().id};
    while (!work.empty()) {
        const int id = work.back();
        work.pop_back();
        if (!seen.insert(id).second) continue;
        const Block& b = f.blk(id);
        if (b.term == Block::Term::Fall || b.term == Block::Term::Cond) work.push_back(b.next);
        if (b.term == Block::Term::Jump || b.term == Block::Term::Cond) work.push_back(b.taken);
    }
    f.blocks.erase(std::remove_if(f.blocks.begin(), f.blocks.end(), [&](const Block& b) { return !seen.count(b.id); }),
                   f.blocks.end());
    // Loop addresses of unreachable blocks go away with dead_code (MOVEI without a reader).
    for (Block& b : f.blocks)
        for (Ins& i : b.ins)
            if (i.target >= 0 && !seen.count(i.target)) i.rd = i.rd;  // stays; no readers -> dead_code
    // 2b. Chain straight on: A goes to B unconditionally, and B has only A as predecessor (e.g. behind an
    // embedded function). One block instead of two: the scheduler sees across the boundary, no jump.
    for (bool changed = true; changed;) {
        changed = false;
        std::map<int, int> preds;
        std::set<int> addr_taken;
        for (const Block& b : f.blocks) {
            if (b.term == Block::Term::Fall || b.term == Block::Term::Cond) ++preds[b.next];
            if (b.term == Block::Term::Jump || b.term == Block::Term::Cond) ++preds[b.taken];
            for (const Ins& i : b.ins)
                if (i.target >= 0) addr_taken.insert(i.target);
        }
        for (size_t i = 0; i < f.blocks.size() && !changed; ++i) {
            Block& a = f.blocks[i];
            if (a.jreg >= 0) continue;
            int to = -1;
            if (a.term == Block::Term::Fall) to = a.next;
            else if (a.term == Block::Term::Jump) to = a.taken;
            if (to < 0 || to == a.id || to == f.blocks.front().id || preds[to] != 1 || addr_taken.count(to)) continue;
            const int bi = f.index_of(to);
            if (bi < 0) continue;
            Block b = f.blocks[size_t(bi)];
            const int off = int(a.ins.size());
            a.ins.insert(a.ins.end(), b.ins.begin(), b.ins.end());
            a.term = b.term;
            a.cc = b.cc;
            a.taken = b.taken;
            a.next = b.next;
            a.jreg = b.jreg;
            a.loop_latch = b.loop_latch;
            a.flagdef = b.flagdef >= 0 ? off + b.flagdef : -1;
            a.depth = std::max(a.depth, b.depth);
            f.blocks.erase(f.blocks.begin() + bi);
            changed = true;
        }
    }
    // 3. Jump forms according to the order.
    int next_id = 0;
    for (const Block& b : f.blocks) next_id = std::max(next_id, b.id + 1);
    for (size_t i = 0; i < f.blocks.size(); ++i) {
        Block& b = f.blocks[i];
        const int n = i + 1 < f.blocks.size() ? f.blocks[i + 1].id : -1;
        if (b.term == Block::Term::Fall && b.next != n) {
            b.term = Block::Term::Jump;
            b.taken = b.next;
        } else if (b.term == Block::Term::Jump && b.taken == n && b.jreg < 0) {
            b.term = Block::Term::Fall;
            b.next = n;
        } else if (b.term == Block::Term::Cond && b.next != n) {
            if (b.taken == n && cc_invert(b.cc) >= 0) {
                b.cc = cc_invert(b.cc);
                std::swap(b.taken, b.next);
                b.jreg = -1;  // the register address pointed to the old target
                b.loop_latch = false;
            } else {
                Block j;
                j.id = next_id++;
                j.term = Block::Term::Jump;
                j.taken = b.next;
                j.depth = b.depth;
                j.line = b.line;
                b.next = j.id;
                f.blocks.insert(f.blocks.begin() + long(i) + 1, std::move(j));
            }
        }
    }
    // 4. Jumps that do not fit in jr (16 words back, 15 forward): address into a register.
    for (int id : o.far) {
        if (f.index_of(id) < 0) continue;
        Block& b = f.blk(id);
        if (b.jreg >= 0 || (b.term != Block::Term::Jump && b.term != Block::Term::Cond)) continue;
        const int r = f.nvregs++;
        Ins m = mk(Op::MOVEI, -1, r);
        m.target = b.taken;
        m.line = b.line;
        m.note = "branch target out of jr range";
        b.ins.insert(b.ins.begin(), m);
        b.jreg = r;
        refresh_flagdef(b);
    }
    dead_code(f);
}

namespace {

int latency(const Ins& i) {
    if ((i.op == Op::LOAD || i.op == Op::LOADW) && i.space != 0) return 16;  // Tom; Jerry 28
    switch (i.in().wclass) {
        case WClass::Div: return 17;
        case WClass::MoveQ: return 1;
        case WClass::None: return 1;
        default: return 2;
    }
}

Ins branch_of(const MFunc& f, const Block& b) {
    Ins j;
    j.line = b.line;
    if (b.term == Block::Term::Ret) {
        j.op = Op::JUMP;
        j.cc = cc::T;
        j.rs = kRet;
        j.note = "return";
        return j;
    }
    j.cc = b.term == Block::Term::Cond ? b.cc : cc::T;
    if (b.jreg >= 0) {
        j.op = Op::JUMP;
        j.rs = b.jreg;
    } else {
        j.op = Op::JR;
        j.sym = f.label(b.taken);
    }
    j.target = b.taken;
    return j;
}

bool slot_ok(const Ins& i) {
    // TRM "Illegal Instruction Combinations": no MOVEI, no jump, no MOVE PC in the slot.
    return i.op != Op::MOVEI && i.op != Op::MOVEPC && i.op != Op::CALL && !i.is_branch();
}

// Instructions on the MAC accumulator: their mutual order stays
bool is_mac(const Ins& i) { return i.op == Op::IMULTN || i.op == Op::IMACN || i.op == Op::RESMAC; }

// Dependency through register or memory (without flags)
bool data_dep(const Ins& I, const Ins& J) {
    if (I.op == Op::CALL || J.op == Op::CALL) return true;  // barrier
    if (is_mac(I) && is_mac(J)) return true;
    if (J.remain || (I.remain && J.op == Op::DIV)) return true;  // REMAIN is valid only after the quotient
    // REMAIN belongs to the last div before it: divs stay in program order (the scheduler moved the div of
    // a / b between the div of a % b and the read of REMAIN; on hardware the remainder of the running div came back)
    if (I.op == Op::DIV && J.op == Op::DIV) return true;
    int jr[3], ir[3];
    const int nj = J.nreads(jr), ni = I.nreads(ir);
    if (I.in().writes_rd) {
        for (int k = 0; k < nj; ++k)
            if (jr[k] == I.rd) return true;
        if (J.in().writes_rd && J.rd == I.rd) return true;
    }
    if (J.in().writes_rd)
        for (int k = 0; k < ni; ++k)
            if (ir[k] == J.rd) return true;
    const bool im = I.op == Op::LOAD || I.op == Op::STORE, jm = J.op == Op::LOAD || J.op == Op::STORE;
    return im && jm && (I.op == Op::STORE || J.op == Op::STORE);
}

struct Dag {
    std::vector<std::vector<int>> succ;
    std::vector<int> npred;
    std::vector<int> height;
};

Dag build_dag(const std::vector<Ins>& v, bool mem_order = false) {
    const int n = int(v.size());
    Dag d;
    d.succ.assign(size_t(n), {});
    d.npred.assign(size_t(n), 0);
    auto edge = [&](int a, int b) {
        auto& s = d.succ[size_t(a)];
        if (std::find(s.begin(), s.end(), b) == s.end()) {
            s.push_back(b);
            ++d.npred[size_t(b)];
        }
    };
    for (int j = 0; j < n; ++j) {
        const Ins& J = v[size_t(j)];
        int jr[3];
        const int nj = J.nreads(jr);
        const bool jmem = J.op == Op::LOAD || J.op == Op::STORE;
        for (int i = 0; i < j; ++i) {
            const Ins& I = v[size_t(i)];
            int ir[3];
            const int ni = I.nreads(ir);
            bool dep = false;
            if (I.in().writes_rd) {
                for (int k = 0; k < nj; ++k) dep |= jr[k] == I.rd;           // RAW
                dep |= J.in().writes_rd && J.rd == I.rd;                       // WAW
            }
            if (J.in().writes_rd)
                for (int k = 0; k < ni; ++k) dep |= ir[k] == J.rd;            // WAR
            const bool imem = I.op == Op::LOAD || I.op == Op::STORE;
            if (imem && jmem && (I.op == Op::STORE || J.op == Op::STORE)) dep = true;  // memory (conservative)
            if (imem && jmem && mem_order) dep = true;  // also loads among themselves (device registers) stay in order
            if (J.flags_used && I.in().flags_out) dep = true;                  // Flags: producer last
            if (I.flags_used && J.in().flags_out) dep = true;
            if (J.is_branch()) dep = true;
            if (is_mac(I) && is_mac(J)) dep = true;                           // accumulator
            if (J.remain || (I.remain && J.op == Op::DIV)) dep = true;         // REMAIN
            if (I.op == Op::DIV && J.op == Op::DIV) dep = true;               // divs in order
            if (I.op == Op::CALL || J.op == Op::CALL) dep = true;             // a call is a barrier
            if (dep) edge(i, j);
        }
    }
    // The chain imultn, imacn..., resmac stays unbroken (TRM): all operands of the later links
    // are produced before the imultn, then the scheduler glues the links together (Ins::glue).
    for (int m = 0; m < n; ++m) {
        if (v[size_t(m)].op != Op::IMULTN) continue;
        for (int j = m + 1; j < n && (v[size_t(j)].op == Op::IMACN || v[size_t(j)].op == Op::RESMAC); ++j)
            for (int i = 0; i < m; ++i)
                if (!is_mac(v[size_t(i)]) && std::find(d.succ[size_t(i)].begin(), d.succ[size_t(i)].end(), j) !=
                                                 d.succ[size_t(i)].end())
                    edge(i, m);
    }
    d.height.assign(size_t(n), 0);
    for (int i = n - 1; i >= 0; --i) {
        int h = 0;
        for (int s : d.succ[size_t(i)]) h = std::max(h, d.height[size_t(s)]);
        d.height[size_t(i)] = h + latency(v[size_t(i)]);
    }
    return d;
}

// List scheduling: always the instruction that can be emitted earliest; on a tie the one with the longest path.
std::vector<int> list_schedule(const std::vector<Ins>& v, const Dag& d, int skip, bool dsp) {
    const int n = int(v.size());
    std::vector<int> np = d.npred;
    if (skip >= 0)
        for (int s : d.succ[size_t(skip)]) --np[size_t(s)];
    std::vector<bool> done(size_t(n), false);
    if (skip >= 0) done[size_t(skip)] = true;
    std::vector<int> out;
    struct Plan { Plan() { g_planning = true; } ~Plan() { g_planning = false; } } plan;
    TState st;
    st.dsp = dsp;
    bool relax = false;
    int forced = -1;  // Partner of a glued instruction (a load directly after Jerry's STORE)
    for (;;) {
        int best = -1;
        int64_t bt = 0;
        for (int i = 0; i < n; ++i) {
            if (done[size_t(i)] || np[size_t(i)] != 0) continue;
            if (forced >= 0 && i != forced) continue;
            // A glued instruction only when its partner can follow immediately (all other predecessors of the partner
            // are done); otherwise e.g. the movei of the guard address slipped between Jerry's STORE and the load
            if (!relax && v[size_t(i)].glue && i + 1 < n && !done[size_t(i + 1)]) {
                int own = 0;
                for (int s2 : d.succ[size_t(i)]) own += s2 == i + 1;
                if (np[size_t(i + 1)] - own > 0) continue;
            }
            const int64_t t = st.probe(v[size_t(i)]).at;
            if (best < 0 || t < bt || (t == bt && d.height[size_t(i)] > d.height[size_t(best)])) {
                best = i;
                bt = t;
            }
        }
        if (best < 0 && forced >= 0) {
            forced = -1;
            continue;
        }
        if (best < 0 && !relax) {   // The partner itself depends on the glued instruction: drop the rule rather than lose instructions
            bool left = false;
            for (int i = 0; i < n; ++i) left = left || !done[size_t(i)];
            if (left) {
                relax = true;
                continue;
            }
        }
        if (best < 0) break;
        relax = false;
        done[size_t(best)] = true;
        out.push_back(best);
        forced = v[size_t(best)].glue && best + 1 < n ? best + 1 : -1;
        st.commit(v[size_t(best)], v[size_t(best)].is_branch());
        for (int s : d.succ[size_t(best)]) --np[size_t(s)];
    }
    return out;
}

int64_t cost(const std::vector<Ins>& seq, bool self_loop, bool taken, bool dsp) {
    struct Plan { Plan() { g_planning = true; } ~Plan() { g_planning = false; } } plan;
    TState st;
    st.dsp = dsp;
    for (const Ins& i : seq) st.commit(i, i.is_branch() && taken);
    if (!self_loop) return (st.next() + kC / 2) / kC;
    const int64_t one = st.next();
    for (const Ins& i : seq) st.commit(i, i.is_branch() && taken);
    return (st.next() - one + kC / 2) / kC;  // settled run, clocks
}

}  // namespace

// Straight block from a foreign assembler, without jumps (assembler optimizer). Memory accesses stay in mutual
// order (mem_order), flags go to the last producer via Ins::flags_used (set by the caller).
std::vector<int> sched_block(const std::vector<Ins>& v, bool dsp, bool mem_order) {
    const Dag d = build_dag(v, mem_order);
    return list_schedule(v, d, -1, dsp);
}

int64_t block_cost(const std::vector<Ins>& v, bool dsp) {
    struct Plan { Plan() { g_planning = true; } ~Plan() { g_planning = false; } } plan;
    TState st;
    st.dsp = dsp;
    for (const Ins& i : v) st.commit(i, false);
    return st.next();
}

void schedule(MFunc& f, const CompileOpts& o) {
    for (Block& b : f.blocks) {
        const bool has_branch = b.term != Block::Term::Fall;
        std::vector<Ins> v = b.ins;
        if (has_branch) v.push_back(branch_of(f, b));
        const bool self_loop = b.term == Block::Term::Cond && b.taken == b.id;
        const bool taken = b.term != Block::Term::Cond || b.loop_latch;
        if (!o.schedule) {
            b.seq = v;
            if (has_branch) b.seq.push_back(mk(Op::NOP, -1, -1));
            b.sched_cycles = int(cost(b.seq, self_loop, taken, f.cpu == Cpu::Dsp));
            continue;
        }
        const Dag d = build_dag(v);
        const int br = has_branch ? int(v.size()) - 1 : -1;
        std::vector<int> cands{-1};
        if (has_branch) {
            for (int i = 0; i < br; ++i) {
                // Sink: nothing in the block depends on the result. A pure flags edge to the flag producer does not
                // count: in the slot the instruction writes its flags only after the jump.
                bool sink = true;
                for (int s : d.succ[size_t(i)]) {
                    if (s == br) continue;
                    if (v[size_t(s)].flags_used && !data_dep(v[size_t(i)], v[size_t(s)])) continue;
                    sink = false;
                }
                if (!sink || !slot_ok(v[size_t(i)]) || v[size_t(i)].flags_used) continue;
                if (v[size_t(i)].glue || (i > 0 && v[size_t(i - 1)].glue)) continue;
                if (v[size_t(br)].reads(v[size_t(i)].rd) && v[size_t(i)].in().writes_rd) continue;
                cands.push_back(i);
            }
        }
        int64_t best = -1;
        std::vector<Ins> best_seq;
        for (int c : cands) {
            const std::vector<int> ord = list_schedule(v, d, c, f.cpu == Cpu::Dsp);
            std::vector<Ins> seq;
            for (int k : ord) seq.push_back(v[size_t(k)]);
            if (has_branch) {
                if (c >= 0) seq.push_back(v[size_t(c)]);
                else seq.push_back(mk(Op::NOP, -1, -1));
            }
            const int64_t t = cost(seq, self_loop, taken, f.cpu == Cpu::Dsp);
            if (best < 0 || t < best || (t == best && c >= 0 && best_seq.back().op == Op::NOP)) {
                best = t;
                best_seq = std::move(seq);
            }
        }
        b.seq = std::move(best_seq);
        b.sched_cycles = int(best);
    }
}

}  // namespace jc
