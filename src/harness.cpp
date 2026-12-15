#include "harness.h"
#include <cstdint>
#include <algorithm>
#include <sstream>

namespace jc {

namespace {

constexpr uint32_t kRes = 0x1F0000;  // lab main.s RES: 4 longwords per test
constexpr uint32_t kVal = 0x1F8000;  // lab main.s VAL: 4 longwords per test

Ins I(Op o, int rs, int rd, int32_t imm = 0) { return mk(o, rs, rd, imm); }
Ins Isym(Op o, const std::string& s, int rd) {
    Ins i = mk(o, -1, rd);
    i.sym = s;
    return i;
}
Ins Ijr(int cc, const std::string& s) {
    Ins i = mk(Op::JR, -1, -1);
    i.cc = cc;
    i.sym = s;
    return i;
}
Ins Ijump(int cc, int rs) {
    Ins i = mk(Op::JUMP, rs, -1);
    i.cc = cc;
    return i;
}

// value of a test argument: number or &data / data name.
bool arg_value(const Unit& u, const Expr& e, uint32_t& v, std::string& sym) {
    if (e.k == Expr::Num) {
        v = uint32_t(e.num);
        return true;
    }
    if (e.k == Expr::Unary && e.op == "-" && e.a && e.a->k == Expr::Num) {
        v = uint32_t(-e.a->num);
        return true;
    }
    if (e.k == Expr::AddrOf || e.k == Expr::Var) {
        for (const Data& d : u.data)
            if (d.name == e.name) {
                sym = d.name;
                return true;
            }
    }
    return false;
}

}  // namespace

Harness make_harness(const Unit& u, const std::vector<Compiled>& fs, Cpu cpu) {
    Harness h;
    const bool gpu = cpu == Cpu::Gpu;
    const std::string RAM = gpu ? "G_RAM" : "D_RAM", CTRL = gpu ? "G_CTRL" : "D_CTRL",
                      DIVC = gpu ? "G_DIVCTRL" : "D_DIVCTRL";
    const uint32_t org = gpu ? 0xF03000 : 0xF1B000, limit = gpu ? 0xF03E00 : 0xF1CE00;
    const uint32_t tscr = gpu ? 0xF03FB0 : 0xF1CFB0;  // start stamp in local RAM (as in the lab's RISC generator)
    Program& p = h.prog;
    p.cpu = cpu;
    p.org = org;

    // tests of this CPU
    std::vector<const Test*> tests;
    for (const Test& t : u.tests) {
        const Func* f = nullptr;
        for (const Compiled& c : fs)
            if (c.src->name == t.func) f = c.src;
        if (!f) {
            bool other = false;
            for (const Func& g : u.funcs) other |= g.name == t.func;
            if (!other) throw CompileError(t.line, "test: unknown function " + t.func);
            continue;
        }
        if (f->cpu != cpu) continue;
        if (t.args.size() != f->params.size()) throw CompileError(t.line, "test: wrong number of arguments");
        if (f->overlay)
            throw CompileError(t.line, "test: " + f->name + " is an overlay; test it through a caller (which loads it)");
        tests.push_back(&t);
    }

    // group prologue (as in the generator): result pointer, VC/HC addresses, masks; plus DIVCTRL = 0 (integer).
    p.label("jc_grp");
    // result pointer in local RAM at tscr+8 instead of r15: the compiler allocates r0..r19
    p.ins(I(Op::MOVEI, -1, 24, int32_t(kRes)));
    p.ins(I(Op::MOVEI, -1, 23, int32_t(tscr + 8)));
    p.ins(I(Op::STORE, 23, 24));
    p.ins(Isym(Op::MOVEI, "VC", 21));
    p.ins(Isym(Op::MOVEI, "HC", 22));
    p.ins(I(Op::MOVEI, -1, 26, 0x7FF));
    p.ins(I(Op::MOVEI, -1, 27, 80));  // VC_START: half line 80
    p.ins(Isym(Op::MOVEI, DIVC, 23));
    p.ins(I(Op::MOVEQ, -1, 24, 0));
    p.ins(I(Op::STORE, 23, 24));
    // copy DRAM data to its fixed addresses (before the measurements). Loading directly after each STORE protects
    // Jerry's longwords and does not hurt Tom.
    {
        Program q;
        append_data(q, u, cpu);
        p.ext = q.ext;
    }
    for (size_t k = 0; k < p.ext.size(); ++k) {
        const ExtData& d = p.ext[k];
        if (d.v.empty()) continue;
        const std::string L = "jc_di" + std::to_string(k);
        p.comment("initial values of " + d.name + " to DRAM");
        p.ins(Isym(Op::MOVEI, "jc_dinit_" + d.name, 1));
        p.ins(I(Op::MOVEI, -1, 2, int32_t(d.addr)));
        p.ins(I(Op::MOVEI, -1, 3, int32_t(d.v.size())));
        p.ins(I(Op::LOAD, 1, 4));
        p.label(L);
        p.ins(I(Op::ADDQT, -1, 1, 4));
        p.ins(I(Op::STORE, 2, 4));
        p.ins(I(Op::LOAD, 1, 4));
        p.ins(I(Op::ADDQT, -1, 2, 4));
        p.ins(I(Op::SUBQ, -1, 3, 1));
        p.ins(Ijr(cc::NE, L));
        p.ins(I(Op::NOP, -1, -1));
    }

    // overlay images into DRAM (from the 68000 data jc_oimg_NAME, length jc_ovln_NAME)
    std::vector<std::string> ovl;
    for (const Compiled& c : fs)
        if (c.src->cpu == cpu && c.src->overlay) ovl.push_back(c.src->name);
    for (const std::string& n : ovl) {
        const std::string L = "jc_oi_" + n;
        p.comment("image of overlay " + n + " to DRAM");
        p.ins(Isym(Op::MOVEI, "jc_oimg_" + n, 1));
        p.ins(Isym(Op::MOVEI, "jc_ovl_" + n, 2));
        p.ins(Isym(Op::MOVEI, "jc_ovln_" + n, 3));
        p.ins(I(Op::LOAD, 1, 4));
        p.label(L);
        p.ins(I(Op::ADDQT, -1, 1, 4));
        p.ins(I(Op::STORE, 2, 4));
        p.ins(I(Op::LOAD, 1, 4));
        p.ins(I(Op::ADDQT, -1, 2, 4));
        p.ins(I(Op::SUBQ, -1, 3, 1));
        p.ins(Ijr(cc::NE, L));
        p.ins(I(Op::NOP, -1, -1));
    }

    // iterations per test; one empty loop at the end for every number except 256
    const int nreal = int(tests.size()) + 1;
    std::vector<int> npass(size_t(nreal), kPasses), nempty(size_t(nreal), 0);
    for (int k = 1; k < nreal; ++k) {
        const int n = tests[size_t(k - 1)]->passes;
        npass[size_t(k)] = n;
        if (n == kPasses) continue;
        int e = -1;
        for (size_t j = size_t(nreal); j < npass.size(); ++j)
            if (npass[j] == n) e = int(j);
        if (e < 0) {
            e = int(npass.size());
            npass.push_back(n);
            nempty.push_back(e);
        }
        nempty[size_t(k)] = e;
    }
    const int ntests = int(npass.size());
    for (int k = 0; k < ntests; ++k) {
        const Test* t = k && k < nreal ? tests[size_t(k - 1)] : nullptr;
        const std::string K = std::to_string(k);
        p.comment(t ? "--- test " + K + ": " + t->text : "--- test " + K + ": empty loop, " + std::to_string(npass[size_t(k)]) + " passes");
        if (!ovl.empty()) {  // every test starts without a loaded overlay, like the simulator
            p.ins(Isym(Op::MOVEI, std::string("jc_ovl_cur") + p.ovl_sfx(), 29));
            p.ins(I(Op::MOVEQ, -1, 28, 0));
            p.ins(I(Op::STORE, 29, 28));
        }
        p.ins(I(Op::MOVEI, -1, 20, npass[size_t(k)]));
        p.ins(Isym(Op::MOVEI, "jc_tstart", 29));
        p.ins(I(Op::MOVEPC, -1, 30));
        p.ins(Ijump(cc::T, 29));
        p.ins(I(Op::ADDQT, -1, 30, 6));
        p.label("jc_t" + K + "_pre");
        if (t) p.ins(Isym(Op::MOVEI, t->func, 28));
        p.ins(Isym(Op::MOVEI, "jc_t" + K + "_loop", 31));
        p.label("jc_t" + K + "_loop");
        if (t) {
            for (size_t a = 0; a < t->args.size(); ++a) {
                uint32_t v = 0;
                std::string sym;
                if (!arg_value(u, *t->args[a], v, sym))
                    throw CompileError(t->line, "test: arguments must be numbers or data names");
                if (!sym.empty()) p.ins(Isym(Op::MOVEI, sym, int(a)));
                else if (v <= 31) p.ins(I(Op::MOVEQ, -1, int(a), int32_t(v)));
                else p.ins(I(Op::MOVEI, -1, int(a), int32_t(v)));
            }
            p.ins(I(Op::MOVEPC, -1, 30));
            p.ins(Ijump(cc::T, 28));
            p.ins(I(Op::ADDQT, -1, 30, 6));
        }
        p.ins(I(Op::SUBQ, -1, 20, 1));
        p.ins(Ijump(cc::NE, 31));
        p.ins(I(Op::NOP, -1, -1));
        p.label("jc_t" + K + "_post");
        p.ins(Isym(Op::MOVEI, "jc_tend", 29));
        p.ins(I(Op::MOVEPC, -1, 30));
        p.ins(Ijump(cc::T, 29));
        p.ins(I(Op::ADDQT, -1, 30, 6));
        p.ins(I(Op::MOVEI, -1, 29, int32_t(kVal + 16u * uint32_t(k))));
        p.ins(I(Op::STORE, 29, 0));
        if (gpu) {
            // Outside the measurement wait for the blitter (B_CMD bit 0 = done, TRM p. 54) so that the next
            // test does not write blitter registers while a blit of the previous one is still running.
            const std::string W = "jc_bw" + K;
            p.ins(I(Op::MOVEI, -1, 29, int32_t(0xF02238)));
            p.label(W);
            p.ins(I(Op::LOAD, 29, 28));
            p.ins(I(Op::BTST, -1, 28, 0));
            p.ins(Ijr(cc::EQ, W));
            p.ins(I(Op::NOP, -1, -1));
        }
    }
    // end of the group: CPUINT, GO off (the lab's main.s waits for it).
    p.ins(Isym(Op::MOVEI, CTRL, 1));
    p.ins(I(Op::MOVEQ, -1, 0, 2));
    p.ins(I(Op::STORE, 1, 0));
    p.ins(I(Op::NOP, -1, -1));
    p.ins(I(Op::NOP, -1, -1));
    p.label("jc_hang");
    p.ins(Ijr(cc::T, "jc_hang"));
    p.ins(I(Op::NOP, -1, -1));

    // t_start: wait for VC = 80, then store the stamp VC/HC (read VC twice) in local RAM.
    p.comment("t_start / t_end: timestamps (VC, HC, VC; half line 80)");
    p.label("jc_tstart");
    p.label("jc_w1");
    p.ins(I(Op::LOADW, 21, 24));
    p.ins(I(Op::AND, 26, 24));
    p.ins(I(Op::CMP, 27, 24));
    p.ins(Ijr(cc::NE, "jc_w1"));
    p.ins(I(Op::NOP, -1, -1));
    p.label("jc_s1");
    p.ins(I(Op::LOADW, 21, 28));
    p.ins(I(Op::LOADW, 22, 29));
    p.ins(I(Op::LOADW, 21, 23));
    p.ins(I(Op::CMP, 23, 28));
    p.ins(Ijr(cc::NE, "jc_s1"));
    p.ins(I(Op::NOP, -1, -1));
    p.ins(I(Op::MOVEI, -1, 23, int32_t(tscr)));
    p.ins(I(Op::STORE, 23, 28));
    p.ins(I(Op::ADDQT, -1, 23, 4));
    p.ins(I(Op::STORE, 23, 29));
    p.ins(Ijump(cc::T, 30));
    p.ins(I(Op::NOP, -1, -1));
    p.label("jc_tend");
    p.label("jc_s2");
    p.ins(I(Op::LOADW, 21, 24));
    p.ins(I(Op::LOADW, 22, 25));
    p.ins(I(Op::LOADW, 21, 23));
    p.ins(I(Op::CMP, 23, 24));
    p.ins(Ijr(cc::NE, "jc_s2"));
    p.ins(I(Op::NOP, -1, -1));
    p.ins(I(Op::MOVEI, -1, 23, int32_t(tscr)));
    p.ins(I(Op::LOAD, 23, 28));
    p.ins(I(Op::ADDQT, -1, 23, 4));
    p.ins(I(Op::LOAD, 23, 29));
    p.ins(I(Op::ADDQT, -1, 23, 4));
    p.ins(I(Op::LOAD, 23, 31));  // result pointer (r31; every test sets it anew before its loop)
    for (int r : {28, 29, 24, 25}) {
        p.ins(I(Op::STORE, 31, r));
        p.ins(I(Op::ADDQ, -1, 31, 4));
    }
    p.ins(Ijump(cc::T, 30));
    p.ins(I(Op::STORE, 23, 31));

    // functions and data
    for (const Compiled& c : fs)
        if (c.src->cpu == cpu && !c.src->overlay) {
            p.comment("jc function " + c.src->name);
            append(p, c);
        }
    {
        // local data (the DRAM data are already in p.ext)
        Program q;
        append_data(q, u, cpu);
        for (const Line& l : q.lines) p.lines.push_back(l);
    }
    append_overlays(p, fs, cpu, dram_end(p));
    p.align4();
    p.assign();
    if (p.end > limit) {
        char b[160];
        std::snprintf(b, sizeof b, "measurement program too large: %u bytes, %u free in local RAM (rest for timestamps)",
                      unsigned(p.end - org), unsigned(limit - org));
        throw TooBig(cpu == Cpu::Dsp, uint32_t(p.end - limit), b);
    }

    // prediction: 256 (or passes) iterations and one iteration per test in the simulator.
    for (int k = 0; k < ntests; ++k) {
        const Test* t = k && k < nreal ? tests[size_t(k - 1)] : nullptr;
        const std::string K = std::to_string(k);
        Pred pr;
        pr.k = k;
        pr.passes = npass[size_t(k)];
        pr.empty = nempty[size_t(k)];
        if (t) {
            pr.func = t->func;
            pr.text = t->text;
            pr.line = t->line;
            pr.has_expect = t->has_expect;
            pr.expect = uint32_t(t->expect);
        }
        uint32_t regs[32] = {};
        regs[20] = uint32_t(pr.passes);
        IssResult a = run_iss(p, "jc_t" + K + "_pre", "jc_t" + K + "_post", regs);
        if (!a.ok) throw CompileError(t ? t->line : 0, "Simulator: " + a.err);
        pr.loop = a.st.cycles;
        // the measurement must end before half line 520 (start 80, 845 cycles per half line NTSC)
        if (a.st.cycles > (520 - 80 - 8) * 845.0)
            throw CompileError(t ? t->line : 0, "test too long for the measurement method: " + std::to_string(pr.passes) + " iterations take " +
                                                    std::to_string(int64_t(a.st.cycles)) + " cycles, at most " +
                                                    std::to_string((520 - 80 - 8) * 845) + "; reduce the count or use `passes N`");
        pr.r0_last = a.r[0];
        regs[20] = 1;
        IssResult b = run_iss(p, "jc_t" + K + "_pre", "jc_t" + K + "_post", regs);
        if (!b.ok) throw CompileError(t ? t->line : 0, "Simulator: " + b.err);
        pr.one = b.st.cycles;
        pr.r0_first = b.r[0];
        for (const std::string& hw : a.hw) b.hw.push_back(hw);
        pr.first = std::move(b);
        h.preds.push_back(std::move(pr));
    }

    std::ostringstream o;
    o << "; " << (gpu ? "gpu" : "dsp") << " measurement program by jagcc from " << u.file << ". Do not edit by hand.\n"
      << "\n\n"
      << "\t.include \"jaguar.inc\"\n\n\t.68000\n\t.data\n\t.long\n"
      << "tst_cpu::\t.dc.l\t" << (gpu ? 0 : 1) << "\n"
      << "tst_ram::\t.dc.l\t" << RAM << "\n"
      << "tst_ctrl::\t.dc.l\t" << CTRL << "\n"
      << "tst_pc::\t.dc.l\t" << CTRL << "-4\n"
      << "tst_vals::\t.dc.l\t1\n"
      << "test_groups::\n\t.dc.l\tjc_g0, jc_g0_end-" << RAM << ", 0, " << ntests << ", 0\n\t.dc.l\t0\n\n"
      << "\t.long\njc_g0:\n\t" << (gpu ? ".gpu" : ".dsp") << "\n\t.org\t" << RAM << "\n"
      << p.text(&u) << "jc_g0_end:\n"
      << "\t.assert\tjc_g0_end <= $" << std::hex << std::uppercase << limit << "\n"
      << "\t.68000\n";
    for (const Overlay& v : p.ovls)
        o << "\t.phrase\njc_oimg_" << v.func << ":\t; overlay " << v.id << "\n\t" << (gpu ? ".gpu" : ".dsp")
          << "\n\t.org\tjc_ovl_area" << p.ovl_sfx() << "\n" << p.ovl_text(&u, v.id) << "\t.68000\n";
    for (const ExtData& d : p.ext) {
        o << "\t.long\njc_dinit_" << d.name << ":\t; initial values of " << d.name << " (DRAM $" << d.addr << ")\n";
        for (size_t k = 0; k < d.v.size(); k += 8) {
            o << "\tdc.l\t";
            for (size_t j = k; j < std::min(d.v.size(), k + 8); ++j) o << (j > k ? "," : "") << "$" << d.v[j];
            o << "\n";
        }
    }
    h.text = o.str();
    return h;
}

std::vector<Compiled> compile_auto(const Unit& u, const CompileOpts& base) {
    struct V {
        const char* name;
        void (*set)(CompileOpts&);
    };
    static const V vs[] = {
        {"baseline", [](CompileOpts&) {}},
        {"unrolled", [](CompileOpts& o) { o.unroll = true; }},
        {"no pointer induction", [](CompileOpts& o) { o.induce = false; }},
        {"no scheduler", [](CompileOpts& o) { o.schedule = false; }},
        {"base register", [](CompileOpts& o) { o.index = true; }},
        // smallest form for the size budget (movei in the loop instead of the prologue, jr instead of jump)
        {"small", [](CompileOpts& o) { o.hoist = false; o.jump_reg = false; }},
        {"constants in bank 1", [](CompileOpts& o) { o.bank_const = true; }},
        // held loads from local RAM (worth it for fields read several times, otherwise it costs a move)
        {"base register, local loads held", [](CompileOpts& o) { o.index = true; o.hold_local = true; }},
        {"base register without loop pointer", [](CompileOpts& o) { o.index = true; o.no_shared = true; }},
    };
    std::vector<Compiled> fs;
    for (const Func& f : u.funcs) fs.push_back(compile_func(u, f, base));
    for (size_t k = 0; k < fs.size(); ++k) {
        const Func& f = *fs[k].src;
        bool tested = false;
        for (const Test& t : u.tests) tested |= t.func == f.name;
        fs[k].variant = vs[0].name;
        if (!tested) {
            fs[k].why = "no test line: baseline";
            continue;
        }
        double best = -1;
        Compiled pick;
        std::vector<std::pair<std::string, double>> tried;
        std::vector<Compiled::Alt> alts;
        auto trial = [&](const std::string& name, const CompileOpts& o) {
            double cost = -1;
            Compiled c;
            try {
                c = compile_func(u, f, o);
                std::vector<Compiled> tr = fs;
                tr[k] = c;
                bool calls = false;  // compare masks and bank ranges of the probe
                for (const Compiled& x : tr) calls |= !x.mf.calls.empty();
                if (calls) {
                    settle_calls(u, tr);
                    c = tr[k];
                }
                const Harness h = make_harness(u, tr, f.cpu);
                cost = 0;
                for (const Pred& p : h.preds) {
                    if (!p.k || p.func != f.name) continue;
                    if (!p.first.hw.empty() || (p.has_expect && p.r0_first != p.expect)) {
                        cost = -1;  // wrong value or hardware error: discard the variant
                        break;
                    }
                    cost += per_call(h, p);
                }
            } catch (const CompileError&) {
                cost = -1;
            }
            tried.emplace_back(name, cost);
            if (cost >= 0) {
                Compiled::Alt a;
                a.name = name;
                a.cycles = cost;
                a.bytes = code_bytes(c);
                a.lines = c.lines;
                a.mf = c.mf;
                a.opts = c.opts;
                alts.push_back(std::move(a));
            }
            if (cost >= 0 && (best < 0 || cost < best - 1e-6)) {
                best = cost;
                pick = c;
                pick.variant = name;
                return true;
            }
            return false;
        };
        const V* best_v = nullptr;
        for (const V& v : vs) {
            CompileOpts o = base;
            v.set(o);
            if (trial(v.name, o)) best_v = &v;
        }
        // the best variant additionally with a base register (the switches act independently of each other)
        if (best_v && !base.index && std::string(best_v->name) != "base register" &&
            std::string(best_v->name) != "baseline") {
            CompileOpts o = base;
            best_v->set(o);
            o.index = true;
            trial(std::string(best_v->name) + " with base register", o);
            o.no_shared = true;   // base register as before, without a shared loop pointer
            trial(std::string(best_v->name) + " with base register, no loop pointer", o);
        }
        // likewise with constants in bank 1 (effective only under register pressure)
        if (best_v && !base.bank_const && std::string(best_v->name) != "constants in bank 1" &&
            std::string(best_v->name) != "baseline") {
            CompileOpts o = base;
            best_v->set(o);
            o.bank_const = true;
            trial(std::string(best_v->name) + " with constants in bank 1", o);
        }
        if (best >= 0) {
            fs[k] = pick;
            fs[k].why = "fewest cycles over the test lines";
        } else {
            fs[k].why = "no variant ran: baseline";
        }
        fs[k].tried = tried;
        fs[k].alts = std::move(alts);
    }
    settle_calls(u, fs);
    return fs;
}

}  // namespace jc
