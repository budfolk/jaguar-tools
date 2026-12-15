#include "timing.h"
#include <cstdint>
#include <algorithm>
#include <cstdlib>
#include <string>

namespace jc {

// Timing model fitted to hardware measurements of Tom and Jerry, with a pair matrix for consecutive instructions.
// JC_MODELL=alt computes like the earliest model stage, e23/e26/e28/e113 like the later stages,
// for comparison with older jagrun results.
static int parse_level(const char* e, int dflt) {
    if (!e) return dflt;
    const std::string s(e);
    if (s == "alt") return 0;
    if (s == "e23") return 1;
    if (s == "e26") return 2;
    if (s == "e28") return 3;
    if (s == "e113") return 4;
    return dflt;
}
bool g_planning = false;
int model_level() {
    static const int m = parse_level(std::getenv("JC_MODELL"), 4);
    // JC_PLAN: the scheduler computes with this stage, the prediction with JC_MODELL. Default is e26:
    // code planned that way was measured on hardware; code planned with e28 promises dot -12 % and fxsum
    // -7 % exactly where e28 still computes too cheaply, until it is measured.
    static const int p = std::min(m, parse_level(std::getenv("JC_PLAN"), 2));
    return g_planning ? p : m;
}
bool model_s10() { return model_level() >= 1; }

// External accesses, quiet bus (hundredths of a clock). Load: "used at once" of the hardware tables minus 1 (the
// using instruction). Hand-over and bus time: DERIVED from "load DRAM used" and "2 loads DRAM, then both used"
// with ret as in jagemu (ext_return): Tom 16.28 / 20.38 per pair, Jerry 28.44 / 40.57 per pair.
const ExtConsts& ext_consts(bool dsp) {
    static const ExtConsts tom{
        1528,   // lat_dram: measured 260.53 / 16 = 16.28 per load+cmpq
        1525,   // lat_tomio: as loadw VC (longword from Tom's registers not measured, ASSUMPTION)
        1525,   // lat_tomio_word: loadw VC 260.02 / 16 = 16.25
        2338,   // lat_rom: load ROM 390.02 / 16 = 24.38
        1726,   // lat_rom_word: loadw ROM 292.13 / 16 = 18.26
        2544,   // lat_other: load Jerry RAM 423.12 / 16 = 26.44
        198,    // miss: 292.18 / 16 = 18.26 against 16.28
        700,    // ret: jagemu ext_return
        518,    // take: chosen so that the 2-loads-both-used test gives 20.38 per pair
        420,    // st_held: store DRAM simple 134.55 / 32 = 4.20
        792,    // st_taken: store + 3 addq 59.45 per 8 groups (the surcharge st_refresh disappears in the wait there; the last STORE overlaps
                //           the loop end)
        200,    // st_blit: Tom writes blitter registers like local RAM (1.97)
        461,    // st_gap1: store; addq per pair 36.88 / 8 = 4.61 (movei; store 4.83); Tom holds the bus
        200,    // hold: jagemu ext_linger Tom
        928,    // st_load: store DRAM; n addq; load DRAM; cmpq 20.38 per sequence for n = 0..4 (earlier rounded to 20; before that 8.90)
        18,     // st_refresh: DERIVED from jagemu (trace of a fill loop: 11 clocks per iteration, 1 % of the STOREs hit
                // a refresh and wait 23 to 37 clocks, mean +0.18)
        1528,   // lat_dram_word: loadb/loadw DRAM 16 as load
        172,    // ld_idx: load (r14+n) DRAM 18 instead of 16.28
        1219,   // st_idx: store (r14+n) DRAM back to back 12 (simple 4)
        400,    // miss_st: store; load other page 24 instead of 20 per pair
    };
    static const ExtConsts jerry{
        2744,   // lat_dram: measured 454.91 / 16 = 28.43
        2736,   // lat_tomio: load B_CMD 453.80 / 16 = 28.36
        1926,   // lat_tomio_word: loadw VC 324.05 / 16 = 20.25
        0,      // lat_rom: Jerry does not read the cartridge (a precaution, not measured); the simulator aborts
        0,
        2736,   // lat_other: load GPU RAM 453.71 / 16 = 28.36
        191,    // miss: 485.67 / 16 = 30.35 against 28.43
        1100,   // ret: jagemu ext_return of the DSP
        531,    // take: chosen so that the 2-loads-both-used test gives 40.57 per pair
        1328,   // st_held: store DRAM simple 418.36 per 32 (loop end overlaps)
        1324,   // st_taken: store + 3 addq 100.12 per 8 groups; store + 4 addq 12.89 per 16
        1121,   // st_blit: store blitter registers 352.64 per 32
        0,      // st_gap1: not measured, Jerry as st_taken so far (ASSUMPTION)
        400,    // hold: jagemu ext_linger Jerry
        0,      // st_load: a load to the outside waits only for the memory unit (store DRAM; load
                // DRAM; 4 addq 40.25); for the load from own RAM see probe (earlier ASSUMPTION 18.33 from jagemu)
        0,      // st_refresh: included in the means
        1900,   // lat_dram_word: loadb/loadw DRAM 20 instead of 28 (one 16-bit bus cycle)
        156,    // ld_idx: load (r14+n) DRAM 30 instead of 28.44
        0,      // st_idx: store (r14+n) DRAM 13 as simple
        600,    // miss_st: store; load other page 47 instead of 41 per pair
    };
    return dsp ? jerry : tom;
}

const char* stall_name(Stall s) {
    switch (s) {
        case Stall::None: return "none";
        case Stall::Port: return "write port";
        case Stall::Reg: return "ALU result";
        case Stall::RegLoad: return "load value";
        case Stall::RegDiv: return "quotient";
        case Stall::RegMove: return "MOVE result";
        case Stall::StoreData: return "STORE data";
        case Stall::Mem: return "memory unit";
        case Stall::Flags: return "flags";
        case Stall::DivQueue: return "divider busy";
        case Stall::Jump: return "branch target";
        case Stall::RegExt: return "external load value";
        case Stall::Bus: return "bus/external memory unit";
        default: return "?";
    }
}

bool TState::port_ok(int64_t I, const int* reads, int n, bool store, bool mv) const {
    // One write port: an instruction that reads two registers waits if an earlier instruction writes back
    // another register in the same clock. If it reads the written register itself, the write-back does not count
    // ("add reading the target of i-2" 1.00).
    int distinct = 0, seen[4];
    for (int k = 0; k < n; ++k) {
        bool dup = false;
        for (int j = 0; j < distinct; ++j) dup |= seen[j] == reads[k];
        if (!dup) seen[distinct++] = reads[k];
    }
    int ws = 0;
    for (const auto& [at, rk] : writes_) {
        if (at != I) continue;
        if ((rk >> 16) == 5) continue;  // moveq after waiting at the write port
        if (mv && (rk >> 16) != 3 && (rk >> 16) != 4) continue;
        // The write-back of a move occupies no port (move; add 1.50, move, add (control) 3.00),
        // except for a STORE (move, store local (control) 3.00 against 2.00 dependent)
        // A move also reads rd (below); then the write-back of a move or moveq counts (pair matrix
        // move;move 3.94 independent, 2.94 dependent, moveq;move 3.00, moveq->move 2.00)
        if (model_level() >= 2 && (rk >> 16) == 3 && !store && !mv) continue;
        const int r = rk & 0xFFFF;
        bool match = false;
        for (int j = 0; j < distinct; ++j) match |= seen[j] == r;
        if (!match) ++ws;
    }
    return std::min(2, distinct) + ws <= 2;
}

// The quotient is available to an instruction 17 clocks after the DIV, regardless of when the operands were written
// (div; k nop; cmpq 18.00 for k = 0..16, with a move before it exactly +1). Replaces the rule "DIV reads
// operands one clock later". A second DIV starts 3 clocks after the end of the first (40 per
// group move, move, div, div, cmpq).
// Jerry holds the bus 12 clocks after the end of an access (store; load; 5 addq fast 14.74, 6 addq
// slow 24.27; admissible 12.00 to 12.99, fitted; jagemu ext_linger says 4)
static int64_t hold_s21() { return 1200; }
// Jerry's local load directly after a STORE to the outside with the bus held goes at the earliest 4.74 clocks after the
// STORE's request (store; load; 5 addq 14.74; nop; nop; store; load; 4 addq 14.74; before that 2
// from a measurement where the bus sequence of 13.24 + 0.55 clocks determines it: 13.71)
int64_t TState::local_after_store() const {
    return model_level() >= 2 ? 474 : 2 * kC;
}
int TState::div_latency() const { return model_level() >= 2 ? k.div_write + 1 : k.div_write; }
bool TState::mv2_cond(const Ins& in) const {
    return model_level() >= 3 && in.op == Op::MOVE && in.rd >= 0 && prev_alu_ && prev2_alu_ &&
           prev2_alu_at_ + kC == prev_alu_at_;
}
int TState::div_queue() const { return model_level() >= 2 ? 3 : k.div_queue; }

IssueInfo TState::probe(const Ins& in, const MemAcc* acc) const {
    int rr[4];
    const int n = in.nreads(rr);
    // A move against a fresh move or moveq result also occupies a read access for rd, but does not wait
    // for rd (port_ok with mv)
    int np = n;
    const bool mv3 = model_level() >= 3 && in.op == Op::MOVE && in.rd >= 0;
    if (mv3) rr[np++] = in.rd;
    const bool move_reader = in.op == Op::MOVE;
    bool wport_wait = false;  // moveq has waited at the write port
    const bool mem = in.op == Op::LOAD || in.op == Op::LOADW || in.op == Op::STORE;
    const bool flags_in = in.is_branch() && in.cc != cc::T;
    int64_t I = next_;
    // Measured: load (r14+1); sharq; store (r14+1) with 0..3 nop 8.75 / 8.88 / 9.00 / 10.00: an indexed STORE holds
    // the next instruction for two clocks, a nop runs through in that time
    if (in.op != Op::NOP) I = std::max(I, idx_hold_);
    const int64_t base = I;
    // Measured: addq rA; store rB,(r14+n) 3.94..4.00, with A = B 4.88, with A = B = n 5.88; likewise with sharq:
    // an indexed STORE needs fresh ALU data one clock earlier than a simple one (3.88 per pair there), unless
    // the number of the data register equals the index
    int64_t sdata = k.store_data * kC - (in.op == Op::STORE && in.idx && in.rd != in.idx && model_level() >= 3 ? kC : 0);
    // Measured: load A; load B; add; store B 23.69, with C, D after it 48.11; another case 29.79:
    // Tom's STORE to DRAM does not wait for fresh ALU data if the instruction that writes them itself waited for a
    // load from outside (the bus is already its).
    if (in.op == Op::STORE && !dsp && (acc ? acc->region == Region::Dram : in.space == 1) && in.rd == ext_fed_rd_ && model_level() >= 3) sdata = -kC;
    // Measured: load; or; addq; store; load; add; cmp; jump; addq 15.00 per round, earlier model
    // 17.00): a simple STORE to local RAM takes an ALU result without the extra clock if the ALU result does not
    // come from the instruction directly before (directly before it stays at 1.97 per pair). Not to DRAM (d_rmw, fl_dram).
    if (in.op == Op::STORE && !in.idx && model_level() >= 3 && wclass(in.rd) == WClass::Alu && !(prev_alu_ && prev_rd_ == in.rd) &&
        (acc ? acc->region == Region::Local : in.space != 1)) sdata = 0;
    // Measured: store rN; addq #1,rN; cmp; jump; addq 10.00 per round, earlier model 9.00; d_st 10.97: an instruction
    // that reads the data register of the simple STORE directly before goes only 2 clocks after the STORE (as in jagemu)
    if (model_level() >= 3 && st_rd_ >= 0)
        for (int j = 0; j < n; ++j)
            if (rr[j] == st_rd_) I = std::max(I, st_at_ + 2 * kC);
    for (;;) {
        int64_t need = I;
        for (int j = 0; j < n; ++j) {
            int64_t r = move_reader ? std::min(ready(rr[j]), bypass(rr[j])) : ready(rr[j]);
            // moveta takes an ALU result 0.88 clocks before the write-back (addq; moveta 3.00 per pair)
            if (in.op == Op::MOVETA && wclass(rr[j]) == WClass::Alu) r -= 88;
            // likewise a local load value (load (r14); moveta 3.00, load (r14+n); moveta 5.00)
            if (in.op == Op::MOVETA && wclass(rr[j]) == WClass::Load && model_level() >= 3) r -= 88;
            // The divider reads its operands one clock earlier than the ALU (move, div, cmpq 19.00; signed
            // division 30.75 against 32.00)
            if (model_level() == 1 && in.op == Op::DIV && (wclass(rr[j]) == WClass::Move || wclass(rr[j]) == WClass::Alu))
                r += kC;
            if (j == 0 && in.op == Op::STORE) {
                // STORE takes a move result directly (move; store local 2.00); also moveq and local
                // load (pair matrix moveq->store 2.00; load->store 3.94 with the memory unit), ALU data after 3 clocks
                // (addq->store, add->store, mult->store 3.94)
                if (model_s10() && wclass(rr[j]) == WClass::Move) r = bypass(rr[j]);
                else if (model_level() >= 3 && (wclass(rr[j]) == WClass::MoveQ || wclass(rr[j]) == WClass::Load)) r = bypass(rr[j]);
                else r += sdata;
            }
            need = std::max(need, r);
        }
        if (in.op == Op::DIV && I < div_done_) need = std::max(need, div_done_ + div_queue() * kC);
        // Distance after a bank instruction
        if (bank_op_ == Op::MOVETA || bank_op_ == Op::MOVEFA) {
            int64_t d = 188;
            if (in.op == bank_op_) d = 194;
            else if (bank_op_ == Op::MOVETA && in.op == Op::MOVEFA && in.rs == bank_alt_) d = 100;
            // After moveta an instruction with two read registers waits 2.00 clocks (moveta; add
            // 3.00 per pair, whether or not add reads the target of moveta); after movefa
            // moveta waits 2.00 (moveta; movefa 3.88, moveta; add; movefa 5.00), unless moveta writes the register that
            // movefa has just read (moveta r1,r2; movefa r2,r4 2.88)
            else if (model_level() >= 3 && bank_op_ == Op::MOVETA && in.op != Op::MOVEFA && n >= 2 && rr[0] != rr[1]) d = 200;
            else if (model_level() >= 3 && bank_op_ == Op::MOVEFA && in.op == Op::MOVETA && in.rd != bank_alt_) d = 200;
            need = std::max(need, bank_at_ + d);
        }
        // If moveta took an ALU or load result before its write-back
        // (see above), the next movefa goes at the earliest 3.88 clocks after the moveta (bank unit movefa; move; xor;
        // addq; moveta; add 8.88 instead of 8.00)
        if (in.op == Op::MOVEFA && model_level() >= 3) need = std::max(need, bank_late_);
        // Jerry: a load from own RAM does not wait for a STORE to the outside but goes one clock later
        // (store DRAM; load local; 4 addq 13.71 against 12.89 without).
        // Jerry: a STORE to the outside waits until a load to the outside before it has its value
        // (store DRAM; load DRAM; 4 addq 40.25 = STORE + full load time).
        if (dsp && in.op == Op::STORE && (acc ? acc->region != Region::Local : in.space != 0))
            need = std::max(need, ext_load_ret_ - kC / 4);  // fitted: 40.25
        const bool local_after_ext = dsp && mem_ext_ && in.op == Op::LOAD &&
                                     (acc ? acc->region == Region::Local : in.space == 0);
        if (local_after_ext) {
            need = std::max(need, ext_store_at_ + local_after_store());
            // If the STORE hit a bus that Jerry no longer held, the load waits until it leaves the memory unit
            // (fill loop: 12.3 clocks per iteration, nop in between disappear in the wait). STOREs in
            // dense sequence (13.71, 14.74 with fresh as with fixed data) hardly wait.
            if (model_level() >= 2 && ext_store_slow_) need = std::max(need, mem_free_ - kC);
        }
        else if (mem) need = std::max(need, mem_free_);
        if (in.op == Op::LOAD || in.op == Op::LOADW) need = std::max(need, load_free_);
        if (flags_in) need = std::max(need, flag_ready_);
        if (need > I) {
            I = need;
            continue;
        }
        // After two ALU instructions in a row (issued in consecutive clocks; mult; add r2,r3
        // with a wait clock; move 4.88 without surcharge) a move also reads rd against an arriving ALU write-back
        // (div; move; abs; sharq; move onto the divisor 23 instead of 22).
        // This holds in general, not only for the divider, unless the move reads the register
        // that the instruction wrote two before (value through the bypass). 15 register units addq; add; move;
        // xor 91.01 (earlier stage 78.00), add; move; add 6 (4), bank benchmark 508.02 (473.43). Also after
        // shift instructions (shrq; shrq; move 5.00, shlq; add; move 5.00; the exception for that is refuted);
        // addq r2; add; move r2 4.00 (exception confirmed), addq r3; add; move r2 5.00. The exception after mult is
        // refuted by a later measurement (mult; shrq; move 5.88, model 5.00: a move shortly after mult costs more, not less;
        // open, see cost-model.md). Also open: add; add; move and add; shlq; move 5.88 (model 5.00).
        const bool mv2 = mv2_cond(in) && ((model_level() >= 3 && in.rs != prev2_rd_) || (I < div_done_ && in.rd == div_rs_));
        if (!port_ok(I, rr, n, in.op == Op::STORE) || (mv3 && !port_ok(I, rr, np, false, true))) {
            I += kC;
            continue;
        }
        if (mv2 && !port_ok(I, rr, np, false, false)) {
            I += kC;
            continue;
        }
        // One write port, two write-backs in the same clock do not work: the later instruction waits (ALU
        // writes after 2 clocks, move/moveq after 1; "addq; move" costs one clock, also on other registers)
        // movefa without a port
        if (model_s10() && in.in().writes_rd && in.rd >= 0 && in.op != Op::MOVEFA) {
            int off = -1;
            switch (in.in().wclass) {
                case WClass::Alu: off = k.alu_write; break;
                case WClass::Move: off = 1; break;
                case WClass::MoveQ: off = k.moveq_write; break;
                case WClass::Load:
                    if (acc ? acc->region == Region::Local : in.space == 0) off = k.load_write;
                    break;
                default: break;
            }
            bool coll = false;
            if (off >= 0)
                for (const auto& [at, rk] : writes_)
                    // A moveq yields only to an ALU with one read register (addq), not to one with two
                    // (add; moveq 1.50, moveq; addq 1.48)
                    // movei does not yield to an arriving load value (movei; load (r0) 4.00);
                    // against ALU write-backs the rule stays (otherwise two benchmarks come out 0.7 to 1.2 % too cheap)
                    coll |= at == I + off * kC && !(in.op == Op::MOVEI && model_level() >= 3 && (rk >> 16) == 0) &&
                            !((model_level() == 2 || model_level() == 3) && in.in().wclass == WClass::MoveQ &&
                              (rk >> 16) == 2);
            if (coll) {
                // moveq also waits behind an ALU with two read registers
                // ("sub r8,r1; moveq #13,r0; addq #5,r1" 4.94 against nop 3.94); if it has waited, its
                // write-back occupies no read port of the following instruction (with add r6,r1 likewise 4.94)
                if (in.in().wclass == WClass::MoveQ) wport_wait = true;
                I += kC;
                continue;
            }
        }
        break;
    }
    // If the divisor was written by a move after two ALU instructions in a row that read against
    // an ALU write-back (abs r5; addq #4,r8; move r3,r0; abs r0; xor; div r0,r5 29 instead of 28), the div
    // costs one clock. Not without the double-ALU lead-in (model exact there).
    // In the measurement the div follows three instructions after the move (abs r0 in between rewrites the divisor and does not cancel it);
    // beyond 6 clocks is not measured and does not count.
    if (model_level() >= 3 && in.op == Op::DIV && n > 0 && rr[0] == mv2_reg_ && I <= mv2_at_ + 6 * kC) I += kC;
    IssueInfo out;
    out.wport_wait = wport_wait && model_level() >= 4;
    out.at = I;
    out.stall = I - base;
    if (out.stall > 0) {
        // Cause: the condition that demands exactly this clock; otherwise the port rule.
        out.cause = Stall::Port;
        for (int j = 0; j < n; ++j) {
            int64_t r = move_reader ? std::min(ready(rr[j]), bypass(rr[j])) : ready(rr[j]);
            if (j == 0 && in.op == Op::STORE && r + sdata == I) {
                out.cause = Stall::StoreData;
                return out;
            }
            if (r == I) {
                if (is_ext(rr[j])) out.cause = Stall::RegExt;
                else switch (wclass(rr[j])) {
                    case WClass::Load: out.cause = Stall::RegLoad; break;
                    case WClass::Div: out.cause = Stall::RegDiv; break;
                    case WClass::Move: case WClass::MoveQ: out.cause = Stall::RegMove; break;
                    default: out.cause = Stall::Reg; break;
                }
                return out;
            }
        }
        if (in.op == Op::DIV && div_done_ + div_queue() * kC == I) out.cause = Stall::DivQueue;
        else if (mem && mem_free_ == I) out.cause = mem_ext_ ? Stall::Bus : Stall::Mem;
        else if ((in.op == Op::LOAD || in.op == Op::LOADW) && load_free_ == I) out.cause = Stall::Bus;
        else if (flags_in && flag_ready_ == I) out.cause = Stall::Flags;
    }
    return out;
}

void TState::write(int r, int64_t at, int64_t byp, WClass c, bool port, bool ext, int kind) {
    if (r < 0) return;
    if (size_t(r) >= ready_.size()) {
        ready_.resize(size_t(r) + 1, 0);
        bypass_.resize(size_t(r) + 1, 0);
        wcls_.resize(size_t(r) + 1, WClass::None);
        ext_.resize(size_t(r) + 1, false);
    }
    ready_[size_t(r)] = at;
    bypass_[size_t(r)] = byp;
    wcls_[size_t(r)] = c;
    ext_[size_t(r)] = ext;
    if (port) writes_.push_back({at, r | kind << 16});
}

IssueInfo TState::commit(const Ins& in, bool taken, const MemAcc* acc) {
    const IssueInfo is = probe(in, acc);
    const int64_t I = is.at;
    bool div_reader = false;  // reads a quotient that has only just finished
    {
        int rr[3];
        const int n = in.nreads(rr);
        for (int j = 0; j < n; ++j)
            if (wclass(rr[j]) == WClass::Div && ready(rr[j]) + kC >= I) div_reader = true;
    }
    writes_.erase(std::remove_if(writes_.begin(), writes_.end(), [I](const auto& e) { return e.first < I; }),
                  writes_.end());
    const OpInfo& f = in.in();
    const bool mem = in.op == Op::LOAD || in.op == Op::LOADW || in.op == Op::STORE;
    MemAcc a;
    if (acc) a = *acc;
    else if (mem && in.space != 0) a.region = Region::Dram;
    if (mem) a.word = in.op == Op::LOADW || (in.op == Op::LOAD && in.width < 4);  // loadb/loadw
    // Jerry's peripherals: load as local (not measured), store occupies the memory unit 13 clocks (jagemu
    // jerry_io_store, CALIBRATED against an interrupt-reload measurement). Removed for Tom (as Jerry's RAM, ASSUMPTION).
    if (a.region == Region::JerryIo && !dsp) a.region = Region::OtherRam;
    const bool ext = mem && a.region != Region::Local && !(a.region == Region::JerryIo);
    const ExtConsts& E = ext_consts(dsp);
    const int64_t bus_before = bus_done_;
    bool next_prev_ext = false;
    switch (f.wclass) {
        case WClass::Alu: {
            // Reader of a fresh quotient: its result comes one clock later (write port of the divider, ASSUMPTION
            // from a measurement; brings "signed div" from 30 to 31 against 32 measured)
            // with the port rule it writes at the usual time, the 0.88 come from the clock after (below)
            const int64_t w = I + (k.alu_write + (div_reader && !model_s10() ? 1 : 0)) * kC;
            int rr[3];
            const int nr = in.nreads(rr);
            const bool two = nr >= 2 && rr[0] != rr[1];
            write(in.rd, w, w, WClass::Alu, true, false, two ? 2 : 1);
            break;
        }
        case WClass::Move: {
            const int mw = model_s10() ? 1 : k.move_write;  // move, addq 2.94 without a wait clock
            // movefa occupies no write port (movefa; addq 2.88 as moveta; addq)
            write(in.rd, I + mw * kC, I + k.move_bypass * kC, WClass::Move, in.op != Op::MOVEFA, false, 3);
            break;
        }
        case WClass::MoveQ:
            // after waiting at the write port the write-back occupies no read port (kind 5)
            write(in.rd, I + k.moveq_write * kC, I + k.moveq_write * kC, WClass::MoveQ, true, false, is.wport_wait ? 5 : 4);
            break;
        case WClass::Load:
            if (!ext && dsp && mem_ext_ && I < mem_free_) {
                // Jerry loads locally while a STORE to the outside runs: directly after the STORE the load delays it
                // by 0.82 clocks, later not (13.71 / 12.89 / 12.90).
                if (I <= ext_store_at_ + local_after_store()) mem_free_ += model_level() >= 2 ? 55 : 82;
                write(in.rd, I + k.load_write * kC, I + k.load_write * kC, WClass::Load, true);
            } else if (!ext) {
                // local load occupies the memory unit for 2 clocks (pair matrix load;load 3.94, load;store 4.94)
                mem_free_ = I + (model_level() >= 3 ? 2 : k.load_busy) * kC;
                // indexed occupies the memory unit for 4 clocks like an indexed STORE ("store (r14+n),
                // back to back" 3.94). A benchmark with 8 indexed loads in a row 623.02, predicted 615 with
                // 3 clocks per load, 622 with 4. Pairs with an ALU in between are not measured.
                // two indexed loads in a row 7.62, so 3.81 per load
                if (in.idx && model_level() >= 2) mem_free_ = I + 381;
                mem_ext_ = false;
                // indexed (r14+n) has its value only after 4 clocks ("load (r14+n), used at once"
                // 2.50 per instruction)
                const int lw = in.idx ? 4 : k.load_write;
                write(in.rd, I + lw * kC, I + lw * kC, WClass::Load, true);
            } else {
                int64_t lat = E.lat_dram;
                switch (a.region) {
                    case Region::TomIo: lat = a.word ? E.lat_tomio_word : E.lat_tomio; break;
                    case Region::Rom: lat = a.word ? E.lat_rom_word : E.lat_rom; break;
                    case Region::OtherRam: lat = E.lat_other; break;
                    default: lat = a.word && model_level() >= 3 ? E.lat_dram_word : E.lat_dram; break;
                }
                // indexed from DRAM costs more; page change directly after a STORE to the outside
                if (in.idx && model_level() >= 3 && a.region == Region::Dram) lat += E.ld_idx;
                if (a.miss) lat += last_ext_store_ && model_level() >= 3 ? E.miss_st : E.miss;
                // Bus time of this access; if Tom still holds the bus (the instruction before was external), the hand-over is dropped
                // and the access begins with the end of the previous one ("two DRAM loads, then both used").
                const int64_t dur = lat - E.ret - kC - E.take;
                // Tom still holds the bus if the request (I + 1) comes at most hold clocks after the end of the previous
                // access (jagemu ext_linger: Tom 2, Jerry 4) or the instruction before was external.
                // Jerry after a STORE to the outside: no holding, the load takes over the bus anew (40.25).
                const bool after_store = dsp && last_ext_store_;
                // Measured on hardware: after Tom's STORE to DRAM a load runs without a new bus hand-over if at most five instructions
                // and at most st_keep clocks lie in between (store;
                // n addq; load; cmpq 20.38 for n = 0..5, 28.40 for n = 6, 32.39 for n = 8; the addq chain costs 2 clocks
                // per instruction, the load comes after 10.18 clocks at n = 5 and after 12.18 at n = 6; st_keep 11.18 = middle).
                // Both conditions, because neither alone fits all measurements: one case (seven instructions in 9.2 clocks)
                // lies at 29.79 between held (26.87) and newly taken over (31.43); another (five instructions in
                // 12.1 clocks) lies closer to newly taken over. A description, not an explanation.
                const int64_t st_keep = 1118;
                const bool st_hold = !dsp && last_ext_store_ && since_ext_store_ <= 5 && I - tom_store_at_ <= st_keep &&
                                     model_level() >= 3;
                const bool held = !after_store && (prev_ext_ || st_hold || I + kC <= bus_done_ + E.hold);
                // n = 5: a load issued 0.90 clocks after the release (st_load after the STORE) is
                // finished as early as one that waited for the release (both 20.38). So the access begins
                // one clock after the release, even if the instruction comes up to 0.90 clocks later. The 0.90 come from
                // this single point.
                const int64_t start = !held ? I + kC + E.take
                                      : st_hold ? std::max({I + kC - 90, load_free_ + kC, bus_done_}) : std::max(I + kC, bus_done_);
                bus_done_ = start + dur;
                const int64_t at = bus_done_ + E.ret;
                mem_free_ = bus_done_ + kC;
                mem_ext_ = true;
                write(in.rd, at, at, WClass::Load, true, true);
                ext_load_ret_ = at;
                last_ext_store_ = false;
                next_prev_ext = true;
            }
            break;
        case WClass::Div:
            // The quotient occupies no write port (jagemu: 16 addq next to the DIV without a stall).
            div_done_ = I + div_latency() * kC;
            write(in.rd, div_done_, div_done_, WClass::Div, false);
            break;
        case WClass::None: break;
    }
    if (in.op == Op::STORE) {
        if (!mem || a.region == Region::Local) {
            // indexed occupies the memory unit for 4 clocks ("store (r14+n), back to back" 3.94)
            // (load (r14),r0; sharq; store r0,(r14) 5.88; load (r14+1),r0; sharq; store r0,(r14) 7.88): if the
            // STORE waited for its data, the occupation of the memory unit counts from the clock without this wait
            const int64_t from = model_level() >= 3 && is.cause == Stall::StoreData ? I - is.stall : I;
            mem_free_ = std::max(I + kC, from + (in.idx ? 4 : k.store_busy) * kC);
            mem_ext_ = false;
        } else if (a.region == Region::JerryIo) {
            mem_free_ = I + 13 * kC;
            mem_ext_ = true;
        } else {
            // Tom holds the bus also across exactly one instruction between two STOREs (4.61 / 4.83
            // instead of 7.92); with three instructions he gives it up (7.43)
            const bool gap1 = !prev_ext_ && prev2_ext_st_ && E.st_gap1 > 0;
            int64_t busy = prev_ext_ ? E.st_held : gap1 ? E.st_gap1 : E.st_taken;
            if (a.region == Region::TomIo && dsp) busy = E.st_blit;  // Blitter registers ("store blitter 11");
            // Tom to own registers except blitter: not measured, as DRAM (ASSUMPTION)
            // Tom needs 12 clocks for indexed STOREs to DRAM, also back to back
            if (in.idx && E.st_idx > 0 && model_level() >= 3 && a.region == Region::Dram) busy = std::max(busy, E.st_idx);
            if (a.miss) busy += E.miss;
            mem_free_ = I + busy;
            bus_done_ = mem_free_ - kC;
            if (!prev_ext_ && !gap1 && a.region != Region::TomIo) load_free_ = I + E.st_load;
            // slow means Jerry no longer held the bus (hold_s21)
            ext_store_slow_ = !(I + kC <= bus_before + hold_s21());
            // Jerry's local load counts from the STORE's request; if the STORE waits only for its data,
            // that does not count (addq r1; store r1 14.74 as nop; nop; store r11)
            ext_store_at_ = model_level() >= 2 && is.cause == Stall::StoreData ? I - is.stall : I;
            last_ext_store_ = true;
            if (!prev_ext_ && !gap1) refresh_tax_ = E.st_refresh;
            mem_ext_ = true;
            next_prev_ext = true;
        }
    }
    prev2_ext_st_ = prev_ext_st_;
    prev_ext_st_ = in.op == Op::STORE && ext && next_prev_ext;
    prev_ext_ = next_prev_ext;
    if (in.op == Op::STORE && ext && next_prev_ext && !dsp) tom_store_at_ = I;
    since_ext_store_ = in.op == Op::STORE && ext && next_prev_ext && !dsp ? 0 : std::min(since_ext_store_ + 1, 99);
    // move onto a register after two ALU instructions that read against an ALU write-back (for the next div)
    if (in.in().writes_rd && in.rd >= 0) {
        if (mv2_cond(in)) {
            int rr[4];
            int np = in.nreads(rr);
            rr[np++] = in.rd;
            if (!port_ok(I, rr, np, false, false)) {
                mv2_reg_ = in.rd;
                mv2_at_ = I;
            }
        }
    }
    if (in.op == Op::DIV) {
        int rr[3];
        div_rs_ = in.nreads(rr) > 0 ? rr[0] : -1;
        mv2_reg_ = -1;
    }
    // the instruction before the jump wrote the data of this STORE through the ALU (remembered before moving on)
    const bool slot_store = in.op == Op::STORE && !in.idx && slot_ && prev2_alu_ && prev2_rd_ == in.rd && model_level() >= 3;
    prev2_alu_ = prev_alu_;
    prev2_alu_at_ = prev_alu_at_;
    prev2_rd_ = prev_rd_;
    ext_fed_rd_ = f.wclass == WClass::Alu && in.rd >= 0 && is.cause == Stall::RegExt ? in.rd : -1;
    st_rd_ = in.op == Op::STORE && !in.idx ? in.rd : -1;
    st_at_ = is.cause == Stall::StoreData ? I - is.stall : I;
    prev_rd_ = in.rd;
    prev_alu_ = f.wclass == WClass::Alu && in.rd >= 0;
    prev_alu_at_ = I;
    if (f.flags_out) flag_ready_ = I + k.flag_latency * kC;

    int64_t next = I + f.words * kC + refresh_tax_;
    // An instruction that waits for the quotient and itself writes a register costs one clock more than one that
    // writes only flags (move, div, add 19.88 against cmpq 19.00).
    if (div_reader && f.writes_rd && in.rd >= 0) next += kC;
    // moveta/movefa: the instruction after goes at the earliest 1.88 clocks later, a bank instruction of the same
    // kind 1.94 (movefa;movefa, moveta;moveta 3.88 per pair), a movefa that reads the register just written by
    // moveta 1.00 (moveta r1,r2; movefa r2,r4 2.88). Replaces the flat extra clock.
    if (in.op == Op::MOVETA || in.op == Op::MOVEFA) {
        bank_op_ = in.op;
        bank_at_ = I;
        bank_alt_ = in.op == Op::MOVETA ? in.rd : in.rs;
        if (in.op == Op::MOVETA && ready(in.rs) > I) bank_late_ = I + 388;
    } else {
        bank_op_ = Op::NOP;
    }
    // an indexed STORE costs 3 clocks, also before an ALU instruction ("store (r14+n) + addq" 1.97
    // per instruction, simple STORE + addq 1.00)
    if (in.op == Op::STORE && in.idx) idx_hold_ = next + 2 * kC;
    refresh_tax_ = 0;
    jump_wait_ = 0;
    if (slot_) {
        slot_ = false;
        if (slot_taken_) {
            // Measured: movei; load (r2),r1; add r0,r1; jump T,(r18); store r1,(r2) in the jump shadow 11.00 against
            // 10.00 with nop in the shadow; another case 17.02): a simple STORE in the shadow of a taken jump,
            // whose data the instruction before the jump wrote through the ALU, costs one clock. Not indexed (another case
            // 18.02 as the model).
            const int64_t t = jump_at_ + jump_len_ * kC + (slot_store ? kC : 0);
            if (t > next) jump_wait_ = t - next;
            next = std::max(next, t);
        }
    }
    if (in.is_branch()) {
        slot_ = true;
        slot_taken_ = taken;
        jump_at_ = I;
        jump_len_ = in.op == Op::JR ? k.jr_target : k.jump_target;
    }
    next_ = next;
    return is;
}

bool span_cost(SpanMode m, int bits, BlitMem src, bool dsta2, int64_t& per_px, int64_t& fixed, const char*& note,
               BlitMem dst) {
    // Table value per span (gen_blit: position, B_COUNT, store B_CMD, wait on B_CMD, loop) minus Tom's
    // share in exactly this loop; the share is calibrated (jccheck "spans against hardware" hits the table).
    struct S {
        SpanMode m;
        int bits;
        BlitMem src;
        bool dsta2;
        int64_t ov, px;  // hundredths: table value per span, per pixel
        int64_t tom;     // Tom's share of ov in gen_blit's loop (calibrated against jccheck)
        const char* note;
    };
    static const S ss[] = {
        {SpanMode::Fill, 16, BlitMem::Other, false, 3100, 52, 2020, "measured (0.52)"},
        {SpanMode::Fill, 8, BlitMem::Other, true, 3600, 25, 2400, "measured (0.25)"},
        {SpanMode::Fill, 32, BlitMem::Other, true, 3600, 102, 2470, "measured (1.02)"},
        {SpanMode::Gouraud, 16, BlitMem::Other, false, 3100, 52, 2020, "measured (0.52)"},
        {SpanMode::ZGouraud, 16, BlitMem::Other, false, 3300, 230, 2020, "measured (33 + 2.30)"},
        {SpanMode::Texture, 0, BlitMem::Dram, true, 3500, 1120, 2450, "measured (11.20)"},
        {SpanMode::Texture, 0, BlitMem::Rom, true, 3800, 816, 2470, "measured cartridge (8.16)"},
        {SpanMode::Texture, 0, BlitMem::JerryRam, true, 3400, 919, 2500, "measured Jerry's RAM (9.19)"},
        {SpanMode::Copy, 8, BlitMem::Dram, true, 3500, 139, 2450, "measured (1.39)"},
        {SpanMode::Copy, 16, BlitMem::Dram, true, 3300, 281, 2400, "measured (2.81)"},
        {SpanMode::Copy, 32, BlitMem::Dram, true, 3200, 560, 2450, "measured (5.60)"},
        // Color key needs DSTEN (without it phrase mode writes B_DSTD into the locked pixels); measured
        // 1.68 / 3.33 per pixel, 32 to 33 per span
        {SpanMode::CopyKey, 8, BlitMem::Dram, true, 3300, 168, 2430, "measured DCOMPEN+DSTEN (1.68)"},
        {SpanMode::CopyKey, 16, BlitMem::Dram, true, 3300, 333, 2430, "measured DCOMPEN+DSTEN (3.33)"},
    };
    if (dst == BlitMem::LineBufMirror) dst = BlitMem::LineBuf;
    if (dst != BlitMem::Dram || src == BlitMem::LineBuf || src == BlitMem::LineBufMirror || src == BlitMem::Clut) {
        // Copies into and out of the line buffer and the CLUT, phrase mode, 16 bits, A1 source, A2 destination,
        // quiet bus (measured on the Jaguar). Per phrase (4 pixels): DRAM -> line buffer 7.15, Tom's RAM -> 13.27,
        // CLUT -> 13.24; with DCOMPEN + DSTEN 15.33 / 21.40 / 21.40; fill 4.11; line buffer -> DRAM 11.24;
        // DRAM -> CLUT 7.15, CLUT -> DRAM 11.24. 33 to 37 per blit. Tom's share as for the 16-bit copies (2400).
        // The line buffer through +$8000 (5.10) is faster on the silicon but loses data just the same; jagcc uses
        // the direct value (safely too high).
        struct L {
            SpanMode m;
            BlitMem s, d;
            int64_t ov, px;
            const char* note;
        };
        static const L ls[] = {
            {SpanMode::Copy, BlitMem::Dram, BlitMem::LineBuf, 3600, 179, "measured: DRAM -> line buffer (7.15 per phrase)"},
            {SpanMode::Copy, BlitMem::TomRam, BlitMem::LineBuf, 3300, 332, "measured: GPU RAM -> line buffer (13.27)"},
            {SpanMode::Copy, BlitMem::Clut, BlitMem::LineBuf, 3600, 331, "measured: CLUT -> line buffer (13.24)"},
            {SpanMode::CopyKey, BlitMem::Dram, BlitMem::LineBuf, 3400, 383, "measured: DCOMPEN+DSTEN DRAM -> line buffer (15.33)"},
            {SpanMode::CopyKey, BlitMem::TomRam, BlitMem::LineBuf, 3300, 535, "measured: DCOMPEN+DSTEN GPU RAM -> line buffer (21.40)"},
            {SpanMode::CopyKey, BlitMem::Clut, BlitMem::LineBuf, 3300, 535, "measured: DCOMPEN+DSTEN CLUT -> line buffer (21.40)"},
            {SpanMode::Fill, BlitMem::Other, BlitMem::LineBuf, 3500, 103, "measured: PATDSEL fill into the line buffer (4.11)"},
            {SpanMode::Copy, BlitMem::LineBuf, BlitMem::Dram, 3700, 281, "measured: line buffer -> DRAM (11.24)"},
            {SpanMode::Copy, BlitMem::LineBufMirror, BlitMem::Dram, 3700, 281, "measured: line buffer -> DRAM (11.24)"},
            {SpanMode::Copy, BlitMem::Dram, BlitMem::Clut, 3600, 179, "measured: DRAM -> CLUT (7.15)"},
            {SpanMode::Copy, BlitMem::Clut, BlitMem::Dram, 3700, 281, "measured: CLUT -> DRAM (11.24)"},
        };
        if (bits != 16) return false;
        for (const L& l : ls)
            if (l.m == m && (l.s == BlitMem::Other || l.s == src) && l.d == dst && (dsta2 || m == SpanMode::Fill)) {
                per_px = l.px;
                fixed = l.ov - 2400 + blit_fixed_adjust;
                note = l.note;
                return true;
            }
        return false;
    }
    for (const S& s : ss)
        if (s.m == m && (s.bits == 0 || s.bits == bits) && (s.src == BlitMem::Other || s.src == src) && s.dsta2 == dsta2) {
            per_px = s.px;
            fixed = s.ov - s.tom + blit_fixed_adjust;
            note = s.note;
            return true;
        }
    return false;
}

BlitMem blit_mem(uint32_t a) {
    a &= 0xFFFFFF;
    if (a < 0x400000) return BlitMem::Dram;
    if (a >= 0x800000 && a < 0xE00000) return BlitMem::Rom;
    if (a >= 0xF03000 && a < 0xF04000) return BlitMem::TomRam;
    if (a >= 0xF0B000 && a < 0xF0C000) return BlitMem::TomMirror;
    if (a >= 0xF00800 && a < 0xF02000) return BlitMem::LineBuf;        // measured on the Jaguar
    if (a >= 0xF08800 && a < 0xF0A000) return BlitMem::LineBufMirror;
    if (a >= 0xF00400 && a < 0xF00800) return BlitMem::Clut;
    if (a >= 0xF08400 && a < 0xF08800) return BlitMem::ClutMirror;
    if (a >= 0xF1B000 && a < 0xF1D000) return BlitMem::JerryRam;
    return BlitMem::Other;
}

const char* blit_mem_name(BlitMem m) {
    switch (m) {
        case BlitMem::Dram: return "DRAM";
        case BlitMem::Rom: return "cartridge";
        case BlitMem::TomRam: return "Tom's RAM";
        case BlitMem::TomMirror: return "Tom's RAM (write mirror)";
        case BlitMem::JerryRam: return "Jerry's RAM";
        case BlitMem::LineBuf: return "line buffer";
        case BlitMem::LineBufMirror: return "line buffer (+$8000)";
        case BlitMem::Clut: return "CLUT";
        case BlitMem::ClutMirror: return "CLUT + $8000";
        default: return "elsewhere";
    }
}

bool blit_span_spread = true;
int64_t blit_fixed_adjust = 0;  // only for calibration (calibration run), otherwise 0
int64_t blit_long_adjust = 0;

bool blit_cost(BlitMem src, BlitMem dst, bool fill, int64_t& per_long, int64_t& fixed, const char*& note, bool same_page) {
    // Per longword: copy measurement (Tom drives, Jerry idle, quiet bus), phrase mode.
    // fixed: from the STORE to B_CMD until the blitter reports done, calibrated so that Tom's measuring loop (5 STOREs, wait
    // on B_CMD, loop end) hits the measured clocks per copy (jccheck "blitter against hardware").
    struct W {
        BlitMem s, d;
        int64_t pl, fx;
        const char* note;
    };
    static const W ws[] = {
        // calibrated: per longword up to 0.06 below the table value, fixed without Tom's instructions
        {BlitMem::Dram, BlitMem::Dram, 559, 1110, "lcopy tests 24-27 (table 5.61)"},
        {BlitMem::Dram, BlitMem::JerryRam, 1375, 1010, "lcopy Tests 28-31 (13,79)"},
        {BlitMem::JerryRam, BlitMem::Dram, 1376, 760, "lcopy Tests 32-35 (13,80)"},
        {BlitMem::Dram, BlitMem::TomMirror, 254, 885, "lcopy Tests 36-39 (2,56)"},
        {BlitMem::Dram, BlitMem::TomRam, 355, 1160, "lcopy Tests 40-43 (3,59)"},
        {BlitMem::TomRam, BlitMem::Dram, 557, 1235, "lcopy Tests 44-47 (5,63)"},
        // Line buffer and CLUT cost what Tom's RAM costs (per phrase 7.15 in, 11.24 out, through +$8000 5.10; from
        // Tom's RAM or the CLUT 13.27 / 13.24). Fixed as the paths into and out of Tom's RAM.
        {BlitMem::Dram, BlitMem::LineBuf, 358, 1160, "measured: DRAM -> line buffer (7.15 per phrase)"},
        {BlitMem::Dram, BlitMem::LineBufMirror, 255, 885, "measured: DRAM -> line buffer + $8000 (5.10)"},
        {BlitMem::TomRam, BlitMem::LineBuf, 664, 1160, "measured: GPU RAM -> line buffer (13.27)"},
        {BlitMem::Clut, BlitMem::LineBuf, 662, 1160, "measured: CLUT -> line buffer (13.24)"},
        {BlitMem::LineBuf, BlitMem::Dram, 562, 1235, "measured: line buffer -> DRAM (11.24)"},
        {BlitMem::Dram, BlitMem::Clut, 358, 1160, "measured: DRAM -> CLUT (7.15)"},
        {BlitMem::Clut, BlitMem::Dram, 562, 1235, "measured: CLUT -> DRAM (11.24)"},
        // DERIVED: 11.74 per longword, fixed as DRAM -> DRAM plus 5 (span 38 instead of 33)
        {BlitMem::Rom, BlitMem::Dram, 1174, 1610, "measured copy_rom_dram_phrase32"},
    };
    if (fill) {
        // PATDSEL in phrase mode: to DRAM 1.02 per
        // longword (fixed 34 in Tom's loop), through the write mirror into Tom's RAM 1.02 (31), Tom's RAM direct 2.05 (32).
        // fixed as with the copies: table value minus Tom's loop (DRAM -> DRAM: 34 -> 11.10).
        switch (dst) {
            case BlitMem::Dram: per_long = 102; fixed = 1110; note = "measured (1.02)"; return true;
            case BlitMem::TomMirror: per_long = 102; fixed = 810; note = "measured (1.02)"; return true;
            case BlitMem::TomRam: per_long = 204; fixed = 810; note = "measured (2.05)"; return true;
            case BlitMem::LineBuf: per_long = 206; fixed = 810; note = "measured: fill into the line buffer (4.11 per phrase)"; return true;
            default: return false;
        }
    }
    if (same_page && src == BlitMem::Dram && dst == BlitMem::Dram) {
        // Source and destination in the same DRAM page: 2.54 per longword, fixed 37
        per_long = 252 + blit_long_adjust;
        fixed = 1410 + blit_fixed_adjust;
        note = "measured (same page. 2.54)";
        return true;
    }
    for (const W& w : ws)
        if (w.s == src && w.d == dst) {
            per_long = w.pl + blit_long_adjust;
            fixed = w.fx + blit_fixed_adjust;
            note = w.note;
            return true;
        }
    return false;
}

}  // namespace jc
