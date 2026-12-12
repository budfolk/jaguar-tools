// Machine-level function: basic blocks with JRISC instructions (MIR), first with virtual, after allocation with real
// registers.
#pragma once
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>
#include "front.h"
#include "mir.h"

namespace jc {

struct Block {
    int id = 0;
    std::vector<Ins> ins;  // body without the jump
    enum class Term : uint8_t { Fall, Jump, Cond, Ret } term = Term::Fall;
    int cc = 0;
    int taken = -1, next = -1;  // Cond: to taken on cc, else next; Jump: taken; fall-through: next
    int flagdef = -1;           // index into ins that sets the flags for Cond
    int jreg = -1;              // jump through a register (vreg with the address of taken), else jr
    int line = 0;
    int depth = 0;              // loop depth
    bool loop_latch = false;    // backward jump of a loop
    // after scheduling: body in output order, then jump and slot (if there is a jump)
    std::vector<Ins> seq;
    int sched_cycles = 0;       // estimated clocks per iteration (scheduler)
};

struct CompileOpts {
    bool hoist = true;          // keep constants (movei) and loop addresses in registers
    bool schedule = true;       // instruction scheduling with the timing model
    bool jump_reg = true;       // backward jump through a register (jump 3 instead of jr 4)
    bool unroll = false;        // unroll simple counting loops twice (the variant choice decides)
    bool induce = true;         // p[i] in for loops through running pointers
    bool bank_const = false;    // under pressure keep jump targets and movei constants in bank 1 instead of reloading
    bool cse = true;            // reuse common subexpressions in the block (address, load, computation)
    bool no_prov = false;       // do not use the pointer origin (let s = &src[i]) when holding after a store
    bool no_shared = false;     // shared loop pointer in r14/r15 for several fields of one element
    bool no_hoistld = false;    // do not hoist fixed loads from local tables in front of the loop
    uint32_t keep = 0;          // --keep
    int regs = 0;               // --regs N (21..32, r30 stays free), 0 = r0..r19
    bool no_bank = false;       // never spill to bank 1 (the surrounding assembler program keeps state there)
    bool no_narrow = false;     // read/write u8/u16 fields in DRAM tables through a longword (old rule)
    bool no_purecall = false;   // mac/mul16/... delete held values like a call (old rule)
    bool hold_local = false;    // hold loads from local RAM within the block (variant; the default never held them)
    bool index = false;         // only read pointers and data fields with fixed indexes through r14/r15 (r14+n)
    std::vector<int> far;       // blocks whose forward jump does not fit in jr (layout reports them)
};

struct MFunc {
    std::string name;
    Cpu cpu = Cpu::Gpu;
    Type ret;
    int nparams = 0;
    int line = 0, end_line = 0;
    std::vector<Block> blocks;  // in layout order after layout_blocks()
    int nvregs = kVirt;
    std::map<int, Op> vdef;     // vreg -> instruction that produced it (only those written once)
    std::set<int> div_regs;     // vregs that a DIV writes (TRM bug 25: do not merge through a MOVE)
    std::vector<std::string> inlined;  // embedded jc functions
    std::vector<std::string> calls;    // jc functions called for real
    std::vector<std::string> notes;  // notes for the report
    std::vector<std::string> guards; // inserted erratum workarounds (report)
    bool bank_spill = true;     // spill into the other bank (false: interrupt handler on the core, local RAM)
    bool bank_const = false;    // from CompileOpts
    int bank_consts = 0;        // this many constants are already in the bank
    int bank_base = 0;          // first own slot in the other bank (callers sit below)
    int spill_slots = 0;        // spilled values in the other bank (registers 0..31)
    int spill_local = 0;        // spilled values in local RAM (longwords NAME_spN)
    uint32_t keep = 0;          // --keep r,r: registers the caller keeps (never allocated)
    int alloc_max = kAllocMax;  // highest allocated register (--regs N: r0..rN-1, embedded in an assembler program)
    Block& blk(int id);
    int index_of(int id) const;
    std::string label(int id) const { return name + "_L" + std::to_string(id); }
};

MFunc codegen(const Unit& u, const Func& f, const CompileOpts& o);
uint32_t call_clobber(const std::string& name);  // program.cpp
void layout_blocks(MFunc& f, const CompileOpts& o);  // sched.cpp: unreachable code, empty blocks, jump forms
void schedule(MFunc& f, const CompileOpts& o);   // sched.cpp
// sched.cpp: reorder a straight block without jumps (assembler optimizer); costs in hundredths of a clock (kC in timing.h)
std::vector<int> sched_block(const std::vector<Ins>& v, bool dsp, bool mem_order);
int64_t block_cost(const std::vector<Ins>& v, bool dsp);
bool regalloc(MFunc& f, std::string& why);       // regalloc.cpp: false if the registers are not enough

}  // namespace jc
