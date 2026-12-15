// jagcc: compiler for Atari Jaguar RISC code (Tom, Jerry), based on measurements on hardware. Usage: jagcc --help
#include "common/jagver.h"
#include <cstdint>
#include <algorithm>
#include <cmath>
#include <iomanip>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include "harness.h"
#include "advise.h"
#include "build.h"
#include "program.h"

using namespace jc;

namespace {

// Suggestion for an unknown name: the nearest name from the source, the built-in functions and the
// PAD constants with at most two changes (Levenshtein), at most one for short names.
std::string closest_name(const std::string& bad, const std::string& text) {
    std::set<std::string> cand = {"mul16", "imul16", "mac", "fxmul", "fxdiv", "abs", "normi", "sat8", "sat16", "sat24",
                                  "sat16s", "sat32s", "mirror", "blit_fill", "blit_copy", "blit_wait", "blit_span",
                                  "blit_gouraud", "blit_zspan", "blit_tex", "blit_sprite", "sprite", "sprite_off", "sprite_clut", "sprite_scale", "palette", "pad", "tri", "quad", "text", "num", "hex", "eeprom_read", "eeprom_write", "eeprom_busy",
                                  "play", "play8", "play_loop", "play8_loop", "voice_off", "music_play", "music_stop", "music_tempo", "music_volume", "music_loop", "music_playing", "sizeof"};
    for (const auto& [n, v] : jc::pad_constants()) cand.insert(n);
    for (size_t i = 0; i < text.size();) {
        if (std::isalpha(static_cast<unsigned char>(text[i])) || text[i] == '_') {
            size_t j = i;
            while (j < text.size() && (std::isalnum(static_cast<unsigned char>(text[j])) || text[j] == '_')) ++j;
            cand.insert(text.substr(i, j - i));
            i = j;
        } else {
            ++i;
        }
    }
    auto dist = [](const std::string& a, const std::string& b) {
        std::vector<size_t> d(b.size() + 1);
        for (size_t j = 0; j <= b.size(); ++j) d[j] = j;
        for (size_t i = 1; i <= a.size(); ++i) {
            size_t prev = d[0];
            d[0] = i;
            for (size_t j = 1; j <= b.size(); ++j) {
                const size_t cur = d[j];
                d[j] = std::min({d[j] + 1, d[j - 1] + 1, prev + (a[i - 1] == b[j - 1] ? 0 : 1)});
                prev = cur;
            }
        }
        return d[b.size()];
    };
    const size_t limit = bad.size() <= 4 ? 1 : 2;
    std::string best;
    size_t bd = limit + 1;
    for (const std::string& c : cand)
        if (c != bad) {
            const size_t k = dist(bad, c);
            if (k < bd) bd = k, best = c;
        }
    return best;
}

void usage() {
    std::printf(
        "jagcc - compiler for Tom (GPU) and Jerry (DSP), costs from silicon measurements\n"
        "\n"
        "Usage: jagcc FILE.jc [options]\n"
        "  -o FILE.s            rmac source (.gpu at $F03000, .dsp at $F1B000)\n"
        "  --jdb FILE.jdb       symbol and line table (docs/jdb-format.md)\n"
        "  --report FILE.md     report per function: cycles, wait cycles, suggestions\n"
        "  --harness PREFIX     measurement programs PREFIX_gpu.s / PREFIX_dsp.s from the test lines, with\n"
        "                       prediction PREFIX_gpu.pred / PREFIX_dsp.pred and .jdb (acceptance)\n"
        "  --build PREFIX       whole program: PREFIX.s (68000 start, runtime, frames), .h (C calls),\n"
        "                       .map, .jdb; entry gpu fn main() / dsp fn dsp_main()\n"
        "  --lib                with --build: no own start, only the runtime for your own 68000 code\n"
        "  --advise FILE.md     advisor: profiles (size, wait time, interrupt load) and what-if\n"
        "                       (variants, DRAM data in local RAM); see docs/language-details.md\n"
        "  --local NAME         put DRAM data NAME into local RAM (the advisor's what-if)\n"
        "  --hot NAME=f,g       fields f, g of the DRAM struct table NAME live in local RAM, the rest stays in DRAM\n"
        "  --no-sched           no instruction scheduling (comparison: what does the scheduler gain?)\n"
        "  --no-hoist           do not keep constants and loop addresses in registers\n"
        "  --no-jumpreg         backward branches with jr instead of jump (Rn)\n"
        "  --no-induce          compute p[i] in for loops without an induction pointer\n"
        "  --unroll             unroll simple counting loops twice\n"
        "  --budget-gpu N       size budget: functions for Tom at most N bytes (trades cycles for bytes)\n"
        "  --budget-dsp N       the same for Jerry; when building a program jagcc shrinks an oversized image itself\n"
        "  --index              force base registers r14/r15 with (r14+n) (no variant choice)\n"
        "  --no-auto            no variant choice (default: per function the fastest variant over the\n"
        "                       test lines; every setting above also disables the choice)\n"
        "\n"
        "       jagcc annotate FILE.jdb    reads jagrun output (hardware bug lines ... PC $xxxxxx, --gpu-trace) from stdin\n"
        "                                  and appends function, line and source text\n"
        "       jagcc profile FILE.jdb [N] cycles per function and the N most expensive lines from a jagrun trace\n"
        "                                  (--gpu-trace - COUNT or --dsp-trace - COUNT) on stdin; \"profil\" also works\n"
        "       jagcc --version            print the version: tool, version, commit\n"
        "       jagcc --check-update       ask the jagcc website for a newer version (only when asked; exit 0 up to\n"
        "                                  date, 1 newer version, 2 not reachable; JAG_UPDATE_URL overrides the address)\n");
}

bool read_text(const std::string& p, std::string& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    std::ostringstream s;
    s << f.rdbuf();
    out = s.str();
    return true;
}

bool write_text(const std::string& p, const std::string& t) {
    std::ofstream f(p, std::ios::binary);
    if (!f) return false;
    f << t;
    return bool(f);
}

std::string hexs(uint32_t v) {
    char b[16];
    std::snprintf(b, sizeof b, "%06X", v);
    return b;
}

// .jdb: symbol and line table (format in jdb-format.md)
std::string jdb_text(const Unit& u, const std::vector<const Program*>& ps) {
    std::ostringstream o;
    o << "JDB 1\nSRCFILE " << u.file << "\n";
    std::map<int, bool> used;
    for (const Program* p : ps) {
        // functions: start up to the next label of another function
        std::map<std::string, std::pair<uint32_t, uint32_t>> range;
        for (const Line& l : p->lines)
            if (l.k == Line::K::Ins && !l.func.empty()) {
                auto& r = range[l.func];
                if (!r.second) r.first = l.addr;
                r.second = l.addr + 2u * uint32_t(l.ins.in().words);
            }
        for (const Func& f : u.funcs)
            if (range.count(f.name))
                o << "FUNC " << f.name << " " << (f.cpu == Cpu::Gpu ? "gpu" : "dsp") << " " << hexs(range[f.name].first)
                  << " " << hexs(range[f.name].second) << " " << f.line << " " << f.end_line << "\n";
        for (const Data& d : u.data)
            if (p->labels.count(d.name))
                o << "DATA " << d.name << " " << hexs(p->labels.at(d.name)) << " " << 4 * d.count << "\n";
        std::string lastf;
        int lastl = -1;
        for (const Line& l : p->lines)
            if (l.k == Line::K::Ins && !l.func.empty() && (l.func != lastf || l.ins.line != lastl)) {
                o << "LINE " << hexs(l.addr) << " " << l.func << " " << l.ins.line << "\n";
                used[l.ins.line] = true;
                lastf = l.func;
                lastl = l.ins.line;
            }
    }
    for (const auto& [ln, _] : used)
        if (ln >= 1 && size_t(ln) <= u.lines.size()) o << "SRC " << ln << " " << u.lines[size_t(ln - 1)] << "\n";
    // import: lines from included files, "ORIGIN line file line-in-the-file"
    if (u.files.size() > 1)
        for (const auto& [ln, _] : used)
            if (ln >= 1 && size_t(ln) <= u.origin.size() && u.origin[size_t(ln - 1)].first)
                o << "ORIGIN " << ln << " " << u.files[size_t(u.origin[size_t(ln - 1)].first)] << " "
                  << u.origin[size_t(ln - 1)].second << "\n";
    return o.str();
}

// content of a .jdb file (FUNC, LINE, SRC), for annotate and profile
struct Jdb {
    struct Ln {
        std::string func;
        int line;
    };
    std::map<uint32_t, Ln> lines;
    std::map<uint32_t, std::pair<std::string, uint32_t>> funcs;  // start -> (name, end)
    std::map<std::string, std::string> cpu;                     // function -> gpu/dsp
    std::map<int, std::string> src;
    std::map<std::string, double> pred;  // PRED: jagcc prediction per call
    // function and source line for an address; false outside every function
    bool at(uint32_t a, std::string& f, int& line, uint32_t& off) const {
        auto it = funcs.upper_bound(a);
        if (it == funcs.begin()) return false;
        --it;
        if (a >= it->second.second) return false;
        f = it->second.first;
        off = a - it->first;
        auto li = lines.upper_bound(a);
        line = li == lines.begin() ? 0 : std::prev(li)->second.line;
        return true;
    }
};

bool read_jdb(const std::string& jdbfile, Jdb& d) {
    std::string t;
    if (!read_text(jdbfile, t)) {
        std::fprintf(stderr, "cannot read %s\n", jdbfile.c_str());
        return false;
    }
    std::istringstream in(t);
    std::string l;
    while (std::getline(in, l)) {
        std::istringstream s(l);
        std::string k;
        s >> k;
        if (k == "LINE") {
            std::string a, f;
            int n;
            s >> a >> f >> n;
            d.lines[uint32_t(std::stoul(a, nullptr, 16))] = {f, n};
        } else if (k == "FUNC") {
            std::string n, cpu, a, e;
            s >> n >> cpu >> a >> e;
            d.funcs[uint32_t(std::stoul(a, nullptr, 16))] = {n, uint32_t(std::stoul(e, nullptr, 16))};
            d.cpu[n] = cpu;
        } else if (k == "PRED") {
            std::string n;
            double c = 0;
            s >> n >> c;
            d.pred[n] = c;
        } else if (k == "SRC") {
            int n;
            s >> n;
            std::string rest;
            std::getline(s, rest);
            rest.erase(0, std::min(rest.size(), rest.find_first_not_of(" \t")));
            d.src[n] = rest;
        }
    }
    return true;
}

// prediction per entry function for jagcc profile (PRED NAME CYCLES, whole call from start to return)
std::string pred_lines(const Build& bd) {
    std::ostringstream o;
    for (const BuildMain& m : bd.mains)
        if (m.ok && !m.endless && m.irq < 0)
            o << "PRED " << m.func << " " << std::fixed << std::setprecision(2) << m.cycles << "\n";
    return o.str();
}

int annotate(const std::string& jdbfile) {
    Jdb d;
    if (!read_jdb(jdbfile, d)) return 1;
    std::string l;
    static const std::regex pc_re(R"(PC \$([0-9A-Fa-f]{6}))"), tr_re(R"(^(GPU|DSP) ([0-9A-Fa-f]{6}) )");
    while (std::getline(std::cin, l)) {
        std::smatch m;
        uint32_t a = 0;
        bool hit = false;
        if (std::regex_search(l, m, pc_re) || std::regex_search(l, m, tr_re)) {
            a = uint32_t(std::stoul(m[m.size() - 1].str(), nullptr, 16));
            hit = true;
        }
        std::cout << l;
        std::string fn;
        int line = 0;
        uint32_t off = 0;
        if (hit && d.at(a, fn, line, off)) {
            std::cout << "   <- " << fn << "+" << off << " line " << line;
            if (d.src.count(line)) std::cout << ": " << d.src.at(line);
        }
        std::cout << "\n";
    }
    return 0;
}

// Cycles per function and source line from a real emulator run. Reads the RISC trace of jagrun
// (--gpu-trace - N / --dsp-trace - N: "GPU F03000 981D op38  51890 (+0) ...") and credits each instruction with the
// cycles up to the next one. A call counts when the trace jumps to the start of a function.
int profil(const std::string& jdbfile, int top) {
    Jdb d;
    if (!read_jdb(jdbfile, d)) return 1;
    static const std::regex re(R"(^(GPU|DSP) ([0-9A-Fa-f]{6}) [0-9A-Fa-f]{4} op ?\d+\s+(\d+) )");
    struct Acc {
        double cyc = 0;
        int64_t n = 0, calls = 0;
    };
    std::map<std::string, Acc> byf;
    std::map<std::pair<std::string, int>, Acc> byl;
    std::map<std::string, std::pair<uint32_t, int64_t>> prev;  // per processor: last address and cycle
    std::map<std::string, std::string> prevf;
    std::map<std::string, std::pair<std::string, int>> prevkey;
    int64_t total = 0, outside = 0;
    std::string l;
    while (std::getline(std::cin, l)) {
        std::smatch m;
        if (!std::regex_search(l, m, re)) continue;
        const std::string cpu = m[1].str();
        const uint32_t a = uint32_t(std::stoul(m[2].str(), nullptr, 16));
        const int64_t t = std::stoll(m[3].str());
        if (prev.count(cpu)) {
            const int64_t dt = t - prev[cpu].second;
            total += dt;
            if (prevf[cpu].empty()) outside += dt;
            else {
                byf[prevf[cpu]].cyc += double(dt);
                byl[prevkey[cpu]].cyc += double(dt);
            }
        }
        std::string fn;
        int line = 0;
        uint32_t off = 0;
        if (d.at(a, fn, line, off)) {
            byf[fn].n++;
            byl[{fn, line}].n++;
            if (off == 0 && (prevf[cpu] != fn || !prev.count(cpu) || prev[cpu].first != a)) byf[fn].calls++;
        }
        prev[cpu] = {a, t};
        prevf[cpu] = fn;
        prevkey[cpu] = {fn, line};
    }
    if (!total) {
        std::fprintf(stderr, "no RISC trace on stdin (jagrun --gpu-trace - N or --dsp-trace - N)\n");
        return 1;
    }
    std::vector<std::pair<std::string, Acc>> fs(byf.begin(), byf.end());
    std::sort(fs.begin(), fs.end(), [](auto& x, auto& y) { return x.second.cyc > y.second.cyc; });
    std::printf("# jagcc profile: %lld cycles in the trace, %.1f %% outside jagcc functions\n\n", (long long)total,
                100.0 * double(outside) / double(total));
    std::printf("| Function | Core | Cycles | Share | Instructions | Calls | Cycles per call | jagcc predicted |\n|---|---|---:|---:|---:|---:|---:|---:|\n");
    for (auto& [f, a] : fs)
        std::printf("| %s | %s | %.0f | %.1f %% | %lld | %lld | %s | %s |\n", f.c_str(),
                    d.cpu.count(f) ? d.cpu[f].c_str() : "?", a.cyc, 100.0 * a.cyc / double(total), (long long)a.n,
                    (long long)a.calls, a.calls ? std::to_string(int64_t(a.cyc / double(a.calls) + 0.5)).c_str() : "-",
                    d.pred.count(f) ? std::to_string(int64_t(d.pred[f] + 0.5)).c_str() : "-");
    std::vector<std::pair<std::pair<std::string, int>, Acc>> ls(byl.begin(), byl.end());
    std::sort(ls.begin(), ls.end(), [](auto& x, auto& y) { return x.second.cyc > y.second.cyc; });
    std::printf("\n| Function | Line | Cycles | Share | Instructions | Source |\n|---|---:|---:|---:|---:|---|\n");
    for (size_t k = 0; k < ls.size() && int(k) < top; ++k) {
        const auto& [key, a] = ls[k];
        std::string sline = d.src.count(key.second) ? d.src.at(key.second) : "";
        for (char& c : sline)
            if (c == '|') c = '/';
        std::printf("| %s | %d | %.0f | %.1f %% | %lld | `%s` |\n", key.first.c_str(), key.second, a.cyc,
                    100.0 * a.cyc / double(total), (long long)a.n, sline.c_str());
    }
    return 0;
}

std::string cause_text(Stall s) { return stall_name(s); }

std::string advice(Stall s) {
    switch (s) {
        case Stall::RegDiv:
            return "start the DIV earlier and put 16 cycles of independent work in between";
        case Stall::RegLoad: return "use the loaded value only two instructions later";
        case Stall::Port:
            return "do not put two-register instructions back to back, put one-register instructions in between";
        case Stall::Reg: return "chain: put an independent instruction between producer and consumer";
        case Stall::RegMove: return "read the MOVE result only one instruction later";
        case Stall::StoreData: return "compute the value one instruction before the STORE";
        case Stall::Mem: return "do not put STORE/LOAD back to back, put an arithmetic instruction in between";
        case Stall::Flags: return "put an instruction without flags between cmp and the branch";
        case Stall::DivQueue: return "do not put two DIVs back to back";
        case Stall::Jump: return "branch target: unroll the loop or use jump (Rn) instead of jr";
        case Stall::RegExt:
            return "start external loads earlier: up to 15 cycles (Jerry 27) of independent arithmetic before the "
                   "use are free; two loads before the first use cost 10 instead of 16 per load; "
                   "move frequently used data into local RAM";
        case Stall::Bus:
            return "memory unit waits for the bus: group external accesses (back to back the core keeps the "
                   "bus), on Jerry keep data in its own RAM or let the blitter copy it "
                   "(3.7)";
        default: return "";
    }
}

std::string report_text(const Unit& u, const std::vector<Compiled>& fs, const std::vector<Harness>& hs) {
    std::ostringstream o;
    o << "# jagcc report: " << u.file << "\n\n"
      << "Cycles are system clocks (26.59 MHz NTSC). Timing model: src/timing.h. Runs from the "
         "simulator with the arguments of the test lines; one call without measurement frame.\n";
    for (const Compiled& c : fs) {
        const MFunc& f = c.mf;
        int ninstr = 0, bytes = 0;
        for (const Line& l : c.lines)
            if (l.k == Line::K::Ins) {
                ++ninstr;
                bytes += 2 * l.ins.in().words;
            }
        o << "\n## " << f.name << " (" << (f.cpu == Cpu::Gpu ? "Tom" : "Jerry") << ", lines " << f.line << "-"
          << f.end_line << ")\n\n";
        o << "- Code: " << ninstr << " instructions, " << bytes << " bytes local RAM\n";
        o << "- Settings: scheduler " << (c.opts.schedule ? "on" : "off") << ", constants held "
          << (c.opts.hoist ? "yes" : "no") << ", backward branch via register " << (c.opts.jump_reg ? "yes" : "no");
        if (!c.opts.far.empty()) o << ", " << c.opts.far.size() << " branches via register (jr range)";
        o << "\n";
        if (!f.inlined.empty()) {
            std::map<std::string, int> n;
            for (const std::string& g : f.inlined) ++n[g];
            o << "- Inlined:";
            for (const auto& [g, k] : n) o << " " << g << (k > 1 ? " x" + std::to_string(k) : std::string());
            o << "\n";
        }
        if (!c.variant.empty()) {
            o << "- Variant: " << c.variant << " (" << c.why << ")";
            for (const auto& [n, t] : c.tried) {
                char b[64];
                if (t < 0) std::snprintf(b, sizeof b, "rejected");
                else std::snprintf(b, sizeof b, "%.2f", t);
                o << "; " << n << " " << b;
            }
            o << "\n";
        }
        if (c.retries && (!c.opts.hoist || !c.opts.jump_reg))
            o << "- Not enough registers for held values; "
              << (!c.opts.hoist ? "constants are loaded on every iteration (movei 3 cycles). " : "")
              << (!c.opts.jump_reg ? "loops branch with jr (1 cycle more per iteration). " : "") << "\n";
        o << "\n| Block | Line | Depth | Instructions | Cycles per iteration (scheduler) |\n|---|---:|---:|---:|---:|\n";
        for (const Block& b : f.blocks)
            o << "| L" << b.id << " | " << b.line << " | " << b.depth << " | " << b.seq.size() << " | "
              << b.sched_cycles << " |\n";
        if (!f.guards.empty()) {
            o << "\nBug workarounds:\n";
            for (const auto& g : f.guards) o << "- " << g << "\n";
        }
        // runs
        std::vector<const Pred*> runs;
        for (const Harness& h : hs)
            for (const Pred& p : h.preds)
                if (p.func == f.name) runs.push_back(&p);
        if (!runs.empty()) {
            const Harness* hf = nullptr;
            for (const Harness& h : hs)
                if (!h.preds.empty() && h.prog.cpu == f.cpu) hf = &h;
            o << "\n| Test | Result | Cycles per call | Instructions | Wait cycles |\n|---|---|---:|---:|---|\n";
            for (const Pred* p : runs) {
                const double per = hf ? per_call(*hf, *p) : double(p->loop) / p->passes;
                std::ostringstream st;
                for (size_t s = 1; s < size_t(Stall::Count); ++s)
                    if (p->first.st.stall[s]) st << stall_name(Stall(s)) << " " << std::lround(p->first.st.stall[s]) << ", ";
                std::string sts = st.str();
                if (sts.size() > 2) sts.resize(sts.size() - 2);
                char b[64];
                std::snprintf(b, sizeof b, "%.2f", per);
                o << "| `" << p->text << "` | " << p->r0_first << (p->has_expect ? (p->r0_first == p->expect ? " (correct)" : " (WRONG)") : "")
                  << " | " << b << " | " << p->first.st.instrs << " | " << (sts.empty() ? "none" : sts) << " |\n";
                if (p->first.st.ext_loads + p->first.st.ext_stores) {
                    char e[240];
                    std::snprintf(e, sizeof e,
                                  "| | Bus: %lld external loads, %lld external stores, %lld page changes, %.0f wait cycles "
                                  "(%.0f %%) | | | |\n",
                                  (long long)p->first.st.ext_loads, (long long)p->first.st.ext_stores,
                                  (long long)p->first.st.page_misses, p->first.st.bus,
                                  p->first.st.cycles > 0 ? 100.0 * p->first.st.bus / p->first.st.cycles : 0.0);
                    o << e;
                }
                if (p->first.st.blits) {
                    char e[240];
                    std::snprintf(e, sizeof e,
                                  "| | Blitter: %lld blits, %lld external core accesses during a blit "
                                  "(not modelled) | | | |\n",
                                  (long long)p->first.st.blits, (long long)p->first.st.blit_overlap);
                    o << e;
                }
            }
            // most expensive lines and suggestions from the first run
            const Pred* p = runs.front();
            std::vector<std::pair<int64_t, int>> cost;
            for (const auto& [k, v] : p->first.st.by_line)
                if (k.first == f.name) cost.push_back({std::llround(v), k.second});
            std::sort(cost.rbegin(), cost.rend());
            o << "\nMost expensive lines (`" << p->text << "`):\n\n| Line | Source | Cycles | of which waiting | Cause |\n|---:|---|---:|---:|---|\n";
            for (size_t i = 0; i < cost.size() && i < 8; ++i) {
                const int ln = cost[i].second;
                const auto key = std::make_pair(f.name, ln);
                const int64_t w = p->first.st.stall_line.count(key) ? std::llround(p->first.st.stall_line.at(key)) : 0;
                std::string s = ln >= 1 && size_t(ln) <= u.lines.size() ? u.lines[size_t(ln - 1)] : "";
                s.erase(0, s.find_first_not_of(" \t"));
                o << "| " << ln << " | `" << s << "` | " << cost[i].first << " | " << w << " | "
                  << (w ? cause_text(p->first.st.stall_cause.at(key)) : "") << " |\n";
            }
            std::vector<std::string> sug;
            for (const auto& [k, w] : p->first.st.stall_line) {
                if (k.first != f.name || w < 2) continue;
                const Stall s = p->first.st.stall_cause.at(k);
                char wt[32];
                std::snprintf(wt, sizeof wt, "%.0f", w);
                sug.push_back("Line " + std::to_string(k.second) + ": " + wt + " wait cycles (" + stall_name(s) + "). " +
                              advice(s) + ". Gain up to " + wt + " cycles per call.");
            }
            for (const auto& n : f.notes) sug.push_back(n + ".");
            if (p->first.st.blit_overlap)
                sug.push_back("The core makes " + std::to_string(p->first.st.blit_overlap) +
                              " external accesses while the blitter runs: the bus is shared, the cycles may be higher "
                              "than predicted (not measured). Accesses to local RAM are free.");
            if (!p->first.hw.empty())
                for (const auto& h : p->first.hw) sug.push_back("HARDWARE BUG would trigger: " + h);
            if (!sug.empty()) {
                o << "\nSuggestions:\n";
                for (const auto& s : sug) o << "- " << s << "\n";
            }
        } else if (!f.notes.empty()) {
            o << "\nSuggestions:\n";
            for (const auto& s : f.notes) o << "- " << s << ".\n";
        }
    }
    return o.str();
}

std::string pred_text(const Harness& h, const Unit& u) {
    std::ostringstream o;
    o << std::fixed << std::setprecision(2);
    o << "# jagcc prediction " << u.file << " (" << (h.prog.cpu == Cpu::Gpu ? "gpu" : "dsp")
      << "): cycles of the 256 iterations per test, simulator\n";
    for (const Pred& p : h.preds) {
        o << "TEST " << p.k << " " << (p.func.empty() ? "-" : p.func) << " loop=" << p.loop << " one=" << p.one
          << " r0=" << hexs(p.r0_last) << " first=" << hexs(p.r0_first)
          << " expect=" << (p.has_expect ? hexs(p.expect) : std::string("-")) << " hw=" << p.first.hw.size()
          << " line=" << p.line << " passes=" << p.passes << " empty=" << p.empty << "\n";
    }
    return o.str();
}

// Local data for the whole frame. A DRAM field that is used only with an index (never passed on as a pointer:
// blitter, OP and pointers do not see it) can move to Tom's local RAM without changing the meaning. The choice
// follows the frame budget: build each field locally as a trial, take the one with the largest gain per iteration as long as
// it fits and brings at least 0.2 % (or 8 cycles); then start over.
bool escapes(const Expr* e, const std::string& n) {
    if (!e) return false;
    if (e->k == Expr::Index && e->a && e->a->k == Expr::Var && e->a->name == n) {
        if (escapes(e->b.get(), n)) return true;
        for (const auto& x : e->args)
            if (escapes(x.get(), n)) return true;
        return false;
    }
    if ((e->k == Expr::Var || e->k == Expr::AddrOf) && e->name == n) return true;
    if (escapes(e->a.get(), n) || escapes(e->b.get(), n)) return true;
    for (const auto& x : e->args)
        if (escapes(x.get(), n)) return true;
    return false;
}
bool escapes(const std::vector<StmtP>& ss, const std::string& n) {
    for (const StmtP& s : ss) {
        for (const Expr* e : {s->e.get(), s->lhs.get(), s->from.get(), s->to.get()})
            if (escapes(e, n)) return true;
        if (escapes(s->body, n) || escapes(s->els, n)) return true;
    }
    return false;
}

struct FrameLocal {
    std::vector<std::string> chosen;
    std::string report;
};

template <class ParseFn, class CompileFn>
FrameLocal choose_frame_locals(const Unit& u0, ParseFn reparse, CompileFn compile, const BuildOpts& bopts, const std::string& in) {
    FrameLocal out;
    auto cost = [&](const std::vector<std::string>& names, double& c, std::string& why) {
        try {
            Unit v = reparse();
            for (const std::string& n : names) apply_local(v, n);
            const std::vector<Compiled> fs = compile(v);
            const Build b = make_build(v, fs, bopts, in);
            for (const BuildMain& m : b.mains)
                if (m.cpu == Cpu::Gpu && m.irq < 0 && m.ok && !m.frames.empty()) {
                    c = frame_cost(m);
                    return true;
                }
            why = "no frame pass in the simulator";
        } catch (const CompileError& e) {
            why = e.what();
        }
        return false;
    };
    double base = 0;
    std::string why;
    if (!cost({}, base, why)) return out;
    std::vector<const Data*> cands;
    std::set<std::string> video;
    for (const Screen& sc : u0.screens) video.insert({sc.name, sc.name + "_ctl", sc.name + "_spr"});
    for (const Screen& sc : u0.screens) video.insert({sc.name + "_ord", sc.name + "_key"});
    for (const Layer& l : u0.layers) video.insert({l.name + "_buf", l.name + "_st"});
    for (const Data& d : u0.data) {
        if (d.space != Space::Dram || video.count(d.name) || d.count > 512) continue;
        bool esc = false;
        for (const Func& f : u0.funcs) esc = esc || escapes(f.body, d.name) || f.cpu != Cpu::Gpu;
        if (!esc) cands.push_back(&d);
    }
    if (cands.empty() || cands.size() > 24) return out;
    const double first = base;
    std::ostringstream m;
    for (int round = 0; round < 8; ++round) {
        const Data* best = nullptr;
        double best_c = base;
        for (const Data* d : cands) {
            if (std::find(out.chosen.begin(), out.chosen.end(), d->name) != out.chosen.end()) continue;
            std::vector<std::string> names = out.chosen;
            names.push_back(d->name);
            double c = 0;
            if (cost(names, c, why) && c < best_c) best_c = c, best = d;
        }
        if (!best || base - best_c < std::max(8.0, 0.002 * base)) break;
        char t[240];
        std::snprintf(t, sizeof t, "  %s (%d bytes): pass %.0f -> %.0f cycles\n", best->name.c_str(), 4 * best->count, base, best_c);
        m << t;
        out.chosen.push_back(best->name);
        base = best_c;
    }
    if (!out.chosen.empty()) {
        char t[240];
        std::snprintf(t, sizeof t, "Local data chosen for the frame (moved from DRAM to Tom's local RAM, %.0f -> %.0f cycles per pass, %.1f %%):\n",
                      first, base, (first - base) / first * 100.0);
        out.report = t + m.str() + "  (--no-frame-local keeps them in DRAM)\n";
    }
    return out;
}

// Location of each function that Tom uses with start/finish. `fn f` without a processor: the compiler builds
// Tom's main with f on Jerry and with f on Tom and takes the faster one (iteration of frame or one call of main).
// `dsp fn f`: report only what f would cost on Tom. Result: names that run on Tom, and a report.
struct JobChoice {
    std::vector<std::string> tom;
    std::string report;
};

template <class ParseFn, class CompileFn>
JobChoice choose_jobs(const Unit& u0, const HotMap& hot0, ParseFn reparse, CompileFn compile, const BuildOpts& bopts,
                      const std::string& in) {
    JobChoice out;
    auto cost = [&](const std::vector<std::string>& tom, double& c, std::string& why) {
        try {
            HotMap h = hot0;
            for (const std::string& n : tom) h["job:tom:" + n];
            Unit v = reparse(h);
            const std::vector<Compiled> fs = compile(v);
            const Build b = make_build(v, fs, bopts, in);
            for (const BuildMain& m : b.mains)
                if (m.cpu == Cpu::Gpu && m.irq < 0 && m.ok) {
                    if (!m.frames.empty()) c = frame_cost(m);
                    else if (!m.endless) c = m.cycles;
                    else break;
                    return true;
                }
            why = "Tom's main has no prediction (game loop without frame)";
        } catch (const CompileError& e) {
            why = e.what();
        }
        return false;
    };
    std::vector<std::string> forced;
    for (const std::string& n : u0.job_all)
        if (hot0.count("job:tom:" + n)) forced.push_back(n);
    out.tom = forced;
    double base = 0;
    std::string why;
    if (!cost(out.tom, base, why)) {
        out.report = "Work for Jerry: no choice (" + why + ")\n";
        return out;
    }
    std::ostringstream m;
    for (const std::string& n : forced) m << "  " << n << ": on Tom (--on-tom)\n";
    for (const std::string& n : u0.job_all) {
        if (std::find(forced.begin(), forced.end(), n) != forced.end()) continue;
        const bool is_auto = std::find(u0.job_auto.begin(), u0.job_auto.end(), n) != u0.job_auto.end();
        std::vector<std::string> t = out.tom;
        t.push_back(n);
        double c = 0;
        char b[400];
        if (!cost(t, c, why)) {
            std::snprintf(b, sizeof b, "  %s: on Jerry; on Tom not possible (%s)\n", n.c_str(), why.c_str());
            m << b;
            continue;
        }
        const bool to_tom = is_auto && c < base;
        std::snprintf(b, sizeof b, "  %s: on Jerry %.0f cycles, on Tom %.0f (%+.1f %%): %s\n", n.c_str(), base, c,
                      (c - base) / base * 100.0,
                      is_auto ? (to_tom ? "runs on Tom" : "runs on Jerry")
                              : (c < base ? "declared dsp fn, Tom would be faster: write fn without dsp"
                                          : "declared dsp fn, stays on Jerry"));
        m << b;
        if (to_tom) {
            out.tom.push_back(n);
            base = c;
        }
    }
    out.report = "Work for Jerry (start/finish, cost of Tom's main per call or per frame pass):\n" + m.str() +
                 "  (--on-tom NAME forces Tom, --no-auto-jobs keeps every fn without a processor on Jerry)\n";
    return out;
}

// Jerry's load through the mixer. Two trial builds in which dsp_main mixes a block and returns:
// all voices active (one sample, step 1/65536, no end within the block) and all silent. The difference per voice
// and the fixed part give Jerry's share per sample; plus the I2S handler per sample.
struct SoundBudget {
    std::string report;
    bool over = false;
};

template <class ParseFn, class CompileFn>
SoundBudget sound_budget(const Unit& u0, ParseFn reparse, CompileFn compile, const BuildOpts& bopts, const std::string& in) {
    SoundBudget out;
    const Sound& s = u0.sounds[0];
    // Music player. Mode 3: a tick starts notes on all music voices (instrument of length 0, so the mixer does not
    // mix them), mode 4: the song runs, no tick in this block, mode 5: the same setup with the player stopped
    // (baseline, takes the setup away). The song lies in NAME_cmd.
    const bool mus_fit = s.music && 8 * s.voices >= 7 + 2 * s.music;
    auto music_setup = [&](int mode) -> std::string {
        if (mode < 3) return "";
        const std::string N = s.name, M = std::to_string(s.music);
        return "    let sp: *dram u32 = " + N + "_cmd;\n"
               "    let sa: u32 = " + N + "_cmd;\n"
               "    sp[0] = 6; sp[1] = 1; sp[2] = 0; sp[3] = 0; sp[4] = 0; sp[5] = 2;\n"
               "    for v in 0.." + M + " { sp[6 + (v << 1)] = $1000000 | (200 << 8) | v; sp[7 + (v << 1)] = $10000; }\n"
               "    sp[6 + (" + M + " << 1)] = 1000;\n"
               "    " + N + "_ms[0] = " + N + "_mcmd[1];\n"
               "    " + N + "_ms[1] = " + (mode == 5 ? "0" : "sa") + ";\n"
               "    " + N + "_ms[2] = 6;\n"
               "    " + N + "_ms[3] = 0;\n"
               "    " + N + "_ms[4] = 0;\n"
               "    " + N + "_ms[5] = " + (mode == 3 ? N + "_mcmd[2] << " + std::to_string(s.log_block()) : std::string("$FFFFFF")) + ";\n"
               "    " + N + "_ms[6] = " + N + "_mcmd[3];\n";
    };
    auto bench = [&](int mode, double& mix, double& irq, std::string& why) {
        try {
            Unit v = reparse();
            v.funcs.erase(std::remove_if(v.funcs.begin(), v.funcs.end(),
                                         [](const Func& f) { return f.cpu == Cpu::Dsp && (f.name == "dsp_main" || f.name == "main"); }),
                          v.funcs.end());
            const std::string N = s.name;
            std::string t = "dsp fn dsp_main() -> u32 {\n"
                            "    let a: u32 = " + N + "_cmd;\n"
                            "    for v in 0.." + std::to_string(s.voices) + " {\n"
                            "        let c = v << 3;\n"
                            "        " + N + "_vs[c] = a; " + N + "_vs[c + 1] = 0; " + N + "_vs[c + 2] = 1;\n"
                            "        " + N + "_vs[c + 3] = " + (mode == 1 || mode == 2 ? "$10000" : "0") + "; " + N + "_vs[c + 4] = 100;\n"
                            "        " + N + "_vs[c + 5] = 0; " + N + "_vs[c + 6] = " + (mode == 2 ? "2" : "0") + "; " + N + "_vs[c + 7] = " + N + "_cmd[c + 7];\n"
                            "    }\n"
                            "    " + N + "_st[0] = 0;\n"
                            "    " + N + "_st[1] = 0;\n" + music_setup(mode) +
                            "    mix();\n"
                            "    return " + N + "_st[1];\n"
                            "}\n";
            Unit m = parse(in, t);
            for (Func& f : m.funcs) v.funcs.push_back(std::move(f));
            v.dsp_forever = false;
            const std::vector<Compiled> fs = compile(v);
            const Build b = make_build(v, fs, bopts, in);
            mix = irq = -1;
            for (const BuildMain& bm : b.mains) {
                if (bm.cpu != Cpu::Dsp || !bm.ok) continue;
                if (bm.irq == 1) irq = bm.cycles;
                else if (bm.irq < 0 && !bm.endless) mix = bm.cycles;
            }
            if (mix < 0 || irq < 0) why = "no simulation of the mixer";
            return mix >= 0 && irq >= 0;
        } catch (const CompileError& e) {
            why = e.what();
            return false;
        }
    };
    double on = 0, on8 = 0, off = 0, irq = 0, tick = 0, idle = 0, setup = 0;
    std::string why;
    if (!bench(1, on, irq, why) || !bench(2, on8, irq, why) || !bench(0, off, irq, why) ||
        (mus_fit && (!bench(3, tick, irq, why) || !bench(4, idle, irq, why) || !bench(5, setup, irq, why)))) {
        out.report = "Sound " + s.name + ": no budget (" + why + ")\n";
        return out;
    }
    // SCLK = clock / (64 x rate) - 1, integer; the actual rate follows from it
    const double clk = 26590906.0;
    const int sclk = int(std::lround(clk / (64.0 * s.rate))) - 1;
    const double rate = clk / (64.0 * (sclk + 1)), per_sample = clk / rate;
    // per voice and sample; the share uses the more expensive format (8 bit needs shifting and a mask)
    const double v16 = (on - off) / s.voices / s.block, v8 = (on8 - off) / s.voices / s.block;
    const double voice = std::max(v16, v8);
    const double fixed = off / s.block + irq;                         // per sample without voices
    // the music player runs once per block; in the busiest block a tick starts notes on all music voices
    const double mus = mus_fit ? std::max(0.0, tick - setup) / s.block : 0.0;
    const double share = (fixed + mus + voice * s.voices) / per_sample;
    const int fit = voice > 0 ? int((per_sample - fixed - mus) / voice) : 0;
    char b[900];
    std::snprintf(b, sizeof b,
                  "Sound %s: %d voices at %.1f Hz (SCLK %d), block %d. Jerry per output sample: %.1f cycles per voice "
                  "with 16-bit samples, %.1f with 8-bit (DRAM, nearest sample), %.1f fixed (mixer %.1f, I2S handler body %.1f; its entry and return come on "
                  "top.5: 38 to 45 cycles for a whole 13-instruction handler). Of the %.0f cycles per sample "
                  "the mixer takes %.1f %% of Jerry with all voices playing; at most %d voices fit.\n",
                  s.name.c_str(), s.voices, rate, sclk, s.block, v16, v8, fixed, off / s.block, irq, per_sample,
                  share * 100.0, fit);
    out.report = b;
    if (s.music) {
        const std::string fx = s.music == s.voices ? std::string("none is left for effects")
                               : "voice" + std::string(s.voices - s.music > 1 ? "s " : " ") + std::to_string(s.music) +
                                     (s.voices - s.music > 1 ? " to " + std::to_string(s.voices - 1) : "") +
                                     " free for effects (play, play8 ...)";
        if (mus_fit)
            std::snprintf(b, sizeof b,
                          "Music: voices 0 to %d play the song, %s. The "
                          "player runs once per block: %.0f cycles without a tick, %.0f in a block whose tick starts "
                          "notes on all %d music voices (%.1f per output sample, counted in the share above).\n",
                          s.music - 1, fx.c_str(), std::max(0.0, idle - setup), std::max(0.0, tick - setup),
                          s.music, mus);
        else
            std::snprintf(b, sizeof b, "Music: voices 0 to %d play the song, %s (player cost not measured with %d "
                          "voices).\n", s.music - 1, fx.c_str(), s.voices);
        out.report += b;
    }
    if (share > 1.0) {
        out.over = true;
        std::snprintf(b, sizeof b,
                      "ERROR: %d voices do not fit into Jerry at this rate (%.0f %%); use at most %d, a lower rate or "
                      "fewer voices.\n", s.voices, share * 100.0, fit);
        out.report += b;
    } else if (!u0.cameras.empty() && s.block * per_sample * (1.0 - share) < 35000.0) {
        // the camera mixes between its portions; with 35800 free cycles per block the sound stayed the same in jagrun,
        // with 22000 samples were lost (a portion with the load of its overlay)
        std::snprintf(b, sizeof b,
                      "WARNING: next to the camera the sound can drop out: a block leaves Jerry %.0f cycles besides "
                      "the mixer, a portion of the 3D geometry can take up to 35000. Use a lower rate, fewer voices or "
                      "a longer block (`block %d`).\n", s.block * per_sample * (1.0 - share), 2 * s.block);
        out.report += b;
    }
    return out;
}

}  // namespace

int main(int argc, char** argv) {
    if (int v = jagver::handle("jagcc", argc, argv); v >= 0) return v;
    if (argc >= 2 && std::strcmp(argv[1], "annotate") == 0) {
        if (argc != 3) {
            usage();
            return 2;
        }
        return annotate(argv[2]);
    }
    if (argc >= 2 && (std::strcmp(argv[1], "profile") == 0 || std::strcmp(argv[1], "profil") == 0)) {
        if (argc < 3 || argc > 4) {
            usage();
            return 2;
        }
        return profil(argv[2], argc == 4 ? std::atoi(argv[3]) : 15);
    }
    std::string in, out, jdb, report, harness, build, adv;
    std::vector<std::string> locals;
    HotMap hot;
    BuildOpts bopts;
    bool frame_local = true;  // choose local data after the frame budget
    bool auto_jobs = true;    // location of fn without a processor after the simulator
    CompileOpts opts;
    bool autov = true;  // variant choice; any setting by hand turns it off
    uint32_t budget_gpu = 0, budget_dsp = 0;  // size budget per core in bytes (0: none)
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "missing value after %s\n", a.c_str());
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--help" || a == "-h" || a == "-?") {
            usage();
            return 0;
        } else if (a == "-o") out = next();
        else if (a == "--jdb") jdb = next();
        else if (a == "--report") report = next();
        else if (a == "--harness") harness = next();
        else if (a == "--build") build = next();
        else if (a == "--advise") adv = next();
        else if (a == "--local") locals.push_back(next());
        else if (a == "--hot") {
            // --hot NAME=field,field
            const std::string v = next();
            const size_t q = v.find('=');
            if (q == std::string::npos || q == 0 || q + 1 == v.size()) {
                std::fprintf(stderr, "--hot NAME=field,field\n");
                return 2;
            }
            std::string f;
            for (size_t i = q + 1; i <= v.size(); ++i) {
                if (i == v.size() || v[i] == ',') {
                    if (!f.empty()) hot[v.substr(0, q)].push_back(f);
                    f.clear();
                } else {
                    f += v[i];
                }
            }
        }
        else if (a == "--lib") bopts.start = false;
        else if (a == "--no-sched") opts.schedule = false, autov = false;
        else if (a == "--no-hoist") opts.hoist = false, autov = false;
        else if (a == "--no-jumpreg") opts.jump_reg = false, autov = false;
        else if (a == "--no-induce") opts.induce = false, autov = false;
        else if (a == "--no-reuse") opts.cse = false;
        else if (a == "--no-prov") opts.no_prov = true;
        else if (a == "--no-shared") opts.no_shared = true;
        else if (a == "--no-hoistld") opts.no_hoistld = true;
        else if (a == "--no-purecall") opts.no_purecall = true;
        else if (a == "--no-narrow") opts.no_narrow = true;
        else if (a == "--no-bank") opts.no_bank = true;
        else if (a == "--regs" && i + 1 < argc) {
            opts.regs = std::atoi(argv[++i]);
            if (opts.regs < 21 || opts.regs > 32) { std::fprintf(stderr, "--regs: 21 to 32\n"); return 2; }
        }
        else if (a == "--keep" && i + 1 < argc) {   // --keep 26 or 23,26
            for (const char* p = argv[++i]; *p;) {
                const int r = std::atoi(p);
                if (r < 0 || r > 31) { std::fprintf(stderr, "--keep: registers 0 to 31\n"); return 2; }
                opts.keep |= 1u << r;
                while (*p && *p != ',') ++p;
                if (*p) ++p;
            }
        }
        else if (a == "--hold-local") opts.hold_local = true, autov = false;
        else if (a == "--on-tom") hot["job:tom:" + next()];  // job on Tom instead of Jerry
        else if (a == "--no-auto-jobs") auto_jobs = false;
        else if (a == "--frame-meter") hot["frame:meter"];  // measurement version of frame
        else if (a == "--no-frame-local") frame_local = false;
        else if (a == "--unroll") opts.unroll = true, autov = false;
        else if (a == "--no-auto") autov = false;
        else if (a == "--index") opts.index = true, autov = false;
        else if (a == "--budget-gpu") budget_gpu = uint32_t(std::stoul(next()));
        else if (a == "--budget-dsp") budget_dsp = uint32_t(std::stoul(next()));
        else if (!a.empty() && a[0] != '-' && in.empty()) in = a;
        else {
            std::fprintf(stderr, "unknown option %s (--help)\n", a.c_str());
            return 2;
        }
    }
    if (opts.regs && !harness.empty()) {   // the measurement frame holds r20..r31
        std::fprintf(stderr, "--regs is for code inside an assembler program, not with --harness (r20..r31 belong to the frame)\n");
        return 2;
    }
    if (in.empty()) {
        usage();
        return 2;
    }
    std::string text;
    if (!read_text(in, text)) {
        std::fprintf(stderr, "cannot read %s\n", in.c_str());
        return 1;
    }
    Source src;
    try {
        // import: the assembled text replaces that of the main file, also for the advisor and the report
        src = load_source(in, text, read_text);
        text = src.text;
        Unit u = parse(in, src, hot);
        for (const std::string& n : locals) apply_local(u, n);
        // location of the jobs (start/finish) after the simulator
        std::string job_report;
        if (!build.empty() && bopts.start && !u.job_all.empty() && (auto_jobs || u.job_auto.empty())) {
            auto compile = [&](const Unit& v) {
                std::vector<Compiled> c;
                if (autov) c = compile_auto(v, opts);
                else
                    for (const Func& f : v.funcs) c.push_back(compile_func(v, f, opts));
                if (!autov) settle_calls(v, c);
                return c;
            };
            auto reparse = [&](const HotMap& h) {
                Unit v = parse(in, src, h);
                for (const std::string& n : locals) apply_local(v, n);
                return v;
            };
            const JobChoice jc = choose_jobs(u, hot, reparse, compile, bopts, in);
            for (const std::string& n : jc.tom) hot["job:tom:" + n];
            u = parse(in, src, hot);
            for (const std::string& n : locals) apply_local(u, n);
            job_report = jc.report;
        }
        // choose local data after the frame budget (only programs with frame and their own start)
        std::string frame_local_report = job_report;
        if (!build.empty() && u.frame_fields && bopts.start && frame_local) {
            auto compile = [&](const Unit& v) {
                std::vector<Compiled> c;
                if (autov) c = compile_auto(v, opts);
                else
                    for (const Func& f : v.funcs) c.push_back(compile_func(v, f, opts));
                if (!autov) settle_calls(v, c);
                return c;
            };
            auto reparse = [&] {
                Unit v = parse(in, src, hot);
                for (const std::string& n : locals) apply_local(v, n);
                return v;
            };
            const FrameLocal fl = choose_frame_locals(u, reparse, compile, bopts, in);
            for (const std::string& n : fl.chosen) apply_local(u, n);
            frame_local_report = fl.report;
        }
        // the mixer's share of Jerry
        if (!build.empty() && !u.sounds.empty()) {
            auto compile = [&](const Unit& v) {
                std::vector<Compiled> c;
                if (autov) c = compile_auto(v, opts);
                else
                    for (const Func& f : v.funcs) c.push_back(compile_func(v, f, opts));
                if (!autov) settle_calls(v, c);
                return c;
            };
            auto reparse = [&] {
                Unit v = parse(in, src, hot);
                for (const std::string& n : locals) apply_local(v, n);
                return v;
            };
            const SoundBudget sb = sound_budget(u, reparse, compile, bopts, in);
            frame_local_report += sb.report;
            if (sb.over) {
                std::fprintf(stderr, "%s", sb.report.c_str());
                return 1;
            }
        }
        if (!adv.empty()) {
            const Advice a = advise(in, text, opts, autov);
            std::string ab = adv;
            if (ab.size() > 3 && ab.substr(ab.size() - 3) == ".md") ab.resize(ab.size() - 3);
            ab += ".ab";
            if (!write_text(adv, a.md) || !write_text(ab, a.ab)) {
                std::fprintf(stderr, "cannot write %s\n", adv.c_str());
                return 1;
            }
        }
        std::vector<Compiled> fs;
        if (autov) fs = compile_auto(u, opts);
        else
            for (const Func& f : u.funcs) fs.push_back(compile_func(u, f, opts));
        if (!autov) settle_calls(u, fs);
        // size budget per core (bytes of the functions)
        std::string budget_report;
        for (auto [cpu, bud] : {std::pair{Cpu::Gpu, budget_gpu}, std::pair{Cpu::Dsp, budget_dsp}})
            if (bud && !fit_budget(fs, cpu, bud, budget_report)) {
                std::fprintf(stderr, "%s", budget_report.c_str());
                return 1;
            }
        if (!budget_report.empty()) std::fprintf(stderr, "%s", budget_report.c_str());
        if (budget_gpu || budget_dsp) settle_calls(u, fs);  // swapped callees
        // output per processor
        std::vector<Program> outs;
        for (Cpu cpu : {Cpu::Gpu, Cpu::Dsp}) {
            bool any = false;
            for (const Compiled& c : fs) any |= c.src->cpu == cpu;
            if (!any) continue;
            Program p;
            p.cpu = cpu;
            p.org = cpu == Cpu::Gpu ? 0xF03000 : 0xF1B000;
            for (const Compiled& c : fs)
                if (c.src->cpu == cpu) append(p, c);
            if (cpu == Cpu::Gpu) append_data(p, u, cpu);
            p.align4();
            p.assign();
            outs.push_back(std::move(p));
        }
        if (!out.empty()) {
            std::ostringstream o;
            o << "; generated by jagcc from " << in << "\n";
            for (const Program& p : outs) {
                o << "\n\t" << (p.cpu == Cpu::Gpu ? ".gpu" : ".dsp") << "\n\t.org\t$" << std::hex << std::uppercase
                  << p.org << std::dec << "\n" << p.text(&u) << "\t.68000\n";
            }
            if (!write_text(out, o.str())) {
                std::fprintf(stderr, "cannot write %s\n", out.c_str());
                return 1;
            }
        }
        std::vector<Harness> hs;
        if (!harness.empty() || !report.empty()) {
            for (Cpu cpu : {Cpu::Gpu, Cpu::Dsp}) {
                bool any = false;
                for (const Test& t : u.tests)
                    for (const Compiled& c : fs) any |= c.src->name == t.func && c.src->cpu == cpu;
                if (any) hs.push_back(make_harness(u, fs, cpu));
            }
        }
        if (!harness.empty()) {
            for (const Harness& h : hs) {
                const std::string base = harness + (h.prog.cpu == Cpu::Gpu ? "_gpu" : "_dsp");
                if (!write_text(base + ".s", h.text) || !write_text(base + ".pred", pred_text(h, u)) ||
                    !write_text(base + ".jdb", jdb_text(u, {&h.prog}))) {
                    std::fprintf(stderr, "cannot write %s.*\n", base.c_str());
                    return 1;
                }
            }
        }
        if (!build.empty()) {
            // if an image does not fit, choose smaller variants and build again
            Build bd;
            for (int tries = 0;; ++tries) {
                try {
                    bd = make_build(u, fs, bopts, in);
                    break;
                } catch (const TooBig& e) {
                    const Cpu c = e.dsp ? Cpu::Dsp : Cpu::Gpu;
                    uint32_t now = 0;
                    for (const Compiled& x : fs)
                        if (x.src->cpu == c) now += code_bytes(x);
                    std::string rep;
                    if (tries >= 4 || now <= e.over || !fit_budget(fs, c, now - e.over, rep)) {
                        // E154: main message first, then the largest functions (feedback: the budget line came
                        // before "too large", and only --report showed the size per function)
                        std::vector<std::pair<uint32_t, std::string>> big;
                        for (const Compiled& x : fs)
                            if (x.src->cpu == c) big.emplace_back(code_bytes(x), x.src->name);
                        std::sort(big.begin(), big.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
                        std::string m = std::string(e.what()) + " (" + std::to_string(e.over) + " bytes over)\n";
                        m += "  largest functions on " + std::string(e.dsp ? "Jerry" : "Tom") + " (code bytes, " +
                             std::to_string(now) + " in all):\n";
                        for (size_t k = 0; k < big.size() && k < 8; ++k) {
                            char ln[160];
                            std::snprintf(ln, sizeof ln, "    %6u  %s\n", unsigned(big[k].first), big[k].second.c_str());
                            m += ln;
                        }
                        if (big.size() > 8) m += "    ... " + std::to_string(big.size() - 8) + " more\n";
                        std::string r = rep;
                        while (!r.empty() && r.back() == '\n') r.pop_back();
                        if (!r.empty()) m += "  smaller variants tried: " + r + "\n";
                        m += e.dsp ? "  ways out: mark rarely called functions `dsp overlay fn` (loaded from DRAM when called), "
                                     "move work to Tom, or put large local data into DRAM"
                                   : "  ways out: mark rarely called functions `gpu overlay fn` (loaded from DRAM when "
                                     "called), move work to Jerry, or put large local data into DRAM";
                        m += "; jagcc --report shows cycles per function";
                        throw TooBig(e.dsp, e.over, m);
                    }
                    std::fprintf(stderr, "%s too large by %u bytes, smaller variants:\n%s", e.dsp ? "Jerry" : "Tom",
                                 unsigned(e.over), rep.c_str());
                }
            }
            std::vector<const Program*> ps;
            for (const Program& p : bd.progs) ps.push_back(&p);
            if (!write_text(build + ".s", bd.asm_text) || !write_text(build + ".h", bd.header) ||
                !write_text(build + ".map", bd.map + (frame_local_report.empty() ? "" : "\n" + frame_local_report)) || !write_text(build + ".jdb", jdb_text(u, ps) + pred_lines(bd))) {
                std::fprintf(stderr, "cannot write %s.*\n", build.c_str());
                return 1;
            }
            for (const BuildMain& m : bd.mains) {
                if (!m.ok) {
                    std::fprintf(stderr, "%s (%s): Simulator: %s\n", m.func.c_str(), m.cpu == Cpu::Gpu ? "Tom" : "Jerry",
                                 m.err.c_str());
                    return 1;
                }
                if (m.irq >= 0)
                    std::printf("%s (%s, interrupt %d): %.2f cycles body with frame per interrupt, plus entry and "
                                "return (37 cycles with 13 instructions)%s\n",
                                m.func.c_str(), m.cpu == Cpu::Gpu ? "Tom" : "Jerry", m.irq, m.cycles,
                                m.hw.empty() ? "" : "  HARDWARE BUG");
                else if (m.endless)
                    std::printf("%s (%s): does not return (game loop), no prediction\n", m.func.c_str(),
                                m.cpu == Cpu::Gpu ? "Tom" : "Jerry");
                else
                    std::printf("%s (%s): %.2f cycles predicted, result %u%s\n", m.func.c_str(),
                                m.cpu == Cpu::Gpu ? "Tom" : "Jerry", m.cycles, m.r0, m.hw.empty() ? "" : "  HARDWARE BUG");
                for (const auto& h : m.hw) std::printf("  %s\n", h.c_str());
            }
            std::fputs(bd.frame_report.c_str(), stdout);
            std::fputs(bd.list_warning.c_str(), stdout);
            std::fputs(frame_local_report.c_str(), stdout);
            std::printf("Result block $%X ('JCOK', r0 Tom, r0 Jerry, runs)\n", bd.result);
        }
        if (!jdb.empty()) {
            std::vector<const Program*> ps;
            for (const Program& p : outs) ps.push_back(&p);
            if (!write_text(jdb, jdb_text(u, ps))) {
                std::fprintf(stderr, "cannot write %s\n", jdb.c_str());
                return 1;
            }
        }
        if (!report.empty() && !write_text(report, report_text(u, fs, hs))) {
            std::fprintf(stderr, "cannot write %s\n", report.c_str());
            return 1;
        }
        // short version
        for (const Harness& h : hs) {
            for (const Pred& p : h.preds) {
                if (!p.k || p.func.empty()) continue;
                const bool bad = p.has_expect && p.r0_first != p.expect;
                std::printf("%-28s %8.2f cycles per call  result %u%s%s\n", p.text.c_str(),
                            per_call(h, p), p.r0_first,
                            p.has_expect ? (bad ? " WRONG, expected " + std::to_string(p.expect) : std::string(" correct")).c_str() : "",
                            p.first.hw.empty() ? "" : "  HARDWARE BUG");
            }
        }
    } catch (const CompileError& e) {
        // place in the file the line comes from (import)
        std::string at = e.at;
        if (at.empty() && src.files.size() > 1 && e.line >= 1 && size_t(e.line) <= src.origin.size()) {
            const auto& o = src.origin[size_t(e.line - 1)];
            at = src.files[size_t(o.first)] + ":" + std::to_string(o.second);
        }
        if (at.empty()) at = e.line >= 1 ? in + ":" + std::to_string(e.line) : in;  // E154: no line, no ":0"
        std::fprintf(stderr, "%s: %s\n", at.c_str(), e.what());
        // the line itself and, for an unknown name, the most similar known one (typo)
        std::vector<std::string> lines;
        {
            std::istringstream is(src.text);
            for (std::string l; std::getline(is, l);) lines.push_back(l);
        }
        if (e.line >= 1 && size_t(e.line) <= lines.size()) {
            std::string l = lines[size_t(e.line - 1)];
            while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
            if (!l.empty()) std::fprintf(stderr, "    %s\n", l.c_str());
        }
        const std::string msg = e.what();
        for (const char* pre : {"unknown name ", "unknown function "})
            if (msg.rfind(pre, 0) == 0) {
                const std::string bad = msg.substr(std::strlen(pre));
                const std::string best = closest_name(bad, src.text);
                if (!best.empty()) std::fprintf(stderr, "    did you mean %s?\n", best.c_str());
            }
        return 1;
    }
    return 0;
}
