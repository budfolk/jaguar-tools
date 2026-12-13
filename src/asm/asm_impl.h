// Internal class of the assembler jagasm. Own code, not derived from rmac.
#pragma once
#include "jasm.h"

#include <cstdint>
#include <cstdio>
#include <deque>
#include <set>
#include <unordered_map>

namespace jasm {

enum Cpu : uint8_t { CPU_68K, CPU_GPU, CPU_DSP, CPU_OP };

struct SrcLine {
  std::string text;
  int file = 0;  // index into files_
  int line = 0;
};

struct Source {
  std::vector<SrcLine> lines;
  size_t pos = 0;
  int kind = 0;       // 0 file, 1 macro, 2 rept
  size_t cond_base = 0;
};

struct Macro {
  std::string name;
  std::vector<std::string> params;
  std::vector<SrcLine> body;
};

// pointer into a line
struct Cur {
  const char* p;
  const char* end;
  void ws() { while (p < end && (*p == ' ' || *p == '\t')) ++p; }
  bool at_end() { ws(); return p >= end; }
  char peek() { ws(); return p < end ? *p : 0; }
  char peek_raw() const { return p < end ? *p : 0; }
  bool eat(char c) { ws(); if (p < end && *p == c) { ++p; return true; } return false; }
};

struct TraceRec {
  int file, line;
  Sect sect;
  uint32_t off;
  uint32_t len;
};

// a processed line (listing, errata check): traces t0..t1 in trace_, processor after the line
struct ListRec {
  int file, line;
  std::string text;
  uint8_t cpu;
  size_t t0, t1;
};

struct AsmError {
  std::string msg;
};

class Assembler {
 public:
  explicit Assembler(const Options& o);
  Result run(const std::string& path);

  // ---- messages
  [[noreturn]] void fail(const std::string& m);
  void warn(const std::string& m);
  void warn_once(const std::string& m);  // the same message on the same line only once
  void warn_eqeq(const Cur& c);  // "==" in .if/.elseif
  std::string where() const;

  // ---- symbols
  Symbol* lookup(const std::string& name, bool create = true);
  std::string sym_key(const std::string& name) const;
  void define(Symbol* s, int64_t v, Sect sect, bool settable = false);
  void define_label(const std::string& name, bool global);

  // ---- expressions (expr.cpp)
  Expr parse_expr(Cur& c);
  int parse_bin(Cur& c, Expr& e, int prec);
  int parse_unary(Cur& c, Expr& e);
  Value eval(const Expr& e, bool final_pass);
  Value eval_node(const Expr& e, int i, bool final_pass);
  bool parse_symbol_name(Cur& c, std::string& out);
  int64_t abs_value(Cur& c);   // expression at once, absolute
  bool is_reg68(const std::string& s, int& r) const;
  bool is_risc_reg(const std::string& s, int& r);

  // ---- output
  Section& sec() { return sections_[cur_]; }
  uint32_t loc() const { return cur_ == S_BSS || cur_ == S_ABS ? sections_[cur_].size : (uint32_t)sections_[cur_].data.size(); }
  int64_t pc_value() const;    // current address (org-absolute or section-relative)
  Sect pc_sect() const;
  void emit8(uint32_t v);
  void emit16(uint32_t v);
  void emit32(uint32_t v);
  void emit_bytes(const uint8_t* b, size_t n);
  void put16(Sect s, uint32_t off, uint32_t v);
  void put32(Sect s, uint32_t off, uint32_t v);
  void put_oplink(Sect s, uint32_t off, uint64_t addr);  // E156: link field of an OP object
  int last_obj_ = -1;           // E156: like rmac lastObjType (0 bitmap, 1 scbitmap, 2 gpuobj, 3 branch)
  Sect last_obj_sect_ = S_TEXT;
  uint32_t last_obj_off_ = 0;
  void pad_to(uint32_t align);  // alignment after the PC
  // store a value at the current position (with correction if needed)
  void emit_value(const Expr& e, FixKind k, int size_bytes, int64_t pcref = 0);
  void add_fixup(FixKind k, uint32_t off, const Expr& e, int64_t pcref, int extra = 0);
  bool apply_fix(FixKind k, Sect s, uint32_t off, const Value& v, int64_t pcref, Sect pcs, int extra, bool final_pass,
                 const std::string& wh);
  void add_reloc(Sect s, uint32_t off, const Value& v, int size, bool movei);

  // ---- line processing (jasm.cpp)
  void process_line(const SrcLine& L);
  void statement(Cur& c, const std::string& label_seen);
  bool directive(const std::string& name, const std::string& size, Cur& c);
  void include_file(const std::string& name);
  std::string find_file(const std::string& name);
  void push_file(const std::string& path);
  bool next_line(SrcLine& out);
  void collect_block(const char* open, const char* close, std::vector<SrcLine>& out);
  void invoke_macro(Macro& m, const std::string& size, Cur& c);
  bool cond_active() const;
  void do_data(const std::string& size, Cur& c);
  void do_ds(const std::string& size, Cur& c);
  void do_dcb(const std::string& size, Cur& c);
  std::string parse_string(Cur& c);
  void flush_label();
  void align_stmt(uint32_t a);
  std::string pending_label_;
  bool pending_global_ = false;

  // ---- 68000 (m68k.cpp)
  bool m68k(const std::string& mn, const std::string& size, Cur& c);
  // ---- JRISC (risc.cpp)
  bool risc(const std::string& mn, Cur& c);
  // ---- Objektprozessor (objproc.cpp)
  bool objproc(const std::string& mn, Cur& c);

  // ---- finish
  void finish_fixups();
  std::vector<uint8_t> write_aout();

  // state
  Options o_;
  std::vector<std::string> files_;
  std::vector<Source> stack_;
  const SrcLine* cur_line_ = nullptr;
  std::vector<std::string> msgs_;
  int errors_ = 0;

  std::unordered_map<std::string, std::unique_ptr<Symbol>> syms_;
  std::vector<Symbol*> sym_list_;    // creation order
  int def_counter_ = 0;
  int ref_counter_ = 0;
  std::string scope_;                // last non-local label

  std::map<std::string, Macro> macros_;
  int macro_counter_ = 0;
  std::vector<std::string> mac_args_;

  struct Cond { bool active; bool taken; bool parent; };
  std::vector<Cond> conds_;

  Section sections_[4];
  Sect cur_ = S_TEXT;
  Cpu cpu_ = CPU_68K;
  bool org_active_ = false;
  int64_t org_base_ = 0;
  uint32_t org_start_ = 0;
  int64_t line_pc_ = 0;   // value of * at the start of the line
  Sect line_pcs_ = S_TEXT;
  int last_risc_op_ = -1; // for NOP before MOVEI after JUMP/JR
  bool done_ = false;
  bool risc_stmt_ = false;
  int64_t first_org_off_ = -1;  // -fr: output starts at the first .org in the text

  std::vector<Fixup> fixups_;
  std::vector<std::pair<Expr, std::string>> asserts_;
  std::vector<TraceRec> trace_;
  std::vector<ListRec> list_;
  std::vector<std::string> prints_;
  int errata_count_ = 0;
  void errata_scan();
  bool write_listing(const std::string& path, const std::string& src);
  void do_print(Cur& c);
  struct RelaxBr { uint32_t n; Sect sect; uint32_t off; Expr e; int64_t base; };
  uint32_t br_n_ = 0;                // --relax: running number of the 68K jumps without size
  std::vector<RelaxBr> relax_br_;    // --relax: long jumps of this pass
  std::unordered_map<std::string, int64_t> filesize_cache_;
};

std::string lower(std::string s);
std::string hex(uint64_t v, int w = 8);

}  // namespace jasm
