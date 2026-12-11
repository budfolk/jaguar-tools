// jagasm: rmac-compatible assembler for 68000, Tom/Jerry (JRISC) and the object processor.
// Own code; rmac.exe serves only as an outside reference (same source, same switches, byte comparison).
#pragma once
#include <cstdint>
#include <map>
#include <set>
#include <memory>
#include <string>
#include <vector>

namespace jasm {

struct Options {
  std::vector<std::string> include_paths;           // -i
  std::vector<std::pair<std::string, std::string>> defines;  // -d name[=value]
  bool c_prec = false;                               // -4
  bool legacy = true;                                // without -n: NOP before MOVEI after JUMP/JR
  uint32_t opt = 0;                                  // +oN bit mask (bit N)
  char format = 'a';                                 // -f: 'b' BSD a.out, 'r' raw; 'a' (Alcyon) is treated like rmac
  int seg_pad = 2;                                   // -r: round section sizes (2,4,8,16,32)
  std::string trace_path;                            // own trace: file:line section address bytes
  bool relax = false;                                // --relax (not rmac): 68K jumps without size forward short
  std::set<uint32_t> short_br;                       // --relax: numbers of the jumps without size that become .s
  std::string list_path;                             // -l: listing like rmac -l (jagrun --lst)
  bool errata = true;                                // warnings from the errata list (--no-errata)
  bool collect_lines = false;                        // --opt: processed lines with bytes in Result::lines
};

// one processed line with its bytes (jagasm --opt)
struct LineRec {
  std::string file;            // path as opened
  int line = 0;
  std::string text;            // text after macro expansion
  int cpu = 0;                 // 0 68000, 1 GPU, 2 DSP (like Cpu)
  int sect = 0;                // section of the first byte
  uint32_t off = 0;            // offset in the section
  int ntrace = 0;              // number of byte traces of this line
  std::vector<uint8_t> bytes;  // all bytes of the line
};

enum Sect : uint8_t { S_ABS = 0, S_TEXT = 1, S_DATA = 2, S_BSS = 3, S_UNDEF = 4 };

struct Symbol {
  std::string name;      // name in the object file (local ones without scope prefix)
  int64_t value = 0;     // section-relative
  Sect sect = S_UNDEF;
  bool defined = false;
  bool global = false;   // .globl / == / ::
  bool external = false; // .extern
  bool settable = false; // set
  bool referenced = false;
  bool is_reg = false;   // .equr
  int reg = 0;           // Registernummer (0..31 JRISC; 68000: 0..15)
  bool is_cc = false;    // .ccdef
  int def_order = -1;    // order of definition (symbol table)
  int ref_order = -1;    // order of first mention (external symbols)
  bool print_undef = false;  // named undefined in .print; rmac writes it at this place as type 0, value 0
};

// expression tree
struct Node {
  enum K : uint8_t { CONST, SYM, PC, UN, BIN } k = CONST;
  int64_t v = 0;      // CONST / PC value
  Sect pcs = S_ABS;   // section of the PC value
  Symbol* sym = nullptr;
  int op = 0;         // operator
  int a = -1, b = -1; // children
};
struct Expr {
  std::vector<Node> n;
  int root = -1;
  bool empty() const { return root < 0; }
};

struct Value {
  int64_t v = 0;
  Sect s = S_ABS;
  Symbol* ext = nullptr;  // undefined external symbol (value = offset to it)
  bool ok = true;         // false: cannot be evaluated yet (forward reference)
};

// kinds of fix-ups for later resolution
enum FixKind : uint8_t {
  F_BYTE, F_WORD, F_LONG,       // data / immediate values
  F_BBRA, F_WBRA,               // 68000 jump distance 8 / 16 bit (PC-relative)
  F_PCW,                        // d16(PC)
  F_PCB,                        // d8(PC,Xn)
  F_MOVEI,                      // JRISC MOVEI: longword, words swapped
  F_JR,                         // JRISC JR: 5-bit distance in bits 9..5
  F_RQ, F_RQ0, F_RQS, F_RQN,    // JRISC short values (1..32, 0..31, -16..15, 0..31 for bset etc.)
  F_R14,                        // JRISC (r14+n): n/4 in 1..32
  F_LONGI,                      // dc.i: longword, words swapped
  F_OPBITMAP_DATA,              // OP: data address in phrase 1 (bits 11..)
  F_OPLINK,                     // OP: link address
  F_QUICK3,                     // 68000 addq/subq #1..8
  F_MOVEQ,                      // 68000 moveq
  F_TRAP4,
};

struct Fixup {
  FixKind kind;
  Sect sect;        // in which section
  uint32_t off;     // byte offset in the section
  int64_t pc;       // reference address for PC-relative distances (section-relative or org-absolute)
  Sect pcs;         // section of the reference (S_ABS with org)
  Expr e;
  std::string where;  // file:line for messages
  int extra = 0;
};

struct Reloc {
  uint32_t addr;   // offset in the section
  Symbol* ext;     // external symbol or null
  Sect target;     // otherwise target section
  int size;        // 1,2,4 bytes (length 0,1,2)
  bool movei;      // word swap (rln extension, bit 0)
  bool pcrel = false;
  bool opdata = false;  // OP data address (flag bit 4)
};

struct Section {
  std::vector<uint8_t> data;  // BSS: empty, size only
  uint32_t size = 0;
  std::vector<Reloc> relocs;
};

class Assembler;

struct Result {
  bool ok = false;
  std::vector<std::string> messages;
  std::vector<uint8_t> object;
  std::vector<uint32_t> relax_more;  // --relax: further jumps whose target is reachable short
  std::vector<std::string> prints;   // .print (standard output like rmac)
  int errata = 0;                    // number of errata warnings
  std::vector<LineRec> lines;        // only with Options::collect_lines
};

Result assemble(const std::string& path, const Options& o);

}  // namespace jasm
