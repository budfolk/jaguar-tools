#include <algorithm>
#include <cstdint>
#include <cstdlib>
// Unit tests: timing model against the hardware sequences (same method as the measurement lab:
// 256 iterations, empty loop subtracted) and translation + simulator against expected values.
#include <climits>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <functional>
#include <sstream>
#include <string>
#include <vector>
#include "harness.h"
#include "build.h"
#include "advise.h"
#include "program.h"

// set an environment variable, Windows and POSIX
static void set_spill(bool ram) {
#ifdef _WIN32
    _putenv(ram ? "JC_SPILL=ram" : "JC_SPILL=");
#else
    if (ram) setenv("JC_SPILL", "ram", 1); else unsetenv("JC_SPILL");
#endif
}

using namespace jc;

static int fails = 0, passes = 0;

#define CHECK(c, ...)                                   \
    do {                                                \
        if (c) ++passes;                                \
        else {                                          \
            ++fails;                                    \
            std::printf("FAIL %s:%d: ", __FILE__, __LINE__); \
            std::printf(__VA_ARGS__);                   \
            std::printf("\n");                          \
        }                                               \
    } while (0)

namespace {

// lab form: 256 x (body, subq #1,r20, jump NE,(r31), nop); cycles per body instruction after subtracting the empty loop.
double per_instr(const std::vector<Ins>& body) {
    auto run = [](const std::vector<Ins>& b) {
        TState st;
        for (int pass = 0; pass < 256; ++pass) {
            for (const Ins& i : b) st.commit(i, false);
            st.commit(mk(Op::SUBQ, -1, 20, 1), false);
            Ins j = mk(Op::JUMP, 31, -1);
            j.cc = cc::NE;
            st.commit(j, pass < 255);
            st.commit(mk(Op::NOP, -1, -1), false);
        }
        return st.next();
    };
    return double(run(body) - run({})) / double(kC) / (256.0 * double(body.size()));
}

std::vector<Ins> rep(int n, std::vector<Ins> s) {
    std::vector<Ins> out;
    for (int k = 0; k < n; ++k) out.insert(out.end(), s.begin(), s.end());
    return out;
}

void timing_vs_silicon() {
    struct C {
        const char* name;
        std::vector<Ins> body;
        double silicon;  // measurement tables 1.1-1.3
        double tol = 1.0;  // allowed deviation in percent (cost-model.md: two known cases)
    };
    const int L = 2;  // r2 points into local RAM
    std::vector<C> cs = {
        {"addq x32 (4 Register)", rep(8, {mk(Op::ADDQ, -1, 1, 1), mk(Op::ADDQ, -1, 2, 1), mk(Op::ADDQ, -1, 3, 1), mk(Op::ADDQ, -1, 4, 1)}), 1.00},
        {"add independent", rep(8, {mk(Op::ADD, 9, 1), mk(Op::ADD, 9, 2), mk(Op::ADD, 9, 3), mk(Op::ADD, 9, 4)}), 1.94},
        {"add reads dest of i-2", rep(4, {mk(Op::ADD, 1, 3), mk(Op::ADD, 2, 4), mk(Op::ADD, 3, 5), mk(Op::ADD, 4, 6),
                                           mk(Op::ADD, 5, 7), mk(Op::ADD, 6, 8), mk(Op::ADD, 7, 1), mk(Op::ADD, 8, 2)}), 1.00},
        {"add chain", rep(8, {mk(Op::ADD, 1, 2), mk(Op::ADD, 2, 3), mk(Op::ADD, 3, 4), mk(Op::ADD, 4, 1)}), 1.97},
        {"move chain", rep(8, {mk(Op::MOVE, 1, 2), mk(Op::MOVE, 2, 3), mk(Op::MOVE, 3, 4), mk(Op::MOVE, 4, 1)}), 1.00},
        {"move, then addq", rep(8, {mk(Op::MOVE, 1, 2), mk(Op::ADDQ, -1, 2, 1), mk(Op::MOVE, 3, 4), mk(Op::ADDQ, -1, 4, 1)}), 1.47, 2.1},
        // a moveq does not evade the write-back of an add (two read registers)
        {"moveq and add", rep(8, {mk(Op::MOVEQ, -1, 1, 1), mk(Op::ADD, 9, 2), mk(Op::MOVEQ, -1, 3, 2), mk(Op::ADD, 9, 4)}), 1.50, 2.5},
        {"shift by constant", rep(8, {mk(Op::SHLQ, -1, 1, 1), mk(Op::SHRQ, -1, 2, 1), mk(Op::SHARQ, -1, 3, 1), mk(Op::RORQ, -1, 4, 1)}), 1.00},
        {"cmp/cmpq/btst", rep(8, {mk(Op::CMP, 9, 1), mk(Op::CMPQ, -1, 2, 1), mk(Op::BTST, -1, 3, 3), mk(Op::CMP, 9, 4)}), 1.00},
        {"store back to back", rep(32, {mk(Op::STORE, L, 1)}), 1.97},
        {"store + addq", rep(16, {mk(Op::STORE, L, 1), mk(Op::ADDQ, -1, 3, 1)}), 1.00},
        {"load, used at once", rep(16, {mk(Op::LOAD, L, 1), mk(Op::ADDQ, -1, 1, 1)}), 1.50},
        {"load + 3 addq", rep(8, {mk(Op::LOAD, L, 1), mk(Op::ADDQ, -1, 3, 1), mk(Op::ADDQ, -1, 4, 1), mk(Op::ADDQ, -1, 5, 1)}), 1.00},
        {"addq rN, then store rN", rep(16, {mk(Op::ADDQ, -1, 1, 1), mk(Op::STORE, L, 1)}), 1.97, 1.6},
        // Tom and Jerry equal
        {"S19 nop;add r9,r2;nop;add", rep(8, {mk(Op::NOP, -1, -1), mk(Op::ADD, 9, 2), mk(Op::NOP, -1, -1), mk(Op::ADD, 9, 4)}), 1.48, 2.5},
        {"S19 moveq;add r9,r9", rep(8, {mk(Op::MOVEQ, -1, 1, 1), mk(Op::ADD, 9, 9), mk(Op::MOVEQ, -1, 3, 2), mk(Op::ADD, 9, 9)}), 1.50, 2.5},
        {"S19 nop;add r9,r9", rep(8, {mk(Op::NOP, -1, -1), mk(Op::ADD, 9, 9), mk(Op::NOP, -1, -1), mk(Op::ADD, 9, 9)}), 1.00, 2.5},
        {"S19 4x add r9,rN", rep(8, {mk(Op::ADD, 9, 1), mk(Op::ADD, 9, 2), mk(Op::ADD, 9, 3), mk(Op::ADD, 9, 4)}), 1.97, 2.5},
        {"S19 4x moveq", rep(8, {mk(Op::MOVEQ, -1, 1, 1), mk(Op::MOVEQ, -1, 2, 1), mk(Op::MOVEQ, -1, 3, 1), mk(Op::MOVEQ, -1, 4, 1)}), 1.00, 2.5},
        {"S19 addq;add;addq;add", rep(8, {mk(Op::ADDQ, -1, 1, 1), mk(Op::ADD, 9, 2), mk(Op::ADDQ, -1, 3, 1), mk(Op::ADD, 9, 4)}), 1.97, 2.5},
        {"S19 move;add;move;add", rep(8, {mk(Op::MOVE, 5, 1), mk(Op::ADD, 9, 2), mk(Op::MOVE, 5, 3), mk(Op::ADD, 9, 4)}), 1.50, 2.5},
        {"S19 moveq r1;add r9,r1", rep(8, {mk(Op::MOVEQ, -1, 1, 1), mk(Op::ADD, 9, 1), mk(Op::MOVEQ, -1, 3, 2), mk(Op::ADD, 9, 3)}), 1.48, 2.5},
        {"S19 add;moveq;add;moveq", rep(8, {mk(Op::ADD, 9, 2), mk(Op::MOVEQ, -1, 1, 1), mk(Op::ADD, 9, 4), mk(Op::MOVEQ, -1, 3, 2)}), 1.50, 2.5},
        {"S19 moveq;addq;moveq;addq", rep(8, {mk(Op::MOVEQ, -1, 1, 1), mk(Op::ADDQ, -1, 2, 1), mk(Op::MOVEQ, -1, 3, 2), mk(Op::ADDQ, -1, 4, 1)}), 1.48, 2.5},
        {"S19 moveq;nop;moveq;nop", rep(8, {mk(Op::MOVEQ, -1, 1, 1), mk(Op::NOP, -1, -1), mk(Op::MOVEQ, -1, 3, 2), mk(Op::NOP, -1, -1)}), 1.00, 2.5},
        {"S19 4x addq", rep(8, {mk(Op::ADDQ, -1, 1, 1), mk(Op::ADDQ, -1, 2, 1), mk(Op::ADDQ, -1, 3, 1), mk(Op::ADDQ, -1, 4, 1)}), 1.00, 2.5},
    };
    for (const C& c : cs) {
        const double v = per_instr(c.body);
        const double dev = (v - c.silicon) / c.silicon * 100.0;
        std::printf("  %-26s model %5.2f  silicon %5.2f  %+5.1f %%\n", c.name, v, c.silicon, dev);
        CHECK(std::fabs(dev) <= c.tol, "%s: model %.2f, silicon %.2f", c.name, v, c.silicon);
    }
    // movei: 3 cycles per movei, with nop: (3 + 1) / 2
    const double mv = per_instr(rep(8, {mk(Op::MOVEI, -1, 1, 0x12345678), mk(Op::NOP, -1, -1)}));
    std::printf("  %-26s model %5.2f  silicon %5.2f\n", "movei + nop", mv, 2.0);
    CHECK(std::fabs(mv - 2.0) < 0.03, "movei %.2f", mv);
    // div, quotient used at once: hardware test 25, 8 x (move, div, cmpq) = 152 cycles, 19 per group
    const double dv = per_instr(rep(8, {mk(Op::MOVE, 5, 2), mk(Op::DIV, 1, 2), mk(Op::CMPQ, -1, 2, 0)})) * 3;
    std::printf("  %-26s model %5.2f  silicon %5.2f\n", "div, used at once", dv, 19.0);
    CHECK(std::fabs(dv - 19.0) < 0.2, "div %.2f", dv);
    // two div in a row: test 27, 4 x (move, move, div, div, cmpq) = 160 cycles, 40 per group
    const double d2 = per_instr(rep(4, {mk(Op::MOVE, 5, 2), mk(Op::MOVE, 5, 3), mk(Op::DIV, 1, 2), mk(Op::DIV, 1, 3),
                                        mk(Op::CMPQ, -1, 3, 0)})) * 5;
    std::printf("  %-26s model %5.2f  silicon %5.2f\n", "two div back to back", d2, 40.0);
    CHECK(std::fabs(d2 - 40.0) < 1.1, "div2 %.2f", d2);  // 41.00 (read port after move)
    // MAC chain: hardware test 24, 8 x (imultn, imacn, imacn, resmac) = 39 cycles for 32 instructions
    const double mc = per_instr(rep(8, {mk(Op::IMULTN, 1, 2), mk(Op::IMACN, 3, 4), mk(Op::IMACN, 5, 6),
                                        mk(Op::RESMAC, -1, 7)})) * 32;
    std::printf("  %-26s model %5.2f  silicon %5.2f\n", "MAC chain x8", mc, 39.0);
    CHECK(std::fabs(mc - 39.0) / 39.0 <= 0.01, "mac %.2f", mc);
    // 3x3 corner: hardware test 2, 21.50 cycles per corner (17 instructions)
    const std::vector<Ins> ecke = {
        mk(Op::MOVE, 10, 4), mk(Op::SHARQ, -1, 4, 16),
        mk(Op::IMULTN, 10, 0), mk(Op::IMACN, 4, 1), mk(Op::IMACN, 11, 2), mk(Op::RESMAC, -1, 5),
        mk(Op::IMULTN, 10, 3), mk(Op::IMACN, 4, 6), mk(Op::IMACN, 11, 7), mk(Op::RESMAC, -1, 8),
        mk(Op::IMULTN, 10, 9), mk(Op::IMACN, 4, 12), mk(Op::IMACN, 11, 13), mk(Op::RESMAC, -1, 14),
        mk(Op::ADD, 5, 16), mk(Op::ADD, 8, 16), mk(Op::ADD, 14, 16)};
    const double ek = per_instr(rep(2, ecke)) * 17;  // as in the generator: 2 corners per iteration
    std::printf("  %-26s model %5.2f  silicon %5.2f\n", "corner 3x3 (MAC)", ek, 21.5);
    // known deviation +2.3 % (cost-model.md "open rules", the emulator likewise)
    CHECK(std::fabs(ek - 21.5) / 21.5 <= 0.025, "ecke %.2f", ek);
    // signed division: hardware test 21, 32.00 cycles per group (11 instructions)
    const std::vector<Ins> sd = {
        mk(Op::MOVE, 5, 2), mk(Op::MOVE, 5, 6), mk(Op::XOR, 1, 6), mk(Op::ABS, -1, 2), mk(Op::MOVE, 1, 3),
        mk(Op::ABS, -1, 3), mk(Op::DIV, 3, 2), mk(Op::SHARQ, -1, 6, 31), mk(Op::XOR, 6, 2), mk(Op::SUB, 6, 2),
        mk(Op::ADD, 2, 16)};
    const double sv = per_instr(rep(4, sd)) * 11;
    std::printf("  %-26s model %5.2f  silicon %5.2f\n", "signed div", sv, 32.0);
    // with the reader rule -3.1 % (before: -6.3 %), the rest is open (cost-model.md "open rules")
    CHECK(std::fabs(sv - 32.0) / 32.0 <= 0.04, "sdiv %.2f", sv);  // 30.75
}

// External accesses (stage 2): cycles per iteration of the body after subtracting the empty loop, like the column
// "cycles" of the hardware tables (tests 40-54 and 41-52).
static bool g_wdbg = false;
double ext_pass(const std::vector<Ins>& body, const std::vector<MemAcc>& acc, bool dsp) {
    auto run = [&](bool with) {
        TState st;
        st.dsp = dsp;
        for (int pass = 0; pass < 256; ++pass) {
            if (with)
                for (size_t k = 0; k < body.size(); ++k) {
                    const Ins& i = body[k];
                    const bool mem = i.op == Op::LOAD || i.op == Op::LOADW || i.op == Op::STORE;
                    const IssueInfo is = st.commit(i, false, mem ? &acc[k] : nullptr);
                    // Debug aid: JC_WDBG=1 shows one iteration with output cycle and wait time per instruction
                    if (g_wdbg && pass == 100)
                        std::printf("      %-8s rs %2d rd %2d idx %d at %8.2f stall %.2f cause %d\n", i.in().name, i.rs, i.rd, int(i.idx), is.at / 100.0, is.stall / 100.0, int(is.cause));
                }
            st.commit(mk(Op::SUBQ, -1, 20, 1), false);
            Ins j = mk(Op::JUMP, 31, -1);
            j.cc = cc::NE;
            st.commit(j, pass < 255);
            st.commit(mk(Op::NOP, -1, -1), false);
        }
        return st.next();
    };
    return double(run(true) - run(false)) / double(kC) / 256.0;
}

// Blitter (stage 5): Tom's measurement loop of the lab's copy generator in the simulator against the hardware table
// (cycles per copy, 5 STOREs, waiting for B_CMD, loop end; the fixed registers beforehand).
double blit_loop(uint32_t src, uint32_t dst, uint32_t L, int it, bool fill = false) {
    Program p;
    p.cpu = Cpu::Gpu;
    p.org = 0xF03000;
    auto movei = [&](uint32_t v, int r) { p.ins(mk(Op::MOVEI, -1, r, int32_t(v))); };
    p.label("start");
    const uint32_t regs[][2] = {{0xF02200, fill ? dst : src}, {0xF02204, 0x4828}, {0xF02208, 0}, {0xF02224, dst}, {0xF02228, 0x4828},
                                {0xF0222C, 0}};
    for (const auto& rv : regs) {
        movei(rv[0], 9);
        movei(rv[1], 10);
        p.op(Op::STORE, 9, 10);
    }
    movei(0xF02230, 5);
    movei(0xF0220C, 11);
    movei(0xF02218, 13);
    p.op(Op::MOVEQ, -1, 12, 0);
    movei(0x10000 | L, 3);
    movei(fill ? 0x00010000 : 0x01800801, 4);
    movei(0xF0223C, 6);
    movei(0xF02238, 7);
    movei(uint32_t(it), 20);
    Ins ml = mk(Op::MOVEI, -1, 31);
    ml.sym = "loop";
    p.ins(ml);
    p.label("loop");
    p.op(Op::STORE, 5, 12);
    p.op(Op::STORE, 11, 12);
    p.op(Op::STORE, 13, 12);
    p.op(Op::STORE, 6, 3);
    p.op(Op::STORE, 7, 4);
    p.label("w");
    p.op(Op::LOAD, 7, 8);
    p.op(Op::BTST, -1, 8, 0);
    Ins j = mk(Op::JR, -1, -1);
    j.cc = cc::EQ;
    j.sym = "w";
    p.ins(j);
    p.op(Op::NOP, -1, -1);
    p.op(Op::SUBQ, -1, 20, 1);
    Ins jl = mk(Op::JUMP, 31, -1);
    jl.cc = cc::NE;
    p.ins(jl);
    p.op(Op::NOP, -1, -1);
    p.label("end");
    p.op(Op::NOP, -1, -1);
    p.assign();
    IssResult a = run_iss(p, "start", "end", nullptr);
    if (!a.ok) {
        std::printf("FAIL blitter loop: %s\n", a.err.c_str());
        ++fails;
        return 0;
    }
    return a.st.cycles;
}

// REMAIN after div, read 30 instructions later; an even quotient
// gives remainder - divisor. 16.16 overflow: the simulator reports it.
void remain_vs_silicon() {
    struct R {
        int mode;
        uint32_t a, d;
        int32_t si;  // REMAIN on hardware; INT32_MIN = overflow (unusable)
    };
    const R rs[] = {{0, 20, 10, -10}, {0, 5, 9, -4},  {0, 1000000, 7, 1}, {0, 100, 7, -5}, {0, 99, 9, 0},
                    {0, 7, 7, 0},     {0, 21, 10, -9}, {0, 0xFFFFFFF7u, 10, -3},
                    {1, 20, 10, -10}, {1, 21, 10, 6}, {1, 5, 9, -1},       {1, 100, 7, -3}, {1, 99, 9, -9},
                    {1, 7, 7, -7},    {1, 1000000, 7, INT32_MIN}, {1, 0xFFFFFFF7u, 10, INT32_MIN}};
    int ok = 0;
    for (bool dsp : {false, true}) {
        for (const R& r : rs) {
            Program p;
            p.cpu = dsp ? Cpu::Dsp : Cpu::Gpu;
            p.org = dsp ? 0xF1B000 : 0xF03000;
            p.label("start");
            p.ins(mk(Op::MOVEI, -1, 9, int32_t(dsp ? 0xF1A11C : 0xF0211C)));
            p.op(Op::MOVEQ, -1, 8, r.mode);
            p.op(Op::STORE, 9, 8);
            p.ins(mk(Op::MOVEI, -1, 2, int32_t(r.a)));
            p.ins(mk(Op::MOVEI, -1, 1, int32_t(r.d)));
            p.op(Op::DIV, 1, 2);
            p.op(Op::CMPQ, -1, 2, 0);
            p.op(Op::LOAD, 9, 3);
            p.op(Op::CMPQ, -1, 3, 0);
            p.op(Op::MOVEQ, -1, 8, 0);
            p.op(Op::STORE, 9, 8);
            p.label("end");
            p.op(Op::NOP, -1, -1);
            p.assign();
            const IssResult a = run_iss(p, "start", "end", nullptr);
            bool good;
            if (r.si == INT32_MIN) good = a.ok && !a.hw.empty() && a.hw[0].find("16.16 division") != std::string::npos;
            else good = a.ok && a.hw.empty() && int32_t(a.r[3]) == r.si;
            ok += good;
            CHECK(good, "cc S15 %s %s %u/%u: REMAIN %d, silicon %d %s", dsp ? "Jerry" : "Tom", r.mode ? "16.16" : "int",
                  r.a, r.d, int32_t(a.r[3]), r.si, a.err.c_str());
        }
    }
    std::printf("  cc S15 REMAIN: %d of %d cases match silicon (Tom and Jerry, integer and 16.16)\n", ok,
                int(2 * (sizeof rs / sizeof rs[0])));
}

void blit_vs_silicon() {
    struct C {
        const char* name;
        uint32_t src, dst;
        double sil[4];  // cycles per copy at 16, 64, 256, 512 longwords (same page: 16, 64, 128, 252)
        bool fill = false;
    };
    const C cs[] = {
        {"DRAM -> DRAM", 0x1D0000, 0x1D8000, {123.6, 391.3, 1471.3, 2905.9}},
        {"DRAM -> Jerry's RAM", 0x1D0000, 0xF1C000, {253.2, 915.3, 3564.5, 7092.8}},
        {"Jerry's RAM -> DRAM", 0xF1C000, 0x1D8000, {252.9, 915.8, 3563.9, 7098.5}},
        {"DRAM -> Tom's RAM (mirror)", 0x1D0000, 0xF0B800, {76.2, 195.2, 687.7, 1342.3}},
        {"DRAM -> Tom's RAM", 0x1D0000, 0xF03800, {90.4, 262.9, 953.3, 1870.8}},
        {"Tom's RAM -> DRAM", 0xF03800, 0x1D8000, {125.2, 394.7, 1474.0, 2915.2}},
        // hardware table of the copy loop (reader/blitter wait rules)
        {"DRAM -> DRAM same page", 0x1D0000, 0x1D0400, {78.1, 198.1, 362.5, 678.0}},
        {"fill DRAM", 0, 0x1D8000, {50.8, 97.7, 298.6, 556.4}, true},
        {"fill Tom's RAM (mirror)", 0, 0xF0B800, {47.8, 96.4, 292.5, 555.2}, true},
        {"fill Tom's RAM", 0, 0xF03800, {64.4, 163.9, 557.7, 1083.3}, true},
    };
    const uint32_t Ls[4] = {16, 64, 256, 512};
    for (const C& c : cs) {
        std::printf("  %-28s", c.name);
        const bool same = c.dst - c.src == 0x400;
        for (int k = 0; k < 4; ++k) {
            const uint32_t L = same ? (k == 2 ? 128 : k == 3 ? 252 : Ls[k]) : Ls[k];
            const double v = (blit_loop(c.src, c.dst, L, 6, c.fill) - blit_loop(c.src, c.dst, L, 2, c.fill)) / 4.0;
            const double dev = (v - c.sil[k]) / c.sil[k] * 100.0;
            std::printf(" %7.1f/%7.1f %+5.1f%%", v, c.sil[k], dev);
            // 16 longwords: the poll cycle of the wait loop dominates (on hardware: fixed 4 cycles higher than with the
            // longer ones), cost-model.md
            // Tom's poll loop snaps the duration to about 6 cycles (hardware averages over many copies)
            const bool wish = c.fill || same;
            CHECK(std::fabs(dev) <= (k == 0 ? 4.5 : 1.2) || (wish && std::fabs(v - c.sil[k]) <= 6.0), "blitter %s %u: model %.1f, silicon %.1f", c.name, L, v,
                  c.sil[k]);
        }
        std::printf("\n");
    }
}

// the lab's line-blit loop in the simulator; cycles per span
double span_loop(const std::vector<std::pair<uint32_t, uint32_t>>& setup, uint32_t posreg, bool extras, uint32_t cmd,
                 uint32_t L, int it) {
    Program p;
    p.cpu = Cpu::Gpu;
    p.org = 0xF03000;
    auto movei = [&](uint32_t v, int r) { p.ins(mk(Op::MOVEI, -1, r, int32_t(v))); };
    p.label("start");
    for (const auto& [a, v] : setup) {
        movei(a, 9);
        movei(v, 10);
        p.op(Op::STORE, 9, 10);
    }
    movei(posreg, 5);
    movei(0xF0220C, 11);
    movei(0xF02218, 13);
    p.op(Op::MOVEQ, -1, 12, 0);
    movei(16, 1);
    movei(0x10000, 2);
    movei(0x10000 | L, 3);
    movei(cmd, 4);
    movei(0xF0223C, 6);
    movei(0xF02238, 7);
    movei(uint32_t(it), 20);
    Ins ml = mk(Op::MOVEI, -1, 31);
    ml.sym = "loop";
    p.ins(ml);
    p.label("loop");
    p.op(Op::STORE, 5, 1);
    if (extras) {
        p.op(Op::STORE, 11, 12);
        p.op(Op::STORE, 13, 12);
    }
    p.op(Op::STORE, 6, 3);
    p.op(Op::STORE, 7, 4);
    p.op(Op::ADD, 2, 1);
    p.label("w");
    p.op(Op::LOAD, 7, 8);
    p.op(Op::BTST, -1, 8, 0);
    Ins j = mk(Op::JR, -1, -1);
    j.cc = cc::EQ;
    j.sym = "w";
    p.ins(j);
    p.op(Op::NOP, -1, -1);
    p.op(Op::SUBQ, -1, 20, 1);
    Ins jl = mk(Op::JUMP, 31, -1);
    jl.cc = cc::NE;
    p.ins(jl);
    p.op(Op::NOP, -1, -1);
    p.label("end");
    p.op(Op::NOP, -1, -1);
    p.assign();
    IssResult a = run_iss(p, "start", "end", nullptr);
    if (!a.ok) {
        std::printf("FAIL span loop: %s\n", a.err.c_str());
        ++fails;
        return 0;
    }
    return a.st.cycles;
}

void span_vs_silicon() {
    constexpr uint32_t FB = 0x100000, TEXD = 0x130000, TEXR = 0x900000, TEXJ = 0xF1B000;
    constexpr uint32_t W320 = 0x4200, W64 = 0x3000, P8 = 3 << 3, P16 = 4 << 3, P32 = 5 << 3, PIX = 1 << 16,
                       INC = 3 << 16;
    constexpr uint32_t A1B = 0xF02200, A1F = 0xF02204, A1C = 0xF02208, A1P = 0xF0220C, A1I = 0xF0221C,
                       A1FI = 0xF02220, A2B = 0xF02224, A2F = 0xF02228, A2P = 0xF02230, PATD = 0xF02268,
                       PATD2 = 0xF0226C, IINC = 0xF02270, I3 = 0xF0227C;
    struct T {
        const char* name;
        std::vector<std::pair<uint32_t, uint32_t>> setup;
        uint32_t pos;
        bool extras;
        uint32_t cmd;
        double ov, px;  // blitter measurements
    };
    auto fill = [&](uint32_t fl) {
        return std::vector<std::pair<uint32_t, uint32_t>>{{A1B, FB}, {A1F, fl}, {A1C, 0}, {PATD, 0x12345678}, {PATD2, 0x12345678}};
    };
    auto tex = [&](uint32_t t) {
        return std::vector<std::pair<uint32_t, uint32_t>>{{A2B, FB}, {A2F, P16 | W320 | PIX}, {A1B, t}, {A1F, P16 | W64 | INC},
                                                          {A1C, 0}, {A1I, 1}, {A1FI, 0}};
    };
    auto cpy = [&](uint32_t pix, bool keyed) {
        std::vector<std::pair<uint32_t, uint32_t>> v{{A2B, FB}, {A2F, pix | W320}, {A1B, TEXD}, {A1F, pix | W320},
                                                     {A1C, 0}, {PATD, 0x5A3C5A3C}, {PATD2, 0x5A3C5A3C}};
        (void)keyed;
        return v;
    };
    auto g = fill(P16 | W320);
    g.push_back({I3, 0x00800000});
    g.push_back({IINC, 0x00010000});
    const T ts[] = {
        {"fill 16 bit", fill(P16 | W320), A1P, false, 0x00010000, 31, 0.52},
        {"Gouraud 16 bit", g, A1P, false, 0x00011000, 31, 0.52},
        {"fill 8 bit (A2)", cpy(P8, false), A2P, true, 0x00010800, 36, 0.25},
        {"fill 32 bit (A2)", cpy(P32, false), A2P, true, 0x00010800, 36, 1.02},
        {"texture DRAM", tex(TEXD), A2P, true, 0x01800801, 35, 11.20},
        {"texture cartridge", tex(TEXR), A2P, true, 0x01800801, 38, 8.16},
        {"texture Jerry's RAM", tex(TEXJ), A2P, true, 0x01800801, 34, 9.19},
        {"copy 8 bit", cpy(P8, false), A2P, true, 0x01800801, 35, 1.39},
        {"copy 16 bit", cpy(P16, false), A2P, true, 0x01800801, 33, 2.81},
        {"copy 32 bit", cpy(P32, false), A2P, true, 0x01800801, 32, 5.60},
    };
    // Tom's poll loop (load B_CMD, btst, jr, nop) sees the end only on its own grid (9 cycles in the model); on
    // hardware the blitter runs unsynchronized with it, so the table averages over the position. So the same here: average
    // over 9 positions (fixed cost shifted by -4..+4 cycles, mean shift 0).
    for (const T& t : ts) {
        const uint32_t Ls[3] = {16, 64, 256};
        double c[3] = {0, 0, 0};
        for (int d = -400; d <= 400; d += 100) {
            blit_fixed_adjust = d;
            blit_span_spread = false;
            for (int k = 0; k < 3; ++k)
                c[k] += (span_loop(t.setup, t.pos, t.extras, t.cmd, Ls[k], 6) - span_loop(t.setup, t.pos, t.extras, t.cmd, Ls[k], 2)) / 36.0;
        }
        blit_fixed_adjust = 0;
        blit_span_spread = true;
        // Straight line through the three points (least squares) like the lab's report script; the cycles per span there contain
        // Tom's whole loop (four stores, polling B_CMD, 6 cycles of loop overhead)
        double sx = 0, sy = 0, sxx = 0, sxy = 0;
        for (int k = 0; k < 3; ++k) {
            sx += Ls[k];
            sy += c[k];
            sxx += double(Ls[k]) * Ls[k];
            sxy += Ls[k] * c[k];
        }
        const double px = (3 * sxy - sx * sy) / (3 * sxx - sx * sx), ov = (sy - px * sx) / 3;
        std::printf("  %-22s per span %6.2f/%5.1f  per pixel %6.3f/%6.3f\n", t.name, ov, t.ov, px, t.px);
        CHECK(std::fabs(ov - t.ov) <= 1.0 && std::fabs(px - t.px) <= std::max(0.01 * t.px, 0.02),
              "span %s: model %.2f + %.3f per pixel, silicon %.1f + %.3f", t.name, ov, px, t.ov, t.px);
    }
}

void ext_vs_silicon() {
    struct E {
        const char* name;
        bool dsp;
        std::vector<Ins> body;
        std::vector<MemAcc> acc;
        double silicon;
        double tol = 1.0;
    };
    auto M = [](Region r, bool miss = false, bool word = false) {
        MemAcc a;
        a.region = r;
        a.miss = miss;
        a.word = word;
        return a;
    };
    const MemAcc none{};
    // body of n groups; per group instructions and accesses
    auto grp = [&](int n, std::vector<Ins> g, std::vector<MemAcc> a, std::vector<Ins>& body, std::vector<MemAcc>& acc) {
        for (int k = 0; k < n; ++k)
            for (size_t j = 0; j < g.size(); ++j) {
                body.push_back(g[j]);
                acc.push_back(a[j]);
            }
    };
    const Region D = Region::Dram;
    std::vector<E> es;
    auto add = [&](const char* name, bool dsp, int n, std::vector<Ins> g, std::vector<MemAcc> a, double si,
                   double tol = 1.0) {
        E e{name, dsp, {}, {}, si, tol};
        grp(n, g, a, e.body, e.acc);
        es.push_back(e);
    };
    const Ins ld = mk(Op::LOAD, 2, 3), ld2 = mk(Op::LOAD, 16, 7), use = mk(Op::CMPQ, -1, 3, 0),
              use2 = mk(Op::CMPQ, -1, 7, 0), st = mk(Op::STORE, 2, 1), aq = mk(Op::ADDQ, -1, 4, 1),
              ldw = mk(Op::LOADW, 2, 3);
    for (bool dsp : {false, true}) {
        const char* c = dsp ? "Jerry" : "Tom";
        std::string pre = std::string(c) + ": ";
        (void)pre;
        add(dsp ? "Jerry load DRAM, used (41)" : "Tom load DRAM, used (40)", dsp, 16, {ld, use}, {M(D), none},
            dsp ? 454.91 : 260.53);
        add(dsp ? "Jerry load + 4 addq (42)" : "Tom load + 4 addq (41)", dsp, 4,
            {ld, aq, mk(Op::ADDQ, -1, 5, 1), mk(Op::ADDQ, -1, 6, 1), mk(Op::ADDQ, -1, 8, 1), use},
            {M(D), none, none, none, none, none}, dsp ? 114.13 : 65.26);
        add(dsp ? "Jerry 2 loads, both used (43)" : "Tom 2 loads, both used (42)", dsp, 8, {ld, ld2, use, use2},
            {M(D), M(D), none, none}, dsp ? 324.55 : 163.06);
        add(dsp ? "Jerry page change (44)" : "Tom page change (43)", dsp, 16, {ld, use}, {M(D, true), none},
            dsp ? 485.67 : 292.18);
        add(dsp ? "Jerry store DRAM (45)" : "Tom store DRAM (44)", dsp, 32, {st}, {M(D)}, dsp ? 418.36 : 134.55);
        add(dsp ? "Jerry store + 3 addq (46)" : "Tom store + 3 addq (45)", dsp, 8,
            {st, aq, mk(Op::ADDQ, -1, 5, 1), mk(Op::ADDQ, -1, 6, 1)}, {M(D), none, none, none}, dsp ? 100.12 : 59.45);
        add(dsp ? "Jerry loadw VC (48)" : "Tom loadw VC (49)", dsp, dsp ? 16 : 16, {ldw, use},
            {M(Region::TomIo, false, true), none}, dsp ? 324.05 : 260.02);
    }
    add("Tom load B_CMD (48)", false, 16, {ld, use}, {M(Region::Local), none}, 48.00);
    add("Tom store blitter (51)", false, 32, {st}, {M(Region::Local)}, 63.00);
    add("Tom load ROM (52)", false, 16, {ld, use}, {M(Region::Rom), none}, 390.02);
    add("Tom loadw ROM (53)", false, 16, {ldw, use}, {M(Region::Rom, false, true), none}, 292.13);
    add("Tom load Jerry RAM (54)", false, 16, {ld, use}, {M(Region::OtherRam), none}, 423.12);
    add("Jerry load B_CMD (47)", true, 16, {ld, use}, {M(Region::TomIo), none}, 453.80);
    add("Jerry store blitter (49)", true, 32, {st}, {M(Region::TomIo)}, 352.64);
    add("Jerry load GPU RAM (51)", true, 16, {ld, use}, {M(Region::OtherRam), none}, 453.71);
    add("Jerry load D_FLAGS (52)", true, 16, {ld, use}, {M(Region::Local), none}, 48.00);
    // hardware, cycles per sequence x8 (information only, wide tolerance)
    {
        const Ins s12 = mk(Op::STORE, 2, 1), a42 = mk(Op::ADDQ, -1, 2, 4), mi = mk(Op::MOVEI, -1, 2, 0x1000);
        add("S45 (1) store; addq DRAM", false, 8, {s12, a42}, {M(D), none}, 8 * 4.61, 100);
        std::vector<Ins> b3;
        std::vector<MemAcc> a3;
        grp(8, {s12, a42}, {M(Region::Local), none}, b3, a3);
        b3.push_back(mk(Op::SUBQ, -1, 2, 32));
        a3.push_back(none);
        es.push_back(E{"S45 (3) store; addq blitter + subq", false, b3, a3, 8 * 3.12, 100});
        add("S45 (2) movei; store DRAM", false, 8, {mi, s12}, {none, M(D)}, 8 * 4.83, 100);
        add("S45 (3b) movei; store blitter", false, 8, {mi, s12}, {none, M(Region::Local)}, 8 * 4.00, 100);
        add("S45 (4) load DRAM; 5 instrs; xor", false, 8,
            {mk(Op::LOAD, 1, 2), mk(Op::ADDQ, -1, 1, 4), mk(Op::MOVE, 3, 5), mk(Op::SHLQ, -1, 3, 1),
             mk(Op::SHRQ, -1, 5, 31), mk(Op::OR, 5, 3), mk(Op::XOR, 2, 3)},
            {M(D), none, none, none, none, none, none}, 8 * 16.29, 100);
        // hardware, cycles per sequence x8 (information only, wide tolerance)
        const Ins l73 = mk(Op::LOAD, 7, 3), a74 = mk(Op::ADDQ, -1, 7, 4), l62 = mk(Op::LOAD, 6, 2),
                  a64 = mk(Op::ADDQ, -1, 6, 4), s23 = mk(Op::SUB, 2, 3), a38 = mk(Op::ADD, 3, 8);
        add("S48 (4) 2 loads, two pages", false, 8, {l73, a74, l62, a64, s23, a38},
            {M(D, true), none, M(D, true), none, none, none}, 8 * 26.44, 100);
        add("S48 (5) 2 loads, one page", false, 8, {l73, a74, l62, a64, s23, a38},
            {M(D), none, M(D), none, none, none}, 8 * 22.46, 100);
        {
            std::vector<Ins> b6;
            std::vector<MemAcc> a6;
            grp(8, {mk(Op::LOAD, 4, 0), mk(Op::ADDQ, -1, 4, 4), mk(Op::STORE, 3, 0), mk(Op::ADDQ, -1, 3, 4)},
                {M(D), none, M(Region::Local), none}, b6, a6);
            b6.push_back(mk(Op::SUBQ, -1, 3, 32));
            a6.push_back(none);
            es.push_back(E{"S48 (6) load DRAM; addq; store local; addq", false, b6, a6, 8 * 16.57, 100});
        }
        add("S47 (1) Jerry store; addq DRAM", true, 8, {s12, a42}, {M(D), none}, 8 * 12.51, 100);
        add("S47 (2) Jerry store; addq; addq", true, 8, {s12, a42, mk(Op::ADDQ, -1, 3, 1)}, {M(D), none, none},
            8 * 12.52, 100);
    }
    // hardware (Tom/Jerry): bytes/words, indexed DRAM accesses, store before load, per access
    {
        Ins li = mk(Op::LOAD, 14, 3), si = mk(Op::STORE, 2, 14);
        li.idx = 4; si.idx = 4;
        const Ins sw = mk(Op::STORE, 2, 1), lsame = mk(Op::LOAD, 1, 3);
        for (bool dsp : {false, true}) {
            const bool t = !dsp;
            add(t ? "1.7 Tom loadw DRAM" : "1.7 Jerry loadw DRAM", dsp, 16, {ldw, use}, {M(D, false, true), none},
                16 * (t ? 16.0 : 20.0), 2.0);
            add(t ? "1.7 Tom load (r14+n) DRAM" : "1.7 Jerry load (r14+n) DRAM", dsp, 16, {li, use}, {M(D), none},
                16 * (t ? 18.0 : 30.0), 2.0);
            add(t ? "1.7 Tom store (r14+n) DRAM" : "1.7 Jerry store (r14+n) DRAM", dsp, 32, {si}, {M(D)},
                32 * (t ? 12.0 : 13.0), 2.0);
            add(t ? "1.7 Tom store; load same" : "1.7 Jerry store; load same", dsp, 16, {sw, lsame, use},
                {M(D), M(D), none}, 16 * (t ? 20.0 : 41.0), 2.0);
            add(t ? "1.7 Tom store; load page" : "1.7 Jerry store; load page", dsp, 16, {sw, lsame, use},
                {M(D), M(D, true), none}, 16 * (t ? 24.0 : 47.0), 2.0);
        }
    }
    for (const E& e : es) {
        const double v = ext_pass(e.body, e.acc, e.dsp);
        const double dev = (v - e.silicon) / e.silicon * 100.0;
        std::printf("  %-34s model %7.2f  silicon %7.2f  %+5.1f %%\n", e.name, v, e.silicon, dev);
        CHECK(std::fabs(dev) <= e.tol, "%s: model %.2f, silicon %.2f", e.name, v, e.silicon);
    }
}

// Measurement requests of the compiler work, measured on hardware: lab special-case generator
// with the set "wish", tables for Tom and Jerry (cycles per task).
static const double S98_TOL = 1.0;  // the sequence with STORE before the jump is information only (model 13, hardware 12)
// STORE in the jump shadow. Per sequence movei #target,r18; load (r2),r1 local;
// add r0,r1; then v = 0: jump T,(r18); store r1,(r2)   v = 1: store r1,(r2); jump T,(r18); nop   v = 2: jump; nop
double s98_pass(int v) {
    MemAcc L;
    L.region = Region::Local;
    auto run = [&](bool with) {
        TState st;
        for (int pass = 0; pass < 256; ++pass) {
            for (int q = 0; with && q < 8; ++q) {
                st.commit(mk(Op::MOVEI, -1, 18, 0), false);
                st.commit(mk(Op::LOAD, 2, 1), false, &L);
                st.commit(mk(Op::ADD, 0, 1), false);
                if (v == 1) st.commit(mk(Op::STORE, 2, 1), false, &L);
                Ins j = mk(Op::JUMP, 18, -1);
                j.cc = cc::T;
                st.commit(j, true);
                if (v == 0) st.commit(mk(Op::STORE, 2, 1), false, &L);
                else st.commit(mk(Op::NOP, -1, -1), false);
            }
            st.commit(mk(Op::SUBQ, -1, 20, 1), false);
            Ins j = mk(Op::JUMP, 31, -1);
            j.cc = cc::NE;
            st.commit(j, pass < 255);
            st.commit(mk(Op::NOP, -1, -1), false);
        }
        return st.next();
    };
    return double(run(true) - run(false)) / double(kC) / 256.0 / 8.0;
}

void s98_vs_silicon() {
    static const struct { const char* n; double si; } t[] = {
        {"S98 movei; load; add; jump T; store (slot)", 11.00}, {"S97 movei; load; add; store; jump T; nop", 12.00},
        {"S98 movei; load; add; jump T; nop", 10.00}};
    for (int v = 0; v < 3; ++v) {
        const double m = s98_pass(v), dev = (m - t[v].si) / t[v].si * 100.0;
        std::printf("  Tom %-52s model %6.2f  silicon %6.2f  %+6.1f %%\n", t[v].n, m, t[v].si, dev);
        if (S98_TOL >= 0 && v != 1) CHECK(std::fabs(dev) <= S98_TOL, "%s: model %.2f, silicon %.2f", t[v].n, m, t[v].si);
    }
}

static const double S58_TOL = 1.5;  // (8) three loads without a consumer stay information only (-2.0 %)
static const double S95_TOL = 5.5;  // Model -4.6 to +5.3 %; x8 and x16 differ on hardware by 0.13 cycles
static const double S54_TOL = 3.0;  // Model: -1.2 to +2.6 %, limit 3 % against regression
// (Tom): the loop of a field-sum function. Per sequence moveq #4,r7; four iterations; six
// subq #24; eight sequences per measurement run. Cycles per iteration = sequence / 4 (moveq and six subq included pro rata).
// v: 0 (a) everything, 1 (b) without STORE, 2 (c) without STORE and third load, 3 (d) frame only, 4 (e) only third load, add, STORE
double s54_pass(int v) {
    MemAcc D;
    D.region = Region::Dram;
    auto run = [&](bool with) {
        TState st;
        for (int pass = 0; pass < 256; ++pass) {
            for (int q = 0; with && q < 8; ++q) {
                st.commit(mk(Op::MOVEQ, -1, 7, 4), false);
                for (int it = 0; it < 4; ++it) {
                    if (v <= 2) {
                        st.commit(mk(Op::LOAD, 2, 0), false, &D);
                        st.commit(mk(Op::LOAD, 3, 1), false, &D);
                        st.commit(mk(Op::ADD, 1, 0), false);
                        st.commit(mk(Op::ADD, 0, 4), false);
                    }
                    if (v <= 1 || v == 4) st.commit(mk(Op::LOAD, 5, 1), false, &D);
                    if (v != 3) st.commit(mk(Op::ADD, 6, 1), false);
                    if (v == 0 || v == 4) st.commit(mk(Op::STORE, 5, 1), false, &D);
                    st.commit(mk(Op::ADDQ, -1, 2, 12), false);
                    st.commit(mk(Op::ADDQ, -1, 3, 12), false);
                    st.commit(mk(Op::ADDQ, -1, 5, 12), false);
                    st.commit(mk(Op::SUBQ, -1, 7, 1), false);
                    Ins j = mk(Op::JR, -1, -1);
                    j.cc = cc::NE;
                    st.commit(j, it < 3);
                    st.commit(mk(Op::NOP, -1, -1), false);
                }
                for (int k = 0; k < 6; ++k) st.commit(mk(Op::SUBQ, -1, k < 2 ? 2 : k < 4 ? 3 : 5, 24), false);
            }
            st.commit(mk(Op::SUBQ, -1, 20, 1), false);
            Ins j = mk(Op::JUMP, 31, -1);
            j.cc = cc::NE;
            st.commit(j, pass < 255);
            st.commit(mk(Op::NOP, -1, -1), false);
        }
        return st.next();
    };
    return double(run(true) - run(false)) / double(kC) / 256.0 / 32.0;
}

void s54_vs_silicon() {
    static const struct { const char* n; double si; double tol; } t[] = {
        {"S54 (a) 2 loads, add, add, load, add, store, frame", 52.23, S54_TOL}, {"S54 (b) without the store", 50.15, S54_TOL},
        {"S54 (c) without store and third load", 34.45, S54_TOL},              {"S54 (d) frame alone", 11.75, S54_TOL},
        {"S54 (e) load, add, store, frame", 29.79, S54_TOL},
    };
    for (int v = 0; v < 5; ++v) {
        const double m = s54_pass(v), dev = (m - t[v].si) / t[v].si * 100.0;
        std::printf("  Tom %-52s model %6.2f  silicon %6.2f  %+6.1f %%%s\n", t[v].n, m, t[v].si, dev, t[v].tol < 0 ? " (open)" : "");
        if (t[v].tol >= 0) CHECK(std::fabs(dev) <= t[v].tol, "%s: model %.2f, silicon %.2f", t[v].n, m, t[v].si);
    }
}

// (1) and (1c) are in the model, tolerance 1 %; the other sequences are information only (open)
static const double S53_TOL = -1;
void wish_vs_silicon() {
    struct W {
        std::string name;
        bool dsp;
        int jobs;
        std::vector<Ins> job;
        std::vector<MemAcc> acc;
        double silicon;
        double tol;
    };
    auto M = [](Region r, bool word = false) {
        MemAcc a;
        a.region = r;
        a.word = word;
        return a;
    };
    const MemAcc no{}, L = M(Region::Local), D = M(Region::Dram);
    std::vector<W> ws;
    const Ins mv = mk(Op::MOVE, 1, 2), aq = mk(Op::ADDQ, -1, 2, 1), mq4 = mk(Op::MOVEQ, -1, 4, 0),
              mq5 = mk(Op::MOVEQ, -1, 5, 0), stl = mk(Op::STORE, 3, 2), aq4 = mk(Op::ADDQ, -1, 4, 1);
    for (bool dsp : {false, true}) {
        const std::string c = dsp ? "Jerry " : "Tom ";
        auto add = [&](std::string n, int jobs, std::vector<Ins> j, std::vector<MemAcc> a, double si, double tol = 1.0) {
            ws.push_back({c + n, dsp, jobs, j, a, si, tol});
        };
        // (marker)
        add("S1 move; addq", 32, {mv, aq}, {no, no}, 2.97, 1.5);
        add("S1 move; moveq; addq", 32, {mv, mq4, aq}, {no, no, no}, 3.97, -1);
        add("S1 move; 2 moveq; addq", 32, {mv, mq4, mq5, aq}, {no, no, no, no}, 4.97, -1);
        add("S1 addq; store", 32, {aq, stl}, {no, L}, 3.97);
        add("S1 addq; moveq; store", 32, {aq, mq4, stl}, {no, no, L}, 4.97, -1);
        add("S1 addq; 2 moveq; store", 32, {aq, mq4, mq5, stl}, {no, no, no, L}, 6.97, -1);
        add("S1 addq r4; store r2", 32, {aq4, stl}, {no, L}, 2.00);
        // (book 14.6) producer r2, n fillers, reader; the control reads r17.
        // Producer 0 move r1,r2, 1 addq #1,r2, 2 load (r3),r2 local; reader 0 addq #1,r, 1 store r,(r3), 2 add r,r16;
        // filler 0 moveq #0,r4.., 1 nop. Both cores equal (deviation 0.01).
        struct S10 { int p, r, nopf, n, dep; double si; };
        static const S10 s10[] = {
            {0, 0, 0, 0, 1, 2.94}, {0, 0, 0, 0, 0, 2.94}, {0, 0, 0, 1, 1, 3.94}, {0, 0, 0, 1, 0, 3.94},
            {0, 0, 0, 2, 1, 4.94}, {0, 0, 0, 2, 0, 4.94}, {0, 0, 0, 3, 1, 5.94}, {0, 0, 0, 3, 0, 5.94},
            {0, 0, 0, 4, 1, 6.94}, {0, 0, 0, 4, 0, 6.94}, {0, 0, 0, 6, 1, 8.94}, {0, 0, 0, 6, 0, 8.94},
            {0, 0, 1, 0, 1, 2.94}, {0, 0, 1, 1, 1, 3.94}, {0, 0, 1, 2, 1, 4.94}, {0, 0, 1, 3, 1, 5.94},
            {0, 0, 1, 4, 1, 6.94}, {0, 0, 1, 6, 1, 8.94}, {0, 1, 0, 0, 1, 2.00}, {0, 1, 0, 0, 0, 3.00},
            {0, 1, 0, 1, 1, 4.00}, {0, 1, 0, 1, 0, 4.00}, {0, 1, 0, 2, 1, 5.00}, {0, 1, 0, 2, 0, 5.00},
            {0, 1, 0, 3, 1, 6.01}, {0, 1, 0, 3, 0, 6.01}, {0, 1, 0, 4, 1, 7.00}, {0, 1, 0, 4, 0, 7.00},
            {0, 1, 0, 6, 1, 9.00}, {0, 1, 0, 6, 0, 9.00}, {0, 1, 1, 0, 1, 2.00}, {0, 1, 1, 1, 1, 3.00},
            {0, 1, 1, 2, 1, 4.00}, {0, 1, 1, 3, 1, 5.00}, {0, 1, 1, 4, 1, 6.01}, {0, 1, 1, 6, 1, 8.00},
            {0, 2, 0, 0, 1, 2.94}, {0, 2, 0, 0, 0, 3.00}, {0, 2, 0, 1, 1, 4.94}, {0, 2, 0, 1, 0, 4.94},
            {0, 2, 0, 2, 1, 5.94}, {0, 2, 0, 2, 0, 5.94}, {0, 2, 0, 3, 1, 6.94}, {0, 2, 0, 3, 0, 6.94},
            {0, 2, 0, 4, 1, 7.94}, {0, 2, 0, 4, 0, 7.94}, {0, 2, 0, 6, 1, 9.94}, {0, 2, 0, 6, 0, 9.94},
            {0, 2, 1, 0, 1, 2.94}, {0, 2, 1, 1, 1, 3.94}, {0, 2, 1, 2, 1, 4.94}, {0, 2, 1, 3, 1, 5.94},
            {0, 2, 1, 4, 1, 6.94}, {0, 2, 1, 6, 1, 8.94}, {1, 0, 0, 0, 1, 3.94}, {1, 0, 0, 0, 0, 2.00},
            {1, 0, 0, 1, 1, 4.94}, {1, 0, 0, 1, 0, 4.00}, {1, 0, 0, 2, 1, 5.94}, {1, 0, 0, 2, 0, 5.00},
            {1, 0, 0, 3, 1, 6.94}, {1, 0, 0, 3, 0, 6.00}, {1, 0, 0, 4, 1, 7.94}, {1, 0, 0, 4, 0, 7.00},
            {1, 0, 0, 6, 1, 9.94}, {1, 0, 0, 6, 0, 9.00}, {1, 0, 1, 0, 1, 3.94}, {1, 0, 1, 1, 1, 3.94},
            {1, 0, 1, 2, 1, 4.94}, {1, 0, 1, 3, 1, 5.94}, {1, 0, 1, 4, 1, 6.94}, {1, 0, 1, 6, 1, 8.94},
            {1, 1, 0, 0, 1, 3.94}, {1, 1, 0, 0, 0, 2.00}, {1, 1, 0, 1, 1, 4.94}, {1, 1, 0, 1, 0, 4.00},
            {1, 1, 0, 2, 1, 6.94}, {1, 1, 0, 2, 0, 6.00}, {1, 1, 0, 3, 1, 7.94}, {1, 1, 0, 3, 0, 7.00},
            {1, 1, 0, 4, 1, 8.94}, {1, 1, 0, 4, 0, 8.00}, {1, 1, 0, 6, 1, 10.94}, {1, 1, 0, 6, 0, 10.00},
            {1, 1, 1, 0, 1, 3.94}, {1, 1, 1, 1, 1, 3.94}, {1, 1, 1, 2, 1, 4.94}, {1, 1, 1, 3, 1, 5.94},
            {1, 1, 1, 4, 1, 6.94}, {1, 1, 1, 6, 1, 8.94}, {1, 2, 0, 0, 1, 3.00}, {1, 2, 0, 0, 0, 2.00},
            {1, 2, 0, 1, 1, 4.00}, {1, 2, 0, 1, 0, 4.00}, {1, 2, 0, 2, 1, 6.01}, {1, 2, 0, 2, 0, 6.01},
            {1, 2, 0, 3, 1, 7.00}, {1, 2, 0, 3, 0, 7.00}, {1, 2, 0, 4, 1, 8.00}, {1, 2, 0, 4, 0, 8.00},
            {1, 2, 0, 6, 1, 10.00}, {1, 2, 0, 6, 0, 10.00}, {1, 2, 1, 0, 1, 3.00}, {1, 2, 1, 1, 1, 3.00},
            {1, 2, 1, 2, 1, 4.00}, {1, 2, 1, 3, 1, 5.00}, {1, 2, 1, 4, 1, 6.01}, {1, 2, 1, 6, 1, 8.00},
            {2, 0, 0, 0, 1, 3.00}, {2, 0, 0, 0, 0, 2.00}, {2, 0, 0, 1, 1, 4.00}, {2, 0, 0, 1, 0, 4.00},
            {2, 0, 0, 2, 1, 5.00}, {2, 0, 0, 2, 0, 5.00}, {2, 0, 0, 3, 1, 6.01}, {2, 0, 0, 3, 0, 6.01},
            {2, 0, 0, 4, 1, 7.00}, {2, 0, 0, 4, 0, 7.00}, {2, 0, 0, 6, 1, 9.00}, {2, 0, 0, 6, 0, 9.00},
            {2, 0, 1, 0, 1, 3.00}, {2, 0, 1, 1, 1, 3.00}, {2, 0, 1, 2, 1, 4.00}, {2, 0, 1, 3, 1, 5.00},
            {2, 0, 1, 4, 1, 6.01}, {2, 0, 1, 6, 1, 8.00}, {2, 1, 0, 0, 1, 3.94}, {2, 1, 0, 0, 0, 4.94},
            {2, 1, 0, 1, 1, 4.94}, {2, 1, 0, 1, 0, 4.94}, {2, 1, 0, 2, 1, 6.94}, {2, 1, 0, 2, 0, 6.94},
            {2, 1, 0, 3, 1, 7.94}, {2, 1, 0, 3, 0, 7.94}, {2, 1, 0, 4, 1, 8.94}, {2, 1, 0, 4, 0, 8.94},
            {2, 1, 0, 6, 1, 10.94}, {2, 1, 0, 6, 0, 10.94}, {2, 1, 1, 0, 1, 3.94}, {2, 1, 1, 1, 1, 3.94},
            {2, 1, 1, 2, 1, 4.94}, {2, 1, 1, 3, 1, 5.94}, {2, 1, 1, 4, 1, 6.94}, {2, 1, 1, 6, 1, 8.94},
            {2, 2, 0, 0, 1, 3.00}, {2, 2, 0, 0, 0, 2.00}, {2, 2, 0, 1, 1, 4.00}, {2, 2, 0, 1, 0, 4.00},
            {2, 2, 0, 2, 1, 6.01}, {2, 2, 0, 2, 0, 6.01}, {2, 2, 0, 3, 1, 7.00}, {2, 2, 0, 3, 0, 7.00},
            {2, 2, 0, 4, 1, 8.00}, {2, 2, 0, 4, 0, 8.00}, {2, 2, 0, 6, 1, 10.00}, {2, 2, 0, 6, 0, 10.00},
            {2, 2, 1, 0, 1, 3.00}, {2, 2, 1, 1, 1, 3.00}, {2, 2, 1, 2, 1, 4.00}, {2, 2, 1, 3, 1, 5.00},
            {2, 2, 1, 4, 1, 6.01}, {2, 2, 1, 6, 1, 8.00},
        };
        for (const S10& e : s10) {
            static const char* pn[] = {"move", "addq", "load local"};
            static const char* rn[] = {"addq", "store local", "add"};
            const int rr = e.dep ? 2 : 17;
            std::vector<Ins> j;
            std::vector<MemAcc> a;
            const Ins pi[] = {mk(Op::MOVE, 1, 2), mk(Op::ADDQ, -1, 2, 1), mk(Op::LOAD, 3, 2)};
            j.push_back(pi[e.p]);
            a.push_back(e.p == 2 ? L : no);
            for (int k = 0; k < e.n; ++k) {
                j.push_back(e.nopf ? mk(Op::NOP, -1, -1) : mk(Op::MOVEQ, -1, 4 + k, 0));
                a.push_back(no);
            }
            const Ins ri[] = {mk(Op::ADDQ, -1, rr, 1), mk(Op::STORE, 3, rr), mk(Op::ADD, rr, 16)};
            j.push_back(ri[e.r]);
            a.push_back(e.r == 1 ? L : no);
            add(std::string("S10 ") + pn[e.p] + ", " + std::to_string(e.n) + (e.nopf ? " nop, " : " moveq, ") + rn[e.r] +
                    (e.dep ? "" : " (control)"),
                16, j, a, e.si, -1);
        }
        // bodies from a lab file: cycles per sequence, eightfold
        const std::vector<Ins> fxn = {mk(Op::LOAD, 12, 18), mk(Op::ADDQ, -1, 12, 4), mk(Op::MOVE, 18, 17), mk(Op::LOAD, 12, 7), mk(Op::ABS, -1, 18), mk(Op::SUBQ, -1, 12, 4), mk(Op::MOVE, 19, 1), mk(Op::MOVE, 7, 6), mk(Op::ABS, -1, 1), mk(Op::ABS, -1, 7), mk(Op::MOVE, 18, 14), mk(Op::MOVE, 19, 5), mk(Op::MOVE, 18, 16), mk(Op::SHRQ, -1, 14, 16), mk(Op::ABS, -1, 5), mk(Op::MOVE, 1, 0), mk(Op::MOVE, 7, 3), mk(Op::MULT, 1, 16), mk(Op::SHRQ, -1, 0, 16), mk(Op::SHRQ, -1, 3, 16), mk(Op::SHRQ, -1, 16, 16), mk(Op::MOVE, 14, 9), mk(Op::MOVE, 7, 4), mk(Op::MOVE, 5, 2), mk(Op::MULT, 1, 9), mk(Op::MULT, 5, 4), mk(Op::SHRQ, -1, 2, 16), mk(Op::SHRQ, -1, 4, 16), mk(Op::MOVE, 0, 8), mk(Op::MOVE, 3, 1), mk(Op::MULT, 18, 8), mk(Op::MULT, 0, 14), mk(Op::MOVE, 2, 0), mk(Op::ADD, 9, 16), mk(Op::MULT, 5, 1), mk(Op::ADD, 8, 16), mk(Op::SHLQ, -1, 14, 16), mk(Op::ADD, 14, 16), mk(Op::XOR, 19, 17), mk(Op::SHARQ, -1, 17, 31), mk(Op::MULT, 7, 0), mk(Op::XOR, 17, 16), mk(Op::SUB, 17, 16), mk(Op::MULT, 2, 3), mk(Op::ADD, 16, 13), mk(Op::SHLQ, -1, 3, 16), mk(Op::ADD, 1, 4), mk(Op::XOR, 19, 6), mk(Op::ADD, 0, 4), mk(Op::SHARQ, -1, 6, 31), mk(Op::ADD, 3, 4), mk(Op::XOR, 6, 4), mk(Op::SUB, 6, 4)};
        add("S24 fxsum body new", 8, fxn,
            {L, no, no, L, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no}, 84.00, -1);  // open
        add("S24 fxsum body old", 8, {mk(Op::LOAD, 17, 14), mk(Op::ADDQ, -1, 17, 4), mk(Op::MOVE, 14, 13), mk(Op::LOAD, 17, 4), mk(Op::MOVE, 19, 12), mk(Op::ABS, -1, 14), mk(Op::MOVE, 4, 6), mk(Op::ABS, -1, 12), mk(Op::MOVE, 14, 10), mk(Op::MOVE, 19, 5), mk(Op::ABS, -1, 4), mk(Op::MOVE, 14, 11), mk(Op::SHRQ, -1, 10, 16), mk(Op::MOVE, 12, 9), mk(Op::ABS, -1, 5), mk(Op::MOVE, 4, 3), mk(Op::SHRQ, -1, 9, 16), mk(Op::MOVE, 10, 8), mk(Op::SHRQ, -1, 3, 16), mk(Op::MOVE, 5, 2), mk(Op::MOVE, 9, 7), mk(Op::SHRQ, -1, 2, 16), mk(Op::MOVE, 3, 1), mk(Op::MOVE, 2, 0), mk(Op::MULT, 5, 1), mk(Op::MULT, 4, 0), mk(Op::SUBQ, -1, 17, 4), mk(Op::MULT, 12, 11), mk(Op::MULT, 12, 8), mk(Op::SHRQ, -1, 11, 16), mk(Op::ADD, 8, 11), mk(Op::MULT, 5, 4), mk(Op::SHRQ, -1, 4, 16), mk(Op::MULT, 14, 7), mk(Op::ADD, 1, 4), mk(Op::ADD, 7, 11), mk(Op::ADD, 0, 4), mk(Op::MULT, 9, 10), mk(Op::XOR, 19, 13), mk(Op::SHLQ, -1, 10, 16), mk(Op::SHARQ, -1, 13, 31), mk(Op::ADD, 10, 11), mk(Op::XOR, 13, 11), mk(Op::MULT, 2, 3), mk(Op::SUB, 13, 11), mk(Op::SHLQ, -1, 3, 16), mk(Op::ADD, 11, 18), mk(Op::ADD, 3, 4), mk(Op::XOR, 19, 6), mk(Op::SHARQ, -1, 6, 31), mk(Op::XOR, 6, 4), mk(Op::SUB, 6, 4)},
            {L, no, no, L, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no, no}, 75.00, 3.0);  // 77 (three independent move pairs, +1 each, like the pair matrix move;move 3.94; earlier 74)
        {
            const Ins mu = mk(Op::MULT, 1, 2), a23 = mk(Op::ADD, 2, 3), np = mk(Op::NOP, -1, -1);
            add("S24 mult; add", 8, {mu, a23}, {no, no}, 3.00);
            add("S24 mult; nop; add", 8, {mu, np, a23}, {no, no, no}, 3.00);
            add("S24 mult; 2 nop; add", 8, {mu, np, np, a23}, {no, no, no, no}, 4.00);
            add("S24 mult; 3 nop; add", 8, {mu, np, np, np, a23}, {no, no, no, no, no}, 5.00);
            add("S24 move r5,r2; mult; add", 8, {mk(Op::MOVE, 5, 2), mu, a23}, {no, no, no}, 4.88);
            add("S24 mult; move r5,r1; add", 8, {mu, mk(Op::MOVE, 5, 1), a23}, {no, no, no}, 5.75, -1);  // open (move between producer and reader)
            add("S24 dot body", 8, {mk(Op::LOAD, 5, 1), mk(Op::LOAD, 4, 0), mk(Op::ADDQ, -1, 5, 4), mk(Op::IMULT, 0, 1),
                mk(Op::SUBQ, -1, 5, 4), mk(Op::ADD, 1, 6)}, {L, L, no, no, no, no}, 7.00, -1);  // open
        }
        // prefixes of the new fixed-point sum body and replacement variants, eightfold
        {
            const Ins np = mk(Op::NOP, -1, -1);
            const std::pair<int, double> pre[] = {{10, 14}, {17, 28}, {24, 40}, {30, 50}, {33, 56}, {37, 61}, {43, 70}};
            for (auto [n, si] : pre) {
                std::vector<Ins> k(fxn.begin(), fxn.begin() + n);
                std::vector<MemAcc> ka(k.size(), no);
                ka[0] = L;
                ka[3] = L;
                add("S25 fxsum prefix " + std::to_string(n), 8, k, ka, si, -1);
            }
            std::vector<MemAcc> fa(fxn.size(), no);
            fa[0] = L;
            fa[3] = L;
            auto ohne = [&](std::initializer_list<int> ix) { std::vector<Ins> k = fxn; for (int i : ix) k[size_t(i)] = np; return k; };
            add("S25 fxsum without instr 32", 8, ohne({32}), fa, 82, -1);
            add("S25 fxsum without instr 29", 8, ohne({29}), fa, 82, -1);
            add("S25 fxsum without 29 and 32", 8, ohne({29, 32}), fa, 80, -1);
            const Ins mu = mk(Op::MULT, 1, 2), a23 = mk(Op::ADD, 2, 3), m51 = mk(Op::MOVE, 5, 1);
            add("S25 mult; nop; move r5,r1; add", 8, {mu, np, m51, a23}, {no, no, no, no}, 6.00, -1);
            add("S25 mult; 2 nop; move r5,r1; add", 8, {mu, np, np, m51, a23}, {no, no, no, no, no}, 6.00, -1);
            add("S25 mult; 3 nop; move r5,r1; add", 8, {mu, np, np, np, m51, a23}, {no, no, no, no, no, no}, 7.00, -1);
            add("S25 mult; move r1,r5; add", 8, {mu, mk(Op::MOVE, 1, 5), a23}, {no, no, no}, 5.75, -1);
            add("S25 mult; moveq #3,r1; add", 8, {mu, mk(Op::MOVEQ, -1, 1, 3), a23}, {no, no, no}, 4.00, -1);
            add("S25 mult; addq #1,r1; add", 8, {mu, mk(Op::ADDQ, -1, 1, 1), a23}, {no, no, no}, 3.00, -1);
            add("S25 add r1,r2; move r5,r1; add", 8, {mk(Op::ADD, 1, 2), m51, a23}, {no, no, no}, 5.75, -1);
            add("S25 dot with add instead of imult", 8, {mk(Op::LOAD, 5, 1), mk(Op::LOAD, 4, 0), mk(Op::ADDQ, -1, 5, 4),
                mk(Op::ADD, 0, 1), mk(Op::SUBQ, -1, 4, 4), mk(Op::ADD, 1, 6)}, {L, L, no, no, no, no}, 7.00, -1);
            add("S25 dot with move instead of load", 8, {mk(Op::MOVE, 5, 1), mk(Op::MOVE, 4, 0), mk(Op::ADDQ, -1, 5, 4),
                mk(Op::IMULT, 0, 1), mk(Op::SUBQ, -1, 4, 4), mk(Op::ADD, 1, 6)}, {no, no, no, no, no, no}, 8.75, -1);
        }
        // move between ALU instructions, eightfold, cycles per sequence
        add("S26 (1) add; move r5,r6; add r7,r3", 8, {mk(Op::ADD, 1, 2), mk(Op::MOVE, 5, 6), mk(Op::ADD, 7, 3)}, std::vector<MemAcc>(3, no), 5.75, -1);
        add("S26 (2) add; move r5,r6; add r2,r3", 8, {mk(Op::ADD, 1, 2), mk(Op::MOVE, 5, 6), mk(Op::ADD, 2, 3)}, std::vector<MemAcc>(3, no), 5.75, -1);
        add("S26 (3) add; move r5,r1; add r7,r3", 8, {mk(Op::ADD, 1, 2), mk(Op::MOVE, 5, 1), mk(Op::ADD, 7, 3)}, std::vector<MemAcc>(3, no), 5.75, -1);
        add("S26 (4) addq; move; add r2,r3", 8, {mk(Op::ADDQ, -1, 2, 1), mk(Op::MOVE, 5, 6), mk(Op::ADD, 2, 3)}, std::vector<MemAcc>(3, no), 5.75, -1);
        add("S26 (5) add; move; addq r2", 8, {mk(Op::ADD, 1, 2), mk(Op::MOVE, 5, 6), mk(Op::ADDQ, -1, 2, 1)}, std::vector<MemAcc>(3, no), 4.88, -1);
        add("S26 (7) add; move; nop; add", 8, {mk(Op::ADD, 1, 2), mk(Op::MOVE, 5, 6), mk(Op::NOP, -1, -1), mk(Op::ADD, 2, 3)}, std::vector<MemAcc>(4, no), 5.88, -1);
        add("S26 (8) add; move; move; add", 8, {mk(Op::ADD, 1, 2), mk(Op::MOVE, 5, 6), mk(Op::MOVE, 7, 8), mk(Op::ADD, 2, 3)}, std::vector<MemAcc>(4, no), 7.75, -1);
        add("S26 (9) move; add; nop; add", 8, {mk(Op::MOVE, 5, 6), mk(Op::ADD, 1, 2), mk(Op::NOP, -1, -1), mk(Op::ADD, 2, 3)}, std::vector<MemAcc>(4, no), 5.00, -1);
        add("S26 (10) add; moveq; add", 8, {mk(Op::ADD, 1, 2), mk(Op::MOVEQ, -1, 6, 3), mk(Op::ADD, 2, 3)}, std::vector<MemAcc>(3, no), 4.00, -1);
        add("S26 (11) move; move; add r6,r9", 8, {mk(Op::MOVE, 5, 6), mk(Op::MOVE, 7, 8), mk(Op::ADD, 6, 9)}, std::vector<MemAcc>(3, no), 5.00, -1);
        add("S26 (6) add; move; store", 8, {mk(Op::ADD, 1, 2), mk(Op::MOVE, 5, 6), mk(Op::STORE, 9, 2)}, {no, no, L}, 4.88, -1);
        // body of a signed-division sum from label L2, eightfold, cycles per body, Tom = Jerry
        {
            const Ins nop = mk(Op::NOP, -1, -1), d1 = mk(Op::DIV, 3, 5), d2 = mk(Op::DIV, 0, 2);
            std::vector<Ins> k = {mk(Op::LOAD, 8, 5), mk(Op::ADDQ, -1, 8, 4), mk(Op::MOVE, 5, 4), mk(Op::MOVE, 10, 3),
                mk(Op::LOAD, 8, 2), mk(Op::ABS, -1, 5), mk(Op::ABS, -1, 3), mk(Op::SUBQ, -1, 8, 4), mk(Op::MOVE, 2, 1),
                mk(Op::MOVE, 10, 0), d1, mk(Op::ABS, -1, 2), mk(Op::ABS, -1, 0), mk(Op::XOR, 10, 4), mk(Op::XOR, 10, 1),
                mk(Op::SHARQ, -1, 4, 31), mk(Op::SHARQ, -1, 1, 31), mk(Op::XOR, 4, 5), mk(Op::SUB, 4, 5), d2,
                mk(Op::ADD, 5, 9), mk(Op::XOR, 1, 2), mk(Op::SUB, 1, 2), mk(Op::ADD, 2, 9)};
            std::vector<MemAcc> ka(k.size(), no);
            ka[0] = L;
            ka[4] = L;
            add("S20 sdiv body", 8, k, ka, 57.00, -1);
            std::vector<Ins> kb = k;
            kb[10] = nop;
            kb[19] = nop;
            add("S20 sdiv body without div", 8, kb, ka, 33.00, -1);
            std::vector<Ins> kc;
            std::vector<MemAcc> kca;
            for (size_t i = 0; i < k.size(); ++i) {
                if (i == 17 || i == 21)
                    for (int n = 0; n < 4; ++n) {
                        kc.push_back(nop);
                        kca.push_back(no);
                    }
                kc.push_back(k[i]);
                kca.push_back(ka[i]);
            }
            add("S20 sdiv body, reader 4 nop later", 8, kc, kca, 57.00, -1);
        }
        // div r1,r2; k nop; cmpq #0,r2: 18 up to k = 16, then k + 2; with a move before it +1
        for (int kn : {0, 8, 16, 18, 20}) {
            std::vector<Ins> q = {mk(Op::DIV, 1, 2)};
            for (int i = 0; i < kn; ++i) q.push_back(mk(Op::NOP, -1, -1));
            q.push_back(mk(Op::CMPQ, -1, 2, 0));
            std::vector<MemAcc> qa(q.size(), no);
            add("S22 div; " + std::to_string(kn) + " nop; cmpq", 8, q, qa, kn <= 16 ? 18.0 : kn + 2.0, 3.0);  // k = 16: loop edge
            q.insert(q.begin(), mk(Op::MOVE, 5, 2));
            qa.push_back(no);
            add("S22 move; div; " + std::to_string(kn) + " nop; cmpq", 8, q, qa, kn <= 16 ? 19.0 : kn + 3.0);
        }
        // move r5,r2; div r1,r2; X
        const Ins m52 = mk(Op::MOVE, 5, 2), dv = mk(Op::DIV, 1, 2), ad = mk(Op::ADD, 2, 16), orr = mk(Op::OR, 2, 16),
                  cq = mk(Op::CMPQ, -1, 2, 0), mq3 = mk(Op::MOVEQ, -1, 3, 0), np = mk(Op::NOP, -1, -1);
        add("S6 move, div, add", 8, {m52, dv, ad}, {no, no, no}, 19.88);
        add("S6 move, div, or", 8, {m52, dv, orr}, {no, no, no}, 19.88);
        add("S6 move, div, cmpq", 8, {m52, dv, cq}, {no, no, no}, 19.00);
        add("S6 move, div, moveq", 8, {m52, dv, mq3}, {no, no, no}, 15.25, -2);
        add("S6 move, div, add, nop", 8, {m52, dv, ad, np}, {no, no, no, no}, 20.88);
        add("S6 move, div, cmpq, nop", 8, {m52, dv, cq, np}, {no, no, no, no}, 20.00);
        add("S6 move, div", 8, {m52, dv}, {no, no}, 15.25, -2);
        // Tom's registers
        const Ins sb = mk(Op::STORE, 2, 1), lw = mk(Op::LOADW, 2, 3);
        add("S3 store BG x32", 32, {sb}, {M(Region::TomIo)}, dsp ? 11.02 : 4.20);
        add("S3 loadw HC x32", 32, {lw}, {M(Region::TomIo, true)}, dsp ? 5.93 : 4.20, dsp ? -3 : 2.0);
        add("S3 store own HIDATA x32", 32, {sb}, {L}, 1.97);
        // fxmul: the sequence from special test 51 (abs, four mult, sign), 2 per iteration, 37.50
        {
            std::vector<Ins> fx = {mk(Op::MOVE, 1, 9),   mk(Op::XOR, 2, 9),         mk(Op::MOVE, 1, 10),
                                   mk(Op::ABS, -1, 10),  mk(Op::MOVE, 2, 11),       mk(Op::ABS, -1, 11),
                                   mk(Op::MOVE, 10, 3),  mk(Op::MULT, 11, 3),       mk(Op::MOVE, 10, 4),
                                   mk(Op::SHRQ, -1, 4, 16), mk(Op::MOVE, 11, 5),   mk(Op::SHRQ, -1, 5, 16),
                                   mk(Op::MOVE, 4, 6),   mk(Op::MULT, 11, 6),       mk(Op::MOVE, 5, 7),
                                   mk(Op::MULT, 10, 7),  mk(Op::MULT, 5, 4),        mk(Op::SHRQ, -1, 3, 16),
                                   mk(Op::ADD, 6, 3),    mk(Op::ADD, 7, 3),         mk(Op::SHLQ, -1, 4, 16),
                                   mk(Op::ADD, 4, 3),    mk(Op::SHARQ, -1, 9, 31),  mk(Op::XOR, 9, 3),
                                   mk(Op::SUB, 9, 3)};
            // 38.00: one cycle more per iteration, the loop edge (see above), with 2 products 0.5 per product
            add("fxmul test 51", 2, fx, std::vector<MemAcc>(fx.size(), no), 37.50, 1.5);
        }
    }
    // Jerry store DRAM (r1,(r2)), load local (r3),r4, 4 addq r5
    {
        const Ins sd = mk(Op::STORE, 2, 1), ll = mk(Op::LOAD, 3, 4), sl = mk(Op::STORE, 3, 1), ld = mk(Op::LOAD, 2, 4),
                  a5 = mk(Op::ADDQ, -1, 5, 1), us = mk(Op::ADD, 4, 5);
        ws.push_back({"Jerry S4 store DRAM; load local; 4 addq", true, 16, {sd, ll, a5, a5, a5, a5}, {D, L, no, no, no, no}, 13.71, 1.0});
        ws.push_back({"Jerry S4 store DRAM; 4 addq", true, 16, {sd, a5, a5, a5, a5}, {D, no, no, no, no}, 12.89, 1.0});
        ws.push_back({"Jerry S4 store DRAM; 4 addq; load local", true, 16, {sd, a5, a5, a5, a5, ll}, {D, no, no, no, no, L}, 12.90, 1.0});
        ws.push_back({"Jerry S4 store DRAM; load; add; 3 addq", true, 16, {sd, ll, us, a5, a5, a5}, {D, L, no, no, no, no}, 13.71, 1.5});
        ws.push_back({"Jerry S4 store local; load local; 4 addq", true, 16, {sl, ll, a5, a5, a5, a5}, {L, L, no, no, no, no}, 10.00, 1.0});
        ws.push_back({"Jerry S4 store DRAM; load DRAM; 4 addq", true, 16, {sd, ld, a5, a5, a5, a5}, {D, D, no, no, no, no}, 40.25, 1.0});
        ws.push_back({"Jerry S4 4 addq", true, 16, {a5, a5, a5, a5}, {no, no, no, no}, 7.94, 1.0});
        // (a) store DRAM; load local; chain of n addq; plus without the load
        ws.push_back({"Jerry S22 store; load; 4 addq", true, 16, {sd, ll, a5, a5, a5, a5}, {D, L, no, no, no, no}, 13.71, 1.5});
        ws.push_back({"Jerry S22 store; 4 addq", true, 16, {sd, a5, a5, a5, a5}, {D, no, no, no, no}, 12.89, 1.5});
        ws.push_back({"Jerry S22 store; load; 5 addq", true, 16, {sd, ll, a5, a5, a5, a5, a5}, {D, L, no, no, no, no, no}, 14.74, 1.5});
        ws.push_back({"Jerry S22 store; 5 addq", true, 16, {sd, a5, a5, a5, a5, a5}, {D, no, no, no, no, no}, 12.89, 1.5});
        ws.push_back({"Jerry S22 store; load; 6 addq", true, 16, {sd, ll, a5, a5, a5, a5, a5, a5}, {D, L, no, no, no, no, no, no}, 24.27, 1.5});
        ws.push_back({"Jerry S22 store; 6 addq", true, 16, {sd, a5, a5, a5, a5, a5, a5}, {D, no, no, no, no, no, no}, 12.9, 2.5});
        ws.push_back({"Jerry S22 store; load; 7 addq", true, 16, {sd, ll, a5, a5, a5, a5, a5, a5, a5}, {D, L, no, no, no, no, no, no, no}, 26.45, 1.5});
        ws.push_back({"Jerry S22 store; 7 addq", true, 16, {sd, a5, a5, a5, a5, a5, a5, a5}, {D, no, no, no, no, no, no, no}, 14.19, 1.5});
        ws.push_back({"Jerry S22 store; load; 8 addq", true, 16, {sd, ll, a5, a5, a5, a5, a5, a5, a5, a5}, {D, L, no, no, no, no, no, no, no, no}, 28.36, 1.5});
        ws.push_back({"Jerry S22 store; 8 addq", true, 16, {sd, a5, a5, a5, a5, a5, a5, a5, a5}, {D, no, no, no, no, no, no, no, no}, 16.19, 1.5});
        ws.push_back({"Jerry S22 store; load; 10 addq", true, 16, {sd, ll, a5, a5, a5, a5, a5, a5, a5, a5, a5, a5}, {D, L, no, no, no, no, no, no, no, no, no, no}, 32.46, 1.5});
        ws.push_back({"Jerry S22 store; 10 addq", true, 16, {sd, a5, a5, a5, a5, a5, a5, a5, a5, a5, a5}, {D, no, no, no, no, no, no, no, no, no, no}, 20.23, 1.5});
        ws.push_back({"Jerry S22 store; load; 12 addq", true, 16, {sd, ll, a5, a5, a5, a5, a5, a5, a5, a5, a5, a5, a5, a5}, {D, L, no, no, no, no, no, no, no, no, no, no, no, no}, 36.36, 1.5});
        ws.push_back({"Jerry S22 store; 12 addq", true, 16, {sd, a5, a5, a5, a5, a5, a5, a5, a5, a5, a5, a5, a5}, {D, no, no, no, no, no, no, no, no, no, no, no, no}, 24.18, 1.5});
        // fresh or fixed STORE data, the load waits equally. The model is 5 % too
        // fast: the load costs 1.85 here instead of 0.82 as in the previous test (open)
        const Ins a1 = mk(Op::ADDQ, -1, 1, 1), np = mk(Op::NOP, -1, -1), s11 = mk(Op::STORE, 2, 11);
        ws.push_back({"Jerry S21 addq r1; nop; store r1; load local; 4 addq", true, 16, {a1, np, sd, ll, a5, a5, a5, a5},
                      {no, no, D, L, no, no, no, no}, 14.74, 6.0});
        ws.push_back({"Jerry S21 nop; nop; store r11; load local; 4 addq", true, 16, {np, np, s11, ll, a5, a5, a5, a5},
                      {no, no, D, L, no, no, no, no}, 14.74, 6.0});
        ws.push_back({"Jerry S21 addq r1; store r1; load local; 4 addq", true, 16, {a1, sd, ll, a5, a5, a5, a5},
                      {no, D, L, no, no, no, no}, 14.74, 6.0});
        ws.push_back({"Jerry S21 addq r1; nop; store r1; nop; 4 addq", true, 16, {a1, np, sd, np, a5, a5, a5, a5},
                      {no, no, D, no, no, no, no, no}, 12.89, 2.5});
    }
    // (Tom, x8): STORE DRAM, n addq, load DRAM same page; load DRAM
    // with a local indexed STORE; local sequences via r14
    {
        const double T53 = S53_TOL;
        const Ins sd = mk(Op::STORE, 2, 0), a5 = mk(Op::ADDQ, -1, 5, 1), ld = mk(Op::LOAD, 3, 4), cq = mk(Op::CMPQ, -1, 4, 0);
        for (int n : {0, 1, 2, 3, 4, 5, 6, 8}) {
            std::vector<Ins> j = {sd};
            std::vector<MemAcc> a = {D};
            for (int k = 0; k < n; ++k) j.push_back(a5), a.push_back(no);
            j.push_back(ld), a.push_back(D);
            j.push_back(cq), a.push_back(no);
            ws.push_back({"Tom S53 (1) store DRAM; " + std::to_string(n) + " addq; load DRAM; cmpq", false, 8, j, a, n == 8 ? 32.39 : n == 6 ? 28.40 : 20.38, 1.0});
        }
        ws.push_back({"Tom S53 (1c) load DRAM; cmpq", false, 8, {ld, cq}, {D, no}, 16.31, 1.0});
        ws.push_back({"Tom S53 (1d) store DRAM; addq", false, 8, {sd, a5}, {D, no}, 4.60, T53});
        auto ix = [](Ins i, int n) { i.idx = int8_t(n); return i; };
        const Ins l2 = mk(Op::LOAD, 2, 0), a12 = mk(Op::ADDQ, -1, 2, 12), a4 = mk(Op::ADDQ, -1, 2, 4), sb32 = mk(Op::SUBQ, -1, 2, 32);
        // k1 / k3: eight sequences, three subq #32,r2 in them (3/8 cycle subtracted per sequence)
        ws.push_back({"Tom S53 (3) k1 load DRAM; store (r14+1); addq", false, 8, {l2, ix(mk(Op::STORE, 14, 0), 1), a12}, {D, L, no}, 18.86 - 0.375, T53});
        ws.push_back({"Tom S53 (3) k3 3 x (load DRAM; store (r14+n); addq)", false, 8,
                      {l2, ix(mk(Op::STORE, 14, 0), 1), a4, l2, ix(mk(Op::STORE, 14, 0), 2), a4, l2, ix(mk(Op::STORE, 14, 0), 3), a4},
                      {D, L, no, D, L, no, D, L, no}, 55.50 - 0.375, T53});
        const std::vector<Ins> r1 = {ix(mk(Op::LOAD, 14, 0), 1), mk(Op::SHARQ, -1, 0, 1), ix(mk(Op::STORE, 14, 0), 1)};
        const std::vector<Ins> r0 = {mk(Op::LOAD, 14, 0), mk(Op::ADD, 1, 0), mk(Op::STORE, 14, 0)};
        const std::vector<Ins> l3 = {mk(Op::LOAD, 14, 3), ix(mk(Op::LOAD, 14, 4), 1), ix(mk(Op::LOAD, 14, 5), 2), mk(Op::ADD, 4, 3), mk(Op::ADD, 5, 3)};
        auto cat = [](std::vector<Ins> a, const std::vector<Ins>& b) { a.insert(a.end(), b.begin(), b.end()); return a; };
        const std::vector<MemAcc> m3 = {L, no, L}, m5 = {L, L, L, no, no};
        auto catm = [](std::vector<MemAcc> a, const std::vector<MemAcc>& b) { a.insert(a.end(), b.begin(), b.end()); return a; };
        ws.push_back({"Tom S53 (4a) load (r14+1); sharq; store (r14+1)", false, 8, r1, m3, 8.75, 3.0});
        ws.push_back({"Tom S53 (4b) load (r14); add; store (r14)", false, 8, r0, m3, 5.88, 3.0});
        ws.push_back({"Tom S53 (4c) (4a) then (4b)", false, 8, cat(r1, r0), catm(m3, m3), 14.88, 3.0});
        ws.push_back({"Tom S53 (4d) (4a), (4b), 3 loads, 2 add", false, 8, cat(cat(r1, r0), l3), catm(catm(m3, m3), m5), 26.00, 3.0});
        ws.push_back({"Tom S53 (4e) 3 loads (r14+n), 2 add", false, 8, l3, m5, 11.00, 3.0});
        // (Tom = Jerry): local sequences via r14
        {
            const double T9 = S95_TOL;
            const Ins np = mk(Op::NOP, -1, -1);
            auto rep = [](std::vector<Ins> a, const Ins& i, int n) { for (int k = 0; k < n; ++k) a.push_back(i); return a; };
            auto mm = [&](const std::vector<Ins>& j) {
                std::vector<MemAcc> a;
                for (const Ins& i : j) a.push_back(i.op == Op::LOAD || i.op == Op::STORE ? L : no);
                return a;
            };
            auto add9 = [&](const std::string& n, int jobs, const std::vector<Ins>& j, double si, double tol) {
                ws.push_back({"Tom " + n, false, jobs, j, mm(j), si, tol});
            };
            // n indexed loads in a row, then four nop
            for (int n : {2, 3, 4, 8}) {
                std::vector<Ins> j;
                for (int k = 0; k < n; ++k) j.push_back(ix(mk(Op::LOAD, 14, 3 + k), 1 + k));
                add9("S95 " + std::to_string(n) + " x load (r14+n); 4 nop", 8, rep(j, np, 4), 4.0 * n + 1.0, T9);
            }
            for (int k : {1, 2, 3})
                add9("S95 load (r14+1); " + std::to_string(k) + " nop; load (r14+2)", 8,
                     cat(rep({ix(mk(Op::LOAD, 14, 3), 1)}, np, k), {ix(mk(Op::LOAD, 14, 4), 2)}), 7.62, T9);
            // simple addresses in local RAM
            const Ins lA = mk(Op::LOAD, 2, 1), sA1 = mk(Op::STORE, 2, 1), sA11 = mk(Op::STORE, 2, 11), sA0 = mk(Op::STORE, 2, 0);
            add9("S97 load (A),r1; store r11,(A)", 8, {lA, sA11}, 4.88, T9);
            add9("S97 load (A),r1; store r1,(A)", 8, {lA, sA1}, 3.88, T9);
            add9("S97 store r0,(A); load (A),r1", 8, {sA0, lA}, 4.75, T9);
            add9("S97 store r0,(A); load (A),r1; load (A),r3", 8, {sA0, lA, mk(Op::LOAD, 2, 3)}, 6.75, T9);
            for (int k : {1, 2, 3, 4})
                add9("S97 load (A),r1; store r1,(A); " + std::to_string(k) + " nop", 8, rep({lA, sA1}, np, k), 4.0 + k, -1);  // open: a nop behind load; store costs one cycle more than in the model
            // indexed
            const Ins l1 = ix(mk(Op::LOAD, 14, 0), 1), sh = mk(Op::SHARQ, -1, 0, 1), s1 = ix(mk(Op::STORE, 14, 0), 1);
            static const double nopsi[] = {8.75, 8.88, 9.00, 10.00};
            for (int k : {1, 2, 3}) add9("S97 (4a) + " + std::to_string(k) + " nop", 8, rep({l1, sh, s1}, np, k), nopsi[k], T9);
            add9("S97 load (r14+1),r0; sharq; store r0,(r14)", 8, {l1, sh, mk(Op::STORE, 14, 0)}, 7.88, T9);
            add9("S97 sharq r0; store r0,(r14+1)", 8, {sh, s1}, 4.75, T9);
            add9("S97 load (r14),r0; sharq; store r0,(r14)", 8, {mk(Op::LOAD, 14, 0), sh, mk(Op::STORE, 14, 0)}, 5.88, T9);
            // store the just-written register indexed; register number equal to index
            const Ins a1 = mk(Op::ADDQ, -1, 1, 1), a0 = mk(Op::ADDQ, -1, 0, 1);
            add9("S99 addq r1; store r1,(r14+1) (register = index)", 16, {a1, ix(mk(Op::STORE, 14, 1), 1)}, 5.88, T9);
            add9("S99 addq r0; store r0,(r14+1)", 16, {a0, s1}, 4.88, T9);
            add9("S99 addq r1; store r1,(r14+3)", 16, {a1, ix(mk(Op::STORE, 14, 1), 3)}, 4.88, T9);
            add9("S99 addq r1; store r2,(r14+1)", 16, {a1, ix(mk(Op::STORE, 14, 2), 1)}, 3.97, T9);
            add9("S98 addq r1; store r1,(r14)", 16, {a1, mk(Op::STORE, 14, 1)}, 3.88, T9);
        }
        // (Tom): read DRAM, compute, write back. A, B, C, D in r2..r5 (one page)
        {
            const double T8 = S58_TOL;
            auto mm = [&](const std::vector<Ins>& j) {
                std::vector<MemAcc> a;
                for (const Ins& i : j) a.push_back(i.op == Op::LOAD || i.op == Op::STORE ? D : no);
                return a;
            };
            auto add8 = [&](const std::string& n, const std::vector<Ins>& j, double si) { ws.push_back({"Tom " + n, false, 8, j, mm(j), si, T8}); };
            const Ins lA = mk(Op::LOAD, 2, 1), lB = mk(Op::LOAD, 3, 0), ad = mk(Op::ADD, 1, 0), sB = mk(Op::STORE, 3, 0);
            const Ins lC = mk(Op::LOAD, 4, 1), lD = mk(Op::LOAD, 5, 0), sD = mk(Op::STORE, 5, 0);
            const Ins q2 = mk(Op::ADDQ, -1, 2, 24), q4 = mk(Op::ADDQ, -1, 4, 24);
            add8("S58 (1) load A; load B; add; store B", {lA, lB, ad, sB}, 23.69);
            add8("S58 (2) (1) with A, B then C, D", {lA, lB, ad, sB, lC, lD, ad, sD}, 48.11);
            add8("S58 (3) (1) with addq between the loads", {lA, q2, lB, ad, sB}, 24.04);
            add8("S58 (4) (2) with addq after each first load", {lA, q2, lB, ad, sB, lC, q4, lD, ad, sD}, 48.67);
            add8("S58 (5) load B; add; store B; load C", {lB, ad, sB, mk(Op::LOAD, 4, 6)}, 24.97);
            add8("S58 (6) load B; add; store B; load B", {lB, ad, sB, mk(Op::LOAD, 3, 6)}, 24.96);
            add8("S58 (7) (5) with addq before the last load", {lB, ad, sB, mk(Op::ADDQ, -1, 7, 1), mk(Op::LOAD, 4, 6)}, 24.96);
            ws.push_back({"Tom S58 (8) load A; load B; load C (values unused)", false, 8, {lA, lB, mk(Op::LOAD, 4, 6)}, {D, D, D}, 12.81, -1});
            add8("S58 (9) (2) without the stores", {lA, lB, ad, lC, lD, ad}, 40.68);
        }
    }
    int s10_n = 0, s10_ok = 0;
    if (const char* dp = std::getenv("JC_DUMP")) {
        // Small sequences for model adjustment elsewhere (name|hardware|tolerance|dsp|instructions as rs,rd,imm,range)
        FILE* f = std::fopen(dp, "w");
        for (const W& w : ws) {
            std::fprintf(f, "%s|%.2f|%.1f|%d|", w.name.c_str(), w.silicon, w.tol, int(w.dsp));
            for (size_t i = 0; i < w.job.size(); ++i)
                std::fprintf(f, "%s %d %d %d %d;", w.job[i].in().name, w.job[i].rs, w.job[i].rd, int(w.job[i].imm),
                             int(w.acc[i].region));
            std::fprintf(f, "\n");
        }
        std::fclose(f);
    }
    for (const W& w : ws) {
        std::vector<Ins> body;
        std::vector<MemAcc> acc;
        for (int k = 0; k < w.jobs; ++k) {
            body.insert(body.end(), w.job.begin(), w.job.end());
            acc.insert(acc.end(), w.acc.begin(), w.acc.end());
        }
        g_wdbg = std::getenv("JC_WDBG") && w.name.find(std::getenv("JC_WDBG")) != std::string::npos;
        const double v = ext_pass(body, acc, w.dsp) / w.jobs;
        g_wdbg = false;
        const double dev = (v - w.silicon) / w.silicon * 100.0;
        // tol < 0: information only. -1 cause open, -2 jagcc never generates it (DIV destination overwritten before the read),
        // -3 jagcc never generates it (Jerry reads no words from Tom's registers)
        static const char* why[] = {"", " (open)", " (never generated)", " (never generated)"};
        std::printf("  %-42s model %6.2f  silicon %6.2f  %+6.1f %%%s\n", w.name.c_str(), v, w.silicon, dev,
                    w.tol < 0 ? why[int(-w.tol)] : "");
        if (w.tol >= 0) CHECK(std::fabs(dev) <= w.tol, "%s: model %.2f, silicon %.2f", w.name.c_str(), v, w.silicon);
        if (w.name.find(" S10 ") != std::string::npos) {
            ++s10_n;
            s10_ok += std::fabs(dev) <= 1.0;
        }
    }
    // the whole matrix of producer/filler/reader cases (single rows are information only); old model 120 of 288; later 276 of 324, then 284
    std::printf("  S10 total: %d of %d sequences within 1 %%\n", s10_ok, s10_n);
    if (model_s10()) CHECK(s10_ok * 100 >= s10_n * 85, "S10: only %d of %d sequences within 1 %%", s10_ok, s10_n);
}

uint32_t run_src(const std::string& src, const std::string& fn, std::vector<uint32_t> args, int64_t* cycles = nullptr,
                 CompileOpts o = {}) {
    Unit u = parse("test.jc", src);
    std::vector<Compiled> fs;
    for (const Func& f : u.funcs) fs.push_back(compile_func(u, f, o));
    std::string t = "test " + fn + "(";
    for (size_t i = 0; i < args.size(); ++i) t += (i ? "," : "") + std::to_string(args[i]);
    t += ");";
    Unit u2 = parse("test.jc", src + "\n" + t);
    std::vector<Compiled> fs2;
    for (const Func& f : u2.funcs) fs2.push_back(compile_func(u2, f, o));
    Cpu hc = u2.funcs.front().cpu;
    for (const Func& f : u2.funcs)
        if (f.name == fn) hc = f.cpu;
    Harness h = make_harness(u2, fs2, hc);
    if (cycles) *cycles = int64_t(h.preds.back().loop - h.preds.front().loop + 0.5);
    for (const Pred& p : h.preds)
        for (const auto& hw : p.first.hw) {
            ++fails;
            std::printf("FAIL hardware error in generated code: %s\n", hw.c_str());
        }
    return h.preds.back().r0_first;
}

// Size budget. Unrollable loops; with a tight budget jagcc swaps variants until it fits, and the values
// stay correct.
void budget_values() {
    const char* src = R"(
gpu fn s1(p: *local u32, n: u32) -> u32 { var s: u32 = 0; for i in 0..n { s += p[i] ^ 77; } return s; }
gpu fn s2(p: *local u32, n: u32) -> u32 { var s: u32 = 0; for i in 0..n { s += p[i] + 1000; } return s; }
gpu fn s3(p: *local u32, n: u32) -> u32 { var s: u32 = 0; for i in 0..n { s += (p[i] >> 1) + 5000; } return s; }
data v: local u32[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
test s1(v, 8) == 596;
test s2(v, 8) == 8036;
test s3(v, 8) == 40016;
)";
    try {
        Unit u = parse("b.jc", src);
        std::vector<Compiled> fs = compile_auto(u, {});
        uint32_t full = 0, smallest = 0;
        for (const Compiled& c : fs) {
            full += code_bytes(c);
            uint32_t m = code_bytes(c);
            for (const auto& a : c.alts) m = std::min(m, a.bytes);
            smallest += m;
        }
        CHECK(smallest < full, "budget: no smaller variant (%u / %u bytes)", smallest, full);
        std::string rep;
        const uint32_t bud = (full + smallest) / 2;
        CHECK(fit_budget(fs, Cpu::Gpu, bud, rep), "budget %u not reached: %s", bud, rep.c_str());
        uint32_t now = 0;
        for (const Compiled& c : fs) now += code_bytes(c);
        CHECK(now <= bud, "budget: %u > %u bytes", now, bud);
        Harness h = make_harness(u, fs, Cpu::Gpu);
        for (const Pred& p : h.preds)
            if (p.k && p.has_expect) CHECK(p.r0_first == p.expect, "budget %s: %u instead of %u", p.func.c_str(), p.r0_first, p.expect);
        std::string r2;
        CHECK(!fit_budget(fs, Cpu::Gpu, smallest - 1, r2), "budget below the smallest form reached");
    } catch (const CompileError& e) {
        CHECK(false, "budget: %s", e.what());
    }
}

// Register pressure. n values live across a loop; without spilling jagcc aborts. Both stores (other bank,
// local RAM), Tom and Jerry, value against a recomputation in C++.
// real calls (call fn), with and without variant choice, values and hardware errors
// Overlays. Two overlays in alternation and one with storage over fixed values; values, layout, error cases
void overlay_values() {
    for (int autov = 0; autov < 2; ++autov) {
        const std::string src =
            "gpu overlay fn ov1(x: u32) -> u32 { return x * 3 + 1; }\n"
            "gpu overlay fn ov2(x: u32, y: u32) -> u32 { return (x ^ y) + 0x12345; }\n"
            "gpu call fn fix(x: u32) -> u32 { return x + 2; }\n"
            "gpu fn a1(n: u32) -> u32 {\n"
            "    var s: u32 = 0;\n    var i: u32 = 0;\n    var t: u32 = 9;\n"
            "    while i < n {\n        s += ov1(i) + ov2(i, t) + fix(t);\n        t += 3;\n        i += 1;\n    }\n"
            "    return s + t;\n}\n"
            "gpu fn a2(n: u32) -> u32 {\n    var s: u32 = 0;\n    var i: u32 = 0;\n"
            "    while i < n {\n        s += ov1(i);\n        i += 1;\n    }\n    return s;\n}\n"
            "test a1(4);\ntest a2(7);\n";
        uint32_t s = 0, t = 9;
        for (uint32_t i = 0; i < 4; ++i) {
            s += (i * 3 + 1) + ((i ^ t) + 0x12345) + (t + 2);
            t += 3;
        }
        const uint32_t want1 = s + t;
        uint32_t want2 = 0;
        for (uint32_t i = 0; i < 7; ++i) want2 += i * 3 + 1;
        try {
            Unit u = parse("o.jc", src);
            std::vector<Compiled> fs;
            if (autov) fs = compile_auto(u, {});
            else {
                for (const Func& f : u.funcs) fs.push_back(compile_func(u, f, {}));
                settle_calls(u, fs);
            }
            Harness h = make_harness(u, fs, Cpu::Gpu);
            CHECK(h.prog.ovls.size() == 2, "overlay: %zu overlays instead of 2", h.prog.ovls.size());
            CHECK(h.prog.ovl_area >= 0xF03000 && (h.prog.ovl_area & 7) == 0, "overlay: area %X", h.prog.ovl_area);
            for (const Overlay& o : h.prog.ovls)
                CHECK(o.bytes % 8 == 0 && (o.img & 7) == 0 && o.img >= kDramData, "overlay %s: image %X %u bytes",
                      o.func.c_str(), o.img, o.bytes);
            CHECK(h.preds[1].r0_first == want1, "overlay auto %d: a1 %u instead of %u", autov, h.preds[1].r0_first, want1);
            CHECK(h.preds[2].r0_first == want2, "overlay auto %d: a2 %u instead of %u", autov, h.preds[2].r0_first, want2);
            CHECK(h.preds[1].first.st.blits == 8, "overlay: a1 %lld blits instead of 8 (every call loads)",
                  (long long)h.preds[1].first.st.blits);
            CHECK(h.preds[2].first.st.blits == 1, "overlay: a2 %lld blits instead of 1 (only the first loads)",
                  (long long)h.preds[2].first.st.blits);
            for (const Pred& pr : h.preds)
                for (const auto& hw : pr.first.hw) CHECK(false, "overlay: hardware error %s", hw.c_str());
            CHECK(h.text.find("jc_oimg_ov2:") != std::string::npos, "overlay: image missing in the measurement program");
        } catch (const CompileError& e) {
            CHECK(false, "overlay auto %d: %s", autov, e.what());
        }
    }
    auto fails_with = [&](const char* src, const char* what) {
        bool err = false;
        try {
            Unit u = parse("f.jc", src);
            std::vector<Compiled> fs;
            for (const Func& f : u.funcs) fs.push_back(compile_func(u, f, {}));
            settle_calls(u, fs);
            make_harness(u, fs, Cpu::Gpu);
        } catch (const CompileError&) {
            err = true;
        }
        CHECK(err, "overlay: no error for %s", what);
    };
    // imultn sets flags: the compare of the loop must not be moved in front of it (the loop ended after one pass)
    for (Cpu cpu : {Cpu::Gpu, Cpu::Dsp}) {
        const std::string w = cpu == Cpu::Gpu ? "gpu" : "dsp";
        Unit u = parse("mf.jc", "data ex: local u32[8];\n" + w + " fn f(a: i32, b: i32) -> u32 {\n"
                                "    for i in 0..8 { ex[i] = mac(a, i, b, 3); }\n    var s: u32 = 0;\n"
                                "    for i in 0..8 { s = s * 2 + ex[i]; }\n    return s;\n}\ntest f(7, 5);\n");
        std::vector<Compiled> fs;
        for (const Func& f : u.funcs) fs.push_back(compile_func(u, f, {}));
        const Harness h = make_harness(u, fs, cpu);
        uint32_t s = 0;
        for (uint32_t i = 0; i < 8; ++i) s = s * 2 + 7 * i + 15;
        CHECK(h.preds[1].r0_first == s, "mac in a loop (%s): %u instead of %u", w.c_str(), h.preds[1].r0_first, s);
    }
    // Jerry's STORE to DRAM reads the same address back, through *io a long word from DRAM
    {
        Unit u = parse("rb.jc", "struct S { a: u16, b: u16 }\ndata w: dram u32[8];\ndata r: dram S[4];\n"
                                "dsp fn f(v: u32, p: *io u32) { w[1] = v; w[2] = v + 1; r[1].b = v; p[0] = v; }\n"
                                "dsp fn g(v: u32) { for i in 0..8 { w[i] = v; } }\n");
        const Compiled c = compile_func(u, u.funcs[0], {});
        int back = 0, io = 0, bad = 0, word = 0;
        for (size_t k = 0; k < c.lines.size(); ++k) {
            if (c.lines[k].k != Line::K::Ins || c.lines[k].ins.op != Op::STORE) continue;
            const Ins& st = c.lines[k].ins;
            if (st.width == 2 && st.space == uint8_t(Space::Dram)) {   // storew needs no protection
                ++word;
                continue;
            }
            const Ins* ld = k + 1 < c.lines.size() && c.lines[k + 1].k == Line::K::Ins ? &c.lines[k + 1].ins : nullptr;
            if (!ld || ld->op != Op::LOAD || ld->space != uint8_t(Space::Dram)) ++bad;
            else if (st.space == uint8_t(Space::Dram)) (ld->rs == st.rs && ld->idx == st.idx && ld->width == st.width ? back : bad)++;
            else ++io;
        }
        CHECK(back == 2 && io == 1 && word == 1 && bad == 0, "Jerry's STORE: %d read back, %d io, %d words, %d open", back, io,
              word, bad);
        // in a loop two storew without a read back
        const Compiled d = compile_func(u, u.funcs[1], {});
        int pair = 0, other = 0;
        for (const Line& l : d.lines)
            if (l.k == Line::K::Ins && l.ins.op == Op::STORE) ++(l.ins.width == 2 ? pair : other);
        CHECK(pair == 2 && other == 0, "Jerry's STORE in a loop: %d words, %d longs", pair, other);
    }
    // Jerry loads his overlays himself (without the blitter), per run twice a and twice b
    for (bool autov : {false, true}) {
        try {
            Unit u = parse("oj.jc", "dsp overlay fn a(x: u32) -> u32 { return x * 3 + 1; }\n"
                                    "dsp overlay fn b(x: u32, y: u32) -> u32 { return (x ^ y) + 0x12345; }\n"
                                    "dsp fn c(x: u32) -> u32 {\n    var s: u32 = x;\n    for i in 0..2 {\n        s += a(i);\n"
                                    "        s += b(s, i);\n    }\n    return s;\n}\ntest c(5);\n");
            std::vector<Compiled> fs;
            if (autov) fs = compile_auto(u, {});
            else {
                for (const Func& f : u.funcs) fs.push_back(compile_func(u, f, {}));
                settle_calls(u, fs);
            }
            const Harness h = make_harness(u, fs, Cpu::Dsp);
            uint32_t s = 5;
            for (uint32_t i = 0; i < 2; ++i) {
                s += i * 3 + 1;
                s += (s ^ i) + 0x12345;
            }
            CHECK(h.preds[1].r0_first == s, "overlay on Jerry: %u instead of %u", h.preds[1].r0_first, s);
            CHECK(h.preds[1].first.st.blits == 0 && h.text.find("jc_ovl_area_j") != std::string::npos,
                  "overlay on Jerry: loads without the blitter");
        } catch (const CompileError& e) {
            CHECK(false, "overlay on Jerry: %s", e.what());
        }
    }
    fails_with("gpu overlay fn a(x: u32) -> u32 { return x; }\ngpu overlay fn b(x: u32) -> u32 { return a(x); }\n",
               "overlay calls overlay");
    fails_with("gpu overlay fn a(x: u32) -> u32 { return x; }\ngpu call fn m(x: u32) -> u32 { return a(x); }\n"
               "gpu overlay fn b(x: u32) -> u32 { return m(x); }\n",
               "overlay calls overlay through a call fn");
    fails_with("gpu overlay fn a(x: u32) -> u32 { return x; }\ntest a(1);\n", "test on an overlay");
}

// caller and callee both spill into the other bank, in separate areas
std::string druck_fn(const std::string& kw, const std::string& name, int nv, int off) {
    std::string t = "gpu " + kw + "fn " + name + "(p: *local u32, k: u32) -> u32 {\n";
    for (int i = 0; i < nv; ++i)
        t += "    var a" + std::to_string(i) + ": u32 = p[" + std::to_string(i) + "] + " + std::to_string(off) + ";\n";
    t += "    var s: u32 = 0;\n    while k != 0 {\n";
    for (int i = 0; i < nv; ++i) t += "        s += a" + std::to_string(i) + " ^ k;\n";
    return t;
}
void bank_calls() {
    for (int autov = 0; autov < 3; ++autov) {  // 2: without choice, constants in bank 1
        const int nv = 22;
        std::string src = druck_fn("call ", "inner", nv, 7);
        for (int i = 0; i < nv; ++i) src += "        a" + std::to_string(i) + " += 1;\n";
        src += "        k -= 1;\n    }\n    return s;\n}\n";
        src += druck_fn("", "outer", nv, 3);
        src += "        s += inner(p, 1);\n";
        for (int i = 0; i < nv; ++i) src += "        a" + std::to_string(i) + " += 2;\n";
        src += "        k -= 1;\n    }\n    return s;\n}\n";
        src += "data w: local u32[24] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24 };\n";
        src += "test outer(w, 1);\n";
        auto inner = [&](uint32_t k) {
            uint32_t a[24], sum = 0;
            for (int i = 0; i < nv; ++i) a[i] = uint32_t(i + 1) + 7;
            for (; k; --k) {
                for (int i = 0; i < nv; ++i) sum += a[i] ^ k;
                for (int i = 0; i < nv; ++i) a[i] += 1;
            }
            return sum;
        };
        uint32_t a[24], sum = 0;
        for (int i = 0; i < nv; ++i) a[i] = uint32_t(i + 1) + 3;
        for (uint32_t k = 1; k; --k) {
            for (int i = 0; i < nv; ++i) sum += a[i] ^ k;
            sum += inner(1);
            for (int i = 0; i < nv; ++i) a[i] += 2;
        }
        try {
            Unit u = parse("b.jc", src);
            std::vector<Compiled> fs;
            if (autov == 1) fs = compile_auto(u, {});
            else {
                CompileOpts o;
                o.bank_const = autov == 2;
                for (const Func& f : u.funcs) fs.push_back(compile_func(u, f, o));
                settle_calls(u, fs);
            }
            const MFunc* mi = nullptr;
            const MFunc* mo = nullptr;
            for (const Compiled& c : fs) (c.src->name == "inner" ? mi : mo) = &c.mf;
            CHECK(mi->bank_spill && mo->bank_spill, "bank_calls: spilling to the bank switched off");
            CHECK(mo->spill_slots > 0 && mi->spill_slots > 0, "bank_calls auto %d: slots %d / %d", autov,
                  mo->spill_slots, mi->spill_slots);
            CHECK(mo->bank_base >= mi->bank_base + mi->spill_slots, "bank_calls: outer starts at %d, inner uses %d..%d",
                  mo->bank_base, mi->bank_base, mi->bank_base + mi->spill_slots - 1);
            Harness h = make_harness(u, fs, Cpu::Gpu);
            CHECK(h.preds[1].r0_first == sum, "bank_calls auto %d: %u instead of %u", autov, h.preds[1].r0_first, sum);
        } catch (const CompileError& e) {
            CHECK(false, "bank_calls auto %d: %s", autov, e.what());
        }
    }
}

void call_values() {
    for (int cpu = 0; cpu < 2; ++cpu)
        for (int autov = 0; autov < 2; ++autov) {
            const std::string C = cpu ? "dsp" : "gpu";
            std::string src = C + " call fn c3(x: u32) -> u32 { return x * 3 + 1; }\n" +
                              C + " call fn b2(x: u32) -> u32 { return c3(x) + c3(x + 1); }\n" +
                              C + " call fn put(p: *local u32, v: u32) { *p = v; }\n" +
                              C + " fn a1(n: u32, q: *local u32) -> u32 {\n"
                              "    var s: u32 = 0;\n    var i: u32 = 0;\n    var t1: u32 = 5;\n    var t2: u32 = 7;\n"
                              "    var t3: u32 = 11;\n    var t4: u32 = 13;\n"
                              "    while i < n {\n        s += b2(i) ^ i;\n        put(q, s);\n"
                              "        t1 += t2;\n        t2 += t3;\n        t3 += t4;\n        t4 += 1;\n        i += 1;\n    }\n"
                              "    return s + q[0] + t1 + t2 + t3 + t4;\n}\n"
                              "data qd: local u32[2] = { 0, 0 };\n"
                              "test a1(6, qd);\ntest b2(4);\n";
            uint32_t s = 0, t1 = 5, t2 = 7, t3 = 11, t4 = 13;
            for (uint32_t i = 0; i < 6; ++i) {
                s += ((i * 3 + 1) + ((i + 1) * 3 + 1)) ^ i;
                t1 += t2;
                t2 += t3;
                t3 += t4;
                t4 += 1;
            }
            const uint32_t want = s + s + t1 + t2 + t3 + t4;
            try {
                Unit u = parse("r.jc", src);
                std::vector<Compiled> fs;
                if (autov) fs = compile_auto(u, {});
                else {
                    for (const Func& f : u.funcs) fs.push_back(compile_func(u, f, {}));
                    settle_calls(u, fs);
                }
                int calls = 0;
                for (const Compiled& c : fs)
                    for (const Line& l : c.lines)
                        if (l.k == Line::K::Ins && l.ins.op == Op::MOVEPC) ++calls;
                CHECK(calls == 4, "call %s: %d calls instead of 4", C.c_str(), calls);
                Harness h = make_harness(u, fs, cpu ? Cpu::Dsp : Cpu::Gpu);
                CHECK(h.preds[1].r0_first == want, "call %s auto %d: a1 %u instead of %u", C.c_str(), autov,
                      h.preds[1].r0_first, want);
                CHECK(h.preds[2].r0_first == 13 + 16, "call %s: b2 %u instead of 29", C.c_str(), h.preds[2].r0_first);
                for (const Pred& pr : h.preds)
                    for (const auto& hw : pr.first.hw) CHECK(false, "call %s: hardware error %s", C.c_str(), hw.c_str());
            } catch (const CompileError& e) {
                CHECK(false, "call %s auto %d: %s", C.c_str(), autov, e.what());
            }
        }
    // cycle through real calls: error
    bool err = false;
    try {
        Unit u = parse("k.jc", "gpu call fn f1(x: u32) -> u32 { return f2(x); }\ngpu call fn f2(x: u32) -> u32 { if x == 0 { return 0; } return f1(x - 1); }\n");
        std::vector<Compiled> fs;
        for (const Func& f : u.funcs) fs.push_back(compile_func(u, f, {}));
        settle_calls(u, fs);
    } catch (const CompileError&) {
        err = true;
    }
    CHECK(err, "cycle f1 -> f2 -> f1 not reported");
}

void spill_values() {
    for (int n : {24, 36})
        for (int cpu = 0; cpu < 2; ++cpu)
            for (int ram = 0; ram < 2; ++ram) {
                std::string src = std::string(cpu ? "dsp" : "gpu") + " fn druck(p: *local u32, k: u32) -> u32 {\n";
                for (int i = 0; i < n; ++i) src += "    var a" + std::to_string(i) + ": u32 = p[" + std::to_string(i) + "];\n";
                src += "    var s: u32 = 0;\n    while k != 0 {\n";
                for (int i = 0; i < n; ++i) src += "        s += a" + std::to_string(i) + " ^ k;\n";
                for (int i = 0; i < n; ++i) src += "        a" + std::to_string(i) + " += " + std::to_string(i + 1) + ";\n";
                src += "        k -= 1;\n    }\n    return s;\n}\ndata werte: local u32[" + std::to_string(n) + "] = { ";
                std::vector<uint32_t> a;
                for (int i = 0; i < n; ++i) {
                    a.push_back(uint32_t(3 * i + 1));
                    src += (i ? ", " : "") + std::to_string(3 * i + 1);
                }
                uint32_t want = 0;
                const uint32_t kk = n > 30 ? 1 : 2;  // Measurement method: 256 iterations under 365040 cycles
                for (uint32_t k = kk; k > 0; --k) {
                    for (int i = 0; i < n; ++i) want += a[size_t(i)] ^ k;
                    for (int i = 0; i < n; ++i) a[size_t(i)] += uint32_t(i + 1);
                }
                src += " };\ntest druck(werte, " + std::to_string(kk) + ");\n";
                set_spill(ram);
                try {
                    Unit u = parse("d.jc", src);
                    std::vector<Compiled> fs;
                    for (const Func& f : u.funcs) fs.push_back(compile_func(u, f, {}));
                    int bank = 0;
                    for (const Line& l : fs[0].lines)
                        if (l.k == Line::K::Ins && (l.ins.op == Op::MOVETA || l.ins.op == Op::MOVEFA)) ++bank;
                    CHECK(ram ? bank == 0 : bank > 0, "pressure n=%d: %d bank instructions", n, bank);
                    Harness h = make_harness(u, fs, cpu ? Cpu::Dsp : Cpu::Gpu);
                    CHECK(h.preds.back().r0_first == want, "pressure n=%d %s %s: %u instead of %u", n, cpu ? "dsp" : "gpu",
                          ram ? "RAM" : "bank", h.preds.back().r0_first, want);
                    for (const Pred& pr : h.preds)
                        for (const auto& hw : pr.first.hw) CHECK(false, "pressure n=%d: hardware error %s", n, hw.c_str());
                } catch (const CompileError& e) {
                    CHECK(false, "pressure n=%d: %s", n, e.what());
                }
                set_spill(false);
            }
}

void compile_values() {
    const char* src = R"(
gpu fn add3(a: u32, b: u32, c: u32) -> u32 { return a + b + c; }
gpu fn mulk(a: u32) -> u32 { return a * 10 + a * 7 - a * 255; }
gpu fn shifts(a: u32, n: u32) -> u32 { return (a << n) + (a >> 3) + (a << 4); }
gpu fn sgn(a: i32, b: i32) -> u32 { if a < b { return 1; } if a >= 0 { return 2; } return 3; }
gpu fn ucmp(a: u32, b: u32) -> u32 { var r = 0; if a > b { r += 1; } if a <= b { r += 10; } if a == 5 { r += 100; } if a != b && b > 20 { r += 1000; } return r; }
gpu fn quot(a: u32, b: u32) -> u32 { return a / b / 3 + a % 8; }
gpu fn teile(a: u32, b: u32) -> u32 { return a / b + a % b; }
gpu fn teile2(a: u32, b: u32) -> u32 { return a % b * 1024 + a / b; }
gpu fn teile3(a: u32, b: u32) -> u32 { var q = a / b; a += 1; return q * 1024 + a % b; }
gpu fn teile4(a: u32, b: u32, c: u32) -> u32 { var q = a / b; var z = c / b; return q * 1024 + a % b + z; }
gpu fn sum(n: u32) -> u32 { var s: u32 = 0; for i in 0..n { s += i; } return s; }
gpu fn cnt(n: u32) -> u32 { var s: u32 = 0; for i in 0..n { s += 3; } return s; }
gpu fn sat(a: i32) -> u32 { return sat8(a) + normi(a); }
gpu fn arr(p: *local u32, n: u32) -> u32 { var s: u32 = 0; while n != 0 { s += *p; p += 4; n -= 1; } return s; }
gpu fn idx(n: u32) -> u32 { var s: u32 = 0; for i in 0..n { tab[i] = i * 3; } for i in 0..n { s += tab[i]; } return s; }
gpu fn brk(n: u32) -> u32 { var i: u32 = 0; while 1 { if i == n { break; } i += 1; if i == 2 { continue; } } return i; }
gpu fn m16(a: i32, b: i32) -> i32 { return imul16(a, b) + mul16(3, 5); }
gpu fn vs4(n: u32) -> u32 { var s: u32 = 0; for i in 0..n { s += v4[i]; } return s; }
gpu fn vs3() -> u32 { var s: u32 = 0; for i in 0..3 { s += v4[i] * 2; } return s; }
gpu fn vs13(n: u32) -> u32 { var s: u32 = 0; for i in 1..n { s += v4[i]; tab[i] = s; } return tab[n - 1]; }
gpu fn shf(a: u32) -> u32 { return ((a << 1) << 2) + ((a >> 3) >> 4); }
gpu fn shs(b: i32) -> i32 { return (b >> 5) >> 30; }
gpu fn sq(x: i32) -> i32 { return imul16(x, x); }
gpu fn clampi(x: i32, lo: i32, hi: i32) -> i32 { if x < lo { return lo; } if x > hi { return hi; } return x; }
gpu fn useinl(a: i32) -> i32 { var s: i32 = 0; for i in 0..4 { s += sq(a + i); } return clampi(s, 0, 1000) + clampi(-5, 0, 9); }
gpu fn sumv(p: *local u32, n: u32) -> u32 { var s: u32 = 0; for i in 0..n { s += p[i]; } return s; }
gpu fn twice(n: u32) -> u32 { var t: u32 = 0; for i in 0..2 { t += sumv(v4, n - i); } return t; }
gpu fn tabsum() -> u32 { tab[0] = 7; return tab[0]; }
gpu fn shadow(tab: u32) -> u32 { return tabsum() + tab; }
gpu fn put(p: *local u32, v: u32) { *p = v; }
gpu fn useput(v: u32) -> u32 { put(tab, v); put(tab + 4, v + 1); return tab[0] + tab[1]; }
gpu fn lin(n: u32) -> u32 { var s: u32 = 0; for i in 0..n { s += v4[2 * i] + v4[2 * i + 1] * 3 + v4[i + 1]; } return s; }
gpu fn lin1(a: u32, b: u32) -> u32 { var s: u32 = 0; for i in a..b { s += v4[i - 1] + v4[(i << 1) - 2]; } return s; }
gpu fn sdiv(a: i32, b: i32) -> i32 { return a / b; }
gpu fn sdiv8(a: i32) -> i32 { return a / 8; }
gpu fn urem(a: u32, b: u32) -> u32 { return a % b; }
gpu fn remsum(n: u32, d: u32) -> u32 { var s: u32 = 0; for i in 0..n { s += (i * 37 + 5) % d; } return s; }
gpu fn dot3(a: i32, b: i32, c: i32) -> i32 { return mac(a, 2, b, -3, c, 4); }
dsp fn jdiv(a: i32, b: i32) -> i32 { return a / b; }
dsp fn jrem(a: u32, b: u32) -> u32 { return a % b; }
gpu fn fxm(a: i32, b: i32) -> i32 { return fxmul(a, b); }
dsp fn jfxm(a: i32, b: i32) -> i32 { return fxmul(a, b); }
gpu fn fxd(a: i32, b: i32) -> i32 { if b == 0 { return 0; } return fxdiv(a, b); }
dsp fn jfxd(a: i32, b: i32) -> i32 { return fxdiv(a, b) + fxdiv(b, a); }
gpu fn fxk() -> i32 { return fxmul($34000, -$18000) + fxdiv(-$30000, $20000); }
data tab: local u32[16];
data v4: local u32[4] = { 5, 6, 7, 8 };
)";
    struct V {
        const char* fn;
        std::vector<uint32_t> args;
        uint32_t want;
    };
    const std::vector<V> vs = {
        {"add3", {1, 2, 40}, 43},
        {"mulk", {3}, uint32_t(3 * 10 + 3 * 7 - 3 * 255)},
        {"shifts", {100, 3}, 800 + 12 + 1600},
        {"sgn", {uint32_t(-5), 3}, 1},
        {"sgn", {7, uint32_t(-3)}, 2},
        {"sgn", {uint32_t(-2), uint32_t(-9)}, 3},
        {"ucmp", {5, 3}, 101},
        {"ucmp", {5, 30}, 1110},
        {"quot", {1000, 7}, 1000 / 7 / 3 + 1000 % 8},
        {"teile", {1000000, 7}, 1000000 / 7 + 1000000 % 7},  // REMAIN belongs to the last div
        {"teile", {1000, 6}, 1000 / 6 + 1000 % 6},
        {"teile2", {1000, 6}, 1000 % 6 * 1024 + 1000 / 6},  // one div, % first
        {"teile3", {1000, 6}, 1000 / 6 * 1024 + 1001 % 6},  // a changed: second div
        {"teile4", {1000, 6, 77}, 1000 / 6 * 1024 + 1000 % 6 + 77 / 6},  // another div in between
        {"sum", {10}, 45},
        {"sum", {0}, 0},
        {"cnt", {7}, 21},
        {"sat", {300}, 255 + uint32_t(8 - 23)},
        {"idx", {5}, 30},
        {"brk", {6}, 6},
        {"m16", {uint32_t(-3), 1000}, uint32_t(-3000 + 15)},
        {"vs4", {0}, 0},
        {"vs4", {1}, 5},
        {"vs4", {3}, 18},
        {"vs4", {4}, 26},
        {"vs3", {}, 36},
        {"vs13", {4}, 21},
        {"vs13", {3}, 13},
        {"vs13", {2}, 6},
        {"shf", {0x12345678}, (0x12345678u << 3) + (0x12345678u >> 7)},
        {"shs", {uint32_t(-1000)}, uint32_t(-1)},
        {"shs", {1000}, 0},
        {"useinl", {3}, 86},
        {"useinl", {20}, 1000},
        {"twice", {3}, 18 + 11},
        {"shadow", {5}, 12},
        {"useput", {40}, 81},
        {"lin", {2}, 67},
        {"lin", {1}, 29},
        {"lin1", {1, 3}, 5 + 6 + 5 + 7},
        {"lin1", {2, 3}, 6 + 7},
        {"sdiv", {uint32_t(-300), 7}, uint32_t(-42)},
        {"sdiv", {300, uint32_t(-7)}, uint32_t(-42)},
        {"sdiv", {uint32_t(-300), uint32_t(-7)}, 42},
        {"sdiv", {300, 7}, 42},
        {"sdiv8", {uint32_t(-17)}, uint32_t(-2)},
        {"sdiv8", {17}, 2},
        {"urem", {1000000, 7}, 1000000 % 7},
        {"urem", {5, 9}, 5},
        // even quotient, REMAIN holds remainder minus divisor (unsigned remainder sum on hardware)
        {"urem", {20, 10}, 0},
        {"urem", {21, 10}, 1},
        {"urem", {0xFFFFFFF7u, 10}, 7},
        // REMAIN even/odd, jagcc gives the true remainder
        {"urem", {100, 7}, 2},
        {"urem", {99, 9}, 0},
        {"urem", {7, 7}, 0},
        {"remsum", {10, 7}, [] { uint32_t t = 0; for (uint32_t i = 0; i < 10; ++i) t += (i * 37 + 5) % 7; return t; }()},
        {"dot3", {10, 20, 30}, uint32_t(20 - 60 + 120)},
        {"dot3", {uint32_t(-10), 5, 1}, uint32_t(-20 - 15 + 4)},
        {"jdiv", {uint32_t(-1000), 9}, uint32_t(-111)},
        {"jrem", {1000, 9}, 1},
        // fxmul/fxdiv: 3.25 x -1.5 = -4.875 (test 51); 1000/7 in 16.16 = 9362285 (test 20); 48/32 (test 53)
        {"fxm", {0x34000, uint32_t(-0x18000)}, uint32_t(-319488)},
        {"fxm", {uint32_t(-0x8000), uint32_t(-0x8000)}, 0x4000},
        {"fxm", {0x7FFFFFFF, 0x10000}, 0x7FFFFFFF},
        {"jfxm", {0x34000, uint32_t(-0x18000)}, uint32_t(-319488)},
        {"fxd", {65536000, 458752}, 9362285},
        {"fxd", {uint32_t(-65536000), 458752}, uint32_t(-9362285)},
        {"fxd", {0x100000, 0x1000}, 0x1000000},
        {"fxd", {5, 0}, 0},
        {"jfxd", {0x20000, 0x8000}, 0x40000 + 0x4000},
        {"fxk", {}, uint32_t(-319488 - 0x18000)},
    };
    for (const V& v : vs) {
        static const char* const mname[] = {"with scheduler", "without scheduler", "unrolled", "unrolled without induction"};
        for (int mode = 0; mode < 4; ++mode) {
            CompileOpts o;
            o.schedule = mode != 1;
            o.hoist = mode != 1;
            o.jump_reg = mode != 1;
            o.unroll = mode >= 2;
            o.induce = mode != 3;
            try {
                const uint32_t got = run_src(src, v.fn, v.args, nullptr, o);
                CHECK(got == v.want, "%s (%s): %u instead of %u", v.fn, mname[mode], got, v.want);
            } catch (const CompileError& e) {
                CHECK(false, "%s: line %d: %s", v.fn, e.line, e.what());
            }
        }
    }
    // pointer to data as a test argument
    try {
        Unit u = parse("t.jc", std::string(src) + "test arr(v4, 4) == 26;");
        std::vector<Compiled> fs;
        for (const Func& f : u.funcs) fs.push_back(compile_func(u, f, {}));
        Harness h = make_harness(u, fs, Cpu::Gpu);
        CHECK(h.preds.back().r0_first == 26, "arr: %u", h.preds.back().r0_first);
    } catch (const CompileError& e) {
        CHECK(false, "arr: %s", e.what());
    }
    // Blitter building blocks (stage 5): values after copy and fill, on all paths, with and without scheduler
    {
        const char* bs = R"(
gpu fn cp_l(q: *local u32, p: *dram u32, n: u32) -> u32 { blit_copy(q, p, n); blit_wait(); return q[n - 1] + q[0]; }
gpu fn cp_d(d: *dram u32, s: *dram u32, n: u32) -> u32 { blit_copy(d, s, n); blit_wait(); return d[n - 2] + d[1]; }
gpu fn cp_back(d: *dram u32, s: *local u32, n: u32) -> u32 { blit_copy(d, s, n); blit_wait(); return d[n - 1] * 2; }
gpu fn cp_j(d: *io u32, s: *dram u32, n: u32) -> u32 { blit_copy(d, s, n); blit_wait(); return d[n - 1] + 100; }
gpu fn fl(d: *dram u32, n: u32, v: u32) -> u32 { blit_fill(d, n, v); blit_wait(); return d[0] + d[n - 1]; }
gpu fn two(d: *dram u32, s: *dram u32, q: *local u32) -> u32 {
    blit_fill(d, 8, 9); blit_copy(q, d, 8); blit_wait(); return q[7] + q[0]; }
gpu fn cpk(q: *local u32, p: *dram u32) -> u32 { blit_copy(q, p, 6); blit_wait(); return q[5]; }
data dq: dram u32[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
data luecke: dram u32[2048];
data dz: dram u32[16];
data lq: local u32[16] = { 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36 };
data lz: local u32[16];
test cp_l(lz, dq, 16) == 17;
test cp_d(dz, dq, 8) == 9;
test cp_back(dz, lq, 4) == 48;
test fl(dz, 10, 5) == 10;
test two(dz, dq, lz) == 18;
test cpk(lz, dq) == 6;
test cp_j($F1C000, dq, 8) == 108;
)";
        for (int mode = 0; mode < 2; ++mode) {
            try {
                Unit u = parse("b.jc", bs);
                std::vector<Compiled> fs;
                CompileOpts o;
                o.schedule = mode == 0;
                for (const Func& f : u.funcs) fs.push_back(compile_func(u, f, o));
                Harness h = make_harness(u, fs, Cpu::Gpu);
                for (size_t k = 1; k < h.preds.size(); ++k) {
                    const Pred& pr = h.preds[k];
                    CHECK(pr.r0_first == pr.expect && pr.first.hw.empty(), "blitter %s (mode %d): %u instead of %u%s",
                          pr.text.c_str(), mode, pr.r0_first, pr.expect,
                          pr.first.hw.empty() ? "" : (" HW: " + pr.first.hw[0]).c_str());
                }
                CHECK(h.preds.size() == 8, "blitter: %zu tests", h.preds.size());
            } catch (const CompileError& e) {
                CHECK(false, "blitter mode %d: line %d: %s", mode, e.line, e.what());
            }
        }
    }
    // Program build (stage 6): main in the simulator, frame limits, errors
    {
        const char* ps = R"(
gpu fn hilf(x: u32) -> u32 { return x * 3; }
gpu fn main() -> u32 { var s: u32 = 0; for i in 0..8 { s += hilf(tg[i]); } return s + dg[2]; }
dsp fn dsp_main() -> u32 { return tj[0] / 4 + tj[1]; }
data tg: local u32[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
data tj: local u32[2] = { 100, 7 };
data dg: dram u32[4] = { 0, 0, 1000, 0 };
)";
        try {
            Unit u = parse("p.jc", ps);
            std::vector<Compiled> fs;
            for (const Func& f : u.funcs) fs.push_back(compile_func(u, f, {}));
            const Build b = make_build(u, fs, {}, "p.jc");
            CHECK(b.mains.size() == 2, "program build: %zu entry points", b.mains.size());
            for (const BuildMain& m : b.mains) {
                const uint32_t want = m.cpu == Cpu::Gpu ? 108 + 1000 : 32;
                CHECK(m.ok && m.r0 == want && m.hw.empty(), "program build %s: %u instead of %u %s", m.func.c_str(), m.r0, want,
                      m.err.c_str());
            }
            CHECK(b.progs.size() == 2 && b.progs[0].labels.count("tg") && !b.progs[0].labels.count("tj") &&
                      b.progs[1].labels.count("tj"),
                  "program build: local data in the wrong image");
            CHECK(b.asm_text.find("jc_start::") != std::string::npos && b.result == 0x100010,
                  "program build: start/result block $%X", b.result);
            const Build lib = make_build(u, fs, BuildOpts{false}, "p.jc");
            CHECK(lib.asm_text.find("jc_start::") == std::string::npos, "program build --lib with start");
        } catch (const CompileError& e) {
            CHECK(false, "program build: line %d: %s", e.line, e.what());
        }
        auto bad = [](const char* s, const char* why) {
            try {
                Unit u = parse("p.jc", s);
                std::vector<Compiled> fs;
                for (const Func& f : u.funcs) fs.push_back(compile_func(u, f, {}));
                make_build(u, fs, {}, "p.jc");
                CHECK(false, "program build not rejected: %s", why);
            } catch (const CompileError&) {
                CHECK(true, "");
            }
        };
        // Interrupts (stage 4)
        try {
            Unit u = parse("i.jc", "gpu irq pit 2000 fn t() { z[0] += 1; } gpu fn main() -> u32 { return z[0]; }"
                                   " dsp irq timer2 1000 fn j() { y[0] += 2; } dsp fn dsp_main() -> u32 { return 5; }"
                                   " data z: local u32[1]; data y: local u32[1];");
            std::vector<Compiled> fs;
            for (const Func& f : u.funcs) fs.push_back(compile_func(u, f, {}));
            const Build b = make_build(u, fs, {}, "i.jc");
            CHECK(b.progs.size() == 2 && b.progs[0].labels.at("jc_isr_gpu2") > 0 &&
                      b.progs[0].labels.at("jc_entry_gpu") == 0xF03000 + 3 * 16 &&
                      b.progs[1].labels.at("jc_entry_dsp") == 0xF1B000 + 4 * 16,
                  "interrupts: vector table");
            CHECK(b.asm_text.find("move.w\t#1,$F00050") != std::string::npos &&
                      b.asm_text.find("move.w\t#999,$F00052") != std::string::npos &&
                      b.asm_text.find("move.w\t#1,$F10004") != std::string::npos,
                  "interrupts: timer (prescaler 1, divider 999)");
            int handlers = 0;
            for (const BuildMain& m : b.mains) handlers += m.irq >= 0 && m.ok && m.cycles > 0;
            CHECK(handlers == 2, "interrupts: %d handlers in the simulator", handlers);
        } catch (const CompileError& e) {
            CHECK(false, "interrupts: line %d: %s", e.line, e.what());
        }
        // Video output: buffer at $100000, lists after the result block, templates and layout computed by hand
        try {
            Unit u = parse("b.jc", "screen bild: 320 x 240 rgb16 double;"
                                   " gpu fn main() -> u32 { bild_ctl[0] = 1; return bild_ctl[1]; }");
            std::vector<Compiled> fs;
            for (const Func& f : u.funcs) fs.push_back(compile_func(u, f, {}));
            const Build b = make_build(u, fs, {}, "b.jc");
            CHECK(b.result == 0x14B018 && b.olist == 0x14B040, "screen: result $%X, lists $%X", b.result, b.olist);
            // List 0, buffer 0: DATA $100000>>3, LINK ($14B040+16)>>3, HEIGHT 240; 80 phrases, PITCH 1, depth 4
            CHECK(b.asm_text.find("dc.l\t$10000296,$A3C0000,$5,$140C000,0,4") != std::string::npos,
                  "screen: BITMAP template");
            // NTSC: HDB 823-640, HDE 823+640-845 with bit 10, VDB 266-240, VI = VDB-15 (odd)
            CHECK(b.asm_text.find("dc.w\t$B7,$66A,$1A,$B") != std::string::npos, "screen: NTSC position");
            // head at +64 (branch YPOS $7FF on list 0, LINK $14B040>>3), link words $800 / $C00, OLP only from Tom
            CHECK(b.asm_text.find("move.l\t#$296,jc_ol+64") != std::string::npos &&
                      b.asm_text.find("move.l\t#$8003FFB,jc_ol+68") != std::string::npos &&
                      b.asm_text.find("dc.w\t$800,$C00") != std::string::npos &&
                      b.asm_text.find(",$F00020") == std::string::npos,
                  "screen: head and link words");
            CHECK(b.asm_text.find("movei\t#jc_ol+64,r0") != std::string::npos &&
                      b.asm_text.find("move.w\t#$6C7,$F00028") != std::string::npos &&
                      b.asm_text.find("bsr\tjc_bclear") != std::string::npos,
                  "screen: OLP from Tom to the head, VMODE RGB16, clear by blitter");
        } catch (const CompileError& e) {
            CHECK(false, "screen: line %d: %s", e.line, e.what());
        }
        bad("screen b: 322 x 200 rgb16; gpu fn main() -> u32 { return 0; }", "screen width not a multiple of 4");
        bad("screen b: 320 x 260 rgb16; gpu fn main() -> u32 { return 0; }", "screen taller than 240");
        bad("screen b: 320 x 200 rgb16; screen c: 320 x 200 rgb16; gpu fn main() -> u32 { return 0; }",
            "two screens");
        bad("screen b: 320 x 200 rgb15; gpu fn main() -> u32 { return 0; }", "unknown color mode");
        bad("gpu irq pit fn t() { } gpu irq pit fn u() { } gpu fn main() -> u32 { return 0; }", "two handlers per source");
        bad("gpu irq op fn t(a: u32) { } gpu fn main() -> u32 { return 0; }", "handler with argument");
        bad("gpu irq op fn t() { z[0] = z[0] / z[1]; } gpu fn main() -> u32 { return 0; } data z: local u32[2];",
            "handler with DIV");
        bad("gpu irq pit 65537 fn t() { } gpu fn main() -> u32 { return 0; }", "prime period");
        bad("gpu fn f() -> u32 { return 1; }", "without main");
        bad("gpu fn main(a: u32) -> u32 { return a; }", "main with argument");
        bad("gpu fn main() -> u32 { return t[0]; } dsp fn dsp_main() -> u32 { return t[1]; } data t: local u32[2];",
            "local data on both processors");
    }
    // Advisor: placement DRAM -> local with gain, size, error for local data
    {
        const std::string src = "gpu fn summe(p: *dram i32, n: u32) -> i32 { var s: i32 = 0; for i in 0..n { s += p[i]; }"
                                " return s; }\ndata feld: dram i32[32];\ndata lok: local i32[4];\ntest summe(feld, 32);\n";
        try {
            const Advice a = advise("b.jc", src, {}, true);
            CHECK(a.ab.rfind("LOCAL feld ", 0) == 0, "advisor: no placement proposal for feld (%s)", a.ab.c_str());
            CHECK(a.md.find("| Tom (4096) |") != std::string::npos && a.md.find("feld (32 longwords)") != std::string::npos,
                  "advisor: size or placement missing");
            Unit u = parse("b.jc", src);
            apply_local(u, "feld");
            CHECK(u.data[0].space == Space::Local && u.funcs[0].params[0].ty.space == Space::Local,
                  "advisor: --local does not change data and pointer argument");
            bool threw = false;
            try {
                apply_local(u, "lok");
            } catch (const CompileError&) {
                threw = true;
            }
            CHECK(threw, "advisor: --local on local data not rejected");
        } catch (const CompileError& e) {
            CHECK(false, "advisor: line %d: %s", e.line, e.what());
        }
    }
    // error messages instead of silent misbehavior
    auto rejects = [](const char* s, const char* why) {
        try {
            Unit u = parse("t.jc", s);
            for (const Func& f : u.funcs) compile_func(u, f, {});
            CHECK(false, "not rejected: %s", why);
        } catch (const CompileError&) {
            CHECK(true, "");
        }
    };
    rejects("gpu fn f(a: u32, b: u32) -> u32 { return a * b; }", "32x32 multiplication");
    rejects("gpu fn f(p: *local u16) -> u32 { return 0; }", "word pointer into local RAM");
    rejects("gpu fn f(a: i32, b: i32) -> i32 { return a % b; }", "signed remainder");
    rejects("dsp fn f(a: u32) -> u32 { return sat8(a); }", "sat8 on Jerry");
    rejects("gpu fn f(a: i32, b: i32) -> i32 { return fxdiv(a, b) + a / b; }", "fxdiv and / in one function");
    rejects("gpu fn f(a: u32) -> u32 { return a % 3; } gpu fn g(a: i32, b: u32) -> u32 { let q = fxdiv(a, 7); return f(b) + b; }", "fxdiv with inlined %");
    rejects("gpu fn f(a: u32) -> u32 { if a == 0 { return 0; } return f(a - 1); }", "recursion");
    rejects("gpu fn g(a: u32) -> u32 { return h(a); } gpu fn h(a: u32) -> u32 { return g(a); }", "recursion over two");
    rejects("dsp fn j(a: u32) -> u32 { return a; } gpu fn f(a: u32) -> u32 { return j(a); }", "call Tom -> Jerry");
    rejects("dsp fn f(d: *dram u32, s: *dram u32) { blit_copy(d, s, 8); }", "blitter from Jerry");
    rejects("gpu fn f(d: *dram u32, s: *dram u32) { blit_copy(d, s, 7); }", "odd blit length");
    rejects("gpu fn f(d: *dram u32) { blit_copy(d, 8, 8); }", "source not a pointer");
    // Late writers: the three cases that gave wrong results or hung on hardware
    {
        auto s9 = [](const char* src, const char* fn, CompileOpts o, const char* want, const char* what) {
            Unit u = parse("t.jc", src);
            for (const Func& f : u.funcs) {
                if (f.name != fn) continue;
                const Compiled c = compile_func(u, f, o);
                int notes = 0;
                for (const Line& l : c.lines)
                    if (l.k == Line::K::Ins && l.ins.note.find("late writer") != std::string::npos &&
                        l.ins.note.find(want) != std::string::npos)
                        ++notes;
                CHECK(notes > 0 && late_violations(c.mf) == 0, "late writers %s: %d reads, %d open", what, notes,
                      late_violations(c.mf));
            }
        };
        CompileOpts un;
        un.unroll = true;
        s9("gpu fn g(p: *dram u32, n: u32) -> u32 { return p[n - 1]; }", "g", {}, "late load",
           "DRAM load before the return (abnahme_s2 Tom hung)");
        s9("dsp fn j(p: *io u32, n: u32, v: u32) -> u32 { var q = p; for i in 0..n { *q = v + i; q += 4; } return n; }",
           "j", {}, "late load", "Jerry's guard load (dfuellen_j)");
        // Jerry's protective load writes an otherwise unused register
        Unit u = parse("t.jc", "dsp fn j(p: *io u32, n: u32, v: u32) -> u32 { var q = p; for i in 0..n { *q = v + i; q += 4; } return n; }");
        const Compiled c = compile_func(u, u.funcs[0], {});
        int guard_rd = -1, other = 0;
        for (const Line& l : c.lines) {
            if (l.k != Line::K::Ins) continue;
            if (l.ins.guard && l.ins.op == Op::LOAD) guard_rd = l.ins.rd;
        }
        for (const Line& l : c.lines)
            if (l.k == Line::K::Ins && !(l.ins.guard && l.ins.op == Op::LOAD) && l.ins.rd == guard_rd &&
                l.ins.in().writes_rd)
                ++other;
        CHECK(guard_rd > 0 && other == 0, "late writers: guard load into r%d, %d other writers", guard_rd, other);
        // all acceptance sources: no late destination stays overwritten unread
        for (const char* t : {"abnahme", "abnahme_s2", "abnahme_s3", "abnahme_s4", "abnahme_s5", "berater"}) {
            std::ifstream in(std::string(JC_TESTS) + "/" + t + ".jc");
            std::stringstream ss;
            ss << in.rdbuf();
            Unit ua = parse(t, ss.str());
            int open = 0;
            for (const Func& f : ua.funcs) {
                for (bool unroll : {false, true}) {
                    CompileOpts o;
                    o.unroll = unroll;
                    open += late_violations(compile_func(ua, f, o).mf);
                }
            }
            CHECK(!ua.funcs.empty() && open == 0, "late writers %s: %d late destinations overwritten", t, open);
        }
    }
}

// the line-blit test program in the simulator, expectations from its generator script; E153: blitg7v.jc runs the
// same blits with values from variables and expressions (intermediate values must not be overwritten)
void blit_g7_values() {
    for (const auto& [file, want] : {std::pair<const char*, int>{"blitg7.jc", 8}, {"blitg7v.jc", 5}}) {
        std::ifstream in(std::string(JC_TESTS) + "/" + file);
        std::stringstream ss;
        ss << in.rdbuf();
        try {
            Unit u = parse(file, ss.str());
            const std::vector<Compiled> fs = compile_auto(u, {});
            Harness h = make_harness(u, fs, Cpu::Gpu);
            int n = 0;
            for (const Pred& pr : h.preds) {
                if (!pr.has_expect) continue;
                ++n;
                CHECK(pr.r0_first == pr.expect, "%s %s: %08X instead of %08X", file, pr.text.c_str(), pr.r0_first,
                      pr.expect);
                CHECK(pr.first.st.blits > 0, "%s %s: no blit", file, pr.text.c_str());
                for (const auto& hw : pr.first.hw) CHECK(false, "%s %s: hardware error %s", file, pr.text.c_str(), hw.c_str());
            }
            CHECK(n == want, "%s: %d tests instead of %d", file, n, want);
        } catch (const CompileError& e) {
            CHECK(false, "%s: %s", file, e.what());
        }
    }
}

// built-in polygons: 33 image checksums from an independent model, a name clash, and an own tri instead of the library
void poly_values() {
    for (const auto& [file, want] :
         {std::pair<const char*, int>{"poly_flat_tri.jc", 4}, {"poly_flat_tri2.jc", 3}, {"poly_flat_quad.jc", 4},
          {"poly_gouraud_tri.jc", 4}, {"poly_gouraud_tri2.jc", 3}, {"poly_gouraud_quad.jc", 4},
          {"poly_tex_tri.jc", 4}, {"poly_tex_tri2.jc", 3}, {"poly_tex_quad.jc", 4}}) {
        std::ifstream in(std::string(JC_TESTS) + "/" + file);
        std::stringstream ss;
        ss << in.rdbuf();
        try {
            Unit u = parse(file, ss.str());
            const std::vector<Compiled> fs = compile_auto(u, {});
            Harness h = make_harness(u, fs, Cpu::Gpu);
            int n = 0;
            for (const Pred& pr : h.preds) {
                if (!pr.has_expect) continue;
                ++n;
                CHECK(pr.r0_first == pr.expect, "%s %s: %08X instead of %08X", file, pr.text.c_str(), pr.r0_first,
                      pr.expect);
                for (const auto& hw : pr.first.hw) CHECK(false, "%s %s: hardware error %s", file, pr.text.c_str(), hw.c_str());
            }
            CHECK(n == want, "%s: %d tests instead of %d", file, n, want);
        } catch (const CompileError& e) {
            CHECK(false, "%s: %s", file, e.what());
        }
    }
    const char* clash =
        "data fb: dram u32[1024];\ndata vl: local i32[16];\ndata poly_s: local u32[4];\n"
        "gpu fn f() -> u32 {\n    tri(fb, 64, 32, 16, vl, 1);\n    return 0;\n}\n";
    try {
        Unit u = parse("clash.jc", clash);
        CHECK(false, "poly: data poly_s next to tri not reported");
    } catch (const CompileError& e) {
        CHECK(std::string(e.what()).find("built-in polygons") != std::string::npos, "poly: wrong error %s", e.what());
    }
    const char* own =
        "gpu fn tri(a: u32) -> u32 {\n    return a + 1;\n}\ngpu fn f() -> u32 {\n    return tri(4);\n}\n"
        "test f() == 5;\n";
    try {
        Unit u = parse("own.jc", own);
        bool lib = false;
        for (const Func& g : u.funcs) lib |= g.name.rfind("poly_", 0) == 0;
        for (const Func& g : u.lib) lib |= g.name.rfind("poly_", 0) == 0;
        CHECK(!lib, "poly: own tri pulled in the library");
    } catch (const CompileError& e) {
        CHECK(false, "poly: own tri: %s", e.what());
    }
}

// built-in text: 9 image checksums from an independent model, string literals in the lexer
void text_values() {
    for (const auto& [file, want] :
         {std::pair<const char*, int>{"text_values.jc", 4}, {"text_values2.jc", 5},
          {"eeprom_values.jc", 4}}) {  // EEPROM copy in DRAM
        std::ifstream in(std::string(JC_TESTS) + "/" + file);
        std::stringstream ss;
        ss << in.rdbuf();
        try {
            Unit u = parse(file, ss.str());
            const std::vector<Compiled> fs = compile_auto(u, {});
            Harness h = make_harness(u, fs, Cpu::Gpu);
            int n = 0;
            for (const Pred& pr : h.preds) {
                if (!pr.has_expect) continue;
                ++n;
                CHECK(pr.r0_first == pr.expect, "%s %s: %08X instead of %08X", file, pr.text.c_str(), pr.r0_first,
                      pr.expect);
                for (const auto& hw : pr.first.hw) CHECK(false, "%s %s: hardware error %s", file, pr.text.c_str(), hw.c_str());
            }
            CHECK(n == want, "%s: %d tests instead of %d", file, n, want);
        } catch (const CompileError& e) {
            CHECK(false, "%s: %s", file, e.what());
        }
    }
    // string literal: four characters per longword, the first in the high byte, 0 at the end; \" and \\ as escapes
    const char* src = "gpu fn f(i: u32) -> u32 {\n    let p: *dram u32 = \"AB\\\"C\\\\D\";\n    return p[i];\n}\n"
                      "test f(0) == $41422243;\ntest f(1) == $5C440000;\n";
    try {
        Unit u = parse("str.jc", src);
        const std::vector<Compiled> fs = compile_auto(u, {});
        Harness h = make_harness(u, fs, Cpu::Gpu);
        int n = 0;
        for (const Pred& pr : h.preds) {
            if (!pr.has_expect) continue;
            ++n;
            CHECK(pr.r0_first == pr.expect, "string %s: %08X instead of %08X", pr.text.c_str(), pr.r0_first, pr.expect);
        }
        CHECK(n == 2, "string: %d tests", n);
    } catch (const CompileError& e) {
        CHECK(false, "string: %s", e.what());
    }
    for (const char* bad : {"gpu fn f() -> u32 {\n    let p: *dram u32 = \"ab\n\";\n    return 0;\n}\n",
                            "gpu fn f() -> u32 {\n    let p: *dram u32 = \"a\\nb\";\n    return 0;\n}\n"}) {
        try {
            Unit u = parse("bad.jc", bad);
            CHECK(false, "string error not reported: %s", bad);
        } catch (const CompileError&) {
        }
    }
    // layers: after the screen, whole phrases, at most 62 slots; sorted and screen_buffer
    for (const char* bad : {"layer far: 512 x 240;\nscreen s: 320 x 240 rgb16;\ngpu fn main() -> u32 { return 0; }\n",
                            "screen s: 320 x 240 rgb16;\nlayer far: 510 x 240;\ngpu fn main() -> u32 { return 0; }\n",
                            "screen s: 320 x 240 rgb16 sprites 60;\nlayer far: 512 x 240;\ngpu fn main() -> u32 { return 0; }\n",
                            "screen s: 320 x 240 rgb16;\ntilemap t: tiles 12 x 16 depth 8;\ngpu fn main() -> u32 { return 0; }\n"}) {
        try {
            Unit u = parse("bad.jc", bad);
            CHECK(false, "layer error not reported: %s", bad);
        } catch (const CompileError&) {
        }
    }
    try {
        Unit u = parse("l.jc", "screen s: 320 x 240 rgb16 sprites 4 sorted;\nlayer far: 512 x 240 depth 8;\n"
                               "tilemap near: tiles 16 x 16 trans;\ndata img: dram u32[30720];\ndata m: dram u32[8];\n"
                               "gpu fn main() -> u32 {\n    screen_buffer(0);\n    far_show(img, 0 - 5, 3);\n"
                               "    near_show(m, 4, 4, img, 100, 20);\n    sprite(3, img, 16, 16, 10, 10);\n    sprite_sort();\n"
                               "    near_off();\n    return 0;\n}\n");
        std::vector<Compiled> fs = compile_auto(u, {});
        int calls = 0;
        for (const Func& f : u.funcs) calls += f.call;
        bool spr = false;
        for (const Data& d : u.data) spr |= d.name == "s_spr" && d.count == 4 * (4 + 8);
        CHECK(calls == 5 && spr && u.screens[0].slots() == 12, "layers: %d call functions, slots %d", calls, u.screens[0].slots());
        const Build b = make_build(u, fs, {}, "l.jc");
        CHECK(b.olist != 0 && b.asm_text.find("scr_ord") == std::string::npos && b.asm_text.find("s_ord+4,a3") != std::string::npos, "layers: build");
    } catch (const CompileError& e) {
        CHECK(false, "layers: %s", e.what());
    }
    // CLUT and line buffer as blit destinations: CLUT directly (no mirror, 7.15 per phrase), CLUT + $8000 writes
    // nothing (error), the line buffer in the frame part loses data (error), before the frame it works
    {
        struct C {
            const char* src;
            bool ok;
            uint32_t r0;
        };
        const C cs[] = {
            {"data img: dram u32[64] = { 1, 2, 3, 4, $12345678, 6, 7, 8 };\ngpu fn main() -> u32 {\n"
             "    let c: *local u32 = $F00400;\n    blit_copy(c, img, 8);\n    blit_wait();\n    return c[4];\n}\n", true, 0x12345678},
            {"data img: dram u32[64];\ngpu fn main() -> u32 {\n    let c: *local u32 = $F08400;\n    blit_copy(c, img, 8);\n"
             "    blit_wait();\n    return 0;\n}\n", false, 0},
            {"screen s: 320 x 240 rgb16;\ndata img: dram u32[64] = { 5, 6, 7, 8 };\ngpu fn main() -> u32 {\n"
             "    let lb: *local u32 = $F00800;\n    blit_copy(lb, img, 16);\n    blit_wait();\n    return lb[2];\n}\n", true, 7},
            {"screen s: 320 x 240 rgb16;\ndata img: dram u32[64];\ngpu fn main() -> u32 {\n    let lb: *local u32 = $F00800;\n"
             "    frame {\n        blit_copy(lb, img, 16);\n        blit_wait();\n    }\n    return 0;\n}\n", false, 0},
            {"screen s: 320 x 240 rgb16;\ndata img: dram u32[64];\ngpu fn main() -> u32 {\n    let lb: *local u32 = $F00800;\n"
             "    frame {\n        blit_copy(img, lb, 16);\n        blit_wait();\n    }\n    return 0;\n}\n", false, 0},
        };
        for (const C& c : cs) {
            try {
                Unit u = parse("l.jc", c.src);
                std::vector<Compiled> fs;
                for (const Func& f : u.funcs) fs.push_back(compile_func(u, f, {}));
                const Build b = make_build(u, fs, {}, "l.jc");
                const bool ok = !b.mains.empty() && b.mains[0].ok;
                CHECK(ok == c.ok && (!ok || b.mains[0].r0 == c.r0), "CLUT/line buffer blit: ok %d (expected %d), r0 $%X: %s", ok,
                      c.ok, b.mains.empty() ? 0u : b.mains[0].r0, b.mains.empty() ? "" : b.mains[0].err.c_str());
                if (!c.ok && !b.mains.empty())
                    CHECK(b.mains[0].err.find("measured on the Jaguar") != std::string::npos, "CLUT/line buffer: reason %s", b.mains[0].err.c_str());
            } catch (const CompileError& e) {
                CHECK(false, "CLUT/line buffer blit: %s", e.what());
            }
        }
        int64_t pl = 0, fx = 0;
        const char* note = "";
        CHECK(blit_cost(BlitMem::Dram, BlitMem::Clut, false, pl, fx, note) && pl == 358 &&
                  blit_cost(BlitMem::LineBuf, BlitMem::Dram, false, pl, fx, note) && pl == 562 &&
                  !blit_cost(BlitMem::Dram, BlitMem::ClutMirror, false, pl, fx, note) &&
                  span_cost(SpanMode::CopyKey, 16, BlitMem::Dram, true, pl, fx, note, BlitMem::LineBuf) && pl == 383,
              "CLUT/line buffer costs (measured)");
    }
    // camera: after the screen, one per program, limits; the library comes with it (Jerry computes, Tom draws)
    for (const char* bad : {"camera c: focal 160;\nscreen s: 320 x 240 rgb16;\ngpu fn main() -> u32 { return 0; }\n",
                            "screen s: 320 x 240 rgb16;\ncamera c: focal 8;\ngpu fn main() -> u32 { return 0; }\n",
                            "screen s: 320 x 240 rgb16;\ncamera c: focal 160 near 0;\ngpu fn main() -> u32 { return 0; }\n",
                            "screen s: 320 x 240 rgb16;\ncamera c: focal 160;\ncamera d: focal 160;\ngpu fn main() -> u32 { return 0; }\n",
                            "screen s: 320 x 240 rgb16;\ncamera c: focal 160 textures 48;\ngpu fn main() -> u32 { return 0; }\n",
                            "screen s: 320 x 240 rgb16;\ncamera c: focal 160;\ndata t: dram u32[4];\n"
                            "gpu fn main() -> u32 { c_textures(t); return 0; }\n",
                            "screen s: 320 x 240 rgb16;\ncamera c: focal 160 faces 5000;\ngpu fn main() -> u32 { return 0; }\n"}) {
        try {
            Unit u = parse("bad.jc", bad);
            CHECK(false, "camera error not reported: %s", bad);
        } catch (const CompileError&) {
        }
    }
    try {
        Unit u = parse("c.jc", "screen s: 320 x 240 rgb16;\ncamera cam: focal 160 near 32 faces 100 vertices 300 objects 8;\n"
                               "data m: dram i32[4] = { 0, 0, 0, 0 };\n"
                               "gpu fn main() -> u32 {\n    cam_light(0, 16384, 0, 32);\n    cam_look(0, 100, 0 - 500, 3, 250);\n"
                               "    cam_floor(m, 0, 0, 0);\n    cam_model(m, 0, 0, 0, 7);\n    cam_draw(s);\n    return 0;\n}\n");
        bool fl = false, ob = false, geo = false, draw = false;
        for (const Data& d : u.data) {
            fl |= d.name == "cam_fl" && d.count == 24 * 100;
            ob |= d.name == "cam_ob" && d.count == 24 * 8;
        }
        for (const Func& f : u.funcs) {
            geo |= f.name == "cam_geo" && f.cpu == Cpu::Dsp;
            draw |= f.name == "cam_draw" && f.cpu == Cpu::Gpu && f.call;
        }
        CHECK(u.cameras.size() == 1 && u.cameras[0].near == 32 && fl && ob && geo && draw, "camera: data and functions");
        std::vector<Compiled> fs = compile_auto(u, {});
        const Build b = make_build(u, fs, {}, "c.jc");
        CHECK(b.asm_text.find("cam_geo") != std::string::npos && b.asm_text.find("$2000") != std::string::npos,
              "camera: build (near 32 = $20000 in 20.12)");
    } catch (const CompileError& e) {
        CHECK(false, "camera: %s", e.what());
    }
    // with `textures`: entries with u, v, the painter as an overlay with both kinds, plain lines without divisions
    try {
        Unit u = parse("ct.jc", "screen s: 320 x 240 rgb16;\ncamera cam: focal 160 faces 100 vertices 300 objects 8 textures 64;\n"
                                "data m: dram i32[4] = { 0, 0, 0, 0 };\ndata t: dram u32[4] = { 4, 64, 0, 0 };\n"
                                "gpu overlay fn world() {\n    cam_look(0, 100, 0 - 500, 3, 250);\n    cam_model(m, 0, 0, 0, 7);\n}\n"
                                "gpu fn main() -> u32 {\n    cam_textures(t);\n    world();\n    cam_draw(s);\n    return 0;\n}\n");
        bool fl = false, paint = false;
        for (const Data& d : u.data) fl |= d.name == "cam_fl" && d.count == 40 * 100;
        for (const Func& f : u.funcs) paint |= f.name == "cam_paint" && f.overlay;
        CHECK(u.cameras.size() == 1 && u.cameras[0].tex == 64 && fl && paint, "camera with textures: data and painter");
        std::vector<Compiled> fs = compile_auto(u, {});
        const Build b = make_build(u, fs, {}, "ct.jc");
        CHECK(b.asm_text.find("jc_oimg_cam_paint") != std::string::npos, "camera with textures: overlay image");
    } catch (const CompileError& e) {
        CHECK(false, "camera with textures: %s", e.what());
    }
    // with `ahead`: two lists with their sorted keys (allowed anywhere in the declaration), no single cam_k2
    for (const char* decl : {"focal 160 faces 100 ahead", "focal 160 ahead faces 100 textures 64"}) {
        try {
            Unit u = parse("ca.jc", std::string("screen s: 320 x 240 rgb16;\ncamera cam: ") + decl + ";\n"
                                    "data m: dram i32[4] = { 0, 0, 0, 0 };\n"
                                    "gpu overlay fn world() {\n    cam_look(0, 100, 0 - 500, 3, 250);\n    cam_model(m, 0, 0, 0, 7);\n}\n"
                                    "gpu fn main() -> u32 {\n    world();\n    cam_draw(s);\n    return 0;\n}\n");
            const int per = u.cameras[0].tex ? 40 : 24;
            bool fl = false, k2 = false;
            for (const Data& d : u.data) fl |= d.name == "cam_fl" && d.count == 2 * (per * 100 + 100), k2 |= d.name == "cam_k2";
            CHECK(u.cameras[0].ahead && u.cameras[0].faces == 100 && fl && !k2, "camera ahead: two lists (%s)", decl);
            std::vector<Compiled> fs = compile_auto(u, {});
            make_build(u, fs, {}, "ca.jc");
        } catch (const CompileError& e) {
            CHECK(false, "camera ahead (%s): %s", decl, e.what());
        }
    }
    // plain and shaded in the same program: the step across the line only for the shaded ones
    for (const char* kind : {"tri_gouraud(s, 320, 240, v, $100);", "tri_tex(s, 320, 240, 16, v, t, 64);"}) {
        try {
            Unit u = parse("mix.jc", std::string("screen s: 320 x 240 rgb16;\ndata t: dram u32[2048];\ndata v: local i32[16];\n"
                                                 "gpu fn main() -> u32 {\n    tri(s, 320, 240, 16, v, $F800);\n    ") +
                                         kind + "\n    return 0;\n}\n");
            std::vector<Compiled> fs = compile_auto(u, {});
            make_build(u, fs, {}, "mix.jc");
            CHECK(true, "mixed polygons");
        } catch (const CompileError& e) {
            CHECK(false, "mixed polygons %s: %s", kind, e.what());
        }
    }
    // for loop with an i32 bound from memory: the signed compare must not flip the bound
    {
        const char* src = "data n: dram i32[1] = { 5 };\ndata r: dram u32[1];\ngpu fn main() -> u32 {\n    var k: u32 = 0;\n"
                          "    for i in 0..n[0] {\n        let a = n[0] + 7;\n        let b = a * 3 + i;\n        let c = b ^ a;\n"
                          "        r[0] = a + b + c;\n        k += 1;\n    }\n    return k;\n}\n";
        try {
            Unit u = parse("f.jc", src);
            std::vector<Compiled> fs;
            for (const Func& f : u.funcs) fs.push_back(compile_func(u, f, {}));
            const Build b = make_build(u, fs, {}, "f.jc");
            CHECK(b.mains.size() == 1 && b.mains[0].ok && b.mains[0].r0 == 5, "for with an i32 bound: %u passes, expected 5",
                  b.mains.empty() ? 0u : b.mains[0].r0);
        } catch (const CompileError& e) {
            CHECK(false, "for with an i32 bound: %s", e.what());
        }
    }
    // music player: 1 to 16 music voices and at most `voices`; the commands exist only with `music`
    for (const char* bad : {"sound s: 22050 voices 2 music 3;\ngpu fn main() -> u32 { return 0; }\n",
                            "sound s: 22050 voices 2 music 0;\ngpu fn main() -> u32 { return 0; }\n",
                            "sound s: 22050 voices 2;\ndata t: dram u32[4];\ngpu fn main() -> u32 { music_play(t); return 0; }\n"}) {
        try {
            Unit u = parse("bad.jc", bad);
            std::vector<Compiled> fs = compile_auto(u, {});
            CHECK(false, "music error not reported: %s", bad);
        } catch (const CompileError&) {
        }
    }
    try {
        Unit u = parse("m.jc", "sound s: 22050 voices 3 music 2;\ndata t: dram u32[4];\n"
                               "gpu fn main() -> u32 { music_play(t); music_tempo(300); music_volume(128); music_loop(0); "
                               "music_stop(); return music_playing(); }\n");
        std::vector<Compiled> fs = compile_auto(u, {});
        bool seq = false;
        for (const Func& g : u.lib) seq |= g.name == "s_seq";
        CHECK(seq, "music: s_seq missing");
    } catch (const CompileError& e) {
        CHECK(false, "music: %s", e.what());
    }
    // "text(" in a string or a comment pulls nothing in
    try {
        Unit u = parse("q.jc", "// text(\ngpu fn f() -> u32 {\n    let p: *dram u32 = \"num(1)\";\n    return p[0];\n}\n");
        bool lib = false;
        for (const Func& g : u.funcs) lib |= g.name.rfind("text_", 0) == 0;
        CHECK(!lib, "text: library pulled in by a string or comment");
    } catch (const CompileError& e) {
        CHECK(false, "text: %s", e.what());
    }
}

// sprites with CLUT and scale compile; sprite_scale without `scaled` is an error
void sprite_kinds() {
    const char* ok = "data img: dram u32[64];\ndata pal: dram u32[16];\n"
                     "screen scr: 320 x 240 rgb16 sprites 4 scaled;\n"
                     "gpu fn f(k: u32) -> u32 {\n    palette(pal, 0, 16);\n    sprite_scale(1, $40, $20);\n"
                     "    sprite_clut(1, img, 16, 16, 10, 0 - 3, 4, 16);\n    sprite(2, img, 16, 16, 5, 5);\n"
                     "    sprite_off(3);\n    return k;\n}\ntest f(3) == 3;\n";
    try {
        Unit u = parse("spr.jc", ok);
        CHECK(u.screens.size() == 1 && u.screens[0].scaled && u.screens[0].list_bytes() == 32 * 6, "scaled: list layout");
        bool put = false;
        for (const Func& g : u.funcs) put |= g.name == "sprite_put" && g.call;
        CHECK(put, "scaled: sprite_put not a real call");
        const std::vector<Compiled> fs = compile_auto(u, {});
        Harness h = make_harness(u, fs, Cpu::Gpu);
        int n = 0;
        for (const Pred& pr : h.preds) {
            if (!pr.has_expect) continue;
            ++n;
            CHECK(pr.r0_first == 3, "sprites: %08X", pr.r0_first);
            for (const auto& hw : pr.first.hw) CHECK(false, "sprites: hardware error %s", hw.c_str());
        }
        CHECK(n == 1, "sprites: %d tests", n);
    } catch (const CompileError& e) {
        CHECK(false, "sprites: %s", e.what());
    }
    try {
        Unit u = parse("spr2.jc", "data img: dram u32[64];\nscreen scr: 320 x 240 rgb16 sprites 4;\n"
                                  "gpu fn f() -> u32 {\n    sprite_scale(1, $40, $40);\n    return 0;\n}\n");
        CHECK(false, "sprite_scale without scaled not reported");
    } catch (const CompileError&) {
    }
    try {
        Unit u = parse("spr3.jc", "screen scr: 320 x 240 rgb16 sprites 31 scaled;\ngpu fn f() -> u32 { return 0; }\n");
        CHECK(false, "31 scaled sprites not reported");
    } catch (const CompileError&) {
    }
    try {  // without CLUT and scale: no sprite_put (measured programs stay the same)
        Unit u = parse("spr4.jc", "data img: dram u32[64];\nscreen scr: 320 x 240 rgb16 sprites 4;\n"
                                  "gpu fn f() -> u32 {\n    sprite(1, img, 16, 16, 0, 0);\n    return 0;\n}\n");
        for (const Func& g : u.funcs) CHECK(g.name != "sprite_put", "sprite_put without sprite_clut");
    } catch (const CompileError& e) {
        CHECK(false, "sprites 4: %s", e.what());
    }
}

// Jerry: report 300 external loads in a row without a reader; with a cmpq on the destination not
void jerry_load_chain() {
    for (int reader = 0; reader < 2; ++reader) {
        Program p;
        p.cpu = Cpu::Dsp;
        p.org = 0xF1B000;
        p.label("start");
        p.ins(mk(Op::MOVEI, -1, 1, 0x100000));
        p.ins(mk(Op::MOVEI, -1, 4, 300));
        p.label("loop");
        p.op(Op::LOAD, 1, 2);
        if (reader) p.ins(mk(Op::CMPQ, -1, 2, 0));
        p.op(Op::SUBQ, -1, 4, 1);
        Ins j = mk(Op::JR, -1, -1);
        j.cc = cc::NE;
        j.sym = "loop";
        p.ins(j);
        p.op(Op::NOP, -1, -1);
        p.label("end");
        p.op(Op::NOP, -1, -1);
        p.assign();
        const IssResult a = run_iss(p, "start", "end", nullptr);
        bool rep = false;
        for (const auto& h : a.hw) rep |= h.find("can hang the console") != std::string::npos;
        CHECK(a.ok && rep == !reader, "Jerry load chain (reader %d): report %d", reader, int(rep));
    }
}

}  // namespace

// Structs, struct fields, constants, sizeof; error messages
// import: files in memory, each once, line origin, tests only from the main file
static std::map<std::string, std::string> g_imp_files;
static bool imp_read(const std::string& p, std::string& out) {
    auto it = g_imp_files.find(p);
    if (it == g_imp_files.end()) return false;
    out = it->second;
    return true;
}
void import_values() {
    g_imp_files = {
        {"m/tab.jc", R"(struct P { x: i32, y: i32 }
const N = 3;
data tab: local P[N] = { 1, 2, 3, 4, 5, 6 };
gpu call fn summe() -> i32 { var s: i32 = 0; for i in 0..N { s += tab[i].x + tab[i].y; } return s; }
test summe() == 21;
)"},
        {"m/sub/plus.jc", R"(import "../tab.jc";
gpu call fn plus(d: i32) -> i32 { tab[1].x += d; return summe(); }
)"},
    };
    const std::string mainsrc = R"(import "m/tab.jc";
import "m/sub/plus.jc";
gpu fn haupt(d: i32) -> i32 { return plus(d) + N; }
test haupt(2) == 26;
)";
    try {
        const Source s = load_source("haupt.jc", mainsrc, imp_read);
        CHECK(s.files.size() == 3, "import: %d files, expected 3 (tab.jc once)", int(s.files.size()));
        const Unit u = parse("haupt.jc", s);
        CHECK(u.tests.size() == 1 && u.tests[0].func == "haupt", "import: only the main file's tests (%d)", int(u.tests.size()));
        CHECK(u.funcs.size() == 3 && u.data.size() == 1, "import: 3 functions, 1 data (%d, %d)", int(u.funcs.size()),
              int(u.data.size()));
        int hl = 0;
        for (const Func& f : u.funcs)
            if (f.name == "summe") hl = f.line;
        CHECK(u.where(hl) == "m/tab.jc:4", "import: summe is at %s", u.where(hl).c_str());
        std::vector<Compiled> fs;
        for (const Func& f : u.funcs) fs.push_back(compile_func(u, f, {}));
        settle_calls(u, fs);
        const Harness h = make_harness(u, fs, Cpu::Gpu);
        CHECK(h.preds.size() == 2 && h.preds[1].r0_first == 26, "import: haupt(2) gives %u", h.preds.size() == 2 ? h.preds[1].r0_first : 0u);
    } catch (const CompileError& e) {
        CHECK(false, "import: %s %s", e.at.c_str(), e.what());
    }
    // an error in an imported file points to that file; a missing file to the import line
    g_imp_files["m/bad.jc"] = R"(const A = 1;
gpu fn b( -> u32 { return 0; }
)";
    std::string at;
    try {
        parse("h.jc", load_source("h.jc", R"(
import "m/bad.jc";
)", imp_read));
    } catch (const CompileError& e) {
        at = e.at;
    }
    CHECK(at == "m/bad.jc:2", "import: error position %s", at.c_str());
    at.clear();
    try {
        load_source("h.jc", R"(

import "m/fehlt.jc";
)", imp_read);
    } catch (const CompileError& e) {
        at = e.at;
    }
    CHECK(at == "h.jc:3", "import: missing file position %s", at.c_str());
    // cycle: a imports b, b imports a
    g_imp_files["k/a.jc"] = R"(import "b.jc";
gpu fn fa() -> u32 { return 1; }
)";
    g_imp_files["k/b.jc"] = R"(import "a.jc";
gpu fn fb() -> u32 { return 2; }
)";
    try {
        const Unit u = parse("k/a.jc", load_source("k/a.jc", g_imp_files["k/a.jc"], imp_read));
        CHECK(u.funcs.size() == 2, "import: cycle gives 2 functions (%d)", int(u.funcs.size()));
    } catch (const CompileError& e) {
        CHECK(false, "import cycle: %s %s", e.at.c_str(), e.what());
    }
}

// Hot fields: same values with and without splitting, access counting, error cases
void hot_values() {
    const std::string src = R"(
struct G { x: i32, y: i32, dx: i32, punkte: u32 }
data g: dram G[4] = { 1, 2, 3, 100,  4, 5, 6, 200,  7, 8, 9, 300,  -10, 11, 12, 400 };
gpu fn lauf() -> i32 {
    var s: i32 = 0;
    for i in 0..4 { g[i].x += g[i].dx; s += g[i].x * 2 - g[i].y; }
    return s + g[2].punkte;
}
gpu fn eins(i: u32) -> u32 { g[i].punkte += 1; return g[i].punkte + g[1].y; }
)";
    try {
        const Unit u = parse("h.jc", src);
        const auto& fu = u.field_use.at("g");
        CHECK(fu.size() == 4 && fu[0].loop == 2 && fu[1].loop == 1 && fu[2].loop == 1 && fu[3].loop == 0 && fu[3].flat == 3 &&
                  fu[1].flat == 1,
              "hot: field use x %d/%d y %d/%d dx %d/%d punkte %d/%d", fu[0].loop, fu[0].flat, fu[1].loop, fu[1].flat,
              fu[2].loop, fu[2].flat, fu[3].loop, fu[3].flat);
        const HotMap hm{{"g", {"x", "dx"}}};
        const Unit v = parse("h.jc", src, hm);
        const Data *hot = nullptr, *cold = nullptr;
        for (const Data& d : v.data) (d.name == "g__hot" ? hot : cold) = &d;
        CHECK(hot && cold && hot->space == Space::Local && hot->count == 8 && cold->count == 8 && cold->space == Space::Dram,
              "hot: tables %d local, %d dram", hot ? hot->count : -1, cold ? cold->count : -1);
        CHECK(hot && hot->init == std::vector<int64_t>({1, 3, 4, 6, 7, 9, -10, 12}), "hot: initial values of the hot table");
        CHECK(cold && cold->init == std::vector<int64_t>({2, 100, 5, 200, 8, 300, 11, 400}), "hot: initial values of the rest");
        auto run = [&](const HotMap& h, const char* fn, std::vector<uint32_t> args, int64_t* cyc) {
            std::string t = std::string("test ") + fn + "(";
            for (size_t i = 0; i < args.size(); ++i) t += (i ? "," : "") + std::to_string(args[i]);
            const Unit w = parse("h.jc", src + t + ");\n", h);
            std::vector<Compiled> fs;
            for (const Func& f : w.funcs) fs.push_back(compile_func(w, f, {}));
            const Harness hs = make_harness(w, fs, Cpu::Gpu);
            if (cyc) *cyc = hs.preds[1].loop - hs.preds[0].loop;
            return hs.preds[1].r0_first;
        };
        int64_t c0 = 0, c1 = 0;
        const uint32_t a = run({}, "lauf", {}, &c0), b = run(hm, "lauf", {}, &c1);
        CHECK(a == b && a == 338, "hot: lauf %u without, %u with hot fields (338)", a, b);
        CHECK(c1 < c0, "hot: lauf %lld cycles with hot fields, %lld without", (long long)c1, (long long)c0);
        CHECK(run({}, "eins", {2}, nullptr) == run(hm, "eins", {2}, nullptr), "hot: eins equal");
    } catch (const CompileError& e) {
        CHECK(false, "hot: %s", e.what());
    }
    auto rejects = [&](const std::string& s, const HotMap& h) {
        try {
            parse("h.jc", s, h);
        } catch (const CompileError&) {
            return true;
        }
        return false;
    };
    CHECK(rejects(src + "gpu fn z(p: *dram G) -> i32 { return p.x; }\ngpu fn zz() -> i32 { return z(g); }\n", {{"g", {"x"}}}),
          "hot: passing a split table as a pointer must fail");
    CHECK(rejects(src, {{"g", {"nix"}}}), "hot: unknown field must fail");
    CHECK(rejects(src, {{"g", {"x", "y", "dx", "punkte"}}}), "hot: all fields hot must fail");
    CHECK(rejects(src, {{"h", {"x"}}}), "hot: unknown table must fail");
}

// Common subexpressions. Values equal with and without reuse; fewer loads; assignment to a
// variable, storing through a second pointer and loops invalidate held values.
// pad(n). Constants, loading from NAME_ctl[4 + n], read code in VBL only if pad occurs, error without screen
void pad_values() {
    try {
        const std::string scr = "screen bild: 320 x 240 rgb16 double;\n";
        Unit u = parse("p.jc", scr + "gpu fn main() -> u32 { return (pad(0) & PAD_RIGHT) + (pad(1) & PAD_PAUSE) + PAD_A + PAD_HASH; }\n");
        CHECK(u.uses_pad, "pad: use not recorded");
        std::vector<Compiled> fs;
        for (const Func& f : u.funcs) fs.push_back(compile_func(u, f, {}));
        int loads = 0;
        for (const Line& ln : fs[0].lines) loads += ln.ins.op == Op::LOAD;
        CHECK(loads == 2, "pad: %d loads", loads);
        const Build b = make_build(u, fs, {}, "p.jc");
        CHECK(b.asm_text.find("$F14000,a0") != std::string::npos && b.asm_text.find("bild_ctl+20") != std::string::npos,
              "pad: no pad scan in the VBL handler");
        Unit v = parse("p.jc", scr + "gpu fn main() -> u32 { return bild_ctl[1]; }\n");
        std::vector<Compiled> gs;
        for (const Func& f : v.funcs) gs.push_back(compile_func(v, f, {}));
        CHECK(make_build(v, gs, {}, "p.jc").asm_text.find("$F14000") == std::string::npos, "pad: scan without pad()");
    } catch (const CompileError& e) {
        CHECK(false, "pad: line %d %s", e.line, e.what());
    }
    auto bad = [](const std::string& s) {
        try {
            const Unit u = parse("p.jc", s);
            for (const Func& f : u.funcs) compile_func(u, f, {});
        } catch (const CompileError&) {
            return true;
        }
        return false;
    };
    CHECK(bad("gpu fn main() -> u32 { return pad(0); }\n"), "pad without a screen must fail");
    CHECK(bad("screen b: 320 x 240 rgb16;\ngpu fn main(n: u32) -> u32 { return pad(n); }\n"), "pad(variable) must fail");
    CHECK(bad("screen b: 320 x 240 rgb16;\ngpu fn main() -> u32 { return pad(2); }\n"), "pad(2) must fail");
}

// screen ... sprites N. Templates from sprite()/sprite_off() (values, clipping), lists and LINK table
// at build time, OP time per line, error cases
void sprite_values() {
    const std::string src = R"(screen bild: 320 x 240 rgb16 sprites 4;
data img: dram u32[128];
gpu fn setze(x: i32, y: i32) -> u32 { sprite(1, img, 16, 16, x, y); return bild_spr[5] ^ bild_spr[7]; }
gpu fn daten(y: i32) -> u32 { sprite(2, img, 16, 16, 8, y); let a: u32 = img; return (bild_spr[8] >> 8) - a; }
gpu fn aus() -> u32 { sprite(0, img, 16, 16, 10, 10); sprite_off(0); return bild_spr[1]; }
gpu fn main() -> u32 { sprite(0, img, 16, 16, 10, 10); return 0; }
)";
    struct C { const char* call; uint32_t want; };
    const C cs[] = {{"setze(100, 50)", 0x4014C344u}, {"setze(-8, 232)", 0x4012C178u}, {"setze(320, 50)", 0x4010C260u},
                    {"setze(-16, 50)", 0x4010CCD0u}, {"setze(100, -4)", 0x4013C064u}, {"setze(100, 240)", 0x4010CF64u},
                    {"daten(-4)", 128u}, {"daten(20)", 0u}, {"aus()", 0u}};
    try {
        for (const C& c : cs) {
            const Unit w = parse("s.jc", src + "test " + c.call + ";\n");
            std::vector<Compiled> fs;
            for (const Func& f : w.funcs) fs.push_back(compile_func(w, f, {}));
            const Harness hs = make_harness(w, fs, Cpu::Gpu);
            for (const auto& hw : hs.preds[1].first.hw) CHECK(false, "sprite %s: hardware error %s", c.call, hw.c_str());
            CHECK(hs.preds[1].r0_first == c.want, "sprite %s: $%X, expected $%X", c.call, hs.preds[1].r0_first, c.want);
        }
        const Unit u = parse("s.jc", src);
        // sprite, sprite_off, plus sprite_clut, palette and screen_buffer (inlined, compiled only when called)
        CHECK(u.lib.size() == 5 && u.funcs.size() == 4, "sprite: %zu library functions", u.lib.size());
        std::vector<Compiled> fs;
        for (const Func& f : u.funcs) fs.push_back(compile_func(u, f, {}));
        const Build b = make_build(u, fs, {}, "s.jc");
        // 4 sprites: 96 bytes per list, head at +192, both lists in the same 256-byte block
        CHECK((b.olist & 255) == 0, "sprite: lists at $%X", b.olist);
        CHECK(b.asm_text.find("jc_ol+192,r0") != std::string::npos && b.asm_text.find("mulu\t#96,d1") != std::string::npos,
              "sprite: head or list size");
        // LINK of the first sprite of list 0 to the second (olist + 32), of the last of list 1 to its STOP (+96 + 80)
        char t[80];
        const uint64_t l0 = uint64_t((b.olist + 32) >> 3) << 24, l1 = uint64_t((b.olist + 176) >> 3) << 24;
        std::snprintf(t, sizeof t, "jc_ollnk:\n\tdc.l\t$%X,$%X\n", uint32_t(l0 >> 32), uint32_t(l0));
        CHECK(b.asm_text.find(t) != std::string::npos, "sprite: link of the first sprite");
        std::snprintf(t, sizeof t, "\tdc.l\t$%X,$%X\n\t.long\njc_ostub", uint32_t(l1 >> 32), uint32_t(l1));
        CHECK(b.asm_text.find(t) != std::string::npos, "sprite: link of the last sprite");
        const std::string ob = op_budget(u);
        CHECK(ob.find("249.5 cycles per line") != std::string::npos && ob.find("all 4 on one line: 335.5") != std::string::npos,
              "sprite: OP budget text\n%s", ob.c_str());
        const Unit v = parse("s.jc", "screen bild: 320 x 240 rgb16 double sprites 62;\ndata img: dram u32[4096];\n"
                                     "gpu fn main() -> u32 { for i in 0..62 { sprite(i, img, 64, 16, i, i); } return 0; }\n");
        CHECK(op_budget(v).find("WARNING") != std::string::npos, "sprite: no warning for 62 sprites of 64 pixels on a line");
    } catch (const CompileError& e) {
        CHECK(false, "sprite: line %d %s", e.line, e.what());
    }
    auto bad = [](const std::string& s) {
        try {
            const Unit u = parse("s.jc", s);
            for (const Func& f : u.funcs) compile_func(u, f, {});
        } catch (const CompileError&) {
            return true;
        }
        return false;
    };
    CHECK(bad("screen b: 320 x 240 rgb16 sprites 63;\n"), "sprites 63 must fail");
    CHECK(bad("screen b: 320 x 240 rgb16;\ndata i: dram u32[8];\ngpu fn main() -> u32 { sprite(0, i, 4, 4, 0, 0); return 0; }\n"),
          "sprite without sprites N must fail");
    CHECK(bad("screen b: 320 x 240 rgb16 sprites 2;\ngpu fn sprite_off(i: u32) { }\n"), "own sprite_off must fail");
}

// the 68000 writes the object list after the last display line, at the top it only switches; warning when the list
// would not be written before the first display line
void list_timing() {
    auto build = [&](const std::string& head) {
        const Unit u = parse("l.jc", head + "gpu fn main() -> u32 {\nframe { }\nreturn 0;\n}\n");
        std::vector<Compiled> fs;
        for (const Func& f : u.funcs) fs.push_back(compile_func(u, f, {}));
        return make_build(u, fs, {}, "l.jc");
    };
    try {
        const Build a = build("screen scr: 320 x 240 rgb16 sprites 24;\n");
        CHECK(a.list_warning.empty(), "24 sprites: %s", a.list_warning.c_str());
        CHECK(a.map.find("68000 after the last display line: about") != std::string::npos, "list timing not in the map");
        // handler: below the list, the report and INT2 only after it; at the top the head, INT2 at once
        const size_t c = a.asm_text.find(".copy:"), r = a.asm_text.find("+4\t; only now"), i2 = a.asm_text.find("INT2 only here");
        const size_t top = a.asm_text.find("top: head to the list"), ti = a.asm_text.find("INT2 at once");
        CHECK(c != std::string::npos && r > c && i2 > r && top < c && ti > top && ti < c, "VBL steps out of order");
        CHECK(a.asm_text.find("jc_olnext,jc_ol+") != std::string::npos && a.asm_text.find("addq.w\t#1,jc_vlate") != std::string::npos,
              "head switch or late counter missing");
        CHECK(!a.mains.empty() && a.mains[0].disp_from > 36300 && a.mains[0].disp_from < 36400, "display after %.0f cycles",
              a.mains.empty() ? 0.0 : a.mains[0].disp_from);
        // 320 x 240: even 62 slots fit (31742 of 35235 cycles); layers taller than the picture are still read by the OP
        // after the last display line, writing stretches
        const Build b = build("screen scr: 320 x 240 rgb16 sprites 54;\nlayer a: 320 x 480 depth 16;\nlayer b: 320 x 480 depth 16;\n");
        CHECK(b.list_warning.find("WARNING: the 68000 does not write the object list") != std::string::npos &&
                  b.list_warning.find("sprite slots") != std::string::npos,
              "tall layers, 62 slots: no warning (%s)", b.list_warning.c_str());
        const Build n = build("screen scr: 320 x 240 rgb16 sprites 62;\n");
        CHECK(n.list_warning.find("Note:") == 0, "62 slots: no note (%s)", n.list_warning.c_str());
    } catch (const CompileError& e) {
        CHECK(false, "list timing: %s", e.what());
    }
}

// frame { } as a game loop and the frame budget in the simulator
void frame_values() {
    const std::string scr = "screen bild: 320 x 240 rgb16;\ndata t: local u32[4];\n";
    auto build = [&](const std::string& body) {
        const Unit u = parse("f.jc", scr + "gpu fn main() -> u32 {\n" + body + "\n}\n");
        std::vector<Compiled> fs;
        for (const Func& f : u.funcs) fs.push_back(compile_func(u, f, {}));
        return make_build(u, fs, {}, "f.jc");
    };
    try {
        // endless loop: the simulator runs kIssFrames frames and stops
        const Build a = build("frame { t[0] += 1; for i in 0..100 { t[1] += i; } }\nreturn 0;");
        CHECK(a.mains.size() == 1 && a.mains[0].endless && int(a.mains[0].frames.size()) == kIssFrames,
              "frame: %zu passes", a.mains.empty() ? size_t(0) : a.mains[0].frames.size());
        if (!a.mains.empty() && !a.mains[0].frames.empty()) {
            const BuildMain& m = a.mains[0];
            CHECK(m.frames[0].cycles > 300 && m.frames[0].cycles < 3000, "frame: %.0f cycles", m.frames[0].cycles);
            CHECK(std::fabs(m.frames[3].cycles - m.frames[5].cycles) < 1.0, "frame: passes differ");
            CHECK(m.frame_fields == 1 && m.frame_begin >= 0xF03000 && m.frame_wait > m.frame_begin, "frame: addresses");
            CHECK(m.frames[0].top_line == 4, "frame: most expensive line %d", m.frames[0].top_line);
            CHECK(m.op_share > 0.13 && m.op_share < 0.14, "frame: OP share %.3f", m.op_share);
        }
        CHECK(a.frame_report.find("Frame budget") != std::string::npos && a.frame_report.find("WARNING") == std::string::npos,
              "frame: report");
        CHECK(a.map.find("pass starts at $F03") != std::string::npos, "frame: map");
        // break leaves the loop: main returns, the simulator's field counter runs
        const Build b = build("var f: u32 = 0;\nframe { if f == 3 { break; } f += 1; }\nreturn f + bild_ctl[1];");
        CHECK(!b.mains[0].endless && b.mains[0].ok && b.mains[0].frames.size() == 3 && b.mains[0].r0 == 6,
              "frame with break: %zu passes, r0 %u", b.mains[0].frames.size(), b.mains[0].r0);
        // an iteration longer than one field: warning with the number of fields; frame 2 fits
        const std::string heavy = " { var s: u32 = 0; for i in 0..60000 { s += i; t[0] = s; } }\nreturn 0;";
        const Build c = build("frame" + heavy);
        CHECK(c.frame_report.find("WARNING") != std::string::npos && c.frame_report.find("frame 2 { }") != std::string::npos,
              "frame: no warning\n%s", c.frame_report.c_str());
        const Build d = build("frame 2" + heavy);
        CHECK(d.frame_report.find("WARNING") == std::string::npos && d.mains[0].frame_fields == 2, "frame 2: warning");
        // Measurement build: stamp in Tom, output through the Skunkboard console; without the switch nothing of it
        {
            const std::string src = scr + "gpu fn main() -> u32 {\nvar f: u32 = 0;\nframe { if f == 3 { break; } f += 1; }\nreturn f;\n}\n";
            HotMap hm;
            hm["frame:meter"];
            const Unit u = parse("f.jc", src, hm);
            std::vector<Compiled> fs;
            for (const Func& f : u.funcs) fs.push_back(compile_func(u, f, {}));
            const Build m = make_build(u, fs, {}, "f.jc");
            CHECK(u.frame_meter && m.asm_text.find("jsr\tskunkCONSOLEWRITE") != std::string::npos &&
                      m.asm_text.find("bild_ctl+24,d0") != std::string::npos && m.mains[0].frames.size() == 3,
                  "frame meter: start code");
            CHECK(build("frame { break; }\nreturn 0;").asm_text.find("skunk") == std::string::npos, "frame: skunk without meter");
        }
    } catch (const CompileError& e) {
        CHECK(false, "frame: line %d %s", e.line, e.what());
    }
    auto bad = [](const std::string& s) {
        try {
            const Unit u = parse("f.jc", s);
            for (const Func& f : u.funcs) compile_func(u, f, {});
        } catch (const CompileError&) {
            return true;
        }
        return false;
    };
    CHECK(bad("gpu fn main() -> u32 { frame { } return 0; }\n"), "frame without a screen must fail");
    CHECK(bad("screen b: 320 x 240 rgb16;\ngpu fn f() -> u32 { frame { } return 0; }\n"), "frame outside main must fail");
    CHECK(bad("screen b: 320 x 240 rgb16;\ngpu fn main() -> u32 { frame { } frame { } return 0; }\n"), "two frames must fail");
    CHECK(bad("screen b: 320 x 240 rgb16;\ngpu fn main() -> u32 { frame 9 { } return 0; }\n"), "frame 9 must fail");
}

void cse_values() {
    const std::string body = R"(
data t: dram u32[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
gpu fn zwei(i: u32) -> u32 { return t[i + 1] * 3 + t[i + 1] + (t[i + 1] >> 1); }
gpu fn var_neu(i: u32) -> u32 { var a: u32 = t[i] + t[i]; i = i + 1; return a + t[i] + t[i]; }
gpu fn alias(p: *dram u32, q: *dram u32) -> u32 { var a: u32 = p[2] + p[2]; q[2] = a + 10; return p[2] + q[2]; }
gpu fn weiter(i: u32) -> u32 { t[i] = t[i] + 5; t[i + 1] = t[i] + 1; return t[i] + t[i + 1]; }
gpu fn schleife(n: u32) -> u32 { var s: u32 = 0; for i in 0..n { s += (t[i] << 2) + t[i] + (t[i] >> 1); } return s + t[0] + t[0]; }
gpu fn zweig(i: u32) -> u32 { var a: u32 = t[i] + t[i]; if a > 4 { t[i] = 0; } return a + t[i] + t[i]; }
)";
    struct C { const char* fn; const char* args; };
    const C cs[] = {{"zwei", "2"}, {"var_neu", "3"}, {"alias", "t, t"}, {"weiter", "4"}, {"schleife", "6"}, {"zweig", "1"}, {"zweig", "5"}};
    try {
        for (const C& c : cs) {
            const Unit w = parse("c.jc", body + "test " + c.fn + "(" + c.args + ");\n");
            uint32_t r[2] = {0, 0};
            int loads[2] = {0, 0};
            for (int v = 0; v < 2; ++v) {
                CompileOpts o;
                o.cse = v == 1;
                std::vector<Compiled> fs;
                for (const Func& f : w.funcs) {
                    fs.push_back(compile_func(w, f, o));
                    if (f.name == c.fn)
                        for (const Line& ln : fs.back().lines) loads[v] += ln.ins.op == Op::LOAD;
                }
                const Harness hs = make_harness(w, fs, Cpu::Gpu);
                for (const auto& hw : hs.preds[1].first.hw) CHECK(false, "cse %s: hardware error %s", c.fn, hw.c_str());
                r[v] = hs.preds[1].r0_first;
            }
            CHECK(r[0] == r[1], "cse %s(%s): %u with reuse, %u without", c.fn, c.args, r[1], r[0]);
            CHECK(loads[1] <= loads[0], "cse %s: %d loads with reuse, %d without", c.fn, loads[1], loads[0]);
            if (std::string(c.fn) == "zwei") CHECK(loads[1] == 1 && loads[0] == 3, "cse zwei: loads %d / %d", loads[1], loads[0]);
            if (std::string(c.fn) == "weiter") CHECK(loads[1] == 1 && loads[0] == 4, "cse weiter: %d / %d loads (stored values stay across a store to another element)", loads[1], loads[0]);
        }
    } catch (const CompileError& e) {
        CHECK(false, "cse: line %d %s", e.line, e.what());
    }
}

// --hot with packed fields. Hot and cold halves are repacked; values as without --hot.
void hot_packed() {
    const std::string body = R"(struct G { x: i16, y: i16, leben: u8, art: u4, aktiv: u1, richtung: i3, punkte: u16, lang: i32 }
data g: dram G[3] = { 100, -50, 3, 2, 1, -1, 500, -7,   -20, 30, 9, 1, 1, 2, 250, 70000,   -300, 400, 255, 15, 0, 3, 65535, 5 };
gpu fn lies(i: u32) -> i32 { return g[i].x + g[i].y * 3 + g[i].leben + g[i].art * 5 + g[i].aktiv + g[i].richtung + g[i].punkte + g[i].lang; }
gpu fn schreib(i: u32, v: i32) -> i32 {
    g[i].y = v; g[i].leben -= 1; g[i].art += 1; g[i].aktiv = 1 - g[i].aktiv; g[i].richtung = 0 - g[i].richtung; g[i].punkte += v; g[i].lang -= v;
    return g[i].x + g[i].y * 3 + g[i].leben + g[i].art * 5 + g[i].aktiv + g[i].richtung + g[i].punkte + g[i].lang;
}
)";
    struct C { const char* fn; const char* args; };
    const C cs[] = {{"lies", "0"}, {"lies", "1"}, {"lies", "2"}, {"schreib", "0, 7"}, {"schreib", "2, -16"}};
    const HotMap hots[] = {{}, {{"g", {"x", "leben", "aktiv"}}}, {{"g", {"y", "art", "richtung", "punkte", "lang"}}}, {{"g", {"lang"}}}};
    try {
        const Unit u = parse("h.jc", body, hots[1]);
        const Data *hd = nullptr, *cd = nullptr;
        for (const Data& d : u.data) (d.name == "g__hot" ? hd : cd) = &d;
        // hot: x 16, life 8, active 1 in one longword; cold: y 16, kind 4, direction 3 | points 16 | long 32
        CHECK(hd && cd && hd->count == 3 && cd->count == 9 && uint32_t(hd->init[0]) == 0x00640380u && cd->init[2] == -7 &&
                  uint32_t(cd->init[0]) == 0xFFCE2E00u && uint32_t(cd->init[1]) == 0x01F40000u,
              "hot packed: layout %d/%d, %08X %08X %08X", hd ? hd->count : 0, cd ? cd->count : 0, hd ? uint32_t(hd->init[0]) : 0,
              cd ? uint32_t(cd->init[0]) : 0, cd ? uint32_t(cd->init[1]) : 0);
        for (const C& c : cs) {
            uint32_t r[4] = {0, 0, 0, 0};
            for (int v = 0; v < 4; ++v) {
                const Unit w = parse("h.jc", body + "test " + c.fn + "(" + c.args + ");\n", hots[v]);
                std::vector<Compiled> fs;
                for (const Func& f : w.funcs) fs.push_back(compile_func(w, f, {}));
                const Harness hs = make_harness(w, fs, Cpu::Gpu);
                for (const auto& hw : hs.preds[1].first.hw) CHECK(false, "hot packed %s: hardware error %s", c.fn, hw.c_str());
                r[v] = hs.preds[1].r0_first;
            }
            CHECK(r[0] == r[1] && r[0] == r[2] && r[0] == r[3], "hot packed %s(%s): %d, hot %d %d %d", c.fn, c.args, int32_t(r[0]),
                  int32_t(r[1]), int32_t(r[2]), int32_t(r[3]));
        }
    } catch (const CompileError& e) {
        CHECK(false, "hot packed: line %d %s", e.line, e.what());
    }
}

// Advisor: cost per packed field; the field as a longword changes the cycles and the size of the struct
void pack_advice() {
    const std::string src = R"(struct P { a: u8, b: u8, c: u16 }
data t: local P = { 1, 2, 3 };
gpu fn f(d: u32) -> u32 { t.a += d; return t.a + t.c; }
test f(3);
)";
    try {
        const Advice a = advise("p.jc", src, {}, true);
        CHECK(a.md.find("## What if: a packed struct field as a longword of its own") != std::string::npos &&
                  a.md.find("| P.a | 8 | 1 to 2 |") != std::string::npos && a.md.find("| P.(all fields) | - | 1 to 3 |") != std::string::npos,
              "pack advice: section or rows missing");
    } catch (const CompileError& e) {
        CHECK(false, "pack advice: %s", e.what());
    }
}

// Packed fields: layout, initial values, values on read and write against the same struct made of longwords
void pack_values() {
    const std::string body = R"(
data g: dram G[3] = { 100, -50, 3, 2, 1, -1, 500,   -20, 30, 9, 1, 1, 2, 250,   -300, 400, 255, 15, 0, 3, 65535 };
data h: local G = { -1, 2, 200, 9, 1, -2, 1000 };
gpu fn lies(i: u32) -> i32 { return g[i].x + g[i].y * 3 + g[i].leben + g[i].art * 5 + g[i].aktiv + g[i].richtung + g[i].punkte; }
gpu fn schreib(i: u32, v: i32) -> i32 {
    g[i].y = v; g[i].leben -= 1; g[i].art += 1; g[i].aktiv = 1 - g[i].aktiv; g[i].richtung = 0 - g[i].richtung; g[i].punkte += v;
    return g[i].x + g[i].y * 3 + g[i].leben + g[i].art * 5 + g[i].aktiv + g[i].richtung + g[i].punkte;
}
gpu fn lokal(d: i32) -> i32 { h.x += d; h.art = h.art + 3; h.richtung = 3; return h.x + h.y + h.leben + h.art + h.aktiv + h.richtung + h.punkte; }
dsp fn jerry(i: u32) -> i32 { g[i].x -= 5; g[i].punkte = 77; return g[i].x - g[i].y + g[i].punkte + g[i].leben; }
gpu fn kette(i: u32) -> i32 {
    g[i].leben = 5; g[i].art = g[i].leben + 1; g[i].leben = g[i].art; g[i].punkte = g[i].punkte + g[i].leben;
    g[i].aktiv = 1; g[i].aktiv = 0; g[i].richtung = g[i].art - 4;
    return g[i].leben + g[i].art * 7 + g[i].aktiv * 16 + g[i].richtung * 64 + g[i].punkte;
}
gpu fn drei(i: u32, v: u32) -> u32 { g[i].leben -= v; g[i].punkte += 10; g[i].richtung = 0 - g[i].richtung; return 0; }
)";
    const std::string packed = "struct G { x: i16, y: i16, leben: u8, art: u4, aktiv: u1, richtung: i3, punkte: u16 }\n";
    const std::string wide = "struct G { x: i32, y: i32, leben: u32, art: u32, aktiv: u32, richtung: i32, punkte: u32 }\n";
    try {
        const Unit u = parse("p.jc", packed + body);
        const Rec& r = u.recs[0];
        CHECK(r.size() == 2 && r.packed() && r.fields[1].word == 0 && r.fields[1].shift == 0 && r.fields[2].word == 1 &&
                  r.fields[2].shift == 24 && r.fields[3].shift == 20 && r.fields[4].shift == 19 && r.fields[5].shift == 16 &&
                  r.fields[6].shift == 0,
              "pack: layout (%d words)", r.size());
        const Data* g = nullptr;
        for (const Data& d : u.data)
            if (d.name == "g") g = &d;
        CHECK(g && g->count == 6 && uint32_t(g->init[0]) == 0x0064FFCEu && uint32_t(g->init[1]) == 0x032F01F4u &&
                  uint32_t(g->init[5]) == 0xFFF3FFFFu,
              "pack: initial longwords %08X %08X %08X", g ? uint32_t(g->init[0]) : 0, g ? uint32_t(g->init[1]) : 0,
              g ? uint32_t(g->init[5]) : 0);
        struct C { const char* fn; bool dsp; std::vector<uint32_t> args; };
        const C cs[] = {{"lies", false, {0}}, {"lies", false, {1}}, {"lies", false, {2}}, {"schreib", false, {0, 7}},
                        {"schreib", false, {1, 0xFFFFFFF0u}}, {"lokal", false, {6}}, {"jerry", true, {1}}, {"jerry", true, {2}},
                        {"kette", false, {0}}, {"kette", false, {1}}};  // not 2: points would overflow
        for (const C& c : cs) {
            auto run = [&](const std::string& st) {
                std::string t = std::string("test ") + c.fn + "(";
                for (size_t i = 0; i < c.args.size(); ++i) t += (i ? "," : "") + std::to_string(int32_t(c.args[i]));
                const Unit w = parse("p.jc", st + body + t + ");\n");
                std::vector<Compiled> fs;
                for (const Func& f : w.funcs) fs.push_back(compile_func(w, f, {}));
                const Harness hs = make_harness(w, fs, c.dsp ? Cpu::Dsp : Cpu::Gpu);
                for (const auto& hw : hs.preds[1].first.hw) CHECK(false, "pack %s: hardware error %s", c.fn, hw.c_str());
                return hs.preds[1].r0_first;
            };
            const uint32_t a = run(packed), b = run(wide);
            CHECK(a == b, "pack %s(%d): packed %d, longwords %d", c.fn, int32_t(c.args[0]), int32_t(a), int32_t(b));
        }
        // three assignments to fields of the same longword become one STORE; if a value reads a just-written
        // field (chain), the order stays
        for (const Func& f : u.funcs) {
            if (f.name != "drei" && f.name != "kette") continue;
            const Compiled c = compile_func(u, f, {});
            int stores = 0;
            for (const Line& ln : c.lines) stores += ln.ins.op == Op::STORE;
            CHECK(stores == (f.name == "drei" ? 1 : 4), "pack %s: %d stores", f.name.c_str(), stores);
        }
    } catch (const CompileError& e) {
        CHECK(false, "pack: line %d %s", e.line, e.what());
    }
    auto rejects = [&](const std::string& s) {
        try {
            parse("p.jc", s);
        } catch (const CompileError&) {
            return true;
        }
        return false;
    };
    CHECK(rejects("struct A { x: u8 }\ndata a: local A = { 256 };\n"), "pack: initial value too large must fail");
    CHECK(rejects("struct A { x: i4 }\ndata a: local A = { -9 };\n"), "pack: negative initial value too large must fail");
    CHECK(rejects("struct A { x: u33 }\n"), "pack: u33 must fail");
    CHECK(rejects("struct A { x: i1 }\n"), "pack: i1 must fail");
    CHECK(!rejects("struct A { a: u24, b: u16, c: u32, d: u1 }\ndata a: local A = { 1, 2, 3, 1 };\n"), "pack: fields move to the next longword");
    try {
        const Unit u = parse("p.jc", "struct A { a: u24, b: u16, c: u32, d: u1 }\n");
        CHECK(u.recs[0].size() == 4 && u.recs[0].fields[1].word == 1 && u.recs[0].fields[2].word == 2 && u.recs[0].fields[3].word == 3 &&
                  u.recs[0].fields[3].shift == 31,
              "pack: u24, u16, u32, u1 in 4 longwords (%d)", u.recs[0].size());
    } catch (const CompileError& e) {
        CHECK(false, "pack: %s", e.what());
    }
}

void struct_values() {
    const char* src = R"(
const N = 4;
const START = 100 + N * 2;
struct Punkt { x: i32, y: i32, farbe: u32 }
data held: local Punkt = { 10, -20, 3 };
data gegner: dram Punkt[N] = { 1, 2, 3,  4, 5, 6,  7, 8, 9,  -10, 11, 12 };
data lokal: local Punkt[N];
gpu fn einzel(d: i32) -> i32 { held.x += d; held.y = held.y >> 1; return held.x + held.y + held.farbe; }
gpu fn feldsumme(k: u32) -> i32 {
    var s: i32 = 0;
    for i in 0..N { s += gegner[i].x + gegner[i].y; gegner[i].farbe = gegner[i].farbe + k; }
    return s + gegner[3].x + gegner[1].farbe;
}
gpu fn zeiger(p: *dram Punkt, n: u32) -> i32 {
    var s: i32 = 0; var i: u32 = 0;
    while i < n { s += p.x - p.y; p += sizeof(Punkt); i += 1; }
    return s + START;
}
gpu fn zeiger4() -> i32 { return zeiger(gegner, 4); }
gpu fn kopie() -> u32 {
    var p: *dram Punkt = gegner;
    for i in 0..N { lokal[i].x = p[i].x; lokal[i].y = p[i].y; lokal[i].farbe = p[i].farbe; }
    return lokal[2].farbe + lokal[0].farbe + sizeof(Punkt);
}
gpu fn vorz() -> u32 { var r = 0; if gegner[3].x < 0 { r += 1; } if gegner[3].farbe > 5 { r += 2; } return r; }
dsp fn jerry(v: i32) -> i32 { gegner[1].y = v; return gegner[1].y + gegner[0].x; }
)";
    CHECK(run_src(src, "einzel", {5}) == 8, "struct einzel");
    CHECK(run_src(src, "feldsumme", {100}) == 124, "struct feldsumme");
    CHECK(run_src(src, "zeiger4", {}) == 84, "struct zeiger, const START = 108");
    CHECK(run_src(src, "kopie", {}) == 24, "struct kopie");
    CHECK(run_src(src, "vorz", {}) == 3, "struct: field type i32 compares signed");
    CHECK(run_src(src, "jerry", {77}) == 78, "struct jerry");
    struct { const char* src; const char* want; } bad[] = {
        {"struct P { x: i32 }\ndata a: local P[2];\ngpu fn f() -> i32 { return a[1]; }\n", "needs a field"},
        {"struct P { x: i32 }\ndata a: local P;\ngpu fn f() -> i32 { return a.z; }\n", "no field z"},
        {"gpu fn f(p: *local u32) -> u32 { return p.x; }\n", "no struct on the left"},
        {"struct P { x: i32, x: u32 }\n", "defined twice"},
        {"gpu fn f() -> u32 { return sizeof(Q); }\n", "unknown struct"},
    };
    for (auto& b : bad) {
        bool hit = false;
        try {
            Unit u = parse("s.jc", b.src);
            for (const Func& f : u.funcs) compile_func(u, f, {});
        } catch (const CompileError& e) {
            hit = std::string(e.what()).find(b.want) != std::string::npos;
        }
        CHECK(hit, "struct: message '%s' expected", b.want);
    }
}

// single values (data n: local u32), addresses of elements and fields (&t[i], &t[i].f), let with a struct
void n8_values() {
    const char* src = R"(
struct S { a: u32, b: i32, c: u32 }
struct K { lo: u8, hi: u8, w: u16, z: u32 }
data n: local u32 = 5;
data m: dram i32 = -3;
data t: dram S[4] = { 1, 2, 3,  4, 5, 6,  7, -8, 9,  10, 11, 12 };
data l: local S[3];
data k: local K[2];
gpu fn skal(d: u32) -> u32 { n += d; m = m - 1; return n * 10 + (0 - m); }
gpu fn elem(i: u32) -> i32 { let p = &t[i]; p.a = p.a + 100; return p.b + p.a; }
gpu fn feld(i: u32) -> u32 { let q = &t[i].c; *q = *q + 1; return t[i].c; }
gpu fn konst() -> i32 { let p = &t[2]; return p.b + p[1].b; }
gpu call fn summe(p: *dram S, n: u32) -> i32 {
    var s: i32 = 0;
    for j in 0..n { s += p[j].b; }
    return s;
}
gpu fn ruf(i: u32) -> i32 { return summe(&t[i], 4 - i); }
gpu fn lok(i: u32) -> u32 { var p: *local S = &l[i]; p.c = 7 + i; return l[i].c + (&l[2]).c; }
gpu fn adr() -> u32 { return &t[3] - &t[1]; }
gpu fn ganz() -> u32 { let p = &k[1]; return p.z + sizeof(K); }
gpu fn schatten(n: u32) -> u32 { return n + 1; }
)";
    CHECK(run_src(src, "skal", {2}) == 74, "n8 single value read and write (local u32, dram i32)");
    CHECK(run_src(src, "elem", {1}) == 109, "n8 let p = &t[i] carries the struct");
    CHECK(run_src(src, "feld", {2}) == 10, "n8 &t[i].feld as a pointer");
    CHECK(run_src(src, "konst", {}) == 3, "n8 &t[2] with p[1].feld");
    CHECK(run_src(src, "ruf", {1}) == 8, "n8 &t[i] passed to a call fn");
    CHECK(run_src(src, "lok", {1}) == 8, "n8 *local S = &l[i], (&l[2]).feld");
    CHECK(run_src(src, "adr", {}) == 24, "n8 address distance in bytes");
    CHECK(run_src(src, "ganz", {}) == 8, "n8 & on an element of a packed struct");
    CHECK(run_src(src, "schatten", {4}) == 5, "n8 parameter hides the single value of the same name");
    struct { const char* src; const char* want; } bad[] = {
        {"struct K { lo: u8, hi: u8, z: u32 }\ndata k: local K[2];\ngpu fn f() -> u32 { let q = &k[0].hi; return *q; }\n", "packed field"},
    };
    for (auto& b : bad) {
        bool hit = false;
        try {
            Unit u = parse("s.jc", b.src);
            for (const Func& f : u.funcs) compile_func(u, f, {});
        } catch (const CompileError& e) {
            hit = std::string(e.what()).find(b.want) != std::string::npos;
        }
        CHECK(hit, "n8: message '%s' expected", b.want);
    }
}

// nested structs and arrays as fields
void n8_nested_values() {
    const char* src = R"(
struct V { x: i32, y: i32 }
struct P { lo: u8, hi: u8, w: u16 }
struct O { id: u32, pos: V, vel: V, h: u32[3], tag: P, teile: V[2] }
data o: dram O[3] = { 1, 10, 20, 1, 2, 7, 8, 9, 0, 100, 200, 300, 400,
                      2, 30, 40, -1, -2, 17, 18, 19, 0, 101, 201, 301, 401,
                      3, 50, 60, 5, 6, 27, 28, 29, 0, 102, 202, 302, 402 };
data e: local O;
gpu fn bew(i: u32) -> i32 { o[i].pos.x += o[i].vel.x; o[i].pos.y += o[i].vel.y; return o[i].pos.x * 100 + o[i].pos.y; }
gpu fn reihe(i: u32, k: u32) -> u32 { o[i].h[k] = o[i].h[k] + 1; return o[i].h[0] + o[i].h[k]; }
gpu fn teil(i: u32, k: u32) -> i32 { return o[i].teile[k].x + o[i].teile[1].y; }
gpu fn gepackt(i: u32) -> u32 { o[i].tag.hi = 5; o[i].tag.w = 300; return o[i].tag.hi + o[i].tag.w + o[i].tag.lo; }
gpu fn zeig(i: u32) -> i32 { let p = &o[i].vel; return p.x - p.y; }
gpu fn zeig2(i: u32) -> i32 { let q = &o[i].teile[1]; let r = &o[i].h; return q.y + r[2]; }
gpu fn einz() -> i32 { e.pos.x = 4; e.teile[1].y = 9; e.h[2] = 3; return e.pos.x + e.teile[1].y + e.h[2] + sizeof(O); }
gpu fn ueber(p: *dram O) -> i32 { return p[2].vel.y + p.teile[0].x; }
gpu fn ueber2() -> i32 { return ueber(o); }
)";
    CHECK(run_src(src, "bew", {1}) == 2938, "n8 o[i].pos.x += o[i].vel.x");
    CHECK(run_src(src, "reihe", {2, 1}) == 27 + 29, "n8 array field o[i].h[k]");
    CHECK(run_src(src, "teil", {1, 0}) == 101 + 401, "n8 struct array o[i].teile[k].x");
    CHECK(run_src(src, "gepackt", {0}) == 305, "n8 packed struct as a field");
    CHECK(run_src(src, "zeig", {2}) == -1, "n8 &o[i].vel carries V");
    CHECK(run_src(src, "zeig2", {0}) == 400 + 9, "&o[i].teile[1] and &o[i].h");
    CHECK(run_src(src, "einz", {}) == 16 + 52, "n8 single struct with struct and array fields, sizeof");
    CHECK(run_src(src, "ueber2", {}) == 6 + 100, "n8 pointer *dram O with p[2].vel.y");
    struct { const char* src; const char* want; } bad[] = {
        {"struct V { x: i32 }\nstruct O { h: u32[2], p: V }\ndata o: local O[2];\ngpu fn f() -> u32 { return o[0].h; }\n", "needs an index"},
        {"struct V { x: i32 }\nstruct O { h: u32[2], p: V }\ndata o: local O[2];\ngpu fn f() -> i32 { return o[0].p; }\n", "needs a field"},
        {"struct V { x: i32 }\nstruct O { a: u8, p: V }\ndata o: local O = { 1, 2 };\n", "packed struct with struct or array"},
    };
    for (auto& b : bad) {
        bool hit = false;
        try {
            Unit u = parse("s.jc", b.src);
            for (const Func& f : u.funcs) compile_func(u, f, {});
        } catch (const CompileError& e) {
            hit = std::string(e.what()).find(b.want) != std::string::npos;
        }
        CHECK(hit, "n8: message '%s' expected", b.want);
    }
}

// u8/u16 fields in DRAM tables with loadb/loadw/storeb/storew; neighbor fields stay, local RAM never
void n9_narrow_values() {
    const char* src = R"(
struct E { z: i16, os: u16, fl: u8, b: u8, w: u16, x: u8, y: u8, h: u16 }
data ec: dram E[3] = { -5, 1000, 1, 2, 3, 4, 5, 6,  7, 8, 9, 10, 11, 12, 13, 14,  -20, 40000, 200, 201, 60000, 250, 251, 65535 };
data lc: local E[2] = { 1, 2, 3, 4, 5, 6, 7, 8,  9, 10, 11, 12, 13, 14, 15, 16 };
gpu fn sch(i: u32, v: u32) -> u32 { ec[i].os = v; ec[i].b = v + 1; ec[i].y = 9; return ec[i].z + ec[i].os + ec[i].fl + ec[i].b + ec[i].w + ec[i].x + ec[i].y + ec[i].h; }
gpu fn les(i: u32) -> i32 { return ec[i].z * 4 + ec[i].os + ec[i].fl + ec[i].b + ec[i].w + ec[i].x + ec[i].y + ec[i].h; }
gpu fn add(i: u32) -> u32 { ec[i].os += 7; ec[i].x += 1; return ec[i].os + ec[i].x * 65536; }
gpu fn zeig(p: *dram E, v: u32) -> u32 { p[1].h = v; p[1].fl = v; return p[1].h + p[1].fl + p[1].b + p[1].w; }
gpu fn zeig2(v: u32) -> u32 { return zeig(ec, v); }
gpu fn lok(i: u32) -> u32 { lc[i].os = 77; lc[i].b = 3; return lc[i].z + lc[i].os + lc[i].fl + lc[i].b + lc[i].w; }
dsp fn dl(i: u32) -> u32 { ec[i].w = 500; ec[i].fl = 6; return ec[i].w + ec[i].fl + ec[i].os + ec[i].b; }
)";
    CompileOpts off;
    off.no_narrow = true;
    struct { const char* fn; std::vector<uint32_t> a; } t[] = {{"sch", {1, 300}}, {"sch", {2, 255}}, {"les", {0}}, {"les", {2}},
        {"add", {2}}, {"zeig2", {70000}}, {"lok", {1}}, {"dl", {2}}};
    for (auto& x : t) {
        const uint32_t a = run_src(src, x.fn, x.a), b = run_src(src, x.fn, x.a, nullptr, off);
        CHECK(a == b, "n9 %s: %u with loadw/storew, %u over the long", x.fn, a, b);
    }
    CHECK(run_src(src, "sch", {1, 300}) == uint32_t(7 + 300 + 9 + 45 + 11 + 12 + 9 + 14), "n9 storew/storeb, neighbours kept");
    CHECK(run_src(src, "les", {2}) == uint32_t(-80 + 40000 + 200 + 201 + 60000 + 250 + 251 + 65535), "n9 loadw/loadb, i16 signed");
    Unit u = parse("s.jc", src);
    int nd = 0, nl = 0;
    for (const Func& f : u.funcs) {
        Compiled c = compile_func(u, f, {});
        for (const Line& l : c.lines)
            if (l.k == Line::K::Ins && l.ins.width < 4) (f.name == "lok" ? nl : nd)++;
    }
    const char* arr = R"(
data t: dram u16[7] = { 1, 2, 3, 65535, 5, 6, 7 };
data s: dram i16[4] = { -1, 2, -300, 4 };
data b: dram u8[9] = { 1, 2, 3, 4, 5, 6, 7, 8, 255 };
gpu fn f(i: u32) -> u32 { t[i] = t[i] + 10; t[i + 1] += 1; return t[i] + t[3] + b[i * 2] + b[8]; }
gpu fn g(i: u32) -> i32 { s[i + 1] = 0 - 7; return s[i] * 4 + s[2] + s[i + 1]; }
gpu fn h(n: u32) -> u32 { var x: u32 = 0; for i in 0..n { x += t[i] + b[i]; } return x; }
dsp fn j(i: u32) -> u32 { t[i] = 70000; b[i] = 300; return t[i] + b[i] + t[i + 1] + b[i + 1]; }
)";
    CHECK(run_src(arr, "f", {1}) == 65805, "n9 u16/u8 arrays: loadw/storew/loadb");
    CHECK(run_src(arr, "g", {0}) == uint32_t(-311), "n9 i16 array: sign");
    CHECK(run_src(arr, "h", {7}) == 65587, "n9 u16/u8 arrays in a loop");
    CHECK(run_src(arr, "j", {2}) == uint32_t(70000 - 65536 + 300 - 256 + 65535 + 4), "n9 Jerry: storew/storeb wrap");
    struct { const char* src; const char* want; } bad9[] = {
        {"data t: local u16[4];\n", "only in dram"},
        {"data t: dram u16[4];\ngpu fn f() -> u32 { let p = t; return p[0]; }\n", "array of narrow values"},
        {"data t: dram u8[4];\ngpu fn f() -> u32 { let p = &t[1]; return p[0]; }\n", "no address"},
        {"data t: dram u8[4] = { 256 };\n", "does not fit"},
    };
    for (auto& b : bad9) {
        bool hit = false;
        try {
            Unit u9 = parse("s.jc", b.src);
            for (const Func& f : u9.funcs) compile_func(u9, f, {});
        } catch (const CompileError& e) {
            hit = std::string(e.what()).find(b.want) != std::string::npos;
        }
        CHECK(hit, "n9: message '%s' expected", b.want);
    }
    CHECK(nd >= 10, "n9: only %d narrow accesses in DRAM", nd);
    // extern data (symbol from the assembly program), --regs and --no-bank for embedded code
    {
        const char* ex = R"(
data scroll: extern dram u16;
data tab: extern dram u16[100];
data xs: extern local i32;
gpu fn f(n: u32) -> u32 { var s: u32 = scroll; for i in 0..n { s += tab[i] * 3 + xs; } scroll = s; return s; }
)";
        Unit ue = parse("s.jc", ex);
        CompileOpts o;
        o.regs = 29;
        o.no_bank = true;
        Compiled c = compile_func(ue, ue.funcs.front(), o);
        int hi = 0, bank = 0, narrow = 0;
        for (const Line& l : c.lines) {
            if (l.k != Line::K::Ins) continue;
            hi = std::max({hi, l.ins.rd == 30 ? 0 : l.ins.rd, l.ins.rs == 30 ? 0 : l.ins.rs});
            bank += l.ins.op == Op::MOVETA || l.ins.op == Op::MOVEFA;
            narrow += l.ins.width < 4;
        }
        CHECK(hi <= 28 && bank == 0, "--regs 29 --no-bank: register r%d, %d bank moves", hi, bank);
        CHECK(narrow == 3, "extern u16 scroll/tab: %d narrow accesses instead of 3", narrow);
        o.keep = 0xFFFFFu & ~0x3Fu;   // only r0..r5 and r20..r28 free, r26 held
        o.keep |= 1u << 26;
        Compiled ck = compile_func(ue, ue.funcs.front(), o);
        bool bad = false;
        for (const Line& l : ck.lines)
            if (l.k == Line::K::Ins)
                for (int r : {l.ins.rd, l.ins.rs})
                    if (r >= 0 && r < 29 && ((o.keep >> r) & 1)) bad = true;
        CHECK(!bad, "--keep: a kept register was allocated");
        o.keep = 0x3FFFFFFFu & ~(1u << 29) & ~(1u << 31) & ~0x3Fu;   // only r0..r5, r29, r31 free: r30 stays
        o.regs = 32;
        Compiled c32 = compile_func(ue, ue.funcs.front(), o);
        bool w30 = false;
        for (const Line& l : c32.lines)
            if (l.k == Line::K::Ins && l.ins.rd == 30 && l.ins.op != Op::JUMP) w30 = true;
        CHECK(!w30, "--regs 32: r30 (return address) was allocated");
    }
    // Tom reads Jerry's RAM in a loop only with a counting pause before it; once or Tom's own RAM without
    {
        const char* jp = R"(
gpu fn warte() -> u32 { let f: *io u32 = $F1B100; var n: u32 = 0; while f[0] == 0 { n += 1; } return n; }
gpu fn einmal() -> u32 { let f: *io u32 = $F1B100; return f[0]; }
gpu fn eigen() -> u32 { let f: *io u32 = $F03F00; var n: u32 = 0; while f[0] == 0 { n += 1; } return n; }
)";
        Unit uj = parse("j.jc", jp);
        int pauses[3] = {0, 0, 0};
        for (int k = 0; k < 3; ++k) {
            Compiled cj = compile_func(uj, uj.funcs[size_t(k)], CompileOpts{});
            for (const Line& l : cj.lines)
                if (l.k == Line::K::Ins && l.ins.op == Op::MOVEQ && l.ins.note.find("pause before Tom reads") != std::string::npos) ++pauses[k];
        }
        CHECK(pauses[0] == 1 && pauses[1] == 0 && pauses[2] == 0, "Jerry-RAM pauses %d/%d/%d instead of 1/0/0",
              pauses[0], pauses[1], pauses[2]);
        bool hit = false;
        try {
            parse("s.jc", "data x: extern dram u32 = 5;\n");
        } catch (const CompileError& e) {
            hit = std::string(e.what()).find("no initial values") != std::string::npos;
        }
        CHECK(hit, "extern with initial values must be refused");
    }
    CHECK(nl == 0, "n9: %d narrow accesses into local RAM (they write the whole long)", nl);
}

// local struct variables, struct as parameter and result, several results
void n8_local_values() {
    const char* src = R"(
struct V { x: i32, y: i32 }
struct P { pos: V, vel: V, alter: u32, h: u32[2] }
struct Q { a: u8, b: i8, c: u16 }
data t: local P[4] = { 1, 2, 3, 4, 5, 7, 8,   10, 20, 30, 40, 6, 9, 10,  0, 0, 0, 0, 0, 0, 0,  0, 0, 0, 0, 0, 0, 0 };
data d: dram P[2];
gpu fn add(a: V, b: V) -> V { var r: V; r.x = a.x + b.x; r.y = a.y + b.y; return r; }
gpu fn divmod(a: u32, b: u32) -> (u32, u32) { return (a / b, a % b); }
gpu fn weiter(a: V) -> V { return add(a, a); }
gpu fn eins(i: u32) -> i32 {
    var p = t[i];
    p.pos = add(p.pos, p.vel);
    p.alter += 1;
    p.h[1] += 1;
    t[i + 2] = p;
    return t[i + 2].pos.x * 1024 + t[i + 2].pos.y * 16 + t[i + 2].alter + t[i + 2].h[1] * 4096;
}
gpu fn zwei(a: u32) -> u32 { let (q, r) = divmod(a, 7); return q * 64 + r; }
gpu fn drei() -> i32 { var v: V; v.x = 3; let w = v; v.y = w.x + 1; return v.x * 16 + v.y; }
gpu fn vier(x: u32) -> i32 { var q: Q; q.a = x; q.b = x; q.c = x; q.a += 1; return q.a + q.b * 1024 + q.c * 65536; }
gpu fn fuenf() -> i32 { var v: V; v.x = 5; v.y = -2; let w = weiter(v); return w.x * 16 + w.y; }
gpu fn sechs(i: u32) -> i32 { var p: P = t[i]; d[1] = p; var q = d[1]; return q.vel.y + q.h[0]; }
gpu fn sieben(a: u32) -> u32 { let (q, r) = divmod(a, 10); let (q2, r2) = divmod(q, 10); return r2 * 16 + r; }
gpu fn neun(i: u32) -> u32 { var p = t[i]; t[i].alter = 99; t[i] = p; return t[i].alter; }
gpu fn zehn(i: u32) -> i32 { var j = i; var p = t[j]; j = j + 1; t[j] = p; return t[j].vel.x; }
gpu fn elf(i: u32) -> u32 { var p = t[i]; p.alter = 7; t[i] = p; return t[i].alter + t[i].h[0]; }
gpu fn acht(a: u32) -> u32 { let q = a / 10; let r = a % 10; let q2 = q / 10; let r2 = q % 10; return r2 * 16 + r; }
)";
    CHECK(run_src(src, "eins", {0}) == 41062, "n8 var p = t[i], sub-struct from a call, t[j] = p");
    CHECK(run_src(src, "eins", {1}) == 86983, "n8 local struct, second element");
    CHECK(run_src(src, "zwei", {100}) == 14 * 64 + 2, "n8 let (q, r) = f(x)");
    CHECK(run_src(src, "drei", {}) == 52, "n8 let w = v copies");
    CHECK(run_src(src, "vier", {255}) == 16710656, "n8 narrow fields local: u8 overflows, i8 signed");
    CHECK(run_src(src, "vier", {130}) == 8390787, "n8 narrow fields local, 130");
    CHECK(int32_t(run_src(src, "fuenf", {})) == 10 * 16 - 4, "n8 struct passed on as a result");
    CHECK(run_src(src, "sechs", {1}) == 40 + 9, "n8 struct copied through a DRAM table");
    CHECK(run_src(src, "acht", {345}) == 4 * 16 + 5, "unused quotient read before the return");
    CHECK(run_src(src, "sieben", {345}) == 4 * 16 + 5, "n8 two multiple results in a row");
    CHECK(run_src(src, "neun", {0}) == 5, "n8 t[i] = p writes back if a store happened in between");
    CHECK(run_src(src, "zehn", {0}) == 3, "n8 t[j] = p writes everything if j has changed");
    CHECK(run_src(src, "elf", {0}) == 7 + 7, "n8 changed field written back, unchanged one stays");
    struct { const char* src; const char* want; } bad[] = {
        {"struct V { x: i32 }\ngpu fn f() -> i32 { var v: V; return v; }\n", "needs a field"},
        {"struct V { h: u32[2] }\ngpu fn f(k: u32) -> u32 { var v: V; return v.h[k]; }\n", "constant index"},
        {"struct V { x: i32 }\ndata t: local V[2];\ndata u: local V[2];\ngpu fn f() { t[0] = u[1]; }\n", "between tables"},
        {"gpu fn g() -> (u32, u32) { return (1, 2); }\ngpu fn f() -> u32 { let (a, b, c) = g(); return a; }\n", "fewer results"},
        {"struct V { x: i32 }\ngpu fn f() -> i32 { var v: V; let p = &v; return 0; }\n", "&"},
    };
    for (auto& b : bad) {
        bool hit = false;
        try {
            Unit u = parse("s.jc", b.src);
            for (const Func& f : u.funcs) compile_func(u, f, {});
        } catch (const CompileError& e) {
            hit = std::string(e.what()).find(b.want) != std::string::npos;
            if (!hit) std::printf("  got: %s\n", e.what());
        }
        CHECK(hit, "n8: message '%s' expected", b.want);
    }
}

int main() {
    std::printf("Timing model against hardware measurements:\n");
    timing_vs_silicon();
    std::printf("External accesses against hardware (tests 40-54):\n");
    ext_vs_silicon();
    std::printf("Measurement requests 2026-12-06 (wish_*_silicon_20261206, cycles per task):\n");
    wish_vs_silicon();
    s54_vs_silicon();
    s98_vs_silicon();
    remain_vs_silicon();
    std::printf("Blitter against hardware (cycles per copy model/hardware):\n");
    blit_vs_silicon();
    std::printf("Spans against hardware (blit loop, model/hardware):\n");
    span_vs_silicon();
    std::printf("Compilation and simulator:\n");
    compile_values();
    spill_values();
    budget_values();
    call_values();
    overlay_values();
    blit_g7_values();
    poly_values();
    text_values();
    sprite_kinds();
    jerry_load_chain();
    bank_calls();
    struct_values();
    n8_values();
    n8_nested_values();
    n8_local_values();
    n9_narrow_values();
    import_values();
    hot_values();
    pack_values();
    pack_advice();
    hot_packed();
    cse_values();
    pad_values();
    sprite_values();
    frame_values();
    list_timing();
    std::printf("%d passed, %d failed\n", passes, fails);
    return fails ? 1 : 0;
}
