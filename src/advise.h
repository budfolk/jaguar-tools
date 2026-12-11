// Advisor: profiles and what-if runs from the simulator and the measured values,
// A/B against the runner through the advisor script.
#pragma once
#include <string>
#include "program.h"

namespace jc {

// What-if placement: move the DRAM data NAME into local RAM; pointer arguments *dram of the test functions that get
// NAME become *local. Error (CompileError) if NAME is not DRAM data.
void apply_local(Unit& u, const std::string& name);

struct Advice {
    std::string md;      // Report
    std::string ab;      // Lines for the advisor script: "LOCAL name gain" per placement suggestion
};

// text: source text (the what-if runs recompile it); autov: variant choice as without --no-auto
Advice advise(const std::string& file, const std::string& text, const CompileOpts& o, bool autov);

}  // namespace jc
