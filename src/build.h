// Program build: from a jc source a complete Jaguar program with its own
// 68000 start-up, loading of the RISC images, mailboxes in local RAM and a fixed call interface for 68000 code
// (also gcc C). No code from lab frames, Virtual Jaguar or the Atari BIOS.
#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include "program.h"

namespace jc {

// Mailbox at the end of local RAM: [0] function, [1..8] arguments r0..r7, [9] result r0, [10..11] free.
constexpr uint32_t kMboxGpu = 0xF03FD0, kMboxDsp = 0xF1CFD0;

struct BuildOpts {
    bool start = true;  // own entry jc_start at $4000 (otherwise only a library for foreign 68000 code)
};

// one iteration of `frame` in the simulator
struct FrameStat {
    double cycles = 0, bus = 0;           // cycles of the iteration without waiting; of those waiting for bus and load values
    int64_t loads = 0, stores = 0, blits = 0;
    double blit = 0;                      // cycles the blitter ran
    int top_line = 0;                     // most expensive source line
    double top_cycles = 0;
};

struct BuildMain {
    std::vector<FrameStat> frames;        // the first frames (at most kIssFrames)
    int frame_fields = 0;                 // fields per iteration
    // share of the OP on the bus in a display line, cycles from the start of an iteration (VBL) to the first
    // display line and the duration of the frame; bus times stretch only there
    double op_line = 0, disp_from = 0, disp_len = 0;
    // GPU cycles from the VBL interrupt until the 68000 has written the list and enabled INT2 (Tom's DRAM accesses
    // wait until then, the iteration begins after it), without the OP's stretch
    double vbl68 = 0;
    double op_share = 0;                  // share of the bus that the OP takes over a field (0 to 1)
    uint32_t frame_begin = 0, frame_wait = 0;  // addresses: first instruction of the iteration, first one of the wait
    Cpu cpu = Cpu::Gpu;
    std::string func;
    double cycles = 0;     // simulator, one call
    uint32_t r0 = 0;
    std::vector<std::string> hw;
    bool ok = true;
    bool endless = false;  // main does not return (game loop)
    int irq = -1;          // handler: source
    std::string err;
};

struct Build {
    std::string asm_text;   // rmac source: 68000 start-up, runtime, RISC images, data
    std::string header;     // C header for 68000 code (gcc): addresses and calls
    std::string map;        // addresses for lookup (jagrun --peek)
    std::vector<Program> progs;  // one image per RISC (for .jdb)
    std::vector<BuildMain> mains;
    uint32_t olist = 0;     // screen: two object lists (32 bytes each) in DRAM, 0 = no image
    std::string list_warning;  // object list not written before the first display line (empty: fits)
    std::string frame_report;  // frame budget as text (empty without frame)
    uint32_t result = 0;    // result block in DRAM: 'JCOK', r0 GPU main, r0 DSP main, number of runs
};

// cycles of the slowest iteration of frame with the OP's bus share
double frame_cost(const BuildMain& bm);
double frame_with_op(const BuildMain& bm, const FrameStat& f);

// time of the object processor per line against its budget (text for .map and the advisor); empty without screen
std::string op_budget(const Unit& u);

Build make_build(const Unit& u, const std::vector<Compiled>& fs, const BuildOpts& o, const std::string& src_name);

}  // namespace jc
