// Measurement frame: builds a measurement program from the test lines (same format as the lab's main.s and its
// RISC generator) plus a prediction from the simulator.
#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include "program.h"

namespace jc {

constexpr int kPasses = 256;  // 256 iterations

struct Pred {
    int k = 0;                 // test number in the measurement program (0 = empty loop)
    std::string func, text;
    int line = 0;
    double loop = 0;           // cycles of the 256 iterations (simulator, from the return of t_start to t_end)
    double one = 0;            // cycles of one iteration (separate run with r20 = 1)
    uint32_t r0_last = 0, r0_first = 0;
    bool has_expect = false;
    uint32_t expect = 0;
    IssResult first;           // run with one call (report)
    int passes = kPasses;      // iterations of this test
    int empty = 0;             // number of the empty loop with the same number of iterations
};

struct Harness {
    Program prog;
    std::string text;          // complete .s file
    std::vector<Pred> preds;   // [0] empty loop; empty loops for other iteration counts (func empty) at the end
};

// cycles per call: (test - empty loop with the same iteration count) / iterations
inline double per_call(const Harness& h, const Pred& p) {
    return (p.loop - h.preds[size_t(p.empty)].loop) / p.passes;
}

Harness make_harness(const Unit& u, const std::vector<Compiled>& fs, Cpu cpu);

// Automatic choice of variants: compile each function in several variants
// (basic form, unrolled, without pointer induction, without scheduler) and take the one with the fewest cycles over its
// test lines (simulator, 256 iterations like the measurement). Without a test line the basic form stays.
std::vector<Compiled> compile_auto(const Unit& u, const CompileOpts& base);

}  // namespace jc
