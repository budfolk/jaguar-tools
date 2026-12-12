// Register allocation by graph coloring after scheduling (the order is fixed). Free registers r0..r19.
// Extra edges keep TRM bug 13 from arising through allocation: a value written by an
// arithmetic, load or divide instruction never gets the same register as a MOVE/MOVEQ directly after it
// (this sequence writes wrong, every time).
#include <cstdint>
#include <algorithm>
#include <map>
#include <set>
#include <cstdio>
#include <cstdlib>
#include "mfunc.h"

namespace jc {

namespace {

struct UD {
    std::vector<int> use, def;
};

UD ud_of(const MFunc&, const Block&, const Ins& i) {
    UD u;
    if (i.op == Op::CALL) {  // reads the arguments r0.., overwrites the registers of the callee
        for (int k = 0; k < i.idx; ++k) u.use.push_back(k);
        for (int k = 0; k < 32; ++k)
            if ((uint32_t(i.imm) >> k) & 1u) u.def.push_back(k);
        return u;
    }
    int rr[3];
    const int n = i.nreads(rr);
    for (int k = 0; k < n; ++k) u.use.push_back(rr[k]);
    if (i.in().writes_rd) u.def.push_back(i.rd);
    return u;
}

bool risky_first(const Ins& i) {
    const WClass c = i.in().wclass;
    return i.in().writes_rd && (c == WClass::Alu || c == WClass::Load || c == WClass::Div);
}
bool risky_second(const Ins& i) {
    return (i.op == Op::MOVE && i.rs != i.rd) || i.op == Op::MOVEQ || i.op == Op::MOVEPC || i.op == Op::MOVEFA;
}

// Color once. false: not enough registers, failed is the value that got no color, adj the graph.
bool color_once(MFunc& f, std::map<int, int>& color, int& failed, std::map<int, std::set<int>>& adj) {
    const size_t nb = f.blocks.size();
    std::map<int, size_t> idx;
    for (size_t i = 0; i < nb; ++i) idx[f.blocks[i].id] = i;
    std::vector<std::vector<size_t>> succ(nb);
    for (size_t i = 0; i < nb; ++i) {
        const Block& b = f.blocks[i];
        if (b.term == Block::Term::Fall || b.term == Block::Term::Cond) succ[i].push_back(idx.at(b.next));
        if (b.term == Block::Term::Jump || b.term == Block::Term::Cond) succ[i].push_back(idx.at(b.taken));
    }
    // liveness per block
    std::vector<std::set<int>> gen(nb), kill(nb), in(nb), out(nb);
    for (size_t i = 0; i < nb; ++i) {
        for (const Ins& x : f.blocks[i].seq) {
            const UD u = ud_of(f, f.blocks[i], x);
            for (int r : u.use)
                if (!kill[i].count(r)) gen[i].insert(r);
            for (int r : u.def) kill[i].insert(r);
        }
    }
    for (bool ch = true; ch;) {
        ch = false;
        for (size_t i = nb; i-- > 0;) {
            std::set<int> o;
            for (size_t s : succ[i]) o.insert(in[s].begin(), in[s].end());
            // Return: the result in r0 stays live after the slot (the slot may still set it)
            if (f.blocks[i].term == Block::Term::Ret && f.ret.k != Type::Void) o.insert(0);
            std::set<int> n = gen[i];
            for (int r : o)
                if (!kill[i].count(r)) n.insert(r);
            if (o != out[i] || n != in[i]) {
                out[i] = std::move(o);
                in[i] = std::move(n);
                ch = true;
            }
        }
    }
    // interference
    adj.clear();
    std::map<int, int> first_line;
    auto edge = [&](int a, int b) {
        if (a == b) return;
        adj[a].insert(b);
        adj[b].insert(a);
    };
    std::map<int, std::vector<int>> hints;
    // Measured on a console: a value just computed that is stored indexed to (r14+n) should not live in
    // register n (costs one clock more: addq r1; store r1,(r14+1) 5.88 versus 4.88). Soft rule: color n
    // is avoided as long as another is free.
    std::map<int, std::set<int>> avoid;
    for (const Block& b : f.blocks)
        for (size_t k = 1; k < b.seq.size(); ++k) {
            const Ins& x = b.seq[k];
            // also across one instruction: a move in between often disappears during coloring
            if (x.op == Op::STORE && x.idx && x.rd >= kVirt &&
                (b.seq[k - 1].writes(x.rd) || (k >= 2 && b.seq[k - 2].writes(x.rd))))
                avoid[x.rd].insert(x.idx);
        }
    for (size_t i = 0; i < nb; ++i) {
        const Block& b = f.blocks[i];
        std::set<int> live = out[i];
        for (size_t k = b.seq.size(); k-- > 0;) {
            const Ins& x = b.seq[k];
            const UD u = ud_of(f, b, x);
            for (int d : u.def) {
                adj[d];
                if (!first_line.count(d)) first_line[d] = x.line;
                for (int l : live)
                    if (!(x.op == Op::MOVE && l == x.rs)) edge(d, l);
            }
            for (int d : u.def) live.erase(d);
            for (int r : u.use) {
                live.insert(r);
                adj[r];
            }
            if (x.op == Op::MOVE) {
                const bool from_div = f.div_regs.count(x.rs) > 0;  // TRM bug 25: the MOVE reads the quotient
                if (!from_div) {
                    hints[x.rd].push_back(x.rs);
                    hints[x.rs].push_back(x.rd);
                }
            }
        }
        // TRM bug 13: neighbors in execution order (also across block boundaries: slot -> first instruction of the target)
        auto pair = [&](const Ins& a, const Ins& c) {
            if (risky_first(a) && risky_second(c) && !c.reads(c.rd)) edge(a.rd, c.rd);
        };
        for (size_t k = 0; k + 1 < b.seq.size(); ++k) pair(b.seq[k], b.seq[k + 1]);
        if (!b.seq.empty())
            for (size_t s : succ[i])
                if (!f.blocks[s].seq.empty()) pair(b.seq.back(), f.blocks[s].seq.front());
    }
    // Coloring (Chaitin/Briggs, optimistic). Physical registers are precolored.
    int K = f.alloc_max + 1;
    for (int k = 0; k <= f.alloc_max; ++k) K -= (f.keep >> k) & 1;   // --keep
    std::vector<int> nodes;
    for (const auto& [r, _] : adj)
        if (r >= kVirt) nodes.push_back(r);
    std::map<int, int> deg;
    for (int r : nodes) deg[r] = int(adj[r].size());
    std::set<int> rest(nodes.begin(), nodes.end());
    std::vector<int> stack;
    while (!rest.empty()) {
        int pick = -1;
        for (int r : rest)
            if (deg[r] < K) {
                pick = r;
                break;
            }
        if (pick < 0)
            for (int r : rest)
                if (pick < 0 || deg[r] > deg[pick]) pick = r;
        rest.erase(pick);
        stack.push_back(pick);
        for (int n : adj[pick])
            if (rest.count(n)) --deg[n];
    }
    color.clear();
    while (!stack.empty()) {
        const int r = stack.back();
        stack.pop_back();
        std::vector<bool> used(32, false);
        for (int k = 0; k < 32; ++k) used[size_t(k)] = (f.keep >> k) & 1;
        for (int n : adj[r]) {
            if (n < kVirt) used[size_t(n)] = true;
            else if (color.count(n)) used[size_t(color[n])] = true;
        }
        int c = -1;
        const std::set<int>* av = avoid.count(r) ? &avoid.at(r) : nullptr;
        for (int h : hints[r]) {
            const int hc = h < kVirt ? h : (color.count(h) ? color[h] : -1);
            if (hc >= 0 && hc <= f.alloc_max && !used[size_t(hc)] && !(av && av->count(hc))) {
                c = hc;
                break;
            }
        }
        for (int k = 0; c < 0 && k <= f.alloc_max; ++k)
            if (!used[size_t(k)] && !(av && av->count(k))) c = k;
        for (int k = 0; c < 0 && k <= f.alloc_max; ++k)
            if (!used[size_t(k)]) c = k;
        if (c < 0) {
            failed = r;
            return false;
        }
        color[r] = c;
    }
    (void)first_line;
    return true;
}

// Spill value v: every write goes into a new short value that then goes to the store; every read fetches
// it right before. Before an instruction in the delay slot (or the second of a glued pair) the
// fetch goes before the jump. The scheduler does not run again; the simulator computes the real cost.
void spill(MFunc& f, int v, std::set<int>& nospill) {
    // Constant (only write is movei/moveq): reload before each read instead of storing (movei 3 clocks, moveq 1)
    const Ins* cdef = nullptr;
    int ndef = 0;
    for (const Block& b : f.blocks)
        for (const Ins& x : b.seq)
            if (x.writes(v)) {
                ++ndef;
                cdef = &x;
            }
    bool remat = ndef == 1 && (cdef->op == Op::MOVEI || cdef->op == Op::MOVEQ);
    // Keep jump targets and constants from movei in bank 1 instead of reloading each time (movefa 1 word
    // instead of movei 3 words); only while slots are free
    // at most 4 per function, otherwise they take the slots of real values and of callers (32 slots)
    if (remat && cdef->op == Op::MOVEI && f.bank_spill && f.bank_base + f.spill_slots < 32 && f.bank_const &&
        f.bank_consts < 4) {
        remat = false;
        ++f.bank_consts;
    }
    const Ins cval = remat ? *cdef : Ins{};
    // Storage: the other bank while slots are free (32), otherwise local RAM
    const bool bank = !remat && f.bank_spill && f.bank_base + f.spill_slots < 32;
    int s = -1;
    std::string lab;
    if (!remat) {
        if (bank) s = f.bank_base + f.spill_slots++;
        else {
            s = f.spill_local++;
            lab = f.name + "_sp" + std::to_string(s);
        }
    }
    auto fresh = [&] {
        const int r = f.nvregs++;
        nospill.insert(r);
        return r;
    };
    // areg is a helper register that still holds the address of the RAM slot (-1: none); it is set
    auto load_seq = [&](int t, int line, int& areg) {
        std::vector<Ins> out;
        if (remat) {
            Ins c = cval;
            c.rd = t;
            out.push_back(c);
        } else if (bank) {
            out.push_back(mk(Op::MOVEFA, s, t));
        } else {
            if (areg < 0) {
                areg = fresh();
                Ins mi = mk(Op::MOVEI, -1, areg);
                mi.sym = lab;
                out.push_back(mi);
            }
            out.push_back(mk(Op::LOAD, areg, t));
        }
        for (Ins& i : out) {
            i.line = line;
            i.note = remat ? "reloaded" : "spilled";
        }
        return out;
    };
    auto store_seq = [&](int t, int line, int& areg) {
        std::vector<Ins> out;
        if (remat) {
            return out;  // the constant is not stored
        } else if (bank) {
            out.push_back(mk(Op::MOVETA, t, s));
        } else {
            if (areg < 0) {
                areg = fresh();
                Ins mi = mk(Op::MOVEI, -1, areg);
                mi.sym = lab;
                out.push_back(mi);
            }
            out.push_back(mk(Op::STORE, areg, t));
        }
        for (Ins& i : out) {
            i.line = line;
            i.note = "spilled";
        }
        return out;
    };
    // If the value is still in a helper register from just before (fetch or write at most kReuse instructions earlier,
    // no jump in between), the read takes that register instead of fetching again (RAM form: movei +
    // load saved per value, bank form one movefa).
    constexpr size_t kReuse = 4;
    for (Block& b : f.blocks) {
        std::vector<Ins> seq;
        int cur_t = -1;      // helper register with the current value of v
        size_t cur_at = 0;   // seq position of its last use
        int cur_a = -1;      // helper register with the address of the RAM slot
        size_t a_at = 0;
        // position of the last moveta into the bank that nobody has read yet; if the block rewrites v before
        // a movefa reads the slot, it is dead
        long last_mt = -1;
        for (size_t k = 0; k < b.seq.size(); ++k) {
            Ins x = b.seq[k];
            const bool rd_v = x.reads(v);
            const bool wr_v = x.writes(v);
            if (!rd_v && !wr_v) {
                if (x.is_branch() || x.op == Op::CALL) cur_t = cur_a = -1, last_mt = -1;  // not across a call
                seq.push_back(x);
                continue;
            }
            if (remat && wr_v) continue;  // constant: the original load is dropped
            int t = -1;
            if (rd_v) {
                // insertion point: before the jump (slot) and before glued predecessors
                size_t p = seq.size();
                while (p > 0 && (seq[p - 1].is_branch() || seq[p - 1].glue)) --p;
                const bool reuse = cur_t >= 0 && p == seq.size() && seq.size() - cur_at <= kReuse;
                if (reuse) {
                    t = cur_t;
                } else {
                    t = fresh();
                    int areg = (p == seq.size() && cur_a >= 0 && seq.size() - a_at <= 2 * kReuse) ? cur_a : -1;
                    const std::vector<Ins> ld = load_seq(t, x.line, areg);
                    last_mt = -1;
                    if (p == seq.size()) cur_a = areg, a_at = seq.size() + ld.size();
                    seq.insert(seq.begin() + long(p), ld.begin(), ld.end());
                }
                if (x.rs == v && x.op != Op::MOVEFA) x.rs = t;
                if (x.rd == v && (x.in().reads_rd || x.op == Op::STORE)) x.rd = t;
                if (x.is_branch() && b.jreg == v) b.jreg = t;
            }
            if (t < 0) t = fresh();
            if (wr_v) {
                x.rd = t;
                if (f.div_regs.count(v)) f.div_regs.insert(t);
            }
            seq.push_back(x);
            cur_t = x.is_branch() ? -1 : t;
            cur_at = seq.size();
            if (wr_v && bank && last_mt >= 0 && !x.is_branch()) {
                seq.erase(seq.begin() + last_mt);
                if (cur_at > size_t(last_mt)) --cur_at;
                if (a_at > size_t(last_mt)) --a_at;
            }
            if (x.is_branch()) last_mt = -1;
            if (wr_v) {
                int areg = (cur_a >= 0 && seq.size() - a_at <= 2 * kReuse) ? cur_a : -1;
                const std::vector<Ins> st = store_seq(t, x.line, areg);
                if (bank && !x.is_branch()) last_mt = long(seq.size());
                seq.insert(seq.end(), st.begin(), st.end());
                cur_a = x.is_branch() ? -1 : areg;
                a_at = seq.size();
            }
        }
        b.seq = std::move(seq);
    }
    f.notes.push_back(remat ? "register pressure: constant reloaded before every read"
                            : "register pressure: value spilled to " +
                                  std::string(bank ? "the other register bank" : "local RAM") + "");
}

}  // namespace

// Register pressure: if r0..r19 are not enough, jagcc spills the value with the lowest cost per
// neighbor and colors again. Without an interrupt handler on this core into the other register bank (moveta/movefa, each
// 2 clocks), otherwise into local RAM (movei + store/load). Weight of an access 8^depth.
bool regalloc(MFunc& f, std::string& why) {
    std::map<int, int> color;
    std::map<int, std::set<int>> adj;
    std::set<int> nospill;  // helper values of spilling and values in the delay slot
    const bool o_remat = !std::getenv("JC_NOREMATSPILL");  // (A/B switch)
    for (int round = 0;; ++round) {
        int failed = -1;
        if (color_once(f, color, failed, adj)) break;
        if (round >= 400 || f.spill_local >= 256) {
            why = "too many simultaneously live values (more than " + std::to_string(f.alloc_max + 1) +
                  " registers, even after " + std::to_string(round) + " spills)";
            return false;
        }
        // cost per value and values that cannot be spilled
        std::map<int, double> cost;
        for (const Block& b : f.blocks) {
            double w = 1;
            for (int d = 0; d < b.depth && d < 6; ++d) w *= 8;
            for (size_t k = 0; k < b.seq.size(); ++k) {
                const Ins& x = b.seq[k];
                const UD u = ud_of(f, b, x);
                const bool in_slot = k > 0 && b.seq[k - 1].is_branch();
                for (int r : u.use) cost[r] += w;
                for (int r : u.def) {
                    cost[r] += w;
                    if (in_slot) nospill.insert(r);  // a write in the slot would have no "after" in this block
                }
            }
        }
        int victim = -1;
        double best = 0;
        std::vector<int> cand(adj[failed].begin(), adj[failed].end());
        cand.push_back(failed);
        // Constants (only write is moveq/movei) cost only the reload when spilled. Without a bank (local RAM:
        // store + load per value) they are cheaper than real values: moveq 1 clock, movei 3 versus ~4; with a bank a
        // real value costs movefa 1 clock, a movei constant without a bank slot 3.
        auto remat_factor = [&](int r) {
            int nd = 0;
            Op op = Op::Count;
            for (const Block& b : f.blocks)
                for (const Ins& x : b.seq)
                    if (x.writes(r)) {
                        ++nd;
                        op = x.op;
                    }
            if (nd != 1 || (op != Op::MOVEQ && op != Op::MOVEI)) return 1.0;
            const bool bank = f.bank_spill && f.bank_base + f.spill_slots < 32;
            if (!bank) return op == Op::MOVEQ ? 0.25 : 0.75;
            return 1.0;  // unchanged with a bank (a benchmark got 0.75 % slower with factor 3 for movei)
        };
        for (int r : cand) {
            if (r < kVirt || nospill.count(r)) continue;
            const double v = (o_remat ? remat_factor(r) : 1.0) * cost[r] / double(std::max<size_t>(1, adj[r].size()));
            if (victim < 0 || v < best) {
                victim = r;
                best = v;
            }
        }
        if (victim < 0) {
            why = "too many simultaneously live values; no value can be spilled (line " +
                  std::to_string(f.line) + ")";
            return false;
        }
        if (std::getenv("JC_SPILLDBG"))
            for (const Block& b : f.blocks)
                for (const Ins& x : b.seq)
                    if (x.writes(victim) || x.reads(victim))
                        fprintf(stderr, "  B%d depth %d %s %s rs=%d rd=%d\n", b.id, b.depth, x.in().name,
                                x.writes(victim) ? "writes" : "reads", x.rs, x.rd);
        if (std::getenv("JC_SPILLDBG"))
            fprintf(stderr, "spill v%d fail v%d cost %.1f degree %zu\n", victim, failed, cost[victim], adj[victim].size());
        spill(f, victim, nospill);
    }
    auto map_reg = [&](int r) { return r >= kVirt ? color.at(r) : r; };
    for (Block& b : f.blocks) {
        for (size_t k = 0; k < b.seq.size(); ++k) {
            Ins& x = b.seq[k];
            if (x.rs >= 0) x.rs = map_reg(x.rs);
            if (x.rd >= 0 && (x.in().writes_rd || x.in().reads_rd || x.op == Op::STORE)) x.rd = map_reg(x.rd);
            if (x.op == Op::MOVE && x.rs == x.rd) {
                // Merged: the MOVE disappears (a NOP stays in the slot)
                const bool slot = k > 0 && b.seq[k - 1].is_branch();
                if (slot) x = mk(Op::NOP, -1, -1);
                else {
                    b.seq.erase(b.seq.begin() + long(k));
                    --k;
                }
            }
        }
        if (b.jreg >= 0) b.jreg = map_reg(b.jreg);
        for (Ins& x : b.ins) {
            (void)x;
        }
    }
    return true;
}

}  // namespace jc
