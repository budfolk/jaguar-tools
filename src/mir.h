// MIR: JRISC instructions with virtual or real registers. The table describes for each instruction what it reads, writes
// and how it is emitted; timing rules are in timing.h, values in the simulator (iss.cpp).
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace jc {

enum class Cpu : uint8_t { Gpu, Dsp };

enum class Op : uint8_t {
    ADD, ADDQ, ADDQT, SUB, SUBQ, SUBQT, NEG, AND, OR, XOR, NOT, BTST, BSET, BCLR, MULT, IMULT, DIV, ABS,
    SH, SHA, SHLQ, SHRQ, SHARQ, ROR, RORQ, CMP, CMPQ, SAT8, SAT16, SAT24, SAT16S, SAT32S, MIRROR, NORMI,
    IMULTN, IMACN, RESMAC,
    MOVE, MOVEQ, MOVEI, MOVEPC, LOAD, LOADW, STORE, JUMP, JR, NOP,
    MOVETA, MOVEFA,  // other register bank: moveta rs,rd writes rd of the other bank, movefa rs,rd reads rs there
    CALL,            // real call of sym; idx = number of arguments in r0.., imm = mask of the registers
                     // the callee overwrites. Output: movei #sym,r29; move pc,r30; jump T,(r29); addqt #6,r30
    Count
};

// Operand form in rmac syntax.
enum class Form : uint8_t {
    RR,     // op rs,rd
    QR,     // op #n,rd
    R,      // op rd
    MOVEI,  // movei #wert,rd
    PC,     // move pc,rd
    LOAD,   // load (rs),rd
    STORE,  // store rd,(rs)
    JUMP,   // jump cc,(rs)
    JR,     // jr cc,ziel
    NONE,   // nop
};

// Timing class of a write (timing.h).
enum class WClass : uint8_t { None, Alu, Move, MoveQ, Load, Div };

struct OpInfo {
    const char* name;
    Form form;
    bool reads_rs, reads_rd, writes_rd;
    bool flags_out;   // sets Z/N/C
    WClass wclass;
    int words;        // instruction words = output clocks (movei: 3)
    int qmin, qmax;   // range of the immediate (QR)
    bool gpu, dsp;    // which core has it
};

const OpInfo& info(Op op);

// Condition codes (rmac names, bit mask per the TRM).
namespace cc {
constexpr int T = 0, NE = 1, EQ = 2, CC = 4, CS = 8, PL = 0x14, MI = 0x18;
}
int cc_invert(int c);           // EQ<->NE, CC<->CS, PL<->MI; -1 if there is no inverse
const char* cc_name(int c);

constexpr int kVirt = 64;       // registers >= kVirt are virtual
constexpr int kRet = 30;        // return address
constexpr int kAllocMax = 19;   // r0..r19 are allocated by the compiler
constexpr int kCallReg = 29;    // jump target of a real call
constexpr uint32_t kClobberAll = 0x000FFFFFu | (1u << kCallReg) | (1u << kRet);  // unknown callee

struct Ins {
    Op op = Op::NOP;
    int rs = -1, rd = -1;
    int32_t imm = 0;
    int cc = 0;
    int target = -1;            // JR/MOVEI: block number
    std::string sym;            // MOVEI #sym
    int line = 0;               // source line (0 = none)
    std::string note;           // comment in the output (e.g. reason for an erratum workaround)
    bool guard = false;         // inserted by the erratum guard
    bool flags_used = false;    // sets the flags for the block's conditional jump
    uint8_t space = 0;          // LOAD/STORE: 0 local RAM, 1 DRAM, 2 IO (the planner's assumption, timing.h)
    bool remain = false;        // Loading REMAIN or writing DIVCTRL: after everything before it (DIV, quotient read), before any later DIV
    bool glue = false;          // the next instruction must follow directly (Jerry STORE + load)
    int8_t idx = 0;             // LOAD/STORE (r14+n)/(r15+n): offset n in longwords 1..32, rs is r14 or r15
    uint8_t width = 4;          // LOAD/STORE 1 = loadb/storeb, 2 = loadw/storew (DRAM only, never with idx)

    const OpInfo& in() const { return info(op); }
    bool reads(int r) const;
    bool writes(int r) const { return in().writes_rd && rd == r; }
    int nreads(int* out) const; // read registers in the core's order (data before address for STORE)
    bool is_branch() const { return op == Op::JUMP || op == Op::JR; }
};

inline Ins mk(Op op, int rs, int rd, int32_t imm = 0) {
    Ins i;
    i.op = op;
    i.rs = rs;
    i.rd = rd;
    i.imm = imm;
    return i;
}

}  // namespace jc
