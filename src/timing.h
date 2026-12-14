// Timing model of the JRISC core (Tom and Jerry). Conditions instead of pipeline stages: for each instruction the earliest issue clock from
// register readiness, write port, flags, memory unit, divider, jump target and (from stage 2) the external bus.
//
// Sources: measurements on real Tom and Jerry (the same core in both) and the same
// conditions as the jagemu emulator. The acceptance run checks every number against jagrun and, where measured,
// against the hardware tables (cost-model.md).
//
// Internal time unit: hundredth of a clock (kC per clock). External accesses are averages including refresh and
// bus hand-over (16.3 clocks, not 16).
#pragma once
#include <cstdint>
#include <utility>
#include <vector>
#include "mir.h"

namespace jc {

constexpr int64_t kC = 100;  // hundredths per clock

// Timing model of the later measurement round; false with JC_MODELL=alt (the earlier state, as in jagemu before the switch)
bool model_s10();
extern bool g_planning;  // the scheduler is computing (JC_PLAN)
int model_level();  // 0 old, 1..4 later refinements (JC_MODELL=alt|e23|e26|e28|e113)

struct TimingConsts {
    // Write times after the issue clock I (clocks)
    int alu_write = 2;     // "add chain" 1.97, "add reading target of i-2" 1.00
    int move_write = 2;    // "move, then addq on its target" 1.47
    int move_bypass = 1;   // "move chain" 1.00 (a MOVE reads MOVE results after 1)
    int moveq_write = 1;   // "moveq and add alternating" 1.50
    int load_write = 2;    // "load, value used by the next instruction" 1.50 (2 clocks until the value)
    // Memory unit
    int store_busy = 2;    // "store simple, back to back" 1.97; "store + addq" 1.00
    int store_data = 1;    // "addq rN, then store rN" 1.97 (STORE reads its data one clock later)
    int load_busy = 1;     // "load + 3 addq" 1.00; a load occupies the memory unit for one clock
    // Jumps: target I + n after the jump (slot in between is free)
    int jr_target = 5;     // "jr taken + nop" 2.50 per instruction, "the jump costs 4"
    int jump_target = 4;   // "movei, jump (Rn) taken, nop" 2.33, "the jump costs 3"
    int flag_latency = 2;  // addc/subc 2.94; conditional jump after cmp
    // Divider
    int div_write = 16;    // "17 cycles until the quotient" (from the instruction before), 19 per DIV used immediately
    int div_queue = 5;     // "two div back to back 20 each"
};

// Where an access goes (iss.cpp determines it from the address; the scheduler takes it from Ins::space).
enum class Region : uint8_t {
    Local,     // own local RAM and own registers (Tom: also blitter registers, "B_CMD 3")
    Dram,      // main memory (2 KB pages at MEMCON2 $35CC)
    TomIo,     // Tom's registers except blitter/GPU (VC); for Jerry also blitter registers
    Rom,       // cartridge ($800000-$DFFFFF)
    OtherRam,  // local RAM of the other core
    JerryIo,   // Jerry's peripherals ($F10000-$F19FFF, timers, JINTCTRL)
};

struct MemAcc {
    Region region = Region::Local;
    bool miss = false;  // DRAM page change
    bool word = false;  // LOADW
};

// External accesses per core (hundredths of a clock, quiet bus: one STOP object, 68000 waits).
struct ExtConsts {
    // Load that must first take over the bus: issue until the value is in the register (measured)
    int64_t lat_dram, lat_tomio, lat_tomio_word, lat_rom, lat_rom_word, lat_other;
    int64_t miss;          // page change additionally
    int64_t ret;           // bus end to register (Tom 7, Jerry 11)
    int64_t take;          // taking over the bus from the idle 68000
    // Store: memory unit free after ... (bus held / bus taken over)
    int64_t st_held, st_taken, st_blit;
    int64_t st_gap1;       // STORE after STORE with exactly one instruction in between (0: bus not held)
    int64_t hold;          // the core still holds the bus for this long after an access
    int64_t st_load;       // a load after a STORE to the outside waits until I + st_load (bus taken over)
    int64_t st_refresh;    // mean delay per taken-over STORE caused by refresh (even when it does not stall)
    // word/byte from DRAM, surcharge for indexed load, indexed STORE (0: as simple),
    // page change of a load directly after a STORE
    int64_t lat_dram_word, ld_idx, st_idx, miss_st;
};
const ExtConsts& ext_consts(bool dsp);

// Blitter driven by Tom, one line, 32-bit pixels in phrase mode.
// Line buffer $F00800..$F01FFF (also through +$8000), CLUT $F00400..$F007FF (512 bytes, $F00600 repeats $F00400);
// CLUT + $8000 ($F08400..$F087FF) is no write path: the blit runs, the CLUT keeps its old contents.
enum class BlitMem : uint8_t { Dram, Rom, TomRam, TomMirror, JerryRam, LineBuf, LineBufMirror, Clut, ClutMirror, Other };
BlitMem blit_mem(uint32_t a);
const char* blit_mem_name(BlitMem m);
// Clocks (hundredths) per longword and fixed per blit from the STORE to B_CMD until "done" (without Tom's instructions).
// false: path not measured (why says which).
// same_page: source and destination in the same 2 KB DRAM page
bool blit_cost(BlitMem src, BlitMem dst, bool fill, int64_t& per_long, int64_t& fixed, const char*& src_note,
               bool same_page = false);
extern int64_t blit_fixed_adjust, blit_long_adjust;  // calibration aid (hundredths), otherwise 0
// spread the span end evenly over one polling round (true); jccheck spreads it itself when calibrating (false)
extern bool blit_span_spread;

// Spans on images (one line, Tom drives), kinds according to the hardware tables (fill, Z buffer, direction,
// ROM speed, copy).
enum class SpanMode : uint8_t { Fill, Gouraud, ZGouraud, Texture, Copy, CopyKey };
// Clocks (hundredths) per pixel and fixed per span (without Tom's instructions); bits pixel depth, src memory of the source
// (texture, copy), dsta2: destination is A2. false: kind not measured.
// dst: memory of the destination (DRAM; line buffer and CLUT at 16 bits)
bool span_cost(SpanMode m, int bits, BlitMem src, bool dsta2, int64_t& per_px, int64_t& fixed, const char*& note,
               BlitMem dst = BlitMem::Dram);

enum class Stall : uint8_t {
    None, Port, Reg, RegLoad, RegDiv, RegMove, StoreData, Mem, Flags, DivQueue, Jump, RegExt, Bus, Count
};
const char* stall_name(Stall s);

struct IssueInfo {
    int64_t at = 0;        // issue clock (hundredths)
    int64_t stall = 0;     // wait before this instruction (hundredths)
    Stall cause = Stall::None;
    bool wport_wait = false;  // moveq waited at the write port (its write-back does not occupy a read port)
};

class TState {
public:
    TimingConsts k;
    bool dsp = false;      // Jerry (cost of external accesses)

    // Earliest issue clock of the instruction and cause of the wait.
    IssueInfo probe(const Ins& in, const MemAcc* acc = nullptr) const;
    // Issue an instruction (at the clock of probe). taken: jump taken (JUMP/JR only). acc: target of a LOAD/STORE
    // (if missing, Ins::space applies: local RAM or DRAM without a page change).
    IssueInfo commit(const Ins& in, bool taken, const MemAcc* acc = nullptr);
    // Clock at which the next instruction can be issued at the earliest (jump target included), hundredths.
    int64_t next() const { return next_; }
    // Wait caused by a taken jump target at the last instruction (for attribution in the report).
    int64_t last_jump_wait() const { return jump_wait_; }

private:
    static constexpr int64_t kPending = INT64_MAX / 4;
    int64_t ready(int r) const { return size_t(r) < ready_.size() ? ready_[size_t(r)] : 0; }
    int64_t bypass(int r) const { return size_t(r) < bypass_.size() ? bypass_[size_t(r)] : 0; }
    WClass wclass(int r) const { return size_t(r) < wcls_.size() ? wcls_[size_t(r)] : WClass::None; }
    bool is_ext(int r) const { return size_t(r) < ext_.size() && ext_[size_t(r)]; }
    void write(int r, int64_t at, int64_t byp, WClass c, bool port, bool ext = false, int kind = 0);
    bool port_ok(int64_t I, const int* reads, int n, bool store = false, bool mv = false) const;
    int div_latency() const;
    int64_t local_after_store() const;
    int div_queue() const;
    bool mv2_cond(const Ins& in) const;  // move after two ALU instructions in consecutive clocks

    std::vector<int64_t> ready_, bypass_;
    std::vector<WClass> wcls_;
    std::vector<bool> ext_;
    // Write-backs (clock, register | kind << 16) for the port rule; kind: 0 other, 1 ALU with one register read,
    // 2 ALU with two, 3 move, 4 moveq, 5 moveq after waiting at the write port
    std::vector<std::pair<int64_t, int>> writes_;
    int64_t next_ = 0, mem_free_ = 0, flag_ready_ = 0, div_done_ = -100000;
    int64_t idx_hold_ = 0;  // after an indexed STORE: earliest clock of the next instruction except nop
    bool mem_ext_ = false;     // the memory unit waits for an external access
    bool prev_ext_ = false;    // the previous instruction was an external access (Tom holds the bus)
    int since_ext_store_ = 99;       // instructions since Tom's last STORE to the outside
    int64_t tom_store_at_ = -100000; // issue clock of Tom's last STORE to the outside
    bool prev_ext_st_ = false, prev2_ext_st_ = false;  // the previous / the one before was a STORE to the outside
    bool prev_alu_ = false, prev2_alu_ = false;  // the two previous instructions wrote through the ALU
    int prev_rd_ = -1, prev2_rd_ = -1;           // ...and wrote these registers
    // data register and issue clock of a simple STORE if it was the previous instruction
    int st_rd_ = -1;
    int64_t st_at_ = -100000;
    int ext_fed_rd_ = -1;  // the previous instruction wrote this register through the ALU and waited for a load from outside
    int64_t prev_alu_at_ = -100000, prev2_alu_at_ = -100000;  // their issue clocks
    int mv2_reg_ = -1;  // register that a move after two ALU instructions wrote against an ALU write-back
    int64_t mv2_at_ = -100000;  // its issue clock
    int div_rs_ = -1;   // divider of the last div
    Op bank_op_ = Op::NOP;      // the previous instruction was moveta/movefa
    int64_t bank_at_ = 0;       // its issue clock
    int bank_alt_ = -1;         // its register of the other bank
    int64_t bank_late_ = 0;     // earliest clock of the next movefa after a moveta with an early value
    int64_t bus_done_ = -100000;
    int64_t load_free_ = 0;    // earliest load after a STORE to the outside
    int64_t ext_load_ret_ = -100000;  // Jerry: clock at which the last load to the outside has its value
    int64_t ext_store_at_ = -100000;
    bool ext_store_slow_ = false;     // Jerry STORE to the outside on a bus that is not held
    bool last_ext_store_ = false;     // the last access to the outside was a STORE  // issue clock of the last STORE to the outside (Jerry: local load after it)
    int64_t refresh_tax_ = 0;  // refresh surcharge of the STORE that was just issued
    bool slot_ = false, slot_taken_ = false;
    int64_t jump_at_ = 0;
    int jump_len_ = 0;
    int64_t jump_wait_ = 0;
};

}  // namespace jc
