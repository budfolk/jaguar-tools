// jagc: register allocation. Graph coloring after Chaitin-Briggs with conservative coalescing of copies
// (Briggs/George test), optimistic coloring that prefers copy partners, and spilling to frame slots
// (directly as an operand where the instruction takes memory; otherwise a short helper register with load/store).
// Data class d0-d7 (K=8), address class a0-a4, a6 (K=6); a5 and sp are fixed.
#include <cstdint>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <bit>
#include <map>
#include <cstring>
#include <set>
#include <unordered_set>

#include "gen68.h"

namespace jagc {

bool is_branch(const std::string& op) {
  if (op == "dbra" || op == "SWTAB" || op == "RET") return true;
  if (op.size() == 3 && op[0] == 'b' && op != "bsr") {
    static const char* cc[] = {"ra", "eq", "ne", "lt", "le", "gt", "ge", "cs", "cc", "ls", "hi", "mi", "pl", "vs", "vc"};
    for (auto c : cc)
      if (op.compare(1, 2, c) == 0) return true;
  }
  return false;
}
bool is_cond_branch(const std::string& op) { return is_branch(op) && op != "bra" && op != "SWTAB" && op != "RET"; }

static bool tracked(int r) { return r >= 0 && r != SP && r != A5; }

static void op_addr_regs(const Op& o, std::vector<int>& uses, std::vector<int>& defs) {
  switch (o.k) {
    case Op::IND: uses.push_back(o.r); break;
    case Op::IDX: uses.push_back(o.r); uses.push_back(o.x); break;
    case Op::POSTINC: case Op::PREDEC: uses.push_back(o.r); defs.push_back(o.r); break;
    default: break;
  }
}

static bool read_only_dst(const std::string& op) {
  return op == "cmp" || op == "tst" || op == "btst" || op == "cmpm";
}

bool mi_dst_write_only(const MI& m, const MFunc& f) {
  const std::string& op = m.op;
  if (op == "moveq" || op == "lea") return true;
  if (op.size() == 3 && op[0] == 's' && op != "sub" && op != "swp") return true;  // scc
  if (op == "move" || op == "clr") {
    if (m.b.k != Op::REG) return true;
    int w = m.b.r < (int)f.vi.size() ? f.vi[m.b.r].w : 4;
    int s = m.sz == 'b' ? 1 : m.sz == 'w' ? 2 : 4;
    if (is_areg(m.b.r) || (m.b.r >= NPHYS && f.vi[m.b.r].rc == RC_A)) return true;  // movea.w extends
    return s >= w;
  }
  return false;
}

void mi_uses_defs(const MI& m, const MFunc& f, std::vector<int>& uses, std::vector<int>& defs) {
  uses.clear();
  defs.clear();
  const std::string& op = m.op;
  if (op == "LABEL" || op == "LINE") return;
  if (op == "RET") { uses = m.xuse; goto filt; }
  if (op == "ASM" || op == "SWTAB") {
    uses = m.xuse;
    defs = m.xdef;
    for (auto& o : m.ops) op_addr_regs(o, uses, defs);
    goto filt;
  }
  if (op == "jsr") {
    op_addr_regs(m.a, uses, defs);
    for (int r : m.xuse) uses.push_back(r);
    for (int r : m.xdef) defs.push_back(r);
    goto filt;
  }
  if (op == "dbra") { uses.push_back(m.a.r); defs.push_back(m.a.r); goto filt; }
  if (is_branch(op)) return;
  op_addr_regs(m.a, uses, defs);
  op_addr_regs(m.b, uses, defs);
  if (m.a.k == Op::REG) uses.push_back(m.a.r);
  if (m.b.k == Op::REG) {
    if (read_only_dst(op)) uses.push_back(m.b.r);
    else {
      defs.push_back(m.b.r);
      if (!mi_dst_write_only(m, f)) uses.push_back(m.b.r);
    }
  }
filt:
  uses.erase(std::remove_if(uses.begin(), uses.end(), [](int r) { return !tracked(r); }), uses.end());
  defs.erase(std::remove_if(defs.begin(), defs.end(), [](int r) { return !tracked(r); }), defs.end());
}

namespace {

struct Bits {
  std::vector<uint64_t> w;
  explicit Bits(size_t n = 0) : w((n + 63) / 64) {}
  bool get(int i) const { return (w[i >> 6] >> (i & 63)) & 1; }
  void set(int i) { w[i >> 6] |= 1ull << (i & 63); }
  void clr(int i) { w[i >> 6] &= ~(1ull << (i & 63)); }
  bool or_with(const Bits& o) {
    bool ch = false;
    for (size_t i = 0; i < w.size(); ++i) {
      uint64_t n = w[i] | o.w[i];
      if (n != w[i]) { w[i] = n; ch = true; }
    }
    return ch;
  }
};

const int DCOL[] = {0, 1, 2, 3, 4, 5, 6, 7};
const int ACOL[] = {8, 9, 10, 11, 12, 14};

struct RA {
  MFunc& F;
  int n = 0;
  std::vector<std::vector<int>> adj;
  std::vector<std::unordered_set<int>> adjset;
  std::vector<int> alias;     // coalescing
  std::vector<int> color;
  std::vector<double> cost;
  std::vector<bool> nospill;
  std::vector<std::vector<int>> moves;  // copy partner
  // Data values in address registers (default, JAGC_NODINA turns it off): a D value whose instructions all work with An too (move .w/.l, add/sub/
  // cmp/addq/subq .l, index) may get a free address register when no data register is free (like gcc
  // moveal/subal/cmpaw). Cross edges only for such values; simplification and K stay per class.
  std::vector<char> acomp;
  // Sign extension through movea.w (default, JAGC_NOSXA turns it off): a value from "move.w S,v; ext.l v"
  // that otherwise has only An-capable instructions gets a free address register after coloring (like gcc moveaw); the
  // ext.l goes away, movea.w extends by itself
  std::vector<char> sxv;        // value with such a pair
  std::set<size_t> sx_mov, sx_ext;   // instruction numbers of the pairs
  const bool sxa = getenv("JAGC_NOSXA") == nullptr;
  std::vector<double> sxw;      // weight of the ext.l that go away, per value (loop depth, frequency)
  const bool sxcal = getenv("JAGC_SXCAL") != nullptr;   // also an address register that must newly be saved (experiment: no gain)
  std::vector<int> gap;   // crossing points per value
  const bool spgap = getenv("JAGC_NOSPGAP") == nullptr;   // default
  std::vector<std::vector<int>> xadj;
  explicit RA(MFunc& f) : F(f) {}

  void add_xedge(int a, int b) {
    if (a == b || (a < NPHYS && b < NPHYS)) return;
    xadj[a].push_back(b);
    xadj[b].push_back(a);
  }
  static bool flag_reader(const std::string& op) {
    if (op == "dbra") return false;
    if (is_cond_branch(op)) return true;
    if (op == "addx" || op == "subx" || op == "negx") return true;
    return op.size() == 3 && op[0] == 's' && op != "sub" && op != "swap";
  }
  void calc_acomp() {
    acomp.assign(n, 0);
    static const bool on = getenv("JAGC_NODINA") == nullptr;   // default
    sxv.assign(n, 0);   // before the return: SXA also reads sxv with JAGC_NODINA (crashed in earlier versions)
    sx_mov.clear();
    sx_ext.clear();
    if (!on) return;
    for (int i = NPHYS; i < n; ++i) acomp[i] = F.vi[i].rc == RC_D && (F.vi[i].w == 2 || F.vi[i].w == 4);
    std::vector<int> u, d;
    auto& C = F.code;
    if (sxa)
      for (size_t i = 0; i < C.size(); ++i) {
        const MI& m = C[i];
        if (m.op != "ext" || m.sz != 'l' || m.b.k != Op::REG || m.b.r < NPHYS || m.b.r >= n || m.dead) continue;
        size_t j = i;
        while (j > 0 && (C[j - 1].op == "LINE" || C[j - 1].dead)) --j;
        if (j == 0) continue;
        const MI& p = C[j - 1];
        if (p.op != "move" || p.sz != 'w' || p.b.k != Op::REG || p.b.r != m.b.r) continue;
        if (p.a.k == Op::REG && p.a.r == m.b.r) continue;
        sx_mov.insert(j - 1);
        sx_ext.insert(i);
        sxv[m.b.r] = 1;
      }
    for (size_t i = 0; i < C.size(); ++i) {
      const MI& m = C[i];
      if (m.op == "LINE" || m.op == "LABEL") continue;
      mi_uses_defs(m, F, u, d);
      std::set<int> seen;
      auto vr = [&](int r) { return r >= NPHYS && r < n && acomp[r]; };
      // destination is a candidate and the bits are read: forbidden (movea/adda/suba set none)
      bool writes_flags_used = false;
      if (m.b.k == Op::REG && vr(m.b.r) && m.op != "cmp") {
        size_t j = i + 1;
        while (j < C.size() && (C[j].op == "LINE" || C[j].op == "LABEL" || C[j].dead)) ++j;
        writes_flags_used = j < C.size() && flag_reader(C[j].op);
      }
      if (sx_ext.count(i)) {   // ext.l of a pair: only the bits after it must not be read
        if (vr(m.b.r)) { seen.insert(m.b.r); if (writes_flags_used) acomp[m.b.r] = 0; }
        for (int r : u) if (r >= NPHYS && r < n && !seen.count(r) && F.vi[r].rc == RC_D) acomp[r] = 0;
        continue;
      }
      bool sxm = sx_mov.count(i) > 0;
      auto check_reg = [&](const Op& o, bool is_dst) {
        if (o.k != Op::REG || !vr(o.r)) return;
        int r = o.r, w = sxv[r] ? 4 : F.vi[r].w;
        seen.insert(r);
        bool ok = false;
        if (is_dst && sxm) return;   // move.w of the pair: movea.w
        const Op& other = is_dst ? m.a : m.b;
        if (m.op == "move" && (m.sz == 'w' || m.sz == 'l')) ok = !(is_dst && m.sz == 'w' && w == 4);
        else if (w == 4 && m.sz == 'l' && (m.op == "add" || m.op == "sub" || m.op == "cmp"))
          ok = is_dst || other.k == Op::REG;   // An as source only against a register (add <ea>,Dn)
        else if (w == 4 && m.sz == 'l' && (m.op == "addq" || m.op == "subq")) ok = is_dst;
        if (is_dst && writes_flags_used) ok = false;
        if (!ok) acomp[r] = 0;
      };
      if (m.op == "ASM" || m.op == "SWTAB" || m.op == "CALL" || m.op == "RET" || m.op == "dbra") {
        for (int r : u) if (r >= NPHYS && r < n) acomp[r] = 0;
        for (int r : d) if (r >= NPHYS && r < n) acomp[r] = 0;
        continue;
      }
      check_reg(m.a, false);
      check_reg(m.b, true);
      for (const Op* o : {&m.a, &m.b})
        if (o->k == Op::IDX && o->x >= NPHYS && o->x < n) {
          seen.insert(o->x);
          if (!o->xw && F.vi[o->x].w != 4) acomp[o->x] = 0;
        }
      for (int r : u) if (r >= NPHYS && r < n && !seen.count(r) && F.vi[r].rc == RC_D) acomp[r] = 0;
      for (int r : d) if (r >= NPHYS && r < n && !seen.count(r) && F.vi[r].rc == RC_D) acomp[r] = 0;
    }
  }

  int find(int x) { while (alias[x] != x) x = alias[x] = alias[alias[x]]; return x; }
  RC rc(int r) const { return r < NPHYS ? (is_areg(r) ? RC_A : RC_D) : F.vi[r].rc; }
  int K(int r) const { return rc(r) == RC_A ? 6 : 8; }

  void add_edge(int a, int b) {
    if (a == b) return;
    if (rc(a) != rc(b)) return;
    if (a < NPHYS && b < NPHYS) return;
    if (adjset[a].insert(b).second) {
      adjset[b].insert(a);
      adj[a].push_back(b);
      adj[b].push_back(a);
    }
  }

  // loop depth per instruction (back jumps to earlier labels)
  std::vector<int> loop_depth() {
    std::map<std::string, int> pos;
    for (size_t i = 0; i < F.code.size(); ++i)
      if (F.code[i].op == "LABEL") pos[F.code[i].sym] = (int)i;
    std::vector<int> d(F.code.size(), 0);
    for (size_t i = 0; i < F.code.size(); ++i) {
      const MI& m = F.code[i];
      if (!is_branch(m.op) || m.sym.empty()) continue;
      auto it = pos.find(m.sym);
      if (it == pos.end() || it->second > (int)i) continue;
      for (int k = it->second; k <= (int)i; ++k) d[k]++;
    }
    return d;
  }

  bool build_and_color(std::vector<int>& spilled) {
    n = (int)F.vi.size();
    adj.assign(n, {});
    adjset.assign(n, {});
    alias.resize(n);
    for (int i = 0; i < n; ++i) alias[i] = i;
    cost.assign(n, 0);
    gap.assign(n, 0);
    nospill.assign(n, false);
    for (int i = NPHYS; i < n; ++i) nospill[i] = F.vi[i].nospill;
    moves.assign(n, {});
    xadj.assign(n, {});
    sxw.assign(n, 0);
    calc_acomp();
    // basic blocks
    std::vector<int> bstart;
    std::map<std::string, int> lab_block;
    {
      bool new_block = true;
      for (size_t i = 0; i < F.code.size(); ++i) {
        const MI& m = F.code[i];
        if (m.op == "LABEL" || new_block) {
          if (!(m.op == "LABEL" && !bstart.empty() && bstart.back() == (int)i)) bstart.push_back((int)i);
          new_block = false;
        }
        if (m.op == "LABEL") lab_block[m.sym] = (int)bstart.size() - 1;
        if (is_branch(m.op)) new_block = true;
      }
    }
    int nb = (int)bstart.size();
    std::vector<int> bend(nb);
    for (int b = 0; b < nb; ++b) bend[b] = b + 1 < nb ? bstart[b + 1] : (int)F.code.size();
    std::vector<std::vector<int>> succ(nb);
    for (int b = 0; b < nb; ++b) {
      if (bend[b] == bstart[b]) { if (b + 1 < nb) succ[b].push_back(b + 1); continue; }
      const MI& last = F.code[bend[b] - 1];
      bool fall = true;
      if (is_branch(last.op)) {
        if (last.op == "SWTAB") {
          for (auto& o : last.ops) succ[b].push_back(lab_block.at(o.sym));
          fall = false;
        } else if (last.op == "RET") {
          fall = false;
        } else {
          succ[b].push_back(lab_block.at(last.sym));
          if (last.op == "bra") fall = false;
        }
      }
      if (fall && b + 1 < nb) succ[b].push_back(b + 1);
    }
    // liveness
    std::vector<Bits> use(nb, Bits(n)), def(nb, Bits(n)), in(nb, Bits(n)), out(nb, Bits(n));
    std::vector<int> u, d;
    for (int b = 0; b < nb; ++b)
      for (int i = bstart[b]; i < bend[b]; ++i) {
        mi_uses_defs(F.code[i], F, u, d);
        for (int r : u) if (!def[b].get(r)) use[b].set(r);
        for (int r : d) def[b].set(r);
      }
    for (bool ch = true; ch;) {
      ch = false;
      for (int b = nb - 1; b >= 0; --b) {
        Bits o(n);
        for (int s : succ[b]) o.or_with(in[s]);
        out[b] = o;
        Bits ni = o;
        for (size_t k = 0; k < ni.w.size(); ++k) ni.w[k] = (ni.w[k] & ~def[b].w[k]) | use[b].w[k];
        if (ni.w != in[b].w) { in[b] = ni; ch = true; }
      }
    }
    // Check: virtual registers that are live at the function start are read before being written (a bug in
    // instruction selection, e.g. partial write into a fresh register); otherwise they disturb the whole function
    if (nb && getenv("JAGC_RADEBUG"))
      for (int r = NPHYS; r < n; ++r)
        if (in[0].get(r)) fprintf(stderr, "%s: v%d live at entry (read before write)\n", F.name.c_str(), r);
    // interference graph
    std::vector<int> depth = loop_depth();
    for (int b = 0; b < nb; ++b) {
      Bits live = out[b];
      std::vector<int> lv;
      for (int i = bend[b] - 1; i >= bstart[b]; --i) {
        const MI& m = F.code[i];
        mi_uses_defs(m, F, u, d);
        // crossing points: live after the instruction without it reading or writing them (default, JAGC_NOSPGAP turns it off)
        if (spgap)
          for (size_t k = 0; k < live.w.size(); ++k) {
            uint64_t x = live.w[k];
            while (x) {
              int bit = std::countr_zero(x);
              x &= x - 1;
              int l = (int)(k * 64 + bit);
              if (l >= NPHYS && std::find(u.begin(), u.end(), l) == u.end() && std::find(d.begin(), d.end(), l) == d.end())
                gap[l]++;
            }
          }
        double wgt = 1;
        for (int k = 0; k < std::min(depth[i], 6); ++k) wgt *= 10;
        wgt *= std::max(m.fq, 1e-4f);
        for (int r : u) cost[r] += wgt;
        for (int r : d) cost[r] += wgt;
        if (sxa && sx_ext.count(i)) sxw[m.b.r] += wgt;
        if (m.op == "dbra" || m.op == "SWTAB" || m.op == "ASM" || m.op == "jsr")
          for (int r : u) nospill[r] = true;
        int msrc = -1;
        if (m.op == "move" && m.a.k == Op::REG && m.b.k == Op::REG && tracked(m.a.r) && tracked(m.b.r) &&
            rc(m.a.r) == rc(m.b.r) && mi_dst_write_only(m, F) && !(m.sz == 'w' && rc(m.b.r) == RC_A)) {
          msrc = m.a.r;
          moves[m.a.r].push_back(m.b.r);
          moves[m.b.r].push_back(m.a.r);
        }
        for (int r : d) {
          for (size_t k = 0; k < live.w.size(); ++k) {
            uint64_t x = live.w[k];
            while (x) {
              int bit = std::countr_zero(x);
              x &= x - 1;
              int l = (int)(k * 64 + bit);
              if (l != msrc) add_edge(r, l);
              if (rc(r) != rc(l) && ((r < n && acomp[r]) || (l < n && acomp[l]))) add_xedge(r, l);
            }
          }
          // multiple destinations of one instruction interfere with each other
          for (int r2 : d) {
            add_edge(r, r2);
            if (rc(r) != rc(r2) && (acomp[r] || acomp[r2])) add_xedge(r, r2);
          }
        }
        for (int r : d) live.clr(r);
        for (int r : u) live.set(r);
      }
    }
    // coalescing (conservative)
    coalesce();
    // coloring
    return select(spilled);
  }

  int degree_sig(int x) {
    int c = 0;
    for (int y : adj[x]) if (find(y) == y && (int)adj[y].size() >= K(y)) ++c;
    return c;
  }
  void merge(int a, int b) {  // b into a
    alias[b] = a;
    for (int y : adj[b]) {
      int fy = find(y);
      if (fy == a) continue;
      if (adjset[a].insert(fy).second) {
        adj[a].push_back(fy);
        adjset[fy].insert(a);
        adj[fy].push_back(a);
      }
    }
    cost[a] += cost[b];
    gap[a] += gap[b];
    if (nospill[b]) nospill[a] = true;
    for (int m : moves[b]) moves[a].push_back(m);
  }
  bool interferes(int a, int b) { return adjset[a].count(b) > 0; }
  void coalesce() {
    for (bool ch = true; ch;) {
      ch = false;
      for (size_t i = 0; i < F.code.size(); ++i) {
        const MI& m = F.code[i];
        if (m.op != "move" || m.a.k != Op::REG || m.b.k != Op::REG) continue;
        if (!tracked(m.a.r) || !tracked(m.b.r)) continue;
        if (!mi_dst_write_only(m, F)) continue;
        if (m.sz == 'w' && rc(m.b.r) == RC_A) continue;
        int x = find(m.a.r), y = find(m.b.r);
        if (x == y || rc(x) != rc(y)) continue;
        if (x < NPHYS && y < NPHYS) continue;
        if (interferes(x, y)) continue;
        // real registers: George test
        if (x < NPHYS || y < NPHYS) {
          int p = x < NPHYS ? x : y, v = x < NPHYS ? y : x;
          bool ok = true;
          for (int t : adj[v]) {
            int ft = find(t);
            if (ft != t) continue;
            if (ft < NPHYS) continue;
            if ((int)adj[ft].size() >= K(ft) && !interferes(ft, p)) { ok = false; break; }
          }
          // a register that is already fixed (e.g. d0 across a call) interferes with v through adj
          if (!ok) continue;
          merge(p, v);
          ch = true;
          continue;
        }
        // Briggs test
        std::set<int> nb;
        for (int t : adj[x]) if (find(t) == t) nb.insert(t);
        for (int t : adj[y]) if (find(t) == t) nb.insert(t);
        int sig = 0;
        for (int t : nb) if (t < NPHYS || (int)adj[t].size() >= K(t)) ++sig;
        if (sig >= K(x)) continue;
        merge(x, y);
        ch = true;
      }
    }
  }

  bool select(std::vector<int>& spilled) {
    color.assign(n, -1);
    for (int i = 0; i < NPHYS; ++i) color[i] = i;
    // nodes: representatives, virtual, used
    std::vector<int> nodes;
    std::vector<int> deg(n, 0);
    std::vector<bool> removed(n, true);
    for (int i = NPHYS; i < n; ++i)
      if (find(i) == i && (cost[i] > 0 || !adj[i].empty())) {
        nodes.push_back(i);
        removed[i] = false;
      }
    for (int x : nodes) {
      std::set<int> nb;
      for (int y : adj[x]) nb.insert(find(y));
      nb.erase(x);
      deg[x] = (int)nb.size();
    }
    // neighbors as representatives
    std::vector<std::vector<int>> nbs(n);
    for (int x : nodes) {
      std::set<int> s;
      for (int y : adj[x]) { int fy = find(y); if (fy != x) s.insert(fy); }
      nbs[x].assign(s.begin(), s.end());
    }
    std::vector<int> stack;
    size_t left = nodes.size();
    while (left) {
      int pick = -1;
      for (int x : nodes)
        if (!removed[x] && deg[x] < K(x)) { pick = x; break; }
      if (pick < 0) {
        double best = 1e300;
        for (int x : nodes) {
          if (removed[x]) continue;
          // without a crossing point, spilling does not reduce pressure (store and load enclose the whole range)
          double c = nospill[x] ? 1e200 : spgap && gap[x] == 0 ? 1e150 + cost[x] : cost[x] / (deg[x] + 1);
          if (c < best) { best = c; pick = x; }
        }
      }
      removed[pick] = true;
      --left;
      stack.push_back(pick);
      for (int y : nbs[pick]) if (y >= NPHYS && !removed[y]) deg[y]--;
    }
    // cross edges on representatives; suitable only if all coalesced values are suitable
    std::vector<std::vector<int>> xcross(n);
    std::vector<char> xok(n, 1);
    for (int i = NPHYS; i < n; ++i) if (!acomp[i]) xok[find(i)] = 0;
    for (int i = 0; i < n; ++i)
      for (int y : xadj[i]) {
        int a = i < NPHYS ? i : find(i), b = y < NPHYS ? y : find(y);
        if (a != b && a >= NPHYS) xcross[a].push_back(b);
      }
    spilled.clear();
    while (!stack.empty()) {
      int x = stack.back();
      stack.pop_back();
      bool used[16] = {};
      for (int y : nbs[x]) if (color[y] >= 0) used[color[y]] = true;
      // cross neighbors (D values in address registers and their A neighbors)
      for (int y : xcross[x]) if (color[y] >= 0) used[color[y]] = true;
      used[SP] = used[A5] = true;
      int c = -1;
      // preference: color of a copy partner
      for (int m : moves[x]) {
        int fm = find(m);
        if (fm != x && color[fm] >= 0 && !used[color[fm]] && rc(fm) == rc(x) && (rc(x) == RC_A) == is_areg(color[fm])) { c = color[fm]; break; }
      }
      if (c < 0) {
        const int* cols = rc(x) == RC_A ? ACOL : DCOL;
        int nc = rc(x) == RC_A ? 6 : 8;
        for (int k = 0; k < nc; ++k)
          if (!used[cols[k]]) { c = cols[k]; break; }
      }
      if (c < 0) spilled.push_back(x);
      else color[x] = c;
    }
    // Only after all others: leftover D values into free address registers (most expensive first), without taking an A value's
    // register
    if (!spilled.empty()) {
      std::vector<int> cand;
      for (int x : spilled) if (rc(x) == RC_D && xok[x]) cand.push_back(x);
      std::stable_sort(cand.begin(), cand.end(), [&](int a, int b) { return cost[a] > cost[b]; });
      std::set<int> got;
      for (int x : cand) {
        bool ua[16] = {};
        for (int y : xcross[x]) if (color[y] >= 0) ua[color[y]] = true;
        for (int y : nbs[x]) if (color[y] >= 0) ua[color[y]] = true;   // D neighbors that already have an address register
        for (int k = 0; k < 6; ++k)
          if (!ua[ACOL[k]]) { color[x] = ACOL[k]; got.insert(x); break; }
      }
      std::vector<int> rest;
      for (int x : spilled) if (!got.count(x)) rest.push_back(x);
      spilled.swap(rest);
    }
    if (sxa && spilled.empty()) {
      // Recolor pair values with a data register into a free address register; only a0/a1 or an already used
      // address register (no additional saving in the prologue)
      bool inuse[16] = {};
      for (int i = NPHYS; i < n; ++i) if (color[i] >= 0) inuse[color[i]] = true;
      std::vector<char> hassx(n, 0);
      std::vector<double> w(n, 0);
      for (int i = NPHYS; i < n; ++i) if (sxv[i]) { hassx[find(i)] = 1; w[find(i)] += sxw[i]; }
      std::vector<int> cand;
      for (int x = NPHYS; x < n; ++x)
        if (find(x) == x && hassx[x] && xok[x] && color[x] >= 0 && !is_areg(color[x])) cand.push_back(x);
      std::stable_sort(cand.begin(), cand.end(), [&](int a, int b) { return cost[a] > cost[b]; });
      for (int x : cand) {
        bool ua[16] = {};
        for (int y : xcross[x]) if (color[y] >= 0) ua[color[y]] = true;
        for (int y : nbs[x]) if (color[y] >= 0) ua[color[y]] = true;
        for (int k = 0; k < 6; ++k) {
          int c = ACOL[k];
          // newly saving costs 16 cycles per call (movem there and back), an ext.l 4: only for weight above 4
          if (!ua[c] && (c == 8 || c == 9 || inuse[c] || (sxcal && w[x] > 4))) { color[x] = c; inuse[c] = true; break; }
        }
      }
    }
    return spilled.empty();
  }

  // ---- Spilling
  static int sz_bytes(char s) { return s == 'b' ? 1 : s == 'w' ? 2 : 4; }
  bool mem_ok(const MI& m, bool is_src, const Op& other) {
    const std::string& op = m.op;
    if (op == "move") return true;
    if (is_src) {
      if (op == "add" || op == "sub" || op == "and" || op == "or" || op == "cmp")
        return other.k == Op::REG;
      return false;
    }
    // destination in memory
    if (op == "add" || op == "sub" || op == "and" || op == "or" || op == "eor")
      return other.k == Op::IMM || other.k == Op::SYM_IMM || (other.k == Op::REG && other.r < NPHYS ? !is_areg(other.r) : (other.k == Op::REG && F.vi[other.r].rc == RC_D));
    if (op == "addq" || op == "subq" || op == "neg" || op == "not" || op == "clr" || op == "tst") return true;
    if (op == "cmp") return other.k == Op::IMM;
    if (op.size() == 3 && op[0] == 's' && op != "sub") return true;
    return false;
  }
  void rewrite_spills(const std::vector<int>& spilled) {
    std::map<int, int> slot_of;
    for (int v : spilled) {
      Slot s;
      s.size = 4;
      s.align = 2;
      s.name = "aus";
      F.slots.push_back(s);
      slot_of[v] = (int)F.slots.size() - 1;
    }
    // all members of a coalesced group
    auto spill_of = [&](int r) -> int {
      if (r < NPHYS) return -1;
      auto it = slot_of.find(find(r));
      return it == slot_of.end() ? -1 : it->second;
    };
    // Rematerialization: a group whose only definition is lea sym,vX (loop array base) is not stored and
    // loaded but recomputed with lea sym before each use (12 cycles instead of move.l slot 16 + store).
    std::map<int, MI> remat;
    // Spilling into the argument slot: a group whose only definition is move.l ARG+k,vX (stack parameter)
    // needs no slot of its own; ARG+k is read directly and the copy on entry goes away. Only with JAGC_ARGSP=1.
    std::map<int, long long> argloc;
    static const bool noargsp = getenv("JAGC_ARGSP") == nullptr;   // Experiment (306.6 k against 306.4 k)
    if (!getenv("JAGC_NOREMAT") || !noargsp) {
      std::map<int, int> ndef;
      std::map<int, size_t> defat;
      std::vector<int> u, d;
      for (size_t i = 0; i < F.code.size(); ++i) {
        mi_uses_defs(F.code[i], F, u, d);
        for (int r : d)
          if (r >= NPHYS && slot_of.count(find(r))) { ndef[find(r)]++; defat[find(r)] = i; }
      }
      for (auto& [g, n] : ndef) {
        const MI& m = F.code[defat[g]];
        if (n == 1 && !getenv("JAGC_NOREMAT") && m.op == "lea" && m.a.k == Op::ABS && m.b.k == Op::REG) remat[g] = m;
        else if (n == 1 && !noargsp && m.op == "move" && m.sz == 'l' && m.a.k == Op::ARG && m.b.k == Op::REG && !m.a.vol)
          argloc[g] = m.a.v;
      }
    }
    auto is_remat = [&](int r) { return r >= NPHYS && remat.count(find(r)) > 0; };
    // location of a spilled group (frame slot or argument slot), offset off within the longword
    auto loc = [&](int r, long long off) -> Op {
      int g = find(r);
      if (auto it = argloc.find(g); it != argloc.end()) return Op::arg(it->second + off);
      return Op::frame(slot_of.at(g), off);
    };
    auto is_argdef = [&](const MI& m) {
      return m.op == "move" && m.sz == 'l' && m.a.k == Op::ARG && m.b.k == Op::REG && m.b.r >= NPHYS &&
             argloc.count(find(m.b.r)) && argloc.at(find(m.b.r)) == m.a.v;
    };
    std::vector<MI> out;
    out.reserve(F.code.size() * 2);
    for (size_t i = 0; i < F.code.size(); ++i) {
      MI m = F.code[i];
      std::vector<MI> before, after;
      if (m.op == "lea" && m.b.k == Op::REG && is_remat(m.b.r) && m.a.k == Op::ABS) continue;   // definition goes away
      if (is_argdef(m)) continue;   // argument stays in its slot
      // dbra with a spilled counter: subq.w #1,slot+2 ; bcc
      if (m.op == "dbra" && spill_of(m.a.r) >= 0) {
        MI s;
        s.op = "subq";
        s.sz = 'w';
        s.a = Op::imm(1);
        s.b = loc(m.a.r, 2);
        s.push = m.push;
        out.push_back(s);
        MI b;
        b.op = "bcc";
        b.sym = m.sym;
        b.push = m.push;
        out.push_back(b);
        continue;
      }
      auto direct = [&](Op& o, bool is_src, const Op& other) -> bool {
        if (o.k != Op::REG) return false;
        if (is_remat(o.r)) return false;
        int sl = spill_of(o.r);
        if (sl < 0) return false;
        if (!mem_ok(m, is_src, other)) return false;
        if (other.k != Op::REG && other.k != Op::IMM && other.k != Op::SYM_IMM && other.k != Op::NONE && m.op != "move") return false;
        int s = m.sz ? sz_bytes(m.sz) : 4;
        if (m.op == "lea") return false;
        o = loc(o.r, 4 - s);
        return true;
      };
      bool same_both = m.a.k == Op::REG && m.b.k == Op::REG && spill_of(m.a.r) >= 0 && find(m.a.r) == find(m.b.r) &&
                       spill_of(m.b.r) >= 0;
      if (!same_both && m.op != "ASM" && m.op != "SWTAB" && m.op != "jsr" && m.op != "RET" && m.op != "LABEL" &&
          m.op != "LINE" && !is_branch(m.op)) {
        // destination first (for move: source register and destination memory always works)
        Op ob = m.b, oa = m.a;
        if (direct(m.b, false, oa)) {}
        if (direct(m.a, true, m.b)) {}
        if (m.a.is_mem() && m.b.is_mem() && m.op != "move") { m.a = oa; m.b = ob; }
        // moves between two memory slots: allowed
        if (m.op == "move" && m.a.k == Op::FRAME && m.b.k == Op::FRAME && m.a.slot == m.b.slot) { continue; }
        if (m.op == "move" && m.a.k == Op::ARG && m.b.k == Op::ARG && m.a.v == m.b.v) { continue; }
        // fall back to an (a5)/sp-relative copy with an A destination: move.l slot,An works
        (void)ob;
      }
      // other occurrences: helper register
      std::map<int, int> tmp;
      auto get_tmp = [&](int r) {
        int g = find(r);
        auto it = tmp.find(g);
        if (it != tmp.end()) return it->second;
        int t = F.new_vreg(F.vi[g].rc, 4);
        F.vi[t].w = 4;
        F.vi[t].nospill = true;
        tmp[g] = t;
        return t;
      };
      auto fix = [&](Op& o) {
        if (o.k == Op::REG && spill_of(o.r) >= 0) o.r = get_tmp(o.r);
        if ((o.k == Op::IND || o.k == Op::IDX || o.k == Op::POSTINC || o.k == Op::PREDEC) && spill_of(o.r) >= 0) o.r = get_tmp(o.r);
        if (o.k == Op::IDX && spill_of(o.x) >= 0) o.x = get_tmp(o.x);
      };
      std::vector<int> u0, d0;
      mi_uses_defs(F.code[i], F, u0, d0);
      fix(m.a);
      fix(m.b);
      for (auto& o : m.ops) fix(o);
      for (auto& r : m.xuse) if (spill_of(r) >= 0) r = get_tmp(r);
      for (auto& r : m.xdef) if (spill_of(r) >= 0) r = get_tmp(r);
      if (alias.size() < F.vi.size()) {
        size_t old = alias.size();
        alias.resize(F.vi.size());
        for (size_t k = old; k < alias.size(); ++k) alias[k] = (int)k;
      }
      for (auto& kv : tmp) {
        int g = kv.first, t = kv.second;
        int sl = slot_of.at(g);
        bool used = false, defd = false;
        for (int r : u0) if (r >= NPHYS && find(r) == g) used = true;
        for (int r : d0) if (r >= NPHYS && find(r) == g) defd = true;
        if (used && remat.count(g)) {
          MI ld = remat.at(g);
          ld.b = Op::reg(t);
          ld.push = m.push;
          before.push_back(ld);
          continue;
        }
        if (used) {
          MI ld;
          ld.op = "move";
          ld.sz = 'l';
          ld.a = loc(g, 0);
          ld.b = Op::reg(t);
          ld.push = m.push;
          before.push_back(ld);
        }
        if (defd && !is_branch(m.op)) {
          MI st;
          st.op = "move";
          st.sz = 'l';
          st.a = Op::reg(t);
          st.b = loc(g, 0);
          st.push = m.push;
          after.push_back(st);
        }
      }
      for (auto& x : before) out.push_back(x);
      out.push_back(m);
      for (auto& x : after) out.push_back(x);
    }
    F.code.swap(out);
    // dissolve groups: spilled representatives disappear; aliases stay valid because everything is rebuilt
  }

  std::set<int> watch, watch_spilled;   // gcse_mul: which of these registers were spilled?
  bool run(std::string& err) {
    for (int round = 0; round < 12; ++round) {
      std::vector<int> spilled;
      if (build_and_color(spilled)) {
        apply();
        return true;
      }
      if (getenv("JAGC_RADEBUG")) {
        fprintf(stderr, "%s round %d: %zu spilled:", F.name.c_str(), round, spilled.size());
        for (int v : spilled) fprintf(stderr, " v%d(%s,k%.0f%s)", v, rc(v) == RC_A ? "A" : "D", cost[v], nospill[v] ? ",fixed" : "");
        fprintf(stderr, "\n");
      }
      if (!watch.empty()) {
        std::set<int> sp(spilled.begin(), spilled.end());
        for (int w : watch) if (w < (int)alias.size() && sp.count(find(w))) watch_spilled.insert(w);
      }
      rewrite_spills(spilled);
    }
    err = "register allocation failed (" + F.name + ")";
    return false;
  }

  void apply() {
    auto col = [&](int r) { return r < NPHYS ? r : color[find(r)]; };
    auto fix = [&](Op& o) {
      if (o.k == Op::REG || o.k == Op::IND || o.k == Op::IDX || o.k == Op::POSTINC || o.k == Op::PREDEC) {
        if (o.r >= 0) o.r = col(o.r);
      }
      if (o.k == Op::IDX && o.x >= 0) o.x = col(o.x);
    };
    unsigned used = 0;
    for (auto& m : F.code) {
      fix(m.a);
      fix(m.b);
      for (auto& o : m.ops) fix(o);
      for (auto& r : m.xuse) r = col(r);
      for (auto& r : m.xdef) r = col(r);
      std::vector<int> u, d;
      mi_uses_defs(m, F, u, d);
      for (int r : d) if (r >= 0 && r < 16) used |= 1u << r;
      // move X,X goes away, but not move.w An,An: movea.w extends the sign (a bug in earlier versions, SXA colors
      // "move.w S,v; ext.l v" with v and S to the same address register)
      if (m.op == "move" && m.a.k == Op::REG && m.b.k == Op::REG && m.a.r == m.b.r && !(m.sz == 'w' && is_areg(m.b.r)))
        m.dead = true;
      if (m.op == "ext" && m.sz == 'l' && m.b.k == Op::REG && is_areg(m.b.r)) m.dead = true;   // movea.w extends already
    }
    // to be saved: d2-d7, a2-a4, a6, if written
    unsigned callee = 0;
    for (int r = 2; r <= 7; ++r) callee |= 1u << r;
    for (int r = 10; r <= 12; ++r) callee |= 1u << r;
    callee |= 1u << 14;
    F.saved = used & callee;
    std::vector<MI> keep;
    for (auto& m : F.code) if (!m.dead) keep.push_back(m);
    F.code.swap(keep);
  }
};

}  // namespace

static std::string dump_op(const Op& o) {
  auto R = [](int r) {
    static const char* n[] = {"d0", "d1", "d2", "d3", "d4", "d5", "d6", "d7", "a0", "a1", "a2", "a3", "a4", "a5", "a6", "sp"};
    return r >= 0 && r < 16 ? std::string(n[r]) : "v" + std::to_string(r);
  };
  switch (o.k) {
    case Op::NONE: return "";
    case Op::REG: return R(o.r);
    case Op::IMM: return "#" + std::to_string(o.v);
    case Op::SYM_IMM: return "#" + o.sym + "+" + std::to_string(o.v);
    case Op::ABS: return o.sym + "+" + std::to_string(o.v);
    case Op::IND: return std::to_string(o.v) + "(" + R(o.r) + ")";
    case Op::IDX: return std::to_string(o.v) + "(" + R(o.r) + "," + R(o.x) + ")";
    case Op::POSTINC: return "(" + R(o.r) + ")+";
    case Op::PREDEC: return "-(" + R(o.r) + ")";
    case Op::FRAME: return "F" + std::to_string(o.slot) + "+" + std::to_string(o.v);
    case Op::ARG: return "ARG+" + std::to_string(o.v);
    default: return o.sym;
  }
}
void dump_mfunc(const MFunc& f) {
  for (auto& m : f.code) {
    if (m.op == "LINE") { fprintf(stderr, "; %lld\n", m.v); continue; }
    if (m.op == "LABEL") { fprintf(stderr, "%s:\n", m.sym.c_str()); continue; }
    fprintf(stderr, "\t%s.%c %s,%s %s", m.op.c_str(), m.sz ? m.sz : ' ', dump_op(m.a).c_str(), dump_op(m.b).c_str(), m.sym.c_str());
    for (int r : m.xuse) fprintf(stderr, " u%d", r);
    for (int r : m.xdef) fprintf(stderr, " d%d", r);
    fprintf(stderr, "\n");
  }
}

// Remove dead definitions before allocation: instructions without side effects whose destination register (virtual) is
// read nowhere afterwards (liveness over the flow graph). Stays if the next instruction reads the condition codes
// (bcc, scc, addx/subx/negx). Repeated until nothing more drops out.
static bool dce_pure(const std::string& op) {
  static const char* ops[] = {"move", "moveq", "lea", "clr", "ext", "add", "addq", "sub", "subq", "and", "or", "eor",
                              "lsl", "lsr", "asl", "asr", "neg", "not", "swap", "muls", "mulu", "rol", "ror"};
  for (auto o : ops)
    if (op == o) return true;
  return false;
}

static bool reads_flags(const std::string& op) {
  if (is_cond_branch(op) && op != "dbra") return true;
  if (op.size() == 3 && op[0] == 's' && op != "sub" && op != "swp") return true;
  return op == "addx" || op == "subx" || op == "negx";
}

// Liveness per partial width: level 1 = bits 0..7, 2 = bits 8..15, 4 = bits 16..31. A move.w/clr.w to a
// data register kills only the lower two levels; the upper ones stay live if a .l read (move.l,
// swap, add.l ...) follows. Without this, DCE removed the computation before swap/clr.w/move.l in a digit-drawing routine.
static int sz_mask(char sz) { return sz == 'b' ? 1 : sz == 'w' ? 3 : 7; }
static bool is_dreg_like(const MFunc& f, int r) {
  if (r < NPHYS) return !is_areg(r);
  return r < (int)f.vi.size() && f.vi[r].rc != RC_A;
}
using LvVec = std::vector<std::pair<int, int>>;
static void lvl_uses_defs(const MI& m, const MFunc& f, LvVec& U, LvVec& D) {
  U.clear();
  D.clear();
  std::vector<int> u, d;
  mi_uses_defs(m, f, u, d);
  for (int r : u) U.push_back({r, 7});
  for (int r : d) D.push_back({r, 7});
  const std::string& op = m.op;
  if (op == "LABEL" || op == "LINE" || op == "RET" || op == "ASM" || op == "SWTAB" || op == "jsr" || op == "dbra" ||
      is_branch(op))
    return;
  // Address registers in addressing modes: full. Only data register operands are refined.
  std::vector<int> au, ad;
  op_addr_regs(m.a, au, ad);
  op_addr_regs(m.b, au, ad);
  auto in_addr = [&](int r) { return std::find(au.begin(), au.end(), r) != au.end(); };
  int sm = sz_mask(m.sz);
  bool bd = m.b.k == Op::REG && is_dreg_like(f, m.b.r) && !in_addr(m.b.r);
  bool ad_ = m.a.k == Op::REG && is_dreg_like(f, m.a.r) && !in_addr(m.a.r) && !(bd && m.a.r == m.b.r);
  int ua = sm, ub = sm, kb = sm;  // read levels source/destination, write levels destination
  if (op == "ext") { ub = m.sz == 'w' ? 1 : 3; kb = m.sz == 'w' ? 3 : 7; }
  else if (op == "swap" || op == "moveq") { ub = 7; kb = 7; }
  else if (op == "muls" || op == "mulu") { ua = 3; ub = 3; kb = 7; }
  else if (op == "divs" || op == "divu") { ua = 3; ub = 7; kb = 7; }
  else if (op == "lsl" || op == "lsr" || op == "asl" || op == "asr" || op == "rol" || op == "ror") ua = 1 | 2;
  else if (op.size() == 3 && op[0] == 's' && op != "sub" && op != "swp") { kb = 1; }
  else if (op == "exg") { ua = ub = kb = 7; }
  else if (op == "btst" || op == "bset" || op == "bclr" || op == "bchg") { ua = 1; ub = 7; kb = 7; }
  for (auto& x : U) {
    if (bd && x.first == m.b.r) x.second = ub;
    else if (ad_ && x.first == m.a.r) x.second = (op == "exg" ? 7 : ua);
  }
  for (auto& x : D)
    if (bd && x.first == m.b.r) x.second = kb;
}

static int dead_defs_once(MFunc& f) {
  auto& c = f.code;
  int n = (int)c.size();
  for (auto& m : c)
    if (m.op == "jmp") return 0;
  std::map<std::string, int> lab;
  for (int i = 0; i < n; ++i)
    if (c[i].op == "LABEL") lab[c[i].sym] = i;
  std::vector<std::vector<int>> succ(n);
  for (int i = 0; i < n; ++i) {
    const MI& m = c[i];
    auto to = [&](const std::string& l) {
      auto it = lab.find(l);
      if (it != lab.end()) succ[i].push_back(it->second);
    };
    if (m.op == "RET") continue;
    if (m.op == "SWTAB") { for (auto& o : m.ops) to(o.sym); continue; }
    if (m.op == "bra") { to(m.sym); continue; }
    if (is_branch(m.op)) to(m.sym);
    if (i + 1 < n) succ[i].push_back(i + 1);
  }
  size_t nv = f.vi.size();
  std::vector<LvVec> U(n), D(n);
  for (int i = 0; i < n; ++i) {
    lvl_uses_defs(c[i], f, U[i], D[i]);
    if (c[i].op == "SWTAB" && c[i].a.k == Op::REG) U[i].push_back({c[i].a.r, 7});
  }
  // three bits per register: 3*r+0 level 1, +1 level 2, +2 level 4
  std::vector<Bits> in(n, Bits(3 * nv)), out(n, Bits(3 * nv));
  bool ch = true;
  while (ch) {
    ch = false;
    for (int i = n - 1; i >= 0; --i) {
      Bits o(3 * nv);
      for (int s2 : succ[i]) o.or_with(in[s2]);
      Bits ni = o;
      for (auto& d : D[i])
        for (int k = 0; k < 3; ++k)
          if (d.second >> k & 1) ni.clr(3 * d.first + k);
      for (auto& u : U[i])
        for (int k = 0; k < 3; ++k)
          if (u.second >> k & 1) ni.set(3 * u.first + k);
      if (ni.w != in[i].w) { in[i] = ni; ch = true; }
      out[i] = o;
    }
  }
  int del = 0;
  for (int i = 0; i < n; ++i) {
    MI& m = c[i];
    if (!dce_pure(m.op) || m.b.k != Op::REG || m.b.r < NPHYS || m.a.vol || m.b.vol) continue;
    if (m.a.k == Op::POSTINC || m.a.k == Op::PREDEC) continue;
    if (D[i].size() != 1 || D[i][0].first != m.b.r) continue;
    bool live = false;
    for (int k = 0; k < 3; ++k)
      if ((D[i][0].second >> k & 1) && out[i].get(3 * m.b.r + k)) live = true;
    if (live) continue;
    int j = i + 1;
    while (j < n && c[j].op == "LINE") ++j;
    if (j < n && reads_flags(c[j].op)) continue;
    m.dead = true;
    ++del;
  }
  if (del) {
    std::vector<MI> keep;
    keep.reserve(c.size());
    for (auto& m : c)
      if (!m.dead) keep.push_back(m);
    c.swap(keep);
  }
  return del;
}

// Counting loops as dbra (like gcc doloop): "init vK=A; bra Lc; Lb: ... addq #1,vK ... Lc: cmp N,vK; blt Lb" with
// fixed A and N, if vK appears nowhere else (counter dead in the body and afterwards). Then vK = count-1 before the
// loop, no entry jump (count >= 1), dbra vK,Lb at the end. JAGC_NODBRA turns it off.
static void form_dbra(MFunc& f) {
  if (getenv("JAGC_NODBRA")) return;
  auto& c = f.code;
  std::vector<int> u, d;
  std::map<int, int> men;            // register -> number of instructions that name it
  std::map<int, size_t> first;       // register -> first instruction that names it
  std::map<std::string, int> tgt;    // label -> number of jumps to it
  std::map<std::string, size_t> lab;
  for (size_t i = 0; i < c.size(); ++i) {
    const MI& m = c[i];
    if (m.op == "LABEL") lab[m.sym] = i;
    if (is_branch(m.op) && !m.sym.empty()) ++tgt[m.sym];
    if (m.op == "SWTAB")
      for (auto& o : m.ops) if (o.k == Op::LABEL) ++tgt[o.sym];
    mi_uses_defs(m, f, u, d);
    std::set<int> rs(u.begin(), u.end());
    rs.insert(d.begin(), d.end());
    for (int r : rs) {
      if (!men.count(r)) first[r] = i;
      ++men[r];
    }
  }
  bool any = false;
  for (size_t bi = 0; bi < c.size(); ++bi) {
    MI& br = c[bi];
    const std::string& op = br.op;
    if (!(op == "blt" || op == "bcs" || op == "ble" || op == "bls" || op == "bne") || br.sym.empty()) continue;
    auto lb = lab.find(br.sym);
    if (lb == lab.end() || lb->second >= bi || tgt[br.sym] != 1) continue;
    size_t ci = bi;
    while (ci > 0 && c[ci - 1].op == "LINE") --ci;
    if (ci == 0) continue;
    MI& cm = c[--ci];
    if (cm.op != "cmp" || cm.b.k != Op::REG || (cm.sz != 'l' && cm.sz != 'w')) continue;
    int vk = cm.b.r;
    if (vk < NPHYS || men[vk] != 3) continue;
    long long N;
    size_t ti = SIZE_MAX;
    if (cm.a.k == Op::IMM) N = cm.a.v;
    else if (cm.a.k == Op::REG && cm.a.r >= NPHYS && men[cm.a.r] == 2) {
      size_t k = ci;
      while (k > 0 && c[k - 1].op == "LINE") --k;
      if (k == 0) continue;
      MI& mq = c[k - 1];
      if (!((mq.op == "moveq" || mq.op == "move") && mq.a.k == Op::IMM && mq.b.k == Op::REG && mq.b.r == cm.a.r)) continue;
      N = mq.a.v;
      ti = k - 1;
    } else continue;
    size_t li = ti != SIZE_MAX ? ti : ci;      // condition label directly before
    while (li > 0 && c[li - 1].op == "LINE") --li;
    if (li == 0 || c[li - 1].op != "LABEL") continue;
    std::string lc = c[li - 1].sym;
    size_t lci = li - 1;
    if (tgt[lc] != 1) continue;
    // entry: bra Lc directly before Lb
    size_t bodyi = lb->second;
    size_t ei = bodyi;
    while (ei > 0 && c[ei - 1].op == "LINE") --ei;
    if (ei == 0 || c[ei - 1].op != "bra" || c[ei - 1].sym != lc) continue;
    size_t brai = ei - 1;
    // step: addq #1,vK between Lb and Lc, no label after it up to Lc
    size_t si = SIZE_MAX;
    for (size_t k = bodyi + 1; k < lci; ++k) {
      mi_uses_defs(c[k], f, u, d);
      bool hit = std::find(u.begin(), u.end(), vk) != u.end() || std::find(d.begin(), d.end(), vk) != d.end();
      if (hit) {
        if (si != SIZE_MAX || c[k].op != "addq" || c[k].a.k != Op::IMM || c[k].a.v != 1 || c[k].b.k != Op::REG ||
            c[k].sz != cm.sz) { si = SIZE_MAX - 1; break; }
        si = k;
      }
    }
    if (si >= SIZE_MAX - 1) continue;
    bool bad = false;
    for (size_t k = si + 1; k < lci; ++k)
      if (c[k].op == "LABEL" || is_branch(c[k].op) || c[k].op == "ASM" || c[k].op == "SWTAB") bad = true;
    if (bad) continue;
    // initial value: the third mention, before the entry
    size_t ii = first[vk];
    if (ii >= brai) continue;
    MI& in = c[ii];
    long long A;
    if ((in.op == "moveq" || in.op == "move") && in.a.k == Op::IMM && in.b.k == Op::REG && in.b.r == vk) A = in.a.v;
    else if (in.op == "clr" && in.b.k == Op::REG && in.b.r == vk) A = 0;
    else continue;
    if (in.op == "move" && in.sz != cm.sz && in.sz != 'l') continue;
    if (A < -32768 || A > 32767 || N < -32768 || N > 32767) continue;
    long long cnt = (op == "ble" || op == "bls") ? N - A + 1 : N - A;
    if ((op == "bcs" || op == "bls") && (A < 0 || N < 0)) continue;
    if (cnt < 1 || cnt > 32768) continue;
    // rebuild
    long long v0 = cnt - 1;
    in.op = v0 >= -128 && v0 <= 127 ? "moveq" : "move";
    in.sz = 'l';
    in.a = Op::imm(v0);
    in.b = Op::reg(vk);
    c[brai].dead = true;
    c[si].dead = true;
    cm.dead = true;
    if (ti != SIZE_MAX) c[ti].dead = true;
    br.op = "dbra";
    br.a = Op::reg(vk);
    br.b = Op();
    any = true;
  }
  if (any) {
    std::vector<MI> keep;
    for (auto& m : c) if (!m.dead) keep.push_back(m);
    c.swap(keep);
  }
}

// Global reuse of products register times constant (like gcc GCSE): move.{w,l} vX,vT; muls.w #c,vT
// computes the array index vX*c. Available expressions over the basic blocks (intersection over all predecessors, killed
// by every write of vX). Each computation also puts the product into a shared register vP; where it is
// already available on all paths, move+muls becomes move.l vP,vT. Allocation decides whether vP stays in a register
// or is spilled (load instead of muls). Default: only those that are kept (regalloc, JAGC_GMUL=2).
static int gcse_mul(MFunc& f, const std::set<std::string>& excl, std::map<int, std::string>& vps,
                    std::map<std::string, double>* kratio = nullptr) {
  auto& c = f.code;
  auto nxt = [&](size_t i) { size_t j = i + 1; while (j < c.size() && c[j].op == "LINE") ++j; return j; };
  auto prv = [&](size_t i) -> long { long j = (long)i - 1; while (j >= 0 && c[j].op == "LINE") --j; return j; };
  static const bool nomem = getenv("JAGC_NOGMULM") != nullptr;
  // Key: source (register or memory: base register, offset, size) and factor. Memory is killed by
  // every memory write, call and asm. move vA,vT directly after move mem,vA has both keys.
  struct Key { std::string s; std::vector<int> regs; bool mem = false; int base = -1; long long off = 0; int sz = 0; };
  // Address level: if it follows move.l vT,vA; add.l #Field,vA and vT is not otherwise needed, the element address is
  // also a key (&array[i]); akeys parallel to keys with the extra "+Field"
  struct Occ { size_t mv = 0, mul = 0, aadd = 0; bool addr = false; std::vector<Key> keys, akeys; };
  static const bool noaddr = getenv("JAGC_GMULA") == nullptr;   // Experiment: +0.8 k on average over 3 layouts
  // Default off (JAGC_GHOIST=n turns it on; on a large C game: same instruction count, no gain). Loop head: if a body
  // computes vX*c at at least n places on
  // different paths (e.g. one array element used seven times, each in a different branch), the product is available at
  // no place after the intersection over the paths. One additional computation directly after the head label makes it
  // available everywhere. Only if vX is written in the body at most at the end (after the last branch before the
  // back jump, i = next[i]). It is always safe: the availability computation below checks every path.
  static const int ghoist = getenv("JAGC_GHOIST") ? atoi(getenv("JAGC_GHOIST")) : 0;
  bool hoisted = false;
  const std::vector<MI> pre_hoist = ghoist > 0 ? c : std::vector<MI>{};
  if (ghoist > 0) {
    std::map<std::string, size_t> labi;
    for (size_t i = 0; i < c.size(); ++i) if (c[i].op == "LABEL") labi[c[i].sym] = i;
    std::vector<std::pair<size_t, MI>> ins;   // insert after index (label), two instructions per entry
    std::set<std::pair<size_t, std::string>> done;
    std::vector<int> u0, d0;
    for (size_t bi = 0; bi < c.size(); ++bi) {
      const MI& br = c[bi];
      if (!is_branch(br.op) || br.op == "SWTAB" || br.op == "RET" || br.op == "dbra" || br.sym.empty()) continue;
      auto lt = labi.find(br.sym);
      if (lt == labi.end() || lt->second >= bi) continue;
      const size_t li = lt->second;
      // occurrences per key in the body
      std::map<std::string, std::vector<size_t>> sites;
      for (size_t i = li + 1; i < bi; ++i) {
        const MI& m = c[i];
        if (m.op != "move" || (m.sz != 'w' && m.sz != 'l') || m.a.k != Op::REG || m.a.r < NPHYS || m.a.vol ||
            f.vi[m.a.r].rc != RC_D || m.b.k != Op::REG || m.b.r < NPHYS || m.a.r == m.b.r)
          continue;
        size_t j = nxt(i);
        if (j >= bi) continue;
        const MI& u = c[j];
        if (u.op != "muls" || u.sz != 'w' || u.a.k != Op::IMM || u.b.k != Op::REG || u.b.r != m.b.r) continue;
        char kb[64];
        snprintf(kb, sizeof kb, "R%d|%lld", m.a.r, u.a.v);
        sites[kb].push_back(i);
      }
      for (auto& [k, v] : sites) {
        if ((int)v.size() < ghoist || excl.count(k) || done.count({li, k})) continue;
        const int vx = c[v[0]].a.r;
        // insertion point: after the head label, or after the last write of vX in the straight piece after it
        // (for (k..) { i = list[k]; ... }: i is set at the start of the body)
        size_t at = li;
        for (size_t i = li + 1; i < bi && i < v[0]; ++i) {
          const MI& m = c[i];
          if (m.op == "LABEL" || is_branch(m.op) || m.op == "jsr" || m.op == "ASM") break;
          mi_uses_defs(m, f, u0, d0);
          if (std::find(d0.begin(), d0.end(), vx) != d0.end()) at = i;
        }
        bool ok = true;
        for (size_t i = li + 1; i < bi && ok; ++i) {
          if (c[i].op == "ASM") { ok = false; break; }
          if (i <= at) continue;
          mi_uses_defs(c[i], f, u0, d0);
          if (std::find(d0.begin(), d0.end(), vx) == d0.end()) continue;
          for (size_t t = i + 1; t < bi; ++t)
            if (is_branch(c[t].op) || c[t].op == "jsr") { ok = false; break; }
        }
        if (!ok) continue;
        // frequency: the occurrences together must run more often than the head computation (JAGC_GHOISTF, default 1.5)
        static const double hf = getenv("JAGC_GHOISTF") ? atof(getenv("JAGC_GHOISTF")) : 1.5;
        double sw = 0;
        for (size_t i : v) sw += c[i].fq;
        const double hw = std::max(c[at].fq, c[li].fq);
        if (getenv("JAGC_GMULDBG"))
          fprintf(stderr, "  cand %s in %s at %s: %zu sites, fq sum %.3f head %.3f\n", k.c_str(), f.name.c_str(),
                  c[li].sym.c_str(), v.size(), sw, hw);
        if (sw < hf * hw) continue;
        done.insert({li, k});
        MI mv = c[v[0]], mu = c[nxt(v[0])];
        const int vt = f.new_vreg(RC_D, f.vi[mv.b.r].w);
        mv.b = Op::reg(vt);
        mu.b = Op::reg(vt);
        mv.fq = mu.fq = c[li].fq;
        ins.push_back({at, mv});
        ins.push_back({at, mu});
        if (getenv("JAGC_GMULDBG")) fprintf(stderr, "  hoist %s in %s at %s (%zu sites)\n", k.c_str(), f.name.c_str(),
                                            c[li].sym.c_str(), v.size());
      }
    }
    if (!ins.empty()) {
      std::stable_sort(ins.begin(), ins.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
      hoisted = true;
      std::vector<MI> nc;
      nc.reserve(c.size() + ins.size());
      size_t p = 0;
      for (size_t i = 0; i < c.size(); ++i) {
        nc.push_back(c[i]);
        while (p < ins.size() && ins[p].first == i) nc.push_back(ins[p++].second);
      }
      c.swap(nc);
    }
  }
  std::vector<int> nuse(f.vi.size(), 0), ndef(f.vi.size(), 0);
  {
    std::vector<int> u0, d0;
    for (auto& m : c) {
      mi_uses_defs(m, f, u0, d0);
      for (int r : u0) if (r < (int)nuse.size()) nuse[r]++;
      for (int r : d0) if (r < (int)ndef.size()) ndef[r]++;
    }
  }
  auto src_key = [&](const Op& o, char sz, long long k, Key& q) -> bool {
    if (o.vol) return false;
    char b[96];
    switch (o.k) {
      case Op::REG:
        if (o.r < NPHYS || f.vi[o.r].rc != RC_D) return false;
        snprintf(b, sizeof b, "R%d|%lld", o.r, k); q.regs.push_back(o.r); break;
      case Op::IND:
        if (nomem || !tracked(o.r)) return false;
        snprintf(b, sizeof b, "I%c%d,%lld|%lld", sz, o.r, o.v, k); q.regs.push_back(o.r); q.mem = true;
        q.base = o.r; q.off = o.v; q.sz = sz == 'l' ? 4 : 2; break;
      case Op::ABS:
        if (nomem) return false;
        snprintf(b, sizeof b, "A%c%s+%lld|%lld", sz, o.sym.c_str(), o.v, k); q.mem = true; break;
      default: return false;
    }
    q.s = b;
    return true;
  };
  auto is_occ = [&](size_t i, Occ& q) -> bool {
    const MI& m = c[i];
    if (m.op != "move" || (m.sz != 'w' && m.sz != 'l') || m.b.k != Op::REG || m.b.r < NPHYS) return false;
    if (f.vi[m.b.r].rc != RC_D || (m.a.k == Op::REG && m.a.r == m.b.r)) return false;
    size_t j = nxt(i);
    if (j >= c.size()) return false;
    const MI& u = c[j];
    if (u.op != "muls" || u.sz != 'w' || u.a.k != Op::IMM || u.b.k != Op::REG || u.b.r != m.b.r) return false;
    q = Occ{};
    q.mv = i; q.mul = j;
    Key k1;
    if (src_key(m.a, m.sz, u.a.v, k1)) q.keys.push_back(k1);
    if (m.a.k == Op::REG && !nomem) {
      long p = prv(i);
      if (p >= 0) {
        const MI& l = c[p];
        Key k2;
        if (l.op == "move" && l.b.k == Op::REG && l.b.r == m.a.r && (l.sz == m.sz || (l.sz == 'l' && m.sz == 'w')) &&
            (l.a.k == Op::IND || l.a.k == Op::ABS) && !(l.a.k == Op::IND && l.a.r == m.a.r) &&
            src_key(l.a, m.sz, u.a.v, k2)) {
          if (l.sz == 'l' && l.a.k != Op::REG) {  // lower word of a longword: offset + 2
            Op o = l.a; o.v += 2; k2 = Key{}; if (!src_key(o, 'w', u.a.v, k2)) return !q.keys.empty();
          }
          q.keys.push_back(k2);
        }
      }
    }
    if (q.keys.empty()) return false;
    const int vt = m.b.r;
    size_t j2 = nxt(j), j3 = j2 < c.size() ? nxt(j2) : c.size();
    if (!noaddr && j3 < c.size() && nuse[vt] == 2 && ndef[vt] == 2) {
      const MI& a1 = c[j2];
      const MI& a2 = c[j3];
      if (a1.op == "move" && a1.sz == 'l' && a1.a.k == Op::REG && a1.a.r == vt && a1.b.k == Op::REG && a1.b.r >= NPHYS &&
          a1.b.r != vt && a2.op == "add" && a2.sz == 'l' && (a2.a.k == Op::SYM_IMM || a2.a.k == Op::IMM) &&
          a2.b.k == Op::REG && a2.b.r == a1.b.r) {
        q.addr = true;
        q.aadd = j3;
        std::string suf = "|+" + (a2.a.k == Op::SYM_IMM ? a2.a.sym : std::string()) + "+" + std::to_string(a2.a.v) +
                          (f.vi[a1.b.r].rc == RC_A ? "A" : "D");
        for (auto& k : q.keys) { Key ak = k; ak.s += suf; q.akeys.push_back(ak); }
      }
    }
    return true;
  };
  std::map<std::string, int> keyid;
  std::vector<Key> kinfo;
  for (size_t i = 0; i < c.size(); ++i) {
    Occ q;
    if (is_occ(i, q))
      for (auto* ks : {&q.keys, &q.akeys})
        for (auto& k : *ks)
          if (!keyid.count(k.s)) { keyid[k.s] = (int)kinfo.size(); kinfo.push_back(k); }
  }
  int nk = (int)kinfo.size();
  if (nk == 0) return 0;
  std::map<int, std::vector<int>> by_r;
  std::vector<int> memk;
  for (int i = 0; i < nk; ++i) {
    for (int r : kinfo[i].regs) by_r[r].push_back(i);
    if (kinfo[i].mem) memk.push_back(i);
  }
  // basic blocks as in allocation
  std::vector<int> bstart;
  std::map<std::string, int> lab_block;
  {
    bool nbk = true;
    for (size_t i = 0; i < c.size(); ++i) {
      const MI& m = c[i];
      if (m.op == "LABEL" || nbk) {
        if (!(m.op == "LABEL" && !bstart.empty() && bstart.back() == (int)i)) bstart.push_back((int)i);
        nbk = false;
      }
      if (m.op == "LABEL") lab_block[m.sym] = (int)bstart.size() - 1;
      if (is_branch(m.op)) nbk = true;
    }
  }
  int nb = (int)bstart.size();
  std::vector<int> bend(nb);
  for (int b = 0; b < nb; ++b) bend[b] = b + 1 < nb ? bstart[b + 1] : (int)c.size();
  std::vector<std::vector<int>> pred(nb);
  for (int b = 0; b < nb; ++b) {
    auto add = [&](int s) { pred[s].push_back(b); };
    if (bend[b] == bstart[b]) { if (b + 1 < nb) add(b + 1); continue; }
    const MI& last = c[bend[b] - 1];
    bool fall = true;
    if (is_branch(last.op)) {
      if (last.op == "SWTAB") { for (auto& o : last.ops) add(lab_block.at(o.sym)); fall = false; }
      else if (last.op == "RET") fall = false;
      else { add(lab_block.at(last.sym)); if (last.op == "bra") fall = false; }
    }
    if (fall && b + 1 < nb) add(b + 1);
  }
  std::vector<int> u, d;
  auto kill = [&](const MI& m, std::vector<char>& av) {
    mi_uses_defs(m, f, u, d);
    for (int r : d) if (auto it = by_r.find(r); it != by_r.end()) for (int q : it->second) av[q] = 0;
    bool mw = m.op == "jsr" || m.op == "ASM" ||
              ((m.b.is_mem() && !read_only_dst(m.op) && !(m.b.k == Op::PREDEC && m.b.r == SP)) ||
               m.a.k == Op::POSTINC || m.a.k == Op::PREDEC);
    if (mw) {
      // writes through the same base to separate bytes leave the key alone
      int wb = -1, ws = 0;
      long long wo = 0;
      if (m.op != "jsr" && m.op != "ASM" && m.b.k == Op::IND && m.a.k != Op::POSTINC && m.a.k != Op::PREDEC) {
        wb = m.b.r; wo = m.b.v; ws = m.sz == 'b' ? 1 : m.sz == 'w' ? 2 : 4;
      }
      for (int q : memk) {
        const Key& k = kinfo[q];
        if (wb >= 0 && k.base == wb && (wo + ws <= k.off || k.off + k.sz <= wo)) continue;
        av[q] = 0;
      }
    }
  };
  // result per occurrence: available address and product key (-1: none)
  std::map<size_t, std::pair<int, int>> cls;
  auto first_av = [&](const std::vector<Key>& ks, const std::vector<char>& av) {
    for (auto& k : ks) if (av[keyid.at(k.s)]) return keyid.at(k.s);
    return -1;
  };
  auto step = [&](size_t i, std::vector<char>& av, bool rec) -> size_t {
    Occ q;
    if (is_occ(i, q)) {
      int ah = q.addr ? first_av(q.akeys, av) : -1, mh = first_av(q.keys, av);
      if (rec) cls[i] = {ah, mh};
      size_t end = q.addr ? q.aadd : q.mul;
      for (size_t t = i; t <= end; ++t) kill(c[t], av);
      // address present: the product itself is not computed (its keys stay as they were)
      if (ah < 0) for (auto& k : q.keys) av[keyid.at(k.s)] = 1;
      for (auto& k : q.akeys) av[keyid.at(k.s)] = 1;
      return end;
    }
    kill(c[i], av);
    return i;
  };
  std::vector<std::vector<char>> out(nb, std::vector<char>(nk, 1));
  std::vector<std::vector<char>> in(nb);
  for (bool ch = true; ch;) {
    ch = false;
    for (int b = 0; b < nb; ++b) {
      std::vector<char> av(nk, 1);
      if (b == 0 || pred[b].empty()) av.assign(nk, 0);
      else for (int p : pred[b]) for (int q = 0; q < nk; ++q) av[q] &= out[p][q];
      in[b] = av;
      for (size_t i = bstart[b]; i < (size_t)bend[b]; ++i) i = step(i, av, false);
      if (av != out[b]) { out[b] = av; ch = true; }
    }
  }
  for (int b = 0; b < nb; ++b) {
    std::vector<char> av = in[b];
    for (size_t i = bstart[b]; i < (size_t)bend[b]; ++i) i = step(i, av, true);
  }
  // Only where reuse (by estimated frequency) outweighs the computations: if vP is spilled,
  // every computation stores too (on a large C game: without this limit 12 fewer muls per game tick, but +0.9 k for stores).
  // JAGC_GMULR=r: only keys with reuse >= r times computation (frequency estimated).
  static const bool all = getenv("JAGC_GMULR") == nullptr;   // Default: all (allocation sifts them out)
  static const double ratio = getenv("JAGC_GMULR") ? atof(getenv("JAGC_GMULR")) : 1.0;
  std::vector<double> wr(nk, 0), wo(nk, 0);
  for (auto& [i, h] : cls) {
    Occ q; is_occ(i, q);
    const float w = std::max(c[i].fq, 1e-4f);
    int use = h.first >= 0 ? h.first : h.second;
    if (use >= 0) wr[use] += w;
    if (h.first < 0) for (auto& k : q.akeys) wo[keyid.at(k.s)] += w;
    if (use < 0 || h.first < 0) for (auto& k : q.keys) if (h.second < 0) wo[keyid.at(k.s)] += w;
  }
  std::vector<int> vp(nk, -1);
  int nred = 0;
  for (int k = 0; k < nk; ++k)
    if (wr[k] > 0 && (all || wr[k] >= ratio * wo[k]) && !excl.count(kinfo[k].s)) {
      vp[k] = f.new_vreg(kinfo[k].s.back() == 'A' ? RC_A : RC_D, 4);
      vps[vp[k]] = kinfo[k].s;
      if (kratio) (*kratio)[kinfo[k].s] = wo[k] > 0 ? wr[k] / wo[k] : 1e9;
    }
  // Rewrite: each occurrence also writes all used key registers (even where it saves nothing itself)
  std::vector<MI> outc;
  outc.reserve(c.size() + cls.size());
  for (size_t i = 0; i < c.size(); ++i) {
    Occ q;
    auto it = cls.find(i);
    if (it == cls.end() || !is_occ(i, q)) { outc.push_back(c[i]); continue; }
    int ah = it->second.first, mh = it->second.second;
    if (ah >= 0 && vp[ah] < 0) ah = -1;
    if (mh >= 0 && vp[mh] < 0) mh = -1;
    const int vt = c[i].b.r;
    auto cp = [&](int from, int to, const MI& at) { MI m = at; m.op = "move"; m.sz = 'l'; m.a = Op::reg(from); m.b = Op::reg(to); outc.push_back(m); };
    if (q.addr && ah >= 0) {
      const int va = c[q.aadd].b.r;
      for (size_t t = i + 1; t < q.aadd; ++t) if (c[t].op == "LINE") outc.push_back(c[t]);
      cp(vp[ah], va, c[q.aadd]);
      for (auto& k : q.akeys) { int id = keyid.at(k.s); if (id != ah && vp[id] >= 0) cp(va, vp[id], c[q.aadd]); }
      ++nred;
      i = q.aadd;
      continue;
    }
    if (mh >= 0) {
      for (size_t t = i + 1; t < q.mul; ++t) outc.push_back(c[t]);  // LINE
      cp(vp[mh], vt, c[q.mul]);
      for (auto& k : q.keys) { int id = keyid.at(k.s); if (id != mh && vp[id] >= 0) cp(vt, vp[id], c[q.mul]); }
      ++nred;
    } else {
      for (size_t t = i; t <= q.mul; ++t) outc.push_back(c[t]);
      for (auto& k : q.keys) { int id = keyid.at(k.s); if (vp[id] >= 0) cp(vt, vp[id], c[q.mul]); }
    }
    if (q.addr) {
      const int va = c[q.aadd].b.r;
      for (size_t t = q.mul + 1; t <= q.aadd; ++t) outc.push_back(c[t]);
      for (auto& k : q.akeys) { int id = keyid.at(k.s); if (vp[id] >= 0) cp(va, vp[id], c[q.aadd]); }
      i = q.aadd;
    } else {
      i = q.mul;
    }
  }
  if (nred == 0) {
    if (hoisted) c = pre_hoist;   // nothing reused: remove the head computations again
    return 0;
  }
  c.swap(outc);
  return nred;
}

bool regalloc(MFunc& f, std::string& err) {
  if (!getenv("JAGC_NODCE"))
    for (int k = 0; k < 4 && dead_defs_once(f); ++k) {}
  form_dbra(f);
  if (getenv("JAGC_MIR") && f.name == getenv("JAGC_MIR")) dump_mfunc(f);
  // gcse_mul (experiment, JAGC_GMUL): allocate; JAGC_GMUL=2: if a shared product register was spilled (then
  // every computation stores too), withdraw that key and allocate again until only kept ones remain
  // Default 2; JAGC_GMUL=0 off, 1 also keeps spilled product registers
  const char* gm0 = getenv("JAGC_GMUL");
  const std::string gm = gm0 ? gm0 : "2";
  if (gm == "0") {
    RA ra(f);
    return ra.run(err);
  }
  const bool keep_only_reg = gm == "2";
  const MFunc save = f;
  std::set<std::string> excl;
  for (int pass = 0; pass < 6; ++pass) {
    std::map<int, std::string> vps;
    std::map<std::string, double> kr;
    int n = gcse_mul(f, excl, vps, &kr);
    if (n && !getenv("JAGC_NODCE"))
      for (int k = 0; k < 4 && dead_defs_once(f); ++k) {}
    RA ra(f);
    for (auto& [v, k] : vps) ra.watch.insert(v);
    if (!ra.run(err)) return false;
    if (getenv("JAGC_GMULDBG") && n)
      fprintf(stderr, "gmul %s pass %d: %d sites, %zu registers, %zu spilled\n", f.name.c_str(), pass, n, vps.size(),
              ra.watch_spilled.size());
    // Keep a spilled product register if the estimated reuse exceeds the computations by
    // JAGC_GMULSR (load 12..16 cycles instead of muls.w up to 70). Default 0 = off: 0.5 and 0.3
    // were worse on a large C game (298,673 instead of 297,635 minimum cycles); no key there reaches 2.
    static const double sr = getenv("JAGC_GMULSR") ? atof(getenv("JAGC_GMULSR")) : 0.0;
    std::vector<int> drop;
    for (int v : ra.watch_spilled) {
      if (getenv("JAGC_GMULDBG")) fprintf(stderr, "  spilled %s ratio %.2f\n", vps.at(v).c_str(), kr[vps.at(v)]);
      if (sr <= 0 || kr[vps.at(v)] < sr) drop.push_back(v);
    }
    if (!keep_only_reg || drop.empty()) return true;
    for (int v : drop) excl.insert(vps.at(v));
    f = save;
  }
  f = save;
  RA ra(f);
  return ra.run(err);
}

}  // namespace jagc
