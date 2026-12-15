// Output program: lines (labels, instructions, data) with addresses, rmac text, symbol and line table (.jdb),
// simulator (iss.cpp) and measurement frame (harness.cpp).
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>
#include "front.h"
#include "mfunc.h"
#include "timing.h"

namespace jc {

struct Line {
    enum class K : uint8_t { Label, Ins, Long, Comment, Raw, Align } k = K::Raw;
    std::string text;      // label, comment, raw text
    Ins ins;
    uint32_t value = 0;    // Long
    uint32_t addr = 0;
    std::string func;      // jc function (empty: measurement frame)
    int block = -1;        // block of the function (for jr reach)
    bool global = false;   // label with :: (visible to rln)
    int ovl = 0;           // > 0: line of the overlay with this number (address in the overlay area)
};

// Data in DRAM: fixed addresses from kDramData (free in the lab frame: its loader uses $180000 and up, its main.s
// RES/VAL $1F0000/$1F8000), so that simulator and real console see the same pages (page changes).
constexpr uint32_t kDramData = 0x100000, kDramDataEnd = 0x180000;
struct ExtData {
    std::string name;
    uint32_t addr = 0;
    std::vector<uint32_t> v;
};

// overlay (code in DRAM, blitted into the overlay area of local RAM before the call)
struct Overlay {
    std::string func;
    int id = 0;          // 1.. (jc_ovl_cur: 0 = none loaded)
    uint32_t img = 0;    // image in DRAM (phrase boundary)
    uint32_t bytes = 0;  // length (multiple of 8, phrase mode)
};

struct Program {
    Cpu cpu = Cpu::Gpu;
    uint32_t org = 0;
    std::vector<Line> lines;
    std::vector<ExtData> ext;  // DRAM data (the measurement frame copies the initial values before the tests)
    std::map<std::string, uint32_t> labels;
    uint32_t end = 0;
    std::vector<Overlay> ovls;
    uint32_t ovl_area = 0;      // start of the overlay area (after assign; end = end of the area)
    const char* ovl_sfx() const { return cpu == Cpu::Dsp ? "_j" : ""; }   // jc_ovl_area_j etc. for Jerry
    uint32_t ovl_img_base = 0;  // first image in DRAM (phrase boundary)
    // Frame budget in the simulator. vbl_ctl: address of NAME_ctl (0 = no screen); the simulator counts there
    // a field every 442780 cycles like the VBL ([1] counter, [2] displayed buffer). frame_*_line: lines of the
    // two helper statements of `frame` (0 = none)
    uint32_t vbl_ctl = 0;
    bool vbl_dbl = false;
    int frame_begin_line = 0, frame_wait_line = 0;

    void label(const std::string& n, bool global = false);
    void ins(const Ins& i, const std::string& func = {}, int block = -1);
    void op(Op o, int rs, int rd, int32_t imm = 0);  // measurement frame
    void longw(uint32_t v);
    void comment(const std::string& c);
    void raw(const std::string& r);
    void align4();
    void align8();
    void assign();  // addresses; then labels
    std::string text(const Unit* u) const;      // without overlay lines
    std::string ovl_text(const Unit* u, int id) const;  // only the lines of one overlay
    std::string body(const Unit* u, int ovl) const;
};

std::string ins_text(const Ins& i);

// A compiled function with its code (lines) and knowledge for the report.
struct Compiled {
    const Func* src = nullptr;
    MFunc mf;
    CompileOpts opts;
    std::vector<Line> lines;  // from the function label
    int retries = 0;
    std::string variant;      // chosen variant (compile_auto), empty: as given
    std::vector<std::pair<std::string, double>> tried;  // variant -> cycles of the test lines (< 0: discarded)
    std::string why;          // reason for the choice
    // valid variants with cycles of the test lines (sum) and bytes, for the size budget
    struct Alt {
        std::string name;
        double cycles = 0;
        uint32_t bytes = 0;
        std::vector<Line> lines;
        MFunc mf;
        CompileOpts opts;
    };
    std::vector<Alt> alts;
};

uint32_t code_bytes(const Compiled& c);  // bytes of the function in local RAM (instructions and storage)
// Swap variants so that the functions of a core occupy at most budget bytes; each step picks the
// swap with the fewest extra cycles per saved byte. false: does not fit even with the smallest variants.
bool fit_budget(std::vector<Compiled>& fs, Cpu cpu, uint32_t budget, std::string& report);

Compiled compile_func(const Unit& u, const Func& f, const CompileOpts& base);
// mask of the registers that function name overwrites (before its compilation: all r0..r19, r29, r30)
uint32_t call_clobber(const std::string& name);
// recompile callers until their masks match the chosen callees; reports cycles
void settle_calls(const Unit& u, std::vector<Compiled>& fs);
void guard(MFunc& f);  // error guard after allocation (TRM bugs 13/25, slot rules)
// Late writers: how many late loads/DIVs see their destination overwritten before anyone reads it
int late_violations(const MFunc& f);
void append(Program& p, const Compiled& c);
void append_data(Program& p, const Unit& u, Cpu cpu);
// Append the overlay functions of this core (lines with ovl > 0) and place their images in DRAM after the data
// (address from after); plus the word jc_ovl_cur in local RAM. Before assign().
void append_overlays(Program& p, const std::vector<Compiled>& fs, Cpu cpu, uint32_t after);
// first free DRAM address after the data (phrase boundary)
uint32_t dram_end(const Program& p);

// simulator
struct IssStats {
    double cycles = 0;
    int64_t instrs = 0, ext_loads = 0, ext_stores = 0, page_misses = 0;
    double blit_cycles = 0;  // cycles the blitter ran
    int64_t blits = 0, blit_overlap = 0;  // blits; bus accesses of the core while the blitter ran (not in the model)
    double bus = 0;  // cycles that loads/stores to the outside cost (waiting for bus and load value)
    double stall[size_t(Stall::Count)] = {};
    std::map<std::pair<std::string, int>, double> by_line;   // (function, line) -> cycles
    std::map<std::pair<std::string, int>, double> stall_line;  // (function, line) -> wait cycles
    std::map<std::pair<std::string, int>, Stall> stall_cause;   // most frequent cause per line (the last big one)
};
struct IssResult {
    bool ok = true;
    std::string err;
    uint32_t r[32] = {};
    IssStats st;
    std::vector<std::string> hw;  // emulated hardware errors that would have taken effect
    // state of the count at the start of each iteration of `frame` and on entering its wait
    std::vector<IssStats> frame_begin, frame_end;
    std::map<uint32_t, uint32_t> ext_out;  // with IssOpts: memory outside local RAM at the end
    int jobs = 0;                          // jobs for Jerry
};
// Jobs for Jerry in the simulator. Tom writes D_CTRL with DSPINT0: on_dsp_int runs Jerry on the
// DRAM state of that moment and returns Jerry's writes with their time after the trigger (hundredths);
// Tom sees them only from then on. For Jerry's run: start state, labels in local RAM, end after a STORE.
struct IssJobWrite {
    int64_t after = 0;
    uint32_t addr = 0, value = 0;
};
struct IssOpts {
    const std::map<uint32_t, uint32_t>* ext = nullptr;   // memory outside local RAM instead of p.ext
    std::vector<std::pair<uint32_t, uint32_t>> ram;      // longwords in local RAM before the start
    uint32_t stop_store = 0;                             // run ends after a STORE to this address
    std::function<std::vector<IssJobWrite>(const std::map<uint32_t, uint32_t>&)> on_dsp_int;
};
constexpr int kIssFrames = 8;          // the simulator runs this many frames, then stops
constexpr int64_t kFieldCycles = 442780;  // NTSC: 524 half lines of 845 cycles, 60.05 Hz
IssResult run_iss(const Program& p, const std::string& from, const std::string& to, const uint32_t* init_regs,
                  int64_t max_steps = 50'000'000, const IssOpts* opts = nullptr);

}  // namespace jc
