#include "mir.h"

namespace jc {

namespace {
// name, form, reads rs, reads rd, writes rd, flags, write class, words, q range, GPU, DSP
const OpInfo kInfo[] = {
    {"add", Form::RR, true, true, true, true, WClass::Alu, 1, 0, 0, true, true},
    {"addq", Form::QR, false, true, true, true, WClass::Alu, 1, 1, 32, true, true},
    {"addqt", Form::QR, false, true, true, false, WClass::Alu, 1, 1, 32, true, true},
    {"sub", Form::RR, true, true, true, true, WClass::Alu, 1, 0, 0, true, true},
    {"subq", Form::QR, false, true, true, true, WClass::Alu, 1, 1, 32, true, true},
    {"subqt", Form::QR, false, true, true, false, WClass::Alu, 1, 1, 32, true, true},
    {"neg", Form::R, false, true, true, true, WClass::Alu, 1, 0, 0, true, true},
    {"and", Form::RR, true, true, true, true, WClass::Alu, 1, 0, 0, true, true},
    {"or", Form::RR, true, true, true, true, WClass::Alu, 1, 0, 0, true, true},
    {"xor", Form::RR, true, true, true, true, WClass::Alu, 1, 0, 0, true, true},
    {"not", Form::R, false, true, true, true, WClass::Alu, 1, 0, 0, true, true},
    {"btst", Form::QR, false, true, false, true, WClass::None, 1, 0, 31, true, true},
    {"bset", Form::QR, false, true, true, true, WClass::Alu, 1, 0, 31, true, true},
    {"bclr", Form::QR, false, true, true, true, WClass::Alu, 1, 0, 31, true, true},
    {"mult", Form::RR, true, true, true, true, WClass::Alu, 1, 0, 0, true, true},
    {"imult", Form::RR, true, true, true, true, WClass::Alu, 1, 0, 0, true, true},
    {"div", Form::RR, true, true, true, false, WClass::Div, 1, 0, 0, true, true},
    {"abs", Form::R, false, true, true, true, WClass::Alu, 1, 0, 0, true, true},
    {"sh", Form::RR, true, true, true, true, WClass::Alu, 1, 0, 0, true, true},
    {"sha", Form::RR, true, true, true, true, WClass::Alu, 1, 0, 0, true, true},
    {"shlq", Form::QR, false, true, true, true, WClass::Alu, 1, 1, 32, true, true},
    {"shrq", Form::QR, false, true, true, true, WClass::Alu, 1, 1, 32, true, true},
    {"sharq", Form::QR, false, true, true, true, WClass::Alu, 1, 1, 32, true, true},
    {"ror", Form::RR, true, true, true, true, WClass::Alu, 1, 0, 0, true, true},
    {"rorq", Form::QR, false, true, true, true, WClass::Alu, 1, 1, 32, true, true},
    {"cmp", Form::RR, true, true, false, true, WClass::None, 1, 0, 0, true, true},
    {"cmpq", Form::QR, false, true, false, true, WClass::None, 1, -16, 15, true, true},
    {"sat8", Form::R, false, true, true, true, WClass::Alu, 1, 0, 0, true, false},
    {"sat16", Form::R, false, true, true, true, WClass::Alu, 1, 0, 0, true, false},
    {"sat24", Form::R, false, true, true, true, WClass::Alu, 1, 0, 0, true, false},
    {"sat16s", Form::R, false, true, true, true, WClass::Alu, 1, 0, 0, false, true},
    {"sat32s", Form::R, false, true, true, true, WClass::Alu, 1, 0, 0, false, true},
    {"mirror", Form::R, false, true, true, true, WClass::Alu, 1, 0, 0, false, true},
    {"normi", Form::RR, true, false, true, true, WClass::Alu, 1, 0, 0, true, true},
    // MAC chain: imultn/imacn read two registers and write the accumulator, resmac writes it back
    // imultn sets Z, N and C: a compare must not be moved in front of it
    {"imultn", Form::RR, true, true, false, true, WClass::None, 1, 0, 0, true, true},
    {"imacn", Form::RR, true, true, false, false, WClass::None, 1, 0, 0, true, true},
    {"resmac", Form::R, false, false, true, false, WClass::Alu, 1, 0, 0, true, true},
    {"move", Form::RR, true, false, true, false, WClass::Move, 1, 0, 0, true, true},
    {"moveq", Form::QR, false, false, true, false, WClass::MoveQ, 1, 0, 31, true, true},
    {"movei", Form::MOVEI, false, false, true, false, WClass::Move, 3, 0, 0, true, true},
    {"move", Form::PC, false, false, true, false, WClass::Move, 1, 0, 0, true, true},
    {"load", Form::LOAD, true, false, true, false, WClass::Load, 1, 0, 0, true, true},
    {"loadw", Form::LOAD, true, false, true, false, WClass::Load, 1, 0, 0, true, true},  // measurement frame only (VC/HC)
    {"store", Form::STORE, true, true, false, false, WClass::None, 1, 0, 0, true, true},
    {"jump", Form::JUMP, true, false, false, false, WClass::None, 1, 0, 0, true, true},
    {"jr", Form::JR, false, false, false, false, WClass::None, 1, 0, 0, true, true},
    {"nop", Form::NONE, false, false, false, false, WClass::None, 1, 0, 0, true, true},
    // Register banks (movefa/moveta alternate at 1.97 clocks per instruction). rd of moveta and rs of movefa are
    // registers of the other bank and are not allocated.
    {"moveta", Form::RR, true, false, false, false, WClass::None, 1, 0, 0, true, true},
    {"movefa", Form::RR, false, false, true, false, WClass::Move, 1, 0, 0, true, true},
    // real call: 6 words (movei 3, move pc, jump, addqt); the callee may set the flags arbitrarily
    {"call", Form::NONE, false, false, false, true, WClass::None, 6, 0, 0, true, true},
};
static_assert(sizeof(kInfo) / sizeof(kInfo[0]) == size_t(Op::Count));
}  // namespace

const OpInfo& info(Op op) { return kInfo[size_t(op)]; }

int cc_invert(int c) {
    switch (c) {
        case cc::NE: return cc::EQ;
        case cc::EQ: return cc::NE;
        case cc::CC: return cc::CS;
        case cc::CS: return cc::CC;
        case cc::PL: return cc::MI;
        case cc::MI: return cc::PL;
        default: return -1;
    }
}

const char* cc_name(int c) {
    switch (c) {
        case cc::T: return "T";
        case cc::NE: return "NE";
        case cc::EQ: return "EQ";
        case cc::CC: return "CC";
        case cc::CS: return "CS";
        case cc::PL: return "PL";
        case cc::MI: return "MI";
        default: return "?";
    }
}

bool Ins::reads(int r) const {
    int rr[3];
    const int n = nreads(rr);
    for (int k = 0; k < n; ++k)
        if (rr[k] == r) return true;
    return false;
}

int Ins::nreads(int* out) const {
    // Order as in the jagemu core (execute in jrisc.cpp): two-register instructions rs, rd; STORE data
    // (rd) before address (rs). The order matters for the STORE data rule (store_data in timing.h).
    const OpInfo& f = in();
    int n = 0;
    if (op == Op::STORE) {
        out[n++] = rd;
        out[n++] = rs;
        return n;
    }
    if (f.reads_rs) out[n++] = rs;
    if (f.reads_rd) out[n++] = rd;
    return n;
}

}  // namespace jc
