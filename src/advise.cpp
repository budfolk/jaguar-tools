#include "advise.h"
#include <cstdint>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <set>
#include <sstream>
#include "build.h"
#include "harness.h"
#include "timing.h"

namespace jc {

namespace {

constexpr double kClock = 26590906.0;  // NTSC system clock

struct Run {
    std::vector<Compiled> fs;
    std::vector<Harness> hs;
};

Run compile_run(const Unit& u, const CompileOpts& o, bool autov) {
    Run r;
    if (autov) r.fs = compile_auto(u, o);
    else
        for (const Func& f : u.funcs) r.fs.push_back(compile_func(u, f, o));
    if (!autov) settle_calls(u, r.fs);
    for (Cpu cpu : {Cpu::Gpu, Cpu::Dsp}) {
        bool any = false;
        for (const Test& t : u.tests)
            for (const Compiled& c : r.fs) any |= c.src->name == t.func && c.src->cpu == cpu;
        if (any) r.hs.push_back(make_harness(u, r.fs, cpu));
    }
    return r;
}

struct TestRun {
    double per_call = 0;  // Clocks per call in the measurement frame (256 iterations minus the empty loop)
    const Pred* p = nullptr;
    Cpu cpu = Cpu::Gpu;
};

std::map<int, TestRun> by_line(const Run& r) {
    std::map<int, TestRun> m;
    for (const Harness& h : r.hs)
        for (const Pred& p : h.preds) {
            if (!p.k || p.func.empty()) continue;
            m[p.line] = {per_call(h, p), &p, h.prog.cpu};
        }
    return m;
}

std::string f2(double v) {
    char b[32];
    std::snprintf(b, sizeof b, "%.2f", v);
    return b;
}
std::string f0(double v) {
    char b[32];
    std::snprintf(b, sizeof b, "%.0f", v);
    return b;
}
std::string pct(double part, double whole) {
    char b[32];
    std::snprintf(b, sizeof b, "%.0f %%", whole > 0 ? 100.0 * part / whole : 0.0);
    return b;
}

// Blit cost in clocks (model blit_cost in timing.cpp)
double blit_takte(BlitMem s, BlitMem d, int longs) {
    int64_t pl = 0, fx = 0;
    const char* note = nullptr;
    if (!blit_cost(s, d, false, pl, fx, note)) return -1;
    return (double(fx) + double(pl) * longs) / kC;
}

// Fetching n longwords from DRAM into local RAM (and back) as a small jc program in the simulator: Tom's
// instructions for blit_copy, the blit (model blit_cost) and the wait. Jerry's RAM is filled by Tom's blitter
// (the blitter is driven by Tom only).
double fetch_cost(Cpu cpu, int n, bool back) {
    const int k = (n + 1) & ~1;  // Phrase mode: even count
    const std::string N = std::to_string(k);
    std::string src;
    if (cpu == Cpu::Gpu)
        src = "gpu fn jc_holen(d: *local u32, s: *dram u32) { blit_copy(d, s, " + N + "); " +
              (back ? "blit_copy(s, d, " + N + "); " : std::string()) + "blit_wait(); }\n"
              "data jc_d: local u32[" + N + "];\n";
    else
        src = "gpu fn jc_holen(s: *dram u32) { let d: *io u32 = $F1B000; blit_copy(d, s, " + N + "); " +
              (back ? "blit_copy(s, d, " + N + "); " : std::string()) + "blit_wait(); }\n";
    src += "data jc_s: dram u32[" + N + "];\n";
    src += cpu == Cpu::Gpu ? "test jc_holen(jc_d, jc_s);\n" : "test jc_holen(jc_s);\n";
    try {
        const Unit u = parse("holen.jc", src);
        const Run r = compile_run(u, CompileOpts{}, false);
        for (const auto& [ln, tr] : by_line(r)) return tr.per_call;
    } catch (const CompileError&) {
    }
    double f = blit_takte(BlitMem::Dram, cpu == Cpu::Gpu ? BlitMem::TomMirror : BlitMem::JerryRam, k);
    if (back) f += blit_takte(cpu == Cpu::Gpu ? BlitMem::TomRam : BlitMem::JerryRam, BlitMem::Dram, k);
    return f;
}

}  // namespace

void apply_local(Unit& u, const std::string& name) {
    Data* d = nullptr;
    for (Data& x : u.data)
        if (x.name == name) d = &x;
    if (!d || d->space != Space::Dram) throw CompileError(0, "--local " + name + ": no DRAM data of that name");
    d->space = Space::Local;
    for (const Test& t : u.tests)
        for (size_t i = 0; i < t.args.size(); ++i) {
            const Expr& e = *t.args[i];
            if (!((e.k == Expr::Var || e.k == Expr::AddrOf) && e.name == name)) continue;
            for (Func& f : u.funcs)
                if (f.name == t.func && i < f.params.size() && f.params[i].ty.k == Type::Ptr &&
                    f.params[i].ty.space == Space::Dram)
                    f.params[i].ty.space = Space::Local;
        }
}

Advice advise(const std::string& file, const std::string& text, const CompileOpts& o, bool autov) {
    Advice out;
    std::ostringstream m;
    const Unit u = parse(file, text);
    const Run base = compile_run(u, o, autov);
    const auto runs = by_line(base);
    m << "# jagcc advisor: " << file << "\n\n"
      << "Profiles and what-if from the simulator (timing model from silicon). Cycles are "
         "system clocks (26.59 MHz NTSC)."
         "\n";

    // ---------------------------------------------------------------- Size
    std::map<std::string, std::set<Cpu>> users;
    std::map<Cpu, int> code;
    for (const Compiled& c : base.fs) {
        for (const Line& l : c.lines)
            if (l.k == Line::K::Ins) {
                code[c.src->cpu] += 2 * l.ins.in().words;
                if (!l.ins.sym.empty()) users[l.ins.sym].insert(c.src->cpu);
            }
    }
    for (const Test& t : u.tests)  // Data used as a test argument belongs to the processor of the function
        for (const auto& a : t.args)
            if (a->k == Expr::Var || a->k == Expr::AddrOf)
                for (const Func& f : u.funcs)
                    if (f.name == t.func) users[a->name].insert(f.cpu);
    std::map<Cpu, int> ldata;
    for (const Data& d : u.data)
        if (d.space == Space::Local) {
            const auto it = users.find(d.name);
            const std::set<Cpu> cs = it == users.end() ? std::set<Cpu>{Cpu::Gpu} : it->second;
            for (Cpu c : cs) ldata[c] += (4 * d.count + 7) & ~7;
        }
    // Space: 4 KB / 8 KB, in the program build 48 bytes of mailbox at the end
    std::map<Cpu, int> freeb;
    m << "\n## Profile: size in local RAM\n\n| Processor | Code | Local data | Free up to the mailbox |\n"
         "|---|---:|---:|---:|\n";
    for (Cpu c : {Cpu::Gpu, Cpu::Dsp}) {
        if (!code.count(c) && !ldata.count(c)) continue;
        const int cap = (c == Cpu::Gpu ? 4096 : 8192) - 48;
        freeb[c] = cap - code[c] - ldata[c];
        m << "| " << (c == Cpu::Gpu ? "Tom (4096)" : "Jerry (8192)") << " | " << code[c] << " | " << ldata[c] << " | "
          << freeb[c] << (freeb[c] < 0 ? " TOO LARGE" : "") << " |\n";
    }

    // ---------------------------------------------------------------- Wait time per test
    if (!runs.empty()) {
        m << "\n## Profile: where the cycles go (one call)\n\n"
             "| Test | Cycles per call | Waiting for bus and external loads | ALU chains | Division | Branches | "
             "External loads / stores |\n|---|---:|---:|---:|---:|---:|---:|\n";
        for (const auto& [ln, tr] : runs) {
            const IssStats& st = tr.p->first.st;
            auto S = [&](Stall s) { return st.stall[size_t(s)]; };
            const double ext = S(Stall::RegExt) + S(Stall::Bus) + S(Stall::Mem);
            const double chain = S(Stall::Port) + S(Stall::Reg) + S(Stall::RegLoad) + S(Stall::RegMove) +
                                 S(Stall::StoreData) + S(Stall::Flags);
            const double div = S(Stall::RegDiv) + S(Stall::DivQueue);
            m << "| `" << tr.p->text << "` | " << f2(tr.per_call) << " | " << pct(ext, st.cycles) << " | "
              << pct(chain, st.cycles) << " | " << pct(div, st.cycles) << " | " << pct(S(Stall::Jump), st.cycles)
              << " | " << st.ext_loads << " / " << st.ext_stores << " |\n";
        }
        m << "\nShares of the cycles of one call without measurement frame. External waiting above 30 %: move data into "
             "local RAM (below) or start loads earlier.\n";
    }

    // ---------------------------------------------------------------- Interrupt load
    bool has_irq = false;
    for (const Func& f : u.funcs) has_irq |= f.irq >= 0;
    if (has_irq) {
        try {
            const Build b = make_build(u, base.fs, {}, file);
            m << "\n## Profile: interrupt load\n\n| Handler | Processor | Cycles per interrupt | Rate | Load |\n"
                 "|---|---|---:|---:|---:|\n";
            for (const BuildMain& bm : b.mains) {
                if (bm.irq < 0) continue;
                const Func* f = nullptr;
                for (const Func& g : u.funcs)
                    if (g.name == bm.func) f = &g;
                // Body with frame (simulator) + 37 clocks per interrupt (empty handler with 13 instructions;
                // upper bound, because the frame is already included)
                const double per = bm.cycles + 37.0;
                double rate = 0;
                if (f && f->period) {
                    const bool i2s = f->cpu == Cpu::Dsp && f->irq == 1;
                    rate = i2s ? kClock / (64.0 * std::lround(kClock / (64.0 * f->period))) : kClock / f->period;
                }
                m << "| " << bm.func << " | " << (bm.cpu == Cpu::Gpu ? "Tom" : "Jerry") << " | " << f0(per) << " | "
                  << (rate > 0 ? f0(rate) + " Hz" : std::string("per event")) << " | "
                  << (rate > 0 ? pct(per * rate, kClock) : std::string("-")) << " |\n";
            }
            m << "\nCycles per interrupt: body with frame from the simulator plus 37 (upper bound). "
                 "Jerry audio: several samples per interrupt from a buffer share the 37 (chapter 9).\n";
        } catch (const CompileError& e) {
            m << "\n## Profile: interrupt load\n\nnot computed: " << e.what() << "\n";
        }
    }

    // ---------------------------------------------------------------- Variants
    bool any_var = false;
    for (const Compiled& c : base.fs) any_var |= !c.tried.empty();
    if (any_var) {
        m << "\n## What if: compilation variants (sum of the test lines per function)\n\n"
             "| Function | Chosen | Baseline | Variants | Gain over baseline |\n|---|---|---:|---|---:|\n";
        for (const Compiled& c : base.fs) {
            if (c.tried.empty()) continue;
            double grund = -1, best = -1;
            std::string vs;
            for (const auto& [n, t] : c.tried) {
                if (n == "baseline") grund = t;
                if (n == c.variant) best = t;
                vs += (vs.empty() ? "" : ", ") + n + " " + (t < 0 ? std::string("rejected") : f2(t));
            }
            m << "| " << c.src->name << " | " << c.variant << " | " << (grund < 0 ? std::string("-") : f2(grund))
              << " | " << vs << " | "
              << (grund > 0 && best >= 0 ? pct(grund - best, grund) + " (" + f2(grund - best) + ")" : std::string("-"))
              << " |\n";
        }
    }

    // ---------------------------------------------------------------- Placement
    std::set<std::string> cands;
    for (const Test& t : u.tests)
        for (const auto& a : t.args)
            if (a->k == Expr::Var || a->k == Expr::AddrOf)
                for (const Data& d : u.data)
                    if (d.name == a->name && d.space == Space::Dram) cands.insert(d.name);
    // Also DRAM data that functions use directly by name (structure tables), up to 1024 longwords
    for (const Data& d : u.data)
        if (d.space == Space::Dram && d.count <= 1024) cands.insert(d.name);
    if (!cands.empty()) {
        m << "\n## What if: DRAM data in local RAM\n\n"
             "| Data | Test | Now | Local | Gain per call | Fetch (and write back), Tom with blitter | Pays off after |\n"
             "|---|---|---:|---:|---:|---:|---|\n";
        std::vector<std::string> notes;
        for (const std::string& name : cands) {
            const Data* d = nullptr;
            for (const Data& x : u.data)
                if (x.name == name) d = &x;
            try {
                Unit v = parse(file, text);
                apply_local(v, name);
                const Run alt = compile_run(v, o, autov);
                const auto ar = by_line(alt);
                double best_gain = 0;
                for (const Test& t : u.tests) {
                    bool uses = false;
                    for (const auto& a : t.args) uses |= (a->k == Expr::Var || a->k == Expr::AddrOf) && a->name == name;
                    if (!runs.count(t.line) || !ar.count(t.line)) continue;
                    const TestRun& A = runs.at(t.line);
                    const TestRun& B = ar.at(t.line);
                    // used directly: the clocks change with the location of the data
                    if (!uses && std::fabs(A.per_call - B.per_call) < 0.005) continue;
                    const double gain = A.per_call - B.per_call;
                    // Fetch: Tom through the write mirror, Jerry's RAM by Tom's blitter; back if the test writes
                    // outward. Computed as a small program in the simulator (instructions, blit, wait).
                    const bool writes = A.p->first.st.ext_stores > 0;
                    const double fetch = fetch_cost(A.cpu, d->count, writes);
                    const bool fits = freeb.count(A.cpu) && freeb[A.cpu] >= ((4 * d->count + 7) & ~7);
                    std::string worth;
                    if (!fits) worth = "does not fit (" + std::to_string(4 * d->count) + " bytes)";
                    else if (gain <= 0) worth = "never";
                    else {
                        const int k = int(std::ceil(fetch / gain));
                        worth = std::to_string(k) + (k == 1 ? " call" : " calls");
                    }
                    m << "| " << name << " (" << d->count << " longwords) | `" << A.p->text << "` | " << f2(A.per_call)
                      << " | " << f2(B.per_call) << " | " << f2(gain) << " (" << pct(gain, A.per_call) << ") | "
                      << f0(fetch) << (writes ? " (with write back)" : "") << " | " << worth << " |\n";
                    if (B.p->r0_first != A.p->r0_first)
                        notes.push_back(name + " in `" + A.p->text + "`: result local " +
                                        std::to_string(B.p->r0_first) + " instead of " + std::to_string(A.p->r0_first));
                    if (fits) best_gain = std::max(best_gain, gain);
                }
                if (best_gain > 0) out.ab += "LOCAL " + name + " " + f2(best_gain) + "\n";
            } catch (const CompileError& e) {
                m << "| " << name << " | not feasible: " << e.what() << " | | | | | |\n";
            }
        }
        m << "\nLocal: the same functions compiled with `" << "--local NAME" << "` (data in the processor's RAM, "
             "pointer arguments `*local`). Fetch: once per change of the data, possible in the background (blit_copy "
             "returns immediately).\n";
        for (const auto& n : notes) m << "- MISMATCH: " << n << "\n";
    }

    // ---------------------------------------------------------------- hot fields
    // Structure tables in DRAM: fields used in loops go into a separate table in local RAM, the rest
    // stays in DRAM. Computed as above: the same functions compiled with --hot and run in the simulator.
    {
        std::ostringstream rows;
        std::vector<std::string> notes;
        for (const Data& d : u.data) {
            if (d.space != Space::Dram || d.rec.empty() || !u.field_use.count(d.name)) continue;
            const Rec* r = nullptr;
            for (const Rec& x : u.recs)
                if (x.name == d.rec) r = &x;
            if (!r) continue;
            const auto& fu = u.field_use.at(d.name);
            std::vector<std::string> hotf;
            std::string cold, uses;
            for (int k = 0; k < int(r->fields.size()) && size_t(k) < fu.size(); ++k) {
                const std::string& fn = r->fields[size_t(k)].first;
                uses += (k ? ", " : "") + fn + " " + std::to_string(fu[size_t(k)].loop) + "/" + std::to_string(fu[size_t(k)].flat);
                if (fu[size_t(k)].loop > 0) hotf.push_back(fn);
                else cold += (cold.empty() ? "" : ", ") + fn;
            }
            if (hotf.empty() || hotf.size() == r->fields.size()) continue;
            std::string hl, arg;
            for (const std::string& f : hotf) hl += (hl.empty() ? "" : ", ") + f, arg += (arg.empty() ? "" : ",") + f;
            const int n = d.count / r->size();
            int hw = n * int(hotf.size());
            try {
                const Unit v = parse(file, text, HotMap{{d.name, hotf}});
                for (const Data& x : v.data)
                    if (x.name == d.name + "__hot") hw = x.count;   // packed: hot fields repacked
                const Run alt = compile_run(v, o, autov);
                const auto ar = by_line(alt);
                double best_gain = 0;
                for (const Test& t : u.tests) {
                    if (!runs.count(t.line) || !ar.count(t.line)) continue;
                    const TestRun& A = runs.at(t.line);
                    const TestRun& B = ar.at(t.line);
                    if (std::fabs(A.per_call - B.per_call) < 0.005) continue;
                    const double gain = A.per_call - B.per_call;
                    const bool fits = freeb.count(A.cpu) && freeb[A.cpu] >= ((4 * hw + 7) & ~7);
                    rows << "| " << d.name << " | " << hl << " | " << (cold.empty() ? "-" : cold) << " | " << hw << " of "
                         << d.count << " | `" << A.p->text << "` | " << f2(A.per_call) << " | " << f2(B.per_call) << " | "
                         << f2(gain) << " (" << pct(gain, A.per_call) << ")" << (fits ? "" : ", does not fit") << " |\n";
                    if (B.p->r0_first != A.p->r0_first)
                        notes.push_back(d.name + " in `" + A.p->text + "`: result with hot fields " +
                                        std::to_string(B.p->r0_first) + " instead of " + std::to_string(A.p->r0_first));
                    if (fits) best_gain = std::max(best_gain, gain);
                }
                if (best_gain > 0) out.ab += "HOT " + d.name + "=" + arg + " " + f2(best_gain) + "\n";
            } catch (const CompileError& e) {
                rows << "| " << d.name << " | " << hl << " | " << cold << " | " << hw << " of " << d.count
                     << " | not feasible: " << e.what() << " | | | |\n";
            }
            notes.push_back(d.name + ": accesses in the source, in loops/outside: " + uses);
        }
        if (!rows.str().empty()) {
            m << "\n## What if: hot fields of a struct table in local RAM\n\n"
                 "| Data | Hot fields (used in loops) | Remaining in DRAM | Local longwords | Test | Now | Hot local | Gain per call |\n"
                 "|---|---|---|---:|---|---:|---:|---:|\n"
              << rows.str()
              << "\nHot: the same functions compiled with `--hot NAME=field,field`: these fields become a table of their "
                 "own in the processor's RAM, the others stay in DRAM as a smaller table. The table may then only be used "
                 "as `NAME[i].field`, not passed as a pointer. Unlike `--local` nothing is fetched or written back: the "
                 "hot fields live in local RAM for good, so the other processor cannot see them.\n";
            for (const auto& n : notes) m << "- " << n << "\n";
        }
    }
    // ---------------------------------------------------------------- packed fields
    // What does packing cost per field? The same functions compiled with this field as its own longword and run.
    {
        std::ostringstream rows;
        for (const Rec& r : u.recs) {
            if (!r.packed()) continue;
            std::vector<std::string> all;
            for (const Field& f : r.fields)
                if (f.bits != 32) all.push_back(f.first);
            auto what_if = [&](const std::string& label, const std::string& bits, const std::vector<std::string>& fs) {
                try {
                    const Unit v = parse(file, text, HotMap{{"wide:" + r.name, fs}});
                    int words = r.size();
                    for (const Rec& x : v.recs)
                        if (x.name == r.name) words = x.size();
                    const Run alt = compile_run(v, o, autov);
                    const auto ar = by_line(alt);
                    for (const Test& t : u.tests) {
                        if (!runs.count(t.line) || !ar.count(t.line)) continue;
                        const TestRun& A = runs.at(t.line);
                        const TestRun& B = ar.at(t.line);
                        if (std::fabs(A.per_call - B.per_call) < 0.005) continue;
                        const double gain = A.per_call - B.per_call;
                        rows << "| " << r.name << "." << label << " | " << bits << " | " << r.size() << " to " << words
                             << " | `" << A.p->text << "` | " << f2(A.per_call) << " | " << f2(B.per_call) << " | "
                             << f2(gain) << " (" << pct(gain, A.per_call) << ") |\n";
                    }
                } catch (const CompileError& e) {
                    rows << "| " << r.name << "." << label << " | " << bits << " | | not feasible: " << e.what() << " | | | |\n";
                }
            };
            for (const Field& f : r.fields)
                if (f.bits != 32) what_if(f.first, std::to_string(f.bits), {f.first});
            if (all.size() > 1) what_if("(all fields)", "-", all);
        }
        if (!rows.str().empty())
            m << "\n## What if: a packed struct field as a longword of its own\n\n"
                 "| Field | Bits now | Longwords per element | Test | Now | As longword | Gain per call |\n"
                 "|---|---:|---|---|---:|---:|---:|\n"
              << rows.str()
              << "\nEach row: the same functions compiled with this field declared `u32`/`i32`. A positive gain is what "
                 "packing this field costs in cycles; the price of unpacking is the extra longwords per element (times "
                 "the element count, in DRAM or local RAM). A negative gain means the packed layout is faster, usually "
                 "because two fields come out of one load. Widening one field moves the fields after it.\n";
    }
    m << op_budget(u);
    out.md = m.str();
    return out;
}

}  // namespace jc
