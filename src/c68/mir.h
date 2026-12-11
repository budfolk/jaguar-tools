// jagc: machine-level intermediate code. 68000 instructions with virtual registers; instruction selection (isel.cpp)
// produces it from the tree, register allocation (ra.cpp) replaces virtual by real registers, emit68.cpp
// writes rmac source. Frame slots and stack arguments stay symbolic until the frame size is known.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace jagc {

// register: 0-7 d0-d7, 8-15 a0-a7 (a7 = sp), from 16 virtual
enum : int { D0 = 0, D1 = 1, D2 = 2, A0 = 8, A1 = 9, A5 = 13, A6 = 14, SP = 15, NPHYS = 16 };
inline bool is_phys(int r) { return r >= 0 && r < NPHYS; }
inline bool is_areg(int r) { return r >= 8 && r < 16; }

enum RC : uint8_t { RC_D, RC_A };

struct Op {
  enum K : uint8_t {
    NONE, REG, IMM, ABS, IND, POSTINC, PREDEC, IDX, FRAME, ARG, LABEL, SYM_IMM, PCREL
  };
  K k = NONE;
  int r = -1;            // REG; base for IND/IDX/POSTINC/PREDEC
  int x = -1;            // IDX: index register
  bool xw = false;       // IDX: index .w instead of .l
  long long v = 0;       // IMM value; offset (IND/IDX/ABS/FRAME/ARG/SYM_IMM)
  std::string sym;       // ABS/SYM_IMM/LABEL/PCREL
  int slot = -1;         // FRAME: slot number
  bool vol = false;      // volatile access (do not merge, do not delete)

  static Op reg(int r) { Op o; o.k = REG; o.r = r; return o; }
  static Op imm(long long v) { Op o; o.k = IMM; o.v = v; return o; }
  static Op abs(const std::string& s, long long off = 0) { Op o; o.k = ABS; o.sym = s; o.v = off; return o; }
  static Op symimm(const std::string& s, long long off = 0) { Op o; o.k = SYM_IMM; o.sym = s; o.v = off; return o; }
  static Op ind(int r, long long d = 0) { Op o; o.k = IND; o.r = r; o.v = d; return o; }
  static Op idx(int r, int x, long long d = 0, bool w = false) { Op o; o.k = IDX; o.r = r; o.x = x; o.v = d; o.xw = w; return o; }
  static Op frame(int slot, long long off = 0) { Op o; o.k = FRAME; o.slot = slot; o.v = off; return o; }
  static Op arg(long long off) { Op o; o.k = ARG; o.v = off; return o; }
  static Op label(const std::string& s) { Op o; o.k = LABEL; o.sym = s; return o; }
  static Op predec(int r) { Op o; o.k = PREDEC; o.r = r; return o; }
  static Op postinc(int r) { Op o; o.k = POSTINC; o.r = r; return o; }
  bool is_reg() const { return k == REG; }
  bool is_mem() const { return k == ABS || k == IND || k == POSTINC || k == PREDEC || k == IDX || k == FRAME || k == ARG || k == PCREL; }
  bool is_imm() const { return k == IMM; }
  bool same(const Op& o) const {
    return k == o.k && r == o.r && x == o.x && xw == o.xw && v == o.v && sym == o.sym && slot == o.slot;
  }
};

// instruction. op: mnemonic without size ("move", "add", "bne", "jsr" ...); special forms:
//   "LABEL" sym       jump label
//   "LINE"  v=line    source line comment (cmt = text)
//   "ASM"   cmt=text  inline assembler, operands in ops (%0..), uses/defs in xuse/xdef
//   "RET"             return (epilogue follows at output), xuse = result register
//   "CALL"  a=target  jsr; xuse = register arguments, xdef = clobbered registers
//   "SWTAB" sym       jump table (labels in ops)
struct MI {
  std::string op;
  char sz = 0;              // 'b', 'w', 'l' or 0
  Op a, b;                  // source, destination
  int push = 0;             // bytes pushed on the stack at this point (arguments)
  std::vector<int> xuse, xdef;
  std::vector<Op> ops;      // ASM operands, SWTAB labels
  std::string sym;          // label name (LABEL, jumps)
  std::string cmt;
  long long v = 0;
  bool dead = false;
  float fq = 1;             // estimated frequency (if: half, switch: per case), weight for the spill cost
};

struct VInfo { RC rc = RC_D; int w = 4; bool nospill = false; };  // nospill: helper register of spilling

struct Slot { int size = 4; int align = 2; int off = 0; std::string name; };

struct MFunc {
  std::string name;
  bool is_static = false;
  std::vector<MI> code;
  std::vector<VInfo> vi;      // per register (also the real ones, index < NPHYS)
  std::vector<Slot> slots;
  int argbytes = 0;
  int frame_size = 0;         // after register allocation
  unsigned saved = 0;         // bit mask of saved registers d0..a7
  int nlab = 0;
  std::string exit_label;
  std::vector<std::string> comments;  // header comment
  int new_vreg(RC rc, int w) { vi.push_back({rc, w}); return (int)vi.size() - 1; }
};

// read and write sets of an instruction (for liveness and allocation)
void mi_uses_defs(const MI& m, const MFunc& f, std::vector<int>& uses, std::vector<int>& defs);
// is the destination only written (not read)?
bool mi_dst_write_only(const MI& m, const MFunc& f);
bool is_branch(const std::string& op);
bool is_cond_branch(const std::string& op);

}  // namespace jagc
